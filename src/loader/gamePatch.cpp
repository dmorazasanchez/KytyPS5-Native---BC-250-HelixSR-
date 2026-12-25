#include "loader/gamePatch.h"

#include "common/assert.h"
#include "common/stringUtils.h"
#include "common/virtualMemory.h"
#include "graphics/picture/control/imageOptionsCatalog.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "loader/elf.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"

#include <Zydis/Zydis.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <mutex>
#include <system_error>
#include <thread>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Loader::GamePatch {

namespace {

constexpr uint64_t kPageSize = 0x4000;
constexpr uint64_t kConsoleBase = 0x400000;

struct Write {
	uint64_t             source_address = 0;
	uint64_t             target_address = 0;
	std::vector<uint8_t> off;
	std::vector<uint8_t> on;
    std::vector<int16_t> pattern;
    int64_t mask_offset=0;
};

struct CheatRecord {
    std::string name;
    bool enabled = false;
    bool suppressed = false; // selected, but left out for this start; `refused` says why
    std::string refused;
    std::vector<Write> writes;
    std::string app_ver;
    std::vector<std::string> conflicts;
};
struct LiveWrite {
	uint64_t             target = 0;
	std::vector<uint8_t> off;
	std::vector<uint8_t> on;
	bool                 is_cave = false; // IsZero(off): written on enable, kept intact on disable
};
struct LiveCheat {
    CheatInfo info;
    std::vector<LiveWrite> writes;
    std::vector<std::string> conflicts;
};
struct Plan {
    bool xml=false;
    std::vector<std::string> title_ids;
    bool strict_rva = false;
    bool trainer_catalog = false;
    bool relocate_console_immediates = true;
    bool restart_only = false;
    uint64_t source_base = 0;
    std::vector<CheatRecord> cheats;
	std::string              title_id;
	std::string              version;
	std::string              process;
	std::vector<Write>       writes;
	std::vector<std::string> mod_names;
	std::vector<uint64_t>    cave_pages;
};

using Json = nlohmann::json;

std::unique_ptr<Plan> g_pending_plan;
std::vector<uint64_t> g_applied_cave_pages;
std::mutex g_live_mutex;
std::vector<LiveCheat> g_live_cheats;
std::vector<AppliedRange> g_applied_ranges;
std::filesystem::path g_plan_path;
// What the menu shows when the list is empty; the causes are in the log ("Game cheat error").
constexpr const char* kNoPatches = "No patches for this game.";
// Why a patch that is on was not applied, on its row in the menu.
constexpr const char* kOtherCode = "Not applied: the game's code is not what this patch was made for. Another version of the game?";
constexpr const char* kZeros     = "Not applied: the patch file gives zeros for code that is not zero in this game.";
constexpr const char* kNothing   = "Not applied: the patch file does not say what code it replaces.";
constexpr const char* kTwoPlaces = "Not applied: the patch fits more than one place in this game.";
constexpr const char* kPreset    = "Not applied: with a Kyty upscaler the Render resolution row sets the size.";
std::string g_live_status = kNoPatches;

bool Fail(std::string* error, std::string message) {
	*error = std::move(message);
	return false;
}

bool ParseBytes(const std::string& text, std::vector<uint8_t>* bytes) {
	if (text.empty() || (text.size() % 2) != 0 || !std::all_of(text.begin(), text.end(), [](unsigned char c){return std::isxdigit(c)!=0;})) {
		return false;
	}

	bytes->resize(text.size() / 2);
	for (size_t index = 0; index < bytes->size(); index++) {
		(*bytes)[index] = static_cast<uint8_t>(std::stoul(text.substr(index * 2, 2), nullptr, 16));
	}
	return true;
}

std::string XmlUnescape(std::string text) {
	static const std::pair<const char*, const char*> entities[] = {
	    {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}, {"&#39;", "'"}, {"&amp;", "&"}};
	for (const auto& [from, to]: entities) {
		for (size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + std::strlen(to))) {
			text.replace(at, std::strlen(from), to);
		}
	}
	return text;
}

// The attributes of one start tag's text ("Line Type=\"bytes\" Address=...").
std::vector<std::pair<std::string, std::string>> XmlAttributes(const std::string& tag) {
	std::vector<std::pair<std::string, std::string>> out;
	size_t at = tag.find_first_of(" \t\r\n");
	while (at != std::string::npos && at < tag.size()) {
		at = tag.find_first_not_of(" \t\r\n/", at);
		if (at == std::string::npos) break;
		const auto eq = tag.find('=', at);
		if (eq == std::string::npos) break;
		const auto quote_at = tag.find_first_of("\"'", eq);
		if (quote_at == std::string::npos) break;
		const auto close = tag.find(tag[quote_at], quote_at + 1);
		if (close == std::string::npos) break;
		auto name = tag.substr(at, eq - at);
		name.erase(name.find_last_not_of(" \t\r\n") + 1);
		out.emplace_back(name, XmlUnescape(tag.substr(quote_at + 1, close - quote_at - 1)));
		at = close + 1;
	}
	return out;
}

std::string XmlAttribute(const std::vector<std::pair<std::string, std::string>>& attributes, const char* name) {
	for (const auto& [key, value]: attributes) {
		if (Common::EqualNoCase(key, name)) return value;
	}
	return {};
}

bool ParseNumber(const std::string& text, uint64_t* value) {
	if (text.empty()) return false;
	char* end = nullptr;
	errno     = 0;
	*value    = std::strtoull(text.c_str(), &end, 0);
	return errno == 0 && end == text.c_str() + text.size();
}

// The bytes one <Line> writes, by its Type. Hex strings may have spaces.
bool XmlLineBytes(const std::string& type, std::string value, std::vector<uint8_t>* bytes) {
	const auto strip = [](std::string s) {
		s.erase(std::remove_if(s.begin(), s.end(), [](unsigned char c) { return std::isspace(c) != 0; }), s.end());
		if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s.erase(0, 2);
		return s;
	};
	const auto little = [&](size_t size) {
		uint64_t number = 0;
		if (!ParseNumber(value, &number)) return false;
		bytes->resize(size);
		std::memcpy(bytes->data(), &number, size);
		return true;
	};
	if (Common::EqualNoCase(type, "bytes") || Common::EqualNoCase(type, "mask")) return ParseBytes(strip(value), bytes);
	if (Common::EqualNoCase(type, "byte")) return little(1);
	if (Common::EqualNoCase(type, "bytes16")) return little(2);
	if (Common::EqualNoCase(type, "bytes32")) return little(4);
	if (Common::EqualNoCase(type, "bytes64")) return little(8);
	if (Common::EqualNoCase(type, "float32") || Common::EqualNoCase(type, "float64")) {
		char*        end    = nullptr;
		const double number = std::strtod(value.c_str(), &end);
		if (value.empty() || end != value.c_str() + value.size()) return false;
		if (Common::EqualNoCase(type, "float32")) {
			const auto f = static_cast<float>(number);
			bytes->resize(4);
			std::memcpy(bytes->data(), &f, 4);
		} else {
			bytes->resize(8);
			std::memcpy(bytes->data(), &number, 8);
		}
		return true;
	}
	if (Common::EqualNoCase(type, "utf8")) {
		bytes->assign(value.begin(), value.end());
		bytes->push_back(0);
		return true;
	}
	return false;
}

bool ParsePattern(const std::string& text, std::vector<int16_t>* pattern) {
	std::string token;
	std::vector<std::string> tokens;
	for (const char c: text + " ") {
		if (std::isspace(static_cast<unsigned char>(c)) != 0) {
			if (!token.empty()) tokens.push_back(token);
			token.clear();
		} else {
			token += c;
		}
	}
	if (tokens.size() == 1 && tokens[0].size() > 2) {   // written without spaces
		const auto all = tokens[0];
		tokens.clear();
		for (size_t at = 0; at < all.size(); at += 2) tokens.push_back(all.substr(at, 2));
	}
	for (const auto& t: tokens) {
		if (t == "?" || t == "??") {
			pattern->push_back(-1);
		} else if (t.size() == 2 && std::isxdigit(static_cast<unsigned char>(t[0])) != 0 &&
		           std::isxdigit(static_cast<unsigned char>(t[1])) != 0) {
			pattern->push_back(static_cast<int16_t>(std::stoi(t, nullptr, 16)));
		} else {
			return false;
		}
	}
	return !pattern->empty() && std::any_of(pattern->begin(),pattern->end(),[](int16_t v){return v>=0;});
}

std::filesystem::path SelectionPath(const std::filesystem::path& xml_path) {
	return xml_path.string() + ".enabled";
}

std::vector<std::string> ReadSelection(const std::filesystem::path& xml_path) {
	std::vector<std::string> names;
	std::ifstream            file(SelectionPath(xml_path));
	for (std::string line; std::getline(file, line);) {
		if (const auto hash = line.find('#'); hash != std::string::npos) line.erase(hash);
		line.erase(0, line.find_first_not_of(" \t\r"));
		line.erase(line.find_last_not_of(" \t\r") + 1);
		if (!line.empty()) names.push_back(line);
	}
	return names;
}

bool LoadXmlPlan(const std::filesystem::path& path, Plan* plan, std::string* error) {
	std::ifstream file(path, std::ios::binary);
	if (!file) {
		return Fail(error, "could not read the patch file");
	}
	std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	for (size_t at = text.find("<!--"); at != std::string::npos; at = text.find("<!--", at)) {
		const auto end = text.find("-->", at);
		text.erase(at, end == std::string::npos ? std::string::npos : end + 3 - at);
	}
	const auto enabled_names = ReadSelection(path);
	const auto is_enabled    = [&](const std::string& name) {
        return std::find(enabled_names.begin(), enabled_names.end(), name) != enabled_names.end();
	};

	plan->xml = true;
    plan->restart_only=true;
    plan->relocate_console_immediates=false;
	for (size_t at = text.find("<ID>"); at != std::string::npos; at = text.find("<ID>", at + 4)) {
		const auto end = text.find("</ID>", at);
		if (end == std::string::npos) break;
		auto id = text.substr(at + 4, end - at - 4);
		id.erase(0, id.find_first_not_of(" \t\r\n"));
		id.erase(id.find_last_not_of(" \t\r\n") + 1);
		plan->title_ids.push_back(id);
	}

	for (size_t at = text.find("<Metadata"); at != std::string::npos; at = text.find("<Metadata", at + 1)) {
		const auto tag_end = text.find('>', at);
		const auto end     = text.find("</Metadata>", at);
		if (tag_end == std::string::npos || end == std::string::npos) {
			return Fail(error, "unterminated <Metadata> in the patch file");
		}
		const auto  meta = XmlAttributes(text.substr(at + 1, tag_end - at - 1));
		CheatRecord cheat;
		cheat.name    = XmlAttribute(meta, "Name");
		cheat.app_ver = XmlAttribute(meta, "AppVer");
		const auto elf = XmlAttribute(meta, "AppElf");
		if (cheat.name.empty() || cheat.name.find_first_of("\r\n#")!=std::string::npos) {
			return Fail(error, "a patch in the file has no Name");
		}
		if (plan->process.empty()) {
			plan->process = elf.empty() ? std::string("eboot.bin") : elf;
		} else if (!elf.empty() && !Common::EqualNoCase(elf, plan->process)) {
			::printf("Game patch: '%s' is for %s, only %s is supported in one file: left out\n", cheat.name.c_str(),
			         elf.c_str(), plan->process.c_str());
			continue;
		}
		bool usable = true;
		for (size_t line = text.find("<Line", tag_end); line != std::string::npos && line < end;
		     line        = text.find("<Line", line + 1)) {
			const auto line_end = text.find('>', line);
            if(line_end==std::string::npos || line_end>=end) return Fail(error,"Malformed XML Line");
			const auto attrs    = XmlAttributes(text.substr(line + 1, line_end - line - 1));
			const auto type     = XmlAttribute(attrs, "Type");
			Write      write;
			if (!XmlLineBytes(type, XmlAttribute(attrs, "Value"), &write.on) || write.on.empty()) {
				::printf("Game patch: '%s' has a line of type '%s' this loader does not write: left out\n",
				         cheat.name.c_str(), type.c_str());
				usable = false;
				break;
			}
			if (Common::EqualNoCase(type, "mask")) {
				uint64_t offset = 0;
				auto     offset_text = XmlAttribute(attrs, "Offset");
				bool     negative    = !offset_text.empty() && offset_text[0] == '-';
				if (!offset_text.empty() && (offset_text[0] == '-' || offset_text[0] == '+')) offset_text.erase(0, 1);
				if (!ParsePattern(XmlAttribute(attrs, "Address"), &write.pattern) ||
				    (!offset_text.empty() && !ParseNumber(offset_text, &offset))) {
					return Fail(error, "invalid mask line in patch '" + cheat.name + "'");
				}
				if(offset>static_cast<uint64_t>(INT64_MAX)) return Fail(error,"Invalid XML mask offset");
                write.mask_offset = negative ? -static_cast<int64_t>(offset) : static_cast<int64_t>(offset);
			} else if (!ParseNumber(XmlAttribute(attrs, "Address"), &write.source_address) ||
			           write.source_address < kConsoleBase) {
				return Fail(error, "invalid address in patch '" + cheat.name + "'");
			}
			write.off.assign(write.on.size(), 0);   // read from the module when it is matched
			cheat.writes.push_back(std::move(write));
		}
		if (!usable || cheat.writes.empty()) {
			continue;
		}
		cheat.enabled = is_enabled(cheat.name);
		plan->cheats.push_back(std::move(cheat));
	}
	if (plan->cheats.empty()) {
		return Fail(error, "no usable patch in the file");
	}
	for (const auto& name: enabled_names) {
		if (std::none_of(plan->cheats.begin(), plan->cheats.end(), [&](const auto& c) { return c.name == name; })) {
			::printf("Game patch: '%s' in %s is not a patch of the file\n", name.c_str(),
			         SelectionPath(path).string().c_str());
		}
	}
	return true;
}

bool RenderPresetOwnsResolution(const std::string& title_id, const std::string& cheat_name) {
    if (title_id != "PPSA38500" && title_id != "PPSA01547" && title_id != "PPSA29660") {
        return false;
    }
    const char* preset = std::getenv("KYTY_RENDER_PRESET_PATCH");
    if (preset == nullptr || *preset == '\0') {
        return false;
    }
    return cheat_name.starts_with("1080p") || cheat_name.starts_with("720p");
}

bool LoadPlan(const std::filesystem::path& path, Plan* plan, std::string* error) {
    if(Common::EqualNoCase(path.extension().string(),".xml")) return LoadXmlPlan(path,plan,error);
	std::ifstream file(path, std::ios::binary);
	if (!file) {
		return Fail(error, "could not read cheat file");
	}

	const auto root = Json::parse(file, nullptr, false);
	if (!root.is_object() || !root.contains("id") || !root.contains("version") ||
	    !root.contains("process") || !root.contains("mods")) {
		return Fail(error, "expected a GoldHEN-style mods JSON file");
	}
	plan->strict_rva = root.contains("source_base");
    if (plan->strict_rva) plan->source_base = std::stoull(root["source_base"].get<std::string>(), nullptr, 16);
    plan->relocate_console_immediates = root.value("relocate_console_immediates", true);
    plan->restart_only = root.value("restart_only", false);
    plan->title_id = root["id"].get<std::string>();
	plan->version  = root["version"].get<std::string>();
	plan->process  = root["process"].get<std::string>();

    // The local PPSA38500 catalog lacks source_base. Its offsets are RVAs.
    // With the story trainer selected, require strict originals (including
    // alignment padding) and overlap checks before any writes. Never search
    // for the first occurrence of a one-byte original such as the O2 branch.
    if (const char* trainer = std::getenv("KYTY_KEROSENE_PROBE_PATH");
        trainer && *trainer && plan->title_id == "PPSA38500" && plan->version == "01.002.001" &&
        plan->process == "eboot.bin" && plan->restart_only &&
        root.value("verified_executable_sha256", "") == "f32c890c6adfd788ef3ec01035498dc3a3f4c6d4a93098e321091de68c078772") {
        plan->trainer_catalog = true;
        plan->strict_rva = true; // source_base defaults to zero
    }

    for (const auto& mod: root["mods"]) {
        CheatRecord cheat;
        cheat.name = mod["name"].get<std::string>();
        cheat.enabled = mod.value("enabled", true);
        if (mod.contains("conflicts") && mod["conflicts"].is_array()) {
            for (const auto& c: mod["conflicts"]) if (c.is_string()) cheat.conflicts.push_back(c.get<std::string>());
        }
        // Identical shared hooks are safe at startup because the plan deduplicates
        // exact writes. Keep actual differing writes and alternative modes exclusive.
        if (plan->title_id == "PPSA38500" || plan->title_id == "PPSA01547") {
            const bool bloom = cheat.name.starts_with("No Bloom");
            const bool flare = cheat.name.starts_with("No lens flare");
            if (bloom || flare) std::erase_if(cheat.conflicts, [&](const std::string& n) {
                return bloom ? n.starts_with("No lens flare") : n.starts_with("No Bloom");
            });
            const auto* up = std::getenv("KYTY_UPSCALER");
            const auto* preset = std::getenv("KYTY_UPSCALE_PRESET");
            if (cheat.enabled && up && std::string_view(up).starts_with("hlx_") && preset &&
                std::string_view(preset) != "dynamic" &&
                (cheat.name.starts_with("1080p") || cheat.name.starts_with("720p"))) {
                std::printf("Game patch: %s ignored for this launch; fixed HLX preset owns resolution\n", cheat.name.c_str());
                cheat.suppressed = true;
                cheat.refused    = kPreset;
            }
        }
        if (!cheat.suppressed) cheat.suppressed = cheat.enabled && RenderPresetOwnsResolution(plan->title_id, cheat.name);
        if (cheat.suppressed && cheat.refused.empty()) {
            cheat.refused = kPreset;
            ::printf("Game patch: '%s' left out for this start: the render preset (KYTY_RENDER_PRESET_PATCH) owns the "
                     "resolution; it stays selected\n", cheat.name.c_str());
        }
        if (cheat.enabled && !cheat.suppressed) plan->mod_names.push_back(cheat.name);
        for (const auto& entry: mod["memory"]) {
            Write write;
            write.source_address = std::stoull(entry["offset"].get<std::string>(), nullptr, 16);
            if (!ParseBytes(entry["off"].get<std::string>(), &write.off) ||
                !ParseBytes(entry["on"].get<std::string>(), &write.on) ||
                write.off.size() != write.on.size()) {
                return Fail(error, "invalid mod memory bytes");
            }
            // Several independent upstream patches intentionally share an identical hook.
            // Coalesce only exact duplicates; strict validation still rejects differing overlaps.
            if (cheat.enabled && !cheat.suppressed && std::none_of(plan->writes.begin(), plan->writes.end(), [&](const Write& old) {
                    return old.source_address == write.source_address && old.off == write.off && old.on == write.on;
                })) plan->writes.push_back(write);
            cheat.writes.push_back(std::move(write));
        }
        plan->cheats.push_back(std::move(cheat));
    }
    for (const auto& a: plan->cheats) if (a.enabled) {
        for (const auto& b: plan->cheats) if (b.enabled && &a != &b) {
            if (std::find(a.conflicts.begin(), a.conflicts.end(), b.name) != a.conflicts.end() ||
                (plan->title_id == "PPSA38500" && a.name.starts_with("Weather fix") && b.name.starts_with("Weather fix"))) {
                return Fail(error, "Conflicting patch selections: " + a.name + " / " + b.name);
            }
        }
    }
	return true;
}

// A plan made for one region's copy also fits the others the catalog names (beta/image-options.json "region_of"), at the same version.
// Every write still checks the original bytes first, so another executable refuses it.
bool SameTitle(const std::string& running, const std::string& plan) {
	using Picture::Control::Catalog::CanonicalTitle;
	return Common::EqualNoCase(running, plan) || Common::EqualNoCase(CanonicalTitle(running.c_str()), CanonicalTitle(plan.c_str()));
}

bool ValidateGame(const Plan& plan, const Program* main_program, std::string* error) {
	if (main_program == nullptr || main_program->base_vaddr == 0) {
		return Fail(error, "main executable is not loaded");
	}
	std::string title_id;
	std::string version;
    if(plan.xml) {
        if(!SystemContentParamSfoGetString("TITLE_ID",&title_id) || std::none_of(plan.title_ids.begin(),plan.title_ids.end(),[&](const std::string& id){return Common::EqualNoCase(id,title_id);})) return Fail(error,"XML patch title mismatch");
        return true;
    }
	if (!SystemContentParamSfoGetString("TITLE_ID", &title_id) ||
	    !SystemContentParamSfoGetString("APP_VER", &version) ||
	    !Common::EqualNoCase(main_program->file_name.filename().string(), plan.process) ||
	    !SameTitle(title_id, plan.title_id) || version != plan.version) {
		return Fail(error, "cheat file does not match the loaded game");
	}
	return true;
}

void Translate(const Program& program, uint64_t source_base, uint64_t source_address,
               uint64_t* target_address) {
	if (source_address >= source_base) {
		*target_address = program.base_vaddr + source_address - source_base;
		return;
	}
	*target_address = program.base_vaddr - (source_base - source_address);
}

bool IsInsideProgram(const Program& program, uint64_t address, size_t size) {
	return size != 0 && address >= program.base_vaddr && address-program.base_vaddr <= program.mapped_size && size <= program.mapped_size-(address-program.base_vaddr);
}

bool IsZero(const std::vector<uint8_t>& bytes) {
	return std::all_of(bytes.begin(), bytes.end(), [](uint8_t byte) { return byte == 0; });
}

// Exact-RVA plans may write verified file-backed bytes or zero-filled executable page padding.
bool StrictWriteRange(const Program& program, const Write& w) {
    if (!IsInsideProgram(program, w.target_address, w.off.size())) return false;
    const auto rva = w.target_address - program.base_vaddr;
    const auto end = rva + w.off.size();
    if (end < rva) return false;
    const auto* eh = program.elf->GetEhdr();
    const auto* ph = program.elf->GetPhdr();
    for (Elf64_Half i = 0; i < eh->e_phnum; ++i) {
        const auto& s = ph[i];
        if ((s.p_type != PT_LOAD && s.p_type != PT_OS_RELRO) || s.p_memsz == 0 || rva < s.p_vaddr) continue; // (what the loader maps)
        const auto file_end = s.p_vaddr + s.p_filesz;
        const auto mem_end = s.p_vaddr + s.p_memsz;
        if (end <= file_end) return true;
        if ((s.p_flags & PF_X) && s.p_filesz == s.p_memsz && s.p_align &&
            (s.p_align & (s.p_align-1)) == 0 && rva >= mem_end &&
            end <= ((mem_end+s.p_align-1)&~(s.p_align-1)) && IsZero(w.off)) {
            for (Elf64_Half j=0; j<eh->e_phnum; ++j) {
                if (j != i && ph[j].p_type == PT_LOAD && ph[j].p_memsz &&
                    rva < ph[j].p_vaddr+ph[j].p_memsz && ph[j].p_vaddr < end) return false;
            }
            return true;
        }
    }
    return false;
}

enum class Fit { Fits, OtherCode, Zeros };

// Places the plan's writes and compares the bytes they replace with the module's. Outside of it there is nothing to compare: zeros there are
// a code cave that Kyty makes. Zeros inside it are bytes like any other (Zeros: only such ones differ).
Fit Compare(Plan* plan, const Program& program, uint64_t source_base) {
	Fit fit = Fit::Fits;
	for (auto& write: plan->writes) {
		Translate(program, source_base, write.source_address, &write.target_address);
		const bool zero = IsZero(write.off);
		if (!IsInsideProgram(program, write.target_address, write.off.size())) {
			if (!zero) return Fit::OtherCode;
		} else if (std::memcmp(reinterpret_cast<const void*>(write.target_address), write.off.data(), write.off.size()) != 0) {
			if (!zero) return Fit::OtherCode;
			fit = Fit::Zeros;
		}
	}
	return fit;
}

bool TranslateAndValidate(Plan* plan, const Program& program, uint64_t source_base) {
    if (plan->strict_rva) {
        for (auto& w: plan->writes) {
            if (w.source_address < source_base || w.source_address-source_base >= program.mapped_size) return false;
            Translate(program, source_base, w.source_address, &w.target_address);
            if (!StrictWriteRange(program,w) ||
                std::memcmp(reinterpret_cast<const void*>(w.target_address),w.off.data(),w.off.size()) != 0) {
                ::printf("Game cheat: strict original-byte mismatch at source 0x%llx\n",
                         static_cast<unsigned long long>(w.source_address));
                return false;
            }
        }
        for (size_t i=0;i<plan->writes.size();++i) for(size_t j=i+1;j<plan->writes.size();++j) {
            const auto& a=plan->writes[i]; const auto& z=plan->writes[j];
            if (a.target_address < z.target_address+z.off.size() && z.target_address < a.target_address+a.off.size()) return false;
        }
        return true;
    }
	return Compare(plan, program, source_base) == Fit::Fits;
}

bool FindPattern(const Program& program, const std::vector<int16_t>& pattern, uint64_t* rva, int* count) {
	*count           = 0;
	const auto* ehdr = program.elf->GetEhdr();
	const auto* phdr = program.elf->GetPhdr();
	const auto  same = [](uint8_t byte, int16_t want) { return want < 0 || byte == static_cast<uint8_t>(want); };
	for (Elf64_Half index = 0; index < ehdr->e_phnum; index++) {
		const auto& segment = phdr[index];
		if (segment.p_type != PT_LOAD || segment.p_filesz < pattern.size() || segment.p_vaddr>program.mapped_size || segment.p_filesz>program.mapped_size-segment.p_vaddr) {
			continue;
		}
		const auto* begin = reinterpret_cast<const uint8_t*>(program.base_vaddr + segment.p_vaddr);
		const auto* end   = begin + segment.p_filesz;
		for (const auto* found = std::search(begin, end, pattern.begin(), pattern.end(), same); found != end;
		     found             = std::search(found + 1, end, pattern.begin(), pattern.end(), same)) {
			if ((*count)++ == 0) {
				*rva = static_cast<uint64_t>(found - begin) + segment.p_vaddr;
			}
		}
	}
	return *count > 0;
}

// Not in this start: it stays chosen, and its row says why it does nothing.
void LeaveOut(CheatRecord* cheat, const char* refused) {
	cheat->suppressed = true;
	cheat->refused    = refused;
}

// XML: where one patch's lines go in its executable, and the bytes they replace. nullptr: every line has its one place, in the file's own
// bytes, and none crosses a line of a patch before it; otherwise why not.
const char* PlaceXml(CheatRecord* cheat, const Program& program, const std::string& version, const std::vector<Write>& before) {
	if (cheat->app_ver != version && cheat->app_ver != "mask") return "it is for another version";
	const auto* ehdr = program.elf->GetEhdr();
	const auto* phdr = program.elf->GetPhdr();
	for (size_t n = 0; n < cheat->writes.size(); n++) {
		Write& write = cheat->writes[n];
		if (cheat->app_ver == "mask" && write.pattern.empty()) return "a line without a pattern";
		if (!write.pattern.empty()) {
			uint64_t rva   = 0;
			int      count = 0;
			if (!FindPattern(program, write.pattern, &rva, &count)) return "its pattern is not there";
			if (count != 1) return "its pattern is there more than once";
			const int64_t offset = write.mask_offset;
			if (offset < 0 && static_cast<uint64_t>(-(offset + 1)) + 1 > rva) return "an address outside the executable";
			if (offset >= 0 && static_cast<uint64_t>(offset) > UINT64_MAX - rva - kConsoleBase) return "an address outside the executable";
			write.source_address = kConsoleBase + rva + static_cast<uint64_t>(offset);
		}
		if (write.source_address < kConsoleBase || write.source_address - kConsoleBase >= program.mapped_size) return "an address outside the executable";
		Translate(program, kConsoleBase, write.source_address, &write.target_address);
		if (!StrictWriteRange(program, write)) return "an address outside the executable";
		// (an XML has no original bytes: it may not write to the padding after a segment's file bytes)
		const uint64_t rva    = write.target_address - program.base_vaddr;
		bool           backed = false;
		for (unsigned k = 0; k < ehdr->e_phnum; k++) {
			const auto& segment = phdr[k];
			backed |= segment.p_type == PT_LOAD && rva >= segment.p_vaddr && rva - segment.p_vaddr <= segment.p_filesz &&
			          write.on.size() <= segment.p_filesz - (rva - segment.p_vaddr);
		}
		if (!backed) return "an address outside the executable";
		const auto* bytes = reinterpret_cast<const uint8_t*>(write.target_address);
		write.off.assign(bytes, bytes + write.on.size());
		const auto crosses = [&write](const Write& old) {
			const bool same = old.target_address == write.target_address && old.on == write.on;
			return !same && old.target_address < write.target_address + write.on.size() && write.target_address < old.target_address + old.on.size();
		};
		if (std::any_of(before.begin(), before.end(), crosses) || std::any_of(cheat->writes.begin(), cheat->writes.begin() + static_cast<std::ptrdiff_t>(n), crosses)) {
			return "another patch writes to the same place";
		}
	}
	return nullptr;
}

// XML: the patches' executable by its name. A patch that cannot be placed is left out and says so; the others stay.
bool MatchesXml(Plan* plan, const Program& program, uint64_t* source_base) {
	std::string version;
	if (!Common::EqualNoCase(program.file_name.filename().string(), plan->process) || !SystemContentParamSfoGetString("APP_VER", &version)) return false;
	*source_base = kConsoleBase;
	plan->writes.clear();
	plan->mod_names.clear();
	for (auto& cheat: plan->cheats) {
		if (!cheat.enabled || cheat.suppressed) continue;
		if (const char* why = PlaceXml(&cheat, program, version, plan->writes); why != nullptr) {
			::printf("Game patch: '%s' left out: %s\n", cheat.name.c_str(), why);
			LeaveOut(&cheat, kOtherCode);
			cheat.writes.clear();
			continue;
		}
		for (const auto& write: cheat.writes) {
			const auto same = [&write](const Write& old) { return old.target_address == write.target_address && old.on == write.on; };
			if (std::none_of(plan->writes.begin(), plan->writes.end(), same)) plan->writes.push_back(write);
		}
		plan->mod_names.push_back(cheat.name);
	}
	return true;
}

// Whether the plan is for this module, and where its addresses count from. *refused: why the title's own executable is not it.
bool Matches(Plan* plan, const Program& program, uint64_t* source_base, const char** refused) {
	if (plan->xml) {
		return MatchesXml(plan, program, source_base);
	}
    if (plan->strict_rva) {
        if (!Common::EqualNoCase(program.file_name.filename().string(),plan->process)) return false;
        *source_base=plan->source_base;
        return TranslateAndValidate(plan,program,*source_base);
    }
	const auto anchor = std::find_if(plan->writes.begin(), plan->writes.end(),
	                                 [](const Write& write) { return !IsZero(write.off); });
	const bool executable = Common::EqualNoCase(program.file_name.filename().string(), plan->process);
	if (anchor == plan->writes.end() || program.mapped_size < anchor->off.size()) {
		if (executable) *refused = anchor == plan->writes.end() ? kNothing : kOtherCode;
		return false;
	}

	// Every base at which all the bytes fit; two are one too many, for nothing says which was meant.
	std::vector<uint64_t> bases;
	bool                  zeros = false;
	const auto            look  = [&](uint64_t base) {
		if (std::find(bases.begin(), bases.end(), base) != bases.end()) return;
		const Fit fit = Compare(plan, program, base);
		if (fit == Fit::Fits) bases.push_back(base);
		zeros = zeros || fit == Fit::Zeros;
	};
	// The addresses of such files are the console's, or count from the start of the executable. A file that fits at one of the two is not
	// looked for elsewhere: a short original is found in many places by chance.
	look(kConsoleBase);
	look(0);
	const auto* ehdr = program.elf->GetEhdr();
	const auto* phdr = program.elf->GetPhdr();
	for (Elf64_Half index = 0; index < ehdr->e_phnum && bases.empty(); index++) {
		const auto& segment = phdr[index];
		if ((segment.p_type != PT_LOAD && segment.p_type != PT_OS_RELRO) ||
		    segment.p_filesz < anchor->off.size()) {
			continue;
		}

		const auto* begin = reinterpret_cast<const uint8_t*>(program.base_vaddr + segment.p_vaddr);
		const auto* end   = begin + segment.p_filesz;
		for (auto* current = begin; current < end && bases.size() < 2;) {
			const auto* found = std::search(current, end, anchor->off.begin(), anchor->off.end());
			if (found == end) {
				break;
			}
			const auto rva = static_cast<uint64_t>(found - begin) + segment.p_vaddr;
			if (anchor->source_address >= rva) {
				look(anchor->source_address - rva);
			}
			current = found + 1;
		}
	}
	if (bases.size() != 1) {
		if (executable) {
			*refused = !bases.empty() ? kTwoPlaces : zeros ? kZeros : kOtherCode;
		}
		return false;
	}
	*source_base = bases.front();
	return TranslateAndValidate(plan, program, *source_base);
}

void ReleaseCaves(std::vector<uint64_t>* cave_pages) {
	for (auto page = cave_pages->rbegin(); page != cave_pages->rend(); ++page) {
		EXIT_IF(!Libs::LibKernel::Memory::FreeGuestMemory(*page, kPageSize));
	}
	cave_pages->clear();
}

bool AllocateCave(Plan* plan, const Program& program, std::string* error) {
	std::vector<uint64_t> pages;
	for (const auto& write: plan->writes) {
		if (IsInsideProgram(program, write.target_address, write.off.size())) {
			continue;
		}
		if (!IsZero(write.off)) {
			return Fail(error, "non-zero write is outside the matched module");
		}

		const auto write_end = write.target_address + write.off.size();
		for (auto page = write.target_address & ~(kPageSize - 1); page < write_end;
		     page += kPageSize) {
			if (std::find(pages.begin(), pages.end(), page) == pages.end()) {
				pages.push_back(page);
			}
		}
	}

	for (const auto page: pages) {
		const auto allocated = Libs::LibKernel::Memory::AllocateRuntimeMemory(
		    page, kPageSize, Common::VirtualMemory::Mode::ExecuteReadWrite, "game_cheat_code_cave",
		    true);
		if (allocated != page) {
			if (allocated != 0) {
				Libs::LibKernel::Memory::FreeGuestMemory(allocated, kPageSize);
			}
			ReleaseCaves(&plan->cave_pages);
			return Fail(error, "could not allocate code-cave page");
		}
		plan->cave_pages.push_back(page);
	}
	return true;
}

// Where the console loads a title's executable. A patch's writes are placed by their offsets, wherever the program
// is loaded, but a number inside the patch's own code stays an address of the console's: the class of an object is
// told by comparing its first word with one.


struct Moved {
	uint32_t moved = 0;
	uint32_t left  = 0;
};

// The addresses of the console's layout in the code of a write, moved to where the program is: a 64-bit immediate
// whole, and a 32-bit one that is compared, which is the low half of a pointer. One that is loaded, or compared as
// 64 bits, would need the upper half the program's address has here: left as written and counted. Bytes that do
// not decode as instructions to their end are data and stay.
void MoveConsoleAddresses(std::vector<uint8_t>* code, const Program& program, Moved* result) {
	static const ZydisDecoder decoder = [] {
		ZydisDecoder value {};
		EXIT_IF(!ZYAN_SUCCESS(ZydisDecoderInit(&value, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64)));
		return value;
	}();
	struct Fix {
		size_t   offset;
		size_t   size;
		uint64_t value;
	};
	std::vector<Fix> fixes;
	uint32_t         left = 0;
	const auto       in_console = [&](uint64_t value) { return value >= kConsoleBase && value - kConsoleBase < program.mapped_size; };
	for (size_t at = 0; at < code->size();) {
		ZydisDecodedInstruction instruction {};
		ZydisDecodedOperand     operands[ZYDIS_MAX_OPERAND_COUNT] {};
		if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&decoder, code->data() + at, code->size() - at, &instruction, operands))) {
			return;
		}
		for (const auto& imm: instruction.raw.imm) {
			if (imm.is_relative || (imm.size != 32 && imm.size != 64)) {
				continue;
			}
			const uint64_t value = imm.size == 64 ? imm.value.u : (imm.value.u & 0xffffffffull);
			if (!in_console(value)) {
				continue;
			}
			const uint64_t here = program.base_vaddr + (value - kConsoleBase);
			if (imm.size == 64) {
				fixes.push_back({at + imm.offset, 8, here});
			} else if (instruction.mnemonic == ZYDIS_MNEMONIC_CMP && instruction.operand_width == 32) {
				fixes.push_back({at + imm.offset, 4, here & 0xffffffffull});
			} else {
				left++;
			}
		}
		// An absolute address in a memory operand (no base, no index, not RIP-relative) has 32 bits only.
		if (instruction.raw.disp.size == 32 && instruction.raw.modrm.mod == 0 &&
		    ((instruction.raw.modrm.rm == 4 && instruction.raw.sib.base == 5 && instruction.raw.sib.index == 4)) &&
		    in_console(static_cast<uint64_t>(instruction.raw.disp.value) & 0xffffffffull)) {
			left++;
		}
		at += instruction.length;
	}
	for (const auto& fix: fixes) {
		std::memcpy(code->data() + fix.offset, &fix.value, fix.size);
	}
	result->moved += static_cast<uint32_t>(fixes.size());
	result->left += left;
}

bool ApplyWrites(Plan* plan, const Program& program, std::string* error) {
	if (!AllocateCave(plan, program, error)) {
		return false;
	}

	// The title's own executable is the one whose address on the console is known.
	if (plan->relocate_console_immediates && Common::EqualNoCase(program.file_name.filename().string(), plan->process) && program.base_vaddr != kConsoleBase) {
		Moved moved;
		for (auto& write: plan->writes) {
			MoveConsoleAddresses(&write.on, program, &moved);
		}
        if (plan->trainer_catalog && moved.left != 0)
            return Fail(error, "Offline trainer refused a patch with unresolved console addresses");
		if (moved.moved != 0 || moved.left != 0) {
			::printf("Game cheat: %u addresses of the console's layout in the patches' code moved to the game's here, %u left as "
			         "written (they need the upper half of the address)\n",
			         moved.moved, moved.left);
		}
	}

	for (int external = 1; external >= 0; external--) {
		for (const auto& write: plan->writes) {
			if (static_cast<int>(
			        !IsInsideProgram(program, write.target_address, write.on.size())) != external) {
				continue;
			}
			std::memcpy(reinterpret_cast<void*>(write.target_address), write.on.data(),
			            write.on.size());
			if (!Common::VirtualMemory::FlushInstructionCache(write.target_address,
			                                                  write.on.size())) {
				return Fail(error, "could not finalize cheat write");
			}
		}
	}
	return true;
}

bool IsBootOnlyCheatName(const std::string& name) {
	std::string lower = name;
	for (auto& ch: lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
	return lower == "1080p" || lower == "720p" || lower == "skip intro logos" ||
	       lower.starts_with("base renderer mode");
}

// Called only after the loader has matched and translated the current module.
// Multi-byte, multi-write, and code-cave cheats are toggled safely under guest-thread quiescing
// with RIP checks; boot-only cheats stay restart-only.
void PublishCheats(const Plan& plan, const Program* program, uint64_t source_base) {
    std::vector<LiveCheat> items;
    std::vector<AppliedRange> ranges;
    size_t live_count = 0;
    for (const auto& entry : plan.cheats) {
        LiveCheat c;
        c.info.name = entry.name;
        c.conflicts = entry.conflicts;
        c.info.enabled = entry.enabled;
        c.info.applied = entry.enabled && !entry.suppressed && program != nullptr;
        c.info.refused = entry.refused;
        if (program != nullptr) {
            for (const auto& w : entry.writes) {
                uint64_t target = w.target_address;
                if (target == 0 && w.pattern.empty()) {
                    Translate(*program, source_base, w.source_address, &target);
                }
                if (target >= program->base_vaddr && target - program->base_vaddr < program->mapped_size) {
                    ranges.push_back({target - program->base_vaddr, w.on.size(), entry.name, entry.enabled && !entry.suppressed});
                }
            }
        }
        if (program != nullptr && !entry.writes.empty() && !entry.suppressed &&
            !plan.restart_only && !IsBootOnlyCheatName(entry.name)) {
            bool all_ok = true;
            std::vector<LiveWrite> lws;
            lws.reserve(entry.writes.size());
            const bool need_reloc = plan.relocate_console_immediates &&
                                    Common::EqualNoCase(program->file_name.filename().string(), plan.process) &&
                                    program->base_vaddr != kConsoleBase;
            for (const auto& w : entry.writes) {
                if (!w.pattern.empty() || w.on.empty() || w.on.size() != w.off.size()) {
                    all_ok = false;
                    break;
                }
                uint64_t target = 0;
                Translate(*program, source_base, w.source_address, &target);
                if (!IsInsideProgram(*program, target, w.off.size())) {
                    all_ok = false;
                    break;
                }
                LiveWrite lw;
                lw.target  = target;
                lw.off     = w.off;
                lw.on      = w.on;
                lw.is_cave = IsZero(w.off);
                if (need_reloc) {
                    Moved moved;
                    MoveConsoleAddresses(&lw.on, *program, &moved);
                    if (moved.left != 0) {
                        all_ok = false;
                        break;
                    }
                }
                const auto* cur = reinterpret_cast<const void*>(lw.target);
                const bool matches_on  = std::memcmp(cur, lw.on.data(), lw.on.size()) == 0;
                const bool matches_off = std::memcmp(cur, lw.off.data(), lw.off.size()) == 0;
                bool overlapped_by_enabled = false;
                if (!entry.enabled && !matches_off) {
                    for (const auto& other : plan.cheats) {
                        if (&other == &entry || !other.enabled || other.suppressed) continue;
                        for (const auto& ow : other.writes) {
                            if (!ow.pattern.empty() || ow.on.empty()) continue;
                            uint64_t otarget = 0;
                            Translate(*program, source_base, ow.source_address, &otarget);
                            if (lw.target < otarget + ow.on.size() && otarget < lw.target + lw.on.size()) {
                                overlapped_by_enabled = true;
                                break;
                            }
                        }
                        if (overlapped_by_enabled) break;
                    }
                }
                const bool valid_state = entry.enabled ? matches_on
                                       : (overlapped_by_enabled || (lw.is_cave ? (matches_off || matches_on) : matches_off));
                if (!valid_state) {
                    all_ok = false;
                    break;
                }
                lws.push_back(std::move(lw));
            }
            if (all_ok && !lws.empty()) {
                c.info.live = true;
                c.writes    = std::move(lws);
                ++live_count;
            }
        }
        items.push_back(std::move(c));
    }
    // Auto-populate mutual-exclusion conflicts for overlapping non-identical writes.
    // Identical shared writes (e.g. No Bloom + No lens flare at 0x97323f) are ref-counted, not conflicts.
    auto add_conflict = [](std::vector<std::string>& list, const std::string& name) {
        if (std::find(list.begin(), list.end(), name) == list.end()) {
            list.push_back(name);
        }
    };
    for (size_t i = 0; i < items.size(); ++i) {
        for (size_t j = i + 1; j < items.size(); ++j) {
            bool conflict = false;
            for (const auto& wa : items[i].writes) {
                for (const auto& wb : items[j].writes) {
                    if (wa.target < wb.target + wb.on.size() && wb.target < wa.target + wa.on.size()) {
                        if (wa.target == wb.target && wa.on == wb.on && wa.off == wb.off) {
                            continue; // identical shared write
                        }
                        conflict = true;
                        break;
                    }
                }
                if (conflict) break;
            }
            if (conflict) {
                add_conflict(items[i].conflicts, items[j].info.name);
                add_conflict(items[j].conflicts, items[i].info.name);
            }
        }
    }
    const size_t total_count = items.size();
    {
        std::scoped_lock lock(g_live_mutex);
        g_live_cheats = std::move(items);
        g_applied_ranges = std::move(ranges);
        g_live_status = program ? "Matched game; LIVE cheats apply immediately" : "Cheat plan loaded; waiting for a matching game module";
    }
    ::printf("[GamePatch] Published %zu cheats (%zu live, %zu restart-only)\n",
             total_count, live_count, total_count - live_count);
    ::fflush(stdout);
}

// The patches that are on do not fit the title's executable. (They may be for a module that is loaded later: applied then, the reason goes.)
void SayRefused(const char* why) {
	::printf("Game cheat: %s\n", why);
	std::scoped_lock lock(g_live_mutex);
	for (auto& cheat: g_live_cheats) {
		if (cheat.info.enabled && cheat.info.refused.empty()) cheat.info.refused = why;
	}
}

// *error: the cause, for the log. *changed: the file no longer is the one that was read at start.
bool SaveSelection(size_t index, bool enabled, std::string* error, bool* changed) {
    if (g_plan_path.empty()) return Fail(error, "No active JSON patch file");
    if (Common::EqualNoCase(g_plan_path.extension().string(), ".xml")) {
        // The XML file stays as downloaded: the selection is the names in <file>.enabled.
        const auto path = SelectionPath(g_plan_path);
        const auto temp = path.string() + ".kyty-live.tmp";
        {
            std::ofstream output(temp, std::ios::binary | std::ios::trunc);
            if (!output) return Fail(error, "Cannot write the patch selection");
            output << "# patches of " << g_plan_path.filename().string() << " that are on, one Name per line\n";
            for (size_t i = 0; i < g_live_cheats.size(); i++) {
                if (i == index ? enabled : g_live_cheats[i].info.enabled) output << g_live_cheats[i].info.name << '\n';
            }
            if (!output.flush()) return Fail(error, "Failed to save the patch selection");
        }
        std::error_code ec;
        std::filesystem::rename(temp, path, ec);
        if (ec) {
            std::filesystem::remove(temp, ec);
            return Fail(error, "Failed to replace the patch selection");
        }
        return true;
    }
    std::ifstream input(g_plan_path, std::ios::binary);
    if (!input) return Fail(error, "Could not open the JSON cheat file");
    auto json = Json::parse(input, nullptr, false);
    if (!json.is_object() || !json.contains("mods") || !json["mods"].is_array() ||
        index >= json["mods"].size()) {
        *changed = true;
        return Fail(error, "Cheat plan changed externally");
    }
    auto& entry = json["mods"][index];
    if (!entry.is_object() || !entry.contains("name") ||
        entry["name"].get<std::string>() != g_live_cheats[index].info.name) {
        *changed = true;
        return Fail(error, "Cheat order changed externally");
    }
    entry["enabled"] = enabled;
    const auto temp = g_plan_path.string() + ".kyty-live.tmp";
    {
        std::ofstream output(temp, std::ios::binary | std::ios::trunc);
        if (!output) return Fail(error, "Cannot write the updated cheat plan");
        output << json.dump(2) << '\n';
        output.flush();
        if (!output) {
            std::error_code ec;
            std::filesystem::remove(temp, ec);
            return Fail(error, "Failed to save the updated cheat plan");
        }
    }
    std::error_code ec;
    std::filesystem::rename(temp, g_plan_path, ec);
    if (ec) {
        std::filesystem::remove(temp, ec);
        return Fail(error, "Failed to replace the cheat plan");
    }
    return true;
}

} // namespace

std::vector<CheatInfo> ListCheats() {
    std::scoped_lock lock(g_live_mutex);
    std::vector<CheatInfo> result;
    result.reserve(g_live_cheats.size());
    for (const auto& c : g_live_cheats) result.push_back(c.info);
    return result;
}

std::vector<AppliedRange> AppliedRanges() {
    std::scoped_lock lock(g_live_mutex);
    return g_applied_ranges;
}

std::string CheatStatus() {
    std::scoped_lock lock(g_live_mutex);
    return g_live_status;
}

CheatToggleResult ToggleCheat(size_t index) {
    std::scoped_lock lock(g_live_mutex);
    if (index >= g_live_cheats.size())
        return {false, false, ""};
    auto& c = g_live_cheats[index];
    // (the menu shows the message on every row: the patch's name in front)
    const auto refused = [&c](const char* why) -> CheatToggleResult {
        ::printf("Game cheat: %s not changed: %s\n", c.info.name.c_str(), why);
        return {false, false, c.info.name + ": not changed. It does not fit the running game."};
    };
    const bool next = !c.info.enabled;
    if (next) for (const auto& other: g_live_cheats) {
        if (&other == &c || !other.info.enabled) continue;
        const auto contains = [](const auto& names, const auto& name) {
            return std::find(names.begin(), names.end(), name) != names.end();
        };
        if (contains(c.conflicts, other.info.name) || contains(other.conflicts, c.info.name) ||
            (c.info.name.starts_with("Weather fix") && other.info.name.starts_with("Weather fix"))) {
            return {false, false, "Disable conflicting patch first: " + other.info.name};
        }
    }
    struct PatchOp {
        uint64_t             target = 0;
        std::vector<uint8_t> expected;
        std::vector<uint8_t> desired;
        bool                 is_cave = false;
    };
    auto owned_by_other_applied = [&](const LiveWrite& lw) {
        for (size_t j = 0; j < g_live_cheats.size(); ++j) {
            if (j == index || !g_live_cheats[j].info.applied) continue;
            for (const auto& ow : g_live_cheats[j].writes) {
                if (ow.target == lw.target && ow.on == lw.on && ow.off == lw.off) {
                    return true;
                }
            }
        }
        return false;
    };
    auto apply_ops = [&](const std::vector<PatchOp>& ops, const std::vector<LiveWrite>* extra_cave_rip_checks,
                         std::string* err, size_t* out_quiesced, int* out_attempts) -> bool {
        if (ops.empty()) return true;
        // Single-byte non-cave fast path: atomic CAS without pausing threads.
        if (ops.size() == 1 && ops[0].desired.size() == 1 && !ops[0].is_cave) {
            auto& byte = *reinterpret_cast<uint8_t*>(ops[0].target);
            std::atomic_ref<uint8_t> atomic_byte(byte);
            uint8_t expected = ops[0].expected[0];
            const uint8_t desired = ops[0].desired[0];
            if (!atomic_byte.compare_exchange_strong(expected, desired, std::memory_order_seq_cst)) {
                if (err) *err = "Guest code changed; refusing an unsafe live write";
                return false;
            }
            if (!Common::VirtualMemory::FlushInstructionCache(ops[0].target, 1)) {
                uint8_t rollback = desired;
                (void)atomic_byte.compare_exchange_strong(rollback, ops[0].expected[0]);
                if (err) *err = "Instruction-cache refresh failed";
                return false;
            }
            if (out_quiesced) *out_quiesced = 0;
            if (out_attempts) *out_attempts = 1;
            return true;
        }
        constexpr int kMaxAttempts = 5;
        for (int attempt = 1; attempt <= kMaxAttempts; ++attempt) {
            if (out_attempts) *out_attempts = attempt;
            bool   rip_conflict   = false;
            bool   byte_mismatch  = false;
            size_t quiesced_count = 0;
            const bool ok = Libs::LibKernel::WithGuestThreadsQuiesced(
                [&](const uint64_t* rips, size_t rip_count) -> bool {
                    quiesced_count = rip_count;
                    auto rip_in_range = [&](uint64_t target, size_t size) {
                        const uint64_t lo = target >= 16 ? target - 16 : 0;
                        const uint64_t hi = target + size + 16;
                        for (size_t i = 0; i < rip_count; ++i) {
                            if (rips[i] >= lo && rips[i] < hi) return true;
                        }
                        return false;
                    };
                    for (const auto& op : ops) {
                        if (rip_in_range(op.target, op.desired.size())) {
                            rip_conflict = true;
                            return false;
                        }
                    }
                    if (extra_cave_rip_checks != nullptr) {
                        for (const auto& lw : *extra_cave_rip_checks) {
                            if (lw.is_cave && rip_in_range(lw.target, lw.on.size())) {
                                rip_conflict = true;
                                return false;
                            }
                        }
                    }
                    for (const auto& op : ops) {
                        if (op.is_cave) continue;
                        if (std::memcmp(reinterpret_cast<const void*>(op.target), op.expected.data(), op.expected.size()) != 0) {
                            byte_mismatch = true;
                            return false;
                        }
                    }
                    for (const auto& op : ops) {
                        std::memcpy(reinterpret_cast<void*>(op.target), op.desired.data(), op.desired.size());
                        (void)Common::VirtualMemory::FlushInstructionCache(op.target, op.desired.size());
                    }
                    return true;
                });
            if (ok) {
                if (out_quiesced) *out_quiesced = quiesced_count;
                return true;
            }
            if (byte_mismatch) {
                if (err) *err = "Guest code changed; refusing an unsafe live write";
                return false;
            }
            if (err) *err = rip_conflict ? "Guest thread executing patched code; retry" : "Failed to pause guest threads safely";
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };

    bool changed_live = false;
    std::vector<PatchOp> applied_ops;
    if (c.info.live) {
        if (next) {
            // Enable: caves FIRST, then hooks (skipping identical writes owned by another active cheat).
            for (const auto& lw : c.writes) {
                if (lw.is_cave && !owned_by_other_applied(lw)) {
                    applied_ops.push_back({lw.target, lw.off, lw.on, true});
                }
            }
            for (const auto& lw : c.writes) {
                if (!lw.is_cave && !owned_by_other_applied(lw)) {
                    applied_ops.push_back({lw.target, lw.off, lw.on, false});
                }
            }
        } else {
            // Disable: hooks ONLY (keep cave payloads intact so no returning thread faults).
            for (const auto& lw : c.writes) {
                if (!lw.is_cave && !owned_by_other_applied(lw)) {
                    applied_ops.push_back({lw.target, lw.on, lw.off, false});
                }
            }
        }
        std::string apply_err;
        size_t      quiesced = 0;
        int         attempts = 0;
        if (!apply_ops(applied_ops, next ? nullptr : &c.writes, &apply_err, &quiesced, &attempts)) {
            return {false, false, apply_err.empty() ? "Failed to apply live patch" : apply_err};
        }
        changed_live = true;
        ::printf("[GamePatch] live toggle '%s' -> %s (ops=%zu, quiesced=%zu, attempts=%d)\n",
                 c.info.name.c_str(), next ? "ON" : "OFF", applied_ops.size(), quiesced, attempts);
        ::fflush(stdout);
    }
    std::string error;
    bool file_changed = false;
    if (!SaveSelection(index, next, &error, &file_changed)) {
        if (changed_live) {
            std::vector<PatchOp> rollback_ops;
            for (auto it = applied_ops.rbegin(); it != applied_ops.rend(); ++it) {
                if (it->is_cave) continue;
                rollback_ops.push_back({it->target, it->desired, it->expected, false});
            }
            std::string rb_err;
            (void)apply_ops(rollback_ops, nullptr, &rb_err, nullptr, nullptr);
        }
        ::printf("Game cheat: %s not saved: %s\n", c.info.name.c_str(), error.c_str());
        return {false, false, file_changed ? "The patch file was changed. Restart the game, then try again." : "Could not save."};
    }
    c.info.enabled = next;
    if (changed_live) c.info.applied = next;
    g_live_status = changed_live ?
        "Applied immediately. Selection saved for next launch." :
        "Saved. Restart the game to apply this boot-only change.";
    return {true, changed_live, g_live_status};
}

void RunSmokeTestOnFlip(uint64_t flip) {
    static const bool kEnabled = [] {
        const char* v = std::getenv("KYTY_CHEAT_SMOKE_TEST");
        return v != nullptr && v[0] == '1' && v[1] == '\0';
    }();
    if (!kEnabled) return;
    static std::atomic<bool> s_done {false};
    if (s_done.load(std::memory_order_acquire)) return;
    static std::mutex s_smoke_mutex;
    static int s_stage = 0;
    static std::vector<size_t> s_indices;
    static size_t s_tested_ok = 0;
    static size_t s_live_count = 0;
    static size_t s_total_count = 0;
    std::scoped_lock lock(s_smoke_mutex);
    if (s_done.load(std::memory_order_relaxed)) return;
    if (s_stage == 0 && flip >= 260) {
        const auto cheats = ListCheats();
        s_total_count = cheats.size();
        for (const auto& ch : cheats) {
            if (ch.live) ++s_live_count;
        }
        const char* targets[] = {"Freecam", "Freeze Time", "Infinite Ammo", "No Money Confiscation"};
        for (const char* name : targets) {
            for (size_t i = 0; i < cheats.size(); ++i) {
                if (cheats[i].name == name && cheats[i].live && !cheats[i].enabled) {
                    const auto res = ToggleCheat(i);
                    ::printf("[game-patch-smoke] enable '%s' ok=%d live=%d msg=%s\n",
                             name, res.ok ? 1 : 0, res.live ? 1 : 0, res.message.c_str());
                    ::fflush(stdout);
                    if (res.ok && res.live) {
                        s_indices.push_back(i);
                        ++s_tested_ok;
                    }
                    break;
                }
            }
        }
        s_stage = 1;
    } else if (s_stage == 1 && flip >= 280) {
        size_t restored_ok = 0;
        for (const size_t idx : s_indices) {
            const auto res = ToggleCheat(idx);
            ::printf("[game-patch-smoke] disable idx=%zu ok=%d live=%d msg=%s\n",
                     idx, res.ok ? 1 : 0, res.live ? 1 : 0, res.message.c_str());
            ::fflush(stdout);
            if (res.ok && res.live) ++restored_ok;
        }
        const bool all_ok = (!s_indices.empty() && s_tested_ok == s_indices.size() && restored_ok == s_indices.size());
        ::printf("[game-patch-smoke] live_cheats=%zu/%zu tested=%zu/%zu restored=%zu/%zu ok=%d\n",
                 s_live_count, s_total_count, s_tested_ok, s_indices.size(), restored_ok, s_indices.size(), all_ok ? 1 : 0);
        ::fflush(stdout);
        s_stage = 2;
        s_done.store(true, std::memory_order_release);
    }
}

bool Apply(const std::filesystem::path& plan_path, Program* main_program,
           const std::vector<Program*>& programs) {
    {
        std::scoped_lock lock(g_live_mutex);
        g_plan_path = plan_path;
        g_live_status = "Reading the patches.";
        g_live_cheats.clear();
    }
	Plan        plan;
	std::string error;
	if (!LoadPlan(plan_path, &plan, &error) || !ValidateGame(plan, main_program, &error)) {
        {
            std::scoped_lock lock(g_live_mutex);
            g_live_status = "The patches for this game could not be used.";
        }
		::printf("Game cheat error: %s\n", error.c_str());
		return false;
	}
    if (plan.xml) {
        uint64_t source=0;
        if(!MatchesXml(&plan,*main_program,&source)) {
            ::printf("Game patch: XML validation failed; no writes applied\n");
            for (auto& cheat: plan.cheats) if (cheat.enabled) LeaveOut(&cheat, kOtherCode);
            PublishCheats(plan, nullptr, 0);
            return false;
        }
        if(!ApplyWrites(&plan,*main_program,&error)) return false;
        PublishCheats(plan,main_program,source);
        return true;
    }
    if (plan.strict_rva) {
        if (!TranslateAndValidate(&plan,*main_program,plan.source_base)) {
            ::printf("Game cheat error: exact-RVA plan failed validation; no writes applied\n");
            return false;
        }
        if (plan.writes.empty()) {
            PublishCheats(plan,main_program,plan.source_base);
            return true;
        }
        g_pending_plan=std::make_unique<Plan>(std::move(plan));
        return ApplyPending(main_program) && g_pending_plan==nullptr;
    }
    PublishCheats(plan, nullptr, 0);
	if (plan.writes.empty()) {
		// Every cheat off: nothing to write, but the menu can still switch them live once the module is known. Matched by
		// the original bytes of a cheat, as an enabled one is; nothing is changed here.
		for (auto* program: programs) {
			if (program == nullptr || program->elf == nullptr) continue;
			for (const auto& cheat: plan.cheats) {
				if (cheat.suppressed || cheat.writes.empty()) continue;
				Plan probe       = plan;
				probe.writes     = cheat.writes;
				uint64_t source  = 0;
				const char* why  = nullptr; // (nothing is on, so nothing was refused)
				if (!Matches(&probe, *program, &source, &why)) continue;
				::printf("Game cheat: matched %s with source base 0x%llx (all off)\n", program->file_name.filename().string().c_str(),
				         static_cast<unsigned long long>(source));
				PublishCheats(plan, program, source);
				return true;
			}
		}
		return true;
	}

	g_pending_plan = std::make_unique<Plan>(std::move(plan));
	for (auto* program: programs) {
		if (!ApplyPending(program)) {
			return false;
		}
		if (g_pending_plan == nullptr) {
			return true;
		}
	}
	::printf("Game cheat: waiting for the matching module\n");
	return true;
}

bool ApplyPending(Program* program) {
	uint64_t    source_base = 0;
	const char* refused     = nullptr;
	if (g_pending_plan == nullptr || program == nullptr || program->elf == nullptr) {
		return true;
	}
	if (!Matches(g_pending_plan.get(), *program, &source_base, &refused)) {
		if (refused != nullptr) SayRefused(refused);
		return true;
	}
	::printf("Game cheat: matched %s with source base 0x%llx\n",
	         program->file_name.filename().string().c_str(),
	         static_cast<unsigned long long>(source_base));

	std::string error;
	if (!ApplyWrites(g_pending_plan.get(), *program, &error)) {
		ReleaseCaves(&g_pending_plan->cave_pages);
		g_pending_plan.reset();
		::printf("Game cheat error: %s\n", error.c_str());
		return false;
	}

    PublishCheats(*g_pending_plan, program, source_base);
	for (const auto& name: g_pending_plan->mod_names) {
		::printf("Successfully applied cheat: %s\n", name.c_str());
	}
	g_applied_cave_pages = std::move(g_pending_plan->cave_pages);
	g_pending_plan.reset();
	return true;
}

void Clear() {
    {
        std::scoped_lock lock(g_live_mutex);
        g_live_cheats.clear();
        g_applied_ranges.clear();
        g_plan_path.clear();
        g_live_status = kNoPatches;
    }
	if (g_pending_plan != nullptr) {
		ReleaseCaves(&g_pending_plan->cave_pages);
	}
	g_pending_plan.reset();
	ReleaseCaves(&g_applied_cave_pages);
}

} // namespace Loader::GamePatch

#include "loader/gamePatch.h"

#include "common/assert.h"
#include "common/stringUtils.h"
#include "common/virtualMemory.h"
#include "kernel/memory.h"
#include "loader/elf.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"
#include "libs/controller.h"
#include "graphics/presentation/window/hostInput.h"

#include <Zydis/Zydis.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <iterator>
#include <limits>
#include <mutex>
#include <system_error>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <thread>
#include <chrono>
#include <cmath>
#include <unordered_set>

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
    bool suppressed = false;
    std::vector<Write> writes;
    std::string app_ver;
    std::vector<std::string> conflicts;
};
struct LiveCheat {
    CheatInfo info;
    uint64_t target = 0;
    uint8_t original = 0;
    uint8_t modified = 0;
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
std::string g_live_status = "No JSON cheat plan loaded";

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
        if (plan->title_id == "PPSA38500") {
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
            }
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
	    !Common::EqualNoCase(title_id, plan.title_id) || version != plan.version) {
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
        if (s.p_type != PT_LOAD || s.p_memsz == 0 || rva < s.p_vaddr) continue;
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
	for (auto& write: plan->writes) {
		Translate(program, source_base, write.source_address, &write.target_address);
		if (!IsZero(write.off) &&
		    (!IsInsideProgram(program, write.target_address, write.off.size()) ||
		     std::memcmp(reinterpret_cast<const void*>(write.target_address), write.off.data(),
		                 write.off.size()) != 0)) {
			return false;
		}
	}
	return true;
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

bool MatchesXml(Plan* plan,const Program& program,uint64_t* source_base) {
    if(!Common::EqualNoCase(program.file_name.filename().string(),plan->process)) return false;
    std::string ver;
    if(!SystemContentParamSfoGetString("APP_VER",&ver)) return false;
    *source_base=kConsoleBase;plan->writes.clear();plan->mod_names.clear();
    for(auto& c:plan->cheats) {
        if(!c.enabled) continue;
        if(c.app_ver!=ver && c.app_ver!="mask") return false;
        for(auto& w:c.writes) {
            if(c.app_ver=="mask" && w.pattern.empty()) return false;
            if(!w.pattern.empty()) {
                uint64_t rva=0;int count=0;
                if(!FindPattern(program,w.pattern,&rva,&count)||count!=1) return false;
                const auto off=w.mask_offset;
                if(off<0 && static_cast<uint64_t>(-(off+1))+1>rva) return false;
                if(off>=0 && static_cast<uint64_t>(off)>UINT64_MAX-rva-kConsoleBase) return false;
                w.source_address=kConsoleBase+rva+static_cast<uint64_t>(off);
            }
            if(w.source_address<kConsoleBase || w.source_address-kConsoleBase>=program.mapped_size) return false;
            Translate(program,kConsoleBase,w.source_address,&w.target_address);
            if(!StrictWriteRange(program,w)) return false;
            // XML cannot authorize writes to executable alignment padding.
            const auto rva=w.target_address-program.base_vaddr;
            bool backed=false;
            const auto* eh=program.elf->GetEhdr();const auto* ph=program.elf->GetPhdr();
            for(unsigned i=0;i<eh->e_phnum;++i) {
                if(ph[i].p_type==PT_LOAD && rva>=ph[i].p_vaddr && rva-ph[i].p_vaddr<=ph[i].p_filesz && w.on.size()<=ph[i].p_filesz-(rva-ph[i].p_vaddr)) backed=true;
            }
            if(!backed) return false;
            w.off.assign(reinterpret_cast<const uint8_t*>(w.target_address),reinterpret_cast<const uint8_t*>(w.target_address)+w.on.size());
            bool duplicate=false;
            for(const auto& old:plan->writes) {
                if(old.target_address==w.target_address && old.on==w.on && old.off==w.off) {duplicate=true;break;}
                if(old.target_address<w.target_address+w.on.size() && w.target_address<old.target_address+old.on.size()) return false;
            }
            if(!duplicate)plan->writes.push_back(w);
        }
        plan->mod_names.push_back(c.name);
    }
    return true;
}
bool Matches(Plan* plan, const Program& program, uint64_t* source_base) {
    if(plan->xml) return MatchesXml(plan,program,source_base);
    if (plan->strict_rva) {
        if (!Common::EqualNoCase(program.file_name.filename().string(),plan->process)) return false;
        *source_base=plan->source_base;
        return TranslateAndValidate(plan,program,*source_base);
    }
	const auto anchor = std::find_if(plan->writes.begin(), plan->writes.end(),
	                                 [](const Write& write) { return !IsZero(write.off); });
	if (anchor == plan->writes.end() || program.mapped_size < anchor->off.size()) {
		return false;
	}

	const auto* ehdr = program.elf->GetEhdr();
	const auto* phdr = program.elf->GetPhdr();
	for (Elf64_Half index = 0; index < ehdr->e_phnum; index++) {
		const auto& segment = phdr[index];
		if ((segment.p_type != PT_LOAD && segment.p_type != PT_OS_RELRO) ||
		    segment.p_filesz < anchor->off.size()) {
			continue;
		}

		const auto* begin = reinterpret_cast<const uint8_t*>(program.base_vaddr + segment.p_vaddr);
		const auto* end   = begin + segment.p_filesz;
		for (auto* current = begin; current < end;) {
			const auto* found = std::search(current, end, anchor->off.begin(), anchor->off.end());
			if (found == end) {
				break;
			}
			const auto rva = static_cast<uint64_t>(found - begin) + segment.p_vaddr;
			if (anchor->source_address >= rva) {
				*source_base = anchor->source_address - rva;
				if (TranslateAndValidate(plan, program, *source_base)) {
					return true;
				}
			}
			current = found + 1;
		}
	}
	return false;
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

// Called only after the loader has matched and translated the current module.
// Runtime toggling is restricted to exactly one changed instruction byte,
// with all other bytes checked and the module mapping verified.
void PublishCheats(const Plan& plan, const Program* program, uint64_t source_base) {
    std::vector<LiveCheat> items;
    std::vector<AppliedRange> ranges;
    for (const auto& entry : plan.cheats) {
        LiveCheat c;
        c.info.name = entry.name;
        c.conflicts = entry.conflicts;
        c.info.enabled = entry.enabled;
        c.info.applied = entry.enabled && !entry.suppressed && program != nullptr;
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
        bool shares_write = false;
        for (const auto& w: entry.writes) for (const auto& other: plan.cheats) {
            if (&other == &entry) continue;
            for (const auto& ow: other.writes) {
                if (w.pattern.empty() && ow.pattern.empty() &&
                    w.source_address < ow.source_address + ow.on.size() &&
                    ow.source_address < w.source_address + w.on.size()) shares_write = true;
            }
        }
        if (program && !entry.suppressed && !plan.restart_only && !shares_write && entry.writes.size() == 1) {
            const auto& w = entry.writes.front();
            uint64_t target = 0;
            Translate(*program, source_base, w.source_address, &target);
            if (IsInsideProgram(*program, target, w.off.size())) {
                size_t changed = w.off.size();
                for (size_t k = 0; k < w.off.size(); ++k) {
                    if (w.off[k] != w.on[k]) {
                        if (changed != w.off.size()) { changed = w.off.size(); break; }
                        changed = k;
                    }
                }
                if (changed < w.off.size() &&
                    std::memcmp(reinterpret_cast<const void*>(target),
                                entry.enabled ? w.on.data() : w.off.data(),
                                w.off.size()) == 0) {
                    c.info.live = true;
                    c.target = target + changed;
                    c.original = w.off[changed];
                    c.modified = w.on[changed];
                }
            }
        }
        items.push_back(std::move(c));
    }
    std::scoped_lock lock(g_live_mutex);
    g_live_cheats = std::move(items);
    g_applied_ranges = std::move(ranges);
    g_live_status = program ? "Matched game; code-hook changes require a restart" : "Cheat plan loaded; waiting for a matching game module";
}

bool SaveSelection(size_t index, bool enabled, std::string* error) {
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
        return Fail(error, "Cheat plan changed externally; relaunch to reload it");
    }
    auto& entry = json["mods"][index];
    if (!entry.is_object() || !entry.contains("name") ||
        entry["name"].get<std::string>() != g_live_cheats[index].info.name) {
        return Fail(error, "Cheat order changed externally; relaunch to reload");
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
        return {false, false, "No cheat at this position"};
    auto& c = g_live_cheats[index];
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
    bool changed_live = false;
    if (c.info.live) {
        // x86 instruction-byte replacement is atomic. Reject unexpected
        // bytes; never rewrite a live multi-byte jump or release its code cave.
        auto& byte = *reinterpret_cast<uint8_t*>(c.target);
        std::atomic_ref<uint8_t> atomic_byte(byte);
        uint8_t expected = c.info.applied ? c.modified : c.original;
        const uint8_t desired = next ? c.modified : c.original;
        if (!atomic_byte.compare_exchange_strong(expected, desired,
                    std::memory_order_seq_cst)) {
            return {false, false, "Guest code changed; refusing an unsafe live write"};
        }
        if (!Common::VirtualMemory::FlushInstructionCache(c.target, 1)) {
            uint8_t rollback = desired;
            (void)atomic_byte.compare_exchange_strong(rollback,
                 c.info.applied ? c.modified : c.original);
            return {false, false, "Instruction-cache refresh failed"};
        }
        changed_live = true;
    }
    std::string error;
    if (!SaveSelection(index, next, &error)) {
        if (changed_live) {
            auto& byte = *reinterpret_cast<uint8_t*>(c.target);
            std::atomic_ref<uint8_t> atomic_byte(byte);
            uint8_t rollback = next ? c.modified : c.original;
            (void)atomic_byte.compare_exchange_strong(rollback,
                c.info.applied ? c.modified : c.original);
            (void)Common::VirtualMemory::FlushInstructionCache(c.target, 1);
        }
        return {false, false, error};
    }
    c.info.enabled = next;
    if (changed_live) c.info.applied = next;
    g_live_status = changed_live ?
        "Applied immediately. Selection saved for next launch." :
        "Saved. Restart the game to apply this code-hook change.";
    return {true, changed_live, g_live_status};
}

namespace {

// --- Guest tuning patcher (mnk-mod Tuning port): disables look slew/snap and
// edge-ramp accel thresholds for PPSA38500 v01.002.001 at runtime.
// Signature-gated: does nothing on any other build.
std::atomic<bool> g_tuner_started{false};

bool TunerRangeAccessible(uint64_t addr, size_t size, bool require_write) {
	if (addr < 0x10000ull || size == 0 || addr > UINT64_MAX - size) return false;
	uint64_t       cur = addr;
	const uint64_t end = addr + size;
	while (cur < end) {
		Libs::LibKernel::Memory::VirtualQueryInfo info{};
		if (Libs::LibKernel::Memory::KernelVirtualQuery(
		        reinterpret_cast<const void*>(cur), 0, &info, sizeof(info)) != 0) {
			return false;
		}
		if (!info.is_committed || info.end <= cur) return false;
		const bool readable = (info.protection & 0x5) != 0;
		const bool writable = (info.protection & 0x2) != 0;
		if (!readable || (require_write && !writable)) return false;
		cur = static_cast<uint64_t>(info.end);
	}
	return true;
}

bool TunerRead(uint64_t addr, void* dst, size_t size) {
	if (!TunerRangeAccessible(addr, size, false)) return false;
	std::memcpy(dst, reinterpret_cast<const void*>(addr), size);
	return true;
}

bool TunerWrite(uint64_t addr, const void* src, size_t size) {
	if (!TunerRangeAccessible(addr, size, true)) return false;
	std::memcpy(reinterpret_cast<void*>(addr), src, size);
	Common::VirtualMemory::FlushInstructionCache(addr, size);
	return true;
}

template <typename T>
bool TunerReadT(uint64_t addr, T* out) {
	return TunerRead(addr, out, sizeof(T));
}

template <typename T>
bool TunerWriteT(uint64_t addr, const T& val) {
	return TunerWrite(addr, &val, sizeof(T));
}

constexpr uint64_t TUNER_ACCEL_TP_OFF = 0xB1690C0;
constexpr uint64_t TUNER_ACCEL_FP_OFF = 0xB169508;
constexpr uint64_t TUNER_POOL_OFF     = 0xAE76D78;
constexpr uint64_t TUNER_CONST1000_OFF = 0x9AAA4B0;

bool TunerIsLookInputVtable(uint64_t off) {
	return off == 0xA2F9230 || off == 0xA2F92D0 || off == 0xA2F9370 || off == 0xA2F8430;
}

bool TunerIsLookMetaVtable(uint64_t off) {
	return off == 0xA2EA4D8 || off == 0xA2EA498;
}

void GuestTuningPatcher(uint64_t base, uint64_t mapped_size) {
	const auto in_module = [mapped_size](uint64_t off, size_t sz) {
		return off < mapped_size && sz <= mapped_size - off;
	};
	if (base == 0 || !in_module(TUNER_ACCEL_TP_OFF, 4) || !in_module(TUNER_CONST1000_OFF, 4)) {
		return;
	}
	const auto nearf = [](float a, float b) { return std::fabs(a - b) < 0.01f; };
	bool       sig   = false;
	for (int i = 0; i < 720 && !sig; i++) {
		float tp = 0.0f, fp = 0.0f, c1000 = 0.0f;
		if (TunerReadT(base + TUNER_ACCEL_TP_OFF, &tp) && TunerReadT(base + TUNER_ACCEL_FP_OFF, &fp) &&
		    TunerReadT(base + TUNER_CONST1000_OFF, &c1000) && nearf(tp, 0.925f) && nearf(fp, 0.9f) &&
		    nearf(c1000, 1000.0f)) {
			sig = true;
		} else {
			std::this_thread::sleep_for(std::chrono::milliseconds(250));
		}
	}
	if (!sig) {
		std::fprintf(stderr, "[guest-tuner] signature mismatch; disabled\n");
		return;
	}
	std::fprintf(stderr, "[guest-tuner] signature ok; applying camera tuning patches\n");
	std::unordered_set<uint64_t> patched_params, patched_metas;
	bool                         slew_off_set = false;
	bool                         scale_done    = false;
	bool                         scale_alogged = false;
	bool                         prev_vehicle   = false;
	auto                         next_scan    = std::chrono::steady_clock::now();
	for (;;) {
		for (const uint64_t off : {TUNER_ACCEL_TP_OFF, TUNER_ACCEL_FP_OFF}) {
			float cur = 0.0f;
			const float two = 2.0f;
			if (TunerReadT(base + off, &cur) && !nearf(cur, two)) {
				TunerWriteT(base + off, two);
			}
		}
		{
			uint32_t acount2 = 0;
			uint64_t arr2    = 0;
			if (TunerReadT(base + 0xD7B30EC, &acount2) && TunerReadT(base + 0xD7B30EC + 4, &arr2) &&
			    acount2 == 699 && arr2 != 0) {
				const auto action_active = [&](uint32_t index, uint32_t hash) {
					const uint64_t act = arr2 + static_cast<uint64_t>(index) * 0x160;
					uint32_t       id = 0, flags = 0;
					uint16_t       own = 0;
					if (!TunerReadT(act + 0x128, &id) || !TunerReadT(act + 0x12C, &own) ||
					    !TunerReadT(act + 0x158, &flags)) {
						return -1;
					}
					if (id != hash || own != index) return -1;
					return (flags & 2u) != 0 ? 1 : 0;
				};
				const int v = action_active(238, 0x5B9FD4E2u);
				const int p = action_active(249, 0x8FD015D8u);
				if (v >= 0 && p >= 0) {
					const bool veh = (v != 0 && p != 0);
					if (veh != prev_vehicle) {
						prev_vehicle = veh;
						Libs::Controller::SetInVehicle(veh);
						Libs::Graphics::HostInputVehicleChanged(veh);
						std::fprintf(stderr, "[guest-tuner] vehicle=%d\n", veh ? 1 : 0);
					}
				}
			}
		}
		if (std::chrono::steady_clock::now() >= next_scan) {
			next_scan = std::chrono::steady_clock::now() + std::chrono::seconds(30);
			std::unordered_set<uint64_t> cameras, metas;
			uint64_t                   pool_ptr = 0;
			struct PoolHead {
				uint64_t base_addr;
				uint32_t elem_size;
				uint32_t count;
			};
			PoolHead head{};
			if (TunerReadT(base + TUNER_POOL_OFF, &pool_ptr) && pool_ptr != 0 &&
			    TunerRead(pool_ptr, &head, sizeof(head)) && head.elem_size >= 0x60 &&
			    head.elem_size <= 0x10000 && head.count > 0 && head.count <= 200000 &&
			    head.base_addr != 0) {
				for (uint32_t i = 0; i < head.count; i++) {
					const uint64_t elem = head.base_addr + static_cast<uint64_t>(i) * head.elem_size;
					uint64_t       vt   = 0;
					if (!TunerReadT(elem, &vt)) break;
					if (!TunerIsLookInputVtable(vt - base)) continue;
					uint64_t meta = 0, owner = 0;
					TunerReadT(elem + 0x48, &meta);
					TunerReadT(elem + 0x58, &owner);
					if (owner != 0) cameras.insert(owner);
					if (meta != 0) {
						uint64_t mvt = 0;
						if (TunerReadT(meta, &mvt) && TunerIsLookMetaVtable(mvt - base)) {
							metas.insert(meta);
						}
					}
				}
			}
			for (const uint64_t meta : metas) {
				uint8_t snap = 0;
				if (TunerReadT(meta + 0x3C, &snap) && snap != 0) {
					const uint8_t zero = 0;
					if (TunerWriteT(meta + 0x3C, zero)) patched_metas.insert(meta);
				} else if (snap == 0) {
					patched_metas.insert(meta);
				}
			}
			for (const uint64_t cam : cameras) {
				uint32_t count = 0;
				uint64_t arr   = 0;
				if (!TunerReadT(cam + 476, &count) || !TunerReadT(cam + 480, &arr) || arr == 0 ||
				    count == 0 || count > 1024) {
					continue;
				}
				for (uint32_t j = 0; j < count; j++) {
					uint64_t param = 0;
					if (!TunerReadT(arr + static_cast<uint64_t>(j) * 8, &param) || param == 0) continue;
					uint64_t pvt = 0;
					uint32_t pid = 0;
					if (!TunerReadT(param, &pvt) || !TunerReadT(param + 24, &pid)) continue;
					if (pvt - base != 0x9FB0C00 || pid != 58) continue;
					const uint64_t target = base + TUNER_CONST1000_OFF;
					uint64_t       p1 = 0, p2 = 0;
					TunerReadT(param + 0x68, &p1);
					TunerReadT(param + 0x70, &p2);
					if (p1 == target && p2 == target) {
						patched_params.insert(param);
						continue;
					}
					if (TunerWriteT(param + 0x68, target) && TunerWriteT(param + 0x70, target)) {
						patched_params.insert(param);
					}
				}
			}
			if (!patched_params.empty() && !slew_off_set) {
				Libs::Controller::SetGuestSlewOff(true);
				slew_off_set = true;
				std::fprintf(stderr, "[guest-tuner] slew off on %zu cameras, snap off on %zu inputs\n",
				             patched_params.size(), patched_metas.size());
			}

			if (!scale_done) {
				uint32_t acount = 0;
				uint64_t arr    = 0;
				if (TunerReadT(base + 0xD7B30EC, &acount) && TunerReadT(base + 0xD7B30EC + 4, &arr) &&
				    acount == 699 && arr != 0) {
					struct LookAction { uint32_t index; uint32_t id; };
					const LookAction look[2] = {{390, 0xA987235Fu}, {637, 0xD2047988u}};
					int              found   = 0;
					for (const auto& la : look) {
						const uint64_t act = arr + static_cast<uint64_t>(la.index) * 0x160;
						uint32_t       id  = 0;
						if (!TunerReadT(act + 0x128, &id) || id != la.id) continue;
						float sc = 0.0f;
						if (!TunerReadT(act + 0x110, &sc)) continue;
						if (sc == 4.0f) {
							found++;
						} else if (sc == 1.0f) {
							const float four = 4.0f;
							if (TunerWriteT(act + 0x110, four)) found++;
						}
					}
					if (found >= 2) {
						Libs::Controller::SetGuestActionScale(4.0);
						scale_done = true;
						std::fprintf(stderr, "[guest-tuner] action scale 4.0 applied (%d look actions)\n", found);
					}
					if (!scale_done && !scale_alogged) {
						scale_alogged = true;
						std::fprintf(stderr, "[guest-tuner] action scale not applied (count=%u found=%d)\n", acount, found);
					}
				}
			}
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(250));
	}
}

} // namespace

void StartGuestTuningPatcher(uint64_t base_vaddr, uint64_t mapped_size) {
	if (g_tuner_started.exchange(true)) {
		return;
	}
	std::thread([base_vaddr, mapped_size] { GuestTuningPatcher(base_vaddr, mapped_size); }).detach();
}

bool Apply(const std::filesystem::path& plan_path, Program* main_program,
           const std::vector<Program*>& programs) {
    {
        std::scoped_lock lock(g_live_mutex);
        g_plan_path = plan_path;
        g_live_status = "Reading JSON cheat plan";
        g_live_cheats.clear();
    }
	Plan        plan;
	std::string error;
	if (!LoadPlan(plan_path, &plan, &error) || !ValidateGame(plan, main_program, &error)) {
        {
            std::scoped_lock lock(g_live_mutex);
            g_live_status = "Cheat loading failed: " + error;
        }
		::printf("Game cheat error: %s\n", error.c_str());
		return false;
	}
    if (plan.xml) {
        uint64_t source=0;
        if(!MatchesXml(&plan,*main_program,&source)) {
            ::printf("Game patch: XML validation failed; no writes applied\n");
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
	uint64_t source_base = 0;
	if (g_pending_plan == nullptr || program == nullptr || program->elf == nullptr ||
	    !Matches(g_pending_plan.get(), *program, &source_base)) {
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
        g_live_status = "No JSON cheat plan loaded";
    }
	if (g_pending_plan != nullptr) {
		ReleaseCaves(&g_pending_plan->cave_pages);
	}
	g_pending_plan.reset();
	ReleaseCaves(&g_applied_cave_pages);
}

} // namespace Loader::GamePatch

#pragma once

// The executables that pssrUnlock.h opens, one file each: title-profiles/<title id>-<version>.pssr.json (the README there names the fields).
// The launcher and the Decky plugin look for the same files. Without one there is no such way for that executable. A file with a field
// missing, of another type or out of range is not used at all, and `problem` names the field: these are addresses that Kyty writes to.

#include "common/shippedFile.h"
#include "loader/pssrUnlock.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <utility>

namespace Loader::PssrUnlock {

struct Entry {
	std::unique_ptr<const Title> title; // null: no file, or one that cannot be used
	std::string                  problem;
};

// The fields of a file. The first that is not as it has to be is kept, and the file is read on with zeros.
class EntryFields {
public:
	using Json = nlohmann::json;

	const Json& Of(const Json& object, const char* key) {
		static const Json none;
		if (object.is_object()) {
			if (const auto it = object.find(key); it != object.end()) return *it;
		}
		Bad(key);
		return none;
	}
	// A number, or an address as "0x...", from `least` to `most`.
	uint32_t Number(const Json& value, const char* name, uint64_t least, uint64_t most) {
		uint64_t v  = 0;
		bool     ok = value.is_number_unsigned();
		if (ok) {
			v = value.get<uint64_t>();
		} else if (value.is_string() && value.get_ref<const std::string&>().starts_with("0x")) {
			const char* text = value.get_ref<const std::string&>().c_str();
			char*       end  = nullptr;
			v                = std::strtoull(text, &end, 16);
			ok               = *end == '\0' && end > text + 2;
		}
		if (ok && v >= least && v <= most) return static_cast<uint32_t>(v);
		Bad(name);
		return 0;
	}
	uint32_t Number(const Json& value, uint64_t least, uint64_t most, const char* key) { return Number(Of(value, key), key, least, most); }
	void     Pair(const Json& object, const char* key, uint64_t least, uint64_t most, uint32_t* a, uint32_t* b) {
		const Json& pair = List(object, key, 2, 2);
		if (pair.size() != 2) return;
		*a = Number(pair[0], key, least, most);
		*b = Number(pair[1], key, least, most);
	}
	const Json& List(const Json& object, const char* key, size_t least, size_t most) {
		static const Json empty = Json::array();
		const Json&       list  = Of(object, key);
		if (list.is_array() && list.size() >= least && list.size() <= most) return list;
		Bad(key);
		return empty;
	}
	std::string Text(const Json& object, const char* key) {
		const Json& value = Of(object, key);
		if (value.is_string()) return value.get<std::string>();
		Bad(key);
		return {};
	}
	bool Flag(const Json& object, const char* key) {
		const Json& value = Of(object, key);
		if (!value.is_boolean()) Bad(key);
		return value.is_boolean() && value.get<bool>();
	}
	// 1 to 8 bytes as hex digits.
	uint8_t Bytes(const Json& object, const char* key, uint8_t (&out)[8]) {
		const std::string text = Text(object, key);
		if (text.empty() || text.size() % 2 != 0 || text.size() > 16 || text.find_first_not_of("0123456789abcdef") != std::string::npos) {
			Bad(key);
			return 0;
		}
		for (size_t i = 0; i < text.size() / 2; i++) out[i] = static_cast<uint8_t>(std::strtoul(text.substr(i * 2, 2).c_str(), nullptr, 16));
		return static_cast<uint8_t>(text.size() / 2);
	}
	void Bad(const char* what) {
		if (problem.empty()) problem = std::string("the field \"") + what + "\" is missing or not as it has to be";
	}

	std::string problem;
};

inline Entry ReadEntry(const std::filesystem::path& file) {
	using Json = nlohmann::json;
	std::ifstream in(file, std::ios::binary);
	const Json    root = Json::parse(in, nullptr, false);
	if (!root.is_object()) return {nullptr, "it is not a JSON object"};
	EntryFields f;
	Title       t;
	if (f.Text(root, "schema") != "kyty-pssr-route") f.Bad("schema");
	(void)f.Number(root, 1, 1, "schema_version");
	const Json& game = f.Of(root, "game");
	t.title_id       = f.Text(game, "title_id");
	t.app_ver        = f.Text(game, "version");
	(void)f.Flag(root, "without_profile"); // (the launcher's)

	// Every address lies in the image, what is changed or compared in the code.
	constexpr uint64_t kMost = 0xffffffffu;
	t.text_filesz            = f.Number(root, 0x1000, kMost, "code_bytes");
	t.min_mapped             = f.Number(root, t.text_filesz, kMost, "image_bytes");
	const uint64_t code      = t.text_filesz > 64 ? t.text_filesz - 64 : 0; // (nothing here is longer)
	const uint64_t image     = t.min_mapped > 4 ? t.min_mapped - 4 : 0;
	for (const Json& span: f.List(root, "unchanged", 1, 64)) {
		t.intact.push_back({f.Number(span, 0, code, "at"), f.Number(span, 1, 64, "bytes")});
	}
	const Json& blocks = f.Of(root, "blocks");
	// (0: the game is asked for no memory at all. PPSA26344 keeps the blocks in a table of 67 entries.)
	t.shared_blocks    = f.Number(blocks, 0, 1024, "shared");
	t.context_blocks   = f.Number(blocks, 0, 1024, "context");
	t.blocks_apart     = f.Flag(blocks, "apart");
	if (root.contains("auto_exposure")) t.auto_exposure = f.Flag(root, "auto_exposure");
	f.Pair(root, "output", 1, 16384, &t.output_w, &t.output_h);
	const Json& lines  = f.Of(root, "render_lines");
	t.min_render_h     = f.Number(lines, 1, t.output_h, "min");
	t.max_render_h     = f.Number(lines, t.min_render_h, t.output_h, "max");
	t.default_render_h = f.Number(lines, t.min_render_h, t.max_render_h, "default");

	const std::string size = f.Text(root, "render_size");
	t.title_render_size    = size == "game";
	if (!t.title_render_size) {
		if (size != "scale_load") f.Bad("render_size");
		const Json& load = f.Of(root, "scale_load");
		t.scale_site     = f.Number(load, 0, code, "at");
		t.scale_resume   = f.Number(load, 0, code, "resume");
		if (std::array<uint8_t, 16> none; !ScaleLoad(0, t.scale_site, t.scale_resume, &none)) f.Bad("resume");
		const Json& r = f.Of(root, "renderer");
		t.support     = f.Number(r, 0, image, "support");
		t.support_bit = f.Number(r, 1, kMost, "support_bit");
		t.mode        = f.Number(r, 0, image, "mode");
		t.mode_value  = f.Number(r, 0, kMost, "mode_value");
		f.Pair(r, "render", 0, image, &t.render_w, &t.render_h);
		f.Pair(r, "post", 0, image, &t.post_w, &t.post_h);
		f.Pair(r, "display", 0, image, &t.display_w, &t.display_h);
		t.pool       = f.Number(r, 0, image, "pool");
		t.pool_pages = f.Number(r, 1, kMost, "pool_pages");
	}
	// What opens it: compares of the SoC byte, or patches.
	if (root.contains("compares")) {
		t.soc = f.Number(root, 0, image, "soc");
		for (const Json& at: f.List(root, "compares", 1, 256)) t.sites.push_back(f.Number(at, "compares", 0, code));
	}
	if (root.contains("patches")) {
		for (const Json& patch: f.List(root, "patches", 1, 64)) {
			Title::Patch p;
			p.rva = f.Number(patch, 0, code, "at");
			p.len = f.Bytes(patch, "from", p.from);
			if (f.Bytes(patch, "to", p.to) != p.len) f.Bad("to");
			t.patches.push_back(p);
		}
	}
	if (t.sites.empty() && t.patches.empty()) f.Bad("compares");
	if (!f.problem.empty()) return {nullptr, f.problem};
	return {std::make_unique<const Title>(std::move(t)), {}};
}

// The entry of an executable, from its file, read at the first question for it and kept (a process has one game); what is wrong with the file
// is in the log and in *problem. KYTY_TITLE_PROFILES_DIR names another folder (the tests).
inline const Title* Find(const char* title_id, const char* app_ver, std::string* problem = nullptr) {
	static std::mutex mutex;
	static auto&      kept = *new std::map<std::string, Entry>;
	const std::string name = std::string(title_id) + "-" + app_ver + ".pssr.json";
	std::lock_guard   lock(mutex);
	auto              it = kept.find(name);
	if (it == kept.end()) {
		Entry entry;
		if (const auto file = Common::ShippedFile("title-profiles", "KYTY_TITLE_PROFILES_DIR", name); !file.empty()) {
			entry = ReadEntry(file);
			if (entry.title != nullptr && (entry.title->title_id != title_id || entry.title->app_ver != app_ver)) {
				entry = {nullptr, "it is for another executable than its name says"};
			}
			if (entry.title == nullptr) std::fprintf(stderr, "[pssr-base] %s cannot be used: %s\n", file.string().c_str(), entry.problem.c_str());
		}
		it = kept.emplace(name, std::move(entry)).first;
	}
	if (problem != nullptr) *problem = it->second.problem;
	return it->second.title.get();
}

} // namespace Loader::PssrUnlock

#include "loader/padGlyphs.h"

#include "loader/gfxAbc.h"
#include "loader/gfxMovie.h"

#include <cctype>
#include <cstring>
#include <set>

// The parts of the switch that need no running game (recipe, checks, archive build); padGlyphsRuntime.cpp holds the
// rest. Tests: tests/PadGlyphsTests.cpp.
namespace Loader::PadGlyphs {

namespace {

bool Fail(std::string* error, const std::string& message) {
	if (error != nullptr) *error = message;
	return false;
}

const char* const kTags[] = {"Ps5", "Xbx", "Stm", "Nsw"};

bool IsTag(const char* p) {
	for (const char* t: kTags)
		if (std::memcmp(p, t, 3) == 0) return true;
	return false;
}

bool IsLowerTag(const char* p) {
	for (const char* t: kTags) {
		char l[3] = {static_cast<char>(std::tolower(static_cast<unsigned char>(t[0]))), t[1], t[2]};
		if (std::memcmp(p, l, 3) == 0) return true;
	}
	return false;
}

// lea rsi,[rip+X] at `at` pointing at `target`
bool LeaTo(const Reader& read, uint64_t at, uint64_t target) {
	uint8_t b[7];
	if (!read(at, b, 7) || b[0] != 0x48 || b[1] != 0x8d || b[2] != 0x35) return false;
	int32_t d = 0;
	std::memcpy(&d, b + 3, 4);
	return at + 7 + static_cast<int64_t>(d) == target;
}

struct SetName {
	const char* tag;
	const char* stock;
};
const SetName kSets[] = {{"xbx", "xbox"}, {"stm", "steamcontroller"}, {"nsw", "switchpro"}};

} // namespace

const char* Tag(Pad pad) { return kTags[static_cast<int>(pad)]; }

const char* Name(Pad pad) {
	static const char* const names[] = {"PlayStation", "Xbox", "Steam Controller", "Switch Pro"};
	return names[static_cast<int>(pad)];
}

Choice ParseChoice(const char* value) {
	Choice      c;
	std::string v = value != nullptr ? value : "";
	for (auto& ch: v) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
	if (v == "0" || v == "off") return c;
	c.on = true;
	if (v.empty() || v == "1" || v == "auto") c.follow = true;
	else if (v == "ps")
		c.pad = Pad::Ps;
	else if (v == "xbox")
		c.pad = Pad::Xbox;
	else if (v == "steam")
		c.pad = Pad::Steam;
	else if (v == "switch")
		c.pad = Pad::Switch;
	else
		c.on = false, c.valid = false;
	return c;
}

const char* ChoiceValue(const Choice& c) {
	if (!c.on) return "0";
	if (c.follow) return "auto";
	switch (c.pad) {
		case Pad::Xbox: return "xbox";
		case Pad::Steam: return "steam";
		case Pad::Switch: return "switch";
		default: return "ps";
	}
}

std::string NormalizeGuestPath(const std::string& path) {
	std::vector<std::string> parts;
	size_t                   p = 0;
	while (p <= path.size()) {
		size_t      s   = path.find('/', p);
		std::string seg = path.substr(p, s == std::string::npos ? std::string::npos : s - p);
		if (!seg.empty() && seg != ".") parts.push_back(seg);
		if (s == std::string::npos) break;
		p = s + 1;
	}
	std::string out;
	for (const auto& s: parts) out += "/" + s;
	return out.empty() ? "/" : out;
}

const Recipe& Ppsa38500V01002001() {
	// Addresses: the user's eboot (design-pad-glyphs.md, P0d-P0h; ISSUES.md 2026-12-17/18). The signature skip is the
	// 6 bytes of Cralant's zip (jz -> jmp).
	static const Recipe r {
	    "PPSA38500",
	    "01.002.001",
	    "/app0/data_concat.rpf",
	    921366864,
	    3145856,
	    "/app0/data/data/ui/scaleform/scaleform_platform_ps5.rpf",
	    3,
	    {4, 5, 6},
	    Rpf9::Ppsa38500V010020001(),
	    {0x8e1285, {0x0f, 0x84, 0xdc, 0x00, 0x00, 0x00}, {0xe9, 0xdd, 0x00, 0x00, 0x00, 0x90}},
	    0x9c694e6,
	    0x37a7eb2,
	    0x9c5220f,
	    0x3488be5,
	    // Settings picture: ETPF header (8 KiB, two texture descriptors: 64x64 and 1024x512 BC7), then the 1024x512
	    // picture in 64 KiB tiles; the rest of the file stays the game's (as in Cralant's Steam Controller file).
	    {"/app0/data/ttdb/ui/platform.ttpf", 790528, 8192, 524288,
	     {0x45, 0x54, 0x50, 0x46, 0x70, 0x02, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x30, 0x00, 0x00, 0x00,
	      0x3f, 0xc0, 0x0f, 0x10, 0x10, 0x03, 0x20, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	      0xff, 0xc3, 0x7f, 0x00, 0x11, 0x03, 0x20, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
	};
	return r;
}

bool CheckPicture(const Recipe& r, const uint8_t* head, size_t head_size, uint64_t file_size, std::string* why) {
	const auto& p = r.picture;
	if (file_size != p.file_size) return Fail(why, "picture file size differs");
	if (head_size < p.head.size() || std::memcmp(head, p.head.data(), p.head.size()) != 0) return Fail(why, "picture file header differs");
	if (p.offset < p.head.size() || p.offset + p.size > p.file_size) return Fail(why, "picture range outside the file");
	return true;
}

bool CheckExecutable(const Recipe& r, const Reader& read, std::string* why) {
	const auto& s = r.signature_skip;
	std::vector<uint8_t> now(s.off.size());
	if (!read(s.at, now.data(), now.size()) || (now != s.off && now != s.on)) return Fail(why, "signature check bytes differ");
	char os[4];
	if (!read(r.os_name, os, 4) || !IsTag(os) || os[3] != 0) return Fail(why, "platform name differs");
	uint8_t mov[5];
	if (!LeaTo(read, r.os_ref, r.os_name) || !read(r.os_ref + 7, mov, 5) || std::memcmp(mov, "\xba\x03\x00\x00\x00", 5) != 0)
		return Fail(why, "code loading the platform name differs");
	char       name[40];
	const char tail[] = ".input_icons.Main_Button_%d";
	if (!read(r.icon_name, name, 40) || std::memcmp(name, "platform_", 9) != 0 || !IsLowerTag(name + 9) ||
	    std::memcmp(name + 12, tail, sizeof(tail)) != 0)
		return Fail(why, "icon class name differs");
	if (!LeaTo(read, r.icon_ref, r.icon_name)) return Fail(why, "code loading the icon class name differs");
	return true;
}

std::vector<std::string> GlyphNames() {
	std::set<std::string> names;
	for (const auto& s: kSets) {
		GfxMovie::GlyphSet set;
		std::string        e;
		if (!GfxMovie::StockGlyphSet(s.stock, &set, &e)) continue;
		for (const auto& [n, spec]: set)
			for (const auto& name: spec.names) names.insert(name);
	}
	return {names.begin(), names.end()};
}

uint64_t Fnv(const void* data, size_t size, uint64_t h) {
	const auto* p = static_cast<const uint8_t*>(data);
	for (size_t i = 0; i < size; i++) {
		h ^= p[i];
		h *= 0x100000001b3ull;
	}
	return h;
}

bool BuildArchive(const Recipe& r, const std::vector<uint8_t>& nested, const Rpf9::Keys& keys, const GfxSvg::SvgSource& svg,
                  std::vector<uint8_t>* out, std::string* error) {
	std::vector<uint8_t> plain;
	if (nested.size() != r.nested_size || nested.size() < 4 || std::memcmp(nested.data(), "9FPR", 4) != 0) // "RPF9" as a little-endian word
		return Fail(error, "prompt archive: not where the recipe says");
	if (!Rpf9::MakePlain(nested, keys, &plain, error)) return false;
	std::vector<Rpf9::Entry> entries;
	if (!Rpf9::ListEntries(plain, &entries, error)) return false;
	auto contents = [&](int i, std::vector<uint8_t>* b) {
		if (i < 0 || static_cast<size_t>(i) >= entries.size()) return Fail(error, "prompt archive: entry missing");
		const auto& e = entries[static_cast<size_t>(i)];
		if (e.resource || e.encrypted || e.chunked || e.stored < e.size || e.offset + e.size > plain.size())
			return Fail(error, "prompt archive: entry " + std::to_string(i) + " is not a stored file");
		b->assign(plain.begin() + static_cast<std::ptrdiff_t>(e.offset), plain.begin() + static_cast<std::ptrdiff_t>(e.offset + e.size));
		return true;
	};
	std::vector<uint8_t> icons, movie;
	if (!contents(r.icon_entry, &icons)) return false;
	std::vector<GfxMovie::PlatformSet> sets;
	for (const auto& s: kSets) {
		GfxMovie::PlatformSet p;
		p.tag = s.tag;
		if (!GfxMovie::StockGlyphSet(s.stock, &p.glyphs, error)) return false;
		sets.push_back(std::move(p));
	}
	if (!GfxMovie::AddPlatformGlyphSets(icons, sets, svg, &movie, error)) return false;
	std::vector<uint8_t> cur;
	if (!Rpf9::ReplaceEntry(plain, static_cast<size_t>(r.icon_entry), movie, &cur, error)) return false;
	for (int i: r.ui_entries) {
		std::vector<uint8_t> ui, abc, patched, next;
		GfxAbc::AbcTag       tag;
		int                  n = 0;
		if (!contents(i, &ui) || !GfxAbc::FindAbcTag(ui, &tag, error)) return false;
		std::vector<uint8_t> block(ui.begin() + static_cast<std::ptrdiff_t>(tag.abc), ui.begin() + static_cast<std::ptrdiff_t>(tag.body + tag.length));
		if (!GfxAbc::AddPlatformReinit(block, &abc, &n, error) || !GfxAbc::ReplaceAbc(ui, abc, &patched, error)) return false;
		if (!Rpf9::ReplaceEntry(cur, static_cast<size_t>(i), patched, &next, error)) return false;
		cur.swap(next);
	}
	*out = std::move(cur);
	return true;
}

} // namespace Loader::PadGlyphs

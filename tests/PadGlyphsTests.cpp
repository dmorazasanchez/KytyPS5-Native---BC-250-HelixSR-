// Tests for loader/padGlyphs (the controller-glyph switch's recipe, checks and archive build). No game data: the
// executable checks run on a sparse fake image.
//
// With arguments, the whole build on the user's own files, offline:
//   pad_glyphs_tests <eboot.bin> <nested prompt archive> <Steam glyph folder> <expected served archive> [<expected plain>]
// (expected: the archive the P0h2 run served, built by the Python prototype; plain: rpf9plain.py's output)
#include "loader/padGlyphs.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

namespace {

using namespace Loader;

int g_failed = 0;

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "PadGlyphsTests: failed: %s\n", message);
		g_failed++;
	}
}

void TestPicture() {
	const auto& r = PadGlyphs::Ppsa38500V01002001();
	auto        head = r.picture.head;
	std::string why;
	Check(PadGlyphs::CheckPicture(r, head.data(), head.size(), r.picture.file_size, &why), "picture: the analysed file");
	Check(!PadGlyphs::CheckPicture(r, head.data(), head.size(), r.picture.file_size + 1, &why), "picture: size differs");
	Check(!PadGlyphs::CheckPicture(r, head.data(), head.size() - 1, r.picture.file_size, &why), "picture: short header");
	head[0x20] ^= 1;
	Check(!PadGlyphs::CheckPicture(r, head.data(), head.size(), r.picture.file_size, &why), "picture: descriptor differs");
	Check(r.picture.offset + r.picture.size <= r.picture.file_size && r.picture.size == 1024 * 512, "picture: range (1024x512 BC7)");
}

void TestChoice() {
	using PadGlyphs::Pad;
	auto c = PadGlyphs::ParseChoice(nullptr);
	Check(c.on && c.follow && c.valid, "unset: auto (the default)");
	c = PadGlyphs::ParseChoice("");
	Check(c.on && c.follow && c.valid, "empty: auto");
	c = PadGlyphs::ParseChoice("off");
	Check(!c.on && c.valid, "off: off");
	c = PadGlyphs::ParseChoice("0");
	Check(!c.on && c.valid, "0: off");
	c = PadGlyphs::ParseChoice("auto");
	Check(c.on && c.follow, "auto");
	c = PadGlyphs::ParseChoice("1");
	Check(c.on && c.follow, "1 = auto");
	c = PadGlyphs::ParseChoice("Steam");
	Check(c.on && !c.follow && c.pad == Pad::Steam, "fixed steam, any case");
	c = PadGlyphs::ParseChoice("switch");
	Check(c.on && c.pad == Pad::Switch, "fixed switch");
	c = PadGlyphs::ParseChoice("gamecube");
	Check(!c.on && !c.valid, "unknown: off, reported");
	Check(std::strcmp(PadGlyphs::Tag(Pad::Xbox), "Xbx") == 0 && std::strcmp(PadGlyphs::Tag(Pad::Switch), "Nsw") == 0, "tags");
	Check(PadGlyphs::NormalizeGuestPath("/app0/./data//data/ui/./x.rpf") == "/app0/data/data/ui/x.rpf", "guest path normalised");
	Check(PadGlyphs::NormalizeGuestPath(PadGlyphs::Ppsa38500V01002001().loose) == PadGlyphs::Ppsa38500V01002001().loose, "recipe path normal");
	Check(PadGlyphs::Fnv("", 0) == 0xcbf29ce484222325ull && PadGlyphs::Fnv("a", 1) == 0xaf63dc4c8601ec8cull, "FNV-1a");
	auto names = PadGlyphs::GlyphNames();
	auto has   = [&](const char* n) { return std::find(names.begin(), names.end(), n) != names.end(); };
	Check(has("shared_button_a") && has("sc_l1") && has("xbox_button_start") && has("sd_ltrackpad_click") && has("switchpro_r2"),
	      "glyph names of all three sets");
	// ChoiceValue reads back through ParseChoice
	for (const char* v: {"0", "auto", "ps", "xbox", "steam", "switch"}) {
		Check(std::string(PadGlyphs::ChoiceValue(PadGlyphs::ParseChoice(v))) == v, "ChoiceValue round trip");
	}
	Check(std::string(PadGlyphs::ChoiceValue(PadGlyphs::ParseChoice("1"))) == "auto", "ChoiceValue 1 -> auto");
	Check(std::string(PadGlyphs::ChoiceValue(PadGlyphs::ParseChoice("nonsense"))) == "0", "ChoiceValue invalid -> 0");
}

// sparse executable image
struct Image {
	std::map<uint64_t, uint8_t> bytes;
	void Put(uint64_t at, const void* p, size_t n) {
		for (size_t i = 0; i < n; i++) bytes[at + i] = static_cast<const uint8_t*>(p)[i];
	}
	void Lea(uint64_t at, uint64_t target) {
		uint8_t b[7] = {0x48, 0x8d, 0x35};
		auto    d    = static_cast<int32_t>(static_cast<int64_t>(target) - static_cast<int64_t>(at + 7));
		std::memcpy(b + 3, &d, 4);
		Put(at, b, 7);
	}
	PadGlyphs::Reader Reader() const {
		return [this](uint64_t at, void* dst, size_t n) {
			for (size_t i = 0; i < n; i++) {
				auto it = bytes.find(at + i);
				if (it == bytes.end()) return false;
				static_cast<uint8_t*>(dst)[i] = it->second;
			}
			return true;
		};
	}
};

Image GoodImage() {
	const auto& r = PadGlyphs::Ppsa38500V01002001();
	Image       im;
	im.Put(r.signature_skip.at, r.signature_skip.off.data(), r.signature_skip.off.size());
	im.Put(r.os_name, "Ps5", 4);
	im.Lea(r.os_ref, r.os_name);
	im.Put(r.os_ref + 7, "\xba\x03\x00\x00\x00", 5);
	im.Put(r.icon_name, "platform_ps5.input_icons.Main_Button_%d", 40);
	im.Lea(r.icon_ref, r.icon_name);
	return im;
}

void TestCheck() {
	const auto& r = PadGlyphs::Ppsa38500V01002001();
	std::string why;
	Image       im = GoodImage();
	Check(PadGlyphs::CheckExecutable(r, im.Reader(), &why), "analysed executable accepted");
	im.Put(r.signature_skip.at, r.signature_skip.on.data(), r.signature_skip.on.size());
	im.Put(r.os_name, "Stm", 3);
	im.Put(r.icon_name + 9, "stm", 3);
	Check(PadGlyphs::CheckExecutable(r, im.Reader(), &why), "already skipped and switched accepted");
	im = GoodImage();
	im.Put(r.signature_skip.at + 1, "\x85", 1);
	Check(!PadGlyphs::CheckExecutable(r, im.Reader(), &why), "other signature bytes refused");
	im = GoodImage();
	im.Put(r.os_name, "Ps4", 3);
	Check(!PadGlyphs::CheckExecutable(r, im.Reader(), &why), "other platform name refused");
	im = GoodImage();
	im.Lea(r.os_ref, r.os_name + 1);
	Check(!PadGlyphs::CheckExecutable(r, im.Reader(), &why), "lea elsewhere refused");
	im = GoodImage();
	im.Put(r.os_ref + 8, "\x04", 1);
	Check(!PadGlyphs::CheckExecutable(r, im.Reader(), &why), "other length refused");
	im = GoodImage();
	im.Put(r.icon_name + 13, "x", 1);
	Check(!PadGlyphs::CheckExecutable(r, im.Reader(), &why), "other class name refused");
	im = GoodImage();
	im.Lea(r.icon_ref, r.icon_name + 9);
	Check(!PadGlyphs::CheckExecutable(r, im.Reader(), &why), "class name lea elsewhere refused");
	im = GoodImage();
	im.bytes.erase(r.icon_name + 39);
	Check(!PadGlyphs::CheckExecutable(r, im.Reader(), &why), "unreadable bytes refused");
}

std::vector<uint8_t> Load(const std::string& path) {
	std::ifstream f(path, std::ios::binary);
	return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {});
}

template <typename T>
T Get(const std::vector<uint8_t>& b, size_t at) {
	T v {};
	if (at + sizeof(T) <= b.size()) std::memcpy(&v, b.data() + at, sizeof(T));
	return v;
}

// An executable file (ELF, or ELF inside a fake SELF) read by virtual address, with its R_X86_64_RELATIVE
// relocations applied (the key table's pointers are relocations in the file), as rpf9toc.py does.
struct EbootFile {
	std::vector<uint8_t>                             eb;
	std::vector<std::array<uint64_t, 3>>             segs; // vaddr, file offset, size
	std::map<uint64_t, uint64_t>                     rel;
	bool Open(const std::string& path) {
		eb = Load(path);
		if (eb.size() < 64) return false;
		size_t                               elf = 0;
		std::vector<std::array<uint64_t, 4>> selfsegs;
		bool                                 self = std::memcmp(eb.data(), "\x7f" "ELF", 4) != 0;
		if (self) {
			auto n = Get<uint16_t>(eb, 0x18);
			elf    = 0x20 + n * 0x20;
			for (size_t i = 0; i < n; i++)
				selfsegs.push_back({Get<uint64_t>(eb, 0x20 + i * 0x20), Get<uint64_t>(eb, 0x28 + i * 0x20), Get<uint64_t>(eb, 0x30 + i * 0x20), 0});
		}
		if (std::memcmp(eb.data() + elf, "\x7f" "ELF", 4) != 0) return false;
		auto phoff = Get<uint64_t>(eb, elf + 0x20);
		auto phent = Get<uint16_t>(eb, elf + 0x36), phnum = Get<uint16_t>(eb, elf + 0x38);
		struct Ph {
			uint32_t type;
			uint64_t offset, vaddr, filesz;
		};
		std::vector<Ph> ph;
		for (size_t i = 0; i < phnum; i++) {
			size_t p = elf + phoff + i * phent;
			ph.push_back({Get<uint32_t>(eb, p), Get<uint64_t>(eb, p + 8), Get<uint64_t>(eb, p + 16), Get<uint64_t>(eb, p + 32)});
		}
		if (!self) {
			for (const auto& p: ph)
				if (p.type == 1 && p.filesz != 0) segs.push_back({p.vaddr, p.offset, p.filesz});
		} else {
			for (const auto& s: selfsegs) {
				size_t idx = (s[0] >> 20) & 0xfff;
				if (idx < ph.size() && ph[idx].type == 1) segs.push_back({ph[idx].vaddr, s[1], s[2]});
			}
		}
		for (const auto& p: ph) {
			if (p.type != 2) continue;
			std::vector<uint8_t> d(p.filesz);
			if (!Raw(p.vaddr, d.data(), d.size())) break;
			uint64_t rela = 0, relsz = 0;
			for (size_t i = 0; i + 16 <= d.size(); i += 16) {
				auto tag = Get<int64_t>(d, i);
				auto val = Get<uint64_t>(d, i + 8);
				if (tag == 7) rela = val;
				else if (tag == 8)
					relsz = val;
				else if (tag == 0)
					break;
			}
			std::vector<uint8_t> r(relsz);
			if (rela != 0 && Raw(rela, r.data(), r.size()))
				for (size_t i = 0; i + 24 <= r.size(); i += 24)
					if ((Get<uint64_t>(r, i + 8) & 0xffffffff) == 8) rel[Get<uint64_t>(r, i)] = Get<uint64_t>(r, i + 16);
		}
		return true;
	}
	bool Raw(uint64_t va, void* dst, size_t n) const {
		for (const auto& [v, o, s]: segs)
			if (v <= va && va + n <= v + s && o + (va - v) + n <= eb.size()) {
				std::memcpy(dst, eb.data() + o + (va - v), n);
				return true;
			}
		return false;
	}
	bool Read(uint64_t va, void* dst, size_t n) const {
		if (!Raw(va, dst, n)) return false;
		for (auto it = rel.lower_bound(va >= 7 ? va - 7 : 0); it != rel.end() && it->first < va + n; ++it)
			for (size_t k = 0; k < 8; k++) {
				uint64_t at = it->first + k;
				if (at >= va && at < va + n) static_cast<uint8_t*>(dst)[at - va] = static_cast<uint8_t>(it->second >> (8 * k));
			}
		return true;
	}
};

int RealCheck(char** argv, int argc) {
	EbootFile e;
	Check(e.Open(argv[1]), "open eboot");
	PadGlyphs::Reader read = [&](uint64_t va, void* dst, size_t n) { return e.Read(va, dst, n); };
	const auto&       r    = PadGlyphs::Ppsa38500V01002001();
	std::string       why;
	bool              exe = PadGlyphs::CheckExecutable(r, read, &why);
	std::printf("executable check: %s\n", exe ? "ok" : why.c_str());
	Check(exe, "the user's executable passes the recipe's checks");
	Rpf9::Keys keys;
	bool       k = keys.Load(r.layout, read, 0, &why);
	std::printf("keys: %s, %zu blobs\n", k ? "ok" : why.c_str(), keys.Count());
	Check(k, "keys from the user's executable");
	auto        nested = Load(argv[2]);
	std::string dir    = argv[3];
	auto        svg    = [dir](const std::string& name, std::string* text, std::string* error) {
        std::ifstream f(dir + "/" + name + ".svg", std::ios::binary);
        if (!f) {
            *error = name + ".svg: not found";
            return false;
        }
        text->assign(std::istreambuf_iterator<char>(f), {});
        return true;
	};
	if (argc > 5) {
		std::vector<uint8_t> plain;
		bool                 ok = Rpf9::MakePlain(nested, keys, &plain, &why);
		bool                 same = ok && plain == Load(argv[5]);
		std::printf("plain archive: %s\n", !ok ? why.c_str() : same ? "identical to the prototype's" : "DIFFERENT");
		Check(same, "plain archive");
	}
	std::vector<uint8_t> out;
	bool                 ok   = PadGlyphs::BuildArchive(r, nested, keys, svg, &out, &why);
	auto                 want = Load(argv[4]);
	if (const char* o = std::getenv("PAD_GLYPHS_OUT"); o != nullptr && ok) std::ofstream(o, std::ios::binary).write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
	// The prototype's archive was built step by step (P0g, P0g2, P0h2: an older icon movie stays in it, unreferenced),
	// so it is compared entry by entry: same entries, same contents; the C++ one appends each new file once.
	std::vector<Rpf9::Entry> a, w;
	bool listed = ok && Rpf9::ListEntries(out, &a, &why) && Rpf9::ListEntries(want, &w, &why) && a.size() == w.size();
	int  same   = 0;
	for (size_t i = 0; listed && i < a.size(); i++) {
		bool eq = a[i].name == w[i].name && a[i].size == w[i].size && a[i].resource == w[i].resource && a[i].offset + a[i].size <= out.size() &&
		          w[i].offset + w[i].size <= want.size() &&
		          std::equal(out.begin() + static_cast<std::ptrdiff_t>(a[i].offset), out.begin() + static_cast<std::ptrdiff_t>(a[i].offset + a[i].size),
		                     want.begin() + static_cast<std::ptrdiff_t>(w[i].offset));
		same += eq ? 1 : 0;
	}
	std::printf("served archive: %s, C++ %zu bytes, prototype %zu bytes; %d of %zu entries the same name, size and contents\n",
	            ok ? "built" : why.c_str(), out.size(), want.size(), same, a.size());
	Check(listed && same == static_cast<int>(a.size()), "served archive holds what P0h2 ran");
	return g_failed == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
	if (argc >= 5) return RealCheck(argv, argc);
	TestChoice();
	TestPicture();
	TestCheck();
	if (g_failed == 0) std::printf("PadGlyphsTests: all passed\n");
	return g_failed == 0 ? 0 : 1;
}

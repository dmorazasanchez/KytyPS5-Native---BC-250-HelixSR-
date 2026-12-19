// Tests for loader/gfxAbc (ABC edits of GTA VI's UI movies for the controller-glyph switch). No game data: a small
// ABC block with the same shapes as the game's (an icon class defined by its own script, an InputIconV2 class whose
// static loadAssets calls initPlatformPackagePath) is built here, edited and read back.
//
// With arguments it compares against the Python prototype's outputs on the user's own files (design/pad-glyphs,
// P0g2/P0h): gfx_abc_tests <icon movie> <prototype 4-set movie> [<ui movie> <prototype patched ui movie>]...
#include "loader/gfxAbc.h"

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

using namespace Loader::GfxAbc;

int g_failed = 0;

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "GfxAbcTests: failed: %s\n", message);
		g_failed++;
	}
}

std::vector<uint8_t> Cat(std::initializer_list<std::vector<uint8_t>> parts) {
	std::vector<uint8_t> o;
	for (const auto& p: parts) o.insert(o.end(), p.begin(), p.end());
	return o;
}

std::vector<uint8_t> U(uint32_t v) { return EncodeU30(v); }

struct Built {
	std::vector<uint8_t> abc;
	uint32_t             mn_button = 0, mn_sprite = 0, mn_multi = 0, mn_call = 0, m_init = 0;
};

// Two classes: platform_ps5.input_icons::Main_Button_30 (extends mx.core::SpriteAsset, own script) and
// rockstar.input_icons::InputIconV2 (instance method init, static loadAssets calling initPlatformPackagePath).
Built Make() {
	File     f;
	uint32_t s_pkg = f.AddString("platform_ps5.input_icons"), s_btn = f.AddString("Main_Button_30");
	uint32_t s_mx = f.AddString("mx.core"), s_sprite = f.AddString("SpriteAsset");
	uint32_t s_prot = f.AddString("platform_ps5.input_icons:Main_Button_30");
	uint32_t s_rs = f.AddString("rockstar.input_icons"), s_iv2 = f.AddString("InputIconV2");
	uint32_t s_init = f.AddString("init"), s_call = f.AddString("initPlatformPackagePath");
	uint32_t s_load = f.AddString("loadAssets"), s_empty_pub = f.AddString("");
	uint32_t ns_pkg = f.AddNamespace(0x16, s_pkg, false), ns_mx = f.AddNamespace(0x16, s_mx, false);
	uint32_t ns_prot = f.AddNamespace(0x18, s_prot, false), ns_rs = f.AddNamespace(0x16, s_rs, false);
	uint32_t ns_pub = f.AddNamespace(0x16, s_empty_pub, false);
	uint32_t set_pkg = f.AddNsSet({ns_pkg});
	Built    b;
	b.mn_button          = f.AddMultiname({0x07, ns_pkg, s_btn, {}});
	b.mn_sprite          = f.AddMultiname({0x07, ns_mx, s_sprite, {}});
	b.mn_multi           = f.AddMultiname({0x09, s_btn, set_pkg, {}});
	uint32_t mn_iv2      = f.AddMultiname({0x07, ns_rs, s_iv2, {}});
	uint32_t mn_init     = f.AddMultiname({0x07, ns_pub, s_init, {}});
	b.mn_call            = f.AddMultiname({0x07, ns_pub, s_call, {}});
	uint32_t mn_load     = f.AddMultiname({0x07, ns_pub, s_load, {}});
	std::vector<uint8_t> method {0, 0, 0, 0};
	for (int i = 0; i < 8; i++) f.AddMethod(method);
	// Main_Button_30: iinit 0, cinit 1, script init 2
	Instance btn;
	btn.name = b.mn_button, btn.super_name = b.mn_sprite, btn.flags = 0x09, btn.protected_ns = ns_prot, btn.iinit = 0;
	f.AddInstance(btn);
	f.AddClass({1, {}});
	Trait ct;
	ct.name = b.mn_button, ct.kind_byte = 4, ct.classi = 0;
	f.AddScript({2, {ct}});
	// InputIconV2: iinit 3, init 4, cinit 5, loadAssets 6, script 7
	Instance iv2;
	iv2.name = mn_iv2, iv2.super_name = b.mn_sprite, iv2.iinit = 3;
	Trait ti;
	ti.name = mn_init, ti.kind_byte = 1, ti.disp = 0, ti.method = 4;
	iv2.traits.push_back(ti);
	f.AddInstance(iv2);
	Trait tl;
	tl.name = mn_load, tl.kind_byte = 1, tl.method = 6;
	f.AddClass({5, {tl}});
	Trait ct2;
	ct2.name = mn_iv2, ct2.kind_byte = 4, ct2.classi = 1;
	f.AddScript({7, {ct2}});
	auto body = [&](uint32_t m, std::vector<uint8_t> code, std::vector<std::array<uint32_t, 5>> ex = {}) {
		Body x;
		x.method = m, x.max_stack = 2, x.locals = 1, x.init_scope = 1, x.max_scope = 2, x.code = std::move(code);
		x.exceptions = std::move(ex);
		f.AddBody(x);
	};
	body(0, {0xD0, 0x30, 0xD0, 0x49, 0x00, 0x47});
	body(1, {0xD0, 0x30, 0x47});
	body(2, Cat({{0xD0, 0x30, 0x5D}, U(b.mn_multi), {0x60}, U(b.mn_sprite), {0x30, 0x60}, U(b.mn_sprite), {0x58, 0x00, 0x1D, 0x1D, 0x68}, U(b.mn_button), {0x47}}));
	body(3, {0xD0, 0x30, 0xD0, 0x49, 0x00, 0x47});
	body(4, {0xD0, 0x30, 0x24, 0x05, 0x29, 0x47}, {{{2, 5, 5, 0, 0}}, {{0, 1, 1, 0, 0}}});
	body(5, {0xD0, 0x30, 0x47});
	body(6, Cat({{0xD0, 0x30, 0x5D}, U(b.mn_call), {0x4F}, U(b.mn_call), {0x00, 0x47}}));
	body(7, {0xD0, 0x30, 0x47});
	b.m_init = 4;
	b.abc    = f.Write();
	return b;
}

void TestRoundTrip() {
	Built b = Make();
	File  f;
	std::string e;
	Check(f.Parse(b.abc.data(), b.abc.size(), &e), "parse built block");
	Check(f.Write() == b.abc, "parse + write is the identity");
	Check(f.Name(b.mn_button) == "platform_ps5.input_icons::Main_Button_30", "QName text");
	Check(f.Short(b.mn_multi) == "Main_Button_30", "multiname short name");
	std::vector<uint8_t> junk(b.abc.begin(), b.abc.end() - 3);
	Check(!f.Parse(junk.data(), junk.size(), &e), "truncated block refused");
	std::vector<uint8_t> extra = b.abc;
	extra.push_back(0);
	Check(!f.Parse(extra.data(), extra.size(), &e), "trailing byte refused");
	Check(EncodeU30(0) == std::vector<uint8_t> {0} && EncodeU30(300) == std::vector<uint8_t> {0xAC, 0x02}, "u30");
}

void TestPlatformSets() {
	Built                b = Make();
	std::vector<uint8_t> out;
	std::string          e;
	Check(AddPlatformSets(b.abc, {"xbx", "stm"}, &out, &e), "add two sets");
	File f, orig;
	Check(f.Parse(out.data(), out.size(), &e) && orig.Parse(b.abc.data(), b.abc.size(), &e), "parse result");
	Check(f.instances.size() == 4 && f.classes.size() == 4 && f.scripts.size() == 4, "one class and script per set");
	for (size_t i = 0; i < orig.bodies.size(); i++) Check(f.bodies[i].code == orig.bodies[i].code, "original bodies unchanged");
	const char* want[] = {"platform_xbx.input_icons::Main_Button_30", "platform_stm.input_icons::Main_Button_30"};
	for (int s = 0; s < 2; s++) {
		size_t      ci   = 2 + static_cast<size_t>(s);
		const auto& inst = f.instances[ci];
		Check(f.Name(inst.name) == want[s], "copy name");
		Check(f.Name(inst.super_name) == "mx.core::SpriteAsset", "copy keeps the real base class");
		Check(f.strings[f.namespaces[inst.protected_ns].second] == std::string(want[s]).replace(24, 2, ":"), "protected namespace renamed");
		const Script& sc = f.scripts[ci];
		Check(sc.traits.size() == 1 && sc.traits[0].classi == ci && f.Name(sc.traits[0].name) == want[s], "script slot");
		int bi = f.BodyOf(sc.init);
		Check(bi >= 0, "script init body");
		std::vector<Instruction> ins;
		Check(Decode(f.bodies[bi].code, &ins), "decode copied script init");
		bool newclass = false, findprop = false, initprop = false;
		for (const auto& in: ins) {
			if (in.op == 0x58) newclass = in.args[0].second == static_cast<int64_t>(ci);
			if (in.op == 0x68) initprop = f.Name(static_cast<uint32_t>(in.args[0].second)) == want[s];
			if (in.op == 0x5D) {
				const auto& m = f.multinames[in.args[0].second];
				findprop = m.kind == 0x09 && f.nssets[m.b].size() == 1 &&
				           f.strings[f.namespaces[f.nssets[m.b][0]].second] == std::string(want[s]).substr(0, 24);
			}
		}
		Check(newclass && findprop && initprop, "copied script defines the copied class in its own package");
		Check(f.BodyOf(inst.iinit) >= 0 && f.BodyOf(f.classes[ci].cinit) >= 0, "copied constructor and static init");
		Check(inst.iinit != orig.instances[0].iinit, "own methods");
	}
	Check(!AddPlatformSets(b.abc, {"xb"}, &out, &e), "tag of two letters refused");
	Check(!AddPlatformSets(b.abc, {"xbx"}, &out, &e, "platform_ps4"), "no source classes refused");
}

void TestReinit() {
	Built                b = Make();
	std::vector<uint8_t> out;
	std::string          e;
	int                  n = 0;
	Check(AddPlatformReinit(b.abc, &out, &n, &e) && n == 1, "patch one InputIconV2");
	File f, orig;
	Check(f.Parse(out.data(), out.size(), &e) && orig.Parse(b.abc.data(), b.abc.size(), &e), "parse patched");
	int                  bi   = f.BodyOf(b.m_init);
	std::vector<uint8_t> call = Cat({{0x5D}, U(b.mn_call), {0x4F}, U(b.mn_call), {0x00}});
	std::vector<uint8_t> want = Cat({{0xD0, 0x30}, call, {0x24, 0x05, 0x29, 0x47}});
	Check(bi >= 0 && f.bodies[bi].code == want, "call inserted after getlocal0; pushscope");
	Check(f.bodies[bi].max_stack == orig.bodies[bi].max_stack + 1, "max_stack raised");
	auto k = static_cast<uint32_t>(call.size());
	Check(f.bodies[bi].exceptions[0][0] == 2 + k && f.bodies[bi].exceptions[0][2] == 5 + k &&
	          f.bodies[bi].exceptions[1][0] == 0 && f.bodies[bi].exceptions[1][1] == 1,
	      "handler offsets at or after the insert point shifted");
	for (size_t i = 0; i < orig.bodies.size(); i++)
		if (static_cast<int>(i) != bi) Check(f.bodies[i].code == orig.bodies[i].code, "other bodies unchanged");
	std::vector<uint8_t> again;
	Check(!AddPlatformReinit(out, &again, &n, &e), "second patch refused");
	std::vector<uint8_t> none;
	Check(AddPlatformSets(b.abc, {"xbx"}, &none, &e), "set copy for the next check");
}

std::vector<uint8_t> Movie(const std::vector<uint8_t>& abc) {
	std::vector<uint8_t> m {'F', 'W', 'S', 10, 0, 0, 0, 0, 0x00, 0, 24, 1, 0};
	std::vector<uint8_t> body {1, 0, 0, 0, 'f', 0};
	body.insert(body.end(), abc.begin(), abc.end());
	uint16_t h = (82 << 6) | 0x3f;
	m.push_back(static_cast<uint8_t>(h));
	m.push_back(static_cast<uint8_t>(h >> 8));
	auto l = static_cast<uint32_t>(body.size());
	for (int i = 0; i < 4; i++) m.push_back(static_cast<uint8_t>(l >> (8 * i)));
	m.insert(m.end(), body.begin(), body.end());
	m.push_back(0);
	m.push_back(0);
	auto n = static_cast<uint32_t>(m.size());
	for (int i = 0; i < 4; i++) m[4 + i] = static_cast<uint8_t>(n >> (8 * i));
	return m;
}

void TestMovie() {
	Built       b = Make();
	auto        m = Movie(b.abc);
	AbcTag      t;
	std::string e;
	Check(FindAbcTag(m, &t, &e) && t.type == 82, "find DoABC");
	Check(std::vector<uint8_t>(m.begin() + static_cast<std::ptrdiff_t>(t.abc), m.begin() + static_cast<std::ptrdiff_t>(t.body + t.length)) == b.abc, "ABC bytes located");
	std::vector<uint8_t> patched, out;
	int                  n = 0;
	Check(AddPlatformReinit(b.abc, &patched, &n, &e), "patch");
	Check(ReplaceAbc(m, patched, &out, &e), "replace ABC in movie");
	AbcTag t2;
	Check(FindAbcTag(out, &t2, &e), "find again");
	Check(std::vector<uint8_t>(out.begin() + static_cast<std::ptrdiff_t>(t2.abc), out.begin() + static_cast<std::ptrdiff_t>(t2.body + t2.length)) == patched, "new ABC in place");
	uint32_t len = out[4] | (out[5] << 8) | (out[6] << 16) | (static_cast<uint32_t>(out[7]) << 24);
	Check(len == out.size() && out[out.size() - 2] == 0 && out[out.size() - 1] == 0, "length field and end tag");
	std::vector<uint8_t> two = m;
	two.insert(two.end() - 2, m.begin() + 13, m.end() - 2);
	Check(!FindAbcTag(two, &t, &e), "two ABC tags refused");
	std::vector<uint8_t> cws = m;
	cws[0] = 'C';
	Check(!FindAbcTag(cws, &t, &e), "compressed movie refused");
}

std::vector<uint8_t> Load(const char* path) {
	std::ifstream f(path, std::ios::binary);
	return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {});
}

std::vector<uint8_t> AbcOf(const std::vector<uint8_t>& m) {
	AbcTag      t;
	std::string e;
	if (!FindAbcTag(m, &t, &e)) return {};
	return {m.begin() + static_cast<std::ptrdiff_t>(t.abc), m.begin() + static_cast<std::ptrdiff_t>(t.body + t.length)};
}

int RealCheck(int argc, char** argv) {
	std::string          e;
	auto                 icons = Load(argv[1]), proto = Load(argv[2]);
	std::vector<uint8_t> sets;
	Check(AddPlatformSets(AbcOf(icons), {"xbx", "stm", "nsw"}, &sets, &e), e.c_str());
	Check(!sets.empty() && sets == AbcOf(proto), "4-set ABC equals the prototype's");
	std::printf("icon movie: C++ ABC %zu bytes, prototype %zu bytes, %s\n", sets.size(), AbcOf(proto).size(),
	            sets == AbcOf(proto) ? "identical" : "DIFFERENT");
	for (int i = 3; i + 1 < argc; i += 2) {
		auto                 ui = Load(argv[i]), live = Load(argv[i + 1]);
		std::vector<uint8_t> abc, movie;
		int                  n = 0;
		bool ok = AddPlatformReinit(AbcOf(ui), &abc, &n, &e) && ReplaceAbc(ui, abc, &movie, &e);
		Check(ok && movie == live, "patched UI movie equals the prototype's");
		std::printf("%s: %d patched, %zu bytes, %s\n", argv[i], n, movie.size(), movie == live ? "identical" : "DIFFERENT");
	}
	return g_failed == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
	if (argc >= 3) return RealCheck(argc, argv);
	TestRoundTrip();
	TestPlatformSets();
	TestReinit();
	TestMovie();
	if (g_failed == 0) std::printf("GfxAbcTests: all passed\n");
	return g_failed == 0 ? 0 : 1;
}

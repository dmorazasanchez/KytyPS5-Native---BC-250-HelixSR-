// Tests for loader/gfxSvg and loader/gfxMovie (glyph shapes for the controller-glyph switch). No game data and no
// Steam files: small SVGs and a small movie are built here; shape bytes are compared with answers from the Python
// prototype (design/pad-glyphs/gfxmovie.py define_shape3).
//
// With arguments it compares against the prototype's outputs on the user's own files:
//   gfx_movie_tests <icon movie> <Steam glyph folder> <prototype 4-set movie> [<set>=<prototype single-set movie>]...
// (4-set: xbx=xbox stm=steamcontroller nsw=switchpro, gfxmovie.py multiset with MULTISET=one; single: gfxmovie.py build)
#include "loader/gfxMovie.h"
#include "loader/gfxSvg.h"

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

namespace {

using namespace Loader;
using GfxSvg::Contour;
using GfxSvg::Item;
using GfxSvg::Layer;
using GfxSvg::Pt;

int g_failed = 0;

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "GfxMovieTests: failed: %s\n", message);
		g_failed++;
	}
}

std::vector<uint8_t> Hex(const char* s) {
	std::vector<uint8_t> o;
	for (size_t i = 0; s[i] != 0 && s[i + 1] != 0; i += 2) o.push_back(static_cast<uint8_t>(std::stoi(std::string(s + i, 2), nullptr, 16)));
	return o;
}

GfxSvg::SvgSource MapSource(const std::map<std::string, std::string>& files) {
	return [files](const std::string& name, std::string* text, std::string* error) {
		auto it = files.find(name);
		if (it == files.end()) {
			*error = name + ": no such glyph";
			return false;
		}
		*text = it->second;
		return true;
	};
}

void TestBits() {
	Check(GfxMovie::SignedBits({0}) == 1 && GfxMovie::SignedBits({-1}) == 1 && GfxMovie::SignedBits({1}) == 2, "signed bits small");
	Check(GfxMovie::SignedBits({-2}) == 2 && GfxMovie::SignedBits({255}) == 9 && GfxMovie::SignedBits({3, -300}) == 10, "signed bits");
	GfxMovie::BitWriter w;
	w.U(5, 3), w.S(-1, 2), w.Align();
	Check(w.Bytes() == std::vector<uint8_t> {0xB8}, "bit writer");
	auto t = GfxMovie::TagBytes(32, std::vector<uint8_t>(62));
	auto l = GfxMovie::TagBytes(32, std::vector<uint8_t>(63));
	Check(t.size() == 64 && t[0] == 62 && l.size() == 69 && (l[0] & 0x3f) == 0x3f && l[2] == 63, "tag headers");
}

void TestPath() {
	std::vector<Contour> c;
	std::string          e;
	Check(GfxSvg::ParsePath("M0 0 L10 0 L10 10 Z", &c, &e) && c.size() == 1 && c[0].size() == 3, "absolute path, closed");
	Check(c[0][2].p[0] == (Pt {10, 10}) && c[0][2].p[1] == (Pt {0, 0}), "closing line");
	Check(GfxSvg::ParsePath("m1,1 h2 v2 h-2 z", &c, &e) && c.size() == 1 && c[0].size() == 4 && c[0][1].p[1] == (Pt {3, 3}), "relative path");
	Check(GfxSvg::ParsePath("M0 0 10 0 10 10z", &c, &e) && c[0].size() == 3, "implicit lines after M");
	Check(GfxSvg::ParsePath("M1e1-.5.5 2", &c, &e) && c[0][0].p[0] == (Pt {10, -0.5}) && c[0][0].p[1] == (Pt {0.5, 2}), "number forms");
	Check(GfxSvg::ParsePath("M0 0Q5-5 10 0C12 3 8 9 0 10Z", &c, &e) && c[0][0].kind == 'Q' && c[0][1].kind == 'C' && c[0][1].p[3] == (Pt {0, 10}),
	      "curves");
	Check(GfxSvg::ParsePath("M0 0 L1 1 M5 5 L6 5", &c, &e) && c.size() == 2 && c[0].size() == 2, "two subpaths, both closed");
	Check(!GfxSvg::ParsePath("5 5 L1 1", &c, &e), "number before a command refused");
	Check(!GfxSvg::ParsePath("M0 0 L1", &c, &e), "missing number refused");
	Check(!GfxSvg::ParsePath("M0 0 L1 1 Z 4", &c, &e), "number after Z refused");
}

const char* kSvg = R"svg(<?xml version="1.0" encoding="UTF-8"?>
<!-- glyph -->
<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 32 32">
  <defs><clipPath id="c"><path d="M0 0H1V1Z" transform="scale(2)"/></clipPath></defs>
  <rect x="1" y="1" width="30" height="30" rx="6" fill="#FFF"/>
  <path fill="#0e141b" fill-rule="evenodd" d="M8 8H24V24H8Z M12 12H20V20H12Z"/>
  <path fill="black" d="M14&#x20;14H18V18H14Z"/>
  <circle cx="16" cy="16" r="1" fill="none"/>
  <path fill="#ffffff" opacity="0" d="M0 0H2V2Z"/>
  <path fill="white" d="M15 15H17V17H15Z"/>
</svg>)svg";

void TestLayers() {
	std::vector<Layer> l;
	std::string        e;
	Check(GfxSvg::SvgLayers(kSvg, &l, &e), "parse svg");
	Check(l.size() == 4, "layers: white, dark, black, white");
	if (l.size() == 4) {
		Check(l[0].rgba == (std::array<uint8_t, 4> {255, 255, 255, 255}) && l[0].items[0].contours[0].size() == 8, "rounded rect");
		Check(l[1].rgba == (std::array<uint8_t, 4> {0x0e, 0x14, 0x1b, 255}) && l[1].items[0].even_odd, "hex colour, even-odd");
		Check(l[2].items[0].contours[0][0].p[0] == (Pt {14, 14}), "entity in attribute");
	}
	Check(!GfxSvg::SvgLayers(R"svg(<svg><g transform="scale(2)"><path d="M0 0H1V1Z"/></g></svg>)svg", &l, &e), "transform refused");
	Check(!GfxSvg::SvgLayers("<svg><path d='M0 0H1V1Z'></svg>", &l, &e), "unclosed element refused");
	Check(!GfxSvg::SvgLayers("<svg><rect x='1'/></svg>", &l, &e), "rect without size refused");
	// same colour merged only when consecutive
	Check(GfxSvg::SvgLayers("<svg><path d='M0 0H1V1Z'/><path fill='#000000' d='M2 2H3V3Z'/></svg>", &l, &e) && l.size() == 1 && l[0].items.size() == 2,
	      "consecutive black merged");
}

void TestSpecAndGeometry() {
	GfxSvg::GlyphSpec s;
	std::string       e;
	Check(GfxSvg::ParseGlyphSpec("x1.25+sc_l1", &s, &e) && s.grow == 1.25 && s.names == std::vector<std::string> {"sc_l1"}, "size entry");
	Check(GfxSvg::ParseGlyphSpec("xbox_lb", &s, &e) && s.grow == 1.0 && s.names[0] == "xbox_lb", "plain entry starting with x");
	Check(GfxSvg::ParseGlyphSpec("disc+xbox_button_start", &s, &e) && s.kind == GfxSvg::GlyphSpec::Kind::Disc, "disc entry");
	Check(GfxSvg::ParseGlyphSpec("x2+blank+sd_ltrackpad_click", &s, &e) && s.kind == GfxSvg::GlyphSpec::Kind::Blank && s.grow == 2, "size + blank");
	Check(GfxSvg::ParseGlyphSpec("a,b", &s, &e) && s.names.size() == 2, "pair entry");
	Check(!GfxSvg::ParseGlyphSpec("x1.2.3+a", &s, &e), "bad factor refused");
	Check(!GfxSvg::ParseGlyphSpec("disc+a,b", &s, &e), "disc of two refused");
	Check(!GfxSvg::ParseGlyphSpec("../a", &s, &e), "path in name refused");
	std::vector<Item> sq {{GfxSvg::RectPath(0, 0, 10, 10, 0), false}};
	Check(GfxSvg::Inside({5, 5}, sq) && !GfxSvg::Inside({11, 5}, sq), "inside square");
	std::vector<Contour> c;
	GfxSvg::ParsePath("M0 0H10V10H0Z M3 3H7V7H3Z", &c, &e);
	std::vector<Item> nonzero {{c, false}}, evenodd {{c, true}};
	Check(GfxSvg::Inside({5, 5}, nonzero) && !GfxSvg::Inside({5, 5}, evenodd), "nonzero vs even-odd hole");
	Check(GfxSvg::PointInPolygon({1, 1}, GfxSvg::Poly(c[0])) && !GfxSvg::PointInPolygon({1, 1}, GfxSvg::Poly(c[1])), "point in polygon");
	auto q = GfxSvg::CubicToQuads({0, 0}, {0, 10}, {10, 10}, {10, 0});
	Check(q[0][0] == (Pt {0, 0}) && q[3][2] == (Pt {10, 0}) && q[1][2] == q[2][0], "cubic split joins");
	// merge: white backing, black mark, white mark not over the black one -> the two whites become one layer
	Layer w1 {{255, 255, 255, 255}, {{GfxSvg::RectPath(0, 0, 10, 10, 0), false}}};
	Layer b {{0, 0, 0, 255}, {{GfxSvg::RectPath(1, 1, 2, 2, 0), false}}};
	Layer w2 {{255, 255, 255, 255}, {{GfxSvg::RectPath(6, 6, 2, 2, 0), false}}};
	std::vector<Layer> in1 {w1, b, w2};
	auto               m = GfxSvg::MergeLayers(in1, 2);
	Check(m.size() == 2 && m[0].items.size() == 2, "white layers merged around a black one");
	Layer w3 {{255, 255, 255, 255}, {{GfxSvg::RectPath(1.5, 1.5, 1, 1, 0), false}}};
	std::vector<Layer> in2 {w1, b, w3};
	Check(GfxSvg::MergeLayers(in2, 2).size() == 3, "no merge when it would cover the black mark");
}

void TestShapes() {
	std::vector<Contour> c;
	std::string          e;
	GfxSvg::ParsePath("M0 0H10V10H0Z M3 3H7V7H3Z", &c, &e);
	auto a = GfxMovie::DefineShape3(5, {255, 255, 255, 255}, {{c, true}}, 20.0, {100, -50}, true);
	Check(a == Hex("0500508ca57605a00100ffffffff013c00000000ff113d0c99cf7b2001bc00c8df38006f004e0f4a801536a8006d0050db6001b402c000"),
	      "square with hole, outline (Python answer)");
	auto b = GfxMovie::DefineShape3(7, {14, 20, 27, 255}, {{GfxSvg::RectPath(0, 0, 20, 10, 4), false}}, 7.3, {0.4, 0.6}, false);
	Check(b == Hex("070048012401250001000e141bff00101ccf02ed570089818a2524489109622606ce07440dcd172e2458965151d06da9008a82b62becc8b33ae2da0ace09"
	               "441475115a64498bd1373000"),
	      "rounded rect, no outline (Python answer)");
	GfxSvg::ParsePath("M0 0 Q5 -5 10 0 C12 3 8 9 0 10 Z", &c, &e);
	auto q = GfxMovie::DefineShape3(9, {255, 0, 0, 255}, {{c, false}}, 33.3, {-7.25, 2.5}, true);
	Check(q == Hex("090057b6be67cb700100ff0000ff013c00000000ff113c924e7535694ea694c27eace5eacea339b50cedc9a6b6279c0ee200564000"),
	      "quadratic and cubic, outline (Python answer)");
	Check(GfxMovie::EmptyShape3(3) == Hex("0300080000000000"), "empty shape");
}

// GFX movie: shape 1 (square, 400 twips), sprite 2 placing it at depth 1, SymbolClass 2 = a.Main_Button_30, End
std::vector<uint8_t> MiniMovie() {
	std::vector<uint8_t> m {'G', 'F', 'X', 8, 0, 0, 0, 0, 0x00, 0, 24, 1, 0};
	std::vector<Contour> c;
	std::string          e;
	GfxSvg::ParsePath("M0 0H20V20H0Z", &c, &e);
	auto shape  = GfxMovie::DefineShape3(1, {255, 255, 255, 255}, {{c, false}}, 20.0, {-200, -200}, false);
	auto append = [&](const std::vector<uint8_t>& b) { m.insert(m.end(), b.begin(), b.end()); };
	append(GfxMovie::TagBytes(32, shape));
	std::vector<uint8_t> place {0x02, 0x01, 0x00, 0x01, 0x00}; // PlaceObject2: has character, depth 1, id 1
	std::vector<uint8_t> sprite {0x02, 0x00, 0x01, 0x00};
	auto                 pt = GfxMovie::TagBytes(26, place);
	sprite.insert(sprite.end(), pt.begin(), pt.end());
	sprite.insert(sprite.end(), {0x40, 0x00, 0x00, 0x00}); // ShowFrame, End
	append(GfxMovie::TagBytes(39, sprite));
	std::string          name = "a.Main_Button_30";
	std::vector<uint8_t> sym {1, 0, 2, 0};
	sym.insert(sym.end(), name.begin(), name.end());
	sym.push_back(0);
	append(GfxMovie::TagBytes(76, sym));
	m.insert(m.end(), {0, 0});
	auto n = static_cast<uint32_t>(m.size());
	for (int i = 0; i < 4; i++) m[4 + i] = static_cast<uint8_t>(n >> (8 * i));
	return m;
}

void TestReplace() {
	auto                         movie = MiniMovie();
	GfxMovie::GlyphSet           set;
	std::string                  e;
	GfxSvg::GlyphSpec            spec;
	std::map<std::string, std::string> files {
	    {"btn", "<svg><circle cx='16' cy='16' r='14' fill='#fff'/><path fill='#fff' d='M30 30H31V31Z'/></svg>"},
	    {"two", "<svg><circle cx='16' cy='16' r='14' fill='#fff'/><path fill='#000' d='M10 10H22V22H10Z'/></svg>"},
	    {"bad", "<svg><path transform='x' d='M0 0H1V1Z'/></svg>"}};
	GfxSvg::ParseGlyphSpec("btn", &spec, &e);
	set[30] = spec;
	GfxMovie::GlyphSet   good = set;
	std::vector<uint8_t> out;
	bool                 ok = GfxMovie::ReplaceGlyphs(movie, set, MapSource(files), &out, &e);
	Check(ok, "replace glyph in mini movie");
	if (ok) {
		uint32_t len = out[4] | (out[5] << 8) | (out[6] << 16) | (static_cast<uint32_t>(out[7]) << 24);
		Check(len == out.size(), "length field");
		Check(out != movie, "shape replaced");
		Check(std::equal(movie.end() - 40, movie.end(), out.end() - 40), "sprite and names unchanged");
	}
	// a black square on a white disc is two layers that cannot merge; the sprite has one shape
	GfxSvg::ParseGlyphSpec("two", &spec, &e);
	set[30] = spec;
	Check(!GfxMovie::ReplaceGlyphs(movie, set, MapSource(files), &out, &e), "more layers than shapes refused");
	GfxSvg::ParseGlyphSpec("bad", &spec, &e);
	set[30] = spec;
	Check(!GfxMovie::ReplaceGlyphs(movie, set, MapSource(files), &out, &e), "glyph with transform refused");
	GfxSvg::ParseGlyphSpec("missing", &spec, &e);
	set[30] = spec;
	Check(!GfxMovie::ReplaceGlyphs(movie, set, MapSource(files), &out, &e), "missing glyph file refused");
	set.erase(30);
	Check(!GfxMovie::ReplaceGlyphs(movie, set, MapSource(files), &out, &e), "set without 30 refused");
	std::vector<uint8_t> cut(movie.begin(), movie.begin() + 20);
	Check(!GfxMovie::ReplaceGlyphs(cut, good, MapSource(files), &out, &e), "cut movie refused");
	std::vector<uint8_t> cws = movie;
	cws[0]                   = 'C';
	Check(!GfxMovie::ReplaceGlyphs(cws, good, MapSource(files), &out, &e), "compressed movie refused");
	GfxMovie::GlyphSet stock;
	Check(GfxMovie::StockGlyphSet("xbox", &stock, &e) && stock.size() == 20 && stock[38].kind == GfxSvg::GlyphSpec::Kind::Disc, "stock xbox");
	Check(GfxMovie::StockGlyphSet("steamcontroller", &stock, &e) && stock[34].grow == 1.25 && stock[10].names.size() == 2, "stock sc");
	Check(GfxMovie::StockGlyphSet("switchpro", &stock, &e) && stock[30].names[0] == "shared_button_b", "stock switch pro");
	Check(!GfxMovie::StockGlyphSet("ps3", &stock, &e), "unknown pad refused");
}

std::vector<uint8_t> Load(const std::string& path) {
	std::ifstream f(path, std::ios::binary);
	return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {});
}

void Compare(const char* what, const std::vector<uint8_t>& got, const std::vector<uint8_t>& want) {
	size_t i = 0;
	while (i < got.size() && i < want.size() && got[i] == want[i]) i++;
	bool same = got == want;
	std::printf("%s: C++ %zu bytes, prototype %zu bytes, %s", what, got.size(), want.size(), same ? "identical\n" : "DIFFERENT");
	if (!same) std::printf(" from byte %zu\n", i);
	Check(same, what);
}

int RealCheck(int argc, char** argv) {
	std::string dir = argv[2];
	auto        src = [dir](const std::string& name, std::string* text, std::string* error) {
        std::ifstream f(dir + "/" + name + ".svg", std::ios::binary);
        if (!f) {
            *error = name + ".svg: not found";
            return false;
        }
        text->assign(std::istreambuf_iterator<char>(f), {});
        return true;
	};
	auto                                  movie = Load(argv[1]);
	std::string                           e;
	std::vector<GfxMovie::PlatformSet>    sets(3);
	const char*                           pads[3][2] = {{"xbx", "xbox"}, {"stm", "steamcontroller"}, {"nsw", "switchpro"}};
	for (int i = 0; i < 3; i++) {
		sets[i].tag = pads[i][0];
		Check(GfxMovie::StockGlyphSet(pads[i][1], &sets[i].glyphs, &e), "stock set");
	}
	std::vector<uint8_t> out;
	if (!GfxMovie::AddPlatformGlyphSets(movie, sets, src, &out, &e)) std::printf("4-set build failed: %s\n", e.c_str());
	Compare("4-set movie", out, Load(argv[3]));
	for (int i = 4; i < argc; i++) {
		std::string a = argv[i];
		size_t      eq = a.find('=');
		if (eq == std::string::npos) continue;
		GfxMovie::GlyphSet set;
		Check(GfxMovie::StockGlyphSet(a.substr(0, eq), &set, &e), "stock set");
		if (!GfxMovie::ReplaceGlyphs(movie, set, src, &out, &e)) std::printf("%s failed: %s\n", a.c_str(), e.c_str());
		Compare(a.substr(0, eq).c_str(), out, Load(a.substr(eq + 1)));
	}
	return g_failed == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
	if (argc >= 4) return RealCheck(argc, argv);
	TestBits();
	TestPath();
	TestLayers();
	TestSpecAndGeometry();
	TestShapes();
	TestReplace();
	if (g_failed == 0) std::printf("GfxMovieTests: all passed\n");
	return g_failed == 0 ? 0 : 1;
}

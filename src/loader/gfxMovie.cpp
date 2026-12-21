#include "loader/gfxMovie.h"

#include "loader/gfxAbc.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>

// Byte equality with the Python prototype needs every multiply and add rounded on its own (see the header).
#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif

namespace Loader::GfxMovie {

using GfxSvg::Item;
using GfxSvg::Layer;
using GfxSvg::Pt;

namespace {

bool Fail(std::string* error, const std::string& message) {
	if (error != nullptr) *error = message;
	return false;
}

uint16_t U16(const std::vector<uint8_t>& d, size_t p) { return p + 2 <= d.size() ? static_cast<uint16_t>(d[p] | (d[p + 1] << 8)) : 0; }

void Put16(std::vector<uint8_t>* d, size_t p, uint16_t v) {
	(*d)[p]     = static_cast<uint8_t>(v);
	(*d)[p + 1] = static_cast<uint8_t>(v >> 8);
}

void Append(std::vector<uint8_t>* out, const std::vector<uint8_t>& b) { out->insert(out->end(), b.begin(), b.end()); }

// bit reader over a byte vector; reading past the end returns zeros and sets bad
struct Bits {
	const std::vector<uint8_t>& b;
	size_t                      p;
	int                         bit = 0;
	bool                        bad = false;
	Bits(const std::vector<uint8_t>& data, size_t pos): b(data), p(pos) {}
	uint32_t U(int n) {
		uint32_t v = 0;
		for (int i = 0; i < n; i++) {
			if (p >= b.size()) {
				bad = true;
				return 0;
			}
			v = (v << 1) | ((b[p] >> (7 - bit)) & 1);
			if (++bit == 8) bit = 0, p++;
		}
		return v;
	}
	int32_t S(int n) {
		uint32_t v = U(n);
		return (n != 0 && (v & (1u << (n - 1)))) ? static_cast<int32_t>(static_cast<int64_t>(v) - (int64_t {1} << n)) : static_cast<int32_t>(v);
	}
	void Align() {
		if (bit != 0) bit = 0, p++;
	}
	uint8_t Byte() {
		if (p >= b.size()) {
			bad = true;
			return 0;
		}
		return b[p++];
	}
	uint16_t Word() {
		uint8_t lo = Byte(), hi = Byte();
		return static_cast<uint16_t>(lo | (hi << 8));
	}
};

struct Matrix {
	double  a = 1, b = 0, c = 0, d = 1;
	int32_t tx = 0, ty = 0;
};

Matrix ReadMatrix(Bits* r) {
	Matrix m;
	if (r->U(1)) {
		int n = static_cast<int>(r->U(5));
		m.a   = r->S(n) / 65536.0;
		m.d   = r->S(n) / 65536.0;
	}
	if (r->U(1)) {
		int n = static_cast<int>(r->U(5));
		m.b   = r->S(n) / 65536.0;
		m.c   = r->S(n) / 65536.0;
	}
	int n = static_cast<int>(r->U(5));
	m.tx  = r->S(n);
	m.ty  = r->S(n);
	r->Align();
	return m;
}

struct Tag {
	int    type = 0;
	size_t header = 0, body = 0, length = 0;
};

size_t HeaderSize(const std::vector<uint8_t>& d) { return 8 + ((5 + 4 * (d[8] >> 3) + 7) / 8) + 4; }

bool Tags(const std::vector<uint8_t>& d, size_t start, size_t end, std::vector<Tag>* out, std::string* error) {
	out->clear();
	size_t p = start;
	while (p + 2 <= end) {
		Tag t;
		t.header = p;
		uint16_t h = U16(d, p);
		t.type     = h >> 6;
		t.length   = h & 0x3f;
		p += 2;
		if (t.length == 0x3f) {
			if (p + 4 > end) return Fail(error, "movie: cut tag header");
			t.length = d[p] | (d[p + 1] << 8) | (d[p + 2] << 16) | (static_cast<size_t>(d[p + 3]) << 24);
			p += 4;
		}
		if (t.length > end - p) return Fail(error, "movie: tag runs past its end");
		t.body = p;
		out->push_back(t);
		p += t.length;
		if (t.type == 0) break;
	}
	return true;
}

bool TopTags(const std::vector<uint8_t>& d, std::vector<Tag>* out, std::string* error) {
	if (d.size() < 9 || d.size() > GfxAbc::kMaxMovie) return Fail(error, "movie: bad size");
	if (!((d[0] == 'G' && d[1] == 'F' && d[2] == 'X') || (d[0] == 'F' && d[1] == 'W' && d[2] == 'S')))
		return Fail(error, "movie: not an uncompressed GFx/SWF movie");
	if (HeaderSize(d) > d.size()) return Fail(error, "movie: cut header");
	return Tags(d, HeaderSize(d), d.size(), out, error);
}

bool SkipFillStyles(Bits* r) {
	int n = r->Byte();
	if (n == 0xff) n = r->Word();
	for (int i = 0; i < n && !r->bad; i++) {
		int t = r->Byte();
		if (t == 0) {
			for (int k = 0; k < 4; k++) r->Byte();
		} else if (t == 0x10 || t == 0x12 || t == 0x13) {
			ReadMatrix(r);
			int k = r->Byte() & 15;
			for (int q = 0; q < 5 * k; q++) r->Byte();
			if (t == 0x13) r->Word();
		} else if (t >= 0x40 && t <= 0x43) {
			r->Word();
			ReadMatrix(r);
		} else {
			return false;
		}
	}
	return !r->bad;
}

void SkipLineStyles(Bits* r) {
	int n = r->Byte();
	if (n == 0xff) n = r->Word();
	for (int i = 0; i < n && !r->bad; i++)
		for (int k = 0; k < 6; k++) r->Byte();
}

struct ShapeInfo {
	int32_t         x0 = 0, x1 = 0, y0 = 0, y1 = 0;
	bool            edges = false;
	std::vector<Pt> pts; // edge ends, and curves at eight steps (for Reach)
};

bool ReadShape3(const std::vector<uint8_t>& d, const Tag& t, uint16_t* id, ShapeInfo* s) {
	std::vector<uint8_t> body(d.begin() + static_cast<std::ptrdiff_t>(t.body), d.begin() + static_cast<std::ptrdiff_t>(t.body + t.length));
	*id = U16(body, 0);
	Bits r(body, 2);
	int  n = static_cast<int>(r.U(5));
	s->x0 = r.S(n), s->x1 = r.S(n), s->y0 = r.S(n), s->y1 = r.S(n);
	r.Align();
	if (!SkipFillStyles(&r)) return false;
	SkipLineStyles(&r);
	int     nf = static_cast<int>(r.U(4)), nl = static_cast<int>(r.U(4));
	int64_t x = 0, y = 0;
	while (!r.bad) {
		if (r.U(1)) {
			s->edges = true;
			if (r.U(1)) {
				int     k  = static_cast<int>(r.U(4)) + 2;
				int64_t dx = 0, dy = 0;
				if (r.U(1)) dx = r.S(k), dy = r.S(k);
				else if (r.U(1))
					dy = r.S(k);
				else
					dx = r.S(k);
				s->pts.push_back({static_cast<double>(x), static_cast<double>(y)});
				x += dx, y += dy;
				s->pts.push_back({static_cast<double>(x), static_cast<double>(y)});
			} else {
				int     k  = static_cast<int>(r.U(4)) + 2;
				int64_t cx = r.S(k), cy = r.S(k), ax = r.S(k), ay = r.S(k);
				Pt      p0 {static_cast<double>(x), static_cast<double>(y)}, c {static_cast<double>(x + cx), static_cast<double>(y + cy)},
				    p1 {static_cast<double>(x + cx + ax), static_cast<double>(y + cy + ay)};
				for (int i = 0; i <= 8; i++) {
					double t = i / 8.0, u = 1.0 - t;
					s->pts.push_back({u * u * p0.x + 2 * u * t * c.x + t * t * p1.x, u * u * p0.y + 2 * u * t * c.y + t * t * p1.y});
				}
				x += cx + ax, y += cy + ay;
			}
		} else {
			uint32_t fl = r.U(5);
			if (fl == 0) break;
			if (fl & 1) {
				int k = static_cast<int>(r.U(5));
				x = r.S(k), y = r.S(k);
			}
			if (fl & 2) r.U(nf);
			if (fl & 4) r.U(nf);
			if (fl & 8) r.U(nl);
			if (fl & 16) {
				r.Align();
				if (!SkipFillStyles(&r)) return false;
				SkipLineStyles(&r);
				nf = static_cast<int>(r.U(4)), nl = static_cast<int>(r.U(4));
			}
		}
	}
	return !r.bad;
}

struct Place {
	int    depth = 0;
	int    id    = -1; // -1: no character
	bool   has_matrix = false;
	Matrix m;
	size_t id_at = 0; // offset of the character id in the movie
};

// position after the flags, depth and class name of a PlaceObject2/3 body; false if cut
bool PlaceFields(const std::vector<uint8_t>& d, const Tag& t, int* flags, size_t* r) {
	size_t q = t.body, end = t.body + t.length;
	if (q + (t.type == 70 ? 4 : 3) > end) return false;
	int fl = d[q], fl2 = t.type == 70 ? d[q + 1] : 0;
	*r     = q + (t.type == 70 ? 2 : 1) + 2;
	if (t.type == 70 && ((fl2 & 8) || ((fl2 & 16) && (fl & 2)))) {
		auto z = std::find(d.begin() + static_cast<std::ptrdiff_t>(*r), d.begin() + static_cast<std::ptrdiff_t>(end), 0);
		if (z == d.begin() + static_cast<std::ptrdiff_t>(end)) return false;
		*r = static_cast<size_t>(z - d.begin()) + 1;
	}
	*flags = fl;
	return true;
}

bool ReadSprite(const std::vector<uint8_t>& d, const Tag& t, uint16_t* id, std::vector<Place>* out, std::string* error) {
	if (t.length < 4) return Fail(error, "movie: short sprite");
	*id = U16(d, t.body);
	std::vector<Tag> inner;
	if (!Tags(d, t.body + 4, t.body + t.length, &inner, error)) return false;
	out->clear();
	for (const auto& it: inner) {
		if (it.type != 26 && it.type != 70) continue;
		int    fl = 0;
		size_t r  = 0;
		if (!PlaceFields(d, it, &fl, &r)) return Fail(error, "movie: cut PlaceObject");
		Place pl;
		pl.depth = U16(d, it.body + (it.type == 70 ? 2 : 1));
		if (fl & 2) {
			if (r + 2 > it.body + it.length) return Fail(error, "movie: cut PlaceObject");
			pl.id    = U16(d, r);
			pl.id_at = r;
			r += 2;
		}
		if (fl & 4) {
			std::vector<uint8_t> body(d.begin() + static_cast<std::ptrdiff_t>(r), d.begin() + static_cast<std::ptrdiff_t>(it.body + it.length));
			Bits                 bb(body, 0);
			pl.m          = ReadMatrix(&bb);
			pl.has_matrix = true;
			if (bb.bad) return Fail(error, "movie: cut matrix");
		}
		out->push_back(pl);
	}
	return true;
}

using NameTable = std::vector<std::pair<uint16_t, std::string>>;

bool ReadNames(const std::vector<uint8_t>& d, const Tag& t, NameTable* out, std::string* error) {
	out->clear();
	size_t end = t.body + t.length, q = t.body + 2;
	if (t.length < 2) return Fail(error, "movie: short name table");
	int n = U16(d, t.body);
	for (int i = 0; i < n; i++) {
		if (q + 2 > end) return Fail(error, "movie: cut name table");
		uint16_t id = U16(d, q);
		auto     z  = std::find(d.begin() + static_cast<std::ptrdiff_t>(q + 2), d.begin() + static_cast<std::ptrdiff_t>(end), 0);
		if (z == d.begin() + static_cast<std::ptrdiff_t>(end)) return Fail(error, "movie: cut name");
		size_t e = static_cast<size_t>(z - d.begin());
		out->emplace_back(id, std::string(d.begin() + static_cast<std::ptrdiff_t>(q + 2), z));
		q = e + 1;
	}
	return true;
}

std::vector<uint8_t> NamesBody(const NameTable& names) {
	std::vector<uint8_t> b(2);
	Put16(&b, 0, static_cast<uint16_t>(names.size()));
	for (const auto& [id, n]: names) {
		b.push_back(static_cast<uint8_t>(id));
		b.push_back(static_cast<uint8_t>(id >> 8));
		b.insert(b.end(), n.begin(), n.end());
		b.push_back(0);
	}
	return b;
}

struct Movie {
	std::vector<Tag>                       tags;
	std::map<uint16_t, ShapeInfo>          shapes;
	std::map<uint16_t, std::vector<Place>> sprites;
	std::map<uint16_t, size_t>             sprite_tag; // index into tags
	NameTable                              symbols;    // first SymbolClass, a repeated id keeps its first place
};

bool Load(const std::vector<uint8_t>& d, Movie* m, std::string* error) {
	if (!TopTags(d, &m->tags, error)) return false;
	bool have_symbols = false;
	for (size_t i = 0; i < m->tags.size(); i++) {
		const Tag& t = m->tags[i];
		if (t.type == 32) {
			uint16_t  id = 0;
			ShapeInfo s;
			if (!ReadShape3(d, t, &id, &s)) return Fail(error, "movie: shape not understood");
			m->shapes[id] = s;
		} else if (t.type == 39) {
			uint16_t           id = 0;
			std::vector<Place> pl;
			if (!ReadSprite(d, t, &id, &pl, error)) return false;
			m->sprites[id]    = pl;
			m->sprite_tag[id] = i;
		} else if (t.type == 76 && !have_symbols) {
			NameTable raw;
			if (!ReadNames(d, t, &raw, error)) return false;
			for (const auto& e: raw) {
				auto it = std::find_if(m->symbols.begin(), m->symbols.end(), [&](const auto& s) { return s.first == e.first; });
				if (it != m->symbols.end()) it->second = e.second;
				else
					m->symbols.push_back(e);
			}
			have_symbols = true;
		}
	}
	return true;
}

int64_t Round(double v) { return static_cast<int64_t>(std::nearbyint(v)); } // Python round(): halves to even

struct Side {
	const GfxSvg::Contour* c = nullptr;
	int                    left = 0, right = 0;
	std::vector<Pt>        poly;
	bool                   stroke = false;
};

std::vector<uint8_t> ShapeRecords(const std::vector<Side>& sides, double scale, Pt off, bool line, std::vector<std::pair<int64_t, int64_t>>* allpts) {
	BitWriter w;
	auto      T = [&](const Pt& p) { return std::pair<int64_t, int64_t> {Round(p.x * scale + off.x), Round(p.y * scale + off.y)}; };
	struct E {
		bool                         q;
		std::pair<int64_t, int64_t> a, b; // L: a = end; Q: a = control, b = end
	};
	for (const auto& sd: sides) {
		std::vector<E> pts;
		for (const auto& s: *sd.c) {
			if (s.kind == 'L') pts.push_back({false, T(s.p[1]), {}});
			else if (s.kind == 'Q')
				pts.push_back({true, T(s.p[1]), T(s.p[2])});
			else
				for (const auto& q: GfxSvg::CubicToQuads(s.p[0], s.p[1], s.p[2], s.p[3])) pts.push_back({true, T(q[1]), T(q[2])});
		}
		auto [x, y] = T((*sd.c)[0].p[0]);
		allpts->emplace_back(x, y);
		int n = SignedBits({x, y});
		w.U(0, 1);
		w.U(line ? 0b01111 : 0b00111, 5); // style change: line, fill1, fill0, move
		w.U(static_cast<uint64_t>(n), 5);
		w.S(x, n);
		w.S(y, n);
		w.U(static_cast<uint64_t>(sd.left), 1);
		w.U(static_cast<uint64_t>(sd.right), 1);
		if (line) w.U(sd.stroke ? 1 : 0, 1);
		for (const auto& e: pts) {
			if (!e.q) {
				auto [nx, ny] = e.a;
				int64_t dx = nx - x, dy = ny - y;
				if (dx == 0 && dy == 0) continue;
				int k = std::max(SignedBits({dx, dy}), 2);
				w.U(1, 1), w.U(1, 1), w.U(static_cast<uint64_t>(k - 2), 4), w.U(1, 1);
				w.S(dx, k), w.S(dy, k);
				x = nx, y = ny;
			} else {
				auto [cx, cy] = e.a;
				auto [ax, ay] = e.b;
				int64_t dd[4] = {cx - x, cy - y, ax - cx, ay - cy};
				if (dd[0] == 0 && dd[1] == 0 && dd[2] == 0 && dd[3] == 0) continue;
				int k = std::max(SignedBits({dd[0], dd[1], dd[2], dd[3]}), 2);
				w.U(1, 1), w.U(0, 1), w.U(static_cast<uint64_t>(k - 2), 4);
				for (auto v: dd) w.S(v, k);
				x = ax, y = ay;
			}
			allpts->emplace_back(x, y);
			allpts->push_back(e.a);
		}
	}
	w.U(0, 1), w.U(0, 5), w.Align();
	return w.Bytes();
}

void WriteRect(BitWriter* w, int64_t x0, int64_t x1, int64_t y0, int64_t y1) {
	int n = SignedBits({x0, x1, y0, y1});
	w->U(static_cast<uint64_t>(n), 5);
	for (auto v: {x0, x1, y0, y1}) w->S(v, n);
	w->Align();
}

bool Bounds(const Movie& m, const std::vector<Place>& pl, int32_t b[4]) {
	bool any = false;
	for (const auto& p: pl) {
		if (p.id < 0) continue;
		auto s = m.shapes.find(static_cast<uint16_t>(p.id));
		if (s == m.shapes.end() || !s->second.edges) continue;
		const ShapeInfo& i = s->second;
		if (!any) b[0] = i.x0, b[1] = i.x1, b[2] = i.y0, b[3] = i.y1, any = true;
		else
			b[0] = std::min(b[0], i.x0), b[1] = std::max(b[1], i.x1), b[2] = std::min(b[2], i.y0), b[3] = std::max(b[3], i.y1);
	}
	return any;
}

bool Number(const std::string& name, int* num) {
	size_t u = name.rfind('_');
	if (u == std::string::npos || u + 1 >= name.size() || name.size() - u > 6) return false;
	*num = 0;
	for (size_t i = u + 1; i < name.size(); i++) {
		if (name[i] < '0' || name[i] > '9') return false;
		*num = *num * 10 + (name[i] - '0');
	}
	return true;
}

// The farthest point of a sprite's shapes from (cx, cy), in the sprite's space.
double SpriteReach(const Movie& m, const std::vector<Place>& pl, double cx, double cy) {
	double r = 0;
	for (const auto& p: pl) {
		auto s = m.shapes.find(static_cast<uint16_t>(p.id));
		if (p.id < 0 || s == m.shapes.end()) continue;
		double tx = p.has_matrix ? p.m.tx : 0, ty = p.has_matrix ? p.m.ty : 0;
		for (const auto& q: s->second.pts) r = std::max(r, std::hypot(q.x + tx - cx, q.y + ty - cy));
	}
	return r;
}

// The same for glyph layers drawn at scale sc with offset off.
double GlyphReach(const std::vector<Layer>& layers, double sc, Pt off, double cx, double cy) {
	double r = 0;
	for (const auto& l: layers)
		for (const auto& it: l.items)
			for (const auto& c: it.contours)
				for (const auto& q: GfxSvg::Poly(c)) r = std::max(r, std::hypot(q.x * sc + off.x - cx, q.y * sc + off.y - cy));
	return r;
}

// {shape id: new DefineShape3 body} for the icons in glyphs: the glyph's colour layers go to the sprite's shapes in
// depth order, scaled with one scale for the whole set (the PS cross disc, Main_Button_30, over the glyph for 30)
bool ShapeBodies(const Movie& m, const GlyphSet& glyphs, const GfxSvg::SvgSource& svg, std::map<uint16_t, std::vector<uint8_t>>* out,
                 std::string* error) {
	out->clear();
	auto g30 = glyphs.find(30);
	if (g30 == glyphs.end()) return Fail(error, "glyph set: no entry for Main_Button_30");
	auto s30 = std::find_if(m.symbols.begin(), m.symbols.end(), [](const auto& s) {
		return s.second.size() >= 10 && s.second.compare(s.second.size() - 10, 10, "_Button_30") == 0;
	});
	if (s30 == m.symbols.end() || m.sprites.count(s30->first) == 0) return Fail(error, "movie: no Main_Button_30 sprite");
	int32_t b30[4];
	if (!Bounds(m, m.sprites.at(s30->first), b30)) return Fail(error, "movie: empty Main_Button_30");
	std::vector<Layer> l30;
	if (!GfxSvg::GlyphLayers(g30->second, svg, &l30, error)) return false;
	double e[4];
	if (!GfxSvg::Extent(l30, &e[0], &e[1], &e[2], &e[3])) return Fail(error, "glyph 30: empty");
	double scale = (b30[3] - b30[2]) / (e[3] - e[2]);
	const Pt rc {static_cast<double>(b30[0] + b30[1]) / 2, static_cast<double>(b30[2] + b30[3]) / 2}; // icon centre
	for (const auto& [sid, name]: m.symbols) {
		int num = 0;
		if (!Number(name, &num)) continue;
		auto g = glyphs.find(num);
		if (g == glyphs.end()) continue;
		auto sp = m.sprites.find(sid);
		if (sp == m.sprites.end()) return Fail(error, name + ": not a sprite");
		std::vector<Place> pl = sp->second;
		std::sort(pl.begin(), pl.end(), [](const Place& a, const Place& b) { return a.depth != b.depth ? a.depth < b.depth : a.id < b.id; });
		for (const auto& p: pl) {
			if (p.has_matrix && !(p.m.a == 1.0 && p.m.b == 0.0 && p.m.c == 0.0 && p.m.d == 1.0)) return Fail(error, name + ": scaled or turned shape");
			if (p.id < 0) return Fail(error, name + ": placement without a shape");
		}
		const GfxSvg::GlyphSpec& spec = g->second;
		std::vector<Layer>       raw;
		if (!GfxSvg::GlyphLayers(spec, svg, &raw, error)) return false;
		std::vector<Layer> layers = GfxSvg::MergeLayers(raw, pl.size());
		if (layers.size() > pl.size()) return Fail(error, name + ": more colour layers than shapes");
		int32_t b[4];
		if (!Bounds(m, pl, b)) return Fail(error, name + ": empty sprite");
		double s[4];
		if (!GfxSvg::Extent(layers, &s[0], &s[1], &s[2], &s[3])) return Fail(error, name + ": empty glyph");
		double sc   = scale * spec.grow;
		bool   bare = layers.size() == 1 && spec.kind != GfxSvg::GlyphSpec::Kind::Blank;
		if (bare) { // one layer, no backing: kept within the old icon's box
			double fx = (b[1] - b[0]) / (s[1] - s[0]), fy = (b[3] - b[2]) / (s[3] - s[2]);
			double fit = 1.0 * (fy < fx ? fy : fx);
			double big = scale * spec.grow;
			sc         = fit < big ? fit : big;
		}
		auto place = [&](double scale_now) {
			return Pt {static_cast<double>(b[0] + b[1]) / 2 - (s[0] + s[1]) / 2 * scale_now,
			           static_cast<double>(b[2] + b[3]) / 2 - (s[2] + s[3]) / 2 * scale_now};
		};
		if (num >= 34 && num <= 37) {
			// Shoulders and triggers: the game draws its hold ring round the icon (InputIconV2, around a 64 px circle
			// at the face button's centre). Steam's L/R/ZL/ZR shapes are larger than the PS ones and covered it, so
			// none reaches further from that centre than the game's own icon in the slot.
			const double own = SpriteReach(m, pl, rc.x, rc.y);
			for (int i = 0; i < 3 && own > 0; i++) {
				const double ours = GlyphReach(layers, sc, place(sc), rc.x, rc.y);
				if (ours <= own) break;
				sc *= own / ours;
			}
		}
		Pt off = place(sc);
		for (size_t k = 0; k < pl.size(); k++) {
			auto   id = static_cast<uint16_t>(pl[k].id);
			double tx = pl[k].has_matrix ? pl[k].m.tx : 0, ty = pl[k].has_matrix ? pl[k].m.ty : 0;
			if (k < layers.size()) (*out)[id] = DefineShape3(id, layers[k].rgba, layers[k].items, sc, Pt {off.x - tx, off.y - ty}, k == 0);
			else
				(*out)[id] = EmptyShape3(id);
		}
	}
	return true;
}

std::vector<uint8_t> Slice(const std::vector<uint8_t>& d, size_t a, size_t b) {
	return {d.begin() + static_cast<std::ptrdiff_t>(a), d.begin() + static_cast<std::ptrdiff_t>(b)};
}

void FinishLength(std::vector<uint8_t>* out) {
	auto n = static_cast<uint32_t>(out->size());
	for (int i = 0; i < 4; i++) (*out)[4 + i] = static_cast<uint8_t>(n >> (8 * i));
}

std::vector<uint8_t> RemapSprite(const std::vector<uint8_t>& d, const Tag& t, uint16_t new_id, const std::map<uint16_t, uint16_t>& cmap,
                                 const std::vector<Place>& places) {
	std::vector<uint8_t> body = Slice(d, t.body, t.body + t.length);
	Put16(&body, 0, new_id);
	for (const auto& p: places) {
		if (p.id < 0) continue;
		auto it = cmap.find(static_cast<uint16_t>(p.id));
		Put16(&body, p.id_at - t.body, it != cmap.end() ? it->second : static_cast<uint16_t>(p.id));
	}
	return body;
}

// the game's own icons: a 60-twip black stroke round the white backing
constexpr uint16_t kOutlineWidth = 60;

struct StockEntry {
	int         button;
	const char* entry;
};

// Main_Button numbers of PPSA38500's PS5 prompt movie -> Steam glyph names (controller_base/images/api/<style>); see
// gfxmovie.py SETS for the reasons behind each entry
const StockEntry kXbox[] = {{4, "shared_dpad_up"}, {5, "shared_dpad_down"}, {6, "shared_dpad_left"}, {7, "shared_dpad_right"},
                            {8, "shared_dpad"}, {9, "shared_dpad"}, {10, "shared_dpad_up,shared_dpad_down"},
                            {11, "shared_dpad_left,shared_dpad_right"}, {16, "shared_lstick_click"}, {25, "shared_rstick_click"},
                            {30, "shared_button_a"}, {31, "shared_button_b"}, {32, "shared_button_x"}, {33, "shared_button_y"},
                            {34, "xbox_lb"}, {35, "xbox_lt"}, {36, "xbox_rb"}, {37, "xbox_rt"}, {38, "disc+xbox_button_start"},
                            {39, "disc+xbox_button_select"}};
// Steam Controller 2026 (Steam's controller type 10): sc_l1/sc_r1 x1.25 to the letter height of Xbox LB/RB; 39 (the
// DualSense touch pad) is a trackpad click without its L label, as Kyty maps the trackpads to the touch pad
const StockEntry kSteamController[] = {
    {4, "shared_dpad_up"}, {5, "shared_dpad_down"}, {6, "shared_dpad_left"}, {7, "shared_dpad_right"}, {8, "shared_dpad"},
    {9, "shared_dpad"}, {10, "shared_dpad_up,shared_dpad_down"}, {11, "shared_dpad_left,shared_dpad_right"}, {16, "shared_l3"},
    {25, "shared_r3"}, {30, "shared_button_a"}, {31, "shared_button_b"}, {32, "shared_button_x"}, {33, "shared_button_y"},
    {34, "x1.25+sc_l1"}, {35, "sc_l2"}, {36, "x1.25+sc_r1"}, {37, "sc_r2"}, {38, "sd_button_menu"}, {39, "blank+sd_ltrackpad_click"}};
// Switch Pro: Nintendo's face layout (PS cross = B), no pair glyphs, so 8-11 are the generic cluster
const StockEntry kSwitchPro[] = {
    {4, "switchpro_dpad_up"}, {5, "switchpro_dpad_down"}, {6, "switchpro_dpad_left"}, {7, "switchpro_dpad_right"}, {8, "switchpro_dpad"},
    {9, "switchpro_dpad"}, {10, "switchpro_dpad"}, {11, "switchpro_dpad"}, {16, "switchpro_lstick_click"}, {25, "switchpro_rstick_click"},
    {30, "shared_button_b"}, {31, "shared_button_a"}, {32, "shared_button_y"}, {33, "shared_button_x"}, {34, "switchpro_l"},
    {35, "switchpro_l2"}, {36, "switchpro_r"}, {37, "switchpro_r2"}, {38, "switchpro_button_plus"}, {39, "switchpro_button_minus"}};

} // namespace

void BitWriter::U(uint64_t v, int n) {
	for (int i = n - 1; i >= 0; i--) {
		m_acc = (m_acc << 1) | ((v >> i) & 1);
		if (++m_n == 8) {
			m_out.push_back(static_cast<uint8_t>(m_acc));
			m_acc = 0, m_n = 0;
		}
	}
}

void BitWriter::Align() {
	if (m_n != 0) {
		m_out.push_back(static_cast<uint8_t>(m_acc << (8 - m_n)));
		m_acc = 0, m_n = 0;
	}
}

int SignedBits(std::initializer_list<int64_t> vals) {
	int n = 1;
	for (int64_t v: vals)
		while (n < 63 && !(-(int64_t {1} << (n - 1)) <= v && v < (int64_t {1} << (n - 1)))) n++;
	return n;
}

std::vector<uint8_t> TagBytes(int type, const std::vector<uint8_t>& body) {
	std::vector<uint8_t> o;
	if (body.size() < 0x3f) {
		auto h = static_cast<uint16_t>((type << 6) | static_cast<int>(body.size()));
		o      = {static_cast<uint8_t>(h), static_cast<uint8_t>(h >> 8)};
	} else {
		auto h = static_cast<uint16_t>((type << 6) | 0x3f);
		auto l = static_cast<uint32_t>(body.size());
		o      = {static_cast<uint8_t>(h), static_cast<uint8_t>(h >> 8), static_cast<uint8_t>(l), static_cast<uint8_t>(l >> 8),
		          static_cast<uint8_t>(l >> 16), static_cast<uint8_t>(l >> 24)};
	}
	Append(&o, body);
	return o;
}

std::vector<uint8_t> EmptyShape3(uint16_t id) {
	BitWriter w;
	WriteRect(&w, 0, 0, 0, 0);
	std::vector<uint8_t> b {static_cast<uint8_t>(id), static_cast<uint8_t>(id >> 8)};
	Append(&b, w.Bytes());
	b.insert(b.end(), {0, 0, 0, 0});
	return b;
}

// one solid fill; every contour gets the fill on the side(s) where the layer is inside; the outline (60 twips, black)
// goes round outer contours only, so letters cut out of a backing are not thickened
std::vector<uint8_t> DefineShape3(uint16_t id, const std::array<uint8_t, 4>& rgba, const std::vector<Item>& items, double scale, Pt off,
                                  bool outline) {
	std::vector<Side> sides;
	for (const auto& it: items) {
		for (const auto& c: it.contours) {
			// probe just left and right of the midpoint of the contour's longest polygon edge
			std::vector<Pt> P = GfxSvg::Poly(c);
			if (P.empty()) continue;
			size_t best = 0;
			double bl   = -1;
			for (size_t i = 0; i < P.size(); i++) {
				const Pt &a = P[i], &b = P[(i + 1) % P.size()];
				double    l = std::hypot(b.x - a.x, b.y - a.y);
				if (l > bl) bl = l, best = i;
			}
			const Pt &a = P[best], &b = P[(best + 1) % P.size()];
			double    dx = b.x - a.x, dy = b.y - a.y, L = std::hypot(dx, dy);
			if (L < 1e-9) continue;
			double mx = (a.x + b.x) / 2, my = (a.y + b.y) / 2;
			double q  = L / 4;
			double e  = q < 0.01 ? q : 0.01;
			// y down: the right of direction (dx, dy) is (-dy, dx)
			bool right = GfxSvg::Inside(Pt {mx - dy / L * e, my + dx / L * e}, items);
			bool left  = GfxSvg::Inside(Pt {mx + dy / L * e, my - dx / L * e}, items);
			if (left != right) {
				Side s;
				s.c = &c, s.left = left ? 1 : 0, s.right = right ? 1 : 0, s.poly = std::move(P);
				sides.push_back(std::move(s));
			}
		}
	}
	for (size_t i = 0; i < sides.size(); i++) {
		bool inner = false;
		for (size_t j = 0; j < sides.size() && !inner; j++)
			if (j != i && GfxSvg::PointInPolygon(sides[i].poly[0], sides[j].poly)) inner = true;
		sides[i].stroke = !inner;
	}
	std::vector<std::pair<int64_t, int64_t>> pts;
	std::vector<uint8_t>                     recs = ShapeRecords(sides, scale, off, outline, &pts);
	int64_t                                  x0 = 0, x1 = 0, y0 = 0, y1 = 0;
	for (size_t i = 0; i < pts.size(); i++) {
		auto [x, y] = pts[i];
		if (i == 0) x0 = x1 = x, y0 = y1 = y;
		x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
	}
	int64_t   h = outline ? (kOutlineWidth + 1) / 2 : 0;
	BitWriter w;
	WriteRect(&w, x0 - h, x1 + h, y0 - h, y1 + h);
	std::vector<uint8_t> body {static_cast<uint8_t>(id), static_cast<uint8_t>(id >> 8)};
	Append(&body, w.Bytes());
	body.insert(body.end(), {1, 0, rgba[0], rgba[1], rgba[2], rgba[3]});
	if (outline) body.insert(body.end(), {1, static_cast<uint8_t>(kOutlineWidth), static_cast<uint8_t>(kOutlineWidth >> 8), 0, 0, 0, 255, 0x11});
	else
		body.insert(body.end(), {0, 0x10});
	Append(&body, recs);
	return body;
}

bool StockGlyphSet(const std::string& pad, GlyphSet* out, std::string* error) {
	const StockEntry* t = nullptr;
	size_t            n = 0;
	if (pad == "xbox") t = kXbox, n = std::size(kXbox);
	else if (pad == "steamcontroller")
		t = kSteamController, n = std::size(kSteamController);
	else if (pad == "switchpro")
		t = kSwitchPro, n = std::size(kSwitchPro);
	else
		return Fail(error, "no glyph set for " + pad);
	out->clear();
	for (size_t i = 0; i < n; i++) {
		GfxSvg::GlyphSpec s;
		if (!GfxSvg::ParseGlyphSpec(t[i].entry, &s, error)) return false;
		(*out)[t[i].button] = s;
	}
	return true;
}

bool ReplaceGlyphs(const std::vector<uint8_t>& d, const GlyphSet& glyphs, const GfxSvg::SvgSource& svg, std::vector<uint8_t>* out,
                   std::string* error) {
	Movie m;
	if (!Load(d, &m, error)) return false;
	std::map<uint16_t, std::vector<uint8_t>> bodies;
	if (!ShapeBodies(m, glyphs, svg, &bodies, error)) return false;
	*out = Slice(d, 0, HeaderSize(d));
	for (const auto& t: m.tags) {
		auto it = t.type == 32 ? bodies.find(U16(d, t.body)) : bodies.end();
		if (it != bodies.end()) Append(out, TagBytes(32, it->second));
		else
			Append(out, Slice(d, t.header, t.body + t.length));
	}
	FinishLength(out);
	return true;
}

bool AddPlatformGlyphSets(const std::vector<uint8_t>& d, const std::vector<PlatformSet>& sets, const GfxSvg::SvgSource& svg,
                          std::vector<uint8_t>* out, std::string* error) {
	Movie m;
	if (!Load(d, &m, error)) return false;
	if (sets.empty() || sets.size() > 9) return Fail(error, "glyph sets: 1 to 9 sets");
	int next = 0, n56 = 0, n76 = 0;
	std::vector<size_t> abc_tags;
	for (size_t i = 0; i < m.tags.size(); i++) {
		const Tag& t = m.tags[i];
		if (t.type == 32 || t.type == 39) next = std::max(next, static_cast<int>(U16(d, t.body)) + 1);
		n56 += t.type == 56;
		n76 += t.type == 76;
		if (t.type == 82) abc_tags.push_back(i);
	}
	if (n56 != 1 || n76 < 1 || abc_tags.size() != 1) return Fail(error, "movie: needs one ExportAssets, a SymbolClass and one code block");
	std::map<uint16_t, std::string> icons;
	for (const auto& [sid, name]: m.symbols)
		if (name.find(".Main_Button_") != std::string::npos) icons[sid] = name;
	std::vector<uint8_t> defines;
	NameTable            names;
	std::vector<std::string> tags;
	for (const auto& set: sets) {
		if (set.tag.size() != 3) return Fail(error, "glyph sets: tag " + set.tag + " is not three letters");
		for (char c: set.tag)
			if (c < 'a' || c > 'z') return Fail(error, "glyph sets: tag " + set.tag + " is not lower case letters");
		tags.push_back(set.tag);
		std::map<uint16_t, std::vector<uint8_t>> bodies;
		if (!ShapeBodies(m, set.glyphs, svg, &bodies, error)) return false;
		std::map<uint16_t, uint16_t> cmap;
		for (auto& [c, body]: bodies) {
			if (next >= 0x10000) return Fail(error, "movie: out of character ids");
			cmap[c] = static_cast<uint16_t>(next);
			std::vector<uint8_t> b = body;
			Put16(&b, 0, static_cast<uint16_t>(next++));
			Append(&defines, TagBytes(32, b));
		}
		for (const auto& [sid, name]: icons) {
			if (next >= 0x10000) return Fail(error, "movie: out of character ids");
			auto sp = m.sprite_tag.find(sid);
			if (sp == m.sprite_tag.end()) return Fail(error, name + ": not a sprite");
			Append(&defines, TagBytes(39, RemapSprite(d, m.tags[sp->second], static_cast<uint16_t>(next), cmap, m.sprites.at(sid))));
			std::string nn = name;
			for (size_t p = nn.find("platform_ps5"); p != std::string::npos; p = nn.find("platform_ps5", p + 12)) nn.replace(p, 12, "platform_" + set.tag);
			names.emplace_back(static_cast<uint16_t>(next++), nn);
		}
	}
	const Tag& at = m.tags[abc_tags[0]];
	auto       z  = at.length > 4 ? std::find(d.begin() + static_cast<std::ptrdiff_t>(at.body + 4), d.begin() + static_cast<std::ptrdiff_t>(at.body + at.length), 0)
	                              : d.begin() + static_cast<std::ptrdiff_t>(at.body + at.length);
	if (z == d.begin() + static_cast<std::ptrdiff_t>(at.body + at.length)) return Fail(error, "movie: bad code block tag");
	size_t               a0 = static_cast<size_t>(z - d.begin()) + 1;
	std::vector<uint8_t> abc;
	if (!GfxAbc::AddPlatformSets(Slice(d, a0, at.body + at.length), tags, &abc, error)) return false;
	std::vector<uint8_t> abc_body = Slice(d, at.body, a0);
	Append(&abc_body, abc);
	*out = Slice(d, 0, HeaderSize(d));
	for (const auto& t: m.tags) {
		if (t.type == 56 || t.type == 76) {
			NameTable table;
			if (!ReadNames(d, t, &table, error)) return false;
			table.insert(table.end(), names.begin(), names.end());
			if (t.type == 56) Append(out, defines);
			Append(out, TagBytes(t.type, NamesBody(table)));
		} else if (t.type == 82) {
			Append(out, TagBytes(82, abc_body));
		} else {
			Append(out, Slice(d, t.header, t.body + t.length));
		}
	}
	if (out->size() > GfxAbc::kMaxMovie) return Fail(error, "movie: result too large");
	FinishLength(out);
	return true;
}

} // namespace Loader::GfxMovie

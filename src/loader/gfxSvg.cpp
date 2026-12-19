#include "loader/gfxSvg.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <memory>

// Byte equality with the Python prototype needs every multiply and add rounded on its own (see the header).
#ifdef __clang__
#pragma STDC FP_CONTRACT OFF
#endif

namespace Loader::GfxSvg {

namespace {

bool Fail(std::string* error, const std::string& message) {
	if (error != nullptr) *error = message;
	return false;
}

// float() of a whole string: surrounding spaces, one leading '+'
bool ToDouble(std::string s, double* out) {
	size_t a = s.find_first_not_of(" \t\r\n");
	size_t b = s.find_last_not_of(" \t\r\n");
	if (a == std::string::npos) return false;
	s = s.substr(a, b - a + 1);
	if (!s.empty() && s[0] == '+') s.erase(0, 1);
	if (s.empty() || s[0] == '+') return false;
	auto r = std::from_chars(s.data(), s.data() + s.size(), *out);
	return r.ec == std::errc() && r.ptr == s.data() + s.size();
}

// ---- a small XML reader: elements and attributes, enough for SVG files; text, comments, PIs, DOCTYPE skipped

struct Node {
	std::string                                      name; // local name (after any prefix)
	std::vector<std::pair<std::string, std::string>> attrs;
	std::vector<std::unique_ptr<Node>>               children;
	const std::string*                               Get(const char* key) const {
        for (const auto& a: attrs)
            if (a.first == key) return &a.second;
        return nullptr;
	}
};

constexpr int    kMaxDepth = 64;
constexpr size_t kMaxNodes = 20000;

bool Decode(const std::string& raw, std::string* out) {
	out->clear();
	for (size_t i = 0; i < raw.size(); i++) {
		char c = raw[i];
		if (c == '\t' || c == '\n' || c == '\r') {
			out->push_back(' ');
			continue;
		}
		if (c != '&') {
			out->push_back(c);
			continue;
		}
		size_t e = raw.find(';', i);
		if (e == std::string::npos) return false;
		std::string ent = raw.substr(i + 1, e - i - 1);
		if (ent == "amp") out->push_back('&');
		else if (ent == "lt")
			out->push_back('<');
		else if (ent == "gt")
			out->push_back('>');
		else if (ent == "quot")
			out->push_back('"');
		else if (ent == "apos")
			out->push_back('\'');
		else if (ent.size() > 1 && ent[0] == '#') {
			unsigned long v = 0;
			char*         end = nullptr;
			v                 = (ent[1] == 'x') ? std::strtoul(ent.c_str() + 2, &end, 16) : std::strtoul(ent.c_str() + 1, &end, 10);
			if (end == nullptr || *end != 0 || v == 0 || v > 0x10FFFF) return false;
			if (v < 0x80) out->push_back(static_cast<char>(v));
			else if (v < 0x800) {
				out->push_back(static_cast<char>(0xC0 | (v >> 6)));
				out->push_back(static_cast<char>(0x80 | (v & 0x3F)));
			} else if (v < 0x10000) {
				out->push_back(static_cast<char>(0xE0 | (v >> 12)));
				out->push_back(static_cast<char>(0x80 | ((v >> 6) & 0x3F)));
				out->push_back(static_cast<char>(0x80 | (v & 0x3F)));
			} else {
				out->push_back(static_cast<char>(0xF0 | (v >> 18)));
				out->push_back(static_cast<char>(0x80 | ((v >> 12) & 0x3F)));
				out->push_back(static_cast<char>(0x80 | ((v >> 6) & 0x3F)));
				out->push_back(static_cast<char>(0x80 | (v & 0x3F)));
			}
		} else
			return false;
		i = e;
	}
	return true;
}

bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

bool ParseXml(const std::string& s, std::unique_ptr<Node>* root, std::string* error) {
	std::vector<Node*> stack;
	size_t             nodes = 0;
	size_t             i     = 0;
	if (s.size() >= 3 && static_cast<uint8_t>(s[0]) == 0xEF && static_cast<uint8_t>(s[1]) == 0xBB && static_cast<uint8_t>(s[2]) == 0xBF) i = 3;
	auto skip_to = [&](const char* end) {
		size_t e = s.find(end, i);
		if (e == std::string::npos) return false;
		i = e + std::strlen(end);
		return true;
	};
	while (true) {
		size_t lt = s.find('<', i);
		if (lt == std::string::npos) break;
		i = lt;
		if (s.compare(i, 2, "<?") == 0) {
			if (!skip_to("?>")) return Fail(error, "xml: unterminated <?");
		} else if (s.compare(i, 4, "<!--") == 0) {
			if (!skip_to("-->")) return Fail(error, "xml: unterminated comment");
		} else if (s.compare(i, 9, "<![CDATA[") == 0) {
			if (!skip_to("]]>")) return Fail(error, "xml: unterminated CDATA");
		} else if (s.compare(i, 2, "<!") == 0) {
			size_t gt = s.find('>', i), br = s.find('[', i);
			if (br != std::string::npos && br < gt) {
				if (!skip_to("]>")) return Fail(error, "xml: unterminated DOCTYPE");
			} else if (!skip_to(">"))
				return Fail(error, "xml: unterminated <!");
		} else if (s.compare(i, 2, "</") == 0) {
			size_t gt = s.find('>', i);
			if (gt == std::string::npos || stack.empty()) return Fail(error, "xml: stray end tag");
			std::string name = s.substr(i + 2, gt - i - 2);
			while (!name.empty() && IsSpace(name.back())) name.pop_back();
			size_t colon = name.rfind(':');
			if (colon != std::string::npos) name = name.substr(colon + 1);
			if (name != stack.back()->name) return Fail(error, "xml: end tag " + name + " does not match");
			stack.pop_back();
			i = gt + 1;
			if (stack.empty()) break;
		} else {
			if (*root && stack.empty()) return Fail(error, "xml: second root element");
			if (++nodes > kMaxNodes || stack.size() >= kMaxDepth) return Fail(error, "xml: too many or too deep elements");
			size_t p = i + 1;
			while (p < s.size() && !IsSpace(s[p]) && s[p] != '/' && s[p] != '>') p++;
			auto node = std::make_unique<Node>();
			node->name  = s.substr(i + 1, p - i - 1);
			size_t colon = node->name.rfind(':');
			if (colon != std::string::npos) node->name = node->name.substr(colon + 1);
			if (node->name.empty()) return Fail(error, "xml: empty tag name");
			bool closed = false;
			while (true) {
				while (p < s.size() && IsSpace(s[p])) p++;
				if (p >= s.size()) return Fail(error, "xml: unterminated tag");
				if (s[p] == '>') {
					p++;
					break;
				}
				if (s.compare(p, 2, "/>") == 0) {
					p += 2;
					closed = true;
					break;
				}
				size_t n = p;
				while (n < s.size() && !IsSpace(s[n]) && s[n] != '=' && s[n] != '>' && s[n] != '/') n++;
				std::string key = s.substr(p, n - p);
				p               = n;
				while (p < s.size() && IsSpace(s[p])) p++;
				if (key.empty() || p >= s.size() || s[p] != '=') return Fail(error, "xml: attribute without value");
				p++;
				while (p < s.size() && IsSpace(s[p])) p++;
				if (p >= s.size() || (s[p] != '"' && s[p] != '\'')) return Fail(error, "xml: unquoted attribute");
				size_t q = s.find(s[p], p + 1);
				if (q == std::string::npos) return Fail(error, "xml: unterminated attribute");
				std::string value;
				if (!Decode(s.substr(p + 1, q - p - 1), &value)) return Fail(error, "xml: bad entity");
				node->attrs.emplace_back(key, value);
				p = q + 1;
			}
			Node* raw = node.get();
			if (stack.empty()) *root = std::move(node);
			else
				stack.back()->children.push_back(std::move(node));
			if (!closed) stack.push_back(raw);
			i = p;
			if (closed && stack.empty()) break;
		}
	}
	if (!*root) return Fail(error, "xml: no root element");
	if (!stack.empty()) return Fail(error, "xml: unclosed element " + stack.back()->name);
	return true;
}

// ---- colours

bool Hex(char c, int* v) {
	if (c >= '0' && c <= '9') *v = c - '0';
	else if (c >= 'a' && c <= 'f')
		*v = c - 'a' + 10;
	else
		return false;
	return true;
}

bool Color(std::string v, std::array<uint8_t, 4>* out) {
	size_t a = v.find_first_not_of(" \t\r\n"), b = v.find_last_not_of(" \t\r\n");
	v        = a == std::string::npos ? std::string() : v.substr(a, b - a + 1);
	for (auto& c: v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	if (v == "white") {
		*out = {255, 255, 255, 255};
		return true;
	}
	if (v == "black") {
		*out = {0, 0, 0, 255};
		return true;
	}
	int h[6];
	if (v.size() == 7 && v[0] == '#') {
		for (int k = 0; k < 6; k++)
			if (!Hex(v[1 + k], &h[k])) return false;
		*out = {static_cast<uint8_t>(h[0] * 16 + h[1]), static_cast<uint8_t>(h[2] * 16 + h[3]), static_cast<uint8_t>(h[4] * 16 + h[5]), 255};
		return true;
	}
	if (v.size() == 4 && v[0] == '#') {
		for (int k = 0; k < 3; k++)
			if (!Hex(v[1 + k], &h[k])) return false;
		*out = {static_cast<uint8_t>(h[0] * 17), static_cast<uint8_t>(h[1] * 17), static_cast<uint8_t>(h[2] * 17), 255};
		return true;
	}
	return false;
}

const std::array<uint8_t, 4> kWhite {255, 255, 255, 255};

// ---- path data: tokens as re.findall(r'[MmLlHhVvCcQqZz]|NUM') finds them (anything else is skipped)

bool IsDigit(char c) { return c >= '0' && c <= '9'; }

size_t MatchNumber(const std::string& d, size_t i) {
	size_t p = i;
	if (p < d.size() && (d[p] == '-' || d[p] == '+')) p++;
	size_t m = p;
	if (m < d.size() && IsDigit(d[m])) {
		while (m < d.size() && IsDigit(d[m])) m++;
		if (m < d.size() && d[m] == '.') m++;
		while (m < d.size() && IsDigit(d[m])) m++;
	} else if (m + 1 < d.size() && d[m] == '.' && IsDigit(d[m + 1])) {
		m++;
		while (m < d.size() && IsDigit(d[m])) m++;
	} else {
		return 0;
	}
	if (m < d.size() && (d[m] == 'e' || d[m] == 'E')) {
		size_t e = m + 1;
		if (e < d.size() && (d[e] == '-' || d[e] == '+')) e++;
		if (e < d.size() && IsDigit(d[e])) {
			while (e < d.size() && IsDigit(d[e])) e++;
			m = e;
		}
	}
	return m - i;
}

Segment Line(const Pt& a, const Pt& b) {
	Segment s;
	s.kind = 'L', s.p[0] = a, s.p[1] = b;
	return s;
}

int Points(char kind) { return kind == 'L' ? 2 : kind == 'Q' ? 3 : 4; }

// polygons of an item, computed once (gfxmovie.py recomputes them per test; the results are the same)
struct Prepared {
	std::vector<std::pair<std::vector<std::vector<Pt>>, bool>> items;
	explicit Prepared(const std::vector<Item>& in) {
		for (const auto& it: in) {
			std::vector<std::vector<Pt>> polys;
			for (const auto& c: it.contours) polys.push_back(Poly(c));
			items.emplace_back(std::move(polys), it.even_odd);
		}
	}
	bool Inside(const Pt& pt) const {
		for (const auto& [polys, eo]: items) {
			int w = 0, cross = 0;
			for (const auto& P: polys) {
				for (size_t i = 0; i < P.size(); i++) {
					const Pt& a = P[i];
					const Pt& b = P[(i + 1) % P.size()];
					if ((a.y <= pt.y) != (b.y <= pt.y)) {
						double xi = a.x + (pt.y - a.y) * (b.x - a.x) / (b.y - a.y);
						if (xi > pt.x) {
							w += b.y > a.y ? 1 : -1;
							cross++;
						}
					}
				}
			}
			if (eo ? (cross % 2 == 1) : (w != 0)) return true;
		}
		return false;
	}
};

Pt At(const Pt& p0, const Pt& c1, const Pt& c2, const Pt& p3, double t) {
	Pt r;
	r.x = std::pow(1 - t, 3.0) * p0.x + 3 * std::pow(1 - t, 2.0) * t * c1.x + 3 * (1 - t) * t * t * c2.x + std::pow(t, 3.0) * p3.x;
	r.y = std::pow(1 - t, 3.0) * p0.y + 3 * std::pow(1 - t, 2.0) * t * c1.y + 3 * (1 - t) * t * t * c2.y + std::pow(t, 3.0) * p3.y;
	return r;
}

void AddLayer(std::vector<Layer>* out, const std::array<uint8_t, 4>& col, Item item) {
	if (!out->empty() && out->back().rgba == col) out->back().items.push_back(std::move(item));
	else {
		Layer l;
		l.rgba = col;
		l.items.push_back(std::move(item));
		out->push_back(std::move(l));
	}
}

bool Attr(const Node& n, const char* key, const char* fallback, double* out) {
	const std::string* v = n.Get(key);
	if (v == nullptr) {
		if (fallback == nullptr) return false;
		return ToDouble(fallback, out);
	}
	return ToDouble(*v, out);
}

bool Walk(const Node& el, bool skip, std::vector<Layer>* out, std::string* error) {
	const std::string& tag = el.name;
	if (tag == "defs" || tag == "clipPath" || tag == "mask") skip = true;
	if (el.Get("transform") != nullptr && !skip) return Fail(error, "svg: transform not handled");
	if (!skip && (tag == "path" || tag == "rect" || tag == "circle")) {
		const std::string*     fill = el.Get("fill");
		std::array<uint8_t, 4> col {};
		const std::string*     opacity = el.Get("opacity");
		if (Color(fill != nullptr ? *fill : std::string("black"), &col) && (opacity == nullptr || *opacity != "0")) {
			Item item;
			if (tag == "path") {
				const std::string* d = el.Get("d");
				if (d == nullptr) return Fail(error, "svg: path without d");
				if (!ParsePath(*d, &item.contours, error)) return false;
			} else if (tag == "rect") {
				double x = 0, y = 0, w = 0, h = 0, rx = 0;
				bool   ok = Attr(el, "x", "0", &x) && Attr(el, "y", "0", &y) && Attr(el, "width", nullptr, &w) &&
				          Attr(el, "height", nullptr, &h);
				ok        = ok && (el.Get("rx") != nullptr ? Attr(el, "rx", nullptr, &rx) : Attr(el, "ry", "0", &rx));
				if (!ok) return Fail(error, "svg: bad rect");
				item.contours = RectPath(x, y, w, h, rx);
			} else {
				double cx = 0, cy = 0, r = 0;
				if (!(Attr(el, "cx", nullptr, &cx) && Attr(el, "cy", nullptr, &cy) && Attr(el, "r", nullptr, &r)))
					return Fail(error, "svg: bad circle");
				item.contours = RectPath(cx - r, cy - r, 2 * r, 2 * r, r);
			}
			const std::string* rule = el.Get("fill-rule");
			item.even_odd           = rule != nullptr && *rule == "evenodd";
			AddLayer(out, col, std::move(item));
		}
	}
	for (const auto& ch: el.children)
		if (!Walk(*ch, skip, out, error)) return false;
	return true;
}

bool Load(const std::string& name, const SvgSource& source, std::vector<Layer>* out, std::string* error) {
	std::string text;
	if (!source(name, &text, error)) return false;
	if (text.size() > kMaxSvg) return Fail(error, name + ": file too large");
	if (!SvgLayers(text, out, error)) {
		if (error != nullptr) *error = name + ": " + *error;
		return false;
	}
	return true;
}

} // namespace

bool ParseGlyphSpec(const std::string& entry, GlyphSpec* out, std::string* error) {
	*out          = GlyphSpec();
	std::string x = entry;
	size_t      plus = x.find('+');
	if (!x.empty() && x[0] == 'x' && plus != std::string::npos) {
		std::string f = x.substr(1, plus - 1), digits;
		for (char c: f)
			if (c != '.') digits.push_back(c);
		bool all = !digits.empty();
		for (char c: digits) all = all && IsDigit(c);
		if (all) {
			if (!ToDouble(f, &out->grow)) return Fail(error, "glyph entry " + entry + ": bad size factor");
			x    = x.substr(plus + 1);
			plus = x.find('+');
			if (!x.empty() && x[0] == 'x' && plus != std::string::npos) return Fail(error, "glyph entry " + entry + ": two size factors");
		}
	}
	if (x.rfind("disc+", 0) == 0) {
		out->kind = GlyphSpec::Kind::Disc;
		x         = x.substr(5);
	} else if (x.rfind("blank+", 0) == 0) {
		out->kind = GlyphSpec::Kind::Blank;
		x         = x.substr(6);
	}
	size_t p = 0;
	while (true) {
		size_t c = x.find(',', p);
		out->names.push_back(x.substr(p, c == std::string::npos ? std::string::npos : c - p));
		if (out->names.back().empty()) return Fail(error, "glyph entry " + entry + ": empty name");
		for (char ch: out->names.back())
			if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '_' || ch == '-')) return Fail(error, "glyph entry " + entry + ": bad name");
		if (c == std::string::npos) break;
		p = c + 1;
	}
	if (out->kind != GlyphSpec::Kind::Plain && out->names.size() != 1) return Fail(error, "glyph entry " + entry + ": one name only");
	return true;
}

bool ParsePath(const std::string& d, std::vector<Contour>* out, std::string* error) {
	struct Tok {
		char   letter;
		double v;
	};
	std::vector<Tok> toks;
	for (size_t i = 0; i < d.size();) {
		if (std::strchr("MmLlHhVvCcQqZz", d[i]) != nullptr && d[i] != 0) {
			toks.push_back({d[i], 0});
			i++;
			continue;
		}
		size_t n = MatchNumber(d, i);
		if (n == 0) {
			i++;
			continue;
		}
		double v = 0;
		if (!ToDouble(d.substr(i, n), &v)) return Fail(error, "path: bad number");
		toks.push_back({0, v});
		i += n;
	}
	out->clear();
	size_t  i   = 0;
	char    cmd = 0;
	Pt      cur, start;
	Contour segs;
	bool    bad = false;
	auto    num = [&]() {
        if (i >= toks.size() || toks[i].letter != 0) {
            bad = true;
            return 0.0;
        }
        return toks[i++].v;
	};
	auto close = [&]() {
		if (cur != start) segs.push_back(Line(cur, start));
	};
	while (i < toks.size()) {
		if (toks[i].letter != 0) cmd = toks[i++].letter;
		if (cmd == 0) return Fail(error, "path: number before the first command");
		bool rel = std::islower(static_cast<unsigned char>(cmd)) != 0;
		char c   = static_cast<char>(std::toupper(static_cast<unsigned char>(cmd)));
		Pt   o   = rel ? cur : Pt {0.0, 0.0};
		if (c == 'Z') {
			close();
			if (!segs.empty()) out->push_back(segs);
			segs.clear();
			cur = start;
			if (i < toks.size() && toks[i].letter == 0) return Fail(error, "path: number after Z");
			continue;
		}
		if (c == 'M') {
			if (!segs.empty()) {
				close();
				out->push_back(segs);
				segs.clear();
			}
			double x = o.x + num();
			double y = o.y + num();
			cur = start = Pt {x, y};
			cmd         = rel ? 'l' : 'L';
		} else if (c == 'L') {
			double x = o.x + num();
			double y = o.y + num();
			Pt     p {x, y};
			segs.push_back(Line(cur, p));
			cur = p;
		} else if (c == 'H') {
			Pt p {(rel ? cur.x : 0.0) + num(), cur.y};
			segs.push_back(Line(cur, p));
			cur = p;
		} else if (c == 'V') {
			Pt p {cur.x, (rel ? cur.y : 0.0) + num()};
			segs.push_back(Line(cur, p));
			cur = p;
		} else {
			Segment s;
			s.kind = c;
			s.p[0] = cur;
			int k  = c == 'C' ? 3 : 2;
			for (int j = 1; j <= k; j++) {
				double x = o.x + num();
				double y = o.y + num();
				s.p[j]   = Pt {x, y};
			}
			segs.push_back(s);
			cur = s.p[k];
		}
		if (bad) return Fail(error, "path: missing number");
	}
	if (!segs.empty()) {
		close();
		out->push_back(segs);
	}
	return true;
}

bool SvgLayers(const std::string& svg, std::vector<Layer>* out, std::string* error) {
	std::unique_ptr<Node> root;
	out->clear();
	if (!ParseXml(svg, &root, error)) return false;
	return Walk(*root, false, out, error);
}

bool GlyphLayers(const GlyphSpec& spec, const SvgSource& source, std::vector<Layer>* out, std::string* error) {
	out->clear();
	if (spec.names.empty()) return Fail(error, "glyph: no name");
	if (spec.kind == GlyphSpec::Kind::Disc) {
		// Steam's bare line art (Xbox Start/View) on the white disc of its light face buttons (centre 16,16, radius
		// 14.5), in their glyph colour, fitted into a 13 x 13 box like the letters on A/B/X/Y
		std::vector<Layer> art;
		if (!Load(spec.names[0], source, &art, error)) return false;
		double x0 = 0, x1 = 0, y0 = 0, y1 = 0;
		if (!Extent(art, &x0, &x1, &y0, &y1)) return Fail(error, spec.names[0] + ": empty glyph");
		double box = 13.0;
		double k = box / std::max(x1 - x0, y1 - y0), cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
		Layer  disc, lines;
		disc.rgba = kWhite;
		disc.items.push_back({RectPath(1.5, 1.5, 29, 29, 14.5), false});
		lines.rgba = {0x0E, 0x14, 0x1B, 255};
		for (const auto& l: art) {
			for (auto it: l.items) {
				for (auto& c: it.contours)
					for (auto& s: c)
						for (int j = 0; j < Points(s.kind); j++) s.p[j] = Pt {16 + (s.p[j].x - cx) * k, 16 + (s.p[j].y - cy) * k};
				lines.items.push_back(std::move(it));
			}
		}
		out->push_back(std::move(disc));
		out->push_back(std::move(lines));
		return true;
	}
	if (spec.kind == GlyphSpec::Kind::Blank) {
		std::vector<Layer> all;
		if (!Load(spec.names[0], source, &all, error)) return false;
		Layer white;
		white.rgba = kWhite;
		for (const auto& l: all)
			if (l.rgba == kWhite) white.items.insert(white.items.end(), l.items.begin(), l.items.end());
		out->push_back(std::move(white));
		return true;
	}
	if (!Load(spec.names[0], source, out, error)) return false;
	for (size_t e = 1; e < spec.names.size(); e++) {
		std::vector<Layer> extra;
		if (!Load(spec.names[e], source, &extra, error)) return false;
		for (size_t m = 1; m < extra.size(); m++) {
			int j = -1;
			for (int q = static_cast<int>(out->size()) - 1; q >= 0; q--)
				if ((*out)[q].rgba == extra[m].rgba) {
					j = q;
					break;
				}
			if (j >= 0 && j == static_cast<int>(out->size()) - 1) {
				auto& dst = (*out)[j].items;
				dst.insert(dst.end(), extra[m].items.begin(), extra[m].items.end());
			} else
				out->push_back(extra[m]);
		}
	}
	return true;
}

std::vector<Layer> MergeLayers(const std::vector<Layer>& in, size_t room, int grid) {
	std::vector<Layer> layers = in;
	if (layers.size() <= room) return layers;
	double x0 = 0, x1 = 0, y0 = 0, y1 = 0;
	if (!Extent(layers, &x0, &x1, &y0, &y1)) return layers;
	std::vector<Pt> pts;
	for (int i = 0; i < grid; i++)
		for (int j = 0; j < grid; j++) pts.push_back(Pt {x0 + (x1 - x0) * (i + 0.5) / grid, y0 + (y1 - y0) * (j + 0.5) / grid});
	std::vector<std::vector<bool>> cover;
	for (const auto& l: layers) {
		Prepared          p(l.items);
		std::vector<bool> c(pts.size());
		for (size_t k = 0; k < pts.size(); k++) c[k] = p.Inside(pts[k]);
		cover.push_back(std::move(c));
	}
	auto overlap = [&](size_t a, size_t b) {
		for (size_t k = 0; k < pts.size(); k++)
			if (cover[a][k] && cover[b][k]) return true;
		return false;
	};
	size_t k = layers.size() - 1;
	while (layers.size() > room && k > 0) {
		int j = -1;
		for (int q = static_cast<int>(k) - 1; q >= 0; q--)
			if (layers[q].rgba == layers[k].rgba) {
				j = q;
				break;
			}
		bool free = j >= 0;
		for (size_t m = static_cast<size_t>(j + 1); free && m < k; m++)
			if (overlap(m, k)) free = false;
		if (free) {
			layers[j].items.insert(layers[j].items.end(), layers[k].items.begin(), layers[k].items.end());
			for (size_t q = 0; q < pts.size(); q++) cover[j][q] = cover[j][q] || cover[k][q];
			layers.erase(layers.begin() + static_cast<std::ptrdiff_t>(k));
			cover.erase(cover.begin() + static_cast<std::ptrdiff_t>(k));
			k = layers.size() - 1;
		} else {
			k--;
		}
	}
	return layers;
}

std::vector<Pt> Flatten(const Segment& s, int n) {
	if (s.kind == 'L') return {s.p[0], s.p[1]};
	std::vector<Pt> pts;
	for (int i = 0; i <= n; i++) {
		double t = static_cast<double>(i) / n;
		if (s.kind == 'Q') {
			const Pt &p0 = s.p[0], &c = s.p[1], &p1 = s.p[2];
			pts.push_back(Pt {std::pow(1 - t, 2.0) * p0.x + 2 * (1 - t) * t * c.x + t * t * p1.x,
			                  std::pow(1 - t, 2.0) * p0.y + 2 * (1 - t) * t * c.y + t * t * p1.y});
		} else {
			pts.push_back(At(s.p[0], s.p[1], s.p[2], s.p[3], t));
		}
	}
	return pts;
}

std::vector<Pt> Poly(const Contour& c) {
	std::vector<Pt> pts;
	for (const auto& s: c) {
		auto f = Flatten(s);
		pts.insert(pts.end(), f.begin(), f.end() - 1);
	}
	return pts;
}

bool Inside(const Pt& pt, const std::vector<Item>& items) { return Prepared(items).Inside(pt); }

bool PointInPolygon(const Pt& pt, const std::vector<Pt>& P) {
	bool c = false;
	for (size_t i = 0; i < P.size(); i++) {
		const Pt& a = P[i];
		const Pt& b = P[(i + 1) % P.size()];
		if ((a.y > pt.y) != (b.y > pt.y) && pt.x < a.x + (pt.y - a.y) * (b.x - a.x) / (b.y - a.y)) c = !c;
	}
	return c;
}

bool Extent(const std::vector<Layer>& layers, double* x0, double* x1, double* y0, double* y1) {
	bool any = false;
	for (const auto& l: layers)
		for (const auto& it: l.items)
			for (const auto& c: it.contours)
				for (const auto& p: Poly(c)) {
					if (!any) {
						*x0 = *x1 = p.x;
						*y0 = *y1 = p.y;
						any       = true;
					}
					*x0 = std::min(*x0, p.x), *x1 = std::max(*x1, p.x);
					*y0 = std::min(*y0, p.y), *y1 = std::max(*y1, p.y);
				}
	return any;
}

std::array<std::array<Pt, 3>, 4> CubicToQuads(const Pt& p0, const Pt& c1, const Pt& c2, const Pt& p3) {
	std::array<std::array<Pt, 3>, 4> out {};
	const int                        n = 4;
	for (int i = 0; i < n; i++) {
		double t0 = static_cast<double>(i) / n, t1 = static_cast<double>(i + 1) / n;
		Pt     a = At(p0, c1, c2, p3, t0), b = At(p0, c1, c2, p3, t1);
		Pt     m = At(p0, c1, c2, p3, (t0 + t1) / 2);
		// quadratic through a and b whose midpoint is m: control = 2m - (a+b)/2
		out[i] = {a, Pt {2 * m.x - (a.x + b.x) / 2, 2 * m.y - (a.y + b.y) / 2}, b};
	}
	return out;
}

std::vector<Contour> RectPath(double x, double y, double w, double h, double rx) {
	rx = std::min({rx, w / 2, h / 2});
	auto C = [](Pt a, Pt b, Pt c, Pt d) {
		Segment s;
		s.kind = 'C', s.p = {a, b, c, d};
		return s;
	};
	if (rx <= 0) {
		return {{Line({x, y}, {x + w, y}), Line({x + w, y}, {x + w, y + h}), Line({x + w, y + h}, {x, y + h}), Line({x, y + h}, {x, y})}};
	}
	double k = 0.5523 * rx;
	double a = x + rx, b = x + w - rx, c = y + rx, d = y + h - rx;
	return {{Line({a, y}, {b, y}), C({b, y}, {b + k, y}, {x + w, c - k}, {x + w, c}), Line({x + w, c}, {x + w, d}),
	         C({x + w, d}, {x + w, d + k}, {b + k, y + h}, {b, y + h}), Line({b, y + h}, {a, y + h}),
	         C({a, y + h}, {a - k, y + h}, {x, d + k}, {x, d}), Line({x, d}, {x, c}), C({x, c}, {x, c - k}, {a - k, y}, {a, y})}};
}

} // namespace Loader::GfxSvg

#ifndef LOADER_GFX_SVG_H_
#define LOADER_GFX_SVG_H_

// Reads Steam's controller glyph SVGs (controller_base/images/api/<style>/*.svg in the user's own Steam install) into
// filled colour layers, for the controller-glyph switch (see gfxMovie.h). The subset handled is what those files use:
// <path> (M L H V C Q Z, absolute and relative), <rect> (with rx/ry), <circle>, a fill attribute in #rgb, #rrggbb,
// white or black, fill-rule evenodd. Elements in <defs>, <clipPath> and <mask> are skipped; a transform outside them
// is refused. Port of gfxmovie.py (design/pad-glyphs), whose output it matches byte for byte; the arithmetic follows
// the Python expression by expression, so this file is compiled without floating-point contraction.

#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Loader::GfxSvg {

constexpr size_t kMaxSvg = 1u << 20; // one glyph file

struct Pt {
	double x = 0, y = 0;
	bool   operator==(const Pt& o) const { return x == o.x && y == o.y; }
	bool   operator!=(const Pt& o) const { return !(*this == o); }
};

// 'L' (p[0..1]), 'Q' (p[0..2]: start, control, end), 'C' (p[0..3]: start, two controls, end)
struct Segment {
	char              kind = 'L';
	std::array<Pt, 4> p {};
};

using Contour = std::vector<Segment>; // closed
struct Item {                         // one filled element
	std::vector<Contour> contours;
	bool                 even_odd = false;
};
struct Layer {
	std::array<uint8_t, 4> rgba {};
	std::vector<Item>      items;
};

// A Main_Button entry of a glyph set: one glyph, or several drawn as one (d-pad pairs); Disc puts Steam's bare line
// art on the white disc of its face buttons; Blank keeps only the glyph's white shapes (its label dropped); grow
// scales the glyph against the set's common scale.
struct GlyphSpec {
	enum class Kind { Plain, Disc, Blank };
	Kind                     kind = Kind::Plain;
	std::vector<std::string> names;
	double                   grow = 1.0;
};

// "name", "a,b" (drawn as one), "disc+name", "blank+name", "x<factor>+<entry>"
bool ParseGlyphSpec(const std::string& entry, GlyphSpec* out, std::string* error);

// name -> SVG text (from the user's Steam install; tests read a folder)
using SvgSource = std::function<bool(const std::string& name, std::string* text, std::string* error)>;

bool ParsePath(const std::string& d, std::vector<Contour>* out, std::string* error);
bool SvgLayers(const std::string& svg, std::vector<Layer>* out, std::string* error);
bool GlyphLayers(const GlyphSpec& spec, const SvgSource& source, std::vector<Layer>* out, std::string* error);

// fewer layers when the sprite has fewer shapes (the picture does not change, see gfxmovie.py merge_layers)
std::vector<Layer> MergeLayers(const std::vector<Layer>& layers, size_t room, int grid = 96);

std::vector<Pt> Flatten(const Segment& s, int n = 12);
std::vector<Pt> Poly(const Contour& c);
bool            Inside(const Pt& pt, const std::vector<Item>& items);
bool            PointInPolygon(const Pt& pt, const std::vector<Pt>& poly); // even-odd
bool            Extent(const std::vector<Layer>& layers, double* x0, double* x1, double* y0, double* y1);
std::array<std::array<Pt, 3>, 4> CubicToQuads(const Pt& p0, const Pt& c1, const Pt& c2, const Pt& p3);
std::vector<Contour>             RectPath(double x, double y, double w, double h, double rx);

} // namespace Loader::GfxSvg

#endif

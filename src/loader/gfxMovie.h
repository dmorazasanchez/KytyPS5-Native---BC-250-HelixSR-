#ifndef LOADER_GFX_MOVIE_H_
#define LOADER_GFX_MOVIE_H_

// Builds PPSA38500's prompt icon movie (input_icons.gfx, a Scaleform GFx movie: SWF tags with a "GFX" signature) with
// extra icon sets drawn from Steam's controller glyphs, for the controller-glyph switch. Each set gets its own copies
// of the icon sprites (new character ids, new DefineShape3 shapes built from the glyph's colour layers with the game's
// black outline round the outer contours), its names in ExportAssets and SymbolClass, and its classes in the movie's
// one code block (GfxAbc::AddPlatformSets). The PS5 icons stay as they are. Port of gfxmovie.py (design/pad-glyphs,
// "multiset" with one block), whose output it matches byte for byte; compiled without floating-point contraction.

#include "loader/gfxSvg.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace Loader::GfxMovie {

using GlyphSet = std::map<int, GfxSvg::GlyphSpec>; // Main_Button number -> glyph

struct PlatformSet {
	std::string tag; // three letters, lower case: xbx, stm, nsw (platform_<tag>.input_icons)
	GlyphSet    glyphs;
};

// The sets tried on PPSA38500 (design-pad-glyphs.md): "xbox", "steamcontroller" (Steam Controller 2026), "switchpro"
bool StockGlyphSet(const std::string& pad, GlyphSet* out, std::string* error);

// gfxmovie.py rebuild: the listed icons' shapes replaced in place (one set, no new classes)
bool ReplaceGlyphs(const std::vector<uint8_t>& movie, const GlyphSet& glyphs, const GfxSvg::SvgSource& svg,
                   std::vector<uint8_t>* out, std::string* error);

// gfxmovie.py multiset (one block): the sets added beside the PS5 icons
bool AddPlatformGlyphSets(const std::vector<uint8_t>& movie, const std::vector<PlatformSet>& sets,
                          const GfxSvg::SvgSource& svg, std::vector<uint8_t>* out, std::string* error);

// SWF bit writer and the DefineShape3 body of one colour layer, exposed for tests
class BitWriter {
public:
	void                        U(uint64_t v, int n);
	void                        S(int64_t v, int n) { U(static_cast<uint64_t>(v) & ((n >= 64) ? ~0ull : ((1ull << n) - 1)), n); }
	void                        Align();
	const std::vector<uint8_t>& Bytes() const { return m_out; }

private:
	std::vector<uint8_t> m_out;
	uint32_t             m_acc = 0;
	int                  m_n   = 0;
};
int                  SignedBits(std::initializer_list<int64_t> vals);
std::vector<uint8_t> DefineShape3(uint16_t id, const std::array<uint8_t, 4>& rgba, const std::vector<GfxSvg::Item>& items,
                                  double scale, GfxSvg::Pt off, bool outline);
std::vector<uint8_t> EmptyShape3(uint16_t id);
std::vector<uint8_t> TagBytes(int type, const std::vector<uint8_t>& body);

} // namespace Loader::GfxMovie

#endif

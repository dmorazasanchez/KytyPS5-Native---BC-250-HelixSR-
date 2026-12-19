#ifndef KYTY_LOADER_LIVE_RENDER_SCALE_H_
#define KYTY_LOADER_LIVE_RENDER_SCALE_H_

#include <cstdint>
#include <utility>

// KYTY_LIVE_RENDER_SCALE (runtimeLinker.cpp; "menu" in PPSA38500's title defaults, 0 off; 01.002.001 only): the render scale while the
// game runs, for the Home menu's "Render resolution" rows (loader/renderResolution.h). Inactive unless the variable was
// set at start and the executable's bytes matched.
namespace Loader::LiveRenderScale {

bool                          Active();
float                         StartScale(); // the scale the game started with (KYTY_RENDER_RESOLUTION's, else GameScale)
float                         GameScale();  // the setter's own at start: the game's, or its render preset patch's
float                         Ps5Scale();   // the setter's float as shipped: the PS5's 2560x1440 at the 4K output
float                         MaxScale();   // what the game's render memory plan takes: max(Ps5Scale, GameScale)
float                         Scale();      // the last one asked for
bool                          Busy();       // a reset asked for and not done yet
std::pair<uint32_t, uint32_t> RenderSize(); // the title's render size now ({0, 0} when inactive)
void                          Request(float scale); // [0.2, 1]; applied through the title's reset by Kyty's thread
bool                          Pssr();               // on the base-console PSSR path (KYTY_PSSR_LIVE, on): the scale is
                                                    // PssrUnlock's, the PSSR render method's load, 720p..1440p

} // namespace Loader::LiveRenderScale

#endif /* KYTY_LOADER_LIVE_RENDER_SCALE_H_ */

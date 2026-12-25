#ifndef KYTY_LOADER_RENDER_STEP_TABLE_H_
#define KYTY_LOADER_RENDER_STEP_TABLE_H_

#include <cstdint>

// The Render resolution rows' backend for Wolverine 01.001.005 (PPSA03671; renderStepTable.cpp): the game's own fixed
// path holds its DRS step (loader/renderResolution.h, "a step table"). Live: the game reads the path every frame.
// Inactive unless the executable's bytes match what was analysed (the DRS controller's flag test and the resolution
// table); nothing is written to the game until a Scale or Fixed choice is made (KYTY_RENDER_RESOLUTION at start, or
// the Home menu). KYTY_RENDER_STEP_TABLE=0 turns the backend off.
namespace Loader::RenderStepTable {

inline constexpr int kSelFidelity = 2;

struct Info {
	int  status = 0;      // 1 active; -1 Wolverine of another version (the rows say so); 0 not this game (no rows)
	bool ready  = false;  // the game's settings block holds a mode understood here (DRS on, sel 0 or 1)
	int  sel    = -1;     // the game's graphics mode index, kSelFidelity for the mode without one
	int  base = 0, count = 0, offset = 0; // the current mode's step range and fixed-path offset (RenderResolution::StepMode)
	int  step = -1;       // the DRS step now (-1 unknown)
	bool held = false;    // Kyty's flag and level are in place (a Scale or Fixed choice is held)
	int  kind = 0, value = 0; // the choice in effect (RenderResolution::Kind, its value)
};

// After the executable is mapped and relocated (runtimeLinker.cpp); `base`/`size`: its mapping.
void Setup(uint64_t base, uint64_t size);
Info State();
// A choice now (RenderResolution::Kind, its value): Scale / Fixed hold a step, Game / Default give the step back to the
// game's DRS (the flag and level it had before).
void Request(int kind, int value);
// The held choice now instead of at the worker's next look (every 500 ms): a mode change lets the game's DRS move first.
void Refresh();

} // namespace Loader::RenderStepTable

#endif /* KYTY_LOADER_RENDER_STEP_TABLE_H_ */

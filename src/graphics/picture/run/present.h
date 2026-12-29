// What VideoOut and the presenter ask of a game's run (PRESENT): what frame generation may run, and what it reads. None of it waits.
//
// Each upscaling of a title's own, with any upscaler, also leaves the frame's depth and motion vectors in a buffer of Kyty's, which the presenter imports
// as a DMA-BUF (framegen/roleImages.h, adapters/guideCopy.h). The presenter takes the set of the frame it shows and gives it back when it has read it.
#pragma once

#include <cstdint>

#include "graphics/picture/base/base.h"
#include "graphics/picture/control/optionValues.h"
#include "graphics/picture/framegen/generatorChoice.h"
#include "graphics/picture/framegen/guideFrame.h"

namespace Picture::Run {

using Control::FrameGenMode;
using FgFrame = FrameGen::GuideFrame;

FrameGenMode FrameGen(); // the player's choice, whether it runs or not. Any thread
bool         FrameGenRuns(); // it makes pictures now. Any thread

// ---- What may run now, and what becomes of it: FrameGen::Stage's functions of these names. The player's choice is read here, once a call ----
FrameGen::Grant FgAllowed();
bool            FgHold(const FrameGen::Grant& grant);
void            FgLetGo();
void            FgWorked();
void            FgWorks();
void            FgBroke(const char* why);
void            FgUnusable(const char* why);
void            FgLost(const FrameGen::Grant& grant); // ... and its generator has ended for good
void            FgFramesAre(Size size);

// ---- The guides ----
// The title's profile names the pass that draws the scene into its display, so a frame can have a picture without HUD (FgFrame::hudless_ok).
bool     FgHasHudless();
// What the title's depth is like: Adapters::kDepthInverted, kDepthInfinite.
uint32_t FgDepthFlags();
// The guide buffer while there is one (a new DMA-BUF fd the caller owns), else -1. `generation`: which one; they come and go.
int      FgBufferFd(uint64_t* size, uint64_t* generation);
// The guide buffer's KFD GPU virtual address while there is one, else 0.
uint64_t FgBufferVa(uint64_t* generation = nullptr);
// At a flip: the set of boundary `want` (whose picture that flip shows, FgFlipGuides), held until
// FgRelease; older ones are dropped. `want` 0 (unknown): the newest complete set newer than `after`; kNoGuides: none.
bool     FgTake(uint64_t after, FgFrame* out, uint64_t want = 0);
void     FgRelease(int set);

// ---- VideoOut ----
// As the title registers a display buffer.
void     FgAddDisplayBuffer(uint64_t addr, uint64_t size);
// At a flip of the buffer at `buffer` (index `index`): the guides of the frame whose image it holds,
// else the boundary that FgNoteFlip has noted for that flip. (KYTY_FRAME_LEDGER=2: this only goes to the log, the ledger decides.)
uint64_t FgFlipGuides(uint64_t buffer, int index);
// Whether the title was told its display is HDR (picks the profile's HDR final composite pass).
void     NoteTitleHdr(bool hdr);

} // namespace Picture::Run

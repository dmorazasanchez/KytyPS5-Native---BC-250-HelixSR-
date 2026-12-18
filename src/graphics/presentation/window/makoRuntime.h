// Kyty frame generation: Kyty's own MAKO FG runtime (Etisare dev, imported 2026-12-18), used by the presenter when
// KYTY_FRAMEGEN=mako (opt-in). Upstream's mako-fg-host program route is not ported here.
//
// MAKO FG (by Eugenio Segala, github.com/eugeniosegala/MAKO) blends three candidates per pixel with a small learned
// network: frame A and frame B read along the motion, and their cross-fade. Its weights (weights.bin) and its GPU
// shaders are published under CC BY-NC 4.0, which allows porting them to another runtime for non-commercial use with
// credit and a statement of changes. Kyty ships none of them: it loads transport.spv and weights.bin at run time from
// the user's MAKO FG package (KYTY_MAKO_FG_PACKAGE, else the model directory next to KYTY_MAKO_FG_HOST, as upstream). Changed when
// loaded: the output image format word of transport.spv (rgba8 -> rgb10a2) for HDR10 frames. Nothing of MAKO's
// private runtime (its motion search, HUD and camera-motion stages) is used.
//
// What Kyty supplies instead: the motion, from the title's own motion vectors and depth (the frame generation guides,
// so only titles whose profile gives them; makoFlow.comp), a zero HUD mask and no camera-motion model (both switch the
// compositor's HUD and camera paths off). Runs on Kyty's device and queue, in the presenter's submissions: no second
// process, device or shared memory.
#pragma once

#include "graphics/presentation/window/makoFrameGen.h"

#include <cstdint>
#include <memory>

namespace Libs::Graphics::MakoFrameGen {

// (Local, LocalDeleter and LocalPtr are declared in makoFrameGen.h, which holds one per Generator.)
[[nodiscard]] LocalPtr MakeLocal(GraphicContext& graphics, CommandScheduler& scheduler);
[[nodiscard]] bool     LocalFailed(const Local& l);
void                   LocalReset(Local& l);
[[nodiscard]] bool     LocalRecordInput(Local& l, vk::CommandBuffer command, const FrameRef& real, SubmitInfo* submit);
[[nodiscard]] bool     LocalSchedule(Local& l);
void                   LocalRecordOutput(Local& l, vk::CommandBuffer command, const FrameRef& output, SubmitInfo* submit);
void                   LocalSubmitted(Local& l, uint64_t tick);

} // namespace Libs::Graphics::MakoFrameGen

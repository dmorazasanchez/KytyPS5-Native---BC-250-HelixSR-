// Between the emulator and one game's run through graphics/picture/: what the run and the modules below it need of the emulator, the one run there is, and its
// answers to the five headers of picture/run/, in their order. nativeUpscalerOff.cpp has the same functions for a build without the upscaler.
#include "graphics/native_gpu/nativeUpscaler.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "graphics/native_gpu/frameLedgerHooks.h"
#include "graphics/native_gpu/frameLedgerStamp.h"
#include "graphics/native_gpu/gemBacking.h"
#include "graphics/native_gpu/nativeQssr.h"
#include "graphics/native_gpu/nativeShaderPatches.h"
#include "graphics/native_gpu/nativeShadow.h"
#include "graphics/picture/adapters/composite/lastPassDraw.h"
#include "graphics/picture/adapters/hud/ways.h"
#include "graphics/picture/base/ownedFd.h"
#include "graphics/picture/control/frameGenStatus.h"
#include "graphics/picture/control/makoVariant.h"
#include "graphics/picture/framegen/stage.h"
#include "graphics/picture/framegen/stageState.h"
#include "graphics/picture/gpu/codeCreated.h"
#include "graphics/picture/gpu/guestRead.h"
#include "graphics/picture/gpu/kfd.h"
#include "graphics/picture/run/emulator.h"
#include "graphics/picture/run/gameRun.h"
#include "graphics/picture/run/written.h"
#include "graphics/picture/titles/renderSize.h"
#include "graphics/picture/upscale/sharedImages.h"
#include "graphics/presentation/postFx.h"
#include "kernel/memory.h"
#include "loader/pssrUnlock.h"
#include "loader/renderDrsBounds.h"
#include "loader/renderModeTable.h"
#include "loader/renderResolution.h"
#include "loader/systemContent.h"

namespace Picture::Run {

extern GameRun& g_run; // the one of this process

namespace {
using Libs::LibKernel::Memory::GetGemBacking;

// ---- Guest memory (graphics/picture/gpu/guestRead.h) ----
bool GuestCopy(uint64_t va, void* dst, size_t n) {
	auto* gem = GetGemBacking();
	return gem != nullptr && gem->ReadGuest(va, dst, n) == n;
}
Gpu::GuestBacking::Try GuestTryCopy(uint64_t va, void* dst, size_t n) {
	using Try = Gpu::GuestBacking::Try;
	auto* gem = GetGemBacking();
	if (gem == nullptr) return Try::NoBacking;
	bool busy = false;
	if (gem->TryReadGuest(va, dst, n, &busy) == n) return Try::Copied;
	return busy ? Try::NotNow : Try::NoBacking;
}

// Both while this file is initialised: long before the first packet, and before a thread that makes a buffer exists. The modules' own copies are
// constant-initialised, so the order in which the files are initialised does not matter.
[[maybe_unused]] const bool g_memory_given = [] {
	Gpu::SetGuestBacking({GuestCopy, GuestTryCopy, Libs::Graphics::NativeGpu::NativePatchedShaderHash, [] { return g_run.title.SlowReads(); }});
	Gpu::SetKfdOps({
	    .create = [](uint64_t bytes, bool uncached, uint32_t* handle, int* fd, uint64_t* va, uint64_t* kfd) {
		    auto* gem = GetGemBacking();
		    return gem != nullptr && gem->CreateKfdBuffer(bytes, uncached, handle, fd, va, kfd);
	    },
	    .free = [](uint32_t handle, int fd, uint64_t kfd) { GetGemBacking()->FreeKfdBuffer(handle, fd, kfd); }, // (what `create` made)
	    .drm_fd = [] { auto* gem = GetGemBacking(); return gem != nullptr ? gem->DrmFd() : -1; },
	    .gpu_id = [] { auto* gem = GetGemBacking(); return gem != nullptr ? gem->KfdGpuId() : 0u; },
	});
	return true;
}();

// ---- The loader ----
Adapters::Pssr::BaseSession PssrSessionNow() {
	const auto* s = Loader::PssrUnlock::Active();
	if (s == nullptr) return {};
	return {.on = true, .auto_exposure = Loader::PssrUnlock::AutoExposure(), .own_render_size = Loader::PssrUnlock::DynamicInputs(), .output = {s->title->output_w, s->title->output_h},
	        .render_size_ok = Loader::PssrUnlock::SessionRenderSizeOk};
}
std::optional<Emulator::ModeSizes> ModeSizes(bool last_pass, bool start_plan) {
	const auto table = Loader::RenderModeTable::State();
	if (!table.decided) return std::nullopt;
	return Emulator::ModeSizes {Titles::LevelsWritten(last_pass, start_plan, table), table.width, table.height, table.cin_width, table.cin_height, table.live};
}
} // namespace

// Constant-initialised: the run's objects are made from it while other files are initialised.
constexpr Emulator kEmulator {
    .title_id =
        [] {
	        std::string id;
	        Loader::SystemContentParamSfoGetString("TITLE_ID", &id);
	        return id;
        },
    .pro_mode     = Loader::SystemContentIsTrinityMode,
    .mode_sizes   = ModeSizes,
    .pssr_session = PssrSessionNow,
    .pssr_largest_render =
        [] {
	        Size largest;
	        Loader::PssrUnlock::MaxRender(&largest.w, &largest.h);
	        return largest;
        },
    .pssr_undecided     = Loader::PssrUnlock::Deciding,
    .want_upsampling    = Loader::RenderDrsBounds::WantUpsampling,
    .writes_own_target  = [] { return Loader::RenderDrsBounds::State().target; },
    .sharpen_step       = Libs::Graphics::PostFx::SharpenStep,
    .set_sharpen_step   = Libs::Graphics::PostFx::SetSharpenStep,
    .mako_variant       = [] { return Picture::Control::MakoVariant::Epoch().load(std::memory_order_relaxed); },
    .wake_held          = Libs::Graphics::NativeGpu::ShadowWakeHeld,
    .graphics_waits_for = Libs::Graphics::NativeGpu::ShadowSetGfxInFence,
    .lend =
        {
            .give = [](uint64_t va, uint64_t bytes) -> uint64_t {
	            auto* gem = GetGemBacking();
	            return gem != nullptr ? gem->DemoteGuestRange(va, bytes, true) : 0;
            },
            .take = [](uint64_t va, uint64_t bytes) -> Memory::LentMemory::Ops::Taken {
	            auto* gem = GetGemBacking();
	            if (gem == nullptr) return {};
	            const uint32_t blocks = gem->PromoteGuestRange(va, bytes);
	            return {blocks, gem->GuestRangeResident(va, bytes)};
            },
        },
    .qssr =
        {
            .available        = Libs::Graphics::NativeGpu::NativeQssr::Available,
            .output_format_ok = Libs::Graphics::NativeGpu::NativeQssr::OutputFormatSupported,
            .start =
                [](const Emulator::QssrStart& c) -> Emulator::QssrStarted {
	                Libs::Graphics::NativeGpu::QssrStartConfig cfg {};
	                cfg.max_render_w   = c.max_render_w;
	                cfg.max_render_h   = c.max_render_h;
	                cfg.output_w       = c.output_w;
	                cfg.output_h       = c.output_h;
	                cfg.color_format   = c.color_format;
	                cfg.depth_format   = c.depth_format;
	                cfg.motion_format  = c.motion_format;
	                cfg.output_format  = c.output_format;
	                cfg.color_space    = c.color_space;
	                cfg.scratch_color  = c.scratch_color;
	                cfg.scratch_depth  = c.scratch_depth;
	                cfg.scratch_motion = c.scratch_motion;
	                cfg.scratch_output = c.scratch_output;
	                auto r = Libs::Graphics::NativeGpu::NativeQssr::Start(cfg);
	                return {.ok          = r.ok,
	                        .no_room     = r.no_room,
	                        .total_bytes = r.total_bytes,
	                        .ctx_w       = r.ctx_w,
	                        .ctx_h       = r.ctx_h,
	                        .color_t     = r.color_t,
	                        .depth_t     = r.depth_t,
	                        .motion_t    = r.motion_t,
	                        .output_t    = r.output_t,
	                        .release     = std::move(r.release)};
                },
            .emit =
                [](const Emulator::QssrFrame& f, std::vector<uint32_t>& out_ib) -> bool {
	                Libs::Graphics::NativeGpu::QssrDispatchInput in {};
	                in.color           = f.color;
	                in.depth           = f.depth;
	                in.motion          = f.motion;
	                in.output          = f.output;
	                in.exposure        = f.exposure;
	                in.has_exposure    = f.has_exposure;
	                in.render_x        = f.render_x;
	                in.render_y        = f.render_y;
	                in.render_w        = f.render_w;
	                in.render_h        = f.render_h;
	                in.jitter[0]       = f.jitter[0];
	                in.jitter[1]       = f.jitter[1];
	                in.mv_scale[0]     = f.mv_scale[0];
	                in.mv_scale[1]     = f.mv_scale[1];
	                in.mv_offset[0]    = f.mv_offset[0];
	                in.mv_offset[1]    = f.mv_offset[1];
	                in.pre_exposure    = f.pre_exposure;
	                in.near_z          = f.near_z;
	                in.far_z           = f.far_z;
	                in.sharpness       = f.sharpness;
	                in.reset           = f.reset;
	                in.reverse_depth   = f.reverse_depth;
	                in.auto_exposure   = f.auto_exposure;
	                in.perceptual_srgb = f.perceptual_srgb;
	                in.compute_ring    = f.compute_ring;
	                return Libs::Graphics::NativeGpu::NativeQssr::Emit(in, out_ib);
                },
        },
    .kfd_fg_available =
        []() -> bool {
	        auto* gem = GetGemBacking();
	        return gem != nullptr && gem->KfdFd() >= 0;
        },
    .call_began     = LedgerCallBegan,
    .output_written = [](const uint32_t (&output)[8]) { LedgerOutputWritten(output), StampMade(output); },
    .picture_made   = [](const Adapters::CapturedFrame& frame) { StampMade(frame); },
    .guides_missing = LedgerMissing,
    .stamps         = LedgerStampOn,
    .stamp_with     = StampInstall,
};
GameRun& g_run = *new GameRun(kEmulator); // (never freed: gameRun.h)

namespace {
thread_local bool t_display_recorded = false; // FgDisplayRecorded: the translator asks for it apart
thread_local std::shared_ptr<Written>* t_written = nullptr; // the Translation under way on this thread

WrittenNow Now() { return WrittenNow(t_written); }
} // namespace


// ---- run/record.h: the translator ----
Translation::Translation() { t_written = &written_; }
void Translation::Translated() {
	if (t_written == &written_) t_written = nullptr;
}
Translation::~Translation() {
	Translated();
	if (written_ != nullptr) g_run.frames.TakeBack(*written_);
}
void BufferEnds() { g_run.frames.BufferEnds(); }
bool Enabled() { return g_run.choices.Offered(); }
bool TaaWanted() { return g_run.frames.TaaWanted(); }
void TaaCapture(uint64_t packet, uint64_t shader, const uint32_t* ud, uint32_t ud_have, bool compute_ring) {
	g_run.frames.TaaDispatch({.packet = packet, .shader = shader, .ud = ud, .have = ud_have, .compute_ring = compute_ring}, Now());
}
void TaaNoteIndirect(uint64_t shader, bool compute_ring) { g_run.frames.TaaIndirect(shader, compute_ring); }
void NoteKeepTaaShader(uint64_t shader, bool dispatch) { g_run.frames.MayKeepTaa(shader, dispatch); }
bool DepthTargetWanted() { return g_run.frames.DepthTargetWanted(); }
void NoteDepthTarget(uint64_t base, uint32_t w, uint32_t h, uint32_t z_info) { g_run.frames.DepthTarget(base, {w, h}, z_info); }
bool TaaBoundaryBeforeDispatch() { return g_run.title.Profile().TaaIsDraw(); }
bool TaaRasterShaderMatch(uint64_t shader) { return g_run.frames.IsDrawnTaa(shader); }
bool TaaRasterConsumerMatch(uint64_t shader) { return g_run.frames.ReadsDrawnTaa(shader); }
void TaaRasterCapture(uint64_t shader, const uint32_t* ud, uint32_t have, uint64_t output) { g_run.frames.TaaDraw(shader, ud, have, output); }
bool TakeRasterBoundary(uint64_t packet, uint64_t ps, const uint32_t* ud, uint32_t have, uint64_t output, uint64_t history, uint32_t w, uint32_t h, Boundary* boundary) {
	return g_run.frames.TakeRasterBoundary(packet, ps, ud, have, output, history, {w, h}, boundary, Now());
}
bool TakeBoundary(uint64_t packet, uint64_t shader, bool compute_ring, Boundary* out) { return g_run.frames.TakeBoundary(packet, shader, compute_ring, out, Now()); }
bool SkipFsr3Dispatch(uint64_t packet) { return g_run.frames.SkipDispatch(packet, Now()); }
uint32_t CompositeUserData() { return Adapters::Composite::LastPassUserData(g_run.title.Profile()); }
bool CompositeDrawCount(uint32_t count) {
	const auto& pass = g_run.title.Profile().last_pass;
	return pass && std::find(pass->vertex_counts.begin(), pass->vertex_counts.end(), count) != pass->vertex_counts.end();
}
bool TakeComposite(uint64_t packet, uint64_t ps, const uint32_t* ud, uint32_t ud_have, Boundary* out, uint64_t* replacement_ud) {
	return g_run.frames.TakeComposite(packet, ps, ud, ud_have, out, replacement_ud, Now());
}
bool TakeEffectsPass(uint64_t ps, const uint32_t* ud, uint32_t ud_have, EffectsDraw* out) { return g_run.frames.TakeEffectsPass(ps, ud, ud_have, out, Now()); }
bool PssrPacket(uint64_t packet, const uint32_t* body, uint32_t count, bool compute_ring, bool cond_exec, bool barrier, Boundary* out) {
	return g_run.frames.TakePacket(packet, body, count, {compute_ring, cond_exec, barrier}, out, Now());
}
void PssrObserveDispatch(uint64_t shader, uint64_t table) { g_run.frames.PacketDispatch(shader, table); }
uint64_t RefDoneAddr(uint64_t id) { return g_run.upscaler.ImagesDoneAt(Upscale::ImageWork::Frame, id); }
uint64_t EarlyCopiesDoneAddr(uint64_t id) { return g_run.upscaler.ImagesDoneAt(Upscale::ImageWork::EarlyCopies, id); }
uint64_t EffectsDrawDoneAddr(uint64_t id) { return g_run.upscaler.ImagesDoneAt(Upscale::ImageWork::EffectsDraw, id); }
uint64_t StallStampAddr(uint64_t id, unsigned which) { return g_run.frames.StallStampAt(id, which); }
UpscaleCalls UpscaleCallsBy() { return g_run.frames.CallsBy(); }
bool StartsUpscaleCall(uint64_t shader) { return g_run.frames.BeginsCall(shader); }
uint32_t UpscaleCallPackets(uint64_t* packets, uint32_t room) { return g_run.frames.CallPackets(packets, room); }
uint32_t UpscaleCallCount() { return g_run.frames.CallCount(); }
bool FgHudlessWanted() { return g_run.hud.Wanted(); }
bool FgHudlessShaderMatch(uint64_t ps) { return g_run.hud.IsPass(ps); }
bool FgHudlessDraw(uint64_t ps, const uint32_t* ud, uint32_t have, std::vector<uint32_t>& ib) { return g_run.hud.CopyScene(ps, ud, have, ib); }
bool FgHudlessReplayDraw(uint64_t ps, const Adapters::Hud::DisplayTarget& target, const uint32_t* ud, uint32_t have, std::vector<uint32_t>& ib,
                         uint32_t* first_register) {
	return g_run.hud.EmptyHud(ps, target, ud, have, ib, first_register);
}
bool FgHudlessDisplayWanted(uint64_t ps) { return g_run.hud.CopiesDisplay(ps); }
bool FgHudlessDisplayCopy(const Adapters::Hud::DisplayTarget& target, std::vector<uint32_t>& ib) { return g_run.hud.CopyDisplay(target, ib); }
bool FgHdrReplayWanted() { return g_run.hud.HdrWanted(); }
bool FgHdrUiSnapshot(uint64_t ps, uint64_t target, uint32_t w, uint32_t h, uint32_t format, bool dcc, std::vector<uint32_t>& ib) {
	return g_run.hud.SaveScene(ps, {.base = target, .size = {w, h}, .format = format, .dcc = dcc}, ib);
}
bool FgHdrUiBlendReplay(const uint32_t* ud, uint32_t have, std::vector<uint32_t>& ib, uint64_t* cb_base) {
	return (*cb_base = g_run.hud.EmptyHdrHud(ud, have, ib)) != 0;
}
bool FgHdrReplayDraw(const uint32_t* ud, uint32_t have, std::vector<uint32_t>& ib) { return g_run.hud.ReplaceScene(ud, have, ib); }
bool FgWatchDisplay() { return g_run.flips.Watching(); }
bool FgNoteDisplayWrite(uint64_t target) {
	const auto drawn   = g_run.flips.DrawInto(target);
	t_display_recorded = t_display_recorded || drawn.noted;
	return drawn.display;
}
bool FgDisplayRecorded() { return std::exchange(t_display_recorded, false); }
void FgPssrDisplayDraw(uint64_t ps, uint64_t target, uint32_t format) { g_run.flips.LogDisplayPass(ps, target, format); }
uint32_t PassthroughHookMask() { return g_run.frames.Hooks() | (g_run.flips.Watching() ? kPtHookDisplay : 0u); } // (not for LogDisplayPass, eight log lines)
void PassthroughDepthNote(bool dispatch, uint64_t shader, const uint32_t* ctx, const uint32_t* sh) { g_run.frames.DepthNote(dispatch, shader, ctx, sh); }
uint32_t PassthroughHookShader(uint64_t addr) { return g_run.frames.HookOf(addr); }
uint32_t PassthroughHookDisplayBits(const uint64_t* cb) {
	uint64_t targets[8];
	std::copy_n(cb, 8, targets);
	return g_run.flips.InDisplay(targets);
}
bool PassthroughHookPacket(uint64_t packet) { return g_run.frames.WaitsFor(packet); }

// ---- run/marks.h: the label tracker ----
void GpuComplete(uint64_t id, bool reached) {
	if (reached) g_run.flips.FramePassed(id);
	g_run.frames.InputsPassed(id, reached);
}
void OutputComplete(uint64_t id, bool reached) { g_run.frames.OutputPassed(id, reached); }
bool EarlyStartWanted() { return g_run.frames.StartsEarly(); }
bool BoundaryGated(uint64_t id) { return g_run.frames.Gated(id); }
void BoundarySubmitted(uint64_t id, int fence_fd) { g_run.frames.Submitted(id, OwnedFd(fence_fd)); }
void FgNoteFlip(int index) {
	g_run.flips.FlipPassed(index);
	g_run.frames.FlipPassed();
}

// ---- run/present.h: VideoOut and the presenter ----
FrameGenMode FrameGen() { return g_run.choices.Now().framegen; }
bool FrameGenRuns() { return g_run.guides.Stage().Now() == FrameGen::Machine {FrameGen::State::Running}; }
FrameGen::Grant FgAllowed() { return g_run.guides.Stage().Allowed(g_run.guides.Chosen()); }
bool FgHold(const FrameGen::Grant& grant) { return g_run.guides.Stage().Hold(grant); }
void FgLetGo() { g_run.guides.Stage().LetGo(); }
void FgWorked() { g_run.guides.Stage().Worked(); }
void FgWorks() { g_run.guides.Stage().Works(); }
void FgBroke(const char* why) { g_run.guides.Stage().Broke(why); }
void FgUnusable(const char* why) { g_run.guides.Stage().Unusable(why); }
void FgLost(const FrameGen::Grant& grant) { g_run.guides.Stage().Lost(grant); }
void FgFramesAre(Size size) { g_run.guides.Stage().FramesAre(size); }
bool FgHasHudless() { return Adapters::Hud::HasWay(g_run.title.Profile()); }
uint32_t FgDepthFlags() { return g_run.guides.DepthFlags(); }
int FgBufferFd(uint64_t* size, uint64_t* generation) { return g_run.guides.Images().File(size, generation); }
uint64_t FgBufferVa(uint64_t* generation) { return g_run.guides.Images().Va(generation); }
bool FgTake(uint64_t after, FgFrame* out, uint64_t want) { return g_run.guides.Take(after, want, out, g_run.flips.Passed()); }
void FgRelease(int set) { g_run.guides.Release(set); }
void FgAddDisplayBuffer(uint64_t addr, uint64_t size) { g_run.flips.AddBuffer(addr, size); }
uint64_t FgFlipGuides(uint64_t buffer, int index) { return g_run.flips.FrameOf(buffer, index); }
void NoteTitleHdr(bool hdr) { g_run.title.ToldHdr(hdr); }

// ---- run/desk.h: the Home menu ----
bool TitleSupported() { return g_run.choices.Offered(); }
bool CompositeSdrOnly() { return g_run.title.OnlySdrIsKnown(); }
bool GameStretches() { return g_run.title.Profile().last_pass.has_value(); }
bool FgDynamicOnly() { return g_run.title.Profile().framegen.dynamic_only; }
bool PssrRoute() { return g_run.title.PssrRoute(); }
Settings CurrentSettings() { return g_run.choices.Now(); }
void ApplySettings(const Control::Change& asked) { g_run.changes.Apply(asked); }
bool UpscalerAvailable(UpscalerKind u) { return g_run.changes.Available(u); }
bool UpscalerLibraryMissing(UpscalerKind u) { return g_run.choices.LibraryMissing(u); }
UpscalerKind UpscalerStoodInFor() { return g_run.choices.StoodInFor(); }
int PresetLevel(Preset p) { return g_run.choices.LevelOf(p); }
namespace {
std::pair<uint32_t, uint32_t> Pair(Size size) { return {size.w, size.h}; }
} // namespace
std::pair<uint32_t, uint32_t> LevelSize(int level) { return Pair(Titles::LevelSize(level)); }
std::pair<uint32_t, uint32_t> OutputSize() { return Pair(g_run.choices.Output()); }
std::pair<uint32_t, uint32_t> TargetSize() { return Pair(g_run.choices.Target()); }
int PassLines() { return g_run.choices.PassLines(); }
int MadeLines() { return g_run.upscaler.MadeLines(); }
bool OutputUnused() { return g_run.choices.OutputUnused(); }
bool RenderTableMapped() { return g_run.choices.TableMapped(); }
RenderResolutionInfo RenderResolutionState() {
	const auto now  = g_run.choices.Now();
	const auto seen = g_run.title.Table().Seen();
	const int  best = g_run.title.Table().BestLevel();
	return {.kind        = static_cast<int>(now.row),
	        .value       = now.row_value,
	        .mode_best_h = best >= 0 ? RenderResolution::LevelHeight(best) : 0,
	        .game_lo_h   = seen.lowest,
	        .game_hi_h   = seen.highest,
	        .now_h       = seen.now,
	        .probing     = g_run.title.Table().Finding()};
}
void RenderResolutionSet(int kind, int value, bool now) { g_run.changes.SetRenderSize({static_cast<RenderResolution::Kind>(kind), value}, now); }
void RenderResolutionReprobe() { g_run.changes.FindBestAgain(); }
int RenderSizeRestart() { return g_run.choices.RestartForSize(); }
bool UpscalerCanChange() { return g_run.changes.CanChange(); }
void ModeSizesChanged() { g_run.changes.FollowModeSizes(); }
int Sharpen() { return kEmulator.sharpen_step(); }
void SetSharpen(int step) { g_run.changes.SetSharpen(step); }
int Despeckle() { return g_run.choices.Now().despeckle; }
void SetDespeckle(int mode) { g_run.changes.SetDespeckle(mode); }
bool DespeckleApplies(UpscalerKind u) { return u != UpscalerKind::Game && g_run.title.Profile().LastPassHasTable(); }
void SetFrameGen(FrameGenMode m) { g_run.changes.SetFrameGen(m); }
std::string FrameGenStatus() { return Control::FrameGenWaitsFor(g_run.guides.Stage().Now()); }
int FrameGenCostMiB(FrameGenMode m) { return static_cast<int>(g_run.guides.Stage().CostMiB(g_run.guides.ChoiceOf(m))); }
Control::MemBudget MenuBudget(const Control::ImageSettings* staged) { return g_run.menu_room.Now(staged); }
bool UpscalerFitsItsImages() { return g_run.upscaler.Fits(); }
uint32_t MenuBudgetChanges() { return g_run.menu_room.Changes(); }
std::string Status() { return g_run.notices.Line(); }
void FallbackTick() { g_run.notices.Tick(); }
void ClearRefusal() { g_run.changes.ForgetRefusal(); }

// ---- run/start.h: the start of a game and its own threads ----
void ReadTitleFiles() { g_run.title.ReadFiles(); }
void PreparePssr() { g_run.frames.Prepare(); }
void ShaderCreated(uint64_t code) { Gpu::CodeCreated(code); }
void CaptureHost(uint64_t pc, uint64_t frame, uint64_t packet) { g_run.frames.CaptureHost(pc, frame, packet); }

} // namespace Picture::Run

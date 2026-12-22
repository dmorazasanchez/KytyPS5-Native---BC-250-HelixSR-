// Experimental native upscaler boundary for games with FidelityFX FSR 3.1 on the PS5 AGC backend, BC-250 only.
// Where the boundary is in a given executable comes from its title profile (KYTY_UPSCALER_PROFILE, written by
// tools/upscaler-scan when the game is added; built in: Ghost of Yotei PPSA26344 02.002.000, where it was first
// verified). Nothing replaces the game's work before the runtime self-check has matched the live bindings.
//
// At the game's own FSR3 dispatch boundary (the four named host jobs verified at AgcCbDispatch, the
// same contract as experiments/fsr3-fg YOTEI_FSR3_HOST_INTERFACE_FINDINGS.md), the translator inserts:
//
//   [accumulate dispatch] -> pack dispatches -> boundary EOP + CPU-held gate -> unpack dispatch -> rest
//
// Pack/unpack are native GFX1013 compute shaders (upscaler/pack.s, unpack.s) that read and write the
// game's images through the game's OWN T# descriptors, so the texture unit does the tiling, DCC and
// HTILE work exactly as for the game's FSR3 passes. Staging is linear, typed, in a KFD buffer Kyty
// owns (exportable as a DMA-BUF). The gate is host memory, never GPU-visible, so the gfx ring stays
// free while the CPU holds the rest of the frame (an external upscaler can run there).
//
// KYTY_NATIVE_UPSCALER=probe|roundtrip|passthrough selects the mode; unset: off. No game file, guest
// shader or guest memory outside the named FSR3 output is written; probe writes only Kyty's staging.
#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace NativeUpscaler {

struct Boundary {
	uint64_t              id       = 0;
	uint64_t              gate     = 0; // host address of the CPU-held gate dword
	uint32_t              gate_ref = 0; // released when *gate == gate_ref
	std::vector<uint32_t> before;       // PM4 before the gate (pack dispatches)
	std::vector<uint32_t> after;        // PM4 after the gate (COND_EXEC-guarded unpack); may be empty
	std::vector<uint32_t> inspect; // optional typed readback after the output barrier
	uint32_t              dispatch_id = 0; // selective PSML source for pass capture
	uint64_t              output_va = 0;
	uint64_t              use = 0; // exact imported resource use, held through the last consumer
	uint64_t              success_flag = 0; // composite only, written before opening the gate
	uint64_t              retire_id = 0; // track the last read of a shared PSSR output
	bool                  skip_dispatch = false; // HLX replaces the title's FSR3: drop the accumulate dispatch itself
};

// Compute SH registers (dword offsets from 0x2c00) the inserted dispatches write. The translator
// restores each from its own shadow of the title's state after the inserted work.
inline constexpr uint32_t kTouchedSh[] = {0x204u, 0x205u, 0x206u, 0x207u, 0x208u, 0x209u, 0x20Cu, 0x20Du,
                                          0x212u, 0x213u, 0x228u, 0x240u, 0x241u, 0x242u, 0x243u, 0x244u, 0x245u};

// ---- User settings (in-game menu "Upscaling"), live and persisted per title in _Upscaling/<title>.json ----
// Hlx = HLX FSR 4, HlxDlss = HLX DLSS Model E; HlxFull = HLX FSR 4 Full (HelixSR's full FSR 4.1.2 network: the same
// helper and wire backend as Hlx, its own DLL in dlls/hlx-full/; opt-in, never a default). Appended, so the values of
// the others stay. (Upstream 3829b3d4 numbers it 4 after its in-process Fsr3 = 3, which this tree does not have; only
// the keys "game", "hlx_fsr4", "hlx_dlss_e", "hlx_fsr4_full" are written to files, never the numbers.)
enum class UpscalerKind : int { Game = 0, Hlx = 1, HlxDlss = 2, HlxFull = 3, Count };
enum class Preset : int { Dynamic = 0, Dlaa, UltraQuality, Quality, Balanced, Performance, UltraPerformance, Custom, Count };
// Render levels: 128x72 steps from 3840x2160. 0..15 are the title's own table (down to 1920x1080); 16..24 continue
// the same steps below it (1792x1008 .. 768x432) through level 15's entry.
constexpr int kLevelLowest = 24;
struct Settings {
	UpscalerKind upscaler = UpscalerKind::Game;
	Preset       preset   = Preset::Dynamic;
	int          level    = -1; // -1: the title's own dynamic resolution
	int          output_h = 0;  // HLX's output resolution: 1800 (3200x1800), 1440 (2560x1440), or 1080 (1920x1080); 0 the title's (4K)
};
// True when the running executable is the one its title profile describes (checked in guest memory).
bool                          TitleSupported();
Settings                      CurrentSettings();
void                          ApplySettings(const Settings& s);
// Opt-in backend transition at a verified render size, with native FG disabled.
bool LiveSwitchAvailable();
int LiveSwitchPending();
bool RequestLiveUpscaler(UpscalerKind target);
std::string LiveSwitchStatus();
// Live render resolution (session-only, opt-in per title adapter). The title resizes its own render targets
// (GTA VI: its render-thread reset); a running Helix helper is drained and retired first and restarted at the new
// size. The requested size and the size confirmed on the GPU (the title's TAA input descriptors) are separate.
bool LiveRenderAvailable();
std::string LiveRenderHeights(); // those titles' choices, for the menu
uint32_t LiveRenderNextHeight(int step); // the base-console PSSR titles' next live height (0: another route)
std::vector<Preset> LiveRenderPresets(); // the title's supported live presets, smallest render size first
bool RequestLiveRender(uint32_t height); // false: not a supported preset height, or a transition is pending
uint32_t LiveRenderRequested();          // the height being applied (0: none)
std::pair<uint32_t, uint32_t> LiveRenderConfirmed(); // last size confirmed on the GPU ({0,0}: none yet)
std::string LiveRenderStatus();
const char*                   PresetName(Preset p);
const char*                   UpscalerName(UpscalerKind u);
// Whether the upscaler's files are on this PC: false for HlxFull without dlls/hlx-full (a HelixSR release or import
// without it), true for the others (their own checks: HLX DLSS's one-time setup, the status line).
bool                          UpscalerAvailable(UpscalerKind u);
// Whether the PS menu's live switch (GTA VI) may target it: not HlxFull (its live transition is unverified; chosen
// for the next start instead).
bool                          LiveUpscalerTarget(UpscalerKind u);
int                           PresetLevel(Preset p); // -1 dynamic; relative to the current upscaler's output
std::pair<uint32_t, uint32_t> LevelSize(int level);   // internal resolution of a level
std::pair<uint32_t, uint32_t> OutputSize();           // observed title output (final composite when available)
// The upscaler's own output: HLX's output resolution setting with a fixed preset at 4K output (then scaled into
// the title's output), else OutputSize().
std::pair<uint32_t, uint32_t> TargetSize();
// Last successful final-composite Helix dispatch; independent of the title TAA texture.
bool CompletedCompositeSize(uint32_t& rw, uint32_t& rh, uint32_t& ow, uint32_t& oh);
std::string                   Status(); // one line for the menu

bool Enabled();
// From AgcCbDispatch: `pc` its return address, `frame` its frame address, `packet` the guest command
// buffer cursor where its DISPATCH_DIRECT goes.
void CaptureHost(uint64_t pc, uint64_t frame, uint64_t packet);
// A TAA title's profile (adapter taa_paths_v1) is loaded: the translator calls TaaCapture at every DISPATCH_DIRECT.
bool TaaWanted();
// Lock-free fast filter before copying COMPUTE_USER_DATA_0..15 in the translator's DISPATCH_DIRECT hot path.
bool TaaDispatchInterested(uint64_t shader, bool compute_ring = false);
// From the translator at a DISPATCH_DIRECT (gfx ring), before TakeBoundary: `packet` its guest address, `shader` the
// compute program, `ud` COMPUTE_USER_DATA_0..15 (bit i of `ud_have`: register i was written). When the shader is the
// profile's TAA pass, its inputs are read through the profile's paths and queued for TakeBoundary.
void TaaCapture(uint64_t packet, uint64_t shader, const uint32_t* ud, uint32_t ud_have, bool compute_ring = false);
// The translator, at a DISPATCH_INDIRECT while a TAA profile is loaded: counted for the diagnostic (not captured).
void TaaNoteIndirect(uint64_t shader, bool compute_ring);
// Raster TAA input capture. The matching consumer's boundary executes before its dispatch.
void TaaRasterCapture(uint64_t shader, const uint32_t* ud, uint32_t have, uint64_t output);
bool TaaBoundaryBeforeDispatch();
bool TaaRasterShaderMatch(uint64_t shader);
bool TaaRasterConsumerMatch(uint64_t shader);
// Replace a raster resolve before its draw, using a descriptor observed at its actual consumer. Until that
// descriptor is available (or whenever its layout changes), the original draw and consumer route remain active.
bool TakeRasterBoundary(uint64_t packet, uint64_t ps, const uint32_t* ud, uint32_t have,
                        uint64_t output, uint64_t history, uint32_t w, uint32_t h, Boundary* boundary);
// A TAA that reads no depth (taa.depth null): the translator reports each draw's depth target (DB_Z_WRITE_BASE,
// DB_DEPTH_SIZE_XY, DB_Z_INFO) while depth writes are on; the TAA takes the latest one of its size.
bool DepthTargetWanted();
void NoteDepthTarget(uint64_t base, uint32_t w, uint32_t h, uint32_t z_info);
// From the translator at a DISPATCH_DIRECT: true when it is a verified accumulate boundary.
bool TakeBoundary(uint64_t packet, uint64_t shader, bool compute_ring, Boundary* out);
// The user data pair a profiled scene/UI composite reads its scene through (replaced by TakeComposite), and whether a
// draw of `count` vertices can be that composite.
uint32_t CompositeUserData();
bool     CompositeDrawCount(uint32_t count);
bool     CompositeShaderMatch(uint64_t ps);
// Startup TAA presets: upscale the post-processed scene at its final UI composite.
// Returns a boundary to execute before that draw and a private replacement for PS user data CompositeUserData():+1.
bool TakeComposite(uint64_t packet, uint64_t ps, const uint32_t* ud, uint32_t ud_have,
                   Boundary* out, uint64_t* replacement_ud);
// From the translator at every DISPATCH_DIRECT: true for the title's prepare_inputs, prepare_reactivity and
// luma_instability dispatches of an invocation HLX replaces (KYTY_NATIVE_UPSCALER_SKIP_FSR3=1, hlx mode).
bool SkipFsr3Dispatch(uint64_t packet);
// From the translator at libPsml's R_PSSR NOP (`body`: its `count` body dwords, the Request and, version 2, the
// Extension; graphics/guest_gpu/pssr.h). KYTY_NATIVE_PSSR (upscaler/pssrBridge.h): unset, nothing; probe, a bounded log
// line per packet kind; linear, also a boundary (no gate, nothing after it) that writes a spatial upscale of the colour
// into the output through the title's T#s, when the packet passes the linear checks. `barrier`: the translator can
// emit its full barrier (fence). hlx-hdr: gated temporal write followed by a retirement point. True when *out holds work to emit.
void PreparePssr();
// Gfx direct dispatches surrounding the verified mfsr2 packet. A nonzero
// return requests an EOP after a matching, unpredicated title consumer.
uint64_t ObservePssrPass(uint64_t shader, uint64_t table, uint32_t groups_x);
void PssrConsumerComplete(uint64_t id, bool reached);
bool PssrPacket(uint64_t packet, const uint32_t* body, uint32_t count, bool compute_ring, bool cond_exec, bool barrier,
                Boundary* out);
// From the label tracker once the boundary EOP has passed (`reached`) or was abandoned (drain/stop).
void GpuComplete(uint64_t id, bool reached);
void OutputComplete(uint64_t id, bool reached);
void ImportComplete(uint64_t token, bool reached);

// Graphics COND_EXEC over a self-contained sequence. The draw itself always
// runs. When Done fails it still sees the original title descriptors.
inline void AppendOnSuccess(std::vector<uint32_t>& ib, uint64_t flag, const std::vector<uint32_t>& commands) {
	if (!flag || commands.empty() || commands.size() > 0x3fffu) return;
	ib.insert(ib.end(), {0xc0032200u, static_cast<uint32_t>(flag), static_cast<uint32_t>(flag >> 32u),
	                     0u, static_cast<uint32_t>(commands.size())});
	ib.insert(ib.end(), commands.begin(), commands.end());
}
// KYTY_HLX_EARLY_START=1: the boundary's job was submitted; `fence_fd` (a sync_file of that job, or -1; taken) lets the
// HLX helper's job start on the GPU when the title's work up to the boundary has ended, without a CPU round trip.
bool EarlyStartWanted();
void BoundarySubmitted(uint64_t id, int fence_fd);
// True when boundary `id` is gated (the rest of its frame waits for the HLX helper).
bool BoundaryGated(uint64_t id);
// KYTY_NATIVE_UPSCALER_STALL=1 (diagnostic): where the translator writes the GPU clock at a gated boundary's end
// (`which` 0) and where the frame resumes after the gate (1), to measure the whole stall; 0 when off.
uint64_t StallStampAddr(uint64_t id, unsigned which);

// ---- Frame generation guides (FSR 3 frame interpolation in Kyty's presenter, window/frameGen.cpp) ----
// At each verified FSR3 boundary, with any upscaler, the title's own depth and motion vectors are copied
// (native GFX1013 compute through the title's T#s, as the upscaler inputs are) into one of kFgSets linear
// sets of a Kyty-owned GTT buffer, exported as a DMA-BUF the presenter imports. Without HLX the boundary
// has no gate: only its EOP, which marks the set complete. The presenter takes the newest complete set at
// the flip that shows that frame.
// Fsr3: one generated frame per real one, the title at half the refresh rate. Fsr3Dynamic: frames generated only for
// the vblanks the title misses (60 real frames: none; 45: 15; 30: one per real frame; 20: two).
// Lsfg: Lossless Scaling's LSFG model (the user's own Lossless.dll) through libkyty-lsfg.so, 2x on MAKO FG's presenter
// path (makoFrameGen.h; Cralant's MastaG PR 68), from the colour alone; the guides only carry the HUD-less frame.
enum class FrameGenMode : int { Off = 0, Fsr3 = 1, Fsr3Dynamic = 2, Mako = 3, MakoDynamic = 4, Lsfg = 5, Count };
// MAKO FG, 2x or at the dynamic cadence (KYTY_FRAMEGEN=mako | mako_dynamic; which MAKO runs: makoVariant.h).
constexpr bool IsMako(FrameGenMode m) { return m == FrameGenMode::Mako || m == FrameGenMode::MakoDynamic; }
#define KYTY_MAKO_DYNAMIC 1
#define KYTY_LSFG 1
constexpr bool IsLsfg(FrameGenMode m) { return m == FrameGenMode::Lsfg; }
// The title may run two frames ahead of the flip that shows one (with HLX's gate, further), and dynamic mode holds a
// set from its flip until the generator has read it: 4 recycled a set still waiting for its flip every other frame.
constexpr int kFgSets = 6;
FrameGenMode FrameGen();
bool         FgHasHudless();
bool         FgRequiresHudless();
// FidelityFX frame interpolation context flags for the title's depth: bit 0 inverted, bit 1 infinite far plane
// (FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INVERTED / _INFINITE). Yotei: inverted, finite; a TAA profile: from its HLX
// depth flags (Demon's Souls: inverted, infinite).
uint32_t     FgDepthFlags();
void         SetFrameGen(FrameGenMode m);
// Live frame generation from the PS menu (KYTY_FRAMEGEN_LIVE=1: the launcher's verified GTA VI live session only).
// Available while Helix reconstructs and no live render / backend change is in flight; switching on allocates on demand
// at the current render size, switching off stops FG work at once and retires its native buffers after the GPU drained.
bool         FrameGenOutputSupported(); // also applies to the restart-only menu
bool         LiveFrameGenSession();   // this launch offers live FG at all (fixed for the process)
bool         LiveFrameGenAvailable(); // and a change can be made now
bool         RequestLiveFrameGen(FrameGenMode m); // idempotent; false: refused (not available now)
// Output-relative FG quality (upscaler/fgQuality.h): the interpolation height, 0 = off. 3840 x 2160 offers 2160 (full
// output, default) or 1440, 2560 x 1440 offers 1440 or 1080, 1920 x 1080 only 1080, independent of the render size and
// the upscaler. TAA live route only (the mode-5 route uses PssrLive::Request). A change while FG runs drains it, starts
// the new height behind the real-memory guard and commits only on real/generated pairs at that height, else restores
// the previous one. False: refused (it does not fit, or something else is in flight); LiveFrameGenStatus says why.
bool         RequestLiveFrameGenLines(uint32_t lines);
// Live FG backend + height switch (all 8 states: Off, FSR 3, Native-motion, MAKO Flow/Game/Dynamic/Program, LSFG)
// on any LiveFrameGenSession (Yotei, Wolverine, GTA VI TAA). Drains & releases old FG memory before starting the next.
bool         RequestLiveFrameGenChoice(bool fg_on, uint8_t backend, uint32_t lines);
uint8_t      FgLiveBackend();
uint32_t     FgLiveQualityLines(); // the live session's chosen interpolation height (0: no live FG)
uint32_t     FgLiveOutputHeight(); // the output height the options are offered for (0: no live FG)
std::string  LiveFrameGenStatus();
// FG's native guide buffer is being allocated, held for live FG, or retiring: live render / backend changes wait.
void         FgPresenterInUse(bool busy); // live FG import lifetime
bool         FgPresenterCanStart(); // native guide pool ready and remaining allocation fits
void         FgPresenterFailed(); // stop fixed FG and notify any pending transaction
bool         FgBusy();
// Maximum source height for FSR. GTA specifies the chosen height even for full HLX output,
// since the physical composite may be larger. Zero leaves the source unchanged.
uint32_t     FgPresenterWorkingHeight();
// The presenter, once its interpolator exists: FSR's displaySize and the bytes its contexts and images really hold
// (FidelityFX's own accounting plus the driver's image requirements). Live FG verifies the chosen height against it.
void         FgNotePresenterMemory(uint32_t display_w, uint32_t display_h, uint64_t bytes);
// LSFG's settings (KYTY_FRAMEGEN_LSFG_PERF, KYTY_FRAMEGEN_LSFG_FLOW, ...): set live (an empty value: the default), else
// from the environment. A change bumps the revision; LSFG's context is re-opened.
void         SetFgOption(const std::string& name, const std::string& value);
std::string  FgOption(const char* name);
uint32_t     FgOptionsRevision();
// LSFG: interpolate the HUD-less frames and put the UI back from the real frame (titles whose profile gives a HUD-less
// frame). KYTY_FRAMEGEN_LSFG_HUDLESS: 0 off, else on (the default).
bool         FgExternalHudless();
const char*  FrameGenName(FrameGenMode m);
// Why frame generation is off (not enough free memory to start, or it stopped itself), else empty.
std::string  FrameGenStatus();
// The setting is on and not paused for memory: the presenter generates frames.
bool         FrameGenActive();
// Presenter, every 250 ms while the setting is on: pauses frame generation when free memory falls
// too low (the presenter then frees its memory) and resumes it when enough is free again. Returns FrameGenActive().
bool         FgMemoryTick();
struct FgPlane {
	uint64_t offset = 0;      // in the guide buffer
	uint32_t width = 0, height = 0, pitch = 0; // this frame's extent; pitch in elements (4 bytes each)
};
struct FgFrame {
	uint64_t seq = 0; // boundary invocation
	uint64_t buffer_generation = 0; // assigned when FgTake holds the set
	int      set = -1;
	// R32_FLOAT, R16G16_FLOAT at 1/factor of the render size (<= 720 lines: frame interpolation and its memory do
	// not need more), nearest depth of each block; the vectors' scale and the jitter are for this size.
	FgPlane  depth {}, motion {};
	uint32_t capacity_w = 0, capacity_h = 0; // largest plane any frame can have (the interpolator's sizes)
	uint32_t render_w = 0, render_h = 0, factor = 1;
	uint32_t output_w = 0, output_h = 0;
	float    jitter[2] {}, mv_scale[2] {}, near_plane = 0, far_plane = 0, fov_y = 0, frame_ms = 0;
	bool     reset = false;
	// The frame without its UI at output size (A2B10G10R10, as the display buffer holds it), when the title's profile
	// names its UI composite (FgHudlessDraw saved it before that draw); else hudless_ok false.
	FgPlane  hudless {};
	bool     hudless_ok = false;
};
// The translator, before each draw into a display buffer: whether FgHudlessDraw wants to see it (frame generation on,
// a HUD-less composite in the profile, its buffer allocated).
bool FgHudlessWanted();
bool FgHudlessShaderMatch(uint64_t shader);
// The translator, at a draw into a display buffer on the graphics ring, with the pixel shader's address and user data:
// when it is the profile's UI composite, the dispatch saving this frame's HUD-less scene into `ib` (it writes the
// compute SH registers kTouchedSh; the caller puts the title's back, after a barrier that writes GL2 back). True when
// emitted.
bool FgHudlessDraw(uint64_t ps, const uint32_t* ud, uint32_t ud_have, std::vector<uint32_t>& ib, uint64_t& writer);
// Exact raster HUD-less frame: the original composite draws once with transparent UI, its display pixels are
// copied on GPU, then the original draw runs with its UI restored. Translator supplies producer/consumer barriers.
bool FgHudlessReplayDraw(uint64_t ps, const uint32_t* ud, uint32_t have, std::vector<uint32_t>& ib);
bool FgHudlessReplayCopy(uint64_t display, uint32_t w, uint32_t h, uint32_t tile, std::vector<uint32_t>& ib);
// PSSR frame generation (KYTY_PSSR_FRAMEGEN): the title's scene blit into the display, and a copy of that display
// (before the UI is blended on) into this frame's HUD-less slot. The caller validates the colour target's layout.
bool PssrSceneBlit(uint64_t ps);
void PssrEdgeAA(uint64_t table, uint64_t display, uint32_t w, uint32_t h, std::vector<uint32_t>& ib);
bool PssrStageBlitCapture(uint64_t table, uint64_t display, uint32_t w, uint32_t h, std::vector<uint32_t>& ib, uint64_t& reader);
void PssrStageBlitComplete(uint64_t id, bool reached);
bool FgPssrHudlessCopy(uint64_t display, uint32_t w, uint32_t h, std::vector<uint32_t>& ib, uint64_t& reader);
void PssrHudlessComplete(uint64_t id, bool reached);
// Duplicate the DMA-BUF for a set held by FgTake. The caller owns the returned fd.
int FgBufferFd(const FgFrame& frame, uint64_t* size);
// The current guide buffer whatever set is held (MAKO FG's runtime imports it once per buffer): a dup'd DMA-BUF fd and
// its size and generation (a new buffer after a re-init or a quality change), -1 while frame generation has none.
int FgBufferFd(uint64_t* size, uint64_t* generation);
// MAKO FG / LSFG (makoFrameGen.h), after a generated frame: reports the actual interpolation size and estimated bytes
// so the live FG session only verifies pairs generated at the requested height (FSR 3 reports its own: FgNotePresenterMemory).
void FgNoteExternalPresenter(uint32_t display_w, uint32_t display_h, uint64_t bytes);
// Presenter, at a flip: the set of boundary `want` (the boundary that flip follows, FgFlipBoundary), held until
// FgRelease; older ones are dropped. `want` 0 (unknown): the newest complete set newer than `after`.
bool FgTake(uint64_t after, FgFrame* out, uint64_t want = 0);
// The label tracker, at a flip of display buffer `index`, in GPU order: the last boundary before it is that flip's
// frame's (the title may already be a frame further on the GPU when the presenter shows the flip).
void     FgNoteFlip(int index);
// VideoOut, as it copies display buffer `index` for a flip: that flip's boundary (0: none known).
uint64_t FgFlipBoundary(int index);
// VideoOut, as the title registers a display buffer.
// videoOut: whether the title was told its display is HDR (picks the profile's HDR final composite pass).
void NoteTitleHdr(bool hdr);
int RenderSizeRestart();
void FgAddDisplayBuffer(uint64_t addr, uint64_t size);
// The translator, before each draw: whether to report colour targets (frame generation is on, buffers are known).
bool FgWatchDisplay();
// The translator, at a draw into colour target `target`: if it lies in a display buffer, the frame of the newest
// emitted guides drew that buffer.
bool FgNoteDisplayWrite(uint64_t target); // (true: `target` is in a display buffer)
// VideoOut, at a flip of the buffer at `buffer` (index `index`): the guides of the frame whose image it holds,
// else FgFlipBoundary(index).
uint64_t FgFlipGuides(uint64_t buffer, int index);
void FgRelease(int set);

} // namespace NativeUpscaler

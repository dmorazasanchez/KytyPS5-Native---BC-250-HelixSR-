#ifndef EMULATOR_SRC_GRAPHICS_NATIVE_GPU_NATIVESHADOW_H_
#define EMULATOR_SRC_GRAPHICS_NATIVE_GPU_NATIVESHADOW_H_

#include "graphics/guest_gpu/guestQueues.h"

#include <bitset>
#include <cstdint>
#include <functional>
#include <span>
#include <vector>

// The title's GPU work on the PS5's APU: every command buffer it submits is read, translated where amdgpu needs other
// packets, and submitted to the gfx and compute rings. ("Shadow" is from the time when it ran beside a Vulkan renderer.)
//
// Diagnostics: KYTY_NATIVE_GPU_STATS=1 logs pipeline statistics (vertices, primitives, pixel shader
// invocations) of the first frames with draws; KYTY_NATIVE_GPU_DUMP_REGS=<frame> writes the
// shadowed register state of that frame to KYTY_NATIVE_GPU_DUMP_DIR.

namespace Libs::Graphics::NativeGpu {

// Before a title's memory is set up: the settings of the PS5's APU (BC-250, PS5 under Linux), or, without one, the reason
// and the end of the process (nativeDefaults.cpp).
void ApplyNativeDefaults();

// Translates and natively submits one guest DCB in shadow mode. Does nothing unless enabled. On a
// GPU timeout or context reset it disables itself for the rest of the run.
void ShadowSubmitDcb(const uint32_t* dcb, uint32_t size_in_dwords);

// The same for an asynchronous compute buffer (KYTY_NATIVE_GPU_ACB=1, or "dry" to only translate
// and report). ACBs run on the gfx ring in guest submission order with the DCBs, unless
// KYTY_NATIVE_GPU_ACB_RINGS=1 (with native labels): then each guest compute queue is a compute
// ring and waits between the rings are real GPU waits.
void ShadowSubmitAcb(const uint32_t* acb, uint32_t size_in_dwords);

// Guest queues: 0x20 to 0x58 are a title's compute queues (IsGuestComputeQueue, guestQueues.h), 0 its main graphics
// queue; the submit calls let no other number of the title's through. kGuestAgrQueue is the title's second graphics ring, the one the PS5 kernel gives it next to the
// main ring ("AGR", gfx pipe 0 queue 1, its own registers): sceAgcDriverAgrSubmitDcb's buffers. No queue
// context carries that number.
constexpr uint32_t kGuestAgrQueue = 0x100;

// KYTY_NATIVE_GPU_THREAD=1: submissions go through a pipeline (ShadowEnqueue) instead of running on the
// caller's thread: `then` (handing the buffer to Kyty's command processor) runs once the native GPU
// work has completed, in submission order within each guest queue (one queue's buffer held on a guest
// wait lets the others' finish first). `queue` is 0 for a DCB (and for Kyty's own submissions, with a
// null buffer, which only keep their place in that order), kGuestAgrQueue for an AGR DCB, the guest
// compute queue for an ACB.
bool ShadowThreaded();
// True on the pipeline thread that hands finished buffers to Kyty.
bool ShadowOnPipelineThread();
void ShadowEnqueue(const uint32_t* buffer, uint32_t size_in_dwords, uint32_t queue,
                   std::function<void(std::span<const uint32_t>)> then);

// Native labels (KYTY_NATIVE_GPU_LABELS, on by default in primary mode with the pipeline; =0 brings
// back Kyty writing them): the GPU writes the guest's labels, EOP interrupts come from a tracker that
// watches the GPU pass points in the IB, and `then` gets only the packets Kyty's command processor
// still has to run (flips, waits for a flip), or nothing at all, instead of the whole guest buffer,
// which Kyty then never reads again. A buffer the native path refuses is walked whole for its labels
// and flips, and its GPU work is lost (counted in the log, "LEFT OUT").
bool ShadowNativeLabels();
// What native labels signal on the host: a queue's EOP interrupt (event id: 0 for the graphics queues,
// else the guest compute queue) and the reference clock written for timestamp labels.
void ShadowSetHost(std::function<void(int event_id, uint32_t context_id)> interrupt,
                   std::function<uint64_t()> reference_clock);
// Requests a DCB's flip (AgcDcbSetFlip) once the GPU has passed it, from the tracker thread.
void ShadowSetFlipHost(std::function<void(int handle, int index, int flip_mode, int64_t flip_arg)> flip);
// The EOP flip order (VideoOutDriver::EopFlipOrder: how many SetFlip releases have run), which the tracker puts into
// WaitUntilSafeForRendering's padding before Kyty's command processor runs it, from the tracker thread.
void ShadowSetEopFlipOrderHost(std::function<uint64_t()> order);
// Direct presentation, at a WaitUntilSafeForRendering: whether the display still has the buffer, so that the work behind the
// wait is held (LabelOracle::HoldForDisplay). `flips`: interrupt contexts of the EOP flips released ahead of the wait.
// `may`: from under the translator's locks, so it takes none; false when `keeps` would say no. `keeps`: the exact answer,
// from the pipeline's worker, which holds no lock then; `passed`: the GPU is done with everything ahead of the wait. After a
// yes the host calls ShadowWakeHeld when that may have changed.
void ShadowSetDisplayHost(std::function<bool(int handle, int index, std::span<const uint32_t> flips)>              may,
                          std::function<bool(int handle, int index, std::span<const uint32_t> flips, bool passed)> keeps);
// From the pipeline's worker, once the buffer that ends in the release of the EOP flip with interrupt context `ctx` is
// on the GPU and before anything else is queued: the host queues that flip's own GPU passes (the copy of its frame),
// which then run right behind the frame. Returns when they are queued.
void ShadowSetFlipAheadHost(std::function<bool(uint32_t ctx)> ahead);
// KYTY_FLIP_AHEAD=1 (exactly "1", read once; unset or anything else: off): the flip's own GPU passes are queued from
// the pipeline's worker (above) instead of at the flip's interrupt. The one switch for nativeShadow.cpp and
// videoOut.cpp, so the worker never collects flips the video-out side would not take, or the other way round.
bool FlipAheadEnabled();
// KYTY_FLIP_AHEAD_FENCE (read once; on unless "0"): the passes of a flip queued ahead wait on the GPU for the title's
// graphics job that ends in the flip's release. Without it nothing orders the two: the kernel holds a job back until the
// ring is empty when it needs a page-table flush first, and the presenter's job, submitted later, then runs before the
// frame is rendered and shows the buffer's previous picture (PPSA38500, 2026-12-20: every second frame two frames old).
// A flip with no fence to wait on is not queued ahead: its frame is taken at its interrupt.
bool FlipAheadFenceOn();
// From the GPU thread, in the flip-ahead call of the EOP flip `ctx`: the fence the pipeline's worker left for it, a sync
// file the caller owns (-1: none).
int ShadowTakeFlipFence(uint32_t ctx);

// Guest memory rendered natively, as pieces of exported GPU buffers (dma-buf fd, buffer size, offset,
// length), so Kyty's presenter can copy a surface on the GPU instead of reading it on the CPU. False
// when not in primary mode, when any byte is not resident, or with KYTY_NATIVE_GPU_NO_ZERO_COPY=1.
struct NativeDmabufPiece {
	int      fd;
	uint64_t bo_size;
	uint64_t bo_offset;
	uint64_t len;
};
bool ShadowDmabufPieces(uint64_t vaddr, uint64_t size, std::vector<NativeDmabufPiece>& out);
// A label a held piece waits on was written outside the tracker (host memory): look at held pieces now.
void ShadowWakeHeld();
// KYTY_HLX_EARLY_RELEASE: the next CS on the title's gfx ring waits in the kernel for this sync_file (the caller keeps it).
bool ShadowSetGfxInFence(int sync_file);

// A video-out buffer registered with DCC: in native primary mode (KYTY_NATIVE_GPU_GEM and
// KYTY_NATIVE_GPU_PRIMARY, unless KYTY_NATIVE_GPU_DISPLAY_DCC=1) the presenter takes it as uncompressed; true then.
// The buffer has a plain copy for that (ShadowAddDisplayCopy), or else the translator draws it without DCC.
bool ShadowDisplayWithoutDcc(uint64_t addr, uint64_t size);

// A video-out buffer the presenter takes from a plain copy (DisplayCopyMode). The PS5's display engine
// scans a buffer out as the title left it, DCC and all, while Kyty's presenter copies plain memory. So the title's
// buffer stays as on the PS5 (drawn and read with its DCC), and for each of its flips a compute pass copies it,
// through the texture unit, into `plain`: a buffer of the same size and layout that holds plain pixels. The pass reads the buffer's DCC as the title's draws wrote it, which need not be the metadata registered
// here. The title's memory is only read.
struct NativeDisplaySurface {
	uint64_t address       = 0; // the registered buffer
	uint64_t size          = 0;
	uint64_t metadata      = 0; // the DCC metadata it is registered with; 0 for a buffer registered without
	uint64_t metadata_size = 0;
	uint64_t plain         = 0; // guest memory the pass fills: `size` bytes, 64 KiB aligned
	uint64_t label         = 0; // the buffer's flip label (sceVideoOutGetBufferLabelAddress)
	uint32_t width         = 0;
	uint32_t height        = 0;
	uint32_t format        = 0; // texture descriptor format
	uint32_t tile_mode     = 0; // texture descriptor tile mode
	// KYTY_PRESENT_DCC_IMPORT=3: guest range [plain_release, plain_release + plain_size), whole GEM blocks of the
	// backing that hold the plain buffer and nothing else (given back once the buffer is shown through its DCC
	// import); plain_size 0 otherwise.
	uint64_t plain_release = 0;
	uint64_t plain_size    = 0;
};
// How video-out buffers reach the presenter in native primary mode with GEM backing (0 outside it, and with direct
// scan-out, which shows the title's buffer itself). 2, the default: buffers registered with DCC keep it and are
// copied; the others are taken as they are. KYTY_NATIVE_GPU_DISPLAY_COPY=0: no copies, video-out buffers are drawn
// without DCC (ShadowDisplayWithoutDcc). =1: every buffer is copied, still drawn without DCC (the pass on its own).
int DisplayCopyMode();
// sceVideoOutRegisterBuffers2, before the buffer's first ImageInfo. False when the copy cannot be made (no GEM
// backing, `plain` not mapped for the GPU, no free slot): the buffer is then presented as without this.
bool ShadowAddDisplayCopy(const NativeDisplaySurface& surface);
void ShadowRemoveDisplayCopy(uint64_t label);
// sceVideoOutSubmitEopFlip: the flip with interrupt context `ctx` shows the video-out buffer with flip label `label`
// (a title may register one buffer under several indices, with different formats: the label tells them apart). The
// copy pass goes before the RELEASE_MEM that raises that context, whatever label it writes.
void ShadowNoteFlipContext(uint32_t ctx, uint64_t label);
// ShadowDisplayPlain's answer without running or taking anything, for a flip whose frame is copied ahead of its
// release: 1 when the flip's command buffer carried the copy pass (`*plain`: the plain buffer), 0 when the buffer has
// no plain copy and is presented as it is, -1 when the pass would have to run as a job of its own.
int ShadowDisplayPlainCarried(uint64_t label, uint32_t ctx, uint64_t* plain);
// A flip of the video-out buffer with flip label `label`, whose request has interrupt context `ctx`: true, with the
// plain buffer to present. The flip's command buffer carried the copy pass, or (a flip submitted from the CPU has no
// packet to put it in front of) the pass runs now as a job of its own and is waited for.
bool ShadowDisplayPlain(uint64_t label, uint32_t ctx, uint64_t* plain);
// A headset picture. The PS5 shows a headset's textures by a shader of its own (the reprojection), which reads them as
// the title describes them: layer, DCC and all. So does this pass: it reads each texture through that descriptor and
// writes the plain texels side by side into `plain`.
struct NativeEyePicture {
	std::span<const std::array<uint32_t, 8>> eyes; // one or two texture descriptors, the left eye first
	uint32_t                                 width = 0; // of one eye in `plain`
	// For foveated textures: where each pixel of the picture lies in the texture, as normalized coordinates, `width` columns
	// then `plain.height` rows, an eye after the other. Empty: pixel for pixel. `map_at`: guest memory for them.
	std::span<const float>                   map;
	uint64_t                                 map_at = 0;
	NativeDisplaySurface                     plain;     // `plain`, `size`, `width` (of all textures), `height`, `format`, `tile_mode`
};
// Runs the pass and waits for it (up to 1 s). Null when the picture is there, else why it is not.
const char* ShadowCopyEyes(const NativeEyePicture& picture);
// KYTY_PRESENT_DCC_COMPARE (swapchain.cpp, test): for a plain copy's address, the buffer it is copied from and how the
// title draws that buffer with DCC: `dcc` is the metadata address its draws use (0: not learned yet), `dcc6`/`dcc7`
// dwords 6 and 7 of the title's descriptor, `registered_dcc` the metadata it was registered with.
struct NativeDisplayDcc {
	uint64_t source         = 0;
	uint64_t size           = 0;
	uint64_t dcc            = 0;
	uint64_t dcc_size       = 0;
	uint64_t registered_dcc = 0;
	uint32_t dcc6           = 0;
	uint32_t dcc7           = 0;
	uint32_t control        = 0; // the title's CB_COLORn_DCC_CONTROL
	uint32_t width          = 0;
	uint32_t height         = 0;
};
bool ShadowDisplayDccOf(uint64_t plain, NativeDisplayDcc* out);
// A video-out buffer's DCC layout, by the title's CB_COLORn_DCC_CONTROL (MAX_UNCOMPRESSED_BLOCK_SIZE bits 3:2,
// MAX_COMPRESSED_BLOCK_SIZE bits 6:5, INDEPENDENT_64B_BLOCKS bit 9, INDEPENDENT_128B_BLOCKS bit 20).
// Readable: the layout the texture unit was measured to read right (independent 64B blocks, 64B max compressed: GT7,
// Ghost of Yotei, 0x80208); others (Hollow Knight: Silksong's 256B blocks, not independent, 0x48) showed colour noise
// through the copy pass and the import. Importable: a layout the DCC import modifiers describe (256B max uncompressed,
// as RADV's descriptors always use).
inline bool DisplayDccTextureReadable(uint32_t control) {
	return ((control >> 2u) & 3u) == 2u && ((control >> 5u) & 3u) == 0u && (control & (1u << 9u)) != 0 &&
	       (control & (1u << 20u)) == 0;
}
inline bool DisplayDccImportable(uint32_t control) {
	return ((control >> 2u) & 3u) == 2u && ((control >> 5u) & 3u) <= 2u;
}
// The presenter shows such buffers through the DCC import with the CB's decompress (KYTY_PRESENT_DCC_IMPORT 1 or 3, the
// carve's conditions, and a driver that offers every layout: patch 0008 with the decompress). Where it does not, the
// translator draws video-out buffers whose layout is not readable without DCC (nativePm4.cpp, fix_display_dcc).
// SetDisplayDccDecompressImport / DisplayDccDecompressImport: nativePm4.h.
// KYTY_PRESENT_DCC_COMPARE set (with the native GEM primary path): DCC display buffers are carved at registration.
bool DccCompareCarveWanted();
// The presenter's device offers the DCC import modifier (vulkanWindow.cpp, once after device creation). Until it is set,
// and when it is false, DccCompareCarveWanted is false: no carve and no whole-block plain copies.
void SetDccImportDriverOffered(bool offered);
// The driver also offers every layout's modifier, with the CB's decompress for the unreadable ones (vulkanWindow.cpp).
void SetDccDecompressDriverOffered(bool offered);
// KYTY_PRESENT_DCC_IMPORT: the presenter showed the buffer whose plain copy is `plain` through its DCC import with
// metadata `dcc` (ok), or could not (!ok, the copy pass comes back). True when that changed the buffer's state.
bool ShadowDisplayImported(uint64_t plain, uint64_t dcc, bool ok);
// The presenter cannot show the video-out buffer at `addr` (the buffer or its plain copy) through its DCC import, for
// as long as it stays registered: its carve was refused at registration (amdgpu.bc250_dynamic_uma turns VRAM requests
// into GTT ones, see ImportCarveGtt), the driver does not offer its layout's modifier, its pixels or metadata are not
// one dma-buf piece, or the import failed. A DCC layout the texture unit does not read is then drawn without DCC
// (fix_display_dcc) and its copy reads it plain; a readable one keeps its DCC, which the copy pass reads. Said once
// per buffer, with `why`.
void ShadowDisplayNoImport(uint64_t addr, const char* why);
// KYTY_PRESENT_DCC_IMPORT=3 (with the conditions of DccCompareCarveWanted): as =1, and a plain buffer's RAM is given
// back (GemBacking::DemoteGuestRange, data dropped) once every flip of it has gone through the import for
// kReleaseAfter flips; an import that fails later brings it back (zeros) before the copy pass comes back.
bool DccImportFreesPlain();
// KYTY_PRESENT_DCC_IMPORT=3: the inodes of the exported buffers a plain copy given back lay in, since the last call.
// The presenter drops its imports of them (DisplaySource::Forget): an import keeps the buffer alive.
void ShadowTakeReleasedDmabufs(std::vector<uint64_t>& out);
// GEM backing's block size (16 MiB unless KYTY_NATIVE_GPU_BLOCK_MIB).
uint64_t ShadowGemBlockSize();
// KYTY_PRESENT_TILED_IMPORT and KYTY_PRESENT_DCC_IMPORT as every reader sees them: the variable's value, or the code
// default when it is unset or empty. Defaults since 2026-12-17: tiled import "1" (on), DCC import "3" (on, plain
// copies given back); "0" (or any value the readers do not know) turns a switch off. The DCC import needs a driver
// that offers the modifier (patched RADV, RADV_BC250_KYTY_DCC_IMPORT=1); without one it does nothing.
const char* PresentTiledImportSetting();
const char* PresentDccImportSetting();
// The GEM backing offset of guest address `vaddr` (false when it is not in the backing).
bool ShadowBackingOffsetOf(uint64_t vaddr, uint64_t* offset);

// Direct scan-out flips (KYTY_DIRECT_PRESENT=1; off unless set, for now). On the PS5 a flip does no GPU
// work: the title's release has written the frame, and the kernel queues the buffer itself to the display
// for the next vblank. With this on, display buffers become VRAM scan-out buffers at registration and
// flips hand them to the display (Xwayland, gamescope, a DCN plane) without Kyty's copies. Wanted only
// with GEM backing in primary mode (KYTY_NATIVE_GPU_GEM, KYTY_NATIVE_GPU_PRIMARY, not KYTY_NATIVE_GPU_NULL)
// and without flip dumps (KYTY_NATIVE_GPU_DUMP_FLIPS, a pending "dump N" of KYTY_NATIVE_GPU_CTL), whose
// frames go through Vulkan. The switches are read once; the rest is checked at each call: false once the
// native path has failed to start or turned itself off, since Kyty then renders through Vulkan into its
// own images and the display buffers no longer receive frames. Any thread, lock-free.
bool DirectPresentWanted();

struct NativeDisplayBuffer {
	int      dmabuf_fd = -1; // borrowed: valid while the process lives; dup() to keep
	uint64_t bo_size   = 0;
	uint64_t bo_offset = 0;  // offset of the buffer's first byte in the buffer (DRI3 offset0)
};
// sceVideoOutRegisterBuffers2 (title thread, no VideoOut lock held): the display buffer [addr, addr + size)
// becomes one VRAM scan-out buffer at the same guest addresses (GemBacking::CarveGuestRange). Idempotent:
// the same range again returns the same buffer. False, with the buffer left as it was (presented through
// Vulkan), when DirectPresentWanted() is false or the carve is refused. Never takes the native path's lock
// and never waits for the GPU; takes tens of milliseconds.
bool ShadowCarveDisplayBuffer(uint64_t addr, uint64_t size, NativeDisplayBuffer* out);
// KYTY_PRESENT_TILED_IMPORT=1 (read once; on by default since 2026-12-17, =0 off): a display buffer being registered that direct presentation
// did not carve is carved the same way (GemBacking::CarveGuestRange: one VRAM buffer at the same guest addresses,
// within KYTY_DIRECT_PRESENT_VRAM_MIB), so the presenter can import it as one tiled Vulkan image (swapchain.cpp,
// TiledImports). Needs GEM + primary mode. False when off or refused; the buffer then stays as it was.
bool ShadowCarveForTiledImport(uint64_t addr, uint64_t size);
bool TiledImportCarveWanted();
// sceVideoOutUnregisterBuffers / close: [addr, addr + size) is no longer a registered display buffer. Its
// carve stays (and keeps the data), to be reused if the range is registered again. Any thread.
void ShadowReleaseDisplayBuffer(uint64_t addr, uint64_t size);
// The display completed a direct flip (the DirectPresenter's event thread): what a Vulkan flip does here
// through ShadowOnFlip and ShadowFlipStats, less making the buffer resident (a carve is) and the dumps
// (they force Vulkan flips): the PS5 per-VMID registers, KYTY_NATIVE_GPU_FLIP_STATS / FLIP_TRACE with no
// presenter time, KYTY_NATIVE_GPU_AUDIT's flip count.
void ShadowOnDirectFlip();

// sceAgcDriverSetTFRing / sceAgcDriverSetHsOffchipParam: the title's tessellation rings, which native
// IBs program as the PS5 driver would (VGT_TF_*, VGT_HS_OFFCHIP_PARAM).
void ShadowSetTessellationRings(uint64_t tf_ring_base, uint32_t tf_ring_bytes, uint64_t offchip_granularity,
                                uint64_t offchip_buffering);

// KYTY_NATIVE_GPU_FLIP_STATS=1: called at each flip with the time the presenter spent preparing it;
// logs per-flip averages (flip interval, native submission time, presenter time).
void ShadowFlipStats(double present_seconds);
// KYTY_NATIVE_GPU_FLIP_TRACE: the title has just submitted a DCB (agc), before the pipeline takes it.
void ShadowNoteDcbSubmit();
// The title set a REWIND valid (AgcRewindPatchSetRewindState): the worker waiting for it looks at once.
void ShadowRewindSet(const uint32_t* cmd);
// Lock-free hint from presentation (FlipQueue::Prepare / Presenter::Present) that a short Vulkan
// present CS is about to be queued on gfx_0.0.0: lets an open native stream end cleanly at the
// next chunk boundary instead of trapping the present copy behind the rest of the frame.
void ShadowYieldGfxRing();
// Flush the KFD VMIDs before a new compute queue or imported display buffer is used.
bool ShadowFlushKfdMappings();

// Stops the title's native GPU work where it stands before the process goes (the game menu's exit,
// exec, a fatal error; SIGTERM, SIGINT and SIGHUP do it themselves), as the PS5 kernel stops a title's
// queues: left on the rings, a job waiting for a label nobody will write times out, and the GPU reset
// that follows takes the BC-250 down. Once; `why` goes to the log.
void ShadowStopGpu(const char* why);

// Whether the native path runs, so that a flip's display surface in guest memory is its GPU work's result. False before the
// first command buffer and after the path has ended (exit, exec, a GPU failure).
bool ShadowShowsNativeFrames();

// Whether the native path runs the title's command buffers at this moment (KYTY_NATIVE_GPU_PRIMARY, always set for a title).
// Kyty's command processor walks every buffer as well, for its waits, labels and flips.
// KYTY_NATIVE_GPU_NULL=1 makes it true with nothing rendering at all, for CPU-side measurements.
bool PrimaryRendering();
// KYTY_NATIVE_GPU_LOD_STATS=1: the native path runs GET_LOD_STATS, so Kyty must not fill the buffer.
bool NativeLodStats();
// KYTY_LOD_STATS_MODE=usage (the default) or =banks, or KYTY_LOD_STATS_LOG=N: the translator collects
// the counter banks of the T#s each draw and dispatch reaches (MIP_STATS_CNT_EN, word6[7:0]).
bool LodBankScanOn();
// The banks seen before the GET_LOD_STATS packet that writes `addr`, once per packet; false when the
// scan is off or no report was published for it. The pipeline thread publishes; this takes.
bool TakeLodStatsBanks(uint64_t addr, std::bitset<256>& banks);
// KYTY_LOD_STATS_TRAP: makes the pages of [addr, addr + size) inaccessible; LodStatsTrapFault
// (called from the host fault handler with the faulting thread's ucontext_t) logs each CPU access with
// its PC and single-steps it before closing the pages again.
void LodStatsTrapArm(uint64_t addr, uint64_t size);
bool LodStatsTrapFault(uint64_t vaddr, uint64_t pc, bool write, void* native_context);
// KYTY_CMD_TRAP=1 with the control socket's "wtrap N" (diagnostics): CPU writes to guest command memory traced for N
// flips (see CmdTrapOnFlip); =hle traces libSceAgc's SH register setters instead. KYTY_CMD_PROBE adds hardware
// breakpoints on program code, or write watches on data, for the same window. CmdTrapNote: a range FlattenIndirectBuffers read as commands; CmdTrapSetCode: the program's code.
bool CmdTrapOn();
void CmdTrapDemand(uint32_t flips);
void CmdTrapNote(uint64_t va, uint64_t bytes);
void CmdTrapSetCode(uint64_t lo, uint64_t hi);
bool CmdTrapFault(uint64_t vaddr, uint64_t pc, bool write, void* native_context);
// KYTY_CMD_TRAP=hle: libSceAgc's register setters report a pixel shader they set (0: none found; `first`: the first pairs).
bool CmdTrapHleArmed();
// KYTY_NATIVE_GPU_WWATCH=1 (diagnostics, nativeWwatch.cpp): a hardware write watch on X + 0x20 after a graphics
// RELEASE_MEM that writes 1 to X and raises the title's interrupt with context id 0 (Saros's load stall, ISSUES #20).
// The hooks record what touches the watched label while a watch is set; each is one relaxed load when off.
bool WwatchOn();
bool WwatchArmed();
void WwatchArm(uint64_t x);
void WwatchGpuWrite(uint64_t addr, uint64_t bytes, uint64_t value, bool compute, bool gpu);
void WwatchIrq(int event_id, uint32_t context_id, uint32_t registrations, int result, int merge);
void WwatchPick(uint64_t ident, uint64_t data, uint32_t fflags);
void WwatchSetCode(uint64_t lo, uint64_t hi);
// The stop paths, before anything is released or the process ends: the blocks of the watches still set, with their
// records (up to 500 ms; once per process; nothing when the watch is off or no watch is set).
void WwatchFlush(const char* why);
void CmdTrapHleRecord(uint32_t ps, uint32_t kind, uint64_t table, const uint32_t* first, uint32_t first_n);

// Called at every video-out flip with the guest surface about to be presented. For the flips
// listed in KYTY_NATIVE_GPU_DUMP_FLIPS ("300,600" or a range "300-2000/10"), writes to
// KYTY_NATIVE_GPU_DUMP_DIR (default "."):
//   flip_<n>.native.raw  the guest bytes as the native path rendered them,
//   flip_<n>.txt         the layout, the flip's interrupt context and the frame it shows (flips reserved before it),
//   flip_<n>.draws.txt   the draws and dispatches of that frame (KYTY_NATIVE_GPU_CTL), whenever it is shown,
//   flip_<n>.rts.txt     every color target bound since the previous flip, with flip_<n>.rt_<addr>.native.raw for each
//                        (KYTY_NATIVE_GPU_DUMP_RTS).
// `flip_ctx`: the interrupt context a command buffer raises the flip with (its draws are that frame's).
void ShadowOnFlip(uint64_t address, uint64_t size, uint32_t width, uint32_t height,
                  uint32_t bytes_per_pixel, uint32_t pixel_format, uint32_t tile_mode, uint32_t flip_ctx);

} // namespace Libs::Graphics::NativeGpu

#endif // EMULATOR_SRC_GRAPHICS_NATIVE_GPU_NATIVESHADOW_H_

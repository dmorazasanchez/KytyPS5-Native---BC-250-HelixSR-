#include "graphics/native_gpu/upscaler/baseLive.h"
#include "loader/renderResolution.h"
#include "loader/renderStepTable.h"
#include "graphics/native_gpu/upscaler/pssrLive.h"
#include "graphics/native_gpu/upscaler/pssrGo.h"
#include "common/quietPlay.h"
#include "common/threads.h"
#include "graphics/native_gpu/nativeUpscaler.h"
#include "graphics/presentation/window/frameGen.h"
#include "graphics/presentation/window/makoFrameGen.h"
#include "graphics/presentation/window/makoVariant.h"

#if defined(KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER) && defined(__linux__)
#include "graphics/native_gpu/gemBacking.h"
#include "graphics/native_gpu/nativeShaderPatches.h"
#include "graphics/native_gpu/nativeShadow.h"
#include "graphics/presentation/performanceOverlay.h"
#include "graphics/native_gpu/upscaler/frameGenGuard.h"
#include "graphics/native_gpu/upscaler/hlxDescriptors.h"
#include "graphics/native_gpu/upscaler/hlxLayout.h"
#include "graphics/native_gpu/upscaler/hlxLifetime.h"
#include "graphics/native_gpu/upscaler/hlxSkipNote.h"
#include "graphics/native_gpu/upscaler/liveResizeGuard.h"
#include "graphics/native_gpu/upscaler/pssrBridge.h"
#include "loader/gtaPssr.h"
#include "graphics/native_gpu/upscaler/temporalInputs.h"
#include "graphics/native_gpu/upscaler/taaCalibration.h"
#include "loader/gtaLiveRender.h"
#include "loader/systemContent.h"
#include "graphics/native_gpu/upscaler/titleProfile.h"
#include "graphics/native_gpu/upscaler/upscalerShaders.h"
#include "graphics/shader/shaderBindings.h"
#include "kernel/memory.h"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <linux/hw_breakpoint.h>
#include <linux/perf_event.h>
#include <sys/syscall.h>
#include <linux/dma-buf.h>
#include <linux/kfd_ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>
#include <sched.h>
#include <cstddef>
#if defined(__GLIBC__)
#include <malloc.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <span>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <spawn.h>
#include <nlohmann/json.hpp>

extern char** environ;

namespace NativeUpscaler {
// Live changes on the base-console PSSR titles (defined with LiveUpscalerTarget).
bool StepsTitle();
bool BaseLiveSession();
bool BaseLiveResolution();
extern std::atomic<uint32_t> g_base_launch_h;

namespace {
using Libs::Graphics::ShaderTextureResource;
namespace Prospero = Libs::Graphics::Prospero;
bool VerifiedGtaGuideTitle();
const Loader::GtaBuild::Build* GtaProfileBuild();
PssrBridge::Mode PssrMode();
bool PssrSession();
bool StrictTemporal();
bool CalibratedHlxFlags(uint32_t* flags); // (taa_static_v1 calibration; defined with it)
bool CompositeRouteWanted();               // (the startup-preset composite route; defined with TakeComposite's helpers)
thread_local bool       t_blocking_reads = false; // a thread that may wait for GemBacking's lock (never the translator)
thread_local bool       t_no_retry       = false; // one attempt only (the calibration snapshot's size-halving reads on the translator)

// ---- Guest reads (same bounded reader as the verified FSR3 host capture) ----------------------
bool Read(uint64_t va, void* dst, size_t n) {
	if (va < 0x10000 || va > 0x7fffffffffffULL || n > 0x10000) {
		return false;
	}
	if (auto* gem = Libs::LibKernel::Memory::GetGemBacking(); gem != nullptr && gem->ReadGuest(va, dst, n) == n) {
		return true;
	}
	iovec local {dst, n}, remote {reinterpret_cast<void*>(va), n};
	return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
template <class T>
T At(uint64_t va) {
	T v {};
	Read(va, &v, sizeof(v));
	return v;
}
void Name(uint64_t va, char (&out)[65]) {
	uint16_t s[64] {};
	Read(va, s, sizeof(s));
	for (unsigned i = 0; i < 64; i++) {
		out[i] = s[i] != 0 && s[i] < 128 ? static_cast<char>(s[i]) : 0;
	}
	out[64] = 0;
}

// ---- Named FSR3 host contract (verified offsets from the dispatch description at 0x900014fd0) ---
// The first seven come from the dispatch description; the last two are FSR3's own prepare_inputs
// outputs (named UAV bindings of that job), captured only as a cross-check of the input reads.
enum Res : unsigned { kColor, kDepth, kMotion, kExposure, kReactive, kComposition, kOutput, kDilatedMotion, kDilatedDepth, kResCount };
constexpr unsigned    kSourceCount        = 7;
constexpr unsigned    kOffsets[kResCount] = {8, 0xb8, 0x168, 0x218, 0x2c8, 0x378, 0x638};
constexpr const char* kNames[kResCount]   = {"r_input_color_jittered", "r_input_depth",
                                             "r_input_motion_vectors", "r_input_exposure",
                                             "r_reactive_mask",        "r_transparency_and_composition_mask",
                                             "rw_upscaled_output", "rw_dilated_motion_vectors", "rw_dilated_depth"};

struct Resource {
	uint64_t              handle = 0;
	ShaderTextureResource t {};
	bool                  present = false;
};
constexpr uint32_t kPssrStage = 6;
struct Snapshot {
	uint64_t                   id = 0, params = 0, packet = 0, shader = 0;
	uint32_t                   stage = 0;
	uint64_t                   source_id = 0; // title invocation, before the final composite takes its own ID
	uint64_t                   generation = 0, import_generation = 0;
	uint32_t                   pssr_flags = 0;
	uint32_t                   capture = 0;
	bool                       predicted = false, reused = false, early_guides = false, filtered = false, live_camera = false;
	Temporal::CameraPlanes     camera {};
	Resource                   raster_history; // second MRT, kept current for native-TAA fallback
	std::array<uint64_t, 4>    job_packets {}; // each verified job's DISPATCH_DIRECT in the guest command buffer
	int                        use_hlx = -1;   // decided once, at the first translated job: 1 HLX replaces FSR3
	int                        fg_set  = -1;   // frame generation guide set written at this boundary
	bool                       released_early = false; // KYTY_HLX_EARLY_START: its rest went to the GPU at the helper's note
	bool                       gated   = true; // false: a guide copy only (no CPU-held gate, nothing to release)
	bool                       compute_ring = false; // the boundary's ring: early release only makes the gfx ring wait
	bool                       keep_taa = false; // title constant flag requires keeping TAA this frame (e.g. auxiliary masks)
	bool                       pssr_cb_sil = false;  // KYTY_PSSR_CB_SIL=1: depth-gated checkerboard silhouette repair in Stage 0 pack
	bool                       pssr_tonemap = false; // KYTY_PSSR_TONEMAP_BRIDGE=1: reversible perceptual exposure compression (IsHDR=0)
	ShaderTextureResource      pssr_exposure {};
	std::array<Resource, kResCount> res {};
	std::array<std::array<uint32_t, 2>, kResCount> dims {}; // this frame's packed extent per resource
	std::array<uint8_t, 0x730> p {};
	template <class T>
	T Field(unsigned o) const {
		T x {};
		std::memcpy(&x, p.data() + o, sizeof(x));
		return x;
	}
};

enum class Mode { Off, Probe, Roundtrip, Passthrough, Hlx };
std::atomic<int> g_upscaler {0};   // UpscalerKind, set by the settings (menu, file, KYTY_NATIVE_UPSCALER=hlx)
std::atomic<int> g_level {-1};     // -1 dynamic, else a level of the 128x72 grid (LevelSize; 16+ below the title's table)
std::atomic<int> g_preset {0};     // Preset
std::atomic<int> g_output_h {0};   // HLX output height (1440, 1800); 0 the title's own output
std::atomic<int> g_yotei_live_level {-1}; // temporary DRS override until the transaction confirms it
std::atomic<uint64_t> g_live_probe_eop {0}; // GPU-reached flips, not queued requests
bool YoteiLiveOptIn() {
    static const bool enabled=[] {
        const char* v=std::getenv("KYTY_YOTEI_LIVE_RENDER");
        return v && std::strcmp(v,"1")==0;
    }();
    return enabled;
}
bool GtaFixedLiveOptIn() {
    static const bool enabled=[] {
        const auto* v=std::getenv("KYTY_GTA_LIVE_UPSCALER");
        const auto* t=std::getenv("KYTY_GTA_LIVE_UPSCALER_TEST");
        return (v && !std::strcmp(v,"1")) || (t && !std::strcmp(t,"1"));
    }();
    return enabled;
}
bool LiveSwitchOptIn() {
    static const bool enabled=[] {
        const auto* r=std::getenv("KYTY_GTA_LIVE_RENDER");
        return GtaFixedLiveOptIn() || (r && !std::strcmp(r,"1")) || YoteiLiveOptIn();
    }();
    return enabled;
}
const char* YoteiRoundTripTrigger() {
    static const char* const path=std::getenv("KYTY_YOTEI_LIVE_RENDER_TEST");
    return path && path[0]=='/' ? path : nullptr;
}
bool RenderBindingTraceEnabled() {
    static const bool enabled=[] {
        const char* v=std::getenv("KYTY_LIVE_RENDER_TRACE");
        return v && std::strcmp(v,"1")==0;
    }();
    return enabled;
}
enum class LivePhase { Idle, FgDrain, Drain, Retire, NativeGap, Starting, Failed, Resize, Confirm };
std::atomic<LivePhase> g_live_phase{LivePhase::Idle};
// One publish operation for the height and backend, so the render thread cannot see half a request.
constexpr uint32_t kNoLiveRequest = 0;
constexpr uint32_t kLiveBackendMask = 0xff;
std::atomic<uint32_t> g_live_request{kNoLiveRequest}; // height in the high bits, backend + 1 in the low byte
uint32_t EncodeLiveRequest(UpscalerKind backend, uint32_t height = 0) {
    return (height << 8u) | (static_cast<uint32_t>(backend) + 1u);
}
int LiveBackend(uint32_t request) { return static_cast<int>(request & kLiveBackendMask) - 1; }
std::atomic<uint32_t> g_live_render_confirmed{0}; // (w << 16) | h confirmed on the GPU, 0 none
std::atomic<int>      g_live_render_result{0};    // last render request: 1 confirmed, -1 refused/failed, 0 none
std::atomic<int>      g_live_render_reason{0};    // GtaLiveRender::RejectReason, or -1 timeout / -2 GPU mismatch

std::atomic<bool> g_hlx_reset {true}; // the next HLX frame starts a new history (activation, resolution change)
// The render generation (upscaler/liveResizeGuard.h): +1 at an explicit render or output size change (ApplySettings,
// an in-place live resize), never at a title's own dynamic resolution. Caches of descriptors, constants and jitter
// predictions are only served within one generation.
std::atomic<uint64_t> g_render_generation {1};
// KYTY_GTA_LIVE_INPLACE=1: a live render-size step the running helper can take (LiveGuard::DecideInPlace) keeps it.
std::atomic<bool>     g_live_inplace {false};  // the transaction in flight is an in-place one
std::atomic<uint32_t> g_hlx_slow_size {0};     // LiveGuard::PackSize of the first frame that gets the start's reply window
std::atomic<uint32_t> g_layout_flags {0};      // the flags the running helper's layout was sent with
bool LiveInPlaceWanted() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_GTA_LIVE_INPLACE");
		return v != nullptr && v[0] == '1' && v[1] == '\0';
	}();
	return on;
}
// KYTY_GTA_IMAGE_PROBE=1 (diagnostic, GTA VI's composite route): per render generation, the jitter range HLX gets,
// the route each TAA invocation took, and the title's 1x1 exposure image as read (logged, never given to HLX).
bool ImageProbeWanted() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_GTA_IMAGE_PROBE");
		return v != nullptr && v[0] == '1' && v[1] == '\0';
	}();
	return on;
}
// KYTY_HLX_COLOR_TRANSFER=srgb (A/B, HLX FSR 4 on a display-referred composite route only): the layout tells FidelityFX the
// colour is perceptual (FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE, 0x100) instead of linear. Off: unchanged flags.
bool ColorTransferSrgbWanted() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_HLX_COLOR_TRANSFER");
		return v != nullptr && std::strcmp(v, "srgb") == 0;
	}();
	return on;
}
uint64_t BumpRenderGeneration(const char* why, int level, int output_h);
// KYTY_NATIVE_UPSCALER: test modes (probe/roundtrip/passthrough) fix the mode; "hlx" only sets the initial choice.
Mode EnvMode() {
	static const Mode m = [] {
		const char* v = std::getenv("KYTY_NATIVE_UPSCALER");
		if (v == nullptr) {
			return Mode::Off;
		}
		if (!std::strcmp(v, "probe")) return Mode::Probe;
		if (!std::strcmp(v, "roundtrip")) return Mode::Roundtrip;
		if (!std::strcmp(v, "passthrough")) return Mode::Passthrough;
		if (!std::strcmp(v, "hlx")) return Mode::Hlx;
		std::fprintf(stderr, "[native upscaler] unknown KYTY_NATIVE_UPSCALER=%s: off\n", v);
		return Mode::Off;
	}();
	return m;
}
Mode GetMode() {
	const Mode env = EnvMode();
	if (env == Mode::Probe || env == Mode::Roundtrip || env == Mode::Passthrough) {
		return env;
	}
	const int u = g_upscaler.load(std::memory_order_relaxed);
	return u == static_cast<int>(UpscalerKind::Hlx) || u == static_cast<int>(UpscalerKind::HlxDlss) ||
	               u == static_cast<int>(UpscalerKind::HlxFull)
	           ? Mode::Hlx
	           : Mode::Off;
}
// Last seen per frame, for the menu's status line.
std::atomic<uint32_t> g_last_render {0}, g_last_output {0}; // (w << 16) | h
std::atomic<float>    g_last_hlx_ms {0.0f};
// Coherent dimensions of the last successful final-composite helper dispatch.
std::atomic<uint64_t> g_completed_composite_size {0};
std::mutex            g_up_note_mutex; // a message for the menu's status line (a refused or stopped upscaler)
std::string           g_up_note;
std::atomic<int>      g_server_state {0}; // 0 not started, 1 starting, 2 connected, -1 failed
const char* ModeName(Mode m) {
	switch (m) {
		case Mode::Probe: return "probe";
		case Mode::Roundtrip: return "roundtrip";
		case Mode::Passthrough: return "passthrough";
		case Mode::Hlx: return "hlx";
		default: return "off";
	}
}

const char* UpscalerLogPath() {
	static const char* path = [] {
		const char* p = std::getenv("KYTY_NATIVE_UPSCALER_LOG");
		return p && *p ? p : nullptr;
	}();
	return path;
}
bool HlxTimingWanted() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_HLX_TIMING");
		return v && v[0] == '1';
	}();
	return on;
}
bool UpscalerDiagnosticsWanted() {
	return UpscalerLogPath() || HlxTimingWanted();
}

void LogJson(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void LogJson(const char* fmt, ...) {
	if (Common::QuietPlay() && !UpscalerDiagnosticsWanted()) return;
	static std::mutex m;
	static FILE*      f = [] {
		const char* p = UpscalerLogPath();
        return p != nullptr ? std::fopen(p, "a") : nullptr;
	}();
	char    buf[8192];
	va_list ap;
	va_start(ap, fmt);
	std::vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	std::lock_guard g(m);
	std::fprintf(stderr, "[native upscaler] %s\n", buf);
	if (f != nullptr) {
		std::fprintf(f, "%s\n", buf);
		std::fflush(f);
		const std::string_view event = buf;
		if (event.starts_with("{\"event\":\"hlx_startup\"") || event.starts_with("{\"event\":\"hlx_warmup\"")) {
			// These one-time diagnostic checkpoints must survive a host freeze during GPU setup.
			fdatasync(fileno(f));
		}
	}
}

uint64_t BumpRenderGeneration(const char* why, int level, int output_h) {
	const uint64_t g = g_render_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
	LogJson("{\"event\":\"render_generation\",\"generation\":%llu,\"why\":\"%s\",\"level\":%d,\"output_h\":%d}",
	        static_cast<unsigned long long>(g), why, level, output_h);
	return g;
}

double MonoSec() {
	timespec ts {};
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

// ---- Title profile (upscaler/titleProfile.h) ------------------------------------------------------------------
using Profiles::Json;
using Profiles::JGet;
using Profiles::JStr;
using Profiles::TitleProfile;
// `${KYTY_UPSCALER_PROFILE_DIR}` (else ~/.config/KytyPS5-Native/upscaler-profiles): the scanner writes profiles
// there, but only KYTY_UPSCALER_PROFILE selects one. Say when the running title's file exists unselected.
void NoteUnselectedProfile(const std::string& title_id) {
	if (title_id.empty()) return;
	const char* env  = std::getenv("KYTY_UPSCALER_PROFILE_DIR");
	const char* home = std::getenv("HOME");
	std::string dir  = env != nullptr && *env != 0 ? std::string(env)
	                  : std::string(home != nullptr ? home : "/tmp") + "/.config/KytyPS5-Native/upscaler-profiles";
	DIR* d = opendir(dir.c_str());
	if (d == nullptr) return;
	while (dirent* e = readdir(d)) {
		const std::string name = e->d_name;
		if (name.size() <= title_id.size() || name.compare(0, title_id.size(), title_id) != 0 || name[title_id.size()] != '-' ||
		    !name.ends_with(".json") || name.ends_with(".runtime.json") || name.ends_with(".calibration.json")) continue;
		LogJson("{\"event\":\"profile_available\",\"title\":\"%s\",\"path\":\"%s\",\"set\":\"KYTY_UPSCALER_PROFILE\"}",
		        title_id.c_str(), (dir + "/" + name).c_str());
		break;
	}
	closedir(d);
}
// Without KYTY_UPSCALER_PROFILE only the title the built-in profile was made for gets it; any other title runs with
// no profile (no upscaler), instead of checking another title's addresses and logging its name.
TitleProfile LoadProfile() {
	const char* path = std::getenv("KYTY_UPSCALER_PROFILE");
	if (path != nullptr && path[0] != 0) return Profiles::LoadProfileFile(path);
	std::string title_id;
	Loader::SystemContentParamSfoGetString("TITLE_ID", &title_id);
	NoteUnselectedProfile(title_id);
	if (title_id.empty() || title_id == "PPSA26344") return Profiles::BuiltinYotei();
	TitleProfile none;
	none.title = title_id + " (no profile)";
	none.why   = "no upscaler profile for this title";
	return none;
}

const TitleProfile& Prof() {
	static const TitleProfile p = [] {
		TitleProfile q = LoadProfile();
		LogJson("{\"event\":\"profile\",\"source\":\"%s\",\"title\":\"%s\",\"usable\":%d,\"returns\":%u,\"drs\":%d,\"why\":\"%s\"}",
		        q.builtin ? "builtin" : q.path.c_str(), q.title.c_str(), q.usable ? 1 : 0, q.return_count, q.drs ? 1 : 0, q.why.c_str());
		return q;
	}();
	return p;
}

// HDR variant is decided by the actual final draw; keep the fast SDR-only cache path.
std::atomic<bool> g_title_hdr {false};
std::atomic<int> g_composite_seen {-1}, g_layout_hdr {-1};
bool CompositeHdr() {
    if (!Prof().taa_composite_hash_hdr) return false;
    const int seen=g_composite_seen.load(std::memory_order_relaxed);
    return seen<0 ? g_title_hdr.load(std::memory_order_relaxed) : seen==1;
}
uint32_t CompositeSceneFormat() { return CompositeHdr()?Prof().taa_composite_scene_format_hdr:Prof().taa_composite_scene_format; }
bool CompositeLdr() { return CompositeHdr()?Prof().taa_composite_ldr_hdr:Prof().taa_composite_ldr; }

// ---- Kyty-owned GPU memory: code + descriptor tables (uncached) and linear staging (cached) ------
struct KfdBuffer {
	uint32_t handle = 0;
	int      fd     = -1;
	uint64_t va = 0, kfd = 0, size = 0;
	uint8_t* cpu = nullptr;
	bool     Create(uint64_t bytes, bool uncached, bool map_cpu = true) {
		auto* gem = Libs::LibKernel::Memory::GetGemBacking();
		if (gem == nullptr || !gem->CreateKfdBuffer(bytes, uncached, &handle, &fd, &va, &kfd)) {
			return false;
		}
		size = bytes;
		if (!map_cpu) return true;
		void* p = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (p == MAP_FAILED) {
			LogJson("{\"event\":\"error\",\"what\":\"mmap staging\",\"errno\":%d}", errno);
			gem->FreeKfdBuffer(handle, fd, kfd);
			*this = {};
			return false;
		}
		cpu = static_cast<uint8_t*>(p);
		return true;
	}
	void Sync(bool start, bool read) const {
		dma_buf_sync s {};
		s.flags = (start ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END) | (read ? DMA_BUF_SYNC_READ : DMA_BUF_SYNC_RW);
		ioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
	}
};

constexpr uint32_t kSlots        = 64; // in-flight boundaries (each holds its frame: one at a time in practice)
constexpr uint32_t kTablesPerSlot = 10;
constexpr uint64_t kCodePack     = 0x0000;
constexpr uint64_t kCodeUnpack   = 0x0100;
constexpr uint64_t kCodePackRg   = 0x0200; // two-channel 16-bit float (pack_rg16f.s)
constexpr uint64_t kCodeUnpackA0 = 0x0300; // unpack writing alpha 0 (unpack_rgb0.s)
constexpr uint64_t kCodeCopy4    = 0x0400; // image -> image (copy*.s): HLX mode, both sides through T#s
constexpr uint64_t kCodeCopy2    = 0x0500;
constexpr uint64_t kCodeCopy1    = 0x0600;
constexpr uint64_t kCodeCopy4A0  = 0x0700;
constexpr uint64_t kCodeFgGuides = 0x0800; // frame generation guides, reduced (fg_guides.s; up to 0x800 bytes)
constexpr uint64_t kTables       = 0x1000; // kSlots * kTablesPerSlot * 64 bytes
constexpr uint64_t kFlags        = 0x10000; // one dword per slot: 1 = run the unpack
constexpr uint64_t kFailFlags    = kFlags + 0x100;
constexpr uint64_t kStamps       = 0x10400; // KYTY_NATIVE_UPSCALER_STALL: two GPU clocks per slot (16 bytes)
constexpr uint64_t kCodeScale4A0 = 0x11000;
constexpr uint64_t kCodeClear1   = 0x12000; // clear1.s: HLX's reactive / composition masks for titles without them (TAA)
constexpr uint64_t kCodeCopy4Scale = 0x12100; // copy4_scale.s: HLX output x the TAA's exposure into the title's output
constexpr uint64_t kHudlessTables = 0x12400;  // its tables: one 128-byte table per HUD-less slot (kFgSets * 128 <= 0x400)
constexpr uint64_t kCompositeTables = 0x12800; // kSlots private {root pointers, scene/UI composite globals}, 128 bytes each
constexpr uint64_t kPassthroughTables = 0x14800; // render-sized TAA exposure copies, separate from the final composite
constexpr uint64_t kCodeCopy4A1 = 0x17000;
constexpr uint64_t kCodeCopy1Rz = 0x17100;      // copy1_rz.s: linear view depth -> reversed-Z (taa depth_linear)
constexpr uint64_t kCodeDespeckle4 = 0x17200;   // despeckle4.s: the composite route's colour copy with a 3x3 neighbour clamp
constexpr uint64_t kCodeFgHudless = 0x17600;    // fg_hudless.s: frame generation's HUD-less frame (up to 0x400 bytes)
constexpr uint64_t kCodeCalLuma = 0x16800;      // cal_luma.s: TAA calibration luminance planes (taa_static_v1)
constexpr uint64_t kCalTables   = 0x16A00;      // its tables: two 64-byte tables per frame generation guide set
bool StallWanted() {
	static const bool v = [] {
		const char* e = std::getenv("KYTY_NATIVE_UPSCALER_STALL");
		return e != nullptr && e[0] == '1';
	}();
	return v;
}
 // HLX output -> the title's output at another size (scale4_a0.s; up to 0x1000 bytes)
constexpr uint64_t kTransparentUi = 0x18000; // linear 32x32 RGBA16F; Astro UI alpha is transmittance
// upscale_composite table_bicubic_v1 (GTA VI): kSlots private {table (64 bytes), constants (256 bytes)}, 320 bytes each
constexpr uint64_t kCompositeWideTables = 0x1A000;
constexpr uint64_t kCompositeWideBytes  = 320;
constexpr uint64_t kCodeDespeckle4G = 0x20000; // second-brightest neighbour clamp
constexpr uint64_t kCodeGlintTaa = 0x20400; // pre-bloom ranked clamp and exposure copy
constexpr uint64_t kPssrTables  = 0x21000; // KYTY_NATIVE_PSSR=linear: scale4_a0 tables, a ring of kPssrTableCount
constexpr uint32_t kPssrTableCount = 32;    // (128 bytes each; the translator runs at most a few frames ahead)
constexpr uint64_t kCodePssrEdge = 0x22000;
constexpr uint64_t kStageTables  = 0x22800; // KYTY_PSSR_STAGE_DIR: 7 diagnostic pack tables (448 B)
constexpr uint64_t kCodePssrPack = 0x22A00; // pssr_pack.s: opt-in checkerboard silhouette repair + reversible exposure compression
constexpr uint64_t kCodePssrTmUnpackA0 = 0x23000; // pssr_tm_unpack_a0.s: exact inverse perceptual unpack (alpha 0)
constexpr uint64_t kControlSize  = 0x23400;
static_assert(kCodePssrEdge + sizeof(k_upscaler_pssr_edge) <= kStageTables && kStageTables + 8 * 64 <= kCodePssrPack);
static_assert(kCodePssrPack + sizeof(k_upscaler_pssr_pack) <= kCodePssrTmUnpackA0 &&
              kCodePssrTmUnpackA0 + sizeof(k_upscaler_pssr_tm_unpack_a0) <= kControlSize);
// Six typed 8x8 planes, tables, two timestamps and a sparse luma plane.
constexpr uint64_t kSampleStride = 16384;
constexpr uint32_t kLumaW = 60, kLumaH = 33;
static_assert(8192 + kLumaW * kLumaH * sizeof(float) <= kSampleStride);
bool PssrExposure() {
	if (Loader::GtaPssr::Live()) return g_upscaler.load() == int(UpscalerKind::Hlx);
	static const bool requested = [] {
		const auto* opt = std::getenv("KYTY_PSSR_EXPOSURE");
		return opt && std::strcmp(opt, "khl2") == 0;
	}();
	return requested && Loader::GtaPssr::IsGta();
}
bool PssrAutoExposureFallback() {
	static const bool requested = [] {
		const auto* opt = std::getenv("KYTY_PSSR_AUTO_EXPOSURE");
		return opt && std::strcmp(opt, "1") == 0;
	}();
	return requested && Loader::GtaPssr::IsGta() && !PssrExposure();
}
// The base titles' exposure texture does not reach the helper: without a word the upscaler takes 1.0, while Marvel's
// Wolverine's is 270-1090 (a scene it then sees as nearly black; reported as oversharpened, 2026-12-22). The upscaler
// measures the exposure itself instead. KYTY_PSSR_AUTO_EXPOSURE=0: as before.
bool BaseAutoExposure() {
	static const bool on = [] {
		const auto* opt = std::getenv("KYTY_PSSR_AUTO_EXPOSURE");
		return !opt || std::strcmp(opt, "0") != 0;
	}();
	return on;
}
// Depth-gated Stage 0 checkerboard silhouette repair (targets GTA VI seq=8829 960x1080 sun-shadow dropout).
// Enabled by default on GTA VI PSSR; opt-out with KYTY_PSSR_CB_SIL=0 for A/B comparison.
bool PssrCbSilWanted() {
	static const bool requested = [] {
		const auto* opt = std::getenv("KYTY_PSSR_CB_SIL");
		return !opt || std::strcmp(opt, "0") != 0;
	}();
	return requested && Loader::GtaPssr::IsGta();
}
// Reversible exposed perceptual Reinhard+sqrt bridge for KHL1 PSSR->DLSS (IsHDR=0, using GTA VI's 1x1 exposure T#).
// Enabled by default on KHL1 PSSR->DLSS when explicit KHL2 exposure and AutoExposure override are absent; opt-out with =0.
bool PssrTonemapBridgeWanted() {
	static const bool requested = [] {
		const auto* opt = std::getenv("KYTY_PSSR_TONEMAP_BRIDGE");
		return (!opt || std::strcmp(opt, "0") != 0) && !std::getenv("KYTY_NATIVE_UPSCALER_HLX_FLAGS");
	}();
	return requested && Loader::GtaPssr::IsGta() && !PssrExposure() && !PssrAutoExposureFallback();
}
std::array<std::atomic<bool>, kSlots> g_pssr_slot_tm {};
bool PssrVerify() { return Loader::GtaPssr::Live(); }
std::atomic<bool> g_pssr_verifying {true};
bool PssrVerifying() { return PssrVerify() && g_pssr_verifying.load(std::memory_order_acquire); }
bool PssrSamples() {
	static const bool requested = [] {
		const auto* opt = std::getenv("KYTY_PSSR_TRACE");
		return opt && std::strcmp(opt, "1") == 0;
	}();
	return requested && Loader::GtaPssr::Enabled();
}
// KYTY_PSSR_FRAMEGEN=1 (with KYTY_FRAMEGEN=fsr3, checked again by the PSSR loader): fixed FSR 3 2x frame generation from
// the title's own mfsr2 inputs. Guides are the same-frame PSSR depth and motion (never TAA's), only for frames whose
// projection matched the packet; the HUD-less image is the display right after the title's scene blit, before its UI.
bool PssrFrameGen() {
	static const bool requested = [] {
		const auto* opt = std::getenv("KYTY_PSSR_FRAMEGEN");
		return opt && std::strcmp(opt, "1") == 0;
	}();
	return requested && Loader::GtaPssr::Enabled();
}
// GTA VI 01.002.001, PSSR route: the 3-vertex 4K scene blit (tonemapped 2_10_10_10 scene -> 8_8_8_8 display, blue-noise
// dither). Its UI is blended onto the same display afterwards by a separate draw.
constexpr uint64_t kPssrSceneBlitHash = 0x8331313a188faafaull;
static_assert(kCodeGlintTaa + sizeof(k_upscaler_despeckle4gs) <= kPssrTables && kPssrTables + kPssrTableCount * 128u <= kCodePssrEdge);
// Early TAA and final composite IDs advance independently. Never let a queued
// composite overwrite an early dispatch's descriptors before the GPU reads them.
// Per early slot: FG (128), HLX depth/motion (128), history mask (64).
constexpr uint64_t kEarlyStride = 320;
constexpr uint64_t kCodeHlxFgGuides = 0x17a00;
static_assert(kCodeFgHudless + sizeof(k_upscaler_fg_hudless) <= kCodeHlxFgGuides);
static_assert(kCodeHlxFgGuides + sizeof(k_upscaler_hlx_fg_guides) <= kTransparentUi);
constexpr uint64_t kEarlyTables  = 0xB000;
static_assert(kTables + kSlots * kTablesPerSlot * 64u <= kEarlyTables && kEarlyTables + kSlots * kEarlyStride <= kFlags);

struct Region {
	uint64_t offset = 0, bytes = 0;
	uint32_t w = 0, h = 0, bpp = 0, pitch = 0, format = 0; // capacity; pitch in elements, 256-byte rows
};

struct Device {
	std::atomic<int>       state {0}; // 0 none, 1 allocating, 2 ready, -1 failed, -2 cleanup failed
	bool                   ok = false;
	KfdBuffer              control, staging;
	std::array<Region, kResCount> region {}; // by Res; kExposure only in KHL2
	std::array<ShaderTextureResource, kResCount> hlx {}; // HLX mode: the server's shared textures, by Res
	std::array<uint64_t, kResCount> cleared_dims {};     // synthetic mask (w<<32|h) already zeroed on GPU
	uint64_t               staging_need = 0;
} g_dev;

alignas(64) uint32_t g_gates[kSlots] {};
// KYTY_NATIVE_UPSCALER_STALL: the helper job's GPU clocks per slot (Done), to split the boundary's stall into before the
// helper's job starts (EOP -> Go -> helper -> its queue) and after it ends (helper -> Done -> release -> resubmission).
std::array<std::array<uint64_t, 2>, kSlots> g_hlx_job_ts {};
struct PssrTiming {
	uint64_t id, begin, end;
	double queue_ms, done_ms;
	bool prepared, tracker;
};
std::array<PssrTiming, kSlots> g_pssr_time {}; // g_mutex, read at exact output EOP

std::atomic<bool> g_hlx_healthy {true}; // cleared by the first failed HLX frame: FSR3 runs again from then on

std::mutex                            g_mutex;
std::map<uint64_t, Snapshot>          g_building;
std::deque<std::shared_ptr<Snapshot>> g_pending;
std::atomic<uint32_t>                 g_pending_count {0};
std::atomic<bool>                     g_consumer_taa_pending {false};
std::map<uint64_t, std::shared_ptr<Snapshot>> g_inflight;
// PSSR unpack reads the imported image *after* the helper gate. Pin its
// tables and the imports until a second tracker point passes the final barrier.
std::array<uint64_t, kSlots> g_pssr_readers {}, g_pssr_spatial {}; // g_mutex
uint64_t                              g_sequence = 0;

uint32_t BytesPerElement(uint32_t format) {
	switch (format) {
		case 1: return 1;  // 8_UNORM
		case 13: return 2; // 16_FLOAT (Marvel's Wolverine's TAA depth)
		case 22: return 4; // 32_FLOAT
		case 29: return 4; // 16_16_FLOAT
		case 36: return 4; // 11_11_10_FLOAT (HLX: R11G11B10_FLOAT; Marvel's Wolverine's scene colour)
		case 50: return 4; // 2_10_10_10_UNORM (GTA VI's display-referred composite scene; copy4 converts it into an RGBA16F region)
		case 71: return 8; // 16_16_16_16_FLOAT
		default: return 0; // deliberately narrow: each additional encoding needs its own check
	}
}
bool Plain2D(const ShaderTextureResource& t) {
	return t.Type() == Prospero::ImageType::kColor2D && t.BaseLevel() == 0 && t.Depth() == 0 && t.BaseArray5() == 0 &&
	       BytesPerElement(static_cast<uint32_t>(t.Format())) != 0 && t.Width5() + 1u >= 32 && t.Height5() + 1u >= 18;
}

// ---- HLX server (helper/hlx_server.cpp): wire format shared with it ------------------------------
constexpr uint32_t kFrameMagic = 0x3146484bu, kPrepMagic = 0x3150484bu,
                   kGoMagic = 0x3147484bu, kDoneMagic = 0x3144484bu;
constexpr unsigned kHlxOrder[] = {kColor, kDepth, kMotion, kReactive, kComposition, kOutput, kExposure};
// KYTY_HLX_EARLY_RELEASE: WireLayout.pad bit 0 asks the helper for a note right after it submits a frame's job, before
// it waits for it (same first 16 bytes as WireDone).
constexpr uint32_t kSubmittedMagic = 0x3153484bu; // "KHS1"
constexpr uint32_t kLayoutWantSubmitted = 1u;
// KYTY_HLX_EARLY_START: WireLayout.pad bit 1. A helper that takes "go when this fence signals" (WireGo with
// kGoFenceMagic and the fence as SCM_RIGHTS) says so with bit 1 in its notes' status.
constexpr uint32_t kLayoutEarlyStart = 2u;
constexpr uint32_t kGoFenceMagic     = 0x4647484bu; // "KHGF"
struct WireSubmitted {
	uint32_t magic;
	int32_t  status;
	uint64_t id;
};
struct WireGo {
	uint32_t magic;
	uint32_t cancel;
	uint64_t id;
};
using WireLayout = HlxWire::Layout;
using WireLayoutReply = HlxWire::Reply;
struct WireFrame {
	uint32_t magic, reset;
	uint64_t id;
	uint32_t rw, rh, ow, oh;
	float    jitter[2], mv_scale[2], pre_exposure, frame_ms;
	uint32_t backend, pad; // 0 HLX FSR 4 (FidelityFX), 1 HLX DLSS Model E (NGX)
	// The title's camera and sharpening, as its FSR3 receives them. Description offsets verified in its provider
	// adapter (re/provider-adapter.disasm 0x3a82..0x3ad1: public ffxDispatchDescUpscale +0x188/+0x18c/+0x19c..+0x1ab,
	// FidelityFX API header layout, copied to the internal description at rbp-0x760 +0x708/+0x70c/+0x71c..+0x72b).
	float    camera_near, camera_far, fov_y, meters_per_unit;
	uint32_t sharpen;
	float    sharpness;
};
struct WireDone {
	uint32_t magic;
	int32_t  status;
	uint64_t id;
	float    gpu_ms_total, gpu_ms_hlx, cpu_ms;
	uint32_t pad;
	uint64_t gpu_ts_begin, gpu_ts_end; // the helper job's GPU clock at its start and end, 0 when not sampled
};
constexpr size_t kWireDoneV1 = offsetof(WireDone, gpu_ts_begin); // a helper without the clocks
bool WireDoneSize(ssize_t got) { return got == static_cast<ssize_t>(sizeof(WireDone)) || got == static_cast<ssize_t>(kWireDoneV1); }
std::atomic<int> g_hlx {-1}; // connected socket
// KYTY_HLX_EARLY_RELEASE=1: on the helper's "submitted" note the boundary's rest goes to the GPU at once, its CS waiting in
// the kernel for the helper's job (the fence on the shared output image, DMA_BUF_IOCTL_EXPORT_SYNC_FILE), instead of
// after the helper's Done and two CPU wake-ups. A dup of the output image's dma-buf; -1 when off.
int                   g_hlx_out_fd = -1;
// Optional input evidence for the 1080p -> 4K composite. RADV's shared
// textures are GPU-only. Use the existing typed pack shaders and one
// process-lifetime buffer, read only after the pack EOP while the gate is
// closed. No per-frame captures outside the two short diagnostic bursts.
constexpr uint32_t kCropWidth = 1024, kCropHeight = 512;
constexpr uint64_t kCropPixels = kCropWidth * kCropHeight;
constexpr std::array<Region, 4> kCrops {{
    {0,                 8 * kCropPixels, kCropWidth, kCropHeight, 8, kCropWidth, 71},
    {8 * kCropPixels,   4 * kCropPixels, kCropWidth, kCropHeight, 4, kCropWidth, 22},
    {12 * kCropPixels,  4 * kCropPixels, kCropWidth, kCropHeight, 4, kCropWidth, 29},
    {16 * kCropPixels,      kCropPixels, kCropWidth, kCropHeight, 1, kCropWidth, 1},
}};
constexpr uint64_t kCropBytes = kCrops.back().offset + kCrops.back().bytes;
KfdBuffer g_crops;
const char* CropDirectory() {
	static const char* dir = std::getenv("KYTY_HLX_CAPTURE_DIR");
	return dir && *dir ? dir : nullptr;
}

void SaveCrops(const Snapshot& s) {
	g_crops.Sync(true, true);
	std::vector<uint8_t> data(g_crops.cpu, g_crops.cpu + kCropBytes);
	g_crops.Sync(false, true);
	std::thread([data = std::move(data), id = s.id, captured = s.capture, dir = std::string(CropDirectory())] {
		uint32_t saved = 0;
		for (unsigned i = 0; i < kCrops.size(); ++i) {
			if (!(captured & (1u << i))) continue;
			const auto& r = kCrops[i];
			const std::string path = dir + "/" + std::to_string(id) + "-" + std::to_string(i) + ".raw";
			if (FILE* f = std::fopen(path.c_str(), "wbx")) {
				const bool ok = std::fwrite(data.data() + r.offset, 1, r.bytes, f) == r.bytes;
				if (std::fclose(f) == 0 && ok) saved |= 1u << i;
			}
		}
		LogJson(R"({"event":"temporal_crop","id":%llu,"saved":%u})", static_cast<unsigned long long>(id), saved);
	}).detach();
}

// Opt-in PSSR 4-stage + input diagnostic capture (KYTY_PSSR_STAGE_DIR + KYTY_PSSR_STAGE_IDS).
// Inert (zero allocation, zero dispatches) when KYTY_PSSR_STAGE_DIR is unset.
constexpr uint32_t kStageInW = 1024, kStageInH = 320, kStageOutW = 2048, kStageOutH = 640;
constexpr uint64_t kStageInPx = uint64_t(kStageInW) * kStageInH, kStageOutPx = uint64_t(kStageOutW) * kStageOutH;
constexpr std::array<Region, 7> kStageRegions {{
    {0,                                              8 * kStageInPx,  kStageInW,  kStageInH,  8, kStageInW,  71}, // 0: 1080p HDR input
    {8 * kStageInPx,                                 4 * kStageInPx,  kStageInW,  kStageInH,  4, kStageInW,  22}, // 1: 1080p depth
    {12 * kStageInPx,                                4 * kStageInPx,  kStageInW,  kStageInH,  4, kStageInW,  29}, // 2: 1080p motion
    {16 * kStageInPx,                                8 * kStageOutPx, kStageOutW, kStageOutH, 8, kStageOutW, 71}, // 3: 4K pre-writeback hlx[kOutput]
    {16 * kStageInPx + 8 * kStageOutPx,              8 * kStageOutPx, kStageOutW, kStageOutH, 8, kStageOutW, 71}, // 4: 4K post-writeback r.output
    {16 * kStageInPx + 16 * kStageOutPx,             8 * kStageOutPx, kStageOutW, kStageOutH, 8, kStageOutW, 71}, // 5: 4K post-tonemap 2_10_10_10 -> FP16
    {16 * kStageInPx + 24 * kStageOutPx,             4 * kStageOutPx, kStageOutW, kStageOutH, 4, kStageOutW, 56}, // 6: 4K pre-UI display 8_8_8_8
}};
constexpr const char* kStageNames[7] = {"0-color", "0-depth", "0-motion", "1-hlx_out", "2-guest_out", "3-tonemap", "4-display"};
constexpr uint64_t    kStageBufBytes = kStageRegions.back().offset + kStageRegions.back().bytes;
KfdBuffer             g_stage_buf;
std::mutex            g_stage_sync_mutex;
std::atomic<uint64_t> g_stage_pending_blit {0};
const char* StageCaptureDir() {
	static const char* dir = std::getenv("KYTY_PSSR_STAGE_DIR");
	return dir && *dir ? dir : nullptr;
}
bool StageCaptureWanted(uint64_t id) {
	if (!StageCaptureDir()) return false;
	static const std::vector<uint64_t> ids = [] {
		std::vector<uint64_t> out;
		const char* s = std::getenv("KYTY_PSSR_STAGE_IDS");
		while (s && *s) {
			char* end = nullptr;
			const uint64_t v = std::strtoull(s, &end, 10);
			if (end != s && v != 0) out.push_back(v);
			s = (end && *end) ? end + 1 : nullptr;
		}
		return out;
	}();
	for (uint64_t v: ids) if (v == id) return true;
	return false;
}
uint64_t DiagResetId() {
	static const uint64_t id = [] {
		const char* s = std::getenv("KYTY_PSSR_DIAG_RESET_ID");
		return (s && *s) ? std::strtoull(s, nullptr, 10) : 0ull;
	}();
	return id;
}
void SaveStagePart(uint64_t id, unsigned first, unsigned count) {
	if (!g_stage_buf.cpu || !StageCaptureDir()) return;
	const uint64_t base_off = kStageRegions[first].offset;
	const uint64_t end_off  = kStageRegions[first + count - 1].offset + kStageRegions[first + count - 1].bytes;
	std::vector<uint8_t> data(end_off - base_off);
	{
		std::lock_guard lk(g_stage_sync_mutex);
		g_stage_buf.Sync(true, true);
		std::memcpy(data.data(), g_stage_buf.cpu + base_off, data.size());
		g_stage_buf.Sync(false, true);
	}
	std::thread([data = std::move(data), id, first, count, base_off, dir = std::string(StageCaptureDir())] {
		uint32_t saved = 0;
		for (unsigned i = first; i < first + count; ++i) {
			const auto& r = kStageRegions[i];
			const std::string path = dir + "/" + std::to_string(id) + "-" + kStageNames[i] + ".raw";
			if (FILE* f = std::fopen(path.c_str(), "wb")) {
				const bool ok = std::fwrite(data.data() + (r.offset - base_off), 1, r.bytes, f) == r.bytes;
				if (std::fclose(f) == 0 && ok) saved |= 1u << i;
			}
		}
		LogJson(R"({"event":"pssr_stage_saved","id":%llu,"first":%u,"count":%u,"mask":%u})",
		        static_cast<unsigned long long>(id), first, count, saved);
	}).detach();
}
std::atomic<bool>     g_early_ok {true};
uint64_t              g_early_released = 0, g_early_checked = 0, g_early_suspect = 0, g_early_failed = 0;
std::atomic<bool> g_start_ok {false}; // the helper takes kGoFenceMagic (a note's status bit 1)
uint64_t          g_early_started = 0;
bool EarlyStartOn() {
	static const bool v = [] {
		const char* e = std::getenv("KYTY_HLX_EARLY_START");
		return e != nullptr && e[0] == '1';
	}();
	return v;
}
bool EarlyReleaseWanted() {
	static const bool v = [] {
		const char* e = std::getenv("KYTY_HLX_EARLY_RELEASE");
		return e != nullptr && e[0] == '1';
	}();
	return v;
}
// The helper's lifecycle. A switch between HLX networks restarts it (freed memory is not given back inside it:
// vkd3d pools and the networks keep it), a switch to the title's FSR3 or an HLX failure stops it: it never holds
// two networks, and nothing when HLX is not in use.
pid_t                 g_hlx_pid = 0;
HlxLifetime::Uses<kSlots> g_import_uses; // g_mutex, separate from PSSR output and consumer proof
std::vector<HlxLifetime::Import> g_hlx_imports; // includes a partial import until startup rollback
std::atomic<int>      g_hlx_backend {-1};         // the network the running helper serves (-1: none yet)
std::atomic<bool>     g_hlx_retire {false};       // stop the helper once no HLX frame is in flight
HlxLifetime::Admission AdmissionLocked() {
	return {g_import_uses.Generation(), g_dev.state.load(std::memory_order_acquire) == 2,
	        g_hlx.load() >= 0, g_hlx_healthy.load(), g_hlx_retire.load()};
}
void DropCompositeLocked();
std::atomic<int64_t>  g_hlx_spawn_time {0};       // when SpawnHlxServer started the running helper (time(), 0: not by us)

// HLX FSR 4's running shader set when HelixSR's skip list made it leave out one it tries first (HlxSkip::Note, e.g.
// "tier 1 (skip list)": GTA VI 10.4 instead of 5.0 ms a frame), for the menu's status line. Read from HLX_FSR.log next to
// the DLL once per helper start, right after the layout reply (the context exists then, and the log's line with it);
// a log not yet written for this start (older than the spawn) or without a running tier is looked at again from Status()
// at most every 3 s, kHlxTierTries times in all. Cleared when the helper stops. Never on the frame path.
// (This tree: one helper serves both networks and the PS menu switches them live, so a helper spawned for DLSS arms
// the read the first time Status() sees it serving HLX FSR 4; the spawn-time check still skips an older log.)
constexpr int kHlxTierTries = 10;
std::mutex    g_hlx_tier_mutex;
std::string   g_hlx_tier_note;          // empty: tier 0, no skip list, or not known
int           g_hlx_tier_tries = 0;     // reads left for this helper start
double        g_hlx_tier_next  = 0.0;
bool          g_hlx_tier_armed = false; // reads were started for this helper
// Caller holds g_hlx_tier_mutex.
void HlxTierRead() {
	g_hlx_tier_tries = std::max(g_hlx_tier_tries - 1, 0);
	g_hlx_tier_next  = MonoSec() + 3.0;
	const char* home = std::getenv("KYTY_HLX_HOME");
	if (home == nullptr) {
		g_hlx_tier_tries = 0;
		return;
	}
	const std::string path = std::string(home) + "/dlls/hlx/HLX_FSR.log";
	struct stat       st {};
	if (stat(path.c_str(), &st) != 0 || static_cast<int64_t>(st.st_mtime) < g_hlx_spawn_time.load()) {
		return; // none yet, or a previous load's
	}
	const HlxSkip::LogFacts f = HlxSkip::Parse(HlxSkip::ReadTail(path.c_str()));
	if (f.active_tier < 0) {
		return;
	}
	g_hlx_tier_tries = 0;
	g_hlx_tier_note  = HlxSkip::Note(f);
	std::string set, skipped;
	for (char c: f.active_set.substr(0, 64)) set += (std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '-' || c == '_' || c == '.') ? c : '?';
	for (int t: f.skipped) skipped += (skipped.empty() ? "" : ",") + std::to_string(t);
	LogJson("{\"event\":\"hlx_tier\",\"tier\":%d,\"set\":\"%s\",\"skip_list\":[%s]}", f.active_tier, set.c_str(), skipped.c_str());
}
void HlxTierStart() { // a helper serving HLX FSR 4 is connected
	std::lock_guard lock(g_hlx_tier_mutex);
	g_hlx_tier_note.clear();
	g_hlx_tier_tries = kHlxTierTries;
	g_hlx_tier_armed = true;
	HlxTierRead();
}
void HlxTierStop() {
	std::lock_guard lock(g_hlx_tier_mutex);
	g_hlx_tier_note.clear();
	g_hlx_tier_tries = 0;
	g_hlx_tier_armed = false;
}
std::string HlxTierNote() { // from Status() (the menu) while HLX FSR 4 is chosen, never per frame
	std::lock_guard lock(g_hlx_tier_mutex);
	if (!g_hlx_tier_armed && g_hlx >= 0) { // (a live switch from DLSS on a running helper: its FSR 4 context loads now)
		g_hlx_tier_armed = true;
		g_hlx_tier_tries = kHlxTierTries;
		g_hlx_tier_next  = 0.0;
	}
	if (g_hlx_tier_tries > 0 && MonoSec() >= g_hlx_tier_next) {
		HlxTierRead();
	}
	return g_hlx_tier_note;
}

// KYTY_UPSCALER_FIT=1 (default off; upscaler memory diet, upscaler-memory-diet.md): the six shared textures, and with
// them every server's context (all three size theirs from the layout), take the job's extents instead of
// max(extent, output, 3840x2160): inputs the title's own render target (a dynamic-resolution title moves its viewport
// inside it), the output its output target. Measured, no game (native_fsr3_bench, 2026-12-12): FSR 3.1 (Kyty)
// 706 -> 334 MiB, HLX FSR 4 677 -> 477 MiB for Demon's Souls' 2560x1440 job.
// A later frame larger than the layout keeps the title's own output (as without the switch) and is counted; after
// kFitMisses consecutive ones the server is retired (TeardownHlx frees everything first) and the next invocation sets
// it up again at max(old, needed), rounded up to the 128x72 grid. Grows only, never shrinks; after kFitMaxGrows grows the
// next one takes the layout the switch replaces, so the worst case is today's memory.
bool FitOn() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_UPSCALER_FIT");
		return v != nullptr && v[0] != '\0' && v[0] != '0';
	}();
	return on;
}
constexpr int         kFitMisses = 8, kFitMaxGrows = 2;
std::atomic<uint32_t> g_fit_need_in {0};   // (w << 16) | h: the input capacity a grow asks for (0: none)
std::atomic<uint32_t> g_fit_need_out {0};  // the same for the output
std::atomic<int>      g_fit_misses {0};    // consecutive invocations a too-small layout kept the title's output
std::atomic<int>      g_fit_grows {0};     // grows requested this session
std::atomic<bool>     g_fit_full {false};  // past kFitMaxGrows: the layout without the switch
std::atomic<bool>     g_fit_out_extent {false}; // the output region took the output target's extent (no output setting)
uint32_t FitRound(uint32_t v, uint32_t step) {
	return std::min<uint32_t>(8192, (v + step - 1) / step * step);
}
void FitRaise(std::atomic<uint32_t>& need, uint32_t w, uint32_t h) {
	uint32_t old = need.load();
	for (;;) {
		const uint32_t nw = std::max(old >> 16u, FitRound(w, 128)), nh = std::max(old & 0xffffu, FitRound(h, 72));
		const uint32_t v  = (nw << 16u) | nh;
		if (v == old || need.compare_exchange_weak(old, v)) return;
	}
}
void FitFitted() {
	if (FitOn()) g_fit_misses.store(0, std::memory_order_relaxed);
}
long MemAvailableMiB(); // (below)
void RequestHlxRetirement(); // (below)
// A frame the layout is too small for: `w`x`h` is what the region would need (`output`: the output region).
void FitMisfit(bool output, uint32_t w, uint32_t h, uint32_t have_w, uint32_t have_h) {
	if (!FitOn() || g_fit_full.load() || g_hlx_retire.load()) return;
	FitRaise(output ? g_fit_need_out : g_fit_need_in, w, h);
	if (g_fit_misses.fetch_add(1) + 1 < kFitMisses) return;
	g_fit_misses.store(0);
	const int grows = g_fit_grows.fetch_add(1) + 1;
	if (grows > kFitMaxGrows) g_fit_full.store(true);
	LogJson("{\"event\":\"upscaler_fit_grow\",\"region\":\"%s\",\"need\":[%u,%u],\"had\":[%u,%u],\"grow\":%d,\"full_layout\":%d,"
	        "\"available_mib\":%ld}",
	        output ? "output" : "inputs", w, h, have_w, have_h, grows, g_fit_full.load() ? 1 : 0, MemAvailableMiB());
	// TeardownHlx between frames; the next invocation runs InitDevice with the new needs. Through RequestHlxRetirement:
	// the worker sleeps until notified, and a misfit frame queues it no work that would wake it.
	RequestHlxRetirement();
}

// Maps one of the server's shared textures (a DMA-BUF of RADV's) into this process's GPU VM through
// KFD, far above Kyty's own KFD allocations, and builds its T# from the image descriptor RADV keeps in
// the BO's metadata (ac_surface_compute_umd_metadata: [0] version, [1] vendor/device, [2..9] the
// descriptor with the base address cleared). Refuses anything compressed or not a plain 2D image.
int KfdFd() {
	static const int kfd = open("/dev/kfd", O_RDWR | O_CLOEXEC); // the same KFD process as GemBacking's fd
	return kfd;
}
bool ImportTexture(int fd, uint64_t va, uint64_t size, uint32_t format, uint32_t w, uint32_t h, ShaderTextureResource* out) {
	auto*     gem = Libs::LibKernel::Memory::GetGemBacking();
	const int kfd = KfdFd();
	if (gem == nullptr || kfd < 0) {
		return false;
	}
	drm_prime_handle ph {};
	ph.fd = fd;
	if (ioctl(gem->DrmFd(), DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph) != 0) {
		LogJson("{\"event\":\"error\",\"what\":\"prime import\",\"errno\":%d}", errno);
		return false;
	}
	drm_amdgpu_gem_metadata md {};
	md.handle = ph.handle;
	md.op     = AMDGPU_GEM_METADATA_OP_GET_METADATA;
	const int mr = ioctl(gem->DrmFd(), DRM_IOCTL_AMDGPU_GEM_METADATA, &md);
	drm_gem_close gc {};
	gc.handle = ph.handle;
	ioctl(gem->DrmFd(), DRM_IOCTL_GEM_CLOSE, &gc);
	if (mr != 0 || md.data.data_size_bytes < 40 || (md.data.data[0] != 1 && md.data.data[0] != 2) || (md.data.data[1] & 0xffffu) != 0x13fe) {
		LogJson("{\"event\":\"error\",\"what\":\"radv metadata\",\"bytes\":%u}", md.data.data_size_bytes);
		return false;
	}
	ShaderTextureResource t {};
	std::memcpy(t.fields, &md.data.data[2], 32);
	if (static_cast<uint32_t>(t.Format()) != format || t.Width5() + 1u != w || t.Height5() + 1u != h ||
	    t.Type() != Prospero::ImageType::kColor2D || t.MetaCompress() || t.LastLevel() != 0) {
		LogJson("{\"event\":\"error\",\"what\":\"radv descriptor mismatch\",\"format\":%u,\"size\":[%u,%u],\"compress\":%d}",
		        static_cast<unsigned>(t.Format()), t.Width5() + 1u, t.Height5() + 1u, t.MetaCompress() ? 1 : 0);
		return false;
	}
	kfd_ioctl_import_dmabuf_args a {};
	a.va_addr   = va;
	a.gpu_id    = gem->KfdGpuId();
	a.dmabuf_fd = static_cast<uint32_t>(fd);
	if (ioctl(kfd, AMDKFD_IOC_IMPORT_DMABUF, &a) != 0) {
		LogJson("{\"event\":\"error\",\"what\":\"kfd import dmabuf\",\"errno\":%d}", errno);
		return false;
	}
	uint32_t                         gpu = gem->KfdGpuId();
	kfd_ioctl_map_memory_to_gpu_args m {};
	m.handle               = a.handle;
	m.device_ids_array_ptr = reinterpret_cast<uintptr_t>(&gpu);
	m.n_devices            = 1;
	const int mapped = ioctl(kfd, AMDKFD_IOC_MAP_MEMORY_TO_GPU, &m);
	g_hlx_imports.push_back({a.handle, m.n_success == 1, size});
	if (mapped != 0 || m.n_success != 1) {
		LogJson("{\"event\":\"error\",\"what\":\"kfd map imported\",\"errno\":%d}", errno);
		return false;
	}
	t.fields[0] = static_cast<uint32_t>(va >> 8u);
	t.fields[1] = (t.fields[1] & ~0xffu) | static_cast<uint32_t>((va >> 40u) & 0xffu);
	*out        = t;
	LogJson("{\"event\":\"hlx_texture\",\"va\":\"0x%llx\",\"bytes\":%llu,\"format\":%u,\"size\":[%u,%u],\"tile\":%u,\"words\":[%u,%u,%u,%u,%u,%u,%u,%u]}",
	        static_cast<unsigned long long>(va), static_cast<unsigned long long>(size), format, w, h, static_cast<unsigned>(t.TileMode()),
	        t.fields[0], t.fields[1], t.fields[2], t.fields[3], t.fields[4], t.fields[5], t.fields[6], t.fields[7]);
	return true;
}

// HLX FSR 4 Full (UpscalerKind::HlxFull): the DLL and its hlx_fsr4.ini (DeepReuse) from the HelixSR release's HelixSR
// Scaler folder, in dlls/hlx-full/ (kytyps5-run.sh hlx_full_setup, the beta packaging's HelixSR import). A release or
// import without it: no such DLL, the upscaler is not offered and a request for it falls back to HLX FSR 4. Checked
// once a run (both unpack before the game).
bool HlxFullMissing() {
	static const bool missing = [] {
		const char* home = std::getenv("KYTY_HLX_HOME");
		return home == nullptr || access((std::string(home) + "/dlls/hlx-full/amd_fidelityfx_upscaler_dx12.dll").c_str(), R_OK) != 0;
	}();
	return missing;
}
// The FSR 4 DLL the last spawned helper was given: HLX FSR 4 Full's (1) or HLX FSR 4's (0); -1 none yet. The helper loads
// it once, so a helper given the other one is retired (Decide) while it is connected.
std::atomic<int> g_hlx_spawned_full {-1};

// Starts helper/hlx_server.exe.so under the validated Proton 11.0 runtime (the server checks its Wine version
// itself). Paths: KYTY_HLX_HOME (the experiment directory: helper/, dlls/hlx/, wine-prefix/, cache/) and
// KYTY_HLX_PROTON. The server exits when this process closes the socket.
std::string SpawnHlxServer(UpscalerKind backend) {
	const char* home   = std::getenv("KYTY_HLX_HOME");
	const char* proton = std::getenv("KYTY_HLX_PROTON");
    if (!home || !*home || !proton || !*proton) {
        std::fprintf(stderr, "HLX: runtime paths not configured; retaining game upscaler\n");
        return {};
    }
    const std::string h(home);
    const std::string w = std::string(proton) + "/bin/wine";
	const char*       run  = std::getenv("XDG_RUNTIME_DIR");
	const std::string sock = std::string(run != nullptr ? run : "/tmp") + "/kyty-hlx-" + std::to_string(getpid()) + ".sock";
	// HLX FSR 4 Full: the same helper, wire and FidelityFX calls as HLX FSR 4, its own DLL. The helper looks for a Vulkan
	// DLL next to it (amd_fidelityfx_upscaler_vk.dll; Full ships none) and otherwise runs the D3D12 DLL on vkd3d-proton.
	// KYTY_HLX_VK_DLL (a forced Vulkan FSR 4 DLL) is not passed on then: it would run HLX FSR 4 under Full's name.
	const bool full = backend == UpscalerKind::HlxFull;
	g_hlx_spawned_full.store(full ? 1 : 0);
	std::string       dll  = "Z:" + h + (full ? "/dlls/hlx-full/amd_fidelityfx_upscaler_dx12.dll" : "/dlls/hlx/amd_fidelityfx_upscaler_dx12.dll");
	for (char& c: dll) {
		if (c == '/') c = '\\';
	}
	LogJson("{\"event\":\"hlx_spawn_dll\",\"fsr4_dll\":\"%s\"}", full ? "hlx-full" : "hlx");
	std::vector<std::string> env;
	for (char** e = environ; *e != nullptr; e++) {
		const std::string_view entry = *e;
		if (Loader::GtaPssr::Live() && (entry.starts_with("KYTY_HLX_BACKEND=") || entry.starts_with("KYTYPS5_HLX_BACKEND="))) continue;
		if (full && entry.starts_with("KYTY_HLX_VK_DLL=")) {
			continue;
		}
		if (entry.starts_with("WINE") || entry.starts_with("KYTY_HLX_SOCKET=") ||
		    entry.starts_with("KYTY_UPSCALER=") ||
		    entry.starts_with("ENABLE_GAMESCOPE_WSI=") || entry.starts_with("DISABLE_GAMESCOPE_WSI=") ||
		    entry.starts_with("GAMESCOPE_LIMITER_FILE=") || entry.starts_with("GAMESCOPE_WAYLAND_DISPLAY=") ||
		    entry.starts_with("vk_xwayland_wait_ready=")) {
			continue;
		}
		env.emplace_back(entry);
	}
	// Wine's helper only computes on shared images. Keep its desktop out of the game's WSI layer.
	env.push_back("DISABLE_GAMESCOPE_WSI=1");
	env.push_back("WINEPREFIX=" + h + "/wine-prefix");
	env.push_back("WINEDEBUG=-all");
	// Off: Wine's services and touch keyboard the helper never uses (~40 MB, tools/helper_bench.py). explorer.exe stays:
	// DXGI waits for its desktop.
	env.push_back("WINEDLLOVERRIDES=d3d12,d3d12core,dxgi=n;mscoree,mshtml=;tabtip.exe,winedevice.exe,plugplay.exe,rpcss.exe,svchost.exe=d");
	env.push_back("VKD3D_SHADER_CACHE_PATH=" + h + "/cache/hlx-game/vkd3d");
	env.push_back("MESA_SHADER_CACHE_DIR=" + h + "/cache/hlx-game/mesa");
	env.push_back("KYTY_HLX_SOCKET=" + sock);
	// The launcher environment describes the initial choice, not a later PS-menu
	// switch. The helper uses this value for Vulkan queue selection, backend
	// probing and prewarming before the first wire frame arrives.
	const char* backend_key = backend == UpscalerKind::HlxDlss ? "hlx_dlss_e" : "hlx_fsr4";
	env.emplace_back(std::string("KYTY_UPSCALER=") + backend_key);
	LogJson("{\"event\":\"hlx_spawn_backend\",\"backend\":\"%s\"}", backend_key);
	const bool separate = Loader::GtaPssr::Live();
	if (separate) env.emplace_back(backend == UpscalerKind::Hlx ? "KYTY_HLX_BACKEND=vulkan" : "KYTY_HLX_BACKEND=d3d12");
	std::string exe = h + (separate && backend == UpscalerKind::Hlx ? "/helper-khl2/hlx_server.exe.so" : "/helper/hlx_server.exe.so");
	std::string dlss = "Z:" + h + "/dlls/hlx-dlss/helixsr.dll", ngx = "Z:" + h + "/logs/ngx";
	for (char& c: dlss) {
		if (c == '/') c = '\\';
	}
	for (char& c: ngx) {
		if (c == '/') c = '\\';
	}
	mkdir((h + "/logs/ngx").c_str(), 0755);
	env.push_back("KYTY_HLX_NGX_DIR=" + ngx);
	std::vector<char*> envp;
	for (auto& e: env) envp.push_back(e.data());
	envp.push_back(nullptr);
	// Through /bin/sh, which marks itself (and so Wine, its server and the helper, which inherit it) as the kernel's
	// first choice should memory run out: the helper goes, its ~0.5 GB with it, and the title's FSR3 takes over,
	// instead of the kernel taking something else or evicting GPU buffers under the native rings. (Raising one's own
	// oom_score_adj needs no privilege.)
	std::string sh = "/bin/sh", script = "echo 1000 > /proc/self/oom_score_adj; exec \"$0\" \"$@\"", dash_c = "-c";
	std::vector<char*> argv = {sh.data(), dash_c.data(), script.data(), const_cast<char*>(w.c_str()), exe.data(), dll.data(), dlss.data(), nullptr};
	const std::string log = (Common::QuietPlay() && !UpscalerDiagnosticsWanted())
	                            ? "/dev/null"
	                            : h + "/logs/hlx_server-" + std::to_string(getpid()) + ".log";
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 1, log.c_str(), O_WRONLY | O_CREAT | (separate ? O_APPEND : O_TRUNC), 0644);
	posix_spawn_file_actions_adddup2(&fa, 1, 2);
	pid_t      pid = 0;
	LogJson("{\"event\":\"hlx_startup\",\"phase\":\"spawn\"}");
	g_hlx_spawn_time.store(static_cast<int64_t>(std::time(nullptr))); // (HlxTierRead: HLX_FSR.log of this load only)
	const int  r   = posix_spawn(&pid, sh.c_str(), &fa, nullptr, argv.data(), envp.data());
	posix_spawn_file_actions_destroy(&fa);
	g_hlx_pid = r == 0 ? pid : 0;
	LogJson("{\"event\":\"hlx_spawn\",\"status\":%d,\"pid\":%d,\"socket\":\"%s\",\"log\":\"%s\"}", r, static_cast<int>(pid), sock.c_str(), log.c_str());
	return r == 0 ? sock : std::string();
}

// Prime the fixed-size DLSS feature before importing its images or splitting a guest frame around it.
// The helper accepts frame zero through its existing protocol. The first real frame resets its history.
bool WarmHlxDlss(int socket, const WireLayout& layout) {
	const auto& render = layout.r[0];
	const auto& output = layout.r[5];
	WireFrame   frame {};
	frame.magic        = kFrameMagic;
	frame.reset        = 1;
	frame.rw           = render.w;
	frame.rh           = render.h;
	frame.ow           = output.w;
	frame.oh           = output.h;
	frame.mv_scale[0]  = 1.0f;
	frame.mv_scale[1]  = 1.0f;
	frame.pre_exposure = 1.0f;
	frame.frame_ms     = 1000.0f / 60.0f;
	frame.backend      = 1;
	LogJson("{\"event\":\"hlx_warmup\",\"phase\":\"start\",\"render\":[%u,%u],\"output\":[%u,%u]}", frame.rw, frame.rh, frame.ow,
	        frame.oh);
	ssize_t sent;
	do {
		sent = send(socket, &frame, sizeof(frame), MSG_NOSIGNAL);
	} while (sent < 0 && errno == EINTR);
	WireDone done {};
	ssize_t received = -1;
	if (sent == sizeof(frame)) {
		for (;;) {
			do {
				received = recv(socket, &done, sizeof(done), 0);
			} while (received < 0 && errno == EINTR);
			// KYTY_HLX_EARLY_RELEASE: the helper's "submitted" note comes before the Done; the warm-up only wants the Done.
			if (received != static_cast<ssize_t>(sizeof(WireSubmitted)) || done.magic != kSubmittedMagic) {
				break;
			}
		}
	}
	const bool ok = WireDoneSize(received) && done.magic == kDoneMagic && done.id == frame.id && done.status == 0;
	LogJson("{\"event\":\"hlx_warmup\",\"phase\":\"complete\",\"ok\":%d}", ok ? 1 : 0);
	return ok;
}

bool ConnectHlx(uint64_t total, UpscalerKind backend, bool warm_dlss, uint32_t pssr_flags) {
	g_server_state = 1;
	struct Result {
		bool ok = false;
		~Result() { g_server_state = ok ? 2 : -1; }
	} result;
	std::string spawned;
	const char* path = std::getenv("KYTY_HLX_SOCKET"); // a server started by the launcher
	g_hlx_spawn_time.store(0);                          // (SpawnHlxServer sets it for its own)
	if (path == nullptr) {
		spawned = SpawnHlxServer(backend);
		if (spawned.empty()) {
			return false;
		}
		path = spawned.c_str();
	}
	int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	if (s < 0) return false;
	sockaddr_un addr {};
	addr.sun_family = AF_UNIX;
	std::strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
	bool ok = false;
	for (int i = 0, limit = Loader::GtaPssr::Live() ? 150 : 400; i < limit && !ok; i++) { // the server may still be starting (Wine, vkd3d, HLX context)
		ok = connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
		if (!ok) std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	if (!ok) {
		close(s);
		return false;
	}
	timeval startup_timeout {Loader::GtaPssr::Live() ? 20 : 40, 0}; // layout and initial network creation can build cold pipelines
	if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &startup_timeout, sizeof(startup_timeout)) != 0) {
		close(s);
		return false;
	}
	WireLayout l {};
	const bool exposure = pssr_flags && g_dev.region[kExposure].bytes;
	l.magic = exposure ? HlxWire::kSeven : HlxWire::kSix;
	l.count = exposure ? 7 : 6;
	l.total = total;
	// HDR, depth inverted, infinite far, dynamic resolution. No auto exposure: the title's FSR3 reads its default exposure
	// (FidelityFX's 1x1 R32G32 "DefaultExposure", 0 = exposure 1; its accumulate binding, handle 18, held 0 through two minutes
	// of play, logs/yotei-off-C2WzrB) with the title's own pre-exposure; auto exposure would bind the per-frame FRAME_INFO.
	// (HDR, inverted and infinite depth are not verified from the title's context flags.)
	l.flags = 0x1u | 0x8u | 0x10u | 0x40u;
	if (Prof().taa && Prof().taa_hlx_flags != 0) l.flags = Prof().taa_hlx_flags; // (the TAA title's depth / HDR conventions)
	CalibratedHlxFlags(&l.flags); // (a calibrated static TAA: its measured depth convention)
	g_layout_hdr.store(CompositeHdr()?1:0);
	if (StrictTemporal() && CompositeLdr() && CompositeRouteWanted()) {
		const bool fsr = backend == UpscalerKind::Hlx || backend == UpscalerKind::HlxFull;
		l.flags = Temporal::DisplayFlags(l.flags, fsr, true);
	} else if (CompositeLdr() && CompositeRouteWanted()) {
		l.flags &= ~(0x1u | 0x20u);
		if (ColorTransferSrgbWanted() && backend == UpscalerKind::Hlx) l.flags |= 0x100u;
	}
	if (const char* f = std::getenv("KYTY_NATIVE_UPSCALER_HLX_FLAGS")) l.flags = static_cast<uint32_t>(std::strtoul(f, nullptr, 0));
	if (pssr_flags) l.flags = pssr_flags;
	g_layout_flags.store(l.flags, std::memory_order_release);
	// An older helper ignores these and sends no note.
	// Stage-5 composite routes never early-release (Wait for Done + staging copy), so only request
	// Submitted notices there when EarlyStart needs the one-time ready handshake.
	const bool early_release_usable = EarlyReleaseWanted() && !(CompositeRouteWanted() && Prof().taa_composite_table);
	l.pad = pssr_flags ? 0u : (early_release_usable || EarlyStartOn() ? kLayoutWantSubmitted : 0u) | (EarlyStartOn() ? kLayoutEarlyStart : 0u);
	for (unsigned k = 0; k < l.count; k++) {
		const auto& r = g_dev.region[kHlxOrder[k]];
		(k == 6 ? l.exposure : l.r[k]) = {r.offset, r.w, r.h, r.pitch, r.format, r.bpp, 0};
	}
	if (!l.Valid(l.Bytes()) || (exposure && (backend != UpscalerKind::Hlx || warm_dlss))) {
		close(s);
		return false;
	}
	LogJson("{\"event\":\"hlx_startup\",\"phase\":\"send_layout\"}");
	if (send(s, &l, l.Bytes(), MSG_NOSIGNAL) != static_cast<ssize_t>(l.Bytes())) {
		close(s);
		return false;
	}
	WireLayoutReply rep {};
	alignas(cmsghdr) char ctl[CMSG_SPACE(sizeof(int) * 7)] {};
	iovec           io {&rep, sizeof(rep)};
	msghdr          m {};
	m.msg_iov        = &io;
	m.msg_iovlen     = 1;
	m.msg_control    = ctl;
	m.msg_controllen = sizeof(ctl);
	int  fds[7]      = {-1, -1, -1, -1, -1, -1, -1};
	bool got         = false;
	ssize_t received;
	do {
		received = recvmsg(s, &m, MSG_CMSG_CLOEXEC);
	} while (received < 0 && errno == EINTR);
	got = received >= 0 && TakeHlxDescriptors(m, fds, l.count) && received == static_cast<ssize_t>(l.ReplyBytes()) &&
	      rep.magic == l.magic && rep.status == 0;
	LogJson("{\"event\":\"hlx_startup\",\"phase\":\"layout_reply\",\"ok\":%d}", got ? 1 : 0);
	if (got && warm_dlss) {
		got = WarmHlxDlss(s, l);
	}
	for (unsigned k = 0; k < l.count && got; k++) {
		const unsigned i = kHlxOrder[k];
		const auto&    r = g_dev.region[i];
		LogJson("{\"event\":\"hlx_startup\",\"phase\":\"import_texture\",\"index\":%u}", k);
		got = (!exposure || (rep.size[k] > 0 && rep.size[k] <= 0x10000000ull)) && ImportTexture(fds[k], 0x640000000000ull + k * 0x10000000ull, rep.size[k], r.format, r.w, r.h, &g_dev.hlx[i]);
	}
	if (g_hlx_out_fd >= 0) {
		close(g_hlx_out_fd);
		g_hlx_out_fd = -1;
	}
	if (got && EarlyReleaseWanted() && fds[5] >= 0) { // kHlxOrder[5] = kOutput
		g_hlx_out_fd = fcntl(fds[5], F_DUPFD_CLOEXEC, 3);
	}
	for (int fd: fds) {
		if (fd >= 0) close(fd); // KFD holds its own reference
	}
	if (!got) {
		// Keep the socket for peer confirmation on partial import rollback.
		g_hlx = s;
		return false;
	}
	timeval tv {0, 500000}; // a frame the server cannot finish in 0.5 s keeps the title's FSR3 output
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	g_hlx = s;
	if (warm_dlss) {
		g_hlx_reset.store(true);
	}
	LogJson("{\"event\":\"hlx_startup\",\"phase\":\"textures_imported\"}");
	LogJson("{\"event\":\"hlx_connected\",\"flags\":\"0x%x\",\"protocol\":\"%s\",\"backend\":\"%s\",\"exposure\":%d}",
	        l.flags, exposure ? "khl2" : "khl1",
	        backend == UpscalerKind::HlxDlss ? "hlx_dlss_e" : backend == UpscalerKind::HlxFull ? "hlx_fsr4_full" : "hlx_fsr4",
	        exposure ? 1 : 0);
	if (backend == UpscalerKind::Hlx) {
		HlxTierStart(); // (HLX FSR 4 only: DLSS has no tiers; a DLSS helper switched live to FSR 4 arms in HlxTierNote)
	}
	result.ok = true;
	return true;
}

// The control buffer (shader code, descriptor tables, flags): once, for the upscaler and frame generation.
bool EnsureControl() {
	static std::mutex m;
	std::lock_guard   lock(m);
	if (g_dev.control.cpu != nullptr) {
		return true;
	}
	KfdBuffer control;
	if (!control.Create(kControlSize + ((PssrExposure() || PssrSamples() || PssrVerify() || PssrTonemapBridgeWanted()) ? kSlots * kSampleStride : 0), true)) {
		LogJson("{\"event\":\"error\",\"what\":\"control buffer\"}");
		return false;
	}
	std::memset(control.cpu, 0, control.size);
	// Astro's composite is UI.rgb + scene.rgb * UI.a. A UI-free texel has alpha 1, not 0.
	if (Prof().taa_hl_replay) {
		auto* rgba = reinterpret_cast<uint16_t*>(control.cpu + kTransparentUi);
		for (unsigned i = 0; i < 32u * 32u; ++i) rgba[4u * i + 3u] = 0x3c00; // FP16 1.0
	}
	std::memcpy(control.cpu + kCodePssrEdge, k_upscaler_pssr_edge, sizeof(k_upscaler_pssr_edge));
	std::memcpy(control.cpu + kCodePssrPack, k_upscaler_pssr_pack, sizeof(k_upscaler_pssr_pack));
	std::memcpy(control.cpu + kCodePssrTmUnpackA0, k_upscaler_pssr_tm_unpack_a0, sizeof(k_upscaler_pssr_tm_unpack_a0));
	std::memcpy(control.cpu + kCodePack, k_upscaler_pack, sizeof(k_upscaler_pack));
	std::memcpy(control.cpu + kCodeUnpack, k_upscaler_unpack, sizeof(k_upscaler_unpack));
	std::memcpy(control.cpu + kCodePackRg, k_upscaler_pack_rg16f, sizeof(k_upscaler_pack_rg16f));
	std::memcpy(control.cpu + kCodeUnpackA0, k_upscaler_unpack_rgb0, sizeof(k_upscaler_unpack_rgb0));
	std::memcpy(control.cpu + kCodeCopy4, k_upscaler_copy4, sizeof(k_upscaler_copy4));
	std::memcpy(control.cpu + kCodeCopy2, k_upscaler_copy2, sizeof(k_upscaler_copy2));
	std::memcpy(control.cpu + kCodeCopy1, k_upscaler_copy1, sizeof(k_upscaler_copy1));
	std::memcpy(control.cpu + kCodeCopy4A0, k_upscaler_copy4_a0, sizeof(k_upscaler_copy4_a0));
	static_assert(sizeof(k_upscaler_copy4_a1) <= 0x100);
	std::memcpy(control.cpu + kCodeCopy4A1, k_upscaler_copy4_a1, sizeof(k_upscaler_copy4_a1));
	static_assert(sizeof(k_upscaler_copy1_rz) <= 0x100 && kCodeCopy1Rz + 0x100 <= kTransparentUi);
	std::memcpy(control.cpu + kCodeCopy1Rz, k_upscaler_copy1_rz, sizeof(k_upscaler_copy1_rz));
	static_assert(sizeof(k_upscaler_despeckle4) <= 0x400 && kCodeDespeckle4 + 0x400 <= kTransparentUi);
	std::memcpy(control.cpu + kCodeDespeckle4, k_upscaler_despeckle4, sizeof(k_upscaler_despeckle4));
	static_assert(kCompositeWideTables + kSlots * kCompositeWideBytes <= kCodeDespeckle4G);
	static_assert(kCodeDespeckle4G + sizeof(k_upscaler_despeckle4g) <= kCodeGlintTaa);
	static_assert(kCodeGlintTaa + sizeof(k_upscaler_despeckle4gs) <= kControlSize);
	std::memcpy(control.cpu + kCodeDespeckle4G, k_upscaler_despeckle4g, sizeof(k_upscaler_despeckle4g));
	std::memcpy(control.cpu + kCodeGlintTaa, k_upscaler_despeckle4gs, sizeof(k_upscaler_despeckle4gs));
	static_assert(sizeof(k_upscaler_fg_guides) <= 0x800);
	std::memcpy(control.cpu + kCodeHlxFgGuides, k_upscaler_hlx_fg_guides, sizeof(k_upscaler_hlx_fg_guides));
	std::memcpy(control.cpu + kCodeFgGuides, k_upscaler_fg_guides, sizeof(k_upscaler_fg_guides));
	static_assert(sizeof(k_upscaler_scale4_a0) <= 0x1000 && kCodeScale4A0 + 0x1000 <= kControlSize);
	std::memcpy(control.cpu + kCodeScale4A0, k_upscaler_scale4_a0, sizeof(k_upscaler_scale4_a0));
	static_assert(sizeof(k_upscaler_clear1) <= 0x100 && kCodeClear1 + 0x100 <= kControlSize);
	std::memcpy(control.cpu + kCodeClear1, k_upscaler_clear1, sizeof(k_upscaler_clear1));
	static_assert(sizeof(k_upscaler_copy4_scale) <= 0x100 && kCodeCopy4Scale + 0x100 <= kControlSize);
	std::memcpy(control.cpu + kCodeCopy4Scale, k_upscaler_copy4_scale, sizeof(k_upscaler_copy4_scale));
	static_assert(sizeof(k_upscaler_fg_hudless) <= 0x400 && kCodeFgHudless + 0x400 <= kTransparentUi);
	static_assert(kHudlessTables + kFgSets * 128u <= kCompositeTables);
	std::memcpy(control.cpu + kCodeFgHudless, k_upscaler_fg_hudless, sizeof(k_upscaler_fg_hudless));
	static_assert(sizeof(k_upscaler_cal_luma) <= 0x200 && kCodeCalLuma + 0x200 <= kCalTables && kCalTables + 0x300 <= kControlSize);
	std::memcpy(control.cpu + kCodeCalLuma, k_upscaler_cal_luma, sizeof(k_upscaler_cal_luma));
	__builtin_ia32_sfence();
	g_dev.control = control; // (readers test control.cpu, written last below)
	return true;
}

bool GameHistoryMaskWanted();
bool InitDevice(const Snapshot& s) {
	if (g_dev.ok) {
		return true;
	}
	if (!EnsureControl()) {
		return false;
	}
	// Staging capacity: formats from the first verified invocation's descriptors; extents at least the
	// output size, because dynamic resolution resizes the render-size views (Codex saw 3328x1872..3840x2160).
	const uint32_t out_w = s.Field<uint32_t>(0x700), out_h = s.Field<uint32_t>(0x704);
	// A preset fixes the render size (4K output): render-size inputs need only that, ~110 MB less than 4K at
	// Performance. RAM is this machine's tightest resource (Yotei leaves ~1 GB of 16 GB). The title's own
	// dynamic resolution renders up to the output size.
	const auto level = LevelSize(g_level.load());
	const bool fixed = level.first != 0 && ((out_w == 3840 && out_h == 2160) || Prof().taa_startup_presets);
	// HLX's output at the chosen output resolution (a fixed preset only: the title's own dynamic resolution renders
	// up to 4K): its network and its output texture at that size, scaled into the title's 4K output (scale4_a0).
	const auto target = TargetSize();
	uint64_t   at     = 0;
	// KYTY_UPSCALER_FIT: job-sized extents (FitOn); at_full is what the layout without the switch would take (the log).
	const bool     fit      = FitOn() && GetMode() == Mode::Hlx && !g_fit_full.load();
	const uint32_t need_in  = g_fit_need_in.load(), need_out = g_fit_need_out.load();
	uint64_t       at_full  = 0;
	auto           fit_size = [](auto& r, uint32_t w, uint32_t h, uint32_t need) {
		r.w = std::max<uint32_t>(w, need >> 16u);
		r.h = std::max<uint32_t>(h, need & 0xffffu);
	};
	auto full_bytes = [&](uint32_t w, uint32_t h, uint32_t bpp) {
		const uint32_t pitch = ((w * bpp + 255u) & ~255u) / bpp;
		at_full              = (at_full + static_cast<uint64_t>(pitch) * h * bpp + 0xffffu) & ~0xffffull;
	};
	g_fit_out_extent.store(false); // (set below only when this layout's output took the target's extent)
	for (unsigned i = 0; i < kResCount; i++) {
		// A TAA or PSSR title supplies no reactive / composition masks: HLX gets its own 1x1 cleared masks.
		const bool mask = GetMode() == Mode::Hlx && (Prof().taa || s.stage == kPssrStage) && (i == kReactive || i == kComposition) && !s.res[i].present;
		if (i == kExposure || (!mask && (!s.res[i].present || (s.stage != kPssrStage && !Plain2D(s.res[i].t)))) ||
		    (GetMode() == Mode::Hlx && (i == kDilatedMotion || i == kDilatedDepth))) {
			continue;
		}
		auto& r  = g_dev.region[i];
		if (mask) {
			if (i == kReactive && s.stage != kPssrStage && GameHistoryMaskWanted()) {
				r.w = std::max<uint32_t>({s.res[kColor].t.Width5() + 1u, std::min<uint32_t>(out_w, 8192), 3840u});
				r.h = std::max<uint32_t>({s.res[kColor].t.Height5() + 1u, std::min<uint32_t>(out_h, 8192), 2160u});
				if (fixed) {
					r.w = level.first;
					r.h = level.second;
				}
			} else {
				r.w = 1;
				r.h = 1;
			}
			full_bytes(r.w, r.h, 1);
			// (a 1x1 mask means "no mask" to the helper: only a colour-sized one takes the colour's extent)
			if (fit && !fixed && r.w > 1) fit_size(r, s.res[kColor].t.Width5() + 1u, s.res[kColor].t.Height5() + 1u, need_in);
			r.format = 1; // 8_UNORM
			r.bpp    = 1;
			r.pitch  = ((r.w * r.bpp + 255u) & ~255u) / r.bpp;
			r.offset = at;
			r.bytes  = static_cast<uint64_t>(r.pitch) * r.h * r.bpp;
			at       = (at + r.bytes + 0xffffu) & ~0xffffull;
			continue;
		}
		r.w      = std::max<uint32_t>(s.res[i].t.Width5() + 1u, std::min<uint32_t>(out_w, 8192));
		r.h      = std::max<uint32_t>(s.res[i].t.Height5() + 1u, std::min<uint32_t>(out_h, 8192));
		if (Prof().taa) { // a TAA title changes its frame size (Demon's Souls: 2560x1440 in its intro, then 3840x2160)
			r.w = std::max<uint32_t>(r.w, 3840);
			r.h = std::max<uint32_t>(r.h, 2160);
		}
		const uint32_t base_w = r.w, base_h = r.h; // (before a preset or the output setting sizes it)
		if (s.stage == kPssrStage) {
			if (i == kOutput) {
				r.w = out_w;
				r.h = out_h;
			} else if (Loader::GtaPssr::Enabled() && !Loader::GtaPssr::IsGta()) {
				// Non-GTA BasePssr titles (Ghost of Yotei, Marvel's Wolverine) use dynamic resolution:
				// when a fixed render preset is locked, size HLX input regions to the active preset extent
				// (saves 21-55 MiB GTT on 16 GiB BC-250); under dynamic resolution, size to the allocated RT extent.
				const uint32_t rw = s.Field<uint32_t>(0x6f8), rh = s.Field<uint32_t>(0x6fc);
				if (Prof().drs && g_level.load() >= 0) {
					r.w = std::min(out_w, rw);
					r.h = std::min(out_h, rh);
				} else {
					r.w = std::min(out_w, std::max(rw, s.res[kColor].t.Width5() + 1u));
					r.h = std::min(out_h, std::max(rh, s.res[kColor].t.Height5() + 1u));
					// Marvel's Wolverine's own resolution goes up to 3328x1872 at 4K: that size at once, not a helper
					// restart at each step on the way (the same memory in the end). A render preset keeps to its own size.
					static const bool wolverine = [] {
						std::string id;
						const char* plan = std::getenv("KYTY_RENDER_PRESET_PATCH");
						return (plan == nullptr || plan[0] == 0) && g_level.load() < 0 && Loader::SystemContentParamSfoGetString("TITLE_ID", &id) && id == "PPSA03671";
					}();
					if (wolverine && out_w == 3840 && out_h == 2160) {
						r.w = std::max(r.w, 3328u);
						r.h = std::max(r.h, 1872u);
					}
				}
			} else {
				r.w = s.Field<uint32_t>(0x6f8);
				r.h = s.Field<uint32_t>(0x6fc);
			}
		}
		if (fixed && i != kOutput && s.stage != kPssrStage) {
			r.w = level.first;
			r.h = level.second;
		}
		if (s.stage != kPssrStage && fixed && i == kOutput && GetMode() == Mode::Hlx && target.first != 0 && target.first < r.w) {
			r.w = target.first;
			r.h = target.second;
		}
		r.format = static_cast<uint32_t>(s.res[i].t.Format());
		if (s.stage == kPssrStage) {
			// The copy shaders perform the format conversion. Never rewrite a
			// title T# to masquerade as an imported image.
			r.format = i == kDepth ? 22u : i == kMotion ? 29u : 71u;
		}
		// Astro stores motion.xy in RGBA16F. The helper needs those two channels only; image_load/store converts
		// through their real descriptors, avoiding a redundant 32 MiB at maximum resolution.
		if (Prof().taa_raster && i == kMotion && r.format == 71u) r.format = 29u;
		r.bpp    = BytesPerElement(r.format);
		full_bytes(r.w, r.h, r.bpp);
		// A final-composite route (GTA VI, etc.) reconstructs at TargetSize(), not the intermediate
		// TAA descriptor's render-sized extent. This is also true when TargetSize() equals base_w/base_h
		// (the default 4K output); comparing extents alone cannot detect an explicit reconstruction target.
		const bool composite_output = i == kOutput && Prof().taa_startup_presets && Prof().taa_composite_hash != 0 &&
		                              level.first != 0 && target.first != 0 && target.second != 0;
		if (s.stage != kPssrStage && composite_output && GetMode() == Mode::Hlx) {
			r.w = target.first;
			r.h = target.second;
		}
		// FIT may shrink a genuine title output extent, never a final-composite reconstruction target.
		if (s.stage != kPssrStage && fit && !composite_output && (r.w == base_w && r.h == base_h) && !(fixed && i != kOutput)) {
			fit_size(r, s.res[i].t.Width5() + 1u, s.res[i].t.Height5() + 1u, i == kOutput ? need_out : need_in);
			if (i == kOutput) g_fit_out_extent.store(true);
		}
		r.pitch  = ((r.w * r.bpp + 255u) & ~255u) / r.bpp;
		r.offset = at;
		r.bytes  = static_cast<uint64_t>(r.pitch) * r.h * r.bpp;
		at       = (at + r.bytes + 0xffffu) & ~0xffffull;
	}
	if (s.stage == kPssrStage && s.res[kExposure].present) {
		// Always append the R32F scalar region after the existing six.
		g_dev.region[kExposure] = {at, 256, 1, 1, 4, 64, 22};
		at += 65536;
		at_full += 65536;
	}
	if (fit) {
		LogJson("{\"event\":\"upscaler_fit\",\"bytes\":%llu,\"bytes_without\":%llu,\"saved_mib\":%.1f,\"color\":[%u,%u],\"output\":[%u,%u],"
		        "\"output_from_extent\":%d,\"grows\":%d}",
		        static_cast<unsigned long long>(at), static_cast<unsigned long long>(at_full),
		        (static_cast<double>(at_full) - static_cast<double>(at)) / 1048576.0, g_dev.region[kColor].w, g_dev.region[kColor].h,
		        g_dev.region[kOutput].w, g_dev.region[kOutput].h, g_fit_out_extent.load() ? 1 : 0, g_fit_grows.load());
	}
	if (GetMode() == Mode::Off) {
		at = 0; // frame generation alone: its guide buffer is its own (FgInit)
	} else if (GetMode() == Mode::Hlx) {
		const auto backend = static_cast<UpscalerKind>(g_upscaler.load());
		const bool warm_dlss = s.stage != kPssrStage && fixed && Prof().taa_startup_presets && backend == UpscalerKind::HlxDlss;
		// Reclaim any idle, wholly-free AMM blocks before spawning the external helper (~550 MiB GTT).
		Libs::LibKernel::Memory::DemoteUnusedAutomaticBlocks(true);
		if (CropDirectory() && StrictTemporal() && !s.pssr_flags && !g_crops.cpu && !g_crops.Create(kCropBytes, false)) {
			LogJson(R"({"event":"temporal_crop","error":"allocation"})");
		}
		if (StageCaptureDir() && s.pssr_flags && !g_stage_buf.cpu && !g_stage_buf.Create(kStageBufBytes, false)) {
			LogJson(R"({"event":"pssr_stage_error","what":"allocation"})");
		}
		if (at == 0 || !ConnectHlx(at, backend, warm_dlss, s.pssr_flags)) {
			LogJson("{\"event\":\"error\",\"what\":\"hlx server\",\"bytes\":%llu}", static_cast<unsigned long long>(at));
			return false;
		}
	} else if (at == 0 || !g_dev.staging.Create(at, false)) {
		LogJson("{\"event\":\"error\",\"what\":\"staging buffer\",\"bytes\":%llu}", static_cast<unsigned long long>(at));
		return false;
	} else if (std::getenv("KYTY_NATIVE_UPSCALER_STAGING_FILL") != nullptr) {
		// (diagnostic) a recognisable pattern: a dump still showing it means no pack dispatch wrote there
		g_dev.staging.Sync(true, false);
		std::memset(g_dev.staging.cpu, 0xAB, at);
		g_dev.staging.Sync(false, false);
	}
	g_dev.staging_need = at;
	g_dev.ok           = true;
	LogJson("{\"event\":\"device\",\"mode\":\"%s\",\"control_va\":\"0x%llx\",\"staging_va\":\"0x%llx\",\"staging_bytes\":%llu}",
	        ModeName(GetMode()), static_cast<unsigned long long>(g_dev.control.va), static_cast<unsigned long long>(g_dev.staging.va),
	        static_cast<unsigned long long>(at));
	return true;
}

uint32_t Pkt3(uint32_t op, uint32_t body_dw, bool compute) {
	return (3u << 30u) | (((body_dw - 1u) & 0x3fffu) << 16u) | ((op & 0xffu) << 8u) | (compute ? 2u : 0u);
}
void SetSh(std::vector<uint32_t>& ib, uint32_t off, std::initializer_list<uint32_t> v) {
	ib.push_back(Pkt3(0x76, 1u + static_cast<uint32_t>(v.size()), true));
	ib.push_back(off);
	ib.insert(ib.end(), v.begin(), v.end());
}

// One 8x8-tile dispatch of `code` over `r`, table at `table_off` in the control buffer.
void EmitDispatch(std::vector<uint32_t>& ib, uint64_t code_off, uint64_t table_off, const Region& r, uint32_t w, uint32_t h,
                  bool compute_ring, uint32_t vgprs = 8, uint32_t lds_blocks = 0) {
	const uint64_t code  = g_dev.control.va + code_off;
	const uint64_t table = code_off == kCodePssrEdge ? table_off : g_dev.control.va + table_off;
	const uint32_t rsrc1 = ((vgprs / 4u) - 1u) | (0xc0u << 12u) | (1u << 21u) | (1u << 30u); // VGPRs (wave64), denorms, DX10_CLAMP, MEM_ORDERED
	const uint32_t rsrc2 = (5u << 1u) | (1u << 7u) | (1u << 8u) | ((lds_blocks & 0x1ffu) << 15u); // 5 user SGPRs, TGID_X/Y, LDS (128-dw blocks)
	SetSh(ib, 0x20Cu, {static_cast<uint32_t>(code >> 8u), static_cast<uint32_t>(code >> 40u)});
	SetSh(ib, 0x212u, {rsrc1, rsrc2});
	SetSh(ib, 0x228u, {0u});
	SetSh(ib, 0x204u, {0u, 0u, 0u, 64u, 1u, 1u}); // START_X/Y/Z, NUM_THREAD_X/Y/Z
	SetSh(ib, 0x240u, {static_cast<uint32_t>(table), static_cast<uint32_t>(table >> 32u), w, h, r.pitch});
	ib.push_back(Pkt3(0x15, 4, compute_ring)); // DISPATCH_DIRECT
	ib.push_back((w + 7u) / 8u);
	ib.push_back((h + 7u) / 8u);
	ib.push_back(1u);
	ib.push_back(1u | (1u << 2u) | (1u << 6u)); // COMPUTE_SHADER_EN | FORCE_START_AT_0 | ORDER_MODE (wave64)
}

// Table: the game's T# (8 dwords, unchanged) and a typed V# over the staging region.
void WriteTableAt(uint64_t table_off, const ShaderTextureResource& t, const Region& r, uint64_t base) {
	uint32_t w[16] {};
	std::memcpy(w, t.fields, 32);
	w[8]  = static_cast<uint32_t>(base);
	w[9]  = static_cast<uint32_t>(base >> 32u) & 0xffffu;
	w[9] |= (r.bpp & 0x3fffu) << 16u;                       // STRIDE
	w[10] = r.pitch * r.h;                                  // NUM_RECORDS (elements)
	w[11] = 4u | (5u << 3u) | (6u << 6u) | (7u << 9u) |     // DST_SEL XYZW
	        ((r.format & 0x7fu) << 12u) | (1u << 24u);      // FORMAT, RESOURCE_LEVEL; OOB_SELECT 0 (structured)
	auto* dst = reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + table_off);
	for (unsigned i = 0; i < 16; i++) {
		dst[i] = w[i];
	}
}
void WriteTable(uint64_t table_off, const ShaderTextureResource& t, const Region& r) {
	WriteTableAt(table_off, t, r, g_dev.staging.va + r.offset);
}

// Table for the copy shaders: source T# at +0, destination T# at +32.
void WriteCopyTable(uint64_t table_off, const ShaderTextureResource& src, const ShaderTextureResource& dst) {
	auto* p = reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + table_off);
	for (unsigned i = 0; i < 8; i++) {
		p[i]     = src.fields[i];
		p[8 + i] = dst.fields[i];
	}
}
// Table for pssr_pack (128 B = two 64-byte slots): +0 src, +32 dst, +64 depth, +96 exposure.
void WritePssrPackTable(uint64_t table_off, const ShaderTextureResource& src, const ShaderTextureResource& dst,
                        const ShaderTextureResource& depth, const ShaderTextureResource& exp_t) {
	auto* p = reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + table_off);
	for (unsigned i = 0; i < 8; i++) {
		p[i]      = src.fields[i];
		p[8 + i]  = dst.fields[i];
		p[16 + i] = depth.fields[i];
		p[24 + i] = exp_t.fields[i];
	}
}
// Table for pssr_tm_unpack_a0 (96 B = two 64-byte slots): +0 src, +32 dst, +64 exposure.
void WritePssrTmUnpackTable(uint64_t table_off, const ShaderTextureResource& src, const ShaderTextureResource& dst,
                            const ShaderTextureResource& exp_t) {
	auto* p = reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + table_off);
	for (unsigned i = 0; i < 8; i++) {
		p[i]      = src.fields[i];
		p[8 + i]  = dst.fields[i];
		p[16 + i] = exp_t.fields[i];
	}
}
// Table for scale4_a0 (two 64-byte entries): source T#, destination T#, a bilinear clamp-to-edge S#, the scale.
// The source region is the top-left sw x sh of the source image (its T# size, e.g. a render-size frame in a 4K
// target); the destination is its top-left dw x dh.
void WriteScaleTable(uint64_t table_off, const ShaderTextureResource& src, uint32_t sw, uint32_t sh, const ShaderTextureResource& dst,
                     uint32_t dw, uint32_t dh) {
	const uint32_t tw = src.Width5() + 1u, th = src.Height5() + 1u;
	auto* p = reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + table_off);
	for (unsigned i = 0; i < 8; i++) {
		p[i]     = src.fields[i];
		p[8 + i] = dst.fields[i];
	}
	const auto clamp  = static_cast<uint32_t>(Prospero::SamplerClampMode::kClampLastTexel);
	const auto linear = static_cast<uint32_t>(Prospero::SamplerFilter::kBilinear);
	p[16] = clamp | (clamp << 3u) | (clamp << 6u); // CLAMP_X/Y/Z; normalized coordinates, no aniso
	p[17] = 0u;                                    // MIN_LOD = MAX_LOD = 0
	p[18] = (linear << 20u) | (linear << 22u);     // XY_MAG/MIN_FILTER bilinear, MIP_FILTER none
	p[19] = 0u;
	const float f[4] = {static_cast<float>(sw) / static_cast<float>(dw), static_cast<float>(sh) / static_cast<float>(dh),
	                    1.0f / static_cast<float>(tw), 1.0f / static_cast<float>(th)};
	for (unsigned i = 0; i < 4; i++) {
		uint32_t u;
		std::memcpy(&u, &f[i], 4);
		p[20 + i] = u;
	}
	p[24] = sw - 1u;
	p[25] = sh - 1u;
}
uint64_t CopyCode(uint32_t format) {
	// (by channels: the texture unit converts each side's encoding; 11_11_10 holds three)
	return format == 71 || format == 36 ? kCodeCopy4 : format == 29 ? kCodeCopy2 : kCodeCopy1;
}

// ---- Diagnostics: bounded CPU dumps of what pack produced -----------------------------------------
float Half(uint16_t h) {
	uint32_t s = (h & 0x8000u) << 16u, e = (h >> 10u) & 0x1fu, m = h & 0x3ffu, x;
	if (e == 0) {
		float f = std::ldexp(static_cast<float>(m), -24);
		return s ? -f : f;
	}
	x = e == 31 ? (s | 0x7f800000u | (m << 13u)) : (s | ((e - 15u + 127u) << 23u) | (m << 13u));
	float f;
	std::memcpy(&f, &x, 4);
	return f;
}
void Dump(const Snapshot& s, unsigned which) {
	const uint64_t id  = s.id;
	const char*    dir = std::getenv("KYTY_NATIVE_UPSCALER_DUMP_DIR");
	Region         r   = g_dev.region[which];
	r.w                = s.dims[which][0];
	r.h                = s.dims[which][1];
	if (r.bytes == 0 || r.w == 0 || r.h == 0) {
		return;
	}
	// Copied out first (tens of ms), then analysed on a thread of its own: the GPU waits on this boundary's gate
	// until the Worker releases it, and statistics plus a PFM over 4K images take seconds (Demon's Souls stopped on
	// the watchdog while a dump held its gate).
	g_dev.staging.Sync(true, true);
	auto copy = std::make_shared<std::vector<uint8_t>>(g_dev.staging.cpu + r.offset,
	                                                   g_dev.staging.cpu + r.offset + static_cast<uint64_t>(r.pitch) * r.h * r.bpp);
	g_dev.staging.Sync(false, true);
	std::thread([copy, r, id, which, dir_s = std::string(dir != nullptr ? dir : "")] {
	const char*    dir  = dir_s.empty() ? nullptr : dir_s.c_str();
	const uint8_t* base = copy->data();
	// Statistics over every pixel (CPU, diagnostic only).
	double         sum[4] {}, mn[4], mx[4];
	uint64_t       nonzero = 0, finite = 0;
	const unsigned comps   = r.format == 71 ? 4 : r.format == 29 ? 2 : 1;
	for (unsigned c = 0; c < 4; c++) {
		mn[c] = 1e30;
		mx[c] = -1e30;
	}
	auto value = [&](uint32_t x, uint32_t y, unsigned c) -> float {
		const uint8_t* px = base + (static_cast<uint64_t>(y) * r.pitch + x) * r.bpp;
		switch (r.format) {
			case 1: return px[0] / 255.0f;
			case 22: { float f; std::memcpy(&f, px, 4); return f; }
			default: { uint16_t h; std::memcpy(&h, px + 2 * c, 2); return Half(h); }
		}
	};
	for (uint32_t y = 0; y < r.h; y++) {
		for (uint32_t x = 0; x < r.w; x++) {
			bool any = false, fin = true;
			for (unsigned c = 0; c < comps; c++) {
				const float v = value(x, y, c);
				if (!std::isfinite(v)) { fin = false; continue; }
				sum[c] += v; mn[c] = std::min<double>(mn[c], v); mx[c] = std::max<double>(mx[c], v);
				any = any || v != 0.0f;
			}
			nonzero += any; finite += fin;
		}
	}
	const double n = static_cast<double>(r.w) * r.h;
	LogJson("{\"event\":\"pack_stats\",\"invocation\":%llu,\"name\":\"%s\",\"size\":[%u,%u],\"format\":%u,\"finite\":%llu,\"nonzero\":%llu,"
	        "\"pixels\":%.0f,\"mean\":[%.6g,%.6g,%.6g,%.6g],\"min\":[%.6g,%.6g,%.6g,%.6g],\"max\":[%.6g,%.6g,%.6g,%.6g]}",
	        static_cast<unsigned long long>(id), kNames[which], r.w, r.h, r.format, static_cast<unsigned long long>(finite),
	        static_cast<unsigned long long>(nonzero), n, sum[0] / n, sum[1] / n, sum[2] / n, sum[3] / n, mn[0], mn[1], mn[2], mn[3], mx[0],
	        mx[1], mx[2], mx[3]);
	if (dir != nullptr) {
		// Half-resolution PFM (point sampled), linear values; converted offline for viewing.
		char path[512];
		std::snprintf(path, sizeof(path), "%s/inv%04llu_%s.pfm", dir, static_cast<unsigned long long>(id), kNames[which]);
		if (FILE* f = std::fopen(path, "wb")) {
			const uint32_t w = r.w / 2, h = r.h / 2;
			std::fprintf(f, "PF\n%u %u\n-1.0\n", w, h);
			std::vector<float> row(static_cast<size_t>(w) * 3);
			for (uint32_t y = 0; y < h; y++) {
				const uint32_t sy = (h - 1 - y) * 2; // PFM is bottom-up
				for (uint32_t x = 0; x < w; x++) {
					for (unsigned c = 0; c < 3; c++) {
						row[x * 3 + c] = c < comps ? value(x * 2, sy, c) : (comps == 1 ? value(x * 2, sy, 0) : 0.0f);
					}
				}
				std::fwrite(row.data(), sizeof(float), row.size(), f);
			}
			std::fclose(f);
		}
	}
	}).detach();
}

// ---- Worker: everything after the boundary EOP, off the tracker thread ----------------------------
struct Work {
	uint64_t id;
	bool     reached;
	bool     prepare_only = false; // translate-time hint: pre-record hlx_server command list before EOP
	bool     start        = false; // KYTY_HLX_EARLY_START: the boundary's job was submitted (BoundarySubmitted)
	int      start_fd     = -1;    // its fence (sync_file), -1: none
	bool     sent_go      = false;
	double   eop_seen     = 0;
};
::NativeUpscaler::PssrGo g_pssr_go;
bool TrackerGoWanted() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_PSSR_TRACKER_GO");
		return v && std::strcmp(v, "1") == 0;
	}();
	return on;
}
bool FgTrackerGoWanted() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_PSSR_FG_TRACKER_GO");
		return v && std::strcmp(v, "1") == 0;
	}();
	return on && PssrVerify();
}
PssrFgOffer MatchFgOfferLocked(const Snapshot& s);
namespace {
inline void TrimHostHeap() {
#if defined(__GLIBC__)
	malloc_trim(0);
#endif
}
} // namespace
// Frame generation the PSSR route hands its guides to: FSR 3 (fixed 2x) or MAKO FG (2x or its dynamic cadence; Kyty's
// runtime reads the same guides and HUD-less frame, MAKO FG's program only the real frames). g_pssr_fg_backend is the
// last FG chosen (KYTY_FRAMEGEN at start, a later SetFrameGen): a live start on the route (PssrLive's StartFg) uses it.
constexpr bool PssrRouteFg(FrameGenMode m) { return m == FrameGenMode::Fsr3 || IsMako(m) || IsLsfg(m); }
std::atomic<int> g_pssr_fg_backend {static_cast<int>(FrameGenMode::Fsr3)};
FrameGenMode PssrFgBackend() { return static_cast<FrameGenMode>(g_pssr_fg_backend.load(std::memory_order_relaxed)); }
PssrLive::FgBackend CurrentPssrFgBackend() {
	using B = PssrLive::FgBackend;
	const auto m = FrameGen();
	if (IsLsfg(m)) return B::Lsfg;
	if (m == FrameGenMode::MakoDynamic) return B::MakoDynamic;
	if (m == FrameGenMode::Mako) {
		const auto v = Libs::Graphics::MakoVariant::Current();
		if (v == Libs::Graphics::MakoVariant::Kind::Program) return B::MakoProgram;
		if (v == Libs::Graphics::MakoVariant::Kind::Game) return B::MakoGame;
		return B::MakoFlow;
	}
	return Libs::Graphics::FrameGen::NativeMotion() ? B::NativeMotion : B::Fsr3;
}
FrameGenMode ApplyPssrFgBackend(PssrLive::FgBackend b) {
	using B = PssrLive::FgBackend;
	namespace V = Libs::Graphics::MakoVariant;
	Libs::Graphics::FrameGen::SetNativeMotion(b == B::NativeMotion);
	FrameGenMode mode = FrameGenMode::Fsr3;
	switch (b) {
		case B::Fsr3:
		case B::NativeMotion: mode = FrameGenMode::Fsr3; break;
		case B::MakoFlow:
			V::SetCurrent(V::Kind::Flow);
			mode = FrameGenMode::Mako;
			break;
		case B::MakoGame:
			V::SetCurrent(V::Kind::Game);
			mode = FrameGenMode::Mako;
			break;
		case B::MakoDynamic:
			V::SetCurrent(V::Kind::Flow);
			mode = FrameGenMode::MakoDynamic;
			break;
		case B::MakoProgram:
			V::SetCurrent(V::Kind::Program);
			mode = FrameGenMode::Mako;
			break;
		case B::Lsfg: mode = FrameGenMode::Lsfg; break;
		default: mode = FrameGenMode::Fsr3; break;
	}
	g_pssr_fg_backend.store(static_cast<int>(mode), std::memory_order_relaxed);
	return mode;
}
std::mutex              g_work_mutex;
std::condition_variable g_work_cv;
std::deque<Work>        g_work;
void StartWorker();
void RequestHlxRetirement() {
	StartWorker(); // an initialized helper may never have received a frame
	{
		std::lock_guard lock(g_work_mutex);
		g_hlx_retire.store(true, std::memory_order_release);
	}
	g_work_cv.notify_one();
}
bool HlxPrerecordWanted() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_HLX_PRERECORD");
		return v == nullptr || v[0] != '0';
	}();
	return on;
}

// ---- FSR3 working memory reclaim ----------------------------------------------------------------------
// While HLX replaces the title's FSR3, FSR3's own working memory (Yotei: one ~508 MB pool of history, luma, lock,
// dilated and accumulation images in its guest memory) is unused. After a few seconds of healthy HLX frames its
// blocks give their RAM back (GemBacking::DemoteGuestRange: data paged out to swap, kept); before FSR3 runs again
// (Game FSR3 selected, an HLX failure) they are promoted back with their data, and until then every FSR3 pass is
// skipped (the last HLX frame stays on screen meanwhile). The pool is located from the four verified jobs' own
// bindings; inputs, output and exposure are protected (their blocks are never released). KYTY_NATIVE_UPSCALER_RECLAIM=0: off.
struct PoolPlan {
	std::vector<std::pair<uint64_t, uint64_t>> ranges; // guest [start, end)
	uint64_t                                   lo = 0, hi = 0, covered = 0;
	bool                                       ready = false;
};
std::mutex                                                   g_pool_mutex;
PoolPlan                                                     g_pool;
std::map<std::string, std::pair<uint64_t, uint64_t>>         g_pool_res; // name -> (base, bytes), from the jobs' bindings
std::atomic<int>                                             g_pool_state {0}; // 0 resident, 1 demoting, 2 demoted, 3 promoting
std::atomic<uint32_t>                                        g_hlx_good {0};   // consecutive healthy HLX frames

long MemAvailableMiB(); // (frame generation's memory guard, below)
bool ReclaimWanted() {
    // Superkeka dev keeps resident blocks resident. Do not revive Beta11's
    // demotion path until it can honor the newer mapping lifetime contract.
    return false;
}
uint32_t FormatBytes(uint32_t f) {
	switch (f) {
		case 1: return 1;                  // 8_UNORM
		case 13: return 2;                 // 16_FLOAT
		case 20: case 22: case 29: case 56: return 4; // 32_UINT, 32_FLOAT, 16_16_FLOAT, 8_8_8_8_UNORM
		case 64: case 71: return 8;        // 32_32_FLOAT, 16_16_16_16_FLOAT
		default: return 0;                 // unknown: not counted (the plan stays inside known extents)
	}
}
// Only FSR3's persistent images may go: its history (internal upscaled colour, two) and luma history (two), which
// FidelityFX never declares aliasable. Its aliasable ones (dilated, reactive, luma instability, locks...) are scratch
// the title can share with its own transient render targets: Yotei does (releasing them corrupted its particles).
bool PoolPersistent(const std::string& name) {
	return name.find("internal_upscaled_color") != std::string::npos || name.find("luma_history") != std::string::npos;
}
bool PoolProtected(const std::string& name) {
	if (name == "r_shading_change" || name.rfind("r_input", 0) == 0) {
		return true;
	}
	for (unsigned i = 0; i < kSourceCount; i++) {
		if (name == kNames[i]) return true;
	}
	return false;
}
// From CaptureHost (game thread, g_mutex held): one binding of a verified FSR3 job.
void PoolNote(const char* name, const ShaderTextureResource& t) {
	if (g_pool.ready || !ReclaimWanted()) return;
	const uint64_t base  = t.Base40();
	const uint64_t bytes = static_cast<uint64_t>(t.Width5() + 1u) * (t.Height5() + 1u) * FormatBytes(static_cast<uint32_t>(t.Format()));
	if (base != 0) g_pool_res[name] = {base, bytes};
}
// After a few dozen invocations: the pool's extent from the internal resources, minus every protected one.
void PoolPlanNow() {
	if (g_pool.ready || !ReclaimWanted() || g_pool_res.empty()) return;
	uint64_t lo = ~0ull, hi = 0, covered = 0;
	std::vector<std::pair<uint64_t, uint64_t>> prot;
	for (const auto& [name, r]: g_pool_res) {
		if (!PoolPersistent(name)) {
			// Everything else the jobs bind, FSR3's scratch included, is protected: its blocks stay.
			prot.emplace_back(r.first, r.first + std::max<uint64_t>(r.second, 1));
		} else if (r.second != 0) {
			lo = std::min(lo, r.first);
			hi = std::max(hi, r.first + r.second);
		}
	}
	// Coverage of the span by distinct internal images (aliases share an address: counted once).
	std::map<uint64_t, uint64_t> extent;
	for (const auto& [name, r]: g_pool_res) {
		if (PoolPersistent(name) && r.second != 0) extent[r.first] = std::max(extent[r.first], r.second);
	}
	for (const auto& [b, n]: extent) covered += n;
	PoolPlan plan;
	plan.lo = lo, plan.hi = hi, plan.covered = covered;
	if (hi > lo && covered * 100 >= (hi - lo) * 98) { // the persistent images are one contiguous run (nothing else between)
		std::vector<std::pair<uint64_t, uint64_t>> ranges {{lo, hi}};
		for (const auto& p: prot) {
			std::vector<std::pair<uint64_t, uint64_t>> next;
			for (const auto& r: ranges) {
				if (p.second <= r.first || p.first >= r.second) {
					next.push_back(r);
					continue;
				}
				if (p.first > r.first) next.emplace_back(r.first, p.first);
				if (p.second < r.second) next.emplace_back(p.second, r.second);
			}
			ranges = std::move(next);
		}
		plan.ranges = std::move(ranges);
	}
	plan.ready = true;
	{
		std::lock_guard lock(g_pool_mutex);
		g_pool = plan;
	}
	std::string list;
	for (const auto& r: plan.ranges) {
		char b[64];
		std::snprintf(b, sizeof(b), "%s[\"0x%llx\",\"0x%llx\"]", list.empty() ? "" : ",", static_cast<unsigned long long>(r.first),
		              static_cast<unsigned long long>(r.second));
		list += b;
	}
	LogJson("{\"event\":\"fsr3_pool\",\"span\":[\"0x%llx\",\"0x%llx\"],\"span_mib\":%.1f,\"covered_mib\":%.1f,\"ranges\":[%s]}",
	        static_cast<unsigned long long>(lo), static_cast<unsigned long long>(hi), (hi - lo) / 1048576.0, covered / 1048576.0, list.c_str());
}
bool PoolBlocksFsr3() {
	return g_pool_state.load(std::memory_order_acquire) != 0;
}
void PoolPromoteAsync();
void PoolDemoteAsync() {
    // Unsupported by the upstream backing implementation. Leave pool resident.
}
void PoolPromoteAsync() {
	int expect = 2;
	if (!g_pool_state.compare_exchange_strong(expect, 3)) return;
	std::thread([] {
		// A helper being stopped goes first (5 s at most): its ~0.5 GB is free before FSR3's memory comes back.
		for (int i = 0; i < 100 && g_hlx_retire.load(); i++) {
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		auto*    gem      = Libs::LibKernel::Memory::GetGemBacking();
		uint32_t promoted = 0;
		if (gem != nullptr) {
			for (const auto& r: g_pool.ranges) promoted += gem->PromoteGuestRange(r.first, r.second - r.first);
		}
		g_hlx_good.store(0);
		g_pool_state.store(0, std::memory_order_release);
		LogJson("{\"event\":\"fsr3_pool\",\"promoted_blocks\":%u,\"available_mib\":%ld}", promoted, MemAvailableMiB());
	}).detach();
}

// ---- Frame generation guides --------------------------------------------------------------------------
// (KYTY_FRAMEGEN=lsfg, and mako with MAKO FG's own program, are set here: they need no title profile, so LoadSettings
// may never run.)
// Frame generation from the picture alone (LSFG; MAKO FG's own program), which needs no title profile.
static bool FrameGenAnyTitle(FrameGenMode m) {
	return IsLsfg(m) || (IsMako(m) && Libs::Graphics::MakoFrameGen::Selected() &&
	                     Libs::Graphics::MakoVariant::Current() == Libs::Graphics::MakoVariant::Kind::Program);
}
static int FrameGenAtStart() {
	const char* v = std::getenv("KYTY_FRAMEGEN");
	if (v == nullptr) return 0;
	if (std::strcmp(v, "lsfg") == 0) return static_cast<int>(FrameGenMode::Lsfg);
	if (Libs::Graphics::MakoFrameGen::Selected() && Libs::Graphics::MakoVariant::Current() == Libs::Graphics::MakoVariant::Kind::Program) {
		return static_cast<int>(std::strcmp(v, "mako_dynamic") == 0 ? FrameGenMode::MakoDynamic : FrameGenMode::Mako);
	}
	return 0;
}
std::atomic<int> g_framegen {FrameGenAtStart()}; // FrameGenMode
// Memory guard. On the BC-250 the GPU's memory is the system's: Yotei holds ~12.7 GB of 15.2. Running out
// makes the kernel evict GPU buffers under the native rings (GPU page fault, reset) and kill processes.
// Frame generation needs about 260 MB (FidelityFX 145, guides 50, images 30, one more 4K frame 33).
// It runs continuously: Linux makes room by moving other programs to swap (short stalls while it does are expected and
// ignored). It pauses (frees its memory) only in an emergency: the headroom (free memory plus what Linux can still swap
// out, ReadMemState) below kFgPauseMiB (the OOM killer next), thrashing (PSI above kFgStallPause % for
// kFgStallChecks checks in a row); it resumes after kFgResumeChecks checks
// in a row with kFgResumeMiB of headroom and calm memory. GTA additionally requires real RAM and GTT headroom.
// Checked every 250 ms: a title loading an area can take hundreds of MB within a second.
// A last resort only: in Gaming Mode (nothing but the emulator) it never acts; it keeps a cluttered session from
// the kernel's OOM killer. KYTY_FRAMEGEN_MEMORY_GUARD=0: off.
constexpr long     kFgPauseMiB     = 64;
constexpr long     kFgResumeMiB    = 320; // the pause level, its own ~200 MB (freed while paused) and a margin
constexpr int      kFgResumeChecks = 20;  // 5 s
constexpr double   kFgStallPause   = 40.0; // % of the last 10 s with every task waiting on memory: thrashing
constexpr int      kFgStallChecks  = 8;    // 2 s of it
constexpr double   kFgStallResume  = 1.0;
constexpr long     kFgGpuMiB       = 260;  // its GPU buffers (FidelityFX, images, guides, a 4K frame)
std::atomic<bool>  g_fg_paused {false};
std::mutex     g_fg_status_mutex;
std::string    g_fg_status;
long MemAvailableMiB() {
	FILE* f = std::fopen("/proc/meminfo", "r");
	if (f == nullptr) return -1;
	char line[128];
	long kb = -1;
	while (std::fgets(line, sizeof(line), f) != nullptr) {
		if (std::sscanf(line, "MemAvailable: %ld kB", &kb) == 1) break;
	}
	std::fclose(f);
	return kb < 0 ? -1 : kb / 1024;
}
// What Linux can give a new allocation, and how close the GPU buffers are to the kernel's GPU-buffer ceiling.
// - available: MemAvailable (free memory and reclaimable cache).
// - swappable: other programs' anonymous memory, which the kernel moves to swap as a new allocation needs it (the
//   background goes to sleep, as in any Linux session), at most the free swap. This process's own is not counted.
// - stall: the share of the last 10 s in which every task waited on memory (PSI "full" avg10): reclaim falling behind.
// - gpu / gpu_limit (MiB, when asked): amdgpu's GTT use and size. amdgpu has no buffer shrinker here (kallsyms,
//   7.3.3): memory pressure never swaps GPU buffers, but a full GTT evicts them, and an evicted buffer under the
//   native rings is a GPU page fault.
struct MemState {
	long   available = -1, swappable = 0, headroom = -1;
	double stall     = -1;
	long   gpu = -1, gpu_limit = -1;
};
MemState ReadMemState(bool gpu) {
	MemState m;
	long     anon = 0, swap_free = 0, own_anon = 0;
	if (FILE* f = std::fopen("/proc/meminfo", "r")) {
		char line[128];
		long kb = 0;
		while (std::fgets(line, sizeof(line), f) != nullptr) {
			if (std::sscanf(line, "MemAvailable: %ld kB", &kb) == 1) m.available = kb / 1024;
			if (std::sscanf(line, "AnonPages: %ld kB", &kb) == 1) anon = kb / 1024;
			if (std::sscanf(line, "SwapFree: %ld kB", &kb) == 1) swap_free = kb / 1024;
		}
		std::fclose(f);
	}
	if (FILE* f = std::fopen("/proc/self/status", "r")) {
		char line[128];
		long kb = 0;
		while (std::fgets(line, sizeof(line), f) != nullptr) {
			if (std::sscanf(line, "RssAnon: %ld kB", &kb) == 1) own_anon = kb / 1024;
		}
		std::fclose(f);
	}
	m.swappable = std::max(0L, std::min(swap_free, anon - own_anon));
	m.headroom  = m.available < 0 ? -1 : m.available + m.swappable;
	if (FILE* f = std::fopen("/proc/pressure/memory", "r")) {
		char line[160];
		while (std::fgets(line, sizeof(line), f) != nullptr) {
			double v = 0;
			if (std::sscanf(line, "full avg10=%lf", &v) == 1) m.stall = v;
		}
		std::fclose(f);
	}
	if (gpu) {
		// amdgpu's GTT manager: every buffer in the GPU's system-memory window, the kernel's own included (page tables,
		// queue state), against its size (gttsize; ttm.pages_limit is the same 14 GiB here). Past it, amdgpu evicts
		// buffers out of the window: one under Kyty's native rings is a GPU page fault and a board reset (11:15 on
		// 2026-11-09: an HLX FSR 4 -> DLSS switch with frame generation on, at 13.4-13.7 of 14 GiB).
		static const std::string dir = [] {
			for (int i = 0; i < 8; i++) {
				const std::string d = "/sys/class/drm/card" + std::to_string(i) + "/device/";
				unsigned          dev = 0;
				if (FILE* f = std::fopen((d + "device").c_str(), "r")) {
					if (std::fscanf(f, "%x", &dev) != 1) dev = 0;
					std::fclose(f);
				}
				if (dev == 0x13fe) return d;
			}
			return std::string();
		}();
		auto read_mib = [](const std::string& path) -> long {
			unsigned long long v = 0;
			FILE*              f = std::fopen(path.c_str(), "r");
			if (f == nullptr) return -1;
			const bool ok = std::fscanf(f, "%llu", &v) == 1;
			std::fclose(f);
			return ok ? static_cast<long>(v >> 20u) : -1;
		};
		if (!dir.empty()) {
			m.gpu       = read_mib(dir + "mem_info_gtt_used");
			m.gpu_limit = read_mib(dir + "mem_info_gtt_total");
		}
	}
	return m;
}
// Live GTA FG lazily allocates its buffers at the chosen output-relative quality (FgQuality). Off drains the exact FG
// work and releases private allocations outside the translator lock. Other titles keep their lifetime policy.
bool LiveFrameGenOptIn() {
	if (Loader::GtaPssr::Live()) return true;
	static const bool on = [] {
		const char* v = std::getenv("KYTY_FRAMEGEN_LIVE");
		if (v == nullptr || std::strcmp(v, "1") != 0) return false;
		if (VerifiedGtaGuideTitle() || Loader::GtaPssr::Enabled()) return true;
		std::string id;
		if (Loader::SystemContentParamSfoGetString("TITLE_ID", &id)) {
			return id == "PPSA26344" || id == "PPSA03671";
		}
		return false;
	}();
	return on;
}
// Restart-only GTA uses the same dimensions and guards without enabling the live menu.
bool GtaFgQuality() {
	return LiveFrameGenOptIn() || (Prof().taa_hl_rgba8 && VerifiedGtaGuideTitle());
}
// Helix's output is independent of the TAA intermediate and the physical 4K video-out surface.
std::pair<uint32_t, uint32_t> FgOutputExtent() {
	// Direct launches bypass the selector. Reject unknown overrides before the general output default maps them to 4K.
	static const bool known_output = [] {
		const char* v = std::getenv("KYTY_UPSCALE_OUTPUT");
		return !v || !*v || !std::strcmp(v, "native") || !std::strcmp(v, "2160") ||
		       !std::strcmp(v, "1800") || !std::strcmp(v, "1440") || !std::strcmp(v, "1080");
	}();
	if (!known_output) return {};
	const auto configured = static_cast<uint32_t>(g_output_h.load());
	const auto h = Loader::GtaPssr::Live() || !configured ? PssrLive::kOutputHeight : configured;
	return {h * 16u / 9u, h};
}
std::atomic<uint32_t> g_fg_lines {0};
std::mutex g_fg_switch_mutex;
std::atomic<bool> g_fg_switch_pending {false};
std::atomic<uint64_t> g_fg_native_bytes {0};
std::atomic<long> g_fg_presenter_need {-1}; // remaining cost for the actual guide packet
std::atomic<uint32_t> g_fg_live_lines {0}; // the presenter's FSR displaySize height (FgNotePresenterMemory), 0 none
std::atomic<uint64_t> g_fg_presenter_bytes {0};
std::atomic<bool> g_fg_presenter_failed {false};
uint32_t FgLiveLines() {
	return FgQuality::Resolve(FgOutputExtent().second, g_fg_lines.load(std::memory_order_acquire));
}
bool SetFgLines(uint32_t lines); // (with FgBusy below)
// Guide capacity: render-resolution guides up to the FG height (FgQuality::GuideLimit; the profile's guide_lines caps it
// in GuideLines). Opt-in KYTY_FRAMEGEN_GUIDE_HEIGHT for the static routes; other titles' defaults unchanged.
uint32_t FgGuideLimit() {
    if (GtaFgQuality()) return FgLiveLines();
    static const uint32_t lines = [] {
        const char* v = std::getenv("KYTY_FRAMEGEN_GUIDE_HEIGHT");
        const unsigned n = v != nullptr ? static_cast<unsigned>(std::atoi(v)) : 720u;
        return n == 1080 || n == 1296 || n == 1440 ? n : 720u;
    }();
    return lines;
}
bool FgStrictHudless() {
    static const bool on = [] {
        const char* v = std::getenv("KYTY_FRAMEGEN_REQUIRE_HUDLESS");
        return v != nullptr && v[0] == '1';
    }();
    return Prof().taa_hl_rgba8 && (on || GtaFgQuality());
}
// The presenter compares this height to the actual video-out source (which may be larger than HLX output).
uint32_t FgWorkingHeight() {
	if (GtaFgQuality()) return FgLiveLines();
	static const uint32_t h = [] {
		const char* v = std::getenv("KYTY_FRAMEGEN_WORKING_HEIGHT");
		const unsigned n = v != nullptr ? static_cast<unsigned>(std::atoi(v)) : 0u;
		return n == 720 || n == 1080 || n == 1296 || n == 1440 ? n : 0u;
	}();
	return h;
}
// The previous fixed estimate: still the floor of every live estimate below, so no guard is weaker than before.
long FgLegacyGpuMiB(uint32_t wh, uint32_t guide_limit) {
	const long hl_mib = Prof().taa_hl_hash == 0 ? 0 : (wh == 720 ? 24 : wh == 1080 ? 35 : wh == 1296 ? 50 : wh == 1440 ? 60 : 135);
	// Reserve conservatively for guide and interpolation allocations at higher render presets.
	const uint32_t lines = std::min(guide_limit, Prof().taa_guide_lines);
	const long extra = lines <= 720 ? 0 : (128L * lines * lines + 1080L * 1080L - 1) / (1080L * 1080L);
	return kFgGpuMiB + hl_mib + extra;
}
// The title's current render size for the guide planes (the engine's own after each reset, else the preset's level).
std::pair<uint32_t, uint32_t> FgRenderExtent() {
	const uint32_t ew = GtaLiveRender::g.engine_w.load(std::memory_order_acquire), eh = GtaLiveRender::g.engine_h.load(std::memory_order_acquire);
	if (ew != 0 && eh != 0) return {ew, eh};
	const auto level = LevelSize(g_level.load());
	return level.first != 0 ? level : std::pair<uint32_t, uint32_t> {1920u, 1080u};
}
FgQuality::Params FgParams() {
	FgQuality::Params k;
	k.sets    = kFgSets;
	k.hudless = Prof().taa_hl_hash != 0;
	k.external = FgStrictHudless(); // fixed 2x with strict HUD-less pairs alternates two HUD-less images (frameGen.cpp)
	static const uint32_t divisor = [] {
		const char* v = std::getenv("KYTY_FRAMEGEN_OPTICAL_FLOW_DIVISOR");
		return v != nullptr && std::strcmp(v, "4") == 0 ? 4u : 2u;
	}();
	k.flow_divisor = divisor;
	static const bool mv_check = [] {
		const char* v = std::getenv("KYTY_FRAMEGEN_MV_CHECK");
		return v == nullptr || v[0] != '0';
	}();
	k.mv_check = mv_check;
	return k;
}
// What live FG at `lines` needs, with the render size's guide planes: FgQuality's estimated resources and fixed overhead,
// never below the previous estimate. `native_allocated`: the guide buffer is already held (a resume after a pause).
long FgNeedMiBFor(uint32_t lines, std::pair<uint32_t, uint32_t> render, bool native_allocated = false, bool program_host = false) {
	const auto out  = FgOutputExtent();
	const auto plan = FgQuality::MakePlan(out.first, out.second, lines, render.first, render.second, Prof().taa_guide_lines, 2160);
	if (!plan.Ok()) return -1;
	const long need = FgQuality::NeedMiB(FgQuality::Estimate(plan, FgParams()), native_allocated);
	const long floor = FgLegacyGpuMiB(FgQuality::WorkingHeight(out.second, lines), lines);
	const long held = native_allocated ? static_cast<long>(g_fg_native_bytes.load() >> 20u) : 0;
	long mib = std::max(need, floor - held);
	// MAKO FG's external host process (mako-fg-host) holds ~327-356 MiB RSS outside the guide buffer.
	const bool host = program_host || (IsMako(FrameGen()) && Libs::Graphics::MakoVariant::Current() == Libs::Graphics::MakoVariant::Kind::Program);
	if (host) {
		mib += 360L;
	}
	return mib;
}
long FgGpuMiB() {
	if (GtaFgQuality()) return FgNeedMiBFor(FgLiveLines(), FgRenderExtent());
	return FgLegacyGpuMiB(FgWorkingHeight(), FgGuideLimit());
}
bool GpuRoomFor(const MemState& m, long need_mib) {
	return m.gpu < 0 || m.gpu_limit <= 0 || m.gpu + need_mib <= m.gpu_limit - 256;
}
// GTA VI runs with ~2.5 GiB free GTT on its 12.8 GiB arena and uses PssrLive's strict MemAvailable/GTT margins.
// Non-GTA live-FG titles (Ghost of Yotei, Marvel's Wolverine) hold up to ~13.6 GiB of 14.3 GiB GTT on a 16 GiB
// BC-250 and rely on Linux swapping background desktop processes (headroom = available + swappable).
bool IsGtaLiveMemoryGuard() {
	return VerifiedGtaGuideTitle() || (Loader::GtaPssr::Enabled() && Loader::GtaPssr::IsGta());
}
bool FgLiveStartSafe(const MemState& ms, long need_mib, long credit_mib = 0) {
	if (IsGtaLiveMemoryGuard()) {
		const long avail = ms.available < 0 ? ms.available : ms.available + credit_mib;
		const long gtt   = ms.gpu < 0 ? ms.gpu : std::max(0L, ms.gpu - credit_mib);
		return PssrLive::FgStartSafe(avail, gtt, ms.gpu_limit, ms.stall, need_mib);
	}
	static const bool guard = [] {
		const char* v = std::getenv("KYTY_FRAMEGEN_MEMORY_GUARD");
		return v == nullptr || v[0] != '0';
	}();
	if (!guard) return true;
	if (ms.headroom >= 0 && ms.headroom + credit_mib < 80) return false;
	if (ms.gpu >= 0 && ms.gpu_limit > 0) {
		const long gtt = std::max(0L, ms.gpu - credit_mib);
		const long gtt_need = std::min(need_mib, 96L);
		if (gtt + gtt_need > ms.gpu_limit - 48) return false;
	}
	if (ms.stall >= kFgStallPause) return false;
	return true;
}
bool FgLiveKeepSafe(const MemState& ms) {
	if (IsGtaLiveMemoryGuard()) return PssrLive::FgKeepSafe(ms.available, ms.gpu, ms.gpu_limit);
	if (ms.headroom >= 0 && ms.headroom < kFgPauseMiB) return false;
	if (ms.gpu >= 0 && ms.gpu_limit > 0 && ms.gpu > ms.gpu_limit - 48) return false;
	return true;
}
void SetFgStatus(const std::string& s) {
	std::lock_guard lock(g_fg_status_mutex);
	g_fg_status = s;
}
struct FgState {
	std::atomic<int>                      state {0}; // 0 none, 1 allocating, 2 ready, 3 draining, 4 reclaiming, -1 alloc failed, -2 reclaim failed
	KfdBuffer                             buf;
	uint32_t                              cap_w = 0, cap_h = 0, pitch = 0; // per plane; pitch in 4-byte elements
	uint64_t                              plane_bytes = 0;
	std::atomic<uint64_t>                 generation {0};
	std::array<std::atomic<int>, kFgSets> set {}; // 0 free, 1 copy queued, 2 complete, 3 held by the presenter
	std::array<FgFrame, kFgSets>          frame {};
	std::mutex                            mutex; // frame[]
	// HUD-less frames (profile's UI composite): kFgHudless slots of hl_bytes after the guide sets, each the frame of
	// boundary hl_id[i] (written at that frame's composite draw, complete by its flip).
	uint32_t                                    planes  = 2; // per set (FgInit)
	uint64_t                                    hl_base = 0, hl_bytes = 0;
	uint32_t                                    hl_w = 0, hl_h = 0;         // stored HUD-less capacity (working size when downsampled)
	uint32_t                                    hl_src_w = 0, hl_src_h = 0; // expected source display size
	std::array<std::atomic<uint64_t>, kFgSets>  hl_id {};
	std::array<uint64_t, kFgSets> early_writer {}, hud_writer {}; // g_fg.mutex. Independent of guide completion.
	std::array<uint32_t, kFgSets>               hl_fw {}, hl_fh {};
	std::atomic<unsigned>                       hl_next {0};
	std::atomic<uint64_t>                       hl_last {0}; // the boundary of the last composite saved
	std::atomic<uint32_t>                       lines {0};   // live FG: the interpolation height this buffer was sized for
} g_fg;
// The newest boundary whose guides were emitted, in translation order (FgEmit): a display buffer the title draws
// into after it holds that frame's image (FgNoteDisplayWrite).
std::atomic<uint64_t> g_fg_translated {0};

bool Calibrating(); // (taa_static_v1: the title's TAA is still being calibrated; defined with the calibration below)
// Guide / calibration planes hold at most this many lines: the profile's (GTA VI 1080, full resolution for the
// image-measured jitter) while calibrating. For GTA FG the profile and interpolation height both cap the guides.
inline uint32_t GuideLines() {
	return Calibrating() ? Prof().taa_guide_lines : std::min<uint32_t>(FgGuideLimit(), Prof().taa_guide_lines);
}
// Frame generation for the presenter: on, not paused, and (a statically discovered TAA) calibrated.
bool FgWanted() {
	return g_framegen.load(std::memory_order_relaxed) != static_cast<int>(FrameGenMode::Off) &&
	       !g_fg_paused.load(std::memory_order_relaxed) && !Calibrating();
}
// The guide planes: for frame generation, or for the calibration (which reads them itself). LSFG reads none, but its
// HUD-less feed (FgExternalHudless) takes each flip's HUD-less frame, which comes with the guide sets: made for it where
// the profile names a HUD-less frame.
bool FgGuidesWanted() {
	if (IsLsfg(static_cast<FrameGenMode>(g_framegen.load(std::memory_order_relaxed)))) {
		return (FgWanted() && FgHasHudless() && FgExternalHudless()) || Calibrating();
	}
	return FgWanted() || Calibrating();
}
// Depth and motion planes of kFgSets sets, GTT, at the render size the chosen preset fixes (the output size
// for the title's own dynamic resolution, which renders up to it). RAM is the BC-250's tightest resource:
// Yotei leaves about 100 MB of the 16 GB free, so nothing here is sized for 4K unless it renders at 4K.
bool FgInit(uint32_t render_w, uint32_t render_h, uint32_t out_w, uint32_t out_h) {
	if (!EnsureControl()) {
		return false;
	}
	const uint32_t rw = std::clamp<uint32_t>(render_w, 64, 8192);
	const uint32_t rh = std::clamp<uint32_t>(render_h, 64, 8192);
	const bool managed = GtaFgQuality() && !Calibrating();
	const auto out = FgOutputExtent();
	const uint32_t fg_lines = managed ? FgLiveLines() : 0u;
	const auto plan = FgQuality::MakePlan(out.first, out.second, fg_lines, rw, rh, Prof().taa_guide_lines, out_h);
	const auto before = managed ? ReadMemState(true) : MemState {};
	if (managed) {
		const long need = FgNeedMiBFor(fg_lines, {rw, rh});
		if (!plan.Ok() || !FgQuality::MatchesSource(out_w, out_h, fg_lines) ||
		    !FgLiveStartSafe(before, need)) {
			std::fprintf(stderr, "[FG] refused guides output=%ux%u source=%ux%u lines=%u render=%ux%u need=%ld MiB available=%ld headroom=%ld GTT=%ld/%ld\n",
			             out.first, out.second, out_w, out_h, fg_lines, rw, rh, need, before.available, before.headroom, before.gpu, before.gpu_limit);
			return false;
		}
		g_fg.cap_w = plan.guide_w;
		g_fg.cap_h = plan.guide_h;
	} else {
		const uint32_t lines = GuideLines();
		g_fg.cap_h = std::min(rh, lines);
		g_fg.cap_w = std::min(rw, static_cast<uint32_t>((static_cast<uint64_t>(lines) * rw + rh - 1) / rh) + 2);
	}
	g_fg.pitch       = ((g_fg.cap_w * 4u + 255u) & ~255u) / 4u;
	g_fg.plane_bytes = (static_cast<uint64_t>(g_fg.pitch) * g_fg.cap_h * 4u + 0xffffu) & ~0xffffull;
	// The HUD-less slots (titles whose profile names their UI composite): output-sized, 4 bytes a pixel, pitch = width.
	// Planes per set: depth and motion; with a calibration also the colour input's and the output's luminance.
	g_fg.planes   = Calibrating() ? 4u : 2u;
	g_fg.hl_base  = g_fg.plane_bytes * g_fg.planes * kFgSets;
	g_fg.hl_bytes = 0;
	if (Prof().taa_hl_hash != 0) {
		g_fg.hl_src_w = out_w;
		g_fg.hl_src_h = out_h;
		const uint32_t wh = FgWorkingHeight();
		if (managed) {
			g_fg.hl_h = plan.fg_h;
			g_fg.hl_w = plan.fg_w;
		} else if (wh != 0 && out_h > wh) {
			g_fg.hl_h = wh;
			g_fg.hl_w = static_cast<uint32_t>(static_cast<uint64_t>(out_w) * wh / out_h);
		} else {
			g_fg.hl_w = out_w;
			g_fg.hl_h = out_h;
		}
		g_fg.hl_bytes = (static_cast<uint64_t>(g_fg.hl_w) * g_fg.hl_h * 4u + 0xffffu) & ~0xffffull;
	}
	if (!g_fg.buf.Create(g_fg.hl_base + g_fg.hl_bytes * g_fg.hl_id.size(), false, Calibrating())) {
		LogJson("{\"event\":\"error\",\"what\":\"frame generation guide buffer\"}");
		return false;
	}
	g_fg_native_bytes.store(g_fg.buf.size);
	g_fg_presenter_need.store(managed ? FgNeedMiBFor(fg_lines, {rw, rh}, true) : -1);
	g_fg.lines.store(fg_lines, std::memory_order_release);
	g_fg.generation.fetch_add(1);
	LogJson("{\"event\":\"framegen_guides\",\"sets\":%d,\"capacity\":[%u,%u],\"bytes\":%llu,\"va\":\"0x%llx\"}", kFgSets, g_fg.cap_w,
	        g_fg.cap_h, static_cast<unsigned long long>(g_fg.buf.size), static_cast<unsigned long long>(g_fg.buf.va));
	if (managed) {
		const auto     est  = FgQuality::Estimate(plan, FgParams());
		const auto     after = ReadMemState(true);
		LogJson("{\"event\":\"framegen_quality\",\"side\":\"native\",\"lines\":%u,\"output\":[%u,%u],\"fg\":[%u,%u],\"render\":[%u,%u],"
		        "\"guides\":[%u,%u],\"factor\":%u,\"hudless\":[%u,%u],\"bytes\":%llu,\"model_bytes\":%llu,\"need_mib\":%ld,"
		        "\"avail_mib\":[%ld,%ld],\"gtt_mib\":[%ld,%ld]}",
		        fg_lines, out.first, out.second, plan.fg_w, plan.fg_h, rw, rh, g_fg.cap_w, g_fg.cap_h, plan.factor, g_fg.hl_w, g_fg.hl_h,
		        static_cast<unsigned long long>(g_fg.buf.size), static_cast<unsigned long long>(est.Native()),
		        FgNeedMiBFor(fg_lines, {rw, rh}), before.available, after.available, before.gpu, after.gpu);
	}
	return true;
}
// Never allocates on the translation worker (see DeviceReady): the buffer comes from its own thread.
bool FgReady(const Snapshot& s) {
	int st = g_fg.state.load(std::memory_order_acquire);

	if (st == 0 && FgGuidesWanted()) {
		g_fg.state.store(1, std::memory_order_release);
		uint32_t       out_w = Prof().taa_hl_hash != 0 ? std::max(3840u, s.Field<uint32_t>(0x700)) : s.Field<uint32_t>(0x700);
		uint32_t       out_h = Prof().taa_hl_hash != 0 ? std::max(2160u, s.Field<uint32_t>(0x704)) : s.Field<uint32_t>(0x704);
		uint32_t       w = out_w, h = out_h;
		if ((s.stage == kPssrStage || (GtaFgQuality() && !Calibrating())) && s.Field<uint32_t>(0x6f8) != 0 && s.Field<uint32_t>(0x6fc) != 0) {
			// Size guide planes from the actual packet's render size (never stale g_level during live resize).
			w = s.Field<uint32_t>(0x6f8);
			h = s.Field<uint32_t>(0x6fc);
			// A base title starts small (Marvel's Wolverine loads at 1664x936 -> 2560x1440) and grows: the planes are made
			// once, for what the running helper takes. Sized by a loading frame, every later frame would be too large.
			if (s.stage == kPssrStage && Loader::GtaPssr::Enabled() && !Loader::GtaPssr::IsGta() &&
			    g_dev.state.load(std::memory_order_acquire) == 2) {
				const auto &in = g_dev.region[kColor], &to = g_dev.region[kOutput];
				if (in.w >= w && in.h >= h) w = in.w, h = in.h;
				if (BaseLiveResolution()) h = std::max(h, BaseLive::kHeights.back()), w = std::max(w, h * 16u / 9u);
				if (to.w >= out_w && to.h >= out_h) out_w = to.w, out_h = to.h;
			}
		} else {
			const auto level = LevelSize(g_level.load()); // (presets apply to 4K output only: see ApplyLevel)
			if (w == 3840 && h == 2160 && level.first != 0) {
				w = level.first;
				h = level.second;
			}
		}
		std::thread([w, h, out_w, out_h] {
			const bool ready = FgInit(w, h, out_w, out_h);
			if (!ready && GtaFgQuality() && !Calibrating()) {
				SetFrameGen(FrameGenMode::Off);
				SetFgStatus("Frame generation stopped. Guide allocation failed or memory headroom was insufficient.");
			}
			g_fg.state.store(ready ? 2 : -1, std::memory_order_release);
		}).detach();
	}
	return st == 2;
}
// ---- Live FG off: retire only after the presenter and native writes are finished ----
// State 3 drains submitted guides, 4 is exclusive ownership by the reclaim worker.
// Do not hold the translator or guide mutex across memory-unmap ioctls: GPU work may need the translator.
constexpr uint64_t kFgRetireFlips   = 30;
constexpr double   kFgRetireSeconds = 2.0;
std::atomic<uint64_t> g_gpu_flips {0};
std::atomic<bool>     g_fg_compute_emits {false};
std::atomic<uint64_t> g_fg_retire_flip {0};
std::atomic<double>   g_fg_retire_time {0.0};
std::atomic<bool>     g_fg_retire_running {false};
std::atomic<bool>     g_fg_presenter_busy {false}; // presenter has submitted work not yet retired
std::atomic<uint64_t> g_fg_retired {0}; // completed retires (status, tests of repeated toggles)
void FgClearDisplayRecords(); // (with the display watch below)
void FgDropEarlySetLocked();  // (with the composite route's early guides below; caller holds g_mutex)
void FgRetireFinish();
void FgQualityTick(); // (the TAA live route's quality switch, with the live FG menu functions)
// The tracker thread, at every GPU-reached flip.
void FgRetireOnFlip() {
	if (!LiveFrameGenOptIn()) return;
	FgQualityTick(); // (one atomic load unless a quality switch is in flight)
	int st = g_fg.state.load(std::memory_order_acquire);
	if (st != 2 && st != 3) return;
	const bool off = g_framegen.load(std::memory_order_acquire) == static_cast<int>(FrameGenMode::Off);
    if (st == 2 && !off) return;
	// Count only while draining. Both GPU-order flip paths may report one flip.
	const uint64_t flips = g_gpu_flips.fetch_add(1, std::memory_order_relaxed) + 1;
	if (st == 2) {
		if (!off || Calibrating() || g_fg_compute_emits.load(std::memory_order_relaxed)) return;
		g_fg_retire_flip.store(flips, std::memory_order_relaxed);
		g_fg_retire_time.store(MonoSec(), std::memory_order_relaxed);
		if (g_fg.state.compare_exchange_strong(st, 3, std::memory_order_acq_rel)) {
			LogJson("{\"event\":\"framegen_retire\",\"phase\":\"writers_stopped\",\"flip\":%llu}", static_cast<unsigned long long>(flips));
		}
		return;
	}
	if (st != 3) return;
	if (!off) { // back on before reclaim: the same buffer, same render size
		if (g_fg.state.compare_exchange_strong(st, 2, std::memory_order_acq_rel)) {
			LogJson("{\"event\":\"framegen_retire\",\"phase\":\"cancelled\",\"flip\":%llu}", static_cast<unsigned long long>(flips));
		}
		return;
	}
	if (flips < g_fg_retire_flip.load(std::memory_order_relaxed) + kFgRetireFlips ||
	    MonoSec() - g_fg_retire_time.load(std::memory_order_relaxed) < kFgRetireSeconds) {
		return;
	}
	if (g_fg_presenter_busy.load(std::memory_order_acquire)) return;
	for (const auto& slot: g_fg.set) {
		const int state = slot.load(std::memory_order_acquire);
		if (state == 1 || state == 3) return; // rechecked under both producer locks
	}
	if (!g_fg_retire_running.exchange(true, std::memory_order_acq_rel)) {
		std::thread([] { // (never on the tracker thread: clears guide records under lock, then releases memory outside it)
			FgRetireFinish();
			g_fg_retire_running.store(false, std::memory_order_release);
		}).detach();
	}
}
void FgRetireFinish() {
    KfdBuffer retired;
	{
		std::lock_guard g(g_mutex); // the translator's producers (FgEmit, early guide sets) run under it
		int st = 3;
		if (g_framegen.load(std::memory_order_acquire) != static_cast<int>(FrameGenMode::Off)) return; // FgRetireOnFlip restores it
		if (g_fg_presenter_busy.load(std::memory_order_acquire)) return; // presenter's submissions must have completed
		std::lock_guard f(g_fg.mutex);
		for (unsigned k = 0; k < kFgSets; k++) {
			const int s = g_fg.set[k].load(std::memory_order_acquire);
			if (s == 1 || s == 3 || g_fg.early_writer[k] || g_fg.hud_writer[k]) return; // a copy still queued on the GPU, or held by the presenter: retry on a later flip
		}
		if (!g_fg.state.compare_exchange_strong(st, 4, std::memory_order_acq_rel)) return;
		FgDropEarlySetLocked();
		for (unsigned k = 0; k < kFgSets; k++) {
			g_fg.set[k].store(0, std::memory_order_relaxed);
			g_fg.frame[k] = {};
			g_fg.hl_id[k].store(0, std::memory_order_relaxed);
			g_fg.hl_fw[k] = g_fg.hl_fh[k] = 0;
		}
		g_fg.hl_last.store(0, std::memory_order_relaxed);
		g_fg_translated.store(0, std::memory_order_relaxed);
        retired = g_fg.buf;
        g_fg.buf = {};
        g_fg.generation.fetch_add(1,std::memory_order_acq_rel);
    }
    FgClearDisplayRecords();
    // No translator/presenter lock is held. Page-table completion may need guest GPU progress.
    const auto before=ReadMemState(true);
    std::fprintf(stderr,"[live FG] native reclaim begin: %llu bytes, GTT=%ld MiB\n",(unsigned long long)retired.size,before.gpu);
    auto* gem=Libs::LibKernel::Memory::GetGemBacking();
    if (!gem || !gem->TryFreeDrainedKfdBuffer(retired.handle,retired.fd,retired.kfd)) {
        { std::lock_guard f(g_fg.mutex); g_fg.buf=retired; }
        g_fg.state.store(-2,std::memory_order_release);
        g_framegen.store(static_cast<int>(FrameGenMode::Off),std::memory_order_release);
        SetFgStatus("Frame generation unavailable: guide memory release failed; restart required.");
        std::fprintf(stderr,"[live FG] native reclaim failed; buffer quarantined until exit\n");
        return;
    }
    if (retired.cpu) munmap(retired.cpu,retired.size);
    Libs::LibKernel::Memory::DemoteUnusedAutomaticBlocks(true);
    TrimHostHeap();
    const auto after=ReadMemState(true);
    g_fg_presenter_need.store(-1);
    g_fg_native_bytes.store(0);
    g_fg.lines.store(0);
    g_fg.state.store(0,std::memory_order_release);
    const auto n=g_fg_retired.fetch_add(1)+1;
    std::fprintf(stderr,"[live FG] native reclaim complete: %llu bytes, GTT=%ld->%ld MiB (whole process/system)\n",
                 (unsigned long long)retired.size,before.gpu,after.gpu);
    LogJson("{\"event\":\"framegen_retire\",\"phase\":\"freed\",\"count\":%llu,\"available_mib\":%ld}",
            static_cast<unsigned long long>(n),after.available);
}
// The title's depth and motion vectors into a free set: two pack dispatches after the accumulate dispatch.
// Caller holds g_mutex. Sets s.fg_set on success.
// TAA calibration (taa_static_v1): where each guide set's luminance planes are, for the calibration to read.
struct CalPlanes {
	uint64_t in_off = 0, out_off = 0;
	uint32_t in_w = 0, in_h = 0, out_w = 0, out_h = 0;
	bool     valid = false;
};
std::array<CalPlanes, kFgSets> g_cal_planes {}; // (g_fg.mutex)
// One cal_luma.s dispatch: `t`'s luminance at the centre of each `factor` block into the plane at `off` (w x h).
void EmitLumaPlane(const ShaderTextureResource& t, uint64_t table_off, uint64_t base, uint32_t pitch, uint32_t rows,
                   uint32_t w, uint32_t h, uint32_t factor, bool compute_ring, std::vector<uint32_t>& ib) {
	auto* p = reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + table_off);
	for (unsigned i = 0; i < 8; i++) p[i] = t.fields[i];
	p[8]  = static_cast<uint32_t>(base);
	p[9]  = (static_cast<uint32_t>(base >> 32u) & 0xffffu) | (4u << 16u); // STRIDE 4
	p[10] = pitch * rows;                                        // NUM_RECORDS
	p[11] = 4u | (5u << 3u) | (6u << 6u) | (7u << 9u) | (22u << 12u) | (1u << 24u);
	const uint64_t code = g_dev.control.va + kCodeCalLuma, tva = g_dev.control.va + table_off;
	const uint32_t rsrc1 = ((16u / 4u) - 1u) | (0xc0u << 12u) | (1u << 21u) | (1u << 30u);
	const uint32_t rsrc2 = (6u << 1u) | (1u << 7u) | (1u << 8u); // 6 user SGPRs, TGID_X, TGID_Y
	SetSh(ib, 0x20Cu, {static_cast<uint32_t>(code >> 8u), static_cast<uint32_t>(code >> 40u)});
	SetSh(ib, 0x212u, {rsrc1, rsrc2});
	SetSh(ib, 0x228u, {0u});
	SetSh(ib, 0x204u, {0u, 0u, 0u, 64u, 1u, 1u});
	SetSh(ib, 0x240u, {static_cast<uint32_t>(tva), static_cast<uint32_t>(tva >> 32u), w, h, pitch, factor});
	ib.push_back(Pkt3(0x15, 4, compute_ring)); // DISPATCH_DIRECT
	ib.push_back((w + 7u) / 8u);
	ib.push_back((h + 7u) / 8u);
	ib.push_back(1u);
	ib.push_back(1u | (1u << 2u) | (1u << 6u));
}
void EmitCalLuma(const ShaderTextureResource& t, uint64_t table_off, uint64_t off, uint32_t w, uint32_t h, uint32_t factor,
                 bool compute_ring, std::vector<uint32_t>& ib) {
	EmitLumaPlane(t, table_off, g_fg.buf.va + off, g_fg.pitch, g_fg.cap_h, w, h, factor, compute_ring, ib);
}
// Returns true only if this dispatch also writes both HLX inputs.
bool FgEmit(Snapshot& s, uint32_t slot, unsigned& table, bool compute_ring, std::vector<uint32_t>& ib,
            bool for_composite = false, bool allow_hlx_fuse = false) {
	if (compute_ring) g_fg_compute_emits.store(true, std::memory_order_relaxed); // (no live retire: not drained by gfx flips)
	const auto& d = s.res[kDepth];
	const auto& m = s.res[kMotion];
	// (a statically discovered TAA or PSSR packet: fg_guides.s reads depth/motion through image_load)
	const bool pssr_inputs = s.stage == kPssrStage &&
	                         Temporal::SingleView(d.t, s.dims[kDepth][0], s.dims[kDepth][1]) &&
	                         Temporal::SingleView(m.t, s.dims[kMotion][0], s.dims[kMotion][1]);
	const bool formats_ok = Prof().taa_calibrate || pssr_inputs || (static_cast<uint32_t>(d.t.Format()) == 22u &&
	                         (static_cast<uint32_t>(m.t.Format()) == 29u || (Prof().taa_raster && static_cast<uint32_t>(m.t.Format()) == 71u)));
	if (!d.present || !m.present || (!pssr_inputs && (!Plain2D(d.t) || !Plain2D(m.t))) || !formats_ok) {
		static std::atomic<unsigned> told {0};
		if (told.fetch_add(1) < 3) {
			LogJson("{\"event\":\"framegen_guides\",\"skipped\":\"inputs\",\"depth_present\":%d,\"motion_present\":%d,\"depth_plain\":%d,"
			        "\"motion_plain\":%d,\"depth_format\":%u,\"motion_format\":%u,\"depth_type\":%u,\"motion_type\":%u}",
			        d.present ? 1 : 0, m.present ? 1 : 0, Plain2D(d.t) ? 1 : 0, Plain2D(m.t) ? 1 : 0, static_cast<unsigned>(d.t.Format()),
			        static_cast<unsigned>(m.t.Format()), static_cast<unsigned>(d.t.Type()), static_cast<unsigned>(m.t.Type()));
		}
		// (diagnostic) What the title bound as motion instead: its layout, and how much of its start is not zero.
		if (static std::atomic<unsigned> told_motion {0}; m.present && told_motion.fetch_add(1) < 3) {
			const uint64_t base = m.t.Base40();
			uint32_t       nonzero = 0, first = 0;
			const auto*    p       = reinterpret_cast<const volatile uint32_t*>(base);
			for (uint32_t i = 0; base != 0 && i < 65536; i++) {
				const uint32_t v = p[i];
				if (v != 0 && nonzero++ == 0) first = v;
			}
			LogJson("{\"event\":\"motion_input\",\"invocation\":%llu,\"base\":\"0x%llx\",\"size\":[%u,%u],\"depth_size\":[%u,%u],"
			        "\"format\":%u,\"tile\":%u,\"dims\":[%u,%u],\"nonzero_of_65536\":%u,\"first_nonzero\":\"0x%08x\","
			        "\"fields\":[\"0x%08x\",\"0x%08x\",\"0x%08x\",\"0x%08x\",\"0x%08x\",\"0x%08x\",\"0x%08x\",\"0x%08x\"]}",
			        static_cast<unsigned long long>(s.id), static_cast<unsigned long long>(base), m.t.Width5() + 1u, m.t.Height5() + 1u,
			        d.t.Width5() + 1u, d.t.Height5() + 1u, static_cast<unsigned>(m.t.Format()), static_cast<unsigned>((m.t.fields[3] >> 20u) & 31u),
			        s.dims[kMotion][0], s.dims[kMotion][1], nonzero, first, m.t.fields[0], m.t.fields[1], m.t.fields[2], m.t.fields[3],
			        m.t.fields[4], m.t.fields[5], m.t.fields[6], m.t.fields[7]);
		}
		return false;
	}
	const uint32_t w = s.dims[kDepth][0], h = s.dims[kDepth][1];
	const uint32_t limit = GuideLines();
	if (!limit) return false;
	const uint32_t factor = FrameGenGuard::GuideFactor(h, limit);
	const uint32_t ow = FrameGenGuard::PackedExtent(w, factor), oh = FrameGenGuard::PackedExtent(h, factor);
	if (!ow || !oh || ow > g_fg.cap_w || oh > g_fg.cap_h || s.dims[kMotion] != s.dims[kDepth] ||
	    table + 2 > kTablesPerSlot) {
		static std::atomic<unsigned> told {0};
		if (told.fetch_add(1) < 3) {
			LogJson("{\"event\":\"framegen_guides\",\"skipped\":\"sizes\",\"depth\":[%u,%u],\"motion\":[%u,%u],\"color\":[%u,%u],"
			        "\"capacity\":[%u,%u],\"depth_format\":%u,\"motion_format\":%u}",
			        w, h, s.dims[kMotion][0], s.dims[kMotion][1], s.dims[kColor][0], s.dims[kColor][1], g_fg.cap_w, g_fg.cap_h,
			        static_cast<unsigned>(d.t.Format()), static_cast<unsigned>(m.t.Format()));
		}
		return false;
	}
	int k = -1;
	{
	std::lock_guard reserve(g_fg.mutex);
	for (int i = 0; i < kFgSets && k < 0; i++) {
		int expect = 0;
		if (!g_fg.early_writer[i] && !g_fg.hud_writer[i] && g_fg.set[i].compare_exchange_strong(expect, 1)) k = i;
	}
	if (k < 0) { // all busy: the oldest complete set the presenter has not taken, never the newest one (its flip
		         // may not have come yet: taking it would leave that flip without guides)
		uint64_t oldest   = ~0ull;
		int      pick     = -1;
		int      complete = 0;
		{
			for (int i = 0; i < kFgSets; i++) {
				if (g_fg.set[i].load() == 2 && !g_fg.early_writer[i] && !g_fg.hud_writer[i]) {
					complete++;
					if (g_fg.frame[i].seq < oldest) {
						oldest = g_fg.frame[i].seq;
						pick   = i;
					}
				}
			}
		}
		if (complete < 2) {
			pick = -1;
		}
		int expect = 2;
		if (pick >= 0 && g_fg.set[pick].compare_exchange_strong(expect, 1)) k = pick;
		static std::atomic<uint64_t> recycled {0}; // (each one leaves that set's flip without guides)
		const uint64_t               n = recycled.fetch_add(1) + 1;
		if (n <= 3 || n % 300 == 0) {
			LogJson("{\"event\":\"framegen_guides\",\"recycled\":%llu,\"invocation\":%llu,\"got\":%d}", static_cast<unsigned long long>(n),
			        static_cast<unsigned long long>(s.id), k >= 0 ? 1 : 0);
		}
	}
	if (k >= 0) {
		g_fg.frame[k].seq = 0;
		if (Prof().taa_hl_rgba8) g_fg.hl_id[k].store(0, std::memory_order_release);
	}
	}
	if (k < 0) {
		return false;
	}
	const uint64_t depth_off = static_cast<uint64_t>(g_fg.planes) * k * g_fg.plane_bytes, motion_off = depth_off + g_fg.plane_bytes;
	// Table (two slots, or three when fused outside kEarlyTables): depth T#, motion T#, two FG V#s,
	// plus two HLX destination T#s at +0x80 when hlx_fg_guides.s fuses both consumers into one dispatch.
	const uint64_t t = for_composite ? kEarlyTables + slot * kEarlyStride : kTables + (slot * kTablesPerSlot + table) * 64u;
	static const bool share = [] {
		const char* v = std::getenv("KYTY_HLX_FUSED_GUIDES");
		return !v || v[0] != '0';
	}();
	const auto& hd = g_dev.region[kDepth];
	const auto& hm = g_dev.region[kMotion];
	const bool mirror_x = Prof().taa_display_mirror_x && !for_composite && s.stage != 5 && s.stage != kPssrStage;
	const bool depth_linear = s.stage != kPssrStage && Prof().taa_depth_linear;
	const bool can_fuse_route = for_composite ? Prof().taa_composite_table : (allow_hlx_fuse && !mirror_x && table + 3u <= kTablesPerSlot);
	const bool fused = share && can_fuse_route &&
	                   FrameGenGuard::CanShareGuides(factor, depth_linear, w, h, s.dims[kColor][0], s.dims[kColor][1],
	                                                 hd.w, hd.h, hd.format, hm.w, hm.h, hm.format);
	if (!for_composite) table += fused ? 3u : 2u;
	{
		auto* p = reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + t);
		for (unsigned i = 0; i < 8; i++) {
			p[i]     = d.t.fields[i];
			p[8 + i] = m.t.fields[i];
		}
		const uint64_t bases[2] = {g_fg.buf.va + depth_off, g_fg.buf.va + motion_off};
		const uint32_t fmts[2]  = {22u, 29u};
		for (unsigned v = 0; v < 2; v++) {
			p[16 + v * 4 + 0] = static_cast<uint32_t>(bases[v]);
			p[16 + v * 4 + 1] = (static_cast<uint32_t>(bases[v] >> 32u) & 0xffffu) | (4u << 16u); // STRIDE 4
			p[16 + v * 4 + 2] = g_fg.pitch * g_fg.cap_h;                                        // NUM_RECORDS
			p[16 + v * 4 + 3] = 4u | (5u << 3u) | (6u << 6u) | (7u << 9u) | ((fmts[v] & 0x7fu) << 12u) | (1u << 24u);
		}
		p[24] = w - 1u;
		p[25] = mirror_x ? 1u : 0u;
		p[26] = FgDepthFlags() & 1u;
		p[27] = depth_linear ? 1u : 0u; // fg_guides.s converts linear view depth
	}
	// Fused kernel consumes two destination T#s immediately after the FG table.
	if (fused) WriteCopyTable(t + 128, g_dev.hlx[kDepth], g_dev.hlx[kMotion]);
	const uint64_t code = g_dev.control.va + (fused ? kCodeHlxFgGuides : kCodeFgGuides), tva = g_dev.control.va + t;
	const uint32_t rsrc1 = (((fused ? 8u : 20u) / 4u) - 1u) | (0xc0u << 12u) | (1u << 21u) | (1u << 30u); // 8 or 20 VGPRs wave64, denorms, DX10_CLAMP, MEM_ORDERED
	const uint32_t rsrc2 = (6u << 1u) | (1u << 7u) | (1u << 8u);                          // 6 user SGPRs, TGID_X, TGID_Y
	SetSh(ib, 0x20Cu, {static_cast<uint32_t>(code >> 8u), static_cast<uint32_t>(code >> 40u)});
	SetSh(ib, 0x212u, {rsrc1, rsrc2});
	SetSh(ib, 0x228u, {0u});
	SetSh(ib, 0x204u, {0u, 0u, 0u, 64u, 1u, 1u});
	SetSh(ib, 0x240u, {static_cast<uint32_t>(tva), static_cast<uint32_t>(tva >> 32u), ow, oh, g_fg.pitch, factor});
	ib.push_back(Pkt3(0x15, 4, compute_ring)); // DISPATCH_DIRECT
	ib.push_back((ow + 7u) / 8u);
	ib.push_back((oh + 7u) / 8u);
	ib.push_back(1u);
	ib.push_back(1u | (1u << 2u) | (1u << 6u));
	// Calibration: the colour input's luminance at the guides' size, and the output's at its own (an upscaling TAA's
	// output is larger); both after the title's TAA ran (this pack follows its dispatch).
	CalPlanes cp {};
	if (Calibrating() && g_fg.planes >= 4 && s.res[kColor].present && s.res[kOutput].present && Plain2D(s.res[kColor].t) &&
	    Plain2D(s.res[kOutput].t)) {
		const uint32_t cw = s.dims[kColor][0], ch = s.dims[kColor][1], xw = s.dims[kOutput][0], xh = s.dims[kOutput][1];
		const uint32_t fo = std::max<uint32_t>(1, (xh + 719) / 720);
		const uint32_t ow2 = (xw + fo - 1) / fo, oh2 = (xh + fo - 1) / fo;
		if (cw == w && ch == h && ow2 <= g_fg.cap_w && oh2 <= g_fg.cap_h) {
			cp = {depth_off + 2u * g_fg.plane_bytes, depth_off + 3u * g_fg.plane_bytes, ow, oh, ow2, oh2, true};
			EmitCalLuma(s.res[kColor].t, kCalTables + (k * 2u) * 64u, cp.in_off, ow, oh, factor, compute_ring, ib);
			EmitCalLuma(s.res[kOutput].t, kCalTables + (k * 2u + 1u) * 64u, cp.out_off, ow2, oh2, fo, compute_ring, ib);
		}
	}
	FgFrame f {};
	f.seq        = s.id;
	f.set        = k;
	f.depth      = {depth_off, ow, oh, g_fg.pitch};
	f.motion     = {motion_off, ow, oh, g_fg.pitch};
	f.capacity_w = g_fg.cap_w;
	f.capacity_h = g_fg.cap_h;
	f.render_w   = w;
	f.render_h   = h;
	f.factor     = factor;
	f.output_w   = s.Field<uint32_t>(0x700);
	f.output_h   = s.Field<uint32_t>(0x704);
	// The title's vectors are in UV units, its scale and jitter in render pixels: both for the reduced size here.
	f.jitter[0]  = s.Field<float>(0x6e8) * static_cast<float>(ow) / static_cast<float>(w);
	f.jitter[1]  = s.Field<float>(0x6ec) * static_cast<float>(oh) / static_cast<float>(h);
	f.mv_scale[0] = s.Field<float>(0x6f0) * static_cast<float>(ow) / static_cast<float>(w);
	f.mv_scale[1] = s.Field<float>(0x6f4) * static_cast<float>(oh) / static_cast<float>(h);
	if (Prof().taa_display_mirror_x && !for_composite && s.stage != 5) {
		// The guides' samples were mirrored by fg_guides.s. Reflect X displacements and jitter too; their Y convention
		// stays the title's. Keep the title's native convention for HLX, which operates before the final composite.
		f.mv_scale[0] = -f.mv_scale[0];
		f.jitter[0]   = -f.jitter[0];
	}
	f.frame_ms   = s.Field<float>(0x710);
	f.reset      = s.Field<uint8_t>(0x718) != 0;
	f.near_plane = s.Field<float>(0x71c);
	f.far_plane  = s.Field<float>(0x720);
	f.fov_y      = s.Field<float>(0x724);
	{
		std::lock_guard lock(g_fg.mutex);
		g_fg.frame[k]      = f;
		g_cal_planes[k]    = cp;
	}
	s.fg_set = k;
	if (!for_composite && s.stage != 5) {
		g_fg_translated.store(s.id, std::memory_order_release);
	}
	return fused;
}
// ---- TAA calibration (taa_static_v1, taaCalibration.h) --------------------------------------------------------------
// While it runs the title's TAA stays (no HLX, no frame generation): each TAA invocation snapshots the constants the
// TAA reads (TaaCapture), each finished guide set gives the luminance planes (CalFeed). The verdicts replace what a
// hand-made profile would say (jitter, exposure, vector convention, depth convention) and are kept next to the profile
// (<profile>.calibration.json), so the next launch starts calibrated.
namespace Cal = TaaCalibration;
using Profiles::JFloat;
using Profiles::JU64;
size_t TryRead(uint64_t va, void* dst, size_t n);
bool   ResolvePath(const uint32_t* ud, uint32_t have, const TitleProfile::Path& path, uint64_t* out);
bool   ReadPath(const uint32_t* ud, uint32_t have, const TitleProfile::Path& path, void* dst, size_t n, uint64_t* where = nullptr);
struct CalResult {
	bool               jitter_buffer = false;
	TitleProfile::Path jitter_path;
	uint32_t           jitter_dword = 0, jitter_dword_y = 1;
	Cal::JitterUnits   jitter_units = Cal::JitterUnits::Uv;
	double             jitter_kx = 0, jitter_ky = 0; // image-measured: render pixels per constant unit, sign included (0: units)
	bool               exposure_none = true, exposure_buffer = false;
	TitleProfile::Path exposure_path;
	uint32_t           exposure_dword = 0;
	Cal::Convention    mv {};
	bool               depth_inverted = true;
};
std::mutex                                           g_cal_mutex;
std::atomic<int>                                     g_cal_state {0}; // 0 not loaded, 1 collecting, 2 done
CalResult                                            g_cal;            // (g_cal_mutex until done; read-only after)
std::map<uint64_t, std::vector<std::vector<float>>> g_cal_snaps;      // TAA invocation -> constant blocks
std::map<uint64_t, double>                           g_cal_ratio;      // TAA invocation -> output / input luminance
std::vector<float>                                   g_cal_prev_luma;  // the last fed frame's input luminance
uint64_t                                             g_cal_prev_id = 0;
Cal::VectorVotes                                     g_cal_votes;
std::optional<bool>                                  g_cal_depth;
uint32_t                                             g_cal_rw = 0, g_cal_rh = 0;
uint64_t                                             g_cal_fed = 0;
std::atomic<uint64_t>                                g_cal_snap_failures {0}, g_cal_ratio_rejects {0};
std::map<uint64_t, Cal::Shift>                       g_cal_shifts;     // TAA invocation -> its content displacement from the previous one (static pixels)
std::vector<Cal::JitterFit>                          g_cal_fits;       // the image-measured jitter's best candidates (last verdict)
size_t                                               g_cal_fit_pairs = 0; // the static frame pairs that fit used

std::string CalPath() {
	const TitleProfile& P = Prof();
	if (const char* e = std::getenv("KYTY_UPSCALER_CALIBRATION")) return e;
	if (P.path.empty()) return {};
	std::string out = P.path;
	if (out.size() > 5 && out.compare(out.size() - 5, 5, ".json") == 0) out.resize(out.size() - 5);
	return out + ".calibration.json";
}
const char* UnitsName(Cal::JitterUnits u) {
	return u == Cal::JitterUnits::Uv ? "uv" : u == Cal::JitterUnits::Ndc ? "ndc" : "pixels";
}
bool UnitsFrom(const std::string& s, Cal::JitterUnits* u) {
	if (s == "uv") *u = Cal::JitterUnits::Uv;
	else if (s == "ndc") *u = Cal::JitterUnits::Ndc;
	else if (s == "pixels") *u = Cal::JitterUnits::Pixels;
	else return false;
	return true;
}
nlohmann::json PathJson(const TitleProfile::Path& p) {
	nlohmann::json j = nlohmann::json::array({p.ud});
	for (uint32_t o: p.offs) j.push_back(o);
	return j;
}
// A block of the calibration snapshot: the buffers first, then the tables (TitleProfile taa_cal_*).
bool BlockIsBuffer(uint32_t b) {
	return b < Prof().taa_cal_buffers.size();
}
const TitleProfile::Path& BlockPath(uint32_t b) {
	const TitleProfile& P = Prof();
	return b < P.taa_cal_buffers.size() ? P.taa_cal_buffers[b] : P.taa_cal_tables[b - P.taa_cal_buffers.size()];
}
constexpr size_t kCalBufferBytes = 2048, kCalTableBytes = 1024; // (2 KiB: Marvel's Wolverine's TAA reads its constants up to +1760)
// The float at dword `d` of block (`is_buffer`, `path`) for this invocation's user data.
bool ReadCalFloat(const uint32_t* ud, uint32_t have, bool is_buffer, const TitleProfile::Path& path, uint32_t d, float* out) {
	if (is_buffer) {
		uint32_t v[4] {};
		if (!ReadPath(ud, have, path, v, 16)) return false;
		const uint64_t base = static_cast<uint64_t>(v[0]) | (static_cast<uint64_t>(v[1] & 0xffffu) << 32u);
		return base >= 0x10000 && TryRead(base + d * 4u, out, 4) == 4 && std::isfinite(*out);
	}
	uint64_t at = 0;
	return ResolvePath(ud, have, path, &at) && TryRead(at + d * 4u, out, 4) == 4 && std::isfinite(*out);
}

void CalPersist() {
	const std::string out = CalPath();
	if (out.empty()) return;
	const TitleProfile& P = Prof();
	nlohmann::json      j;
	j["schema"]      = "kyty-taa-calibration";
	j["sha256"]      = P.sha256;
	j["shader_hash"] = [&] {
		char b[24];
		std::snprintf(b, sizeof(b), "%016llx", static_cast<unsigned long long>(P.taa_hash));
		return std::string(b);
	}();
	j["jitter"] = {{"block", g_cal.jitter_buffer ? "buffer" : "table"}, {"path", PathJson(g_cal.jitter_path)},
	               {"dword", g_cal.jitter_dword}, {"units", UnitsName(g_cal.jitter_units)}, {"dword_y", g_cal.jitter_dword_y}};
	if (g_cal.jitter_kx != 0) {
		j["jitter"]["method"] = "image_shift";
		j["jitter"]["scale"]  = {g_cal.jitter_kx, g_cal.jitter_ky};
	}
	if (g_cal.exposure_none) {
		j["exposure"] = nullptr;
	} else {
		j["exposure"] = {{"block", g_cal.exposure_buffer ? "buffer" : "table"}, {"path", PathJson(g_cal.exposure_path)},
		                 {"dword", g_cal.exposure_dword}};
	}
	j["motion_vectors"] = {{"sx", g_cal.mv.sx}, {"sy", g_cal.mv.sy}, {"units", UnitsName(g_cal.mv.units)}};
	j["depth_inverted"] = g_cal.depth_inverted;
	const std::string tmp = out + ".tmp" + std::to_string(getpid());
	if (FILE* f = std::fopen(tmp.c_str(), "w")) {
		const std::string text = j.dump(1) + "\n";
		std::fwrite(text.data(), 1, text.size(), f);
		std::fclose(f);
		std::rename(tmp.c_str(), out.c_str());
	}
}
// A calibration saved by an earlier launch of this executable and TAA shader.
bool CalLoad() {
	const std::string path = CalPath();
	std::ifstream     in(path);
	if (path.empty() || !in) return false;
	const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	const Json        j = Json::parse(text, nullptr, false);
	const TitleProfile& P = Prof();
	if (j.is_discarded() || JStr(JGet(&j, "sha256")) != P.sha256 ||
	    std::strtoull(JStr(JGet(&j, "shader_hash")).c_str(), nullptr, 16) != P.taa_hash) {
		return false;
	}
	CalResult   r;
	const Json* ji = JGet(&j, "jitter");
	uint64_t    d  = 0;
	if (!JPath(JGet(ji, "path"), &r.jitter_path) || !JU64(JGet(ji, "dword"), &d) || !UnitsFrom(JStr(JGet(ji, "units")), &r.jitter_units)) {
		return false;
	}
	r.jitter_dword  = static_cast<uint32_t>(d);
	r.jitter_dword_y = JU64(JGet(ji, "dword_y"), &d) ? static_cast<uint32_t>(d) : r.jitter_dword + 1u;
	r.jitter_buffer = JStr(JGet(ji, "block")) == "buffer";
	if (const Json* sc = JGet(ji, "scale"); JStr(JGet(ji, "method")) == "image_shift" && sc != nullptr && sc->is_array() && sc->size() == 2) {
		r.jitter_kx = JFloat(&(*sc)[0], 0.0f);
		r.jitter_ky = JFloat(&(*sc)[1], 0.0f);
	}
	// A profile that wants the jitter measured from the image does not take an older, constant-only calibration.
	if (P.taa_jitter_from_image && (r.jitter_kx == 0 || r.jitter_ky == 0)) return false;
	const Json* ex  = JGet(&j, "exposure");
	r.exposure_none = ex == nullptr || ex->is_null();
	if (!r.exposure_none) {
		if (!JPath(JGet(ex, "path"), &r.exposure_path) || !JU64(JGet(ex, "dword"), &d)) return false;
		r.exposure_dword  = static_cast<uint32_t>(d);
		r.exposure_buffer = JStr(JGet(ex, "block")) == "buffer";
	}
	const Json* mv = JGet(&j, "motion_vectors");
	if (mv == nullptr || !UnitsFrom(JStr(JGet(mv, "units")), &r.mv.units)) return false;
	r.mv.sx            = JFloat(JGet(mv, "sx"), -1.0f) < 0 ? -1 : 1;
	r.mv.sy            = JFloat(JGet(mv, "sy"), -1.0f) < 0 ? -1 : 1;
	const Json* di     = JGet(&j, "depth_inverted");
	r.depth_inverted   = di == nullptr || !di->is_boolean() || di->get<bool>();
	g_cal              = r;
	return true;
}
void CalLog(const char* how) {
	char ex[160] = "none";
	if (!g_cal.exposure_none) {
		std::snprintf(ex, sizeof(ex), "{\"block\":\"%s\",\"dword\":%u}", g_cal.exposure_buffer ? "buffer" : "table", g_cal.exposure_dword);
	}
	LogJson("{\"event\":\"taa_calibration\",\"how\":\"%s\",\"jitter\":{\"block\":\"%s\",\"path\":\"%s\",\"dword\":%u,\"dword_y\":%u,\"units\":\"%s\",\"scale\":[%.6g,%.6g]},"
	        "\"exposure\":%s,\"motion_vectors\":{\"sx\":%d,\"sy\":%d,\"units\":\"%s\"},\"depth_inverted\":%d,\"frames\":%zu,\"shifts\":%zu}",
	        how, g_cal.jitter_buffer ? "buffer" : "table", PathJson(g_cal.jitter_path).dump().c_str(), g_cal.jitter_dword, g_cal.jitter_dword_y,
	        UnitsName(g_cal.jitter_units), g_cal.jitter_kx, g_cal.jitter_ky, g_cal.exposure_none ? "null" : ex,
	        g_cal.mv.sx, g_cal.mv.sy, UnitsName(g_cal.mv.units), g_cal.depth_inverted ? 1 : 0, g_cal_snaps.size(), g_cal_shifts.size());
}

bool Calibrating() {
	const TitleProfile& P = Prof();
	if (!P.taa_calibrate) return false;
	int st = g_cal_state.load(std::memory_order_acquire);
	if (st == 0) {
		std::lock_guard lock(g_cal_mutex);
		st = g_cal_state.load(std::memory_order_relaxed);
		if (st == 0) {
			if (CalLoad()) {
				CalLog("loaded");
				st = 2;
			} else {
				st = 1;
				LogJson("{\"event\":\"taa_calibration\",\"how\":\"started\",\"buffers\":%zu,\"tables\":%zu}", P.taa_cal_buffers.size(),
				        P.taa_cal_tables.size());
			}
			g_cal_state.store(st, std::memory_order_release);
		}
	}
	return st == 1;
}
// Calibrated with an exposure factor (the title's TAA writes colour x exposure): HLX's output is scaled likewise.
bool CalibratedExposure() {
	return Prof().taa_calibrate && g_cal_state.load(std::memory_order_acquire) == 2 && !g_cal.exposure_none;
}
// Calibrated: HDR colour, the measured depth convention (reversed Z taken as infinite), auto exposure, dynamic res.
bool CalibratedHlxFlags(uint32_t* flags) {
	if (!Prof().taa_calibrate || g_cal_state.load(std::memory_order_acquire) != 2) return false;
	*flags = 0x1u | (g_cal.depth_inverted || Prof().taa_depth_linear ? 0x18u : 0u) | 0x20u | 0x40u;
	return true;
}

// TaaCapture, while calibrating: this invocation's constants (fixed-size blocks; a frame whose reads fail is skipped).
void CalSnapshot(uint64_t id, const uint32_t* ud, uint32_t have, uint32_t rw, uint32_t rh) {
	const TitleProfile&             P = Prof();
	// On the translator: one lock attempt per read, as before (its size-halving retries would each wait 1.5 ms: GTA VI
	// 11-27 went to 51 ms per frame). The snapshot thread (t_blocking_reads) waits for the lock instead.
	struct NoRetry {
		bool prev = t_no_retry;
		NoRetry() { t_no_retry = !t_blocking_reads; }
		~NoRetry() { t_no_retry = prev; }
	} no_retry;
	std::vector<std::vector<float>> blocks;
	// Fixed-size blocks; what cannot be read stays zero (a table ending before 1 KiB, a buffer smaller than 256 bytes):
	// zeros never pass as jitter or exposure. A frame where nothing could be read is skipped.
	bool any = false;
	for (const auto& path: P.taa_cal_buffers) {
		const size_t       cap = P.taa_cal_buffer_bytes; // (profile constants.buffer_bytes; 2 KiB unless it says more)
		std::vector<float> b(cap / 4, P.taa_jitter_from_image ? NAN : 0.0f);
		uint32_t           v[4] {};
		if (ReadPath(ud, have, path, v, 16)) {
			const uint64_t base = static_cast<uint64_t>(v[0]) | (static_cast<uint64_t>(v[1] & 0xffffu) << 32u);
			size_t         n    = std::min<size_t>(cap, v[2] >= 16 ? v[2] : cap);
			for (; base >= 0x10000 && n >= 16; n /= 2) {
				if (TryRead(base, b.data(), n) == n) {
					any = true;
					break;
				}
			}
		}
		blocks.push_back(std::move(b));
	}
	for (const auto& path: P.taa_cal_tables) {
		std::vector<float> b(kCalTableBytes / 4, P.taa_jitter_from_image ? NAN : 0.0f);
		uint64_t           at = 0;
		if (ResolvePath(ud, have, path, &at)) {
			for (size_t n = kCalTableBytes; n >= 64; n /= 2) {
				if (TryRead(at, b.data(), n) == n) {
					any = true;
					break;
				}
			}
		}
		blocks.push_back(std::move(b));
	}
	if (!any) {
		g_cal_snap_failures.fetch_add(1, std::memory_order_relaxed);
		return;
	}
	std::lock_guard lock(g_cal_mutex);
	g_cal_snaps[id] = std::move(blocks);
	g_cal_rw        = rw;
	g_cal_rh        = rh;
	while (g_cal_snaps.size() > 96) g_cal_snaps.erase(g_cal_snaps.begin());
}
// The snapshot thread: CalSnapshot with reads that wait for GemBacking's lock (t_blocking_reads), so a busy lock does not
// lose the frame's constants (GTA VI 11-27: 40 % of the translator's snapshots failed). The user data are copied.
void CalSnapshotAsync(uint64_t id, const uint32_t* ud, uint32_t have, uint32_t rw, uint32_t rh) {
	struct Job {
		uint64_t                 id = 0;
		std::array<uint32_t, 16> ud {};
		uint32_t                 have = 0, rw = 0, rh = 0;
	};
	static std::mutex              m;
	static std::condition_variable cv;
	static std::deque<Job>         jobs;
	static std::once_flag          start;
	std::call_once(start, [] {
		std::thread([] {
			t_blocking_reads = true;
			for (;;) {
				Job j;
				{
					std::unique_lock lock(m);
					cv.wait(lock, [] { return !jobs.empty(); });
					j = jobs.back(); // the newest frame: its constants are still the ones it used (older ones are skipped)
					jobs.clear();
				}
				if (g_cal_state.load(std::memory_order_acquire) != 1) continue;
				CalSnapshot(j.id, j.ud.data(), j.have, j.rw, j.rh);
			}
		}).detach();
	});
	Job j;
	j.id = id;
	std::memcpy(j.ud.data(), ud, sizeof(uint32_t) * 16);
	j.have = have & 0xffffu;
	j.rw   = rw;
	j.rh   = rh;
	{
		std::lock_guard lock(m);
		if (jobs.size() > 8) jobs.pop_front(); // (behind: the oldest goes)
		jobs.push_back(j);
	}
	cv.notify_one();
}
float HalfToFloat(uint16_t h) {
	const uint32_t sign = (h >> 15u) & 1u, e = (h >> 10u) & 0x1fu, m = h & 0x3ffu;
	float          v;
	if (e == 0) v = std::ldexp(static_cast<float>(m), -24);
	else if (e == 31) v = m ? NAN : INFINITY;
	else v = std::ldexp(static_cast<float>(m | 0x400u), static_cast<int>(e) - 25);
	return sign ? -v : v;
}
// With g_cal_mutex: the verdicts, once every measurement has one.
void CalVerdict() {
	std::vector<std::vector<std::vector<float>>> frames;
	std::vector<double>                          ratio;
	for (const auto& [id, snap]: g_cal_snaps) {
		if (auto it = g_cal_ratio.find(id); it != g_cal_ratio.end()) {
			frames.push_back(snap);
			ratio.push_back(it->second);
		}
	}
	const auto jitter   = Cal::FindJitter(frames, g_cal_rw, g_cal_rh);
	// (jitter_from_image) the constant pair whose change is the measured content displacement on static pixels
	std::optional<Cal::JitterFit> fit;
	if (Prof().taa_jitter_from_image && (g_cal_fed % 15) == 0) { // (every 15th fed frame: the fit copies the snapshots)
		std::vector<std::vector<std::vector<float>>> cur, prev;
		std::vector<Cal::Shift>                      sh;
		uint64_t last = 0;
		for (const auto& [id, snap]: g_cal_snaps) {
			if (last != 0 && id > last && id - last <= 4) {
				Cal::Shift sum;
				bool       all = true;
				for (uint64_t k = last + 1; k <= id && all; k++) {
					const auto s = g_cal_shifts.find(k);
					all = s != g_cal_shifts.end();
					if (all) {
						sum.dx += s->second.dx;
						sum.dy += s->second.dy;
						sum.n = std::max(sum.n, s->second.n);
					}
				}
				if (all) {
					cur.push_back(snap);
					prev.push_back(g_cal_snaps[last]);
					sh.push_back(sum);
				}
			}
			last = id;
		}
		g_cal_fits = Cal::FitJitter(cur, prev, sh, g_cal_rw, g_cal_rh);
		g_cal_fit_pairs = sh.size();
		if ((g_cal_fed % 60) == 0) {
			std::string top;
			for (const auto& f: g_cal_fits) {
				char b[320];
				std::snprintf(b, sizeof(b), "%s{\"block\":%u,\"dword\":[%u,%u],\"k\":[%.4g,%.4g],\"fit\":[%.4g,%.4g],\"r\":[%.4f,%.4f],\"max\":[%.3g,%.3g],\"pairs\":%d}",
				              top.empty() ? "" : ",", f.block, f.dword_x, f.dword_y, f.kx, f.ky, f.fit_kx, f.fit_ky, f.rx, f.ry, f.max_x, f.max_y, f.pairs);
				top += b;
			}
			LogJson("{\"event\":\"taa_calibration\",\"how\":\"jitter_from_image\",\"static_pairs\":%zu,\"usable\":%zu,\"candidates\":[%s]}", g_cal_shifts.size(),
			        sh.size(), top.c_str());
		}
	}
	const auto exposure = Cal::FindExposure(ratio, frames);
	const auto vectors  = g_cal_votes.Verdict();
	if ((g_cal_fed % 120) == 0) {
		LogJson("{\"event\":\"taa_calibration\",\"how\":\"progress\",\"frames\":%zu,\"snapshots\":%zu,\"ratios\":%zu,\"snapshot_failures\":%llu,"
		        "\"ratio_rejects\":%llu,\"jitter\":%d,\"exposure\":%d,\"vector_pairs\":%d,\"decisive\":%d,\"depth\":%d}",
		        frames.size(), g_cal_snaps.size(), g_cal_ratio.size(), static_cast<unsigned long long>(g_cal_snap_failures.load()),
		        static_cast<unsigned long long>(g_cal_ratio_rejects.load()), jitter ? 1 : 0, exposure ? 1 : 0, g_cal_votes.pairs,
		        g_cal_votes.decisive, g_cal_depth ? 1 : 0);
	}
	// The measured displacement (r >= 0.9 both axes, 16+ frame pairs, a unit that fits), ahead of the runner-up, and the
	// same constant pair three evaluations running (GTA VI 11-27: r 0.93..0.98 window to window, the same dwords each time).
	if (Prof().taa_jitter_from_image && (g_cal_fed % 15) == 0) {
		static uint64_t  stable_key = ~0ull;
		static int       stable_n   = 0;
		const bool good = !g_cal_fits.empty() && g_cal_fits[0].Score() >= 0.9 && g_cal_fits[0].pairs >= 16 &&
		                  (g_cal_fits.size() < 2 || g_cal_fits[1].Score() < g_cal_fits[0].Score() - 0.05);
		const uint64_t key = good ? (static_cast<uint64_t>(g_cal_fits[0].block) << 40u) | (static_cast<uint64_t>(g_cal_fits[0].dword_x) << 20u) |
		                                g_cal_fits[0].dword_y
		                          : ~0ull;
		stable_n   = good && key == stable_key ? stable_n + 1 : (good ? 1 : 0);
		stable_key = key;
		if (stable_n >= 3) fit = g_cal_fits[0];
	}
	if (frames.size() < 32 || !(Prof().taa_jitter_from_image ? fit.has_value() : jitter.has_value()) || !exposure || !vectors || !g_cal_depth) return;
	CalResult r;
	if (fit) {
		r.jitter_buffer  = BlockIsBuffer(fit->block);
		r.jitter_path    = BlockPath(fit->block);
		r.jitter_dword   = fit->dword_x;
		r.jitter_dword_y = fit->dword_y;
		r.jitter_units   = Cal::JitterUnits::Pixels;
		r.jitter_kx      = fit->kx;
		r.jitter_ky      = fit->ky;
	} else {
		r.jitter_buffer   = BlockIsBuffer(jitter->source);
		r.jitter_path     = BlockPath(jitter->source);
		r.jitter_dword    = jitter->dword;
		r.jitter_dword_y  = jitter->dword + 1u;
		r.jitter_units    = jitter->units;
	}
	r.exposure_none   = exposure->none;
	if (!exposure->none) {
		r.exposure_buffer = BlockIsBuffer(exposure->source);
		r.exposure_path   = BlockPath(exposure->source);
		r.exposure_dword  = exposure->dword;
	}
	r.mv             = *vectors;
	r.depth_inverted = *g_cal_depth;
	g_cal            = r;
	g_cal_state.store(2, std::memory_order_release);
	CalLog("measured");
	std::thread(CalPersist).detach();
}
// The worker, as guide set `k` completes while calibrating: its luminance planes, vectors and depth.
void CalFeed(int k) {
	FgFrame   f;
	CalPlanes cp;
	{
		std::lock_guard lock(g_fg.mutex);
		f  = g_fg.frame[k];
		cp = g_cal_planes[k];
	}
	if (!cp.valid || g_fg.buf.cpu == nullptr) return;
	g_fg.buf.Sync(true, true);
	const uint8_t* base  = g_fg.buf.cpu;
	const uint32_t pitch = g_fg.pitch;
	auto mean = [&](uint64_t off, uint32_t w, uint32_t h) {
		const float* p = reinterpret_cast<const float*>(base + off);
		double       s = 0;
		size_t       n = 0;
		for (uint32_t y = 0; y < h; y += 2) {
			for (uint32_t x = 0; x < w; x += 2) {
				const float v = p[static_cast<size_t>(y) * pitch + x];
				if (std::isfinite(v) && v >= 0.0f && v < 65504.0f) {
					s += v;
					n++;
				}
			}
		}
		return n > 0 ? s / static_cast<double>(n) : 0.0;
	};
	const double in_mean = mean(cp.in_off, cp.in_w, cp.in_h), out_mean = mean(cp.out_off, cp.out_w, cp.out_h);
	std::vector<float> luma(static_cast<size_t>(pitch) * cp.in_h);
	std::memcpy(luma.data(), base + cp.in_off, luma.size() * 4);
	std::vector<float> mv(static_cast<size_t>(pitch) * f.motion.height * 2);
	{
		const uint32_t* m = reinterpret_cast<const uint32_t*>(base + f.motion.offset);
		for (size_t i = 0; i < static_cast<size_t>(pitch) * f.motion.height; i++) {
			mv[i * 2]     = HalfToFloat(static_cast<uint16_t>(m[i] & 0xffffu));
			mv[i * 2 + 1] = HalfToFloat(static_cast<uint16_t>(m[i] >> 16u));
		}
	}
	std::optional<bool> depth;
	{
		const float* d = reinterpret_cast<const float*>(base + f.depth.offset);
		std::vector<float> rows;
		rows.reserve(static_cast<size_t>(f.depth.width) * f.depth.height);
		for (uint32_t y = 0; y < f.depth.height; y++) rows.insert(rows.end(), d + static_cast<size_t>(y) * pitch, d + static_cast<size_t>(y) * pitch + f.depth.width);
		depth = Cal::DepthInverted(rows.data(), rows.size());
	}
	g_fg.buf.Sync(false, true);
	std::lock_guard lock(g_cal_mutex);
	if (g_cal_state.load(std::memory_order_relaxed) != 1) return;
	g_cal_fed++;
	if (in_mean > 1e-6 && out_mean > 0.0) {
		g_cal_ratio[f.seq] = out_mean / in_mean;
	} else {
		g_cal_ratio_rejects.fetch_add(1, std::memory_order_relaxed);
	}
	while (g_cal_ratio.size() > 96) g_cal_ratio.erase(g_cal_ratio.begin());
	if (!g_cal_depth && depth) g_cal_depth = depth;
	if (Prof().taa_jitter_from_image && g_cal_prev_id != 0 && g_cal_prev_id + 1 == f.seq && g_cal_prev_luma.size() == luma.size() && f.factor == 1) {
		// With the vectors' convention known: the previous frame moved by them, the remainder is the jitter's change
		// (the camera never quite stands still in GTA VI). Before: "no motion" = a hundredth of a render pixel.
		std::optional<Cal::Shift> sh;
		if (const auto conv = g_cal_votes.Verdict()) {
			sh = Cal::CompensatedShift(g_cal_prev_luma.data(), luma.data(), mv.data(), cp.in_w, cp.in_h, pitch, f.factor,
			                           conv->sx * conv->Ux(f.render_w) / f.factor, conv->sy * conv->Uy(f.render_h) / f.factor, 12.0);
		} else {
			sh = Cal::StaticShift(g_cal_prev_luma.data(), luma.data(), mv.data(), cp.in_w, cp.in_h, pitch, f.factor, 0.01f);
		}
		if (sh) {
			g_cal_shifts[f.seq] = *sh;
			while (g_cal_shifts.size() > 96) g_cal_shifts.erase(g_cal_shifts.begin());
		}
	}
	if (g_cal_prev_id != 0 && g_cal_prev_id + 1 == f.seq && g_cal_prev_luma.size() == luma.size()) {
		g_cal_votes.Add(Cal::ScorePair(g_cal_prev_luma.data(), luma.data(), mv.data(), cp.in_w, cp.in_h, pitch, f.factor, f.render_w,
		                               f.render_h));
	}
	g_cal_prev_luma = std::move(luma);
	g_cal_prev_id   = f.seq;
	CalVerdict();
}
} // namespace

namespace {
// From the worker: the boundary's EOP passed (the copies are in memory) or the boundary was abandoned.
void FgComplete(int k, bool reached) {
	if (reached && Calibrating()) {
		CalFeed(k);
		g_fg.set[k].store(0, std::memory_order_release); // (no frame generation while calibrating: the set is free again)
		return;
	}
	int expect = 1;
	g_fg.set[k].compare_exchange_strong(expect, reached ? 2 : 0);
}

void Release(const Snapshot& s, bool run_unpack) {
	const uint32_t slot = static_cast<uint32_t>(s.id % kSlots);
	auto* flag = reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + kFlags + slot * 4u);
	*flag      = run_unpack ? 1u : 0u;
	*reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + kFailFlags + slot * 4u) = run_unpack ? 0u : 1u;
	__builtin_ia32_sfence(); // the flag (write-combined) lands before the gate opens the segment that reads it
	std::atomic_ref<uint32_t>(g_gates[slot]).store(static_cast<uint32_t>(s.id), std::memory_order_release);
	Libs::Graphics::NativeGpu::ShadowWakeHeld();
}

// KYTY_HLX_EARLY_RELEASE: the helper has submitted this boundary's job. The fence on the shared output image is that
// job's; the next CS on the title's gfx ring waits for it in the kernel (ShadowSetGfxInFence), and the boundary is
// released now, so its rest is submitted while the helper's job still runs. False: release the old way, after Done.
// A fence already signalled right after the submission means the job is not on the image (the job takes ms): after a
// few, early release is off for the session.
void EarlyReleaseOff(const char* why, int err) {
	if (g_early_ok.exchange(false)) {
		LogJson("{\"event\":\"hlx_early_release_off\",\"why\":\"%s\",\"errno\":%d,\"released\":%llu,\"checked\":%llu,\"suspect\":%llu}", why, err,
		        static_cast<unsigned long long>(g_early_released), static_cast<unsigned long long>(g_early_checked),
		        static_cast<unsigned long long>(g_early_suspect));
	}
}
bool EarlyRelease(const Snapshot& s) {
	if (s.stage == kPssrStage || s.capture) return false;
	if (s.stage == 5 || !g_early_ok.load(std::memory_order_relaxed) || g_hlx_out_fd < 0) {
		return false;
	}
	if (s.compute_ring) {
		// The kernel wait goes on the gfx ring only (ShadowSetGfxInFence): a boundary on a compute ring is released the
		// old way, after the helper's Done.
		static std::atomic<bool> told {false};
		if (!told.exchange(true)) LogJson("{\"event\":\"hlx_early_release_skipped\",\"why\":\"compute ring boundary\"}");
		return false;
	}
	dma_buf_export_sync_file e {};
	e.flags = DMA_BUF_SYNC_READ; // the fences a reader of the image waits for: its writers'
	e.fd    = -1;
	if (ioctl(g_hlx_out_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &e) != 0 || e.fd < 0) {
		EarlyReleaseOff("export_sync_file", errno);
		return false;
	}
	g_early_checked++;
	pollfd pf {e.fd, POLLIN, 0};
	if (poll(&pf, 1, 0) != 0) {
		close(e.fd);
		if (++g_early_suspect >= 8 && g_early_suspect * 4 > g_early_checked) {
			EarlyReleaseOff("fence_already_signalled", 0);
		}
		return false;
	}
	const bool set = Libs::Graphics::NativeGpu::ShadowSetGfxInFence(e.fd);
	close(e.fd);
	if (!set) {
		EarlyReleaseOff("import", 0);
		return false;
	}
	Release(s, true);
	if (++g_early_released <= 2 || g_early_released % 3000 == 0) {
		LogJson("{\"event\":\"hlx_early_release\",\"invocation\":%llu,\"released\":%llu,\"checked\":%llu,\"suspect\":%llu,\"failed\":%llu}",
		        static_cast<unsigned long long>(s.id), static_cast<unsigned long long>(g_early_released),
		        static_cast<unsigned long long>(g_early_checked), static_cast<unsigned long long>(g_early_suspect),
		        static_cast<unsigned long long>(g_early_failed));
	}
	return true;
}

// Close admission and drain GPU readers before calling. Confirm peer exit before
// releasing imports. Only the worker or an unpublished startup can run this.
void TeardownHlx(bool failed_start = false) {
	if (g_hlx_out_fd >= 0) {
		close(g_hlx_out_fd);
		g_hlx_out_fd = -1;
	}
	const long before = MemAvailableMiB();
	// Wine's loader can exit before the process that owns the Vulkan images.
	// Wait on the connected peer only, without scanning unrelated processes.
	int peer = -1;
	if (g_hlx >= 0) {
#ifdef SO_PEERPIDFD
		socklen_t bytes = sizeof(peer);
		if (getsockopt(g_hlx, SOL_SOCKET, SO_PEERPIDFD, &peer, &bytes) != 0) peer = -1;
#endif
		close(g_hlx);
		g_hlx = -1;
	}
	bool clean = true;
	g_start_ok.store(false);
	{
		std::lock_guard g(g_mutex);
		g_dev.region = {};
		g_dev.staging_need = 0;
		g_dev.hlx = {};
		g_dev.cleared_dims = {};
	}
	// The helper exits once its socket closes; its Wine process tree goes with it. Wait (5 s at most) so the next
	// helper never overlaps it.
	const double t0 = MonoSec();
	if (g_hlx_pid > 0) {
		for (;;) {
			int        status = 0;
			const auto r      = waitpid(g_hlx_pid, &status, WNOHANG);
			if (r < 0 && errno == EINTR) continue;
			if (r == g_hlx_pid) break;
			if (r < 0) { clean = false; break; }
			if (MonoSec() - t0 > 5.0) {
				kill(g_hlx_pid, SIGKILL);
				// Never block a retirement on a stuck process. Retain all
				// imports if its exit cannot be confirmed.
				for (int retry = 0; retry < 25; ++retry) {
					if (waitpid(g_hlx_pid, &status, WNOHANG) == g_hlx_pid) break;
					std::this_thread::sleep_for(std::chrono::milliseconds(20));
					if (retry == 24) clean = false;
				}
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		g_hlx_pid = 0;
	}
	if (peer >= 0) {
		pollfd exited {peer, POLLIN, 0};
		int result;
		do {
			const auto timeout = std::max(0, static_cast<int>((5.0 - (MonoSec() - t0)) * 1000));
			result = poll(&exited, 1, timeout);
		} while (result < 0 && errno == EINTR);
		close(peer);
		if (result <= 0 || !(exited.revents & (POLLIN | POLLHUP))) {
			clean = false;
			g_hlx_healthy.store(false);
			std::fprintf(stderr, "[Helix] Helper exit unconfirmed. Restart required.\n");
		}
	}
	// A process-name scan cannot prove exit of the connected Wine peer.
	if (peer < 0 && !g_hlx_imports.empty()) clean = false;
	auto*    gem = Libs::LibKernel::Memory::GetGemBacking();
	uint32_t gpu = gem != nullptr ? gem->KfdGpuId() : 0;
	// Drain all imports even if one fails. Never reuse a VA with an uncertain mapping.
	clean = HlxLifetime::ReleaseImports(g_hlx_imports, clean, [&](uint64_t handle) {
		kfd_ioctl_unmap_memory_from_gpu_args um {};
		um.handle = handle;
		um.device_ids_array_ptr = reinterpret_cast<uintptr_t>(&gpu);
		um.n_devices = 1;
		int rc;
		do { rc = ioctl(KfdFd(), AMDKFD_IOC_UNMAP_MEMORY_FROM_GPU, &um); }
		while (rc < 0 && errno == EINTR && um.n_success == 0);
		return rc == 0 && um.n_success == 1;
	}, [&](uint64_t handle) {
		kfd_ioctl_free_memory_of_gpu_args fr {};
		fr.handle = handle;
		int rc;
		do { rc = ioctl(KfdFd(), AMDKFD_IOC_FREE_MEMORY_OF_GPU, &fr); } while (rc < 0 && errno == EINTR);
		return rc == 0;
	});
	if (!clean) {
		if (FrameGen() != FrameGenMode::Off) SetFrameGen(FrameGenMode::Off);
		g_hlx_healthy.store(false);
		std::fprintf(stderr, "[Helix] Failed to release %zu KFD imports. Restart required.\n", g_hlx_imports.size());
	}
	g_completed_composite_size.store(0);
	g_last_hlx_ms.store(0);
	g_hlx_backend.store(-1);
	HlxTierStop();
	g_dev.ok = false;
	g_fit_out_extent.store(false);
	g_fit_need_in.store(0, std::memory_order_relaxed);
	g_fit_need_out.store(0, std::memory_order_relaxed);
	g_fit_grows.store(0, std::memory_order_relaxed);
	g_fit_full.store(false, std::memory_order_relaxed);
	Libs::LibKernel::Memory::DemoteUnusedAutomaticBlocks(true);
	TrimHostHeap();
	g_server_state.store(failed_start || !clean ? -1 : 0);
	// -1 can be retried, -2 quarantines an import until process exit.
	g_dev.state.store(!clean ? -2 : failed_start ? -1 : 0, std::memory_order_release);
	g_hlx_retire.store(false, std::memory_order_release);
	LogJson("{\"event\":\"hlx_stopped\",\"ms\":%.0f,\"available_mib_before\":%ld,\"available_mib_after\":%ld}", (MonoSec() - t0) * 1e3,
	        before, MemAvailableMiB());
}
// Only the worker tears down a published generation. Admission stays closed
// while waiting for exact EOPs and during the blocking peer/driver operations.
void MaybeRetireHlx() {
	if (!g_hlx_retire.load()) return;
	static double started = 0, report = 0;
	{
		std::lock_guard g(g_mutex);
		const int state = g_dev.state.load(std::memory_order_acquire);
		if (state != 2) {
			if (state != 1) g_hlx_retire.store(false);
			return;
		}
		DropCompositeLocked();
		const double now = MonoSec();
		if (!started) started = now;
		unsigned pending = g_import_uses.Count();
		for (auto reader: g_pssr_readers) pending += reader != 0;
		for (const auto& [id, snap]: g_inflight) pending += snap->gated;
		if (!pending || now >= report) {
			uint64_t bytes = 0;
			for (const auto& resource: g_hlx_imports) bytes += resource.bytes;
			LogJson(R"({"event":"hlx_drain","generation":%llu,"pending":%u,"bytes":%llu,"oldest_use_ms":%.0f,"drain_ms":%.0f,"reason":"%s"})",
			        (unsigned long long)g_import_uses.Generation(), pending, (unsigned long long)bytes,
			        g_import_uses.Oldest(now) * 1000, (now - started) * 1000, pending ? "waiting" : "complete");
			report = now + 10;
		}
		if (pending) {
			// A stalled drain can suppress FG, never authorize a free.
			if (now - started > 10 && FrameGen() != FrameGenMode::Off) SetFrameGen(FrameGenMode::Off);
			return;
		}
		started = report = 0;
		// Mark the device unavailable before dropping the producer lock.
		g_dev.state.store(1, std::memory_order_release);
	}
	TeardownHlx();
}

void Worker() {
	// Keep the Helix boundary worker at top CPU clock so EOP wakeups never stall on P-state ramp.
	Common::Thread::RunAtTopClock("KYTY_UCLAMP");
	// KYTY_HLX_RT=1: the hand-off to the Helix helper (EOP -> Go, Done -> release) runs SCHED_FIFO 15, above the audio
	// devices (10) and below KYTY_GPU_RT (20). With KYTY_THREAD_RT the title's threads are real time and every Kyty
	// thread shares the last 3 CPUs, so a normal-priority wake-up can wait milliseconds. The helper raises its frame
	// loop the same way. SCHED_RESET_ON_FORK: the helper, Wine and its server started from here stay normal threads.
	if (const char* v = std::getenv("KYTY_HLX_RT"); v != nullptr && std::strcmp(v, "1") == 0) {
		sched_param rt {};
		rt.sched_priority = 15;
		const int r       = sched_setscheduler(0, SCHED_FIFO | 0x40000000 /* SCHED_RESET_ON_FORK */, &rt);
		std::fprintf(stderr, "[native upscaler] KYTY_HLX_RT: hand-off worker %s\n", r == 0 ? "SCHED_FIFO 15" : std::strerror(errno));
	}
	static const unsigned dump_count = [] {
		const char* v = std::getenv("KYTY_NATIVE_UPSCALER_DUMP_COUNT");
		return v != nullptr ? std::min(8u, static_cast<unsigned>(std::strtoul(v, nullptr, 10))) : 0u;
	}();
	static const unsigned dump_every = [] {
		const char* v = std::getenv("KYTY_NATIVE_UPSCALER_DUMP_EVERY");
		return v != nullptr ? std::max(1u, static_cast<unsigned>(std::strtoul(v, nullptr, 10))) : 60u;
	}();
	unsigned dumped = 0;
	WireFrame prepared_frame {};
	uint64_t prepared_id = 0; // boundary id currently pre-recorded in hlx_server (0 if none)
	uint64_t started_id  = 0; // KYTY_HLX_EARLY_START: the prepared id already sent with its fence (kGoFenceMagic)
	auto build_wire_frame = [](Snapshot& s, uint32_t magic) -> WireFrame {
		WireFrame f {};
		f.magic        = magic;
		f.id           = s.id;
		f.rw           = s.dims[kColor][0];
		f.rh           = s.dims[kColor][1];
		f.ow           = std::min(s.dims[kOutput][0], g_dev.region[kOutput].w);
		f.oh           = std::min(s.dims[kOutput][1], g_dev.region[kOutput].h);
		f.jitter[0]    = s.Field<float>(0x6e8);
		f.jitter[1]    = s.Field<float>(0x6ec);
		f.mv_scale[0]  = s.Field<float>(0x6f0);
		f.mv_scale[1]  = s.Field<float>(0x6f4);
		f.frame_ms     = s.Field<float>(0x710);
		f.pre_exposure = s.Field<float>(0x714);
		if (g_hlx_reset.exchange(false)) {
			s.p[0x718] = 1u;
		}
		f.reset           = s.Field<uint8_t>(0x718);
		f.backend         = g_upscaler.load() == static_cast<int>(UpscalerKind::HlxDlss) ? 1u : 0u;
		f.camera_near     = s.Field<float>(0x71c);
		f.camera_far      = s.Field<float>(0x720);
		f.fov_y           = s.Field<float>(0x724);
		f.meters_per_unit = s.Field<float>(0x728);
		f.sharpen         = s.Field<uint8_t>(0x708);
		f.sharpness       = s.Field<float>(0x70c);
		return f;
	};
	auto cancel_prepared = [&]() {
		started_id = 0;
		if (prepared_id != 0 && g_hlx >= 0) {
			WireGo g {kGoMagic, 1u, prepared_id};
			ssize_t r;
			do {
				r = send(g_hlx, &g, sizeof(g), MSG_NOSIGNAL);
			} while (r < 0 && errno == EINTR);
		}
		prepared_id = 0;
	};
	for (;;) {
		Work w;
		{
			std::unique_lock lock(g_work_mutex);
			// Sleep indefinitely between jobs. Only an outstanding drain needs a timed retry.
			if (!g_hlx_retire.load()) {
				g_work_cv.wait(lock, [] { return !g_work.empty() || g_hlx_retire.load(); });
			} else if (g_work.empty()) {
				g_work_cv.wait_for(lock, std::chrono::milliseconds(100), [] { return !g_work.empty(); });
			}
			if (g_work.empty()) {
				lock.unlock();
				MaybeRetireHlx();
				if (g_hlx < 0) prepared_id = started_id = 0;
				continue;
			}
			g_pssr_go.Clear();
			w = g_work.front();
			g_work.pop_front();
		}
		MaybeRetireHlx(); // (every notice: at 60 frames a second the wait above never times out)
		if (g_hlx < 0) prepared_id = started_id = 0;
		if (w.start) {
			// KYTY_HLX_EARLY_START: the boundary's job is submitted. The helper, which pre-recorded this frame (PREP),
			// gets the job's fence and submits now, its job waiting for the fence on the GPU; the Go at the boundary is
			// then not needed. Otherwise nothing changes: the Go follows when the boundary is reached.
			bool sent = false;
			if (g_start_ok.load(std::memory_order_relaxed) && prepared_id == w.id && started_id != w.id && g_hlx >= 0 &&
			    GetMode() == Mode::Hlx) {
				WireGo  g {kGoFenceMagic, 0u, w.id};
				iovec   iov {&g, sizeof(g)};
				char    ctl[CMSG_SPACE(sizeof(int))] {};
				msghdr  m {};
				m.msg_iov        = &iov;
				m.msg_iovlen     = 1;
				m.msg_control    = ctl;
				m.msg_controllen = sizeof(ctl);
				cmsghdr* c       = CMSG_FIRSTHDR(&m);
				c->cmsg_level    = SOL_SOCKET;
				c->cmsg_type     = SCM_RIGHTS;
				c->cmsg_len      = CMSG_LEN(sizeof(int));
				std::memcpy(CMSG_DATA(c), &w.start_fd, sizeof(int));
				ssize_t r;
				do {
					r = sendmsg(g_hlx, &m, MSG_NOSIGNAL);
				} while (r < 0 && errno == EINTR);
				sent = r == static_cast<ssize_t>(sizeof(g));
			}
			close(w.start_fd);
			if (sent && EarlyReleaseWanted()) {
				// The helper submits at once and notes it: release the boundary's rest now, so the whole chain (the
				// title's job, the helper's job waiting for it, the rest waiting for the helper's) is queued in the
				// kernel before the GPU gets there. Only the note is taken (MSG_PEEK first); anything else stays for the
				// boundary's turn. 20 ms at most: the note normally follows within a fraction of a millisecond.
				pollfd pf {g_hlx, POLLIN, 0};
				if (poll(&pf, 1, 20) == 1) {
					WireSubmitted note {};
					const ssize_t got = recv(g_hlx, &note, sizeof(note), MSG_PEEK | MSG_DONTWAIT);
					if (got == static_cast<ssize_t>(sizeof(note)) && note.magic == kSubmittedMagic && note.id == w.id) {
						(void)recv(g_hlx, &note, sizeof(note), MSG_DONTWAIT);
						std::shared_ptr<Snapshot> early;
						{
							std::lock_guard g(g_mutex);
							if (auto it = g_inflight.find(w.id); it != g_inflight.end()) early = it->second;
						}
						if (early != nullptr && early->gated && EarlyRelease(*early)) {
							early->released_early = true;
						}
					}
				}
			}
			if (sent) {
				started_id = w.id;
				if (++g_early_started <= 2 || g_early_started % 3000 == 0) {
					LogJson("{\"event\":\"hlx_early_start\",\"invocation\":%llu,\"started\":%llu}", static_cast<unsigned long long>(w.id),
					        static_cast<unsigned long long>(g_early_started));
				}
			}
			continue;
		}
		if (w.prepare_only) {
			// Translate-time hint: pre-record the helper's commands while the GPU renders the 3D scene.
			// Keep at most one prepared frame at a time and skip first-frame/switch initialization.
			if (prepared_id != 0 || g_hlx < 0 || !g_hlx_healthy.load() || GetMode() != Mode::Hlx) continue;
			std::shared_ptr<Snapshot> s;
			PssrFgOffer fg;
			{
				std::lock_guard g(g_mutex);
				auto it = g_inflight.find(w.id);
				if (it == g_inflight.end()) continue;
				s = it->second;
				if (s->stage == kPssrStage && s->fg_set >= 0 && FgTrackerGoWanted()) fg = MatchFgOfferLocked(*s);
			}
			if (!s->gated) continue;
			const uint32_t want_backend = g_upscaler.load() == static_cast<int>(UpscalerKind::HlxDlss) ? 1u : 0u;
			if (static_cast<int>(want_backend) != g_hlx_backend.load()) continue;
			WireFrame f = build_wire_frame(*s, kPrepMagic);
			ssize_t   sent;
			do {
				sent = send(g_hlx, &f, sizeof(f), MSG_NOSIGNAL);
			} while (sent < 0 && errno == EINTR);
			if (sent == sizeof(f)) {
				prepared_frame = f;
				prepared_id = s->id;
				// Only DLSS KHL1. KHL2 needs same-frame scalar validation after EOP.
				const bool offer = s->fg_set < 0 ? TrackerGoWanted() : fg.generation && !f.reset;
				if (offer && s->stage == kPssrStage && f.backend == 1 && !s->res[kExposure].present &&
				    !s->capture && !s->compute_ring && !PssrVerifying() && !PssrSamples()) {
					std::lock_guard lock(g_work_mutex);
					if (g_work.empty()) g_pssr_go.Arm(s->id, g_hlx.load(), fg);
				}
			}
			continue;
		}
		std::shared_ptr<Snapshot> s;
		{
			std::lock_guard g(g_mutex);
			auto it = g_inflight.find(w.id);
			if (it == g_inflight.end()) {
				continue;
			}
			s = it->second;
			g_inflight.erase(it);
		}
		if (s->fg_set >= 0 && s->stage != 5 && !(s->stage == kPssrStage && PssrVerify())) {
			FgComplete(s->fg_set, w.reached);
		}
		if (!s->gated) {
			if (w.id <= 4 || w.id % 600 == 0) {
				LogJson("{\"event\":\"framegen_boundary\",\"invocation\":%llu,\"reached\":%d,\"set\":%d,\"render\":[%u,%u],"
				        "\"near\":%.6g,\"far\":%.6g,\"fov\":%.6g,\"frame_ms\":%.4g,\"mv_scale\":[%.6g,%.6g],\"jitter\":[%.4g,%.4g]}",
				        static_cast<unsigned long long>(w.id), w.reached ? 1 : 0, s->fg_set, s->dims[kDepth][0], s->dims[kDepth][1],
				        s->Field<float>(0x71c), s->Field<float>(0x720), s->Field<float>(0x724), s->Field<float>(0x710),
				        s->Field<float>(0x6f0), s->Field<float>(0x6f4), s->Field<float>(0x6e8), s->Field<float>(0x6ec));
			}
			continue;
		}
		// A live switch after a successful tracker send cannot abandon the reply.
		const Mode mode = w.sent_go ? Mode::Hlx : GetMode();
		if (!w.reached || (s->stage == 5 && (!g_hlx_healthy.load() || mode != Mode::Hlx))) {
			if (prepared_id == s->id) cancel_prepared();
			if (StrictTemporal() || s->stage == kPssrStage || s->stage == 5) g_hlx_reset.store(true);
			LogJson("{\"event\":\"fallback\",\"invocation\":%llu,\"why\":\"boundary_not_reached\"}", static_cast<unsigned long long>(w.id));
			if (!s->released_early) Release(*s, false); // (released early: its rest is on the GPU already)
			continue;
		}
		if (s->stage == kPssrStage && Loader::GtaPssr::Enabled()) {
			static std::atomic<bool> logged_first_pack {false};
			if (PssrSamples() || !logged_first_pack.exchange(true, std::memory_order_relaxed)) {
				LogJson(R"({"event":"pssr_pack_eop","id":%llu,"source":%llu,"formats":[%u,%u,%u],"exposure_bound":%d,"auto_exposure":%d})",
				        (unsigned long long)s->id, (unsigned long long)s->source_id, g_dev.region[kColor].format,
				        g_dev.region[kDepth].format, g_dev.region[kMotion].format, s->res[kExposure].present,
				        (g_layout_flags.load(std::memory_order_relaxed) & Temporal::kAutoExposure) ? 1 : 0);
			}
			if (s->res[kExposure].present) {
				// The scalar mapping was measured on replicated RGBA. Validate the actual
				// same-frame source after the pack EOP before letting FSR consume X.
				float x[4];
				std::memcpy(x, g_dev.control.cpu + kControlSize + (w.id % kSlots) * kSampleStride + 3072, sizeof(x));
				if (!std::isfinite(x[0]) || x[0] <= 0 || x[1] != x[0] || x[2] != x[0] || x[3] != x[0]) {
					if (prepared_id == s->id) cancel_prepared();
					LogJson(R"({"event":"fallback","invocation":%llu,"why":"exposure_value"})", (unsigned long long)w.id);
					g_hlx_reset.store(true);
					Release(*s, false);
					continue;
				}
			}
		}
		if (w.id <= 2) {
			// For tools/verify_contract.py --log: decoded from the descriptors the named jobs were verified with.
			std::string list;
			for (unsigned i = 0; i < kResCount; i++) {
				const auto& r = s->res[i];
				char        buf[320];
				std::snprintf(buf, sizeof(buf),
				              "%s{\"name\":\"%s\",\"present\":%s,\"gpu_va\":\"0x%llx\",\"size\":[%u,%u],\"format\":%u,\"tile\":%u,\"dcc\":%d,"
				              "\"write_compress\":%d,\"words\":[%u,%u,%u,%u,%u,%u,%u,%u]}",
				              i ? "," : "", kNames[i], r.present ? "true" : "false", static_cast<unsigned long long>(r.t.Base40()),
				              r.t.Width5() + 1u, r.t.Height5() + 1u, static_cast<unsigned>(r.t.Format()), static_cast<unsigned>(r.t.TileMode()),
				              r.t.MetaCompress() ? 1 : 0, r.t.WriteCompress() ? 1 : 0, r.t.fields[0], r.t.fields[1], r.t.fields[2],
				              r.t.fields[3], r.t.fields[4], r.t.fields[5], r.t.fields[6], r.t.fields[7]);
				list += buf;
			}
			LogJson("{\"event\":\"resources\",\"invocation\":%llu,\"resources\":[%s]}", static_cast<unsigned long long>(w.id), list.c_str());
		}
		if (mode != Mode::Hlx && dumped < dump_count && (w.id == 1 || w.id % dump_every == 0)) {
			dumped++;
			for (unsigned i = 0; i < kResCount; i++) {
				if (i != kExposure) {
					Dump(*s, i);
				}
			}
		}
		if (w.id <= 4 || w.id % 600 == 0) {
			LogJson("{\"event\":\"camera\",\"invocation\":%llu,\"near\":%.6g,\"far\":%.6g,\"fov\":%.6g,\"meters\":%.6g,\"sharpen\":%u,\"sharpness\":%.4g}",
			        static_cast<unsigned long long>(w.id), s->Field<float>(0x71c), s->Field<float>(0x720), s->Field<float>(0x724),
			        s->Field<float>(0x728), s->Field<uint8_t>(0x708), s->Field<float>(0x70c));
			LogJson("{\"event\":\"boundary\",\"invocation\":%llu,\"mode\":\"%s\",\"render\":[%u,%u],\"output\":[%u,%u],\"jitter\":[%.6g,%.6g],"
			        "\"mv_scale\":[%.6g,%.6g],\"pre_exposure\":%.6g,\"reset\":%d,\"frame_ms\":%.4g}",
			        static_cast<unsigned long long>(w.id), ModeName(mode), s->Field<uint32_t>(0x6f8), s->Field<uint32_t>(0x6fc),
			        s->Field<uint32_t>(0x700), s->Field<uint32_t>(0x704), s->Field<float>(0x6e8), s->Field<float>(0x6ec),
			        s->Field<float>(0x6f0), s->Field<float>(0x6f4), s->Field<float>(0x714), s->Field<uint8_t>(0x718),
			        s->Field<float>(0x710));
		}
		if (mode == Mode::Hlx) {
			static double   sum_rt = 0, sum_gpu = 0, sum_hlx = 0, max_rt = 0;
			static unsigned n = 0, win_n = 0, failures = 0;
			const bool measure = UpscalerDiagnosticsWanted();
			const double    t0 = MonoSec(); // elapsed time is needed even on a failed frame
			// A prepared job already owns its exact parameters. Rebuilding
			// would also consume any reset requested after PREP for the next job.
			const uint32_t backend = g_upscaler.load() == static_cast<int>(UpscalerKind::HlxDlss) ? 1u : 0u;
			// An accepted GO owns this exact PREP until Done, even across a live request.
			const bool prepared = w.sent_go || (prepared_id == s->id && prepared_frame.backend == backend && g_hlx >= 0 &&
			                      static_cast<int>(backend) == g_hlx_backend.load());
			const WireFrame f = prepared ? prepared_frame : build_wire_frame(*s, kFrameMagic);
			WireDone        d {};
			const bool      first      = static_cast<int>(f.backend) != g_hlx_backend.load();
			// An in-place live resize (KYTY_GTA_LIVE_INPLACE): HLX DLSS re-creates its NGX feature at the first frame of the
			// new size, which can take as long as a start. That one frame gets the start's window.
			uint32_t        slow_armed = g_hlx_slow_size.load(std::memory_order_acquire);
			const bool      resized    = !first && slow_armed != 0 && slow_armed == LiveGuard::PackSize(f.rw, f.rh) &&
			                     g_hlx_slow_size.compare_exchange_strong(slow_armed, 0u, std::memory_order_acq_rel);
			const bool      slow       = first || resized;
			const bool      use_go     = prepared;
			const bool      started    = w.sent_go || (use_go && started_id == s->id); // KYTY_HLX_EARLY_START: already submitted
			if (!use_go && prepared_id != 0) cancel_prepared();
			if (use_go) prepared_id = 0;
			started_id = 0;
			if (first) {
				LogJson("{\"event\":\"hlx_startup\",\"phase\":\"first_game_frame\",\"invocation\":%llu}",
				        static_cast<unsigned long long>(f.id));
			}
			auto    io = [](ssize_t r) { return r; };
			ssize_t sent;
			bool    ok = false;
			bool send_ok = true;
			int io_errno = 0;
			ssize_t last_got = 1;
			if (started) {
				ok = true; // its note and Done come on the socket as usual
			} else if (use_go) {
				WireGo go {kGoMagic, 0u, s->id};
				do {
					sent = send(g_hlx, &go, sizeof(go), MSG_NOSIGNAL);
				} while (sent < 0 && errno == EINTR);
				ok = sent == sizeof(go);
				send_ok = ok;
				if (!ok) io_errno = sent < 0 ? errno : 0;
			} else {
				do {
					sent = g_hlx >= 0 ? send(g_hlx, &f, sizeof(f), MSG_NOSIGNAL) : -1;
				} while (sent < 0 && errno == EINTR);
				ok = sent == sizeof(f);
				send_ok = ok;
				if (!ok) io_errno = sent < 0 ? (g_hlx < 0 ? EBADF : errno) : 0;
			}
			// The first frame of a network (start, or a switch: the history reset) builds its pipelines and, for
			// HLX DLSS, its NGX feature: seconds once. Every other frame keeps the 0.5 s limit.
			if (slow) {
				timeval slow_tv {15, 0};
				setsockopt(g_hlx, SOL_SOCKET, SO_RCVTIMEO, &slow_tv, sizeof(slow_tv));
			}
			bool released_early = s->released_early; // KYTY_HLX_EARLY_START: already at the helper's note
			while (ok) { // a late reply to an abandoned frame is skipped by id; EINTR is retried, the timeout is not
				ssize_t got;
				do {
					got = io(recv(g_hlx, &d, sizeof(d), 0));
				} while (got < 0 && errno == EINTR);
				last_got = got;
				if (got < 0) io_errno = errno;
				// KYTY_HLX_EARLY_RELEASE: the helper submitted this frame's job: its rest goes now and waits on the GPU.
				if (got == static_cast<ssize_t>(sizeof(WireSubmitted)) && d.magic == kSubmittedMagic) {
					if (EarlyStartOn() && (d.status & 2) != 0 && !g_start_ok.exchange(true)) {
						LogJson("{\"event\":\"hlx_early_start_ready\"}");
					}
					if (d.id == s->id && !released_early && EarlyRelease(*s)) {
						released_early = true;
					}
					continue;
				}
				ok = WireDoneSize(got) && d.magic == kDoneMagic;
				if (ok && got != static_cast<ssize_t>(sizeof(d))) d.gpu_ts_begin = d.gpu_ts_end = 0;
				if (!ok || d.id >= s->id) break;
			}
			ok              = ok && d.id == s->id && d.status == 0;
			if (slow) {
				timeval normal {0, 500000};
				setsockopt(g_hlx, SOL_SOCKET, SO_RCVTIMEO, &normal, sizeof(normal));
				if (first) LogJson("{\"event\":\"hlx_startup\",\"phase\":\"first_game_result\",\"ok\":%d}", ok ? 1 : 0);
			}
			if (resized) {
				LogJson("{\"event\":\"live_inplace\",\"phase\":\"first_frame\",\"ok\":%d,\"render\":[%u,%u],\"output\":[%u,%u],\"reset\":%u,\"ms\":%.1f}",
				        ok ? 1 : 0, f.rw, f.rh, f.ow, f.oh, unsigned(f.reset), (MonoSec() - t0) * 1e3);
			}
			// On tracker dispatch the worker can wake well after GO. Include
			// that overlap in the round trip, and sample before diagnostic work.
			const double received = ok && (measure || w.eop_seen != 0) ? MonoSec() : 0.0;
			const double rt = measure && ok ? (received - (w.sent_go ? w.eop_seen : t0)) * 1e3 : 0.0;
			if (ok) {
				// Ready means a completed frame, not merely a request sent to the helper.
				g_hlx_backend.store(static_cast<int>(f.backend));
                if (first) LogJson(R"({"event":"live_backend_result","backend":%u,"reset":%u,"render":[%u,%u],"output":[%u,%u],"mono":%.6f})",
                    f.backend,unsigned(f.reset),f.rw,f.rh,f.ow,f.oh,MonoSec());
				if (d.gpu_ms_hlx > 0) {
					g_last_hlx_ms = d.gpu_ms_hlx;
					Libs::Graphics::PerformanceOverlayRecordHelixGpuMs(d.gpu_ms_hlx, d.gpu_ms_total);
				}
				if (StallWanted()) {
					if (s->stage == kPssrStage) {
						std::lock_guard lock(g_mutex);
						g_pssr_time[s->id % kSlots] = {s->id, d.gpu_ts_begin, d.gpu_ts_end,
						    (t0 - w.eop_seen) * 1e3, (received - w.eop_seen) * 1e3, prepared, w.sent_go};
					} else {
						g_hlx_job_ts[s->id % kSlots] = {d.gpu_ts_begin, d.gpu_ts_end};
					}
				}
                if (s->stage == 5 && f.rw && f.rh && f.ow && f.oh &&
                    f.rw <= 65535 && f.rh <= 65535 && f.ow <= 65535 && f.oh <= 65535) {
                    const uint64_t packed = (uint64_t(f.rw) << 48) | (uint64_t(f.rh) << 32) |
                                            (uint64_t(f.ow) << 16) | uint64_t(f.oh);
                    if (g_completed_composite_size.load(std::memory_order_relaxed) != packed) {
                        g_completed_composite_size.store(packed, std::memory_order_release);
                        LogJson("{\"event\":\"menu_resolution\",\"render\":[%u,%u],\"output\":[%u,%u]}", f.rw, f.rh, f.ow, f.oh);
                    }
                }
				if (measure) {
					n++;
					win_n++;
					sum_rt += rt;
					sum_gpu += d.gpu_ms_total;
					sum_hlx += d.gpu_ms_hlx;
					max_rt = std::max(max_rt, rt);
				}
			} else if (measure) {
				failures++;
			}
			if (measure && (!ok || n == 1 || win_n >= 300)) {
				LogJson("{\"event\":\"hlx\",\"invocation\":%llu,\"ok\":%d,\"frames\":%u,\"failures\":%u,\"roundtrip_ms_mean\":%.3f,"
				        "\"roundtrip_ms_max\":%.3f,\"gpu_ms_total_mean\":%.3f,\"gpu_ms_hlx_mean\":%.3f,\"render\":[%u,%u],\"output\":[%u,%u]}",
				        static_cast<unsigned long long>(s->id), ok ? 1 : 0, win_n, failures, win_n ? sum_rt / win_n : 0.0, max_rt,
				        win_n ? sum_gpu / win_n : 0.0, win_n ? sum_hlx / win_n : 0.0, f.rw, f.rh, f.ow, f.oh);
				if (ok) {
					sum_rt = sum_gpu = sum_hlx = max_rt = 0;
					win_n                              = 0;
				}
			}
			if (!ok) {
				const long avail = MemAvailableMiB();
				const char* why = !send_ok ? "send" :
                    last_got < 0 ? (io_errno == EAGAIN || io_errno == EWOULDBLOCK ? "timeout" : "recv_error") :
                    last_got == 0 ? "closed" :
                    !WireDoneSize(last_got) || d.magic != kDoneMagic ? "bad_reply" :
                    d.id != s->id ? "other_frame" : "status";
                LogJson("{\"event\":\"hlx_failed\",\"invocation\":%llu,\"available_mib\":%ld,\"why\":\"%s\",\"errno\":%d,\"status\":%d,"
                        "\"reply_id\":%llu,\"waited_ms\":%.1f,\"limit_ms\":%d}",
                        static_cast<unsigned long long>(s->id), avail, why, io_errno, static_cast<int>(d.status),
                        static_cast<unsigned long long>(d.id), (MonoSec()-t0)*1e3, slow ? 15000 : 500);
				if (avail >= 0 && avail < 200) {
					std::lock_guard lock(g_up_note_mutex);
					g_up_note = std::string(UpscalerName(static_cast<UpscalerKind>(g_upscaler.load()))) +
					            " stopped: the system ran out of memory. Game FSR3 is running; select it again to retry.";
				}
				g_hlx_reset.store(true);
				g_hlx_healthy.store(false); // FSR3 runs again from the next invocation on
				g_hlx_good.store(0);
				RequestHlxRetirement();  // and the helper's memory goes
			} else if (g_hlx_good.fetch_add(1) + 1 >= 180 && s->stage != kPssrStage) {
				PoolDemoteAsync(); // FSR3's working memory has been idle for ~3 s
			}
			if (!ok && s->stage == kPssrStage) {
				std::fprintf(stderr, "[native PSSR] helper failed for %llu, writing spatial output\n",
				             static_cast<unsigned long long>(s->source_id));
			}
			if (ok && !released_early && s->capture) SaveCrops(*s);
			if (!released_early) {
				Release(*s, ok); // not ok: the unpack is skipped and the title's own FSR3 output stays
			} else if (!ok) {
				// Released early, then the helper's job failed or never answered: this frame shows what the output holds.
				g_early_failed++;
				LogJson("{\"event\":\"hlx_early_release_failed_frame\",\"invocation\":%llu}", static_cast<unsigned long long>(s->id));
			}
			if (ok && w.sent_go && s->fg_set >= 0) {
				static bool noted = false; // sole worker, after gate release
				if (!noted) {
					noted = true;
					std::fprintf(stderr, "[native PSSR] FG tracker GO matched Done id=%llu set=%d\n",
					             static_cast<unsigned long long>(s->id), s->fg_set);
				}
			}
			if ((ImageProbeWanted() || PssrSamples() || (Loader::GtaPssr::Enabled() && first)) && s->source_id &&
			    (s->stage == 5 || s->stage == kPssrStage)) {
				LogJson(R"({"event":"temporal_done","id":%llu,"source":%llu,"route":"%s","backend":%u,"render":[%u,%u],"output":[%u,%u],)"
				        R"("jitter":[%.8g,%.8g],"mv":[%.5g,%.5g],"pre":%.7g,"ms":%.4f,"reset":%u,"flags":%u,"early_guides":%d,)"
				        R"("camera":[%.6g,%.6g,%.6g],"live_cam":%d,)"
				        R"("predicted":%d,"reused":%d,"mask":%d,"filtered":%d,"prepared":%d,"early_release":%d,"ok":%d,)"
				        R"("gpu_ms":%.4f,"gpu_total_ms":%.4f,"gpu_sample":%d,"rt_ms":%.4f})",
				        static_cast<unsigned long long>(f.id), static_cast<unsigned long long>(s->source_id),
				        s->stage == 5 ? "composite" : "pssr", f.backend, f.rw, f.rh, f.ow, f.oh, f.jitter[0], f.jitter[1],
				        f.mv_scale[0], f.mv_scale[1], f.pre_exposure, f.frame_ms, unsigned(f.reset), g_layout_flags.load(), s->early_guides,
				        f.camera_near, f.camera_far, f.fov_y, s->live_camera ? 1 : 0,
				        s->predicted, s->reused, s->res[kReactive].present, s->filtered, prepared, released_early, ok, d.gpu_ms_hlx,
				        d.gpu_ms_total, d.gpu_ts_end > d.gpu_ts_begin, rt);
			}
			if (StallWanted() && s->id > 8 && s->stage != kPssrStage) { // a frame 8 boundaries back has long resumed: its whole stall
				static double   sum_stall = 0, max_stall = 0;
				static double   sum_before = 0, max_before = 0, sum_job = 0, sum_after = 0, max_after = 0;
				static unsigned stalls = 0, splits = 0;
				auto*           p         = reinterpret_cast<volatile uint64_t*>(g_dev.control.cpu + kStamps + ((s->id - 8) % kSlots) * 16u);
				const uint64_t  a = p[0], b = p[1];
				p[0] = 0;
				p[1] = 0;
				auto&          job = g_hlx_job_ts[(s->id - 8) % kSlots];
				const uint64_t j0 = job[0], j1 = job[1];
				job = {0, 0};
				if (a != 0 && b > a && b - a < 100000000ull) {
					const double ms = static_cast<double>(b - a) * 1e3 / 100e6; // 100 MHz GPU clock (BC-250)
					sum_stall += ms;
					max_stall = std::max(max_stall, ms);
					// The helper's job lies inside the stall on the same clock (RELEASE_MEM / COPY_DATA timestamps): before
					// = boundary end -> job start, after = job end -> the title's frame resumes.
					if (j0 > a && j1 >= j0 && b > j1) {
						const double before = static_cast<double>(j0 - a) * 1e3 / 100e6;
						const double after  = static_cast<double>(b - j1) * 1e3 / 100e6;
						sum_before += before;
						sum_after += after;
						sum_job += static_cast<double>(j1 - j0) * 1e3 / 100e6;
						max_before = std::max(max_before, before);
						max_after  = std::max(max_after, after);
						splits++;
					}
					if (++stalls % 300 == 0) {
						const double n = splits != 0 ? static_cast<double>(splits) : 1.0;
						LogJson("{\"event\":\"hlx_stall\",\"invocation\":%llu,\"stall_ms_mean\":%.3f,\"stall_ms_max\":%.3f,\"hlx_gpu_ms_last\":%.3f,"
						        "\"split\":%u,\"before_ms_mean\":%.3f,\"before_ms_max\":%.3f,\"job_ms_mean\":%.3f,\"after_ms_mean\":%.3f,"
						        "\"after_ms_max\":%.3f}",
						        static_cast<unsigned long long>(s->id), sum_stall / 300, max_stall, static_cast<double>(d.gpu_ms_hlx), splits,
						        sum_before / n, max_before, sum_job / n, sum_after / n, max_after);
						sum_stall = max_stall = 0;
						sum_before = max_before = sum_job = sum_after = max_after = 0;
						splits = 0;
					}
				}
			}
			continue;
		}
		Release(*s, mode == Mode::Roundtrip || mode == Mode::Passthrough);
	}
}
void StartWorker() {
	static std::once_flag once;
	std::call_once(once, [] { std::thread(Worker).detach(); });
}

} // namespace

namespace {
// The title's render-resolution controller (Yotei: 16 levels (w, h) in rodata and the renderer's fixed-level
// override), from the profile. Without one nothing is written and presets stay the game's dynamic resolution.

// Automatic mode (KYTY_UPSCALER=auto, the launcher's default for a game whose profile has a supported route): the
// game's own upscaler runs until the runtime self-check has passed (RuntimeVerified), then HLX FSR 4 (or
// KYTY_UPSCALER_AUTO=hlx_dlss_e) and the requested frame generation start by themselves.
std::atomic<bool> g_auto {false};
std::atomic<int>  g_auto_upscaler {static_cast<int>(UpscalerKind::Hlx)};
std::atomic<int>  g_auto_framegen {0};
// KYTY_FRAMEGEN=auto: FSR 3 2x paces the title at half the refresh rate, so it starts only for a title that stays
// below kFgAutoBelowFps real frames a second with its upscaler running (a 60 FPS title keeps its own frames).
std::atomic<bool> g_fg_when_slow {false};
std::atomic<int>  g_fg_changes {0}; // SetFrameGen calls: a choice in the menu ends the automatic watch
constexpr double  kFgAutoBelowFps = 50.0;

// The per-game profile of the frontend (SharpEmu bridge) passes KYTY_UPSCALER=game|hlx_fsr4 and
// KYTY_UPSCALE_PRESET=dynamic|dlaa|quality|balanced|performance|ultra_performance. KYTY_NATIVE_UPSCALER=hlx and
// KYTY_NATIVE_UPSCALER_DRS_INDEX (experiment launcher) override. Nothing is written by Kyty.
void LoadSettings() {
	if (const char* u = std::getenv("KYTY_UPSCALER")) {
		g_upscaler = std::strcmp(u, "hlx_fsr4") == 0        ? static_cast<int>(UpscalerKind::Hlx)
		             : std::strcmp(u, "hlx_dlss_e") == 0    ? static_cast<int>(UpscalerKind::HlxDlss)
		             : std::strcmp(u, "hlx_fsr4_full") == 0 ? static_cast<int>(UpscalerKind::HlxFull)
		                                                    : static_cast<int>(UpscalerKind::Game);
		if (std::strcmp(u, "auto") == 0) {
			g_auto = true;
			const char* a = std::getenv("KYTY_UPSCALER_AUTO");
			g_auto_upscaler = a != nullptr && std::strcmp(a, "hlx_dlss_e") == 0      ? static_cast<int>(UpscalerKind::HlxDlss)
			                  : a != nullptr && std::strcmp(a, "hlx_fsr4_full") == 0 ? static_cast<int>(UpscalerKind::HlxFull)
			                                                                         : static_cast<int>(UpscalerKind::Hlx);
		}
		// HLX FSR 4 Full without its DLL (a HelixSR release or import without it): HLX FSR 4, which takes the same inputs.
		for (auto* a: {&g_upscaler, &g_auto_upscaler}) {
			if (a->load() == static_cast<int>(UpscalerKind::HlxFull) && HlxFullMissing()) {
				a->store(static_cast<int>(UpscalerKind::Hlx));
				LogJson("{\"event\":\"settings\",\"hlx_full_missing\":\"dlls/hlx-full\",\"upscaler\":\"HLX FSR 4\"}");
			}
		}
	}
	if (const char* o = std::getenv("KYTY_UPSCALE_OUTPUT")) { // 2160 (or native) | 1800 | 1440 | 1080: HLX's output resolution
		const int h = std::atoi(o);
		g_output_h  = (h == 1800 || h == 1440 || h == 1080) ? h : 0;
	}
	if (EnvMode() == Mode::Hlx) g_upscaler = static_cast<int>(UpscalerKind::Hlx);
	if (const char* p = std::getenv("KYTY_UPSCALE_PRESET")) {
		static const char* const kKeys[] = {"dynamic", "dlaa", "ultra_quality", "quality", "balanced", "performance", "ultra_performance"};
		static_assert(std::size(kKeys) == static_cast<size_t>(Preset::Custom));
		for (int i = 0; i < static_cast<int>(std::size(kKeys)); i++) {
			if (std::strcmp(p, kKeys[i]) == 0) {
				g_preset = i;
				g_level  = PresetLevel(static_cast<Preset>(i));
			}
		}
	}
	if (const char* f = std::getenv("KYTY_FRAMEGEN")) { // per-game profile: off | fsr3 | auto | fsr3_dynamic | mako | mako_dynamic
		g_framegen = std::strcmp(f, "fsr3") == 0 || std::strcmp(f, "auto") == 0 ? static_cast<int>(FrameGenMode::Fsr3)
		             : std::strcmp(f, "mako") == 0 ? static_cast<int>(FrameGenMode::Mako)
		             : std::strcmp(f, "mako_dynamic") == 0 ? static_cast<int>(FrameGenMode::MakoDynamic)
		             : std::strcmp(f, "lsfg") == 0 ? static_cast<int>(FrameGenMode::Lsfg)
		             : std::strcmp(f, "fsr3_dynamic") == 0                      ? static_cast<int>(FrameGenMode::Fsr3Dynamic)
		                                                                        : 0;
		g_fg_when_slow = std::strcmp(f, "auto") == 0;
		if (PssrRouteFg(FrameGenMode(g_framegen.load()))) g_pssr_fg_backend.store(g_framegen.load(), std::memory_order_relaxed);
	}
	if (const char* v = std::getenv("KYTY_NATIVE_UPSCALER_DRS_INDEX")) {
		const int l = std::atoi(v);
		if (l >= 0 && l <= kLevelLowest) {
			g_level  = l;
			g_preset = static_cast<int>(Preset::Custom);
			for (int p = 1; p < static_cast<int>(Preset::Custom); p++) {
				if (PresetLevel(static_cast<Preset>(p)) == l) g_preset = p;
			}
		}
	}
	if (Prof().taa_dynamic_framegen_only && g_framegen.load() == static_cast<int>(FrameGenMode::Fsr3)) {
		g_framegen = static_cast<int>(FrameGenMode::Fsr3Dynamic);
	}
	// A preset alone cannot move the title's render size: without the plan the composite route stays off and the
	// title's own TAA runs, which used to be invisible.
	if (const char* preset = std::getenv("KYTY_UPSCALE_PRESET"); preset != nullptr && preset[0] != 0) {
		const char* plan = std::getenv("KYTY_RENDER_PRESET_PATCH");
		if (plan == nullptr || plan[0] == 0) {
			LogJson("{\"event\":\"preset_patch_mismatch\",\"why\":\"patch absent\",\"preset\":\"%s\",\"level\":%d,"
			        "\"effect\":\"composite route off, title TAA\"}", preset, g_level.load());
		}
	}
	g_base_launch_h = LevelSize(g_level.load()).second;
	if (!Prof().drs && !Prof().taa_startup_presets && !StepsTitle()) { // otherwise the title keeps its own dynamic resolution
		if (g_level.load() >= 0 || g_preset.load() != static_cast<int>(Preset::Dynamic)) {
			LogJson("{\"event\":\"settings\",\"preset_ignored\":\"%s\",\"why\":\"render-resolution controller not mapped for this executable\"}",
			        PresetName(static_cast<Preset>(g_preset.load())));
		}
		g_level    = -1;
		g_preset   = static_cast<int>(Preset::Dynamic);
		g_output_h = 0;
	}
	if (GtaFgQuality()) {
		const char* v = std::getenv("KYTY_FRAMEGEN_LIVE_LINES");
		const uint32_t lines = v == nullptr ? FgQuality::Full(FgOutputExtent().second) :
		                       !std::strcmp(v, "2160") ? 2160u : !std::strcmp(v, "1440") ? 1440u :
		                       !std::strcmp(v, "1080") ? 1080u : 0u;
		if (!FgQuality::Valid(FgOutputExtent().second, lines)) {
			g_framegen = int(FrameGenMode::Off);
			SetFgStatus("Requested FG quality is unavailable for this output. Frame generation left off.");
		} else {
			g_fg_lines = lines;
			if (g_framegen.load() != int(FrameGenMode::Off)) {
				if (!IsMako(FrameGenMode(g_framegen.load())) && !IsLsfg(FrameGenMode(g_framegen.load()))) g_framegen = int(FrameGenMode::Fsr3);
				// Launch also goes through the start guard, after the helper has acquired its memory.
				g_fg_paused = true;
			}
		}
	}
	if (g_auto.load()) g_upscaler = static_cast<int>(UpscalerKind::Game); // the game's upscaler until the self-check passes
	if (g_auto.load() || g_fg_when_slow.load()) { // frame generation starts from OnVerified
		g_auto_framegen = g_framegen.load();
		g_framegen      = static_cast<int>(FrameGenMode::Off);
	}
	LogJson("{\"event\":\"settings\",\"upscaler\":\"%s\",\"auto\":%d,\"preset\":\"%s\",\"level\":%d,\"output_h\":%d,\"framegen\":\"%s\"}",
	        UpscalerName(static_cast<UpscalerKind>(g_upscaler.load())), g_auto.load() ? 1 : 0, PresetName(static_cast<Preset>(g_preset.load())),
	        g_level.load(), g_output_h.load(),
	        FrameGenName(static_cast<FrameGenMode>(g_auto.load() ? g_auto_framegen.load() : g_framegen.load())));
}
// Writes the title's own fixed-level override every frame (game thread, at prepare_inputs). A level below the
// title's table (16+: 1792x1008 .. 768x432, same 128x72 grid) replaces level 15's entry while selected, and
// 1920x1080 is put back after. Only for an executable whose profile maps the controller.
void ApplyLevel() {
	if (!Prof().drs) return;
	static int  patched = 15;
	auto*       entry   = reinterpret_cast<volatile uint32_t*>(Prof().drs_table + 15 * 8);
	auto*       over    = reinterpret_cast<volatile int32_t*>(Prof().drs_override);
	int         level   = g_level.load(std::memory_order_relaxed);
    if (const int requested=g_yotei_live_level.load(std::memory_order_acquire); requested>=0) level=requested;
	// The table is the 4K output's; another output (1080p through resolution detection) keeps the game's choice
	// until its own table is mapped.
	const uint32_t out = g_last_output.load(std::memory_order_relaxed);
	if (out != ((3840u << 16u) | 2160u)) {
		static bool told = false;
		if (out != 0 && level >= 0 && !told) {
			told = true;
			LogJson("{\"event\":\"drs_level\",\"skipped\":\"output %ux%u: presets are mapped for 3840x2160 output\"}", out >> 16u, out & 0xffffu);
		}
		level = -1;
	}
	const int entry15 = level > 15 ? level : 15;
	if (entry15 != patched) {
		const auto size = LevelSize(entry15);
		entry[0]        = size.first;
		entry[1]        = size.second;
		patched         = entry15;
	}
	const int want = level < 0 ? -1 : std::min(level, 15);
	if (*over != want) {
		const auto size = LevelSize(level);
		LogJson("{\"event\":\"drs_level\",\"was\":%d,\"now\":%d,\"level\":%d,\"size\":[%u,%u]}", *over, want, level, size.first,
		        size.second);
		*over = want;
	}
}
} // namespace

const char* PresetName(Preset p) {
	switch (p) {
		case Preset::Dynamic: return "Dynamic (game)";
		case Preset::Dlaa: return "DLAA (native)";
		case Preset::UltraQuality: return "Ultra Quality";
		case Preset::Quality: return "Quality";
		case Preset::Balanced: return "Balanced";
		case Preset::Performance: return "Performance";
		case Preset::UltraPerformance: return "Ultra Performance";
		case Preset::Custom: return "Custom";
		default: return "?";
	}
}
const char* UpscalerName(UpscalerKind u) {
	// (The title's own upscaler: its FSR3, or its TAA for a taa_paths_v1 profile.)
	if (u == UpscalerKind::HlxFull) return "HLX FSR 4 Full";
	return u == UpscalerKind::Hlx ? "HLX FSR 4" : u == UpscalerKind::HlxDlss ? "HLX DLSS (Model E)" : Prof().taa ? "Game TAA" : "Game FSR3";
}
bool UpscalerAvailable(UpscalerKind u) {
	return u != UpscalerKind::HlxFull || !HlxFullMissing();
}
// ---- Live changes on the base-console PSSR titles (session only) ----
// The upscaler: the running helper serves one network, so it is retired and the next PSSR packet starts the other one; the
// plain stand-in covers the seconds between. The resolution: the title's own controller, pinned to another step (Ghost
// of Yotei: ApplyLevel; Marvel's Wolverine: RenderStepTable, the game's own fixed path).
std::atomic<int>      g_base_next {-1};     // UpscalerKind to start once the running helper is gone
std::atomic<int>      g_base_back {-1};     // the one to return to if that start fails
std::atomic<uint32_t> g_base_want_h {0};    // a requested render height the packets have not shown yet
std::atomic<double>   g_base_want_until {0};
std::atomic<uint32_t> g_base_launch_h {0};  // the height the session started at
bool StepsTitle() { // (status 1: the game's own resolution table, or that table with a ceiling; not a one-size preset patch)
	return Loader::GtaPssr::Enabled() && !Loader::GtaPssr::IsGta() && Loader::RenderStepTable::State().status == 1;
}
bool BaseLiveSession() {
	return Loader::GtaPssr::Enabled() && !Loader::GtaPssr::IsGta() && LiveFrameGenOptIn() && GetMode() == Mode::Hlx;
}
bool BaseLiveResolution() { // (not in Wolverine's Performance mode: its smallest step is already the size for every choice)
	return BaseLiveSession() && (Prof().drs || (StepsTitle() && Loader::RenderStepTable::State().sel != 1)) && g_level.load() >= 0;
}
// Each PSSR packet: Wolverine's step for the chosen level, by its graphics mode.
void ApplySteps() {
	static bool known = false;
	static int  sent  = -1;
	if (!StepsTitle()) return;
	if (!known && g_level.load() < 0) { // the launcher's preset: the settings were read before the title was known
		static constexpr const char* kKeys[] = {"dynamic", "dlaa", "ultra_quality", "quality", "balanced", "performance", "ultra_performance"};
		const char* key = std::getenv("KYTY_UPSCALE_PRESET");
		for (int p = 1; key != nullptr && p < static_cast<int>(std::size(kKeys)); p++) {
			if (std::strcmp(key, kKeys[p]) != 0) continue;
			g_level.store(PresetLevel(static_cast<Preset>(p)));
			g_preset.store(p);
			g_base_launch_h.store(LevelSize(g_level.load()).second);
		}
	}
	known = true;
	const uint32_t h    = LevelSize(g_level.load(std::memory_order_relaxed)).second;
	const int      want = static_cast<int>(h != 0 && Loader::RenderStepTable::State().sel == 1 ? BaseLive::Performance(h) : h);
	if (want == sent || (sent < 0 && want == 0)) {
		if (want != 0) Loader::RenderStepTable::Refresh();
		return;
	}
	sent = want;
	using Kind = ::RenderResolution::Kind;
	Loader::RenderStepTable::Request(static_cast<int>(want != 0 ? Kind::Fixed : Kind::Game), want);
}
bool LiveUpscalerTarget(UpscalerKind u) {
	if (BaseLiveSession()) return u == UpscalerKind::Hlx || u == UpscalerKind::HlxDlss; // (PSSR needs one of the two)
	return u != UpscalerKind::HlxFull;
}
namespace {
// The output height presets are relative to: HLX's chosen output resolution, else the title's (4K) output.
// The title's FSR3 always outputs at the title's resolution.
int TargetHeight(UpscalerKind u, int output_h) {
	return u != UpscalerKind::Game && (output_h == 1800 || output_h == 1440 || output_h == 1080) ? output_h : 2160;
}
int PresetTargetHeight(UpscalerKind u, int output_h) {
	return TargetHeight(u, output_h);
}
// The grid level (128x72 steps from 3840x2160: the title's own table, then the same steps below it) nearest to
// each preset's ratio at `target_h` (nearest in log scale), never above the target. At 4K: DLAA 0 (3840x2160),
// Ultra Quality 7 (2944x1656, 1.30x), Quality 10 (2560x1440, 1.5x), Balanced 12 (2304x1296, 1.67x), Performance
// 15 (1920x1080, 2.0x), Ultra Performance 20 (1280x720, 3.0x). At 1440p: 10, 15, 17 (1664x936), 18, 20, 23.
int PresetLevelFor(Preset p, int target_h) {
	if (StepsTitle()) { // Wolverine's own steps
		switch (p) {
			case Preset::Dlaa: return BaseLive::LevelOf(1872);
			case Preset::UltraQuality: return BaseLive::LevelOf(1584);
			case Preset::Quality: return BaseLive::LevelOf(1440);
			case Preset::Balanced: return BaseLive::LevelOf(1296);
			case Preset::Performance:
			case Preset::UltraPerformance: return BaseLive::LevelOf(BaseLive::kWolverineLowest);
			default: return -1;
		}
	}
	if (!Prof().drs && !Prof().taa_startup_presets) return -1;
	// Static upstream patches use 2160, but our generated plans can use a smaller
	// output reference. Keep the actual plan's reference when calculating its level.
	if (Prof().taa_startup_presets) target_h = Prof().taa_preset_reference_height;
	double ratio = 0;
	switch (p) {
		case Preset::Dlaa: ratio = 1.0; break;
		case Preset::UltraQuality: ratio = 1.3; break;
		case Preset::Quality: ratio = 1.5; break;
		case Preset::Balanced: ratio = 1.7; break;
		case Preset::Performance: ratio = 2.0; break;
		case Preset::UltraPerformance: ratio = 3.0; break;
		case Preset::Custom: return g_level.load();
		default: return -1;
	}
	const int top  = (2160 - target_h) / 72; // the target itself
	int       best = top;
	double    err  = 1e9;
	for (int l = top; l <= kLevelLowest; l++) {
		const double e = std::fabs(std::log(static_cast<double>(target_h) / LevelSize(l).second / ratio));
		if (e < err - 1e-9) {
			err  = e;
			best = l;
		}
	}
	return best;
}
} // namespace
int PresetLevel(Preset p) {
	return PresetLevelFor(p, PresetTargetHeight(static_cast<UpscalerKind>(g_upscaler.load()), g_output_h.load()));
}
std::pair<uint32_t, uint32_t> LevelSize(int level) {
	if (level < 0 || level > kLevelLowest) return {0, 0};
	return {3840u - 128u * static_cast<uint32_t>(level), 2160u - 72u * static_cast<uint32_t>(level)};
}
std::pair<uint32_t, uint32_t> TargetSize() {
	const auto out = OutputSize();
	const int  h   = TargetHeight(static_cast<UpscalerKind>(g_upscaler.load()), g_output_h.load());
	if (Prof().taa_composite_hash != 0 && Prof().taa_startup_presets) {
		const auto     render = LevelSize(g_level.load());
		const uint32_t want_h = (h == 1080 || h == 1440 || h == 1800) ? static_cast<uint32_t>(h) : 2160u;
		if (render.second != 0 && want_h >= render.second) {
			return {want_h * 16u / 9u, want_h};
		}
		return {3840u, 2160u};
	}
	if (h >= 2160 || g_level.load() < 0 || out.first != 3840 || out.second != 2160) {
		return out; // the title's output (a dynamic resolution, or another output, keeps it)
	}
	return {static_cast<uint32_t>(h) * 16u / 9u, static_cast<uint32_t>(h)};
}
namespace {
uint32_t ObservedOutput() {
    // The title's TAA writes an intermediate at render size before the display composite.
    const uint32_t gta_output=GtaLiveRender::g.output_size.load(std::memory_order_acquire);
    return gta_output ? gta_output : g_last_output.load();
}
} // namespace
std::pair<uint32_t, uint32_t> OutputSize() {
	const uint32_t o = ObservedOutput();
	return o != 0 ? std::pair<uint32_t, uint32_t> {o >> 16u, o & 0xffffu} : std::pair<uint32_t, uint32_t> {3840, 2160};
}

namespace {
std::atomic<int> g_title_state {0}; // 1 this build, -1 another executable, 0 not checked yet
// On the game thread, at an AgcCbDispatch from the verified executor return address (CaptureHost): guest memory is
// mapped through DRM, so process_vm_readv cannot read it (EFAULT) and the translator must not take GemBacking's
// lock. Data only: PS5 code pages are execute-only. The first FSR3 shader record (relocated pointer to its header),
// that header's magic, and the DRS table.
void CheckTitle() {
	const TitleProfile& P = Prof();
	if (!P.usable) {
		g_title_state = -1;
		LogJson("{\"event\":\"fingerprint\",\"ok\":0,\"why\":\"%s\"}", P.why.c_str());
		return;
	}
	bool     ok    = true;
	uint64_t first = 0;
	for (const auto& c: P.fingerprint) {
		uint64_t v = 0;
		if (!Read(c.va, &v, c.bytes)) {
			g_title_state = -1;
			LogJson("{\"event\":\"fingerprint\",\"ok\":0,\"why\":\"unreadable\",\"va\":\"0x%llx\"}", static_cast<unsigned long long>(c.va));
			return;
		}
		ok    = ok && v == c.value;
		first = first == 0 ? v : first;
	}
	if (P.drs) { // the resolution controller's table must be the 128x72 grid the presets are computed for
		uint32_t table[32] {};
		if (!Read(P.drs_table, table, sizeof(table))) {
			g_title_state = -1;
			LogJson("{\"event\":\"fingerprint\",\"ok\":0,\"why\":\"resolution table unreadable\"}");
			return;
		}
		for (unsigned l = 0; l < 15 && ok; l++) {
			ok = table[l * 2] == 3840u - 128u * l && table[l * 2 + 1] == 2160u - 72u * l;
		}
		bool grid15 = false;
		for (int l = 15; l <= kLevelLowest; l++) {
			grid15 = grid15 || (table[30] == LevelSize(l).first && table[31] == LevelSize(l).second);
		}
		ok = ok && grid15;
	}
	LogJson("{\"event\":\"fingerprint\",\"ok\":%d,\"profile\":\"%s\",\"record\":\"0x%llx\",\"checks\":%zu}", ok ? 1 : 0, P.title.c_str(),
	        static_cast<unsigned long long>(first), P.fingerprint.size());
	if (ok) {
		LoadSettings();
		// KYTY_NATIVE_UPSCALER_EXPOSURE_PROBE=<guest address> (diagnostic): the two floats there, once a second, from
		// a thread of its own (the game thread must not take GemBacking's lock): which exposure the title's FSR3 reads.
		if (const char* e = std::getenv("KYTY_NATIVE_UPSCALER_EXPOSURE_PROBE")) {
			const uint64_t addr = std::strtoull(e, nullptr, 0);
			std::thread([addr] {
				for (int i = 0; i < 600; i++) {
					float v[2] {};
					const bool r = Read(addr, v, sizeof(v));
					LogJson("{\"event\":\"exposure_probe\",\"t\":%d,\"read\":%d,\"value\":[%.6g,%.6g]}", i, r ? 1 : 0, v[0], v[1]);
					std::this_thread::sleep_for(std::chrono::seconds(1));
				}
			}).detach();
		}
	}
	g_title_state = ok ? 1 : -1;
}
} // namespace

// A TAA profile names the exact executable (by hash, chosen by the launcher) and its pass is only seen once the game
// renders 3D: its menu entries and settings are there from the start; nothing is replaced before the pass is found
// and the runtime self-check has passed.
void EnsureTaaSettings() {
	static std::once_flag once;
	std::call_once(once, [] { LoadSettings(); });
}
bool TitleSupported() {
	if (Prof().taa || PssrSession()) {
		EnsureTaaSettings();
		return true;
	}
	return g_title_state.load(std::memory_order_acquire) == 1;
}

Settings CurrentSettings() {
	return {static_cast<UpscalerKind>(g_upscaler.load()), static_cast<Preset>(g_preset.load()), g_level.load(), g_output_h.load()};
}

// Starting HLX (a Wine/vkd3d helper with the network loaded) takes RAM, which on this machine is the GPU's too.
// Measured helper footprints: HLX FSR 4 ~520 MB and HLX DLSS ~585 MB at 4K output, HLX FSR 4 ~460 MB at 1440p.
// FSR3's histories (~224 MB, released anyway once HLX runs) go first at every switch to HLX (the stand-in output
// covers the start: a few seconds, as some PC games pause to change upscaler), and the start goes ahead: the kernel swaps other programs out for the rest, and should memory really
// run out it stops the helper first (SpawnHlxServer), and the title's FSR3 takes over.
// KYTY_HLX_MEMORY_GUARD=1: refuse instead when even FSR3's histories would not make enough room.
long HlxNeedMiB(int output_h) {
	return (output_h == 1440 || output_h == 1080) ? 500 : 620;
}

void ApplySettings(const Settings& in) {
	if (!TitleSupported()) return;
	g_auto.store(false); // an explicit choice (the menu, or auto mode itself) replaces the automatic one
	static const bool refuse = [] { // KYTY_HLX_MEMORY_GUARD=1: refuse a start that would not fit
		const char* v = std::getenv("KYTY_HLX_MEMORY_GUARD");
		return v != nullptr && v[0] == '1';
	}();
	if (!UpscalerAvailable(in.upscaler)) { // (HLX FSR 4 Full without dlls/hlx-full: the menu does not offer it then)
		{
			std::lock_guard lock(g_up_note_mutex);
			g_up_note = std::string(UpscalerName(in.upscaler)) + " is not in this HelixSR release (no dlls/hlx-full).";
		}
		LogJson("{\"event\":\"settings\",\"refused\":\"%s\",\"why\":\"missing\"}", UpscalerName(in.upscaler));
		return;
	}
	if (in.upscaler != UpscalerKind::Game && static_cast<int>(in.upscaler) != g_upscaler.load() &&
	    g_dev.state.load(std::memory_order_acquire) != 2) {
		const MemState ms       = ReadMemState(true);
		const long     free_mib = ms.headroom; // (free, plus what Linux can swap out of other programs)
		const long     need     = HlxNeedMiB(in.output_h);
		const long fg_gtt = FgWanted() && !GtaFgQuality() ? FgGpuMiB() : 0; // do not credit FG memory before reclamation actually completes
		if (!GpuRoomFor(ms, need - (ReclaimWanted() && !PoolBlocksFsr3() ? 224 : 0) - fg_gtt)) { // (FSR3's histories go first: 224 MB)
			char why[256];
			std::snprintf(why, sizeof(why), "%s would take GPU buffers past the kernel's limit (%ld of %ld MB in use, about %ld MB more needed).",
			              UpscalerName(in.upscaler), ms.gpu, ms.gpu_limit, need - (ReclaimWanted() ? 224 : 0));
			{
				std::lock_guard lock(g_up_note_mutex);
				g_up_note = why;
			}
			LogJson("{\"event\":\"settings\",\"refused\":\"%s\",\"why\":\"gpu_limit\",\"gpu_mib\":%ld,\"gpu_limit_mib\":%ld}", UpscalerName(in.upscaler),
			        ms.gpu, ms.gpu_limit);
			return;
		}
		if (free_mib >= 0) { // (every start: a few seconds of the stand-in output are fine, the lower peak is not optional)
			long reclaim = 0; // FSR3's histories, when still resident
			if (ReclaimWanted() && g_pool_state.load() == 0) {
				std::lock_guard lock(g_pool_mutex);
				for (const auto& r: g_pool.ranges) reclaim += static_cast<long>((r.second - r.first) >> 20u);
			}
			if (refuse && free_mib + reclaim < need) {
				char why[256];
				std::snprintf(why, sizeof(why), "Not enough free memory to start %s: %ld MB free (%ld MB more from FSR3), about %ld MB needed.",
				              UpscalerName(in.upscaler), free_mib, reclaim, need);
				{
					std::lock_guard lock(g_up_note_mutex);
					g_up_note = why;
				}
				LogJson("{\"event\":\"settings\",\"refused\":\"%s\",\"why\":\"memory\",\"available_mib\":%ld,\"reclaimable_mib\":%ld}",
				        UpscalerName(in.upscaler), free_mib, reclaim);
				return;
			}
			PoolDemoteAsync(); // room first (FSR3 is skipped from now on; it comes back if HLX fails or is switched off)
			// (still short: the kernel swaps other programs out, or stops the helper)
			LogJson("{\"event\":\"settings\",\"make_room\":\"%s\",\"available_mib\":%ld,\"reclaimable_mib\":%ld,\"need_mib\":%ld}",
			        UpscalerName(in.upscaler), free_mib, reclaim, need);
		}
	}
	{
		std::lock_guard lock(g_up_note_mutex);
		g_up_note.clear();
	}
	const int output_h = (in.output_h == 1800 || in.output_h == 1440 || in.output_h == 1080) ? in.output_h : 0;
	const int level    = in.preset == Preset::Custom ? in.level : PresetLevelFor(in.preset, PresetTargetHeight(in.upscaler, output_h));
	if (static_cast<int>(in.upscaler) != g_upscaler.load() && g_dev.state.load(std::memory_order_acquire) == 2 && g_hlx >= 0) {
		RequestHlxRetirement(); // the running helper goes: another network gets a fresh one, the title's FSR3 none
	}
	if (in.upscaler != UpscalerKind::Game && g_dev.state.load(std::memory_order_acquire) == 2 && g_hlx >= 0 &&
	    (level != g_level.load() || output_h != g_output_h.load())) {
		RequestHlxRetirement(); // the helper's textures and network are sized for the render and output sizes
	}
	if (in.upscaler != UpscalerKind::Game && static_cast<int>(in.upscaler) != g_upscaler.load()) {
		g_hlx_healthy.store(true); // a new attempt after a failure
		int failed = -1;
		g_dev.state.compare_exchange_strong(failed, 0);
		g_hlx_reset = true; // the other network starts its own history
	}
	if (level != g_level.load()) g_hlx_reset = true;
	if (level != g_level.load() || output_h != g_output_h.load()) BumpRenderGeneration("settings", level, output_h);
	if (level != g_level.load() || output_h != g_output_h.load() ||
	    static_cast<int>(in.upscaler) != g_upscaler.load()) {
		g_completed_composite_size.store(0);
		g_last_hlx_ms.store(0);
	}
	g_upscaler = static_cast<int>(in.upscaler);
	g_preset   = static_cast<int>(in.preset);
	g_level    = level;
	g_output_h = output_h;
	LogJson("{\"event\":\"settings\",\"upscaler\":\"%s\",\"preset\":\"%s\",\"level\":%d,\"output_h\":%d}", UpscalerName(in.upscaler),
	        PresetName(in.preset), level, output_h);
}

namespace {
// ---- Runtime self-check: the live bindings agree with the profile before anything replaces the game's work ----
// Every captured invocation has already matched its jobs' named bindings (r_input_color_jittered, ...) against the
// dispatch description's descriptors (CaptureHost). On top, each is checked for what the HLX path needs: all inputs
// and the output present as plain 2D images in formats the copy shaders handle, the render size inside the colour
// input, the output size equal to the output image. After kVerifyNeeded such invocations (about two seconds) the
// route counts as verified for this run: HLX and frame generation may start (automatically in auto mode), and the
// result is written next to the profile (<profile>.runtime.json) for the launcher. A route that keeps failing is
// recorded with the reason and the game's own upscaler stays.
constexpr int         kVerifyNeeded = 60;
constexpr int         kFailRecord   = 600;
std::atomic<bool>     g_runtime_verified {false};
std::atomic<int>      g_verified_n {0}, g_rejected_n {0}, g_mismatch_n {0};
std::atomic<bool>     g_fail_written {false};
std::mutex            g_check_mutex;
std::string           g_check_reason; // the last rejection or mismatch
std::array<uint32_t, kResCount> g_check_formats {};
uint32_t              g_check_render = 0, g_check_output = 0;

bool RuntimeVerified() {
	return g_runtime_verified.load(std::memory_order_acquire);
}

std::string Implausible(const Snapshot& s) {
	static constexpr unsigned kNeed[] = {kColor, kDepth, kMotion, kReactive, kComposition, kOutput};
	for (unsigned i: kNeed) {
		if (Prof().taa && (i == kReactive || i == kComposition)) continue; // (a TAA title has none: HLX gets cleared masks)
		if (!s.res[i].present) return std::string(kNames[i]) + " not supplied";
		if (!Plain2D(s.res[i].t)) {
			char b[160];
			std::snprintf(b, sizeof(b), "%s is not a plain 2D image in a handled format (format %u)", kNames[i],
			              static_cast<unsigned>(s.res[i].t.Format()));
			return b;
		}
	}
	const uint32_t rw = s.Field<uint32_t>(0x6f8), rh = s.Field<uint32_t>(0x6fc), ow = s.Field<uint32_t>(0x700), oh = s.Field<uint32_t>(0x704);
	const auto&    c = s.res[kColor].t;
	const auto&    o = s.res[kOutput].t;
	if (Prof().taa && c.Base40() == o.Base40()) return "output is its colour input (a pass in place, not a temporal resolve)";
	if (rw == 0 || rh == 0 || rw > c.Width5() + 1u || rh > c.Height5() + 1u) return "render size outside the colour input";
	if (ow != o.Width5() + 1u || oh != o.Height5() + 1u) return "output size differs from the output image";
	if (ow < rw || oh < rh || ow > 8192 || oh > 8192) return "implausible output size";
	return {};
}

void SetCheckReason(std::string why) {
	std::lock_guard lock(g_check_mutex);
	g_check_reason = std::move(why);
}

void WriteRuntimeResults(bool verified) {
	const TitleProfile& P = Prof();
	std::string         out;
	if (const char* e = std::getenv("KYTY_UPSCALER_RUNTIME_RESULTS")) {
		out = e;
	} else if (!P.path.empty()) {
		out = P.path;
		if (out.size() > 5 && out.compare(out.size() - 5, 5, ".json") == 0) out.resize(out.size() - 5);
		out += ".runtime.json";
	}
	if (out.empty()) return;
	nlohmann::json j;
	{
		std::lock_guard lock(g_check_mutex);
		j["reason"] = verified ? "" : g_check_reason;
		auto& f     = j["formats"];
		for (unsigned i = 0; i < kSourceCount; i++) f[kNames[i]] = g_check_formats[i];
		j["render_size"] = {g_check_render >> 16u, g_check_render & 0xffffu};
		j["output_size"] = {g_check_output >> 16u, g_check_output & 0xffffu};
	}
	j["schema"]                    = "kyty-upscaler-runtime";
	j["schema_version"]            = 1;
	j["sha256"]                    = P.sha256;
	j["title"]                     = P.title;
	j["adapter"]                   = "ffx_agc_fsr3upscaler_v1";
	j["runtime_bindings_verified"] = verified;
	j["verified_invocations"]      = g_verified_n.load();
	j["rejected_invocations"]      = g_rejected_n.load();
	j["binding_mismatches"]        = g_mismatch_n.load();
	char      when[32];
	time_t    now = time(nullptr);
	struct tm tm {};
	gmtime_r(&now, &tm);
	std::strftime(when, sizeof(when), "%Y-%m-%dT%H:%M:%SZ", &tm);
	j["at"] = when;
	// Keep an earlier success: a later run whose check failed (another scene, a changed setting) does not erase it.
	if (std::ifstream old(out); old && !verified) {
		const std::string text((std::istreambuf_iterator<char>(old)), std::istreambuf_iterator<char>());
		const Json        prev = Json::parse(text, nullptr, false);
		const Json*       was  = JGet(&prev, "runtime_bindings_verified");
		if (was != nullptr && was->is_boolean() && was->get<bool>()) {
			j["runtime_bindings_verified"] = true;
			j["last_failure"]              = j["reason"];
			j["reason"]                    = "";
			j["at"]                        = JStr(JGet(&prev, "at"));
		}
	}
	const std::string tmp = out + ".tmp" + std::to_string(getpid());
	if (FILE* f = std::fopen(tmp.c_str(), "w")) {
		const std::string text = j.dump(1, ' ', false, Json::error_handler_t::replace) + "\n";
		std::fwrite(text.data(), 1, text.size(), f);
		std::fclose(f);
		std::rename(tmp.c_str(), out.c_str());
	}
}

void OnVerified() {
	LogJson("{\"event\":\"runtime_check\",\"verified\":1,\"invocations\":%d,\"rejected\":%d,\"mismatches\":%d}", g_verified_n.load(),
	        g_rejected_n.load(), g_mismatch_n.load());
	// Off the game thread: the settings change starts the helper, the result is a file write.
	std::thread([] {
		WriteRuntimeResults(true);
		// (A choice made in the menu meanwhile cancels the automatic one: ApplySettings / SetFrameGen clear it.)
		const int fg = g_auto_framegen.exchange(0);
		if (g_auto.exchange(false)) {
			Settings s = CurrentSettings();
			s.upscaler = static_cast<UpscalerKind>(g_auto_upscaler.load());
			ApplySettings(s);
			LogJson("{\"event\":\"auto\",\"upscaler\":\"%s\"}", UpscalerName(s.upscaler));
		}
		if (fg != 0 && !g_fg_when_slow.load()) {
			SetFrameGen(static_cast<FrameGenMode>(fg));
			LogJson("{\"event\":\"auto\",\"framegen\":\"%s\"}", FrameGenName(static_cast<FrameGenMode>(fg)));
		} else if (fg != 0) {
			// Real frames a second = completed upscaler invocations a second (one per frame). Measured once the
			// upscaler has settled (an HLX start takes ~10 s), then every 10 s until the title is slow or the menu
			// changes frame generation; once on, it stays on.
			const int changes = g_fg_changes.load();
			std::this_thread::sleep_for(std::chrono::seconds(15));
			for (int window = 0; g_fg_changes.load() == changes; window++) {
				const int    n0 = g_verified_n.load();
				const double t0 = MonoSec();
				std::this_thread::sleep_for(std::chrono::seconds(10));
				const double fps = (g_verified_n.load() - n0) / (MonoSec() - t0);
				if (window < 3 || window % 30 == 0) LogJson("{\"event\":\"auto_framegen\",\"real_fps\":%.1f}", fps);
				if (fps > 1.0 && fps < kFgAutoBelowFps && g_fg_changes.load() == changes) {
					SetFrameGen(static_cast<FrameGenMode>(fg));
					LogJson("{\"event\":\"auto\",\"framegen\":\"%s\",\"real_fps\":%.1f}", FrameGenName(static_cast<FrameGenMode>(fg)), fps);
					break;
				}
			}
		}
	}).detach();
}

void NoteFailure(bool mismatch, std::string why) {
	(mismatch ? g_mismatch_n : g_rejected_n).fetch_add(1);
	static std::atomic<int> logged {0};
	if (logged.fetch_add(1) < 8) {
		LogJson("{\"event\":\"runtime_check\",\"%s\":\"%s\"}", mismatch ? "mismatch" : "rejected", why.c_str());
	}
	SetCheckReason(std::move(why));
	if (!RuntimeVerified() && g_rejected_n.load() + g_mismatch_n.load() >= kFailRecord && !g_fail_written.exchange(true)) {
		LogJson("{\"event\":\"runtime_check\",\"verified\":0,\"verified_invocations\":%d}", g_verified_n.load());
		std::thread([] { WriteRuntimeResults(false); }).detach();
	}
}

// This only describes the bindings seen at the reconstruction boundary. DRS can use a smaller active
// rect inside larger textures, so report both and keep the eye-visible and scene-target checks separate.
void TraceRenderBindings(const Snapshot& s) {
    if (!RenderBindingTraceEnabled()) return;
    static unsigned samples=0;
    if (samples>=48) return;
    const uint32_t w=s.Field<uint32_t>(0x6f8), h=s.Field<uint32_t>(0x6fc);
    const uint32_t ow=s.Field<uint32_t>(0x700), oh=s.Field<uint32_t>(0x704);
    const auto extent=[&](unsigned i) {
        const auto& r=s.res[i];
        return r.present ? std::array{r.t.Width5()+1u,r.t.Height5()+1u} : std::array{0u,0u};
    };
    const auto c=extent(kColor), d=extent(kDepth), m=extent(kMotion), out=extent(kOutput);
    const std::array shape {w,h,ow,oh,c[0],c[1],d[0],d[1],m[0],m[1],out[0],out[1]};
    static auto previous=decltype(shape){}, logged=decltype(shape){};
    static unsigned consecutive=0;
    const bool settled=consecutive>=3;
    consecutive=shape==previous ? std::min(consecutive+1,3u) : 1;
    previous=shape;
    // Interleaved scene and menu passes can alternate sizes every invocation.
    // Sample after either side settles without losing the first frame of a stable size change.
    if (samples!=0 && s.id%300!=0 && !(shape!=logged && (settled || consecutive==3))) return;
    logged=shape;
    ++samples;
    LogJson(R"({"event":"render_bindings","pid":%ld,"invocation":%llu,"flip":%llu,"render":[%u,%u],"output":[%u,%u],"color":[%u,%u],"depth":[%u,%u],"motion":[%u,%u],"output_view":[%u,%u],"motion_scale":[%.6g,%.6g],"history_reset":%u})",
            static_cast<long>(getpid()),static_cast<unsigned long long>(s.id),
            static_cast<unsigned long long>(g_live_probe_eop.load()),w,h,ow,oh,c[0],c[1],d[0],d[1],m[0],m[1],out[0],out[1],
            s.Field<float>(0x6f0),s.Field<float>(0x6f4),static_cast<unsigned>(s.Field<uint8_t>(0x718)));
}

// Private first test of the existing Yotei DRS adapter. The title's next prepare_inputs invocation
// applies the already verified fixed-level override in ApplyLevel. One downshift and restoration per run.
void YoteiRoundTripTick(const Snapshot& s) {
    const char* trigger=YoteiRoundTripTrigger();
    if (!trigger || !RuntimeVerified()) return;
    static const bool eligible=[] {
        const char* up=std::getenv("KYTY_UPSCALER");
        const char* fg=std::getenv("KYTY_FRAMEGEN");
        return Prof().drs && !Prof().taa &&
               Prof().sha256=="0c5377bb5fa74e80d57d4d9589430550721cac658ee4f259b837e371b2c99ca6" &&
               up && std::strcmp(up,"game")==0 && fg && std::strcmp(fg,"off")==0 && EnvMode()==Mode::Off &&
               !std::getenv("KYTY_NATIVE_UPSCALER_DRS") && !std::getenv("KYTY_NATIVE_UPSCALER_RENDER");
    }();
    if (!eligible) return;
    enum class Phase { Baseline, Downshift, Restore, Finished };
    static Phase phase=Phase::Baseline;
    static unsigned stable=0;
    static uint64_t phase_flip=0;
    static double deadline=0;
    static bool downshift_confirmed=false;
    if (phase==Phase::Finished || GetMode()!=Mode::Off || FrameGen()!=FrameGenMode::Off) return;
    const uint32_t w=s.Field<uint32_t>(0x6f8), h=s.Field<uint32_t>(0x6fc);
    const auto fits=[&](unsigned i) {
        const auto& r=s.res[i];
        return r.present && r.t.Width5()+1u>=w && r.t.Height5()+1u>=h;
    };
    const bool output=s.Field<uint32_t>(0x700)==3840 && s.Field<uint32_t>(0x704)==2160;
    const bool valid=output && fits(kColor) && fits(kDepth) && fits(kMotion);
    const uint64_t flip=g_live_probe_eop.load(std::memory_order_acquire);
    const auto target=phase==Phase::Downshift ? LevelSize(15) : LevelSize(10);
    stable=valid && w==target.first && h==target.second ? std::min(stable+1,60u) : 0;
    const auto select=[&](Preset preset, Phase next, const char* event) {
        auto settings=CurrentSettings();
        settings.preset=preset;
        ApplySettings(settings);
        phase=next;stable=0;phase_flip=flip;deadline=MonoSec()+20.0;
        LogJson(R"({"event":"yotei_render_test","phase":"%s","pid":%ld,"flip":%llu,"before":[%u,%u],"level":%d})",
                event,static_cast<long>(getpid()),static_cast<unsigned long long>(flip),w,h,g_level.load());
    };
    switch (phase) {
    case Phase::Baseline:
        if (stable>=60 && g_level.load()==10 && s.id%30==0 && access(trigger,F_OK)==0)
            select(Preset::Performance,Phase::Downshift,"request_1080");
        break;
    case Phase::Downshift:
        downshift_confirmed=stable>=60 && flip-phase_flip>=60;
        if (downshift_confirmed || MonoSec()>deadline)
            select(Preset::Quality,Phase::Restore,downshift_confirmed?"confirm_1080_request_1440":"1080_unconfirmed_restore");
        break;
    case Phase::Restore:
        if ((stable>=60 && flip-phase_flip>=60) || MonoSec()>deadline) {
            LogJson(R"({"event":"yotei_render_test","phase":"finished","pid":%ld,"downshift_confirmed":%d,"restore_confirmed":%d,"render":[%u,%u],"flip":%llu})",
                    static_cast<long>(getpid()),downshift_confirmed?1:0,stable>=60 && flip-phase_flip>=60?1:0,w,h,
                    static_cast<unsigned long long>(flip));
            phase=Phase::Finished;
        }
        break;
    case Phase::Finished:
        break;
    }
}

// Caller holds g_mutex. A complete invocation (all four jobs' bindings matched).
void NoteInvocation(const Snapshot& s) {
	const std::string why = Implausible(s);
	if (!why.empty()) {
		NoteFailure(false, why);
		return;
	}
	{
		std::lock_guard lock(g_check_mutex);
		for (unsigned i = 0; i < kSourceCount; i++) g_check_formats[i] = static_cast<uint32_t>(s.res[i].t.Format());
		g_check_render = (s.Field<uint32_t>(0x6f8) << 16u) | (s.Field<uint32_t>(0x6fc) & 0xffffu);
		g_check_output = (s.Field<uint32_t>(0x700) << 16u) | (s.Field<uint32_t>(0x704) & 0xffffu);
	}
	if (g_verified_n.fetch_add(1) + 1 == kVerifyNeeded && !RuntimeVerified()) {
		g_runtime_verified.store(true, std::memory_order_release);
		OnVerified();
	}
    TraceRenderBindings(s);
    YoteiRoundTripTick(s);
}
} // namespace

bool CompletedCompositeSize(uint32_t& rw, uint32_t& rh, uint32_t& ow, uint32_t& oh) {
    if (!CompositeRouteWanted() || !g_hlx_healthy.load() || g_hlx_retire.load() ||
        g_dev.state.load(std::memory_order_acquire) != 2) return false;
    const uint64_t size = g_completed_composite_size.load();
    if (!size) return false;
    rw = uint32_t(size >> 48);
    rh = uint32_t((size >> 32) & 0xffffu);
    ow = uint32_t((size >> 16) & 0xffffu);
    oh = uint32_t(size & 0xffffu);
    return rw && rh && ow && oh;
}

std::string Status() {
	if (!TitleSupported()) {
		if (!Prof().why.empty()) return "Not available for this game: " + Prof().why;
		return "Not available for this game: no verified upscaler contract for this executable.";
	}
	if (BaseLiveSession()) { // PssrPacket verifies each packet itself: no title TAA to check first
		{
			std::lock_guard lock(g_up_note_mutex);
			if (!g_up_note.empty()) return g_up_note;
		}
		const std::string name = UpscalerName(static_cast<UpscalerKind>(g_base_next.load() >= 0 ? g_base_next.load() : g_upscaler.load()));
		if (g_dev.state.load() != 2 || g_hlx_retire.load()) return "Starting " + name + " (a few seconds)...";
		char ms[32] {};
		if (const float t = g_last_hlx_ms.load(); t > 0) std::snprintf(ms, sizeof(ms), ", %.1f ms", double(t));
		return name + " on the game's PSSR inputs" + ms + ".";
	}
	// This core runs the title's command buffers in place and has the PSSR route's hooks only. HelixSR and frame generation on
	// a title's own TAA / FSR 3 inputs run on the package's TAA core, which the run script picks at the start.
	if (!PssrSession()) return "This session uses the game's own upscaler. HelixSR or frame generation chosen here start with the next launch.";
	if (!RuntimeVerified()) {
		char line[256];
		const std::string why = [] {
			std::lock_guard lock(g_check_mutex);
			return g_check_reason;
		}();
		if (g_fail_written.load()) {
			std::snprintf(line, sizeof(line), "%s kept: the live inputs did not match the profile (%s).", UpscalerName(UpscalerKind::Game), why.c_str());
		} else {
			std::snprintf(line, sizeof(line), "%sChecking the game's upscaler inputs (%d/%d)...", g_auto.load() ? "Automatic: " : "",
			              std::min(g_verified_n.load(), kVerifyNeeded), kVerifyNeeded);
		}
		return line;
	}
	{
		std::lock_guard lock(g_up_note_mutex);
		if (!g_up_note.empty()) {
			return g_up_note;
		}
	}
	char timing[32] {};
	if (const float ms = g_last_hlx_ms.load(); ms > 0) std::snprintf(timing, sizeof(timing), ", %.1f ms", double(ms));
	// "HLX FSR 4 on tier 1 (skip list), ...": HelixSR left out a faster set (HLX_FSR_skip.txt). Only while HLX FSR 4 is the
	// chosen network (the wire's backend follows g_upscaler) and a helper is connected.
	const std::string tier = static_cast<UpscalerKind>(g_upscaler.load()) == UpscalerKind::Hlx && g_hlx.load() >= 0 ? HlxTierNote() : std::string();
	const std::string on   = tier.empty() ? std::string() : " on " + tier;
    // The title's intermediate TAA target is not the final-composite HLX output.
    if (CompositeRouteWanted()) {
        uint32_t rw = 0, rh = 0, ow = 0, oh = 0;
        if (CompletedCompositeSize(rw, rh, ow, oh)) {
            char line[256];
            std::snprintf(line, sizeof(line), "%s%s, %ux%u -> %ux%u%s",
                          UpscalerName(static_cast<UpscalerKind>(g_upscaler.load())), on.c_str(),
                          rw, rh, ow, oh, timing);
            return line;
        }
        if (g_hlx_healthy.load() && g_dev.state.load() >= 0 && g_server_state.load() != -1 && !Calibrating())
            return "Helix final composite: waiting for first successful frame.";
    }
	const uint32_t r = g_last_render.load(), o = ObservedOutput();
	const char*    hlx = UpscalerName(static_cast<UpscalerKind>(g_upscaler.load()));
	const auto     target = TargetSize();
	char           size[96];
	if (GetMode() == Mode::Hlx && target.first != 0 && target.first != (o >> 16u)) {
		std::snprintf(size, sizeof(size), "%ux%u -> %ux%u -> %ux%u", r >> 16u, r & 0xffffu, target.first, target.second, o >> 16u, o & 0xffffu);
	} else {
		std::snprintf(size, sizeof(size), "%ux%u -> %ux%u", r >> 16u, r & 0xffffu, o >> 16u, o & 0xffffu);
	}
	char line[256];
	if (o != 0 && o != ((3840u << 16u) | 2160u) && g_level.load() >= 0) {
		std::snprintf(line, sizeof(line), "%s, %s. Render presets need 3840x2160 output: the game chooses the resolution.",
		              GetMode() == Mode::Hlx ? hlx : UpscalerName(UpscalerKind::Game), size);
	} else if (GetMode() != Mode::Hlx) {
		std::snprintf(line, sizeof(line), "%s, %s", UpscalerName(UpscalerKind::Game), size);
	} else if (!g_hlx_healthy.load()) {
		std::snprintf(line, sizeof(line), "%s stopped after an error; game FSR3 is running (%s)", hlx, size);
	} else if (g_server_state.load() == -1 || g_dev.state.load() < 0) {
		std::snprintf(line, sizeof(line), "%s could not start (see logs/hlx_server-*.log); game FSR3 is running", hlx);
	} else if (Calibrating()) {
		std::snprintf(line, sizeof(line), "%s: measuring this game's TAA (first run only, about a minute of play): game TAA meanwhile", hlx);
	} else if (g_dev.state.load() != 2) {
		std::snprintf(line, sizeof(line), "Starting %s (first start compiles shaders)...", hlx);
	} else {
		std::snprintf(line, sizeof(line), "%s%s, %s%s", hlx, on.c_str(), size, timing);
	}
	return line;
}

bool Enabled() {
	return TitleSupported();
}

namespace {
// KYTY_NATIVE_UPSCALER_AB=<seconds>: alternate windows, inserted (even) vs the title's untouched FSR3
// (odd), for same-scene comparisons in one run. Transitions are logged on CLOCK_MONOTONIC.
bool ActiveWindow() {
	static const double period = [] {
		const char* v = std::getenv("KYTY_NATIVE_UPSCALER_AB");
		return v != nullptr ? std::strtod(v, nullptr) : 0.0;
	}();
	if (period <= 0.0) {
		return true;
	}
	static double  t0   = MonoSec();
	static int64_t last = -1;
	const double   now  = MonoSec();
	const auto     w    = static_cast<int64_t>((now - t0) / period);
	if (w != last) {
		last = w;
		LogJson("{\"event\":\"window\",\"t\":%.6f,\"index\":%lld,\"active\":%s}", now, static_cast<long long>(w),
		        (w & 1) == 0 ? "true" : "false");
	}
	return (w & 1) == 0;
}
} // namespace

namespace {
// KYTY_NATIVE_UPSCALER_DRS_WATCH=1 (diagnostic): a hardware write breakpoint on the render-size global,
// perf_event_open on this process's own threads (no ptrace). Logs each distinct writing IP with its user
// call chain (frame pointers), to find the code that chooses the render resolution.
void DrsWatch() {
	static const uint64_t addr = [] {
		const char* v = std::getenv("KYTY_NATIVE_UPSCALER_DRS_WATCH");
		const auto  a = v != nullptr ? std::strtoull(v, nullptr, 0) : 0ull;
		return a > 0x10000 ? a : Prof().drs_render_size;
	}();
	std::map<pid_t, std::pair<int, uint8_t*>> fds;
	std::map<uint64_t, unsigned>             seen;
	const size_t                             page = 4096, pages = 8;
	for (int iter = 0; iter < 900; iter++) {
		if (DIR* d = opendir("/proc/self/task")) {
			while (dirent* e = readdir(d)) {
				const pid_t tid = static_cast<pid_t>(std::atoi(e->d_name));
				if (tid <= 0 || fds.count(tid) != 0) continue;
				perf_event_attr a {};
				a.type          = PERF_TYPE_BREAKPOINT;
				a.size          = sizeof(a);
				a.bp_type       = HW_BREAKPOINT_W;
				a.bp_addr       = addr & ~3ull;
				a.bp_len        = HW_BREAKPOINT_LEN_4;
				a.sample_period = 1;
				a.sample_type   = PERF_SAMPLE_IP | PERF_SAMPLE_TID | PERF_SAMPLE_CALLCHAIN;
				a.exclude_kernel = 1;
				a.exclude_hv     = 1;
				a.exclude_callchain_kernel = 1;
				a.wakeup_events  = 1;
				const int fd     = static_cast<int>(syscall(SYS_perf_event_open, &a, tid, -1, -1, PERF_FLAG_FD_CLOEXEC));
				void*     ring   = fd >= 0 ? mmap(nullptr, page * (1 + pages), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
				fds[tid]         = {fd, ring == MAP_FAILED ? nullptr : static_cast<uint8_t*>(ring)};
				if (iter == 0 && fd < 0 && fds.size() == 1) LogJson("{\"event\":\"drs_watch_error\",\"errno\":%d}", errno);
			}
			closedir(d);
		}
		for (auto& [tid, fr]: fds) {
			uint8_t* ring = fr.second;
			if (ring == nullptr) continue;
			auto*          meta = reinterpret_cast<perf_event_mmap_page*>(ring);
			const uint64_t head = __atomic_load_n(&meta->data_head, __ATOMIC_ACQUIRE);
			uint64_t       tail = meta->data_tail;
			uint8_t*       data = ring + page;
			const size_t   size = page * pages;
			while (tail < head) {
				uint8_t rec[2048];
				perf_event_header h;
				for (size_t i = 0; i < sizeof(h); i++) reinterpret_cast<uint8_t*>(&h)[i] = data[(tail + i) % size];
				if (h.size < sizeof(h) || h.size > sizeof(rec)) break;
				for (size_t i = 0; i < h.size; i++) rec[i] = data[(tail + i) % size];
				tail += h.size;
				if (h.type != PERF_RECORD_SAMPLE) continue;
				uint64_t ip, nr;
				uint32_t pidtid[2];
				std::memcpy(&ip, rec + 8, 8);
				std::memcpy(pidtid, rec + 16, 8);
				std::memcpy(&nr, rec + 24, 8);
				if (seen[ip]++ < 2 && seen.size() <= 24) {
					std::string chain;
					for (uint64_t k = 0; k < nr && k < 24 && 32 + k * 8 + 8 <= h.size; k++) {
						uint64_t c;
						std::memcpy(&c, rec + 32 + k * 8, 8);
						char b[24];
						std::snprintf(b, sizeof(b), "%s\"0x%llx\"", k ? "," : "", static_cast<unsigned long long>(c));
						chain += b;
					}
					uint32_t rs[2] {};
					Read(addr & ~3ull, rs, sizeof(rs));
					LogJson("{\"event\":\"drs_write\",\"ip\":\"0x%llx\",\"tid\":%u,\"render_now\":[%u,%u],\"count\":%u,\"chain\":[%s]}",
					        static_cast<unsigned long long>(ip), pidtid[1], rs[0], rs[1], seen[ip], chain.c_str());
				}
			}
			__atomic_store_n(&meta->data_tail, tail, __ATOMIC_RELEASE);
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	std::string summary;
	for (auto& [ip, c]: seen) {
		char b[48];
		std::snprintf(b, sizeof(b), "%s\"0x%llx\":%u", summary.empty() ? "" : ",", static_cast<unsigned long long>(ip), c);
		summary += b;
	}
	LogJson("{\"event\":\"drs_watch_done\",\"threads\":%zu,\"writers\":{%s}}", fds.size(), summary.c_str());
	for (auto& [tid, fr]: fds) {
		if (fr.first >= 0) close(fr.first);
	}
}

// Experimental dynamic-resolution pin for this build (PPSA26344 02.002.000 only; tools/verify_contract.py checks the
// hash). The renderer's per-frame render size is the global at 0x9053c20f0 (read by the FSR3 integration at
// 0x900bbd4b8 into the description's renderSize); its static initializer 0x900de6e94.. stores (0.5, 1.0) at
// 0x9053c20b4, read here as the scaler's (min, max) scale. KYTY_NATIVE_UPSCALER_DRS="min,max" rewrites the pair
// before each FSR3 invocation; KYTY_NATIVE_UPSCALER_DRS_DUMP=n logs the region for the first n invocations.
// Runtime memory only, like the title patch file; the executable is not modified.
void DrsHook() {
	if (!Prof().drs) { // diagnostics and the level override exist only for a mapped resolution controller
		if (std::getenv("KYTY_NATIVE_UPSCALER_DRS_WATCH") != nullptr) {
			static std::once_flag watch;
			std::call_once(watch, [] { std::thread(DrsWatch).detach(); });
		}
		return;
	}
	const TitleProfile& P = Prof();
	static const char* spec = std::getenv("KYTY_NATIVE_UPSCALER_DRS");
	static const unsigned dump = [] {
		const char* v = std::getenv("KYTY_NATIVE_UPSCALER_DRS_DUMP");
		return v != nullptr ? static_cast<unsigned>(std::strtoul(v, nullptr, 10)) : 0u;
	}();
	static float    lo = 0, hi = 0;
	static bool     parsed = spec != nullptr && std::sscanf(spec, "%f,%f", &lo, &hi) == 2 && lo > 0.2f && hi <= 1.0f && lo <= hi;
	static unsigned n      = 0;
	auto* region = reinterpret_cast<volatile uint32_t*>(P.drs_render_size - 0xb0);
	if (n < dump || (n % 600 == 0 && (dump || parsed))) {
		std::string words;
		for (unsigned i = 0; i < 48; i++) {
			const uint32_t w = region[i];
			float          f;
			std::memcpy(&f, &w, 4);
			char b[64];
			std::snprintf(b, sizeof(b), "%s\"%03x:%08x/%.6g\"", i ? "," : "", 0x40 + i * 4, w, f);
			words += b;
		}
		LogJson("{\"event\":\"drs_region\",\"n\":%u,\"render\":[%u,%u],\"words\":[%s]}", n, region[(0xf0 - 0x40) / 4],
		        region[(0xf4 - 0x40) / 4], words.c_str());
	}
	// The render size is renderer(0x905093580)+0x32eb70 = table[index] (writer 0x900ddf5b0: table pointer at
	// +0x32edc0, index at +0x32ee08), copied every frame. Log both for the dumped invocations.
	if (n < dump || (n % 600 == 0 && dump)) {
		const uint64_t table = *reinterpret_cast<volatile uint64_t*>(P.drs_table_ptr);
		const int32_t  index = *reinterpret_cast<volatile int32_t*>(P.drs_index);
		std::string    list;
		for (unsigned i = 0; table >= 0x10000 && i < 40; i++) {
			uint32_t wh[2] {};
			if (!Read(table + i * 8, wh, 8)) break;
			char b[32];
			std::snprintf(b, sizeof(b), "%s[%u,%u]", i ? "," : "", wh[0], wh[1]);
			list += b;
		}
		LogJson("{\"event\":\"drs_table\",\"n\":%u,\"table\":\"0x%llx\",\"index\":%d,\"entries\":[%s]}", n,
		        static_cast<unsigned long long>(table), index, list.c_str());
	}
	if (n == 0 && std::getenv("KYTY_NATIVE_UPSCALER_DRS_WATCH") != nullptr) {
		std::thread(DrsWatch).detach();
	}
	n++;
	// The level: the title's fixed-level override (see ApplyLevel and NATIVE_UPSCALING_FINDINGS.md section 6).
	ApplyLevel();
	// KYTY_NATIVE_UPSCALER_RENDER=WxH (experiment): write the render size the renderer reads at 0x9053c20f0.
	static uint32_t rw = 0, rh = 0;
	static const bool render = [] {
		const char* v = std::getenv("KYTY_NATIVE_UPSCALER_RENDER");
		return v != nullptr && std::sscanf(v, "%ux%u", &rw, &rh) == 2 && rw >= 640 && rh >= 360 && rw <= 3840 && rh <= 2160;
	}();
	if (render) {
		auto* r = reinterpret_cast<volatile uint32_t*>(P.drs_render_size);
		if (r[0] != rw || r[1] != rh) {
			if (n < 4 || n % 600 == 0) LogJson("{\"event\":\"render_forced\",\"n\":%u,\"was\":[%u,%u],\"now\":[%u,%u]}", n, r[0], r[1], rw, rh);
			r[0] = rw;
			r[1] = rh;
		}
	}
	if (parsed) {
		auto* f = reinterpret_cast<volatile float*>(P.drs_scale);
		f[0]    = lo;
		f[1]    = hi;
	}
}
} // namespace

void CaptureHost(uint64_t pc, uint64_t host_frame, uint64_t packet) {
	if (!Prof().IsExecutorReturn(pc)) {
		return;
	}
	if (g_title_state.load(std::memory_order_acquire) == 0) {
		static std::once_flag once;
		std::call_once(once, CheckTitle);
	}
	if (!Enabled()) {
		return;
	}
	const TitleProfile& P = Prof();
	// The executor's frame (its RBP): the job and backend in its stack slots, the FSR3 dispatcher's frame above it.
	const auto frame = At<uint64_t>(host_frame), job = At<uint64_t>(frame + P.job_slot), pipeline = At<uint64_t>(job + 0xa0);
	if (At<uint32_t>(job) == 2 && At<uint32_t>(pipeline) == 17 && At<uint32_t>(pipeline + 4) == 0) {
		DrsHook(); // once per invocation: the prepare_inputs job
	}
	if (At<uint32_t>(job) != 2 || At<uint32_t>(pipeline) != 17 || !P.DispatcherReturn(At<uint64_t>(frame + 8))) {
		return;
	}
	const auto cache = At<uint64_t>(pipeline + 8), shader = At<uint64_t>(cache + 8);
	if (shader < P.shader_lo || shader > P.shader_hi || At<uint32_t>(shader) != P.magic) {
		return;
	}
	const auto      params = At<uint64_t>(At<uint64_t>(frame) + P.desc_slot);
	const auto      pass   = At<uint32_t>(pipeline + 4);
	std::lock_guard guard(g_mutex);
	if (pass == 0) {
		if (g_building.size() >= 32) {
			g_building.clear();
		}
		Snapshot s {};
		s.params = params;
		if (!Read(params, s.p.data(), s.p.size())) {
			return;
		}
		for (unsigned i = 0; i < kSourceCount; i++) {
			auto& r   = s.res[i];
			r.handle  = At<uint64_t>(params + kOffsets[i]);
			r.present = r.handle != 0 && Read(r.handle, r.t.fields, 32);
		}
		g_building[params] = s;
	}
	auto it = g_building.find(params);
	if (it == g_building.end()) {
		return;
	}
	auto&              s          = it->second;
	constexpr unsigned kExpected[] = {0, 4, 5, 6}; // prepare_inputs, prepare_reactivity, luma_instability, accumulate
	if (s.stage >= 4 || pass != kExpected[s.stage]) {
		char why[96];
		std::snprintf(why, sizeof(why), "FSR3 pass %u where pass %u was expected (another FSR3 pass sequence)", pass,
		              s.stage < 4 ? kExpected[s.stage] : 99u);
		g_building.erase(it);
		NoteFailure(true, why);
		return;
	}
	// Recheck the job's named bindings against the dispatch description's descriptors.
	const auto backend = At<uint64_t>(frame + P.backend_slot), table = At<uint64_t>(backend + 0x30);
	for (unsigned kind = 0; kind < 2; kind++) {
		const auto n = At<uint32_t>(job + (kind ? 0xa8 : 0xac));
		if (n > 64) {
			g_building.erase(it);
			NoteFailure(true, "binding count out of range");
			return;
		}
		for (unsigned b = 0; b < n; b++) {
			const auto record = job + (kind ? 0xcc : 0x23cc) + b * 0x8c;
			char       name[65] {};
			Name(record + 12, name);
			if (!g_pool.ready && g_sequence >= 60 && g_sequence < 120) {
				const int ph = At<int32_t>(job + (kind ? 0x9408 + b * 8 : 0x8f04 + b * 4));
				ShaderTextureResource pt {};
				if (ph >= 0 && ph < 65536 && Read(table + static_cast<uint64_t>(ph) * 0x54, pt.fields, 32)) {
					PoolNote(name, pt);
				}
			} else if (!g_pool.ready && g_sequence >= 120) {
				PoolPlanNow();
			}
			// KYTY_NATIVE_UPSCALER_FSR3_RESOURCES=1: every resource the title's FSR3 jobs bind, once per job (where FSR3's
			// working memory lives in guest memory, and how large it is).
			static const bool log_resources = std::getenv("KYTY_NATIVE_UPSCALER_FSR3_RESOURCES") != nullptr;
			static uint32_t   logged_passes = 0;
			if (log_resources && (logged_passes & (1u << (pass & 31u))) == 0 && g_sequence >= 120) {
				const int h = At<int32_t>(job + (kind ? 0x9408 + b * 8 : 0x8f04 + b * 4));
				uint32_t  w8[8] {};
				uint8_t   raw[0x54] {};
				if (h >= 0 && h < 65536 && Read(table + static_cast<uint64_t>(h) * 0x54, raw, sizeof(raw))) {
					std::memcpy(w8, raw, 32);
					ShaderTextureResource t {};
					std::memcpy(t.fields, w8, 32);
					std::string tail;
					for (unsigned i = 32; i < 0x54; i += 4) {
						uint32_t x;
						std::memcpy(&x, raw + i, 4);
						char hex[16];
						std::snprintf(hex, sizeof(hex), "%s%u", i == 32 ? "" : ",", x);
						tail += hex;
					}
					LogJson("{\"event\":\"fsr3_resource\",\"pass\":%u,\"kind\":\"%s\",\"name\":\"%s\",\"handle\":%d,\"base\":\"0x%llx\","
					        "\"size\":[%u,%u],\"format\":%u,\"tile\":%u,\"type\":%u,\"last_level\":%u,\"words\":[%u,%u,%u,%u,%u,%u,%u,%u],\"rest\":[%s]}",
					        pass, kind ? "uav" : "srv", name, h, static_cast<unsigned long long>(t.Base40()), t.Width5() + 1u, t.Height5() + 1u,
					        static_cast<unsigned>(t.Format()), static_cast<unsigned>(t.TileMode()), (w8[3] >> 28u) & 0xfu, (w8[3] >> 16u) & 0xfu,
					        w8[0], w8[1], w8[2], w8[3], w8[4], w8[5], w8[6], w8[7], tail.c_str());
				}
				if (b + 1 == n && kind == 1) {
					logged_passes |= 1u << (pass & 31u);
				}
			}
			if (pass == 0 && kind == 1) {
				for (unsigned i: {kDilatedMotion, kDilatedDepth}) {
					const int h = At<int32_t>(job + 0x9408 + b * 8);
					if (std::strcmp(name, kNames[i]) == 0 && h >= 0 && h < 65536 &&
					    Read(table + static_cast<uint64_t>(h) * 0x54, s.res[i].t.fields, 32)) {
						s.res[i].present = true;
						s.res[i].handle  = static_cast<uint64_t>(h);
					}
				}
			}
			for (unsigned i = 0; i < kSourceCount; i++) {
				if (!s.res[i].present || std::strcmp(name, kNames[i]) != 0) {
					continue;
				}
				const int h = At<int32_t>(job + (kind ? 0x9408 + b * 8 : 0x8f04 + b * 4));
				uint32_t  words[8] {};
				if (h < 0 || h >= 65536 || !Read(table + static_cast<uint64_t>(h) * 0x54, words, 32) ||
				    std::memcmp(words, s.res[i].t.fields, 32) != 0) {
					g_building.erase(it);
					NoteFailure(true, std::string("binding ") + name + " differs from the dispatch description");
					return;
				}
			}
		}
	}
	s.job_packets[s.stage] = packet;
	s.stage++;
	if (s.stage == 4) {
		g_last_render = (s.Field<uint32_t>(0x6f8) << 16u) | (s.Field<uint32_t>(0x6fc) & 0xffffu);
		g_last_output = (s.Field<uint32_t>(0x700) << 16u) | (s.Field<uint32_t>(0x704) & 0xffffu);
		s.id     = ++g_sequence;
		s.packet = packet;
		s.shader = At<uint64_t>(shader + 16);
		NoteInvocation(s);
		if (g_pending.size() >= 32) {
			g_pending.pop_front();
		}
		g_pending.push_back(std::make_shared<Snapshot>(s));
		g_pending_count.store(static_cast<uint32_t>(g_pending.size()), std::memory_order_release);
		g_building.erase(it);
	}
}

// ---- adapter taa_paths_v1: the title's own TAA pass ------------------------------------------------------------
// The translator calls TaaCapture at every DISPATCH_DIRECT while a TAA profile is loaded. The pass is recognised by
// its shader's code hash; its inputs are read where the shader's own instructions read them (the profile's paths),
// and a Snapshot carrying the same fields as an FSR3 description goes to the same boundary, HLX and frame
// generation code as Yotei's FSR3 (TakeBoundary picks it up at this very dispatch, which HLX then replaces).
namespace {
// Guest reads on the translator thread: never wait for GemBacking's lock (its holder may wait on GPU work the
// translator still owes). Busy lock: this frame keeps the title's TAA.
// A capture's prefetched guest blocks (TaaCapture / TakeComposite on the translator thread): every TryRead inside one
// is served from it, so a capture takes GemBacking's lock once or twice instead of once per descriptor.
struct ReadBlock {
	uint64_t va = 0;
	uint32_t n  = 0;
	uint8_t  data[1024];
};
struct ReadCache {
	ReadBlock b[3];
	unsigned  count = 0;
};
thread_local ReadCache* t_read_cache = nullptr;
size_t TryRead(uint64_t va, void* dst, size_t n);
struct ReadCacheScope {
	ReadCache c;
	ReadCache* prev = nullptr;
	ReadCacheScope() : prev(t_read_cache) { t_read_cache = &c; }
	~ReadCacheScope() { t_read_cache = prev; }
	ReadCacheScope(const ReadCacheScope&) = delete;
	ReadCacheScope& operator=(const ReadCacheScope&) = delete;
	bool Add(uint64_t va, uint32_t n) {
		if (n == 0 || n > sizeof(c.b[0].data) || c.count >= 3) return false;
		ReadBlock& b = c.b[c.count];
		if (TryRead(va, b.data, n) != n) return false;
		b.va = va;
		b.n  = n;
		c.count++;
		return true;
	}
};
size_t TryRead(uint64_t va, void* dst, size_t n) {
	if (va < 0x10000 || va > 0x7fffffffffffULL || n > 0x10000) return 0;
	if (const ReadCache* c = t_read_cache) {
		for (unsigned i = 0; i < c->count; i++) {
			const ReadBlock& b = c->b[i];
			if (va >= b.va && va + n <= b.va + b.n) {
				std::memcpy(dst, b.data + (va - b.va), n);
				return n;
			}
		}
	}
	if (t_blocking_reads) {
		// (the calibration's snapshot thread) /proc/self/mem first: TTM's vm access, no GemBacking lock; then the lock
		static const int memfd = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
		if (memfd >= 0 && pread(memfd, dst, n, static_cast<off_t>(va)) == static_cast<ssize_t>(n)) return n;
		return Read(va, dst, n) ? n : 0;
	}
	auto* gem = Libs::LibKernel::Memory::GetGemBacking();
	if (gem != nullptr && gem->TryReadGuest(va, dst, n) == n) return n;
	iovec local {dst, n}, remote {reinterpret_cast<void*>(va), n};
	if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n)) return n;
	// (table_bicubic_v1) GPU memory while GemBacking's lock is busy: /proc/self/mem reads through the mapping's own vm
	// access (TTM: page by page, under the buffer's reservation only), without that lock; unmapped memory is an error.
	if (Prof().taa_composite_table && std::getenv("KYTY_UPSCALER_PROCMEM") != nullptr) { // (diagnostic: slow on the translator)
		static const int memfd = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
		static std::atomic<uint64_t> served {0}, failed {0};
		if (memfd >= 0 && pread(memfd, dst, n, static_cast<off_t>(va)) == static_cast<ssize_t>(n)) {
			const uint64_t s = served.fetch_add(1, std::memory_order_relaxed) + 1;
			if (s == 1 || s % 50000 == 0) LogJson("{\"event\":\"guest_read_procmem\",\"served\":%llu,\"failed\":%llu}", static_cast<unsigned long long>(s),
			                                      static_cast<unsigned long long>(failed.load()));
			return n;
		}
		if (memfd >= 0 && failed.fetch_add(1, std::memory_order_relaxed) == 0) {
			LogJson("{\"event\":\"guest_read_procmem\",\"first_failure_errno\":%d,\"va\":\"0x%llx\",\"bytes\":%zu}", errno, static_cast<unsigned long long>(va), n);
		}
	}
	// GPU memory while GemBacking's lock is held (GTA VI's streaming holds it much of the time: 60 % of its TAA
	// captures lost a read, and the frame then kept the title's TAA): retry for a bounded while. Bounded, never a
	// wait: the holder may be waiting on GPU work this thread still owes.
	if (gem != nullptr && !t_no_retry) {
		static std::atomic<uint64_t> retried {0}, recovered {0};
		retried.fetch_add(1, std::memory_order_relaxed);
		const double deadline = MonoSec() + 1.5e-3;
		do {
			for (int i = 0; i < 64; ++i) __builtin_ia32_pause();
			if (gem->TryReadGuest(va, dst, n) == n) {
				const uint64_t r = recovered.fetch_add(1, std::memory_order_relaxed) + 1;
				if (r == 1 || r % 20000 == 0) {
					LogJson("{\"event\":\"guest_read_retry\",\"retried\":%llu,\"recovered\":%llu}",
					        static_cast<unsigned long long>(retried.load()), static_cast<unsigned long long>(r));
				}
				return n;
			}
		} while (MonoSec() < deadline);
	}
	return 0;
}
// Address of the value at the end of `path`: ud pair -> pointer loads -> final offset (48-bit addresses).
bool ResolvePath(const uint32_t* ud, uint32_t have, const TitleProfile::Path& path, uint64_t* out) {
	if (!path.Valid() || path.inline_ud || path.ud + 1 >= 32 || (have >> path.ud & 3u) != 3u) return false;
	uint64_t ptr = (static_cast<uint64_t>(ud[path.ud]) | (static_cast<uint64_t>(ud[path.ud + 1]) << 32u)) & 0xffffffffffffull;
	for (size_t i = 0; i + 1 < path.offs.size(); i++) {
		uint32_t two[2] {};
		if (ptr < 0x10000 || TryRead(ptr + path.offs[i], two, 8) != 8) return false;
		ptr = (static_cast<uint64_t>(two[0]) | (static_cast<uint64_t>(two[1]) << 32u)) & 0xffffffffffffull;
	}
	if (ptr < 0x10000) return false;
	*out = ptr + path.offs.back();
	return true;
}
// `n` bytes at the end of `path`: through its pointer loads, or (inline path) from the user data registers themselves.
bool ReadPath(const uint32_t* ud, uint32_t have, const TitleProfile::Path& path, void* dst, size_t n, uint64_t* where) {
	if (path.inline_ud) {
		const uint32_t words = static_cast<uint32_t>((n + 3) / 4);
		if (path.ud + words > 32 || words == 0) return false;
		const uint32_t need = ((words >= 32 ? 0xffffffffu : ((1u << words) - 1u)) << path.ud);
		if ((have & need) != need) return false;
		std::memcpy(dst, ud + path.ud, n);
		if (where != nullptr) *where = 0;
		return true;
	}
	uint64_t at = 0;
	if (!ResolvePath(ud, have, path, &at) || TryRead(at, dst, n) != n) return false;
	if (where != nullptr) *where = at;
	return true;
}
// The same hash as the pass capture (nativePassCapture.cpp CodeHash): FNV-1a 64 over the first 64 code dwords.
// A shader Kyty patched runs from its copy, which is not the title's memory: its hash is the title's own code's, kept
// when the copy was made, so a profile's hash still matches and no guest read is tried (one that fails retries for
// 1.5 ms, and at every dispatch of a patched shader that cost the open-world title ~150 ms a frame).
uint64_t CodeHash64(uint64_t code) {
	if (uint64_t h = 0; Libs::Graphics::NativeGpu::NativePatchedShaderHash(code, &h)) return h;
	uint32_t w[64] {};
	if (TryRead(code, w, sizeof(w)) != sizeof(w)) return 0;
	uint64_t h = 0xcbf29ce484222325ull;
	for (uint32_t x: w) h = (h ^ x) * 0x100000001b3ull;
	return h;
}
std::mutex                 g_taa_mutex;
std::map<uint64_t, bool>   g_taa_shaders; // shader address -> is the profile's TAA pass
std::atomic<uint32_t>      g_taa_cache_gen {1};
std::atomic<uint32_t>      g_consumer_cache_gen {1};
std::atomic<uint32_t>      g_hl_cache_gen {1};
std::atomic<uint32_t>      g_comp_cache_gen {1};

// Lock-free per-thread 2-way shader-match cache: avoids mutex + std::map on 99.9% of draws/dispatches.
struct FastShaderCache {
	static constexpr size_t kSize = 512;
	static constexpr size_t kMask = kSize - 1;
	struct Entry {
		uint64_t addr  = 0;
		int8_t   match = -1; // -1 empty, 0 false, 1 true
	};
	Entry    entries[kSize] {};
	uint32_t generation = 0;

	int Lookup(uint64_t addr, uint32_t gen) {
		if (generation != gen) {
			for (auto& e: entries) {
				e.addr  = 0;
				e.match = -1;
			}
			generation = gen;
		}
		const size_t idx  = ((addr >> 6u) ^ (addr >> 15u)) & kMask;
		if (entries[idx].addr == addr) return entries[idx].match;
		const size_t idx2 = (idx + 1u) & kMask;
		if (entries[idx2].addr == addr) return entries[idx2].match;
		return -1;
	}
	void Store(uint64_t addr, int match) {
		const size_t idx = ((addr >> 6u) ^ (addr >> 15u)) & kMask;
		if (entries[idx].match == -1 || entries[idx].addr == addr) {
			entries[idx] = {addr, static_cast<int8_t>(match)};
		} else {
			entries[(idx + 1u) & kMask] = {addr, static_cast<int8_t>(match)};
		}
	}
};
double                     g_taa_last = 0;
std::atomic<uint64_t>      g_taa_busy {0}; // invocations left to the title (a guest read could not be made)
struct RasterInputs {
	std::array<uint32_t, 32> ud {};
	uint32_t have = 0;
	uint64_t output = 0;
	bool valid = false;
	ShaderTextureResource history {};
};
uint64_t g_raster_consumer = 0;
std::map<uint64_t, ShaderTextureResource> g_raster_output_views;
std::mutex g_raster_mutex;
RasterInputs g_raster_inputs;
std::shared_ptr<Snapshot>  g_composite_taa; // latest render-sized TAA inputs, under g_mutex
// taa.output_consumer: the latest TAA capture waiting for its consumer pass, and that pass's output image (under g_mutex)
std::shared_ptr<Snapshot>  g_consumer_taa;
ShaderTextureResource      g_consumer_out {};
uint64_t                   g_consumer_out_at = 0;
bool                       g_consumer_out_valid = false;
std::map<uint64_t, bool>   g_consumer_shaders; // under g_taa_mutex
double                    g_composite_time = 0;
uint64_t                  g_early_mask      = 0; // same-frame game history-control mask copied before TAA bypass
uint64_t                  g_early_guides    = 0; // the TAA invocation whose depth/motion HLX's regions hold, under g_mutex
uint64_t                  g_early_fg_id     = 0; // TAA invocation whose fg_guides.s ran early (before post), under g_mutex
int                       g_early_fg_set    = -1; // guide set reserved by early fg_guides.s, adopted at TakeComposite
void FgDropEarlySetLocked() {
	g_early_fg_set = -1;
	g_early_fg_id  = 0;
}
// KYTY_HLX_EARLY_GUIDES=0: the composite copies depth and motion itself, as before (the title has reused them by then).
bool GameHistoryMaskWanted() {
    static const bool enabled = [] {
        const char* e = std::getenv("KYTY_GTA_TAA_MASK");
        return e != nullptr && e[0] == 49;
    }();
    return enabled && Prof().taa_composite_table && Prof().taa_hash == 0xbe611ec637b50b49ull;
}
bool EarlyGuidesWanted() {
	static const bool v = [] {
		const char* e = std::getenv("KYTY_HLX_EARLY_GUIDES");
		return e == nullptr || e[0] != '0';
	}();
	return v;
}
HlxLifetime::Arm g_arm; // under g_mutex
void DropCompositeLocked() {
	// The separate writer token still prevents reuse until the early EOP.
	if (g_early_fg_set >= 0) FgComplete(g_early_fg_set, false);
	FgDropEarlySetLocked();
	g_arm = {};
	g_composite_taa.reset();
	g_early_guides = g_early_mask = 0;
}
std::atomic<bool>         g_composite_kept_taa {false}; // true when the armed TAA invocation kept the title's TAA running
uint64_t                  g_deferred_taa_sequence = 0;
// KYTY_UPSCALER_COMPOSITE_KEEP_TAA=1 (table_bicubic_v1): the title's TAA keeps running and cleans its own noise (dithered
// transparency, screen-space effects); HLX upscales its resolved, post-processed image at the composite with no jitter.
bool CompositeKeepsTaa() {
	static const bool v = [] {
		const char* e = std::getenv("KYTY_UPSCALER_COMPOSITE_KEEP_TAA");
		return e != nullptr && e[0] == '1';
	}();
	return v && Prof().taa_composite_table;
}
// KYTY_HLX_DESPECKLE=0: the composite route copies the title's scene into HLX's colour input as it is. By default the
// copy clamps each pixel to its 8 neighbours (despeckle4.s): the route skips the title's TAA, which would have averaged
// away the scene's single-pixel noise (PPSA38500's stochastic water reflections: black specks HLX keeps as detail).
int DespeckleMode() {
	static const int mode = [] {
		const char* value = std::getenv("KYTY_HLX_DESPECKLE");
		return value == nullptr ? 1 : value[0] == '0' ? 0 : value[0] == '2' ? 2 : 1;
	}();
	return mode;
}

// Clamp HDR highlights before the title's bloom. Zero retains the exposure copy.
uint32_t GlintRank() {
	static const uint32_t rank = [] {
		const char* value = std::getenv("KYTY_HLX_GLINT_RANK");
		return value != nullptr && value[0] >= '1' && value[0] <= '4' && value[1] == '\0'
		           ? static_cast<uint32_t>(value[0] - '0') : 0u;
	}();
	return rank;
}
bool StrictTemporal() {
	static const bool enabled = [] {
		const char* e = std::getenv("KYTY_GTA_TEMPORAL");
		return e && std::strcmp(e, "1") == 0 && VerifiedGtaGuideTitle() && GtaProfileBuild() != nullptr;
	}();
	return enabled;
}
bool CompositeRouteWanted() {
	return Prof().taa_startup_presets && Prof().taa_composite_hash != 0 && g_level.load() > 0 && GetMode() == Mode::Hlx && !PssrSession();
}
template <class T>
void SetField(Snapshot& s, unsigned o, T v) {
	std::memcpy(s.p.data() + o, &v, sizeof(v));
}
} // namespace

namespace {
std::array<std::atomic<uint64_t>, 9> g_taa_diag {}; // [6] inputs reused, [7] jitter predicted, [8] composite reused
// table_bicubic_v1: the last TAA invocation whose four descriptors were read (under g_mutex), and the jitter history.
Resource        g_taa_good[4];
LiveGuard::Stamp g_taa_good_stamp; // (under g_mutex) its generation and time: never reused across a resize
LiveGuard::JitterRing g_jitter_ring;
std::mutex            g_jitter_mutex;
// Records this invocation's jitter, or (unread) predicts it: the title's sequence repeats with a period P (Halton-like,
// exact floats), found from the last 2P invocations of this render generation. Returns whether `j` holds a value.
bool JitterRecordOrPredict(uint64_t index, bool have, float* j) {
	std::lock_guard lock(g_jitter_mutex);
	bool predicted = false;
	const bool ok = g_jitter_ring.RecordOrPredict(index, g_render_generation.load(std::memory_order_acquire), have, j, &predicted);
	if (predicted) g_taa_diag[7].fetch_add(1, std::memory_order_relaxed);
	return ok;
}

// ---- KYTY_GTA_IMAGE_PROBE=1: per render generation and size, what HLX was given and what the frame showed ----------
// Read-only: nothing here changes a frame. One summary line per 600 TAA invocations and at each generation or size
// change: the route counts (LiveGuard::Route), the jitter range HLX got (LiveGuard::JitterRange), and the title's
// 1x1 exposure image as read from guest memory (GTA VI's TAA reads it at [2,272]; logged, never given to HLX: the
// composite route's HLX input is the display-referred scene after the title's own exposure and tone mapping).
// GTA VI's TAA be611ec637b50b49 bindings, all at user data 2 + offset (the 11-26 pass captures, profile notes).
struct ProbeBindingName {
	const char* name;
	uint32_t    off;
};
constexpr ProbeBindingName kProbeBindings[8] = {{"color", 208},          {"depth", 112},         {"motion", 304},
                                                 {"history_read", 432},   {"history_write", 528}, {"exposure", 272},
                                                 {"mask", 336},           {"output", 624}};
constexpr size_t kBindHistRead = 3, kBindHistWrite = 4, kBindMask = 6, kBindOutput = 7;
struct ImageProbe {
	std::mutex             m;
	uint64_t               generation = 0;
	uint32_t               w = 0, h = 0;
	LiveGuard::JitterRange jitter;
	LiveGuard::JitterPhases phases; // the sequence's period over the observed (read, not predicted) offsets
	bool                   jitter_told = false;
	LiveGuard::RouteCounts routes;
	uint64_t               invocations = 0;
	double                 since       = 0;
	// the TAA's bindings (ProbeBindings): shapes, and identities across invocations (bases compared, never logged)
	struct Binding {
		uint32_t fmt = 0, w = 0, h = 0, tile = 0, meta = 0, read = 0;
		std::array<uint64_t, 4> bases {};
		uint32_t distinct = 0; // up to 4, then "4+"
	};
	std::array<Binding, 8> bind {};
	std::array<uint64_t, 8> prev_base {};
	bool     prev_valid = false;
	uint64_t bind_n = 0, hist_pingpong = 0, hist_inplace = 0, mask_same = 0, mask_prev_write = 0, mask_alias = 0;
	// exposure image
	uint32_t exp_reads = 0, exp_failed = 0, exp_format = 0, exp_w = 0, exp_h = 0, exp_tile = 0, exp_meta = 0;
	float    exp_min[4] {}, exp_max[4] {}, exp_last[4] {};
};
ImageProbe g_probe;
// Caller holds g_probe.m.
void ProbeFlushLocked(const char* why) {
	ImageProbe& p = g_probe;
	if (p.invocations != 0 || p.routes.Get(LiveGuard::Route::Hlx) != 0) {
		const auto& r = p.routes;
		LogJson("{\"event\":\"gta_image_probe\",\"why\":\"%s\",\"generation\":%llu,\"render\":[%u,%u],\"seconds\":%.2f,\"level\":%d,"
		        "\"routes\":{\"armed\":%llu,\"hlx\":%llu,\"lost\":%llu,\"wait_size\":%llu,\"wait_helper\":%llu,\"live_transition\":%llu},"
		        "\"hlx_share\":%.4f,\"jitter\":{\"n\":%u,\"max_abs\":[%.4f,%.4f],\"verdict\":\"%s\","
		        "\"period\":%u,\"distinct\":%u,\"mean\":[%.4f,%.4f],\"observed\":%llu,\"gaps\":%llu,\"phases\":\"%s\"},"
		        "\"exposure\":{\"reads\":%u,\"failed\":%u,\"format\":%u,\"size\":[%u,%u],\"tile\":%u,\"meta\":%u,"
		        "\"last\":[%.6g,%.6g,%.6g,%.6g],\"min\":[%.6g,%.6g,%.6g,%.6g],\"max\":[%.6g,%.6g,%.6g,%.6g]}}",
		        why, static_cast<unsigned long long>(p.generation), p.w, p.h, MonoSec() - p.since, g_level.load(),
		        static_cast<unsigned long long>(r.Get(LiveGuard::Route::Armed)), static_cast<unsigned long long>(r.Get(LiveGuard::Route::Hlx)),
		        static_cast<unsigned long long>(r.Lost()), static_cast<unsigned long long>(r.Get(LiveGuard::Route::WaitSize)),
		        static_cast<unsigned long long>(r.Get(LiveGuard::Route::WaitHelper)),
		        static_cast<unsigned long long>(r.Get(LiveGuard::Route::LiveTransition)), r.HlxShare(), p.jitter.Count(), p.jitter.MaxX(),
		        p.jitter.MaxY(), p.jitter.Verdict(), p.phases.Period(), p.phases.Distinct(), p.phases.MeanX(), p.phases.MeanY(),
		        static_cast<unsigned long long>(p.phases.Observed()), static_cast<unsigned long long>(p.phases.Gaps()), p.phases.Verdict(),
		        p.exp_reads, p.exp_failed, p.exp_format, p.exp_w, p.exp_h, p.exp_tile, p.exp_meta,
		        p.exp_last[0], p.exp_last[1], p.exp_last[2], p.exp_last[3], p.exp_min[0], p.exp_min[1], p.exp_min[2], p.exp_min[3],
		        p.exp_max[0], p.exp_max[1], p.exp_max[2], p.exp_max[3]);
	}
	if (p.bind_n != 0) {
		std::string b = "{\"event\":\"gta_taa_bindings\",\"generation\":" + std::to_string(p.generation) + ",\"render\":[" +
		                std::to_string(p.w) + "," + std::to_string(p.h) + "],\"invocations\":" + std::to_string(p.bind_n) +
		                ",\"history_read_is_previous_write\":" + std::to_string(p.hist_pingpong) +
		                ",\"history_read_is_this_write\":" + std::to_string(p.hist_inplace) +
		                ",\"mask_same_as_previous\":" + std::to_string(p.mask_same) +
		                ",\"mask_is_previous_write\":" + std::to_string(p.mask_prev_write) +
		                ",\"mask_aliases_other\":" + std::to_string(p.mask_alias) + ",\"bindings\":{";
		for (size_t i = 0; i < p.bind.size(); i++) {
			const auto& x = p.bind[i];
			char        one[224];
			std::snprintf(one, sizeof(one), "%s\"%s\":{\"reads\":%u,\"fmt\":%u,\"size\":[%u,%u],\"tile\":%u,\"meta\":%u,\"distinct_images\":%u}",
			              i ? "," : "", kProbeBindings[i].name, x.read, x.fmt, x.w, x.h, x.tile, x.meta, x.distinct); // (5: more than four)
			b += one;
		}
		b += "}}";
		LogJson("%s", b.c_str());
	}
	p.routes      = {};
	p.invocations = 0;
	p.since       = MonoSec();
	p.exp_reads = p.exp_failed = 0;
	p.bind       = {};
	p.prev_valid = false;
	p.bind_n = p.hist_pingpong = p.hist_inplace = p.mask_same = p.mask_prev_write = p.mask_alias = 0;
}
// Caller holds g_probe.m: a new generation or render size starts new statistics (the old ones are logged).
void ProbeEnterLocked(uint32_t w, uint32_t h) {
	ImageProbe&    p = g_probe;
	const uint64_t g = g_render_generation.load(std::memory_order_acquire);
	if (g == p.generation && w == p.w && h == p.h) return;
	ProbeFlushLocked(g != p.generation ? "generation" : "size");
	p.generation  = g;
	p.w           = w;
	p.h           = h;
	p.jitter.Reset();
	p.phases.Reset();
	p.jitter_told = false;
	for (int i = 0; i < 4; i++) p.exp_min[i] = p.exp_max[i] = p.exp_last[i] = 0.0f;
	p.exp_format = p.exp_w = p.exp_h = p.exp_tile = p.exp_meta = 0;
}
// One TAA invocation of the composite route (w x h: its render size), or one composite (Route::Hlx).
void ProbeRoute(LiveGuard::Route r, uint32_t w, uint32_t h) {
	if (!ImageProbeWanted()) return;
	std::lock_guard lock(g_probe.m);
	if (r != LiveGuard::Route::Hlx) ProbeEnterLocked(w, h);
	g_probe.routes.Add(r);
	if (r != LiveGuard::Route::Hlx && ++g_probe.invocations >= 600) ProbeFlushLocked("window");
}
// `observed`: read from the title's constants this invocation (a predicted value is a gap in the phase evidence).
void ProbeJitter(float jx, float jy, uint32_t w, uint32_t h, bool observed) {
	if (!ImageProbeWanted()) return;
	std::lock_guard lock(g_probe.m);
	ProbeEnterLocked(w, h);
	if (observed) {
		g_probe.phases.Add(jx, jy);
	} else {
		g_probe.phases.Gap();
	}
	if (g_probe.jitter.Add(jx, jy) && !g_probe.jitter_told) {
		g_probe.jitter_told = true;
		const auto& ph      = g_probe.phases;
		LogJson("{\"event\":\"gta_jitter_range\",\"generation\":%llu,\"render\":[%u,%u],\"n\":%u,\"max_abs\":[%.4f,%.4f],\"verdict\":\"%s\","
		        "\"period\":%u,\"distinct\":%u,\"mean\":[%.4f,%.4f],\"gaps\":%llu,\"phases\":\"%s\"}",
		        static_cast<unsigned long long>(g_probe.generation), w, h, g_probe.jitter.Count(), g_probe.jitter.MaxX(),
		        g_probe.jitter.MaxY(), g_probe.jitter.Verdict(), ph.Period(), ph.Distinct(), ph.MeanX(), ph.MeanY(),
		        static_cast<unsigned long long>(ph.Gaps()), ph.Verdict());
	}
}
// The TAA's 1x1 exposure image (GTA VI: [2,272], RGBA32F per the 11-26 captures): its descriptor and first texel, every
// 30th invocation. A texel at (0, 0) is at the image's base in every tiling mode; a metadata-compressed one is not read.
void ProbeExposure(const uint32_t* ud, uint32_t ud_have, uint64_t index, uint32_t w, uint32_t h) {
	if (!ImageProbeWanted() || index % 30 != 0) return;
	TitleProfile::Path path;
	path.ud   = 2;
	path.offs = {272};
	ShaderTextureResource t {};
	uint64_t              at = 0;
	float                 v[4] {};
	const bool desc = ReadPath(ud, ud_have, path, t.fields, 32, &at);
	const bool one  = desc && t.Width5() == 0 && t.Height5() == 0 && t.Base40() >= 0x10000 && !t.MetaCompress();
	const bool read = one && TryRead(t.Base40(), v, sizeof(v)) == sizeof(v);
	std::lock_guard lock(g_probe.m);
	ProbeEnterLocked(w, h);
	ImageProbe& p = g_probe;
	if (desc) {
		p.exp_format = static_cast<uint32_t>(t.Format());
		p.exp_w      = t.Width5() + 1u;
		p.exp_h      = t.Height5() + 1u;
		p.exp_tile   = static_cast<uint32_t>(t.TileMode());
		p.exp_meta   = t.MetaCompress() ? 1u : 0u;
	}
	if (!read || !std::isfinite(v[0]) || !std::isfinite(v[1]) || !std::isfinite(v[2]) || !std::isfinite(v[3])) {
		p.exp_failed++;
		return;
	}
	for (int i = 0; i < 4; i++) {
		p.exp_min[i]  = p.exp_reads == 0 ? v[i] : std::fmin(p.exp_min[i], v[i]);
		p.exp_max[i]  = p.exp_reads == 0 ? v[i] : std::fmax(p.exp_max[i], v[i]);
		p.exp_last[i] = v[i];
	}
	p.exp_reads++;
}
// Every TAA invocation (KYTY_GTA_IMAGE_PROBE): the eight bindings' descriptors from the title's own table, compared
// with the previous invocation's. A ping-pong history shows history_read == the previous history_write; the R8 image at
// [2,336] (KYTY_GTA_TAA_MASK feeds it as reactive/bias; verified from captured planes as GTA VI's per-frame reactive
// particle mask) shows whether it stays one stable image distinct from TAA history writes. Read-only.
void ProbeBindings(const uint32_t* ud, uint32_t ud_have, uint32_t w, uint32_t h) {
	if (!ImageProbeWanted()) return;
	std::array<ShaderTextureResource, 8> t {};
	std::array<bool, 8>                  ok {};
	for (size_t i = 0; i < t.size(); i++) {
		TitleProfile::Path path;
		path.ud   = 2;
		path.offs = {kProbeBindings[i].off};
		ok[i]     = ReadPath(ud, ud_have, path, t[i].fields, 32) && !t[i].IsNull();
	}
	std::lock_guard lock(g_probe.m);
	ProbeEnterLocked(w, h);
	ImageProbe& p = g_probe;
	std::array<uint64_t, 8> base {};
	for (size_t i = 0; i < t.size(); i++) {
		if (!ok[i]) continue;
		auto& x = p.bind[i];
		base[i] = t[i].Base40();
		x.read++;
		x.fmt  = static_cast<uint32_t>(t[i].Format());
		x.w    = t[i].Width5() + 1u;
		x.h    = t[i].Height5() + 1u;
		x.tile = static_cast<uint32_t>(t[i].TileMode());
		x.meta = t[i].MetaCompress() ? 1u : 0u;
		if (std::find(x.bases.begin(), x.bases.begin() + std::min<uint32_t>(x.distinct, 4u), base[i]) == x.bases.begin() + std::min<uint32_t>(x.distinct, 4u)) {
			if (x.distinct < 4u) x.bases[x.distinct] = base[i];
			x.distinct = std::min<uint32_t>(x.distinct + 1u, 5u); // 5: more than four
		}
	}
	p.bind_n++;
	if (base[kBindHistRead] != 0 && base[kBindHistRead] == base[kBindHistWrite]) p.hist_inplace++;
	if (base[kBindMask] != 0) {
		for (size_t i = 0; i < base.size(); i++) {
			if (i != kBindMask && base[i] == base[kBindMask]) {
				p.mask_alias++;
				break;
			}
		}
	}
	if (p.prev_valid) {
		if (base[kBindHistRead] != 0 && base[kBindHistRead] == p.prev_base[kBindHistWrite]) p.hist_pingpong++;
		if (base[kBindMask] != 0 && base[kBindMask] == p.prev_base[kBindMask]) p.mask_same++;
		if (base[kBindMask] != 0 && (base[kBindMask] == p.prev_base[kBindHistWrite] || base[kBindMask] == p.prev_base[kBindOutput])) {
			p.mask_prev_write++;
		}
	}
	p.prev_base  = base;
	p.prev_valid = true;
}
// A patched copy whose original could not be hashed: never a profile's shader, and nothing to read again.
bool PatchedUnhashed(uint64_t shader) {
	uint64_t h = 0;
	return Libs::Graphics::NativeGpu::NativePatchedShaderHash(shader, &h) && h == 0;
}
// Is the shader at `shader` the profile's TAA pass (its code hash, cached per address)?
bool TaaShaderMatch(uint64_t shader) {
	if (shader == 0) return false;
	thread_local FastShaderCache tl_cache;
	const uint32_t gen = g_taa_cache_gen.load(std::memory_order_acquire);
	if (const int hit = tl_cache.Lookup(shader, gen); hit >= 0) {
		return hit != 0;
	}
	const TitleProfile& P = Prof();
	bool matched = false;
	{
		std::lock_guard lock(g_taa_mutex);
		auto            it = g_taa_shaders.find(shader);
		if (it == g_taa_shaders.end()) {
			const uint64_t h = CodeHash64(shader);
			if (h == 0 && !PatchedUnhashed(shader)) return false; // (unreadable now: asked again at its next dispatch)
			if (g_taa_shaders.size() > 65536) {
				g_taa_shaders.clear();
				g_taa_cache_gen.fetch_add(1, std::memory_order_release);
			}
			it = g_taa_shaders.emplace(shader, h != 0 && h == P.taa_hash).first;
			// KYTY_NATIVE_UPSCALER_LOG_SHADERS=1: every distinct compute shader the TAA match sees, with its code hash (to
			// compare a profile's taa.shader_hash with what the title runs).
			if (static const bool log_shaders = std::getenv("KYTY_NATIVE_UPSCALER_LOG_SHADERS") != nullptr; log_shaders) {
				LogJson("{\"event\":\"taa_candidate\",\"address\":\"0x%llx\",\"hash\":\"0x%016llx\"}", static_cast<unsigned long long>(shader),
				        static_cast<unsigned long long>(h));
			}
			if (it->second) {
				LogJson("{\"event\":\"taa_shader\",\"address\":\"0x%llx\",\"hash\":\"0x%016llx\"}", static_cast<unsigned long long>(shader),
				        static_cast<unsigned long long>(h));
			}
		}
		matched = it->second;
	}
	tl_cache.Store(shader, matched);
	return matched;
}
bool ConsumerShaderMatch(uint64_t shader) {
	const TitleProfile& P = Prof();
	if (P.taa_out_consumer_hash == 0 || shader == 0) return false;
	thread_local FastShaderCache tl_cache;
	const uint32_t gen = g_consumer_cache_gen.load(std::memory_order_acquire);
	if (const int hit = tl_cache.Lookup(shader, gen); hit >= 0) {
		return hit != 0;
	}
	bool matched = false;
	{
		std::lock_guard lock(g_taa_mutex);
		auto            it = g_consumer_shaders.find(shader);
		if (it == g_consumer_shaders.end()) {
			const uint64_t h = CodeHash64(shader);
			if (h == 0 && !PatchedUnhashed(shader)) return false;
			if (g_consumer_shaders.size() > 65536) {
				g_consumer_shaders.clear();
				g_consumer_cache_gen.fetch_add(1, std::memory_order_release);
			}
			it = g_consumer_shaders.emplace(shader, h != 0 && h == P.taa_out_consumer_hash).first;
			if (it->second) LogJson("{\"event\":\"taa_output_consumer\",\"address\":\"0x%llx\"}", static_cast<unsigned long long>(shader));
		}
		matched = it->second;
	}
	tl_cache.Store(shader, matched);
	return matched;
}
// Where the TAA pass runs and how often it is captured, every 5 s while it appears (diagnostic): direct dispatches on the
// graphics / compute rings, indirect ones, captures made, captures lost to an unreadable descriptor.
std::atomic<double>                  g_taa_diag_t {0.0};
void TaaDiagLog() {
	if (Common::QuietPlay()) return;
	const double now = MonoSec(), last = g_taa_diag_t.load(std::memory_order_relaxed);
	if (now - last < 5.0) return;
	double expect = last;
	if (!g_taa_diag_t.compare_exchange_strong(expect, now)) return;
	LogJson("{\"event\":\"taa_dispatches\",\"direct_graphics\":%llu,\"direct_compute\":%llu,\"indirect_graphics\":%llu,"
	        "\"indirect_compute\":%llu,\"captured\":%llu,\"read_failed\":%llu,\"inputs_reused\":%llu,\"jitter_predicted\":%llu,\"composite_reused\":%llu}",
	        static_cast<unsigned long long>(g_taa_diag[0].load()), static_cast<unsigned long long>(g_taa_diag[1].load()),
	        static_cast<unsigned long long>(g_taa_diag[2].load()), static_cast<unsigned long long>(g_taa_diag[3].load()),
	        static_cast<unsigned long long>(g_taa_diag[4].load()), static_cast<unsigned long long>(g_taa_diag[5].load()),
	        static_cast<unsigned long long>(g_taa_diag[6].load()), static_cast<unsigned long long>(g_taa_diag[7].load()),
	        static_cast<unsigned long long>(g_taa_diag[8].load()));
}
} // namespace

bool TaaWanted() {
	return Prof().taa && !PssrSession();
}
bool TaaDispatchInterested(uint64_t shader, bool compute_ring) {
	const TitleProfile& P = Prof();
	if (!P.taa || PssrSession()) return false;
	if (P.taa_depth_target) return true;
	if (P.taa_raster) return !compute_ring && TaaRasterConsumerMatch(shader);
	if (TaaShaderMatch(shader)) return true;
	if (P.taa_out_consumer_hash != 0 && ConsumerShaderMatch(shader)) return true;
	static const bool diag_active = [] {
		const char* a = std::getenv("KYTY_NATIVE_UPSCALER_LOG_TABLE");
		const char* b = std::getenv("KYTY_NATIVE_UPSCALER_FIND_IMAGE");
		return (a != nullptr && *a != '\0') || (b != nullptr && *b != '\0');
	}();
	return diag_active;
}
// The translator, at a DISPATCH_INDIRECT while a TAA profile is loaded: counted only (diagnostic).
void TaaNoteIndirect(uint64_t shader, bool compute_ring) {
	if (Common::QuietPlay()) return;
	if (!Prof().taa || !TaaShaderMatch(shader)) return;
	g_taa_diag[compute_ring ? 3 : 2].fetch_add(1, std::memory_order_relaxed);
	TaaDiagLog();
}

// ---- frame generation's HUD-less frame (taa.hudless): the scene the title's final composite draws its UI over ----
namespace {
std::mutex               g_hl_mutex;
std::map<uint64_t, bool> g_hl_shaders; // pixel shader address -> is the profile's UI composite
} // namespace
bool FgHudlessShaderMatch(uint64_t ps) {
	if (Prof().taa_hl_hash == 0 || ps == 0 || !FgHudlessWanted()) return false;
	thread_local FastShaderCache tl_cache;
	const uint32_t gen = g_hl_cache_gen.load(std::memory_order_acquire);
	if (const int hit = tl_cache.Lookup(ps, gen); hit >= 0) {
		return hit != 0;
	}
	bool matched = false;
	{
		std::lock_guard lock(g_hl_mutex);
		auto            it = g_hl_shaders.find(ps);
		if (it == g_hl_shaders.end()) {
			const auto hash = CodeHash64(ps);
			if (hash == 0 && !PatchedUnhashed(ps)) return false;
			if (g_hl_shaders.size() > 4096) {
				g_hl_shaders.clear();
				g_hl_cache_gen.fetch_add(1, std::memory_order_release);
			}
			it = g_hl_shaders.emplace(ps, hash != 0 && hash == Prof().taa_hl_hash).first;
		}
		matched = it->second;
	}
	tl_cache.Store(ps, matched);
	return matched;
}
bool FgHudlessWanted() {
	return g_fg.hl_bytes != 0 && g_fg.state.load(std::memory_order_relaxed) == 2 && FgWanted();
}
namespace {
bool EmitHudless(const ShaderTextureResource& t, uint64_t id, std::vector<uint32_t>& ib, bool mirror_x, bool encoded = false, bool composite = false);
}
bool FgHudlessDraw(uint64_t ps, const uint32_t* ud, uint32_t ud_have, std::vector<uint32_t>& ib, uint64_t& writer) {
	const TitleProfile& P = Prof();
	static const bool capture_native_hudless = [] {
        const char* value = std::getenv("KYTY_FRAMEGEN_NATIVE_TAA_HUDLESS");
        return value != nullptr && value[0] == '1';
    }();
    const bool native_hudless = capture_native_hudless && P.taa_hl_rgba8 && P.taa_composite_table && GetMode() == Mode::Off;
    if (P.taa_hl_replay || (P.taa_hl_rgba8 && !native_hudless) || P.taa_hl_hash == 0 || ps == 0 || !FgHudlessWanted()) return false;
	if (!FgHudlessShaderMatch(ps)) return false;
	// One HUD-less frame per boundary: the frame whose guides were emitted last (FgEmit) is the one composited now.
	const uint64_t id = g_fg_translated.load(std::memory_order_acquire);
	if (id == 0 || g_fg.hl_last.load(std::memory_order_relaxed) == id) return false;
	ShaderTextureResource t {};
	uint64_t              at = 0;
	if (!ResolvePath(ud, ud_have, P.taa_hl_scene, &at) || TryRead(at, t.fields, 32) != 32 || !Plain2D(t) ||
	    static_cast<uint32_t>(t.Format()) != (native_hudless ? P.taa_composite_scene_format : 71u)) {
		static std::atomic<unsigned> bad {0};
		if (bad.fetch_add(1) < 3) {
			LogJson("{\"event\":\"hudless_skipped\",\"why\":\"scene T# not as the profile says\",\"format\":%u}",
			        static_cast<unsigned>(t.Format()));
		}
		return false;
	}
	if (!EmitHudless(t, id, ib, P.taa_display_mirror_x, native_hudless && P.taa_composite_ldr, native_hudless)) return false;
	if (native_hudless) writer = id;
	return true;
}
bool FgHudlessReplayDraw(uint64_t ps, const uint32_t* ud, uint32_t have, std::vector<uint32_t>& ib) {
	const auto& P = Prof();
	if (!P.taa_hl_replay || !FgHudlessShaderMatch(ps)) return false;
	static std::atomic<unsigned> seen {0};
	if (seen.fetch_add(1) < 3) LogJson("{\"event\":\"hudless_replay_inputs\",\"have\":%u,\"scene_format\":%u,\"ui_format\":%u}", have, (ud[1] >> 20u) & 511u, (ud[9] >> 20u) & 511u);
	if ((have & 0xffffu) != 0xffffu) return false;
	const uint64_t id = g_fg_translated.load(std::memory_order_acquire);
	if (id == 0 || g_fg.hl_last.load(std::memory_order_relaxed) == id) {
  static unsigned n=0; if(n++<3) LogJson("{\"event\":\"hudless_replay_wait\",\"boundary\":%llu,\"last\":%llu}",
   (unsigned long long)id, (unsigned long long)g_fg.hl_last.load()); return false;
 }
 ShaderTextureResource scene {}, ui {};
	std::memcpy(scene.fields, ud, 32);
	std::memcpy(ui.fields, ud + 8, 32);
	// During gameplay without UI the title binds a valid 1x1 black texture (type 8).
	// Its layout is irrelevant here: the entire UI descriptor is replaced with our transparent 2D texture.
	if (!Plain2D(scene) || ui.IsNull() || static_cast<uint32_t>(ui.Format()) != 71u ||
	    scene.Width5() + 1u > g_fg.hl_src_w || scene.Height5() + 1u > g_fg.hl_src_h) {
  static unsigned n=0; if(n++<3) LogJson("{\"event\":\"hudless_replay_texture_reject\",\"scene\":[%u,%u,%u,%u],\"ui\":[%u,%u,%u,%u],\"capacity\":[%u,%u]}",
   (unsigned)scene.Type(),scene.Depth(),scene.Width5()+1u,scene.Height5()+1u,
   (unsigned)ui.Type(),ui.Depth(),ui.Width5()+1u,ui.Height5()+1u,g_fg.hl_w,g_fg.hl_h); return false;
 }
	// A valid private linear texture, with transparent texels. Preserve the title's sampler and scene constants.
	const uint64_t zero = g_dev.control.va + kTransparentUi;
	ui.fields[0] = static_cast<uint32_t>(zero >> 8u);
	ui.fields[1] = static_cast<uint32_t>(zero >> 40u) | (71u << 20u) | (3u << 30u);
	ui.fields[2] = (31u >> 2u) | (31u << 14u);
	ui.fields[3] = 4u | (5u << 3u) | (6u << 6u) | (7u << 9u) | (9u << 28u);
	ui.fields[4] = ui.fields[5] = ui.fields[6] = ui.fields[7] = 0;
	ib.push_back(Pkt3(0x76, 9, false)); // SPI_SHADER_USER_DATA_PS_8..15
	ib.push_back(0x014u);
	ib.insert(ib.end(), ui.fields, ui.fields + 8);
	return true;
}

bool FgHudlessReplayCopy(uint64_t display, uint32_t w, uint32_t h, uint32_t tile, std::vector<uint32_t>& ib) {
	if (!Prof().taa_hl_replay || display == 0 || w != g_fg.hl_src_w || h != g_fg.hl_src_h || tile != 27u) {
  static unsigned n=0; if(n++<3) LogJson("{\"event\":\"hudless_replay_copy_reject\",\"size\":[%u,%u],\"tile\":%u,\"capacity\":[%u,%u]}",w,h,tile,g_fg.hl_w,g_fg.hl_h); return false;
 }
	// CB format 10_10_10_2 UNORM, standard component order, single-sample render-target tile (validated by caller).
	ShaderTextureResource t {};
	t.fields[0] = static_cast<uint32_t>(display >> 8u);
	t.fields[1] = static_cast<uint32_t>(display >> 40u) | (50u << 20u) | (((w - 1u) & 3u) << 30u);
	t.fields[2] = ((w - 1u) >> 2u) | ((h - 1u) << 14u);
	// Astro's display is A2R10G10B10: load R from bits 20..29, B from 0..9. The linear HUD-less image
	// is A2B10G10R10, matching the presenter's channel conversion.
	t.fields[3] = 6u | (5u << 3u) | (4u << 6u) | (7u << 9u) | (tile << 20u) | (9u << 28u);
	return EmitHudless(t, g_fg_translated.load(std::memory_order_acquire), ib, false, true);
}

namespace {
bool EmitHudless(const ShaderTextureResource& t, uint64_t id, std::vector<uint32_t>& ib, bool mirror_x, bool encoded, bool composite) {
	if (!FgHudlessWanted() || id == 0 || g_fg.hl_last.load(std::memory_order_relaxed) == id) return false;
	const uint32_t sw = t.Width5() + 1u, sh = t.Height5() + 1u;
	uint32_t w = sw, h = sh;
	bool downsample = false;
	if (g_fg.hl_h != 0 && sh > g_fg.hl_h) {
		h          = g_fg.hl_h;
		w          = static_cast<uint32_t>(static_cast<uint64_t>(sw) * h / sh);
		downsample = true;
	}
	if (w == 0 || h == 0 || w > g_fg.hl_w || h > g_fg.hl_h) return false;
	if (FgStrictHudless() && (w != g_fg.hl_w || h != g_fg.hl_h)) return false;
    std::unique_lock<std::mutex> owner(g_fg.mutex, std::defer_lock);
    unsigned k = 0;
    if (Prof().taa_hl_rgba8 || composite) {
        owner.lock();
        if (!FgHudlessWanted() || g_fg.hl_last.load() == id) return false;
        bool found = false;
        for (unsigned i = 0; i < g_fg.set.size(); ++i) {
            const int state = g_fg.set[i].load(std::memory_order_acquire);
            if ((state == 1 || state == 2) && !g_fg.hud_writer[i] && g_fg.frame[i].seq == id) {
                k = i; found = true; break;
            }
        }
        // Never overwrite a slot already owned by the presenter.
        if (!found) return false;
    } else {
        k = g_fg.hl_next.fetch_add(1) % g_fg.hl_id.size();
    }
	g_fg.hl_id[k].store(0, std::memory_order_release); // (being rewritten: no frame until the new id)
	const uint64_t off = g_fg.hl_base + k * g_fg.hl_bytes;
	const uint64_t tab = kHudlessTables + k * 128u;
	{
		// Fast bit-exact raw 32_UINT copy when 1:1 already-encoded uncompressed RGBA8_UNORM with XYZW swizzle.
		const bool raw_rgba8 = !downsample && encoded && Prof().taa_hl_rgba8 && !t.MetaCompress() && !t.WriteCompress() &&
		                       static_cast<uint32_t>(t.Format()) == 56u &&
		                       (t.fields[3] & 0xfffu) == (4u | (5u << 3u) | (6u << 6u) | (7u << 9u));
		auto* p = reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + tab);
		for (unsigned i = 0; i < 8; i++) p[i] = t.fields[i];
		if (raw_rgba8) p[1] = (t.fields[1] & ~(0x1ffu << 20u)) | (20u << 20u); // 8_8_8_8_UNORM -> 32_UINT
		const uint64_t base = g_fg.buf.va + off;
		p[8]  = static_cast<uint32_t>(base);
		p[9]  = (static_cast<uint32_t>(base >> 32u) & 0xffffu) | (4u << 16u); // STRIDE 4
		p[10] = w * h;                                                          // NUM_RECORDS (pitch = width)
		p[11] = 4u | (5u << 3u) | (6u << 6u) | (7u << 9u) | (20u << 12u) | (1u << 24u); // 32_UINT
		p[12] = mirror_x ? 1u : 0u;
		p[13] = encoded ? 1u : 0u;
		p[14] = Prof().taa_hl_rgba8 ? 1u : 0u; // (fg_hudless.s: an 8_8_8_8 display)
		p[15] = raw_rgba8 ? 2u : (downsample ? 1u : 0u);
		// Bilinear clamp-to-edge S# (+0x40) and {1/w, 1/h} (+0x50) for direct working-height downsampling.
		const auto clamp  = static_cast<uint32_t>(Prospero::SamplerClampMode::kClampLastTexel);
		const auto linear = static_cast<uint32_t>(Prospero::SamplerFilter::kBilinear);
		p[16] = clamp | (clamp << 3u) | (clamp << 6u);
		p[17] = 0u;
		p[18] = (linear << 20u) | (linear << 22u);
		p[19] = 0u;
		const float inv[2] = {1.0f / static_cast<float>(w), 1.0f / static_cast<float>(h)};
		uint32_t    inv_u[2] {};
		std::memcpy(inv_u, inv, sizeof(inv_u));
		p[20] = inv_u[0];
		p[21] = inv_u[1];
	}
	const uint64_t code = g_dev.control.va + kCodeFgHudless, tva = g_dev.control.va + tab;
	const uint32_t rsrc1 = ((16u / 4u) - 1u) | (0xc0u << 12u) | (1u << 21u) | (1u << 30u); // 16 VGPRs wave64, denorms, DX10_CLAMP, MEM_ORDERED
	const uint32_t rsrc2 = (5u << 1u) | (1u << 7u) | (1u << 8u);                          // 5 user SGPRs, TGID_X, TGID_Y
	SetSh(ib, 0x20Cu, {static_cast<uint32_t>(code >> 8u), static_cast<uint32_t>(code >> 40u)});
	SetSh(ib, 0x212u, {rsrc1, rsrc2});
	SetSh(ib, 0x228u, {0u});
	SetSh(ib, 0x204u, {0u, 0u, 0u, 64u, 1u, 1u});
	SetSh(ib, 0x240u, {static_cast<uint32_t>(tva), static_cast<uint32_t>(tva >> 32u), w, h, w});
	ib.push_back(Pkt3(0x15, 4, false)); // DISPATCH_DIRECT (graphics ring)
	ib.push_back((w + 7u) / 8u);
	ib.push_back((h + 7u) / 8u);
	ib.push_back(1u);
	ib.push_back(1u | (1u << 2u) | (1u << 6u));
	g_fg.hl_fw[k] = w;
	g_fg.hl_fh[k] = h;
	if ((PssrVerify() || composite) && owner.owns_lock()) g_fg.hud_writer[k] = id;
	g_fg.hl_id[k].store(id, std::memory_order_release);
	g_fg.hl_last.store(id, std::memory_order_relaxed);
	static std::atomic<unsigned> logged {0};
	if (logged.fetch_add(1) < 2) {
		LogJson("{\"event\":\"hudless\",\"boundary\":%llu,\"slot\":%u,\"size\":[%u,%u],\"scene\":\"0x%llx\"}",
		        static_cast<unsigned long long>(id), k, w, h, static_cast<unsigned long long>(t.Base40()));
	}
	return true;
}
} // namespace

// ---- a resolve with two outputs (taa.outputs): which one is displayed ---------------------------------------------
// One of them is read back by the next invocation as its history; the other is the displayed image, the one HLX
// writes. Until consecutive invocations have shown which, the title's resolve is not replaced.
namespace {
std::atomic<int> g_out_pick {-1}; // index into taa_outputs of the displayed image; -1 undecided
std::mutex       g_out_mutex;
uint64_t         g_out_prev[2] {};
int              g_out_votes[2] {};

bool OutputsDecided() {
	return Prof().taa_outputs.size() != 2 || g_out_pick.load(std::memory_order_acquire) >= 0;
}
const TitleProfile::Path& OutputPath(const TitleProfile& P) {
	if (P.taa_outputs.size() != 2) return P.taa_output;
	const int k = g_out_pick.load(std::memory_order_acquire);
	return P.taa_outputs[k < 0 ? 0 : k];
}
void ObserveOutputs(const TitleProfile& P, const uint32_t* ud, uint32_t have) {
	if (P.taa_outputs.size() != 2 || P.taa_history.empty() || g_out_pick.load(std::memory_order_acquire) >= 0) return;
	ShaderTextureResource o[2], h;
	if (!ReadPath(ud, have, P.taa_outputs[0], o[0].fields, 32) || !ReadPath(ud, have, P.taa_outputs[1], o[1].fields, 32) ||
	    !ReadPath(ud, have, P.taa_history[0], h.fields, 32)) {
		return;
	}
	std::lock_guard lock(g_out_mutex);
	for (int i = 0; i < 2; i++) {
		if (g_out_prev[i] != 0 && h.Base40() == g_out_prev[i]) g_out_votes[i]++;
	}
	g_out_prev[0] = o[0].Base40();
	g_out_prev[1] = o[1].Base40();
	for (int i = 0; i < 2; i++) {
		if (g_out_votes[i] >= 8 && g_out_votes[1 - i] == 0) {
			g_out_pick.store(1 - i, std::memory_order_release);
			LogJson("{\"event\":\"taa_outputs\",\"history\":%d,\"displayed\":%d,\"votes\":%d,\"displayed_va\":\"0x%llx\",\"history_va\":\"0x%llx\"}", i,
			        1 - i, g_out_votes[i], static_cast<unsigned long long>(o[1 - i].Base40()), static_cast<unsigned long long>(o[i].Base40()));
		}
	}
	static bool told = false;
	if (!told && g_out_votes[0] >= 8 && g_out_votes[1] >= 8) {
		told = true;
		LogJson("{\"event\":\"taa_outputs\",\"ambiguous\":[%d,%d]}", g_out_votes[0], g_out_votes[1]);
	}
}
} // namespace

// ---- a TAA that reads no depth (taa.depth null): the frame's depth target ----------------------------------------
// The translator reports the depth buffer of every draw that writes depth (NoteDepthTarget). A plain read of that
// memory is only right when it is not HTILE-compressed, so the descriptor comes from the title: any dispatch whose
// user data holds a 2D 32_FLOAT T# of exactly such a buffer (ASTRO BOT: its depth-of-field composite) gives the
// descriptor, kept per buffer (double-buffered depth: one each). The TAA then takes the newest target of its colour
// image's size and that target's descriptor.
namespace {
struct DepthTarget {
	uint64_t base = 0;
	uint32_t w = 0, h = 0, zinfo = 0;
	uint64_t seq = 0, draws = 0;
};
std::mutex                                  g_dt_mutex;
std::array<DepthTarget, 16>                 g_dt {};
uint64_t                                    g_dt_seq = 0;
std::map<uint64_t, ShaderTextureResource>   g_dt_tsharp; // depth buffer -> a descriptor the title samples it with
std::atomic<uint64_t>                       g_dt_found {0}, g_dt_missing {0};

// Caller holds g_dt_mutex.
const DepthTarget* FindTarget(uint64_t base) {
	for (const auto& t: g_dt) {
		if (t.base == base) return &t;
	}
	return nullptr;
}

// Every dispatch while a depth target is wanted: a 32_FLOAT 2D descriptor in the user data that names a depth buffer.
void DepthDonorScan(uint64_t shader, const uint32_t* ud, uint32_t have) {
	for (uint32_t k = 0; k + 8 <= 16; k++) {
		const uint32_t need = 0xffu << k;
		if ((have & need) != need) continue;
		ShaderTextureResource t;
		std::memcpy(t.fields, ud + k, 32);
		if (t.IsNull() || static_cast<uint32_t>(t.Format()) != 22 || t.Type() != Prospero::ImageType::kColor2D || t.BaseLevel() != 0 ||
		    t.Depth() != 0 || t.BaseArray5() != 0) {
			continue;
		}
		std::lock_guard lock(g_dt_mutex);
		const DepthTarget* dt = FindTarget(t.Base40());
		if (dt == nullptr || dt->w != t.Width5() + 1u || dt->h != t.Height5() + 1u) continue;
		const bool known = g_dt_tsharp.count(t.Base40()) != 0;
		if (!known && g_dt_tsharp.size() >= 16) g_dt_tsharp.erase(g_dt_tsharp.begin());
		g_dt_tsharp[t.Base40()] = t;
		if (!known) {
			LogJson("{\"event\":\"taa_depth\",\"donor\":\"0x%016llx\",\"ud\":%u,\"base\":\"0x%llx\",\"size\":[%u,%u],\"meta_compress\":%d,"
			        "\"z_info\":\"0x%08x\"}",
			        static_cast<unsigned long long>(CodeHash64(shader)), k, static_cast<unsigned long long>(t.Base40()), dt->w, dt->h,
			        t.MetaCompress() ? 1 : 0, dt->zinfo);
		}
	}
}

// The depth for a TAA whose colour image is `colour`: the newest depth target of that size with a title descriptor.
bool DepthForTaa(const ShaderTextureResource& colour, ShaderTextureResource* out, uint64_t* where) {
	const uint32_t w = colour.Width5() + 1u, h = colour.Height5() + 1u;
	std::lock_guard lock(g_dt_mutex);
	const DepthTarget* best = nullptr;
	for (const auto& t: g_dt) {
		if (t.base != 0 && t.w == w && t.h == h && (best == nullptr || t.seq > best->seq)) best = &t;
	}
	const auto it = best != nullptr ? g_dt_tsharp.find(best->base) : g_dt_tsharp.end();
	const bool ok = it != g_dt_tsharp.end();
	const uint64_t n = (ok ? g_dt_found : g_dt_missing).fetch_add(1) + 1;
	if ((ok && (n <= 2 || n % 1800 == 0)) || (!ok && (n <= 3 || n % 600 == 0))) {
		std::string list;
		for (const auto& t: g_dt) {
			if (t.base == 0) continue;
			char e[160];
			std::snprintf(e, sizeof(e), "%s{\"base\":\"0x%llx\",\"size\":[%u,%u],\"z_info\":\"0x%08x\",\"age\":%llu,\"draws\":%llu,\"descriptor\":%d}",
			              list.empty() ? "" : ",", static_cast<unsigned long long>(t.base), t.w, t.h, t.zinfo,
			              static_cast<unsigned long long>(g_dt_seq - t.seq), static_cast<unsigned long long>(t.draws),
			              g_dt_tsharp.count(t.base) != 0 ? 1 : 0);
			list += e;
		}
		LogJson("{\"event\":\"taa_depth\",\"%s\":%llu,\"colour\":[%u,%u],\"chosen\":\"0x%llx\",\"targets\":[%s]}", ok ? "found" : "missing",
		        static_cast<unsigned long long>(n), w, h, static_cast<unsigned long long>(best != nullptr ? best->base : 0), list.c_str());
	}
	if (!ok) return false;
	*out = it->second;
	if (where != nullptr) *where = 0;
	return true;
}
} // namespace

bool DepthTargetWanted() {
	return Prof().taa && Prof().taa_depth_target;
}
void NoteDepthTarget(uint64_t base, uint32_t w, uint32_t h, uint32_t zinfo) {
	thread_local uint64_t last = 0;
	thread_local uint64_t pending = 0; // draws on `last` since the lock was last taken
	if (base == last && ++pending < 64) return;
	std::lock_guard lock(g_dt_mutex);
	if (base == last) {
		for (auto& t: g_dt) {
			if (t.base == base) t.draws += pending;
		}
		pending = 0;
		return;
	}
	last = base;
	pending = 0;
	const uint64_t seq = ++g_dt_seq;
	DepthTarget* slot = nullptr;
	for (auto& t: g_dt) {
		if (t.base == base) {
			slot = &t;
			break;
		}
	}
	if (slot == nullptr) {
		slot = &g_dt[0];
		for (auto& t: g_dt) {
			if (t.seq < slot->seq) slot = &t;
		}
		*slot = DepthTarget {};
		slot->base = base;
	}
	slot->w     = w;
	slot->h     = h;
	slot->zinfo = zinfo;
	slot->seq   = seq;
	slot->draws++;
}

bool TaaBoundaryBeforeDispatch() { return Prof().taa_raster; }
bool TaaRasterShaderMatch(uint64_t shader) { return Prof().taa_raster && TaaShaderMatch(shader); }

bool TaaRasterConsumerMatch(uint64_t shader) {
 if (!Prof().taa_raster || shader == 0) return false;
 static std::mutex mutex;
 static std::map<uint64_t, bool> shaders;
 std::lock_guard lock(mutex);
 auto it = shaders.find(shader);
 if (it == shaders.end()) {
  const auto h=CodeHash64(shader); if (h == 0 && !PatchedUnhashed(shader)) return false;
  const auto& alternatives=Prof().taa_consumer_hashes;
  it=shaders.emplace(shader,h != 0 && (h == Prof().taa_consumer_hash || std::find(alternatives.begin(),alternatives.end(),h)!=alternatives.end())).first;
 }
 return it->second;
}
void TaaRasterCapture(uint64_t shader, const uint32_t* ud, uint32_t have, uint64_t output) {
	if (!Prof().taa_raster || output == 0 || !TaaShaderMatch(shader)) return;
	RasterInputs inputs;
	std::copy(ud, ud + 32, inputs.ud.begin());
	inputs.have = have;
	inputs.output = output;
	inputs.valid = true;
	std::lock_guard lock(g_raster_mutex);
	g_raster_inputs = inputs;
}

void TaaCapture(uint64_t packet, uint64_t shader, const uint32_t* ud, uint32_t ud_have, bool compute_ring) {
	const TitleProfile& P = Prof();
	if (P.taa && P.taa_depth_target) DepthDonorScan(shader, ud, ud_have);
	RasterInputs raster;
	ShaderTextureResource raster_output {};
	if (P.taa_raster) {
		if (compute_ring || !TaaRasterConsumerMatch(shader) || (ud_have & 0xffu) != 0xffu) return;
		std::memcpy(raster_output.fields, ud, 32); // consumer's actual source T#, not a fabricated render-target view
		{
			std::lock_guard lock(g_raster_mutex);
			g_raster_consumer = shader;
			if (Plain2D(raster_output)) {
				if (g_raster_output_views.size() > 16) g_raster_output_views.clear();
				g_raster_output_views[raster_output.Base40()] = raster_output;
			}
			raster = g_raster_inputs;
			g_raster_inputs.valid = false; // never reuse another frame's raster inputs
		}
		if (!raster.valid || raster.output != raster_output.Base40() || !Plain2D(raster_output)) return;
		ud = raster.ud.data();
		ud_have = raster.have;
	} else if (!P.taa || !TaaShaderMatch(shader)) {
		if (P.taa && P.taa_out_consumer_hash != 0 && ConsumerShaderMatch(shader)) {
			ShaderTextureResource out {};
			uint64_t              at = 0;
			if (ReadPath(ud, ud_have, P.taa_out_consumer_output, out.fields, 32, &at) && Plain2D(out)) {
				std::lock_guard lock(g_mutex);
				g_consumer_out       = out;
				g_consumer_out_at    = at;
				g_consumer_out_valid = true;
				if (g_consumer_taa != nullptr && g_consumer_taa->res[kOutput].t.Base40() == out.Base40()) {
					auto s = g_consumer_taa;
					g_consumer_taa.reset();
					g_consumer_taa_pending.store(false, std::memory_order_release);
					s->packet = packet;
					s->shader = shader;
					if (g_pending.size() >= 32) g_pending.pop_front();
					g_pending.push_back(s);
					g_pending_count.store(static_cast<uint32_t>(g_pending.size()), std::memory_order_release);
				}
			}
			return;
		}
		// KYTY_NATIVE_UPSCALER_FIND_IMAGE=0xBASE (diagnostic): every compute shader that reaches an image at that base
		// address (user data 0..7 inline, or the table at user data 12, slots 0..352), once per shader and slot, to find
		// the pass that writes a title's scene image (Marvel's Wolverine's temporal upscaler, 2026-11-15).
		// KYTY_NATIVE_UPSCALER_LOG_TABLE=0xADDR (diagnostic): the images a shader at that address reaches, as the
		// KYTY_NATIVE_UPSCALER_LOG_SHADERS table of a profile's TAA pass (first 3 dispatches, then every 2000th).
		static const uint64_t table_at = [] {
			const char* v = std::getenv("KYTY_NATIVE_UPSCALER_LOG_TABLE");
			return v != nullptr ? std::strtoull(v, nullptr, 0) : 0ull;
		}();
		if (static std::atomic<int> at_logs {0}; table_at != 0 && shader == table_at && [&] { const int n = at_logs.fetch_add(1); return n < 3 || (n % 2000 == 0 && n <= 20000); }()) {
			std::string list;
			for (int off = -1; off <= 352; off += off < 0 ? 1 : 32) {
				TitleProfile::Path    q;
				ShaderTextureResource t {};
				q.ud = off < 0 ? 0u : 12u;
				if (off < 0) q.inline_ud = true; else q.offs = {static_cast<uint32_t>(off)};
				if (!ReadPath(ud, ud_have, q, t.fields, 32, nullptr)) continue;
				char one[160];
				std::snprintf(one, sizeof(one), "%s{\"slot\":%d,\"format\":%u,\"w\":%u,\"h\":%u,\"type\":%u,\"base\":\"0x%llx\"}",
				              list.empty() ? "" : ",", off, static_cast<unsigned>(t.Format()), t.Width5() + 1u, t.Height5() + 1u,
				              static_cast<unsigned>(t.Type()), static_cast<unsigned long long>(t.Base40()));
				list += one;
			}
			LogJson("{\"event\":\"taa_table\",\"shader\":\"0x%llx\",\"hash\":\"0x%016llx\",\"images\":[%s]}", static_cast<unsigned long long>(shader),
			        static_cast<unsigned long long>(CodeHash64(shader)), list.c_str());
		}
		static const uint64_t find = [] {
			const char* v = std::getenv("KYTY_NATIVE_UPSCALER_FIND_IMAGE");
			return v != nullptr ? std::strtoull(v, nullptr, 0) : 0ull;
		}();
		if (find != 0) {
			static std::mutex                         find_mutex;
			static std::set<std::pair<uint64_t, int>> found_pairs;
			static std::map<uint64_t, int>            looked; // each shader's first 4 dispatches only
			{
				std::lock_guard lock(find_mutex);
				if (looked.size() > 4096 || ++looked[shader] > 4) return;
			}
			// slot = table user-data pair * 1000 + byte offset, or -1 - n for an image held inline from user data n
			auto check = [&](const TitleProfile::Path& q, int slot) {
				ShaderTextureResource t {};
				if (!ReadPath(ud, ud_have, q, t.fields, 32, nullptr) || t.Base40() != find) return;
				std::lock_guard lock(find_mutex);
				if (!found_pairs.emplace(shader, slot).second || found_pairs.size() > 512) return;
				LogJson("{\"event\":\"image_user\",\"shader\":\"0x%llx\",\"hash\":\"0x%016llx\",\"slot\":%d,\"format\":%u,\"w\":%u,\"h\":%u,\"compute_ring\":%d}",
				        static_cast<unsigned long long>(shader), static_cast<unsigned long long>(CodeHash64(shader)), slot,
				        static_cast<unsigned>(t.Format()), t.Width5() + 1u, t.Height5() + 1u, compute_ring ? 1 : 0);
			};
			for (uint32_t u = 0; u + 8 <= 16; u += 4) {
				TitleProfile::Path q;
				q.ud = u;
				q.inline_ud = true;
				check(q, -1 - static_cast<int>(u));
			}
			for (uint32_t u = 0; u + 1 < 16; u += 2) {
				for (uint32_t off = 0; off <= 512; off += 32) {
					TitleProfile::Path q;
					q.ud   = u;
					q.offs = {off};
					check(q, static_cast<int>(u * 1000u + off));
				}
			}
		}
		return;
	}
	// A missed draw must not borrow the previous frame if this capture fails.
	if (CompositeRouteWanted()) {
		std::lock_guard guard(g_mutex);
		DropCompositeLocked();
	}
	g_taa_diag[compute_ring ? 1 : 0].fetch_add(1, std::memory_order_relaxed);
	TaaDiagLog();
	static std::once_flag found;
	std::call_once(found, [&] {
		LogJson("{\"event\":\"fingerprint\",\"ok\":1,\"profile\":\"%s\",\"taa_shader\":\"0x%016llx\"}", P.title.c_str(),
		        static_cast<unsigned long long>(P.taa_hash));
		EnsureTaaSettings();
		g_title_state = 1;
	});
	// (table_bicubic_v1 titles) The TAA's descriptor table, and the calibrated jitter's block, read once each: every
	// descriptor read below is then served from them (TryRead), not one GemBacking lock attempt per field.
	const uint64_t taa_index = g_taa_diag[0].load(std::memory_order_relaxed) + g_taa_diag[1].load(std::memory_order_relaxed);
	ReadCacheScope prefetch;
	bool           prefetched = !P.taa_composite_table;
	if (P.taa_composite_table && P.taa_color.Valid() && !P.taa_color.inline_ud && P.taa_color.ud + 1u < 32u &&
	    ((ud_have >> P.taa_color.ud) & 3u) == 3u) {
		const uint32_t u   = P.taa_color.ud;
		const bool     cal = P.taa_calibrate && g_cal_state.load(std::memory_order_acquire) == 2;
		uint32_t       need = 0;
		auto first = [&](const TitleProfile::Path& q, uint32_t tail) {
			if (q.Valid() && !q.inline_ud && q.ud == u && !q.offs.empty()) need = std::max(need, q.offs[0] + (q.offs.size() == 1 ? tail : 8u));
		};
		first(P.taa_color, 32);
		first(P.taa_depth, 32);
		first(P.taa_motion, 32);
		first(OutputPath(P), 32);
		if (cal && !g_cal.jitter_buffer) first(g_cal.jitter_path, 8);
		const uint64_t table = (static_cast<uint64_t>(ud[u]) | (static_cast<uint64_t>(ud[u + 1u]) << 32u)) & 0xffffffffffffull;
		prefetched = need != 0 && need <= sizeof(ReadBlock::data) && prefetch.Add(table, (need + 15u) & ~15u);
		const uint32_t jlo = std::min(g_cal.jitter_dword, g_cal.jitter_dword_y), jhi = std::max(g_cal.jitter_dword, g_cal.jitter_dword_y);
		if (prefetched && cal && !g_cal.jitter_buffer && g_cal.jitter_path.ud == u && g_cal.jitter_path.offs.size() == 2) {
			uint32_t two[2] {};
			if (TryRead(table + g_cal.jitter_path.offs[0], two, 8) == 8) {
				const uint64_t block = ((static_cast<uint64_t>(two[0]) | (static_cast<uint64_t>(two[1]) << 32u)) & 0xffffffffffffull) + g_cal.jitter_path.offs[1];
				const bool     proj  = P.taa_composite_table && StrictTemporal() && jlo >= 16u && jhi <= 31u;
				const uint32_t blo   = proj ? 16u : jlo;
				const uint32_t bhi   = proj ? 31u : jhi;
				prefetch.Add(block + blo * 4u, (bhi - blo + 1u) * 4u);
			}
		} else if (prefetched && cal && g_cal.jitter_buffer) {
			// a buffer descriptor (V#) at the path, the floats at its base: both into the cache
			uint64_t vat = 0;
			uint32_t vsharp[4] {};
			if (ResolvePath(ud, ud_have, g_cal.jitter_path, &vat) && prefetch.Add(vat, 16) && TryRead(vat, vsharp, 16) == 16) {
				const uint64_t base = static_cast<uint64_t>(vsharp[0]) | (static_cast<uint64_t>(vsharp[1] & 0xffffu) << 32u);
				if (base >= 0x10000) prefetch.Add(base + jlo * 4u, (jhi - jlo + 1u) * 4u);
			}
		}
	}
	// KYTY_NATIVE_UPSCALER_LOG_SHADERS=1: the first captures list every image the pass reaches (its user data 0..7 inline,
	// and the table at user data 12, slots 0..352), to assign a static route's roles (colour, depth, motion) from the data.
	if (static std::atomic<int> table_logs {0}; std::getenv("KYTY_NATIVE_UPSCALER_LOG_SHADERS") != nullptr && [&] { const int n = table_logs.fetch_add(1); return n < 3 || (n % 2000 == 0 && n <= 20000); }()) {
		std::string list;
		for (int off = -1; off <= 352; off += off < 0 ? 1 : 32) {
			TitleProfile::Path    q;
			ShaderTextureResource t {};
			q.ud = off < 0 ? 0u : 12u;
			if (off < 0) q.inline_ud = true; else q.offs = {static_cast<uint32_t>(off)};
			uint64_t at = 0;
			if (!ReadPath(ud, ud_have, q, t.fields, 32, &at)) continue;
			char one[160];
			std::snprintf(one, sizeof(one), "%s{\"slot\":%d,\"format\":%u,\"w\":%u,\"h\":%u,\"type\":%u,\"base\":\"0x%llx\"}",
			              list.empty() ? "" : ",", off, static_cast<unsigned>(t.Format()), t.Width5() + 1u, t.Height5() + 1u,
			              static_cast<unsigned>(t.Type()), static_cast<unsigned long long>(t.Base40()));
			list += one;
		}
		LogJson("{\"event\":\"taa_table\",\"shader\":\"0x%llx\",\"images\":[%s]}", static_cast<unsigned long long>(shader), list.c_str());
	}
	Snapshot                   s {};
	const bool strict = P.taa_composite_table && StrictTemporal() && GetMode() == Mode::Hlx && !Calibrating();
	s.source_id = taa_index;
	s.generation = g_render_generation.load(std::memory_order_acquire);
	if (P.taa_raster && !raster.history.IsNull()) {
		s.raster_history.t = raster.history;
		s.raster_history.present = true;
	}
	ObserveOutputs(P, ud, ud_have);
	if (uint32_t flag = 0; ReadPath(ud, ud_have, P.taa_keep_flag, &flag, sizeof(flag)) && flag != 0) {
		s.keep_taa = true;
	}
	const TitleProfile::Path*  paths[4] = {&P.taa_color, &P.taa_depth, &P.taa_motion, &OutputPath(P)};
	const unsigned             slot[4]  = {kColor, kDepth, kMotion, kOutput};
	for (unsigned k = 0; k < 4; k++) {
		uint64_t at = 0;
		auto&    r  = s.res[slot[k]];
		const bool read = P.taa_raster && slot[k] == kOutput ? (r.t = raster_output, true)
		                  : slot[k] == kDepth && P.taa_depth_target ? DepthForTaa(s.res[kColor].t, &r.t, &at)
		                                                          : ReadPath(ud, ud_have, *paths[k], r.t.fields, 32, &at);
		if (!read) {
			// (table_bicubic_v1) A frame whose descriptors could not be read takes the last frame's: GTA VI's TAA reads
			// the same render targets every frame; otherwise that frame would keep the title's TAA and the picture would
			// alternate between it and HLX (seen 11-27: 25 % of frames, flicker). Only while they are recent.
			bool reused = false;
			if (P.taa_composite_table) {
				std::lock_guard lock(g_mutex);
				if (LiveGuard::Reusable(g_taa_good_stamp, g_render_generation.load(std::memory_order_acquire), MonoSec(), 0.5)) {
					for (unsigned q = 0; q < 4; q++) s.res[slot[q]] = g_taa_good[q];
					reused = true;
				}
			}
			if (!reused) {
				g_taa_busy.fetch_add(1);
				g_taa_diag[5].fetch_add(1, std::memory_order_relaxed);
				return;
			}
			s.reused = true;
			g_taa_diag[6].fetch_add(1, std::memory_order_relaxed);
			break;
		}
		r.handle  = at;
		r.present = true;
		if (P.taa_format[k] != 0 && static_cast<uint32_t>(r.t.Format()) != P.taa_format[k]) {
			char why[128];
			std::snprintf(why, sizeof(why), "TAA %s format %u, profile says %u", kNames[slot[k]], static_cast<unsigned>(r.t.Format()), P.taa_format[k]);
			std::lock_guard guard(g_mutex);
			NoteFailure(false, why);
			return;
		}
	}
	// In strict mode only a real read renews the lease. A run of failed reads must expire.
	if (P.taa_composite_table && (!strict || !s.reused) && s.res[kColor].present && s.res[kDepth].present && s.res[kMotion].present && s.res[kOutput].present) {
		std::lock_guard lock(g_mutex);
		for (unsigned q = 0; q < 4; q++) g_taa_good[q] = s.res[slot[q]];
		g_taa_good_stamp = {strict ? s.generation : g_render_generation.load(std::memory_order_acquire), MonoSec(), true};
	}
	if (P.taa_out_consumer_hash != 0) {
		// The scene image the consumer pass writes is this TAA's output (known once that pass ran once).
		std::lock_guard lock(g_mutex);
		if (!g_consumer_out_valid) return;
		s.res[kOutput].t      = g_consumer_out;
		s.res[kOutput].handle = g_consumer_out_at;
	}
    if (GameHistoryMaskWanted()) {
        TitleProfile::Path path;
        path.ud = 2;
        path.offs = {336};
        auto& mask = s.res[kReactive];
        uint64_t at = 0;
        // Never reuse a previous frame mask. Verified from captured planes as GTA VI's per-frame R8 reactive/particle mask.
        const uint32_t mw = s.res[kColor].t.Width5() + 1u, mh = s.res[kColor].t.Height5() + 1u;
        const bool ok = ReadPath(ud, ud_have, path, mask.t.fields, 32, &at) &&
                        (strict ? Temporal::GtaMaskView(mask.t, s.res[kColor].t, s.res[kDepth].t, s.res[kMotion].t, s.res[kOutput].t, mw, mh)
                                : (Plain2D(mask.t) && static_cast<uint32_t>(mask.t.Format()) == 1u &&
                                   mask.t.Base40() != 0 && mask.t.Width5() == s.res[kColor].t.Width5() &&
                                   mask.t.Height5() == s.res[kColor].t.Height5() &&
                                   mask.t.Base40() != s.res[kColor].t.Base40() &&
                                   mask.t.Base40() != s.res[kDepth].t.Base40() &&
                                   mask.t.Base40() != s.res[kMotion].t.Base40() &&
                                   mask.t.Base40() != s.res[kOutput].t.Base40()));
        if (ok) {
            mask.handle = at;
            mask.present = true;
        }
        if (UpscalerDiagnosticsWanted()) {
            static std::atomic<uint64_t> valid {0}, invalid {0};
            const auto n = mask.present ? valid.fetch_add(1, std::memory_order_relaxed) + 1 :
                                          invalid.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n == 1 || n % 600 == 0) {
                std::fprintf(stderr, "GTA history mask: descriptor %s valid=%llu invalid=%llu base=0x%llx %ux%u\n",
                             mask.present ? "valid" : "unavailable", static_cast<unsigned long long>(valid.load()),
                             static_cast<unsigned long long>(invalid.load()),
                             static_cast<unsigned long long>(mask.present ? mask.t.Base40() : 0),
                             mask.present ? mask.t.Width5() + 1u : 0, mask.present ? mask.t.Height5() + 1u : 0);
            }
        }
    }
	float    jitter[2] {};
	uint64_t ja = 0;
	if (!ResolvePath(ud, ud_have, P.taa_jitter, &ja) || TryRead(ja, jitter, 8) != 8 || !std::isfinite(jitter[0]) || !std::isfinite(jitter[1])) {
		jitter[0] = jitter[1] = 0.0f;
	}
	uint32_t rw = s.res[kColor].t.Width5() + 1u, rh = s.res[kColor].t.Height5() + 1u;
	uint32_t ow = s.res[kOutput].t.Width5() + 1u, oh = s.res[kOutput].t.Height5() + 1u;
	// The TAA's own sizes (dynamic resolution renders into part of the colour image), when the profile names them.
	auto size_at = [&](const TitleProfile::Path& path, uint32_t* w, uint32_t* h) {
		float    v[2] {};
		uint64_t a = 0;
		if (P.taa_sizes_integer && path.Valid() && ResolvePath(ud, ud_have, path, &a)) {
			uint32_t size[2] {};
			if (TryRead(a, size, sizeof(size)) == sizeof(size) && size[0] >= 64 && size[1] >= 64 && size[0] <= *w && size[1] <= *h) {
				*w = size[0]; *h = size[1];
			}
			return;
		}
		if (path.Valid() && ResolvePath(ud, ud_have, path, &a) && TryRead(a, v, 8) == 8 && std::isfinite(v[0]) && std::isfinite(v[1]) &&
		    v[0] >= 64.0f && v[1] >= 64.0f && v[0] <= static_cast<float>(*w) && v[1] <= static_cast<float>(*h)) {
			*w = static_cast<uint32_t>(v[0] + 0.5f);
			*h = static_cast<uint32_t>(v[1] + 0.5f);
		}
	};
	size_at(P.taa_render_size, &rw, &rh);
	size_at(P.taa_output_size, &ow, &oh);
	// The factor between HLX's output (the input's space) and what the title's TAA writes (exposure): a float in a
	// constant buffer the TAA reads, at the profile's V# path.
	float scale = 1.0f;
	if (P.taa_scale.Valid()) {
		uint64_t a = 0;
		uint32_t v[4] {};
		float    f = 0;
		if (ResolvePath(ud, ud_have, P.taa_scale, &a) && TryRead(a, v, 16) == 16) {
			const uint64_t base = static_cast<uint64_t>(v[0]) | (static_cast<uint64_t>(v[1] & 0xffffu) << 32u);
			if (TryRead(base + P.taa_scale_off, &f, 4) == 4 && std::isfinite(f) && f > 0.0f && f < 1e6f) scale = f;
		}
	}
	const double   now = MonoSec();
	double         dt  = 0;
	{
		std::lock_guard lock(g_taa_mutex);
		dt         = g_taa_last == 0 ? 0 : now - g_taa_last;
		g_taa_last = now;
	}
	float jx = jitter[0] * (P.taa_jitter_uv ? static_cast<float>(rw) : 1.0f) * P.taa_jitter_sign[0];
	float jy = jitter[1] * (P.taa_jitter_uv ? static_cast<float>(rh) : 1.0f) * P.taa_jitter_sign[1];
	float mvx = P.taa_mv_sign * static_cast<float>(rw), mvy = P.taa_mv_sign * static_cast<float>(rh);
	// A statically discovered TAA: what its calibration found (until then the title's TAA is not replaced, and
	// these stay neutral: no jitter, no exposure).
	const bool calibrated = P.taa_calibrate && g_cal_state.load(std::memory_order_acquire) == 2;
	if (P.taa_calibrate) {
		jx = jy = 0.0f;
		scale   = 1.0f;
	}
	bool read_j = false;
	if (calibrated) {
		float j[2] {};
		bool  have_j = ReadCalFloat(ud, ud_have, g_cal.jitter_buffer, g_cal.jitter_path, g_cal.jitter_dword, &j[0]) &&
		              ReadCalFloat(ud, ud_have, g_cal.jitter_buffer, g_cal.jitter_path, g_cal.jitter_dword_y, &j[1]);
		read_j = have_j; // (before the predictor: the probe's phase evidence takes only read offsets)
		if (P.taa_composite_table) have_j = JitterRecordOrPredict(taa_index, have_j, j);
		s.predicted = !read_j && have_j;
		if (strict && !have_j) return; // leave this dispatch intact, never inject a zero phase
		if (have_j) {
			const float ux = g_cal.jitter_units == Cal::JitterUnits::Uv ? static_cast<float>(rw)
			                 : g_cal.jitter_units == Cal::JitterUnits::Ndc ? 0.5f * static_cast<float>(rw) : 1.0f;
			const float uy = g_cal.jitter_units == Cal::JitterUnits::Uv ? static_cast<float>(rh)
			                 : g_cal.jitter_units == Cal::JitterUnits::Ndc ? 0.5f * static_cast<float>(rh) : 1.0f;
			jx = j[0] * ux;
			jy = j[1] * uy;
			if (g_cal.jitter_kx != 0 && g_cal.jitter_ky != 0) { // image-measured: FidelityFX jitter in render pixels
				// (2026-11-28) The scale was measured at one render size (KYTY_HLX_JITTER_CAL_SIZE, default 1920x1080: GTA VI's
				// calibration) and the constant is in NDC, so it grows with the render size: 2304x1296 needs 1.2x, 2560x1440 1.33x.
				static const std::pair<double, double> cal = [] {
					unsigned    w = 1920, hh = 1080;
					const char* e = std::getenv("KYTY_HLX_JITTER_CAL_SIZE");
					if (e != nullptr) std::sscanf(e, "%ux%u", &w, &hh);
					return std::pair<double, double> {w ? static_cast<double>(w) : 1920.0, hh ? static_cast<double>(hh) : 1080.0};
				}();
				jx = static_cast<float>(j[0] * g_cal.jitter_kx * static_cast<double>(rw) / cal.first);
				jy = static_cast<float>(j[1] * g_cal.jitter_ky * static_cast<double>(rh) / cal.second);
			}
		}
		mvx = static_cast<float>(g_cal.mv.sx * g_cal.mv.Ux(rw));
		mvy = static_cast<float>(g_cal.mv.sy * g_cal.mv.Uy(rh));
		float e = 0;
		if (!g_cal.exposure_none && ReadCalFloat(ud, ud_have, g_cal.exposure_buffer, g_cal.exposure_path, g_cal.exposure_dword, &e) &&
		    e > 0.0f && e < 1e6f) {
			scale = e;
		}
	}
	if (strict && !calibrated) return;
	if (strict) {
		const auto& color = s.res[kColor].t;
		const auto& depth = s.res[kDepth].t;
		const auto& motion = s.res[kMotion].t;
		const auto& output = s.res[kOutput].t;
		if (!Temporal::ValidOffsets(jx, jy, mvx, mvy) || !Temporal::GtaViews(color, depth, motion, output, rw, rh) ||
		    s.generation != g_render_generation.load(std::memory_order_acquire)) {
			LogJson(R"({"event":"temporal_reject","source":%llu,"why":"inputs"})", static_cast<unsigned long long>(taa_index));
			return;
		}
		if (!g_cal.jitter_buffer && g_cal.jitter_path.offs.size() == 2 &&
		    g_cal.jitter_dword >= 16u && g_cal.jitter_dword <= 31u &&
		    g_cal.jitter_dword_y >= 16u && g_cal.jitter_dword_y <= 31u) {
			uint64_t proj_base = 0;
			float    proj[16] {};
			if (ResolvePath(ud, ud_have, g_cal.jitter_path, &proj_base) &&
			    TryRead(proj_base + 16u * 4u, proj, sizeof(proj)) == sizeof(proj) &&
			    Temporal::ExtractReversedZCamera(proj, rw, rh, &s.camera)) {
				s.live_camera = true;
			}
		}
	}
	if (P.taa_composite_table && calibrated) {
		ProbeJitter(jx, jy, rw, rh, read_j);               // (KYTY_GTA_IMAGE_PROBE only)
		ProbeExposure(ud, ud_have, taa_index, rw, rh);
		ProbeBindings(ud, ud_have, rw, rh);
	}
	SetField<float>(s, 0x6e8, jx);
	SetField<float>(s, 0x6ec, jy);
	SetField<float>(s, 0x6f0, mvx);
	SetField<float>(s, 0x6f4, mvy);
	SetField<uint32_t>(s, 0x6f8, rw);
	SetField<uint32_t>(s, 0x6fc, rh);
	SetField<uint32_t>(s, 0x700, ow);
	SetField<uint32_t>(s, 0x704, oh);
	SetField<uint8_t>(s, 0x708, 0);    // sharpening off
	SetField<float>(s, 0x70c, 0.0f);
	SetField<float>(s, 0x710, dt > 0.001 && dt < 0.1 ? static_cast<float>(dt * 1e3) : 16.6667f);
	SetField<float>(s, 0x714, 1.0f);   // pre-exposure
	SetField<uint8_t>(s, 0x718, dt == 0 || dt > 0.5 ? 1 : 0); // a first frame or a pause: new history
	float cam_near = P.taa_near, cam_far = P.taa_far, cam_fov = P.taa_fov;
	if (s.live_camera) {
		uint32_t cam_flags = g_layout_flags.load(std::memory_order_acquire);
		if (cam_flags == 0) CalibratedHlxFlags(&cam_flags);
		Temporal::ApplyCameraPlanes(s.camera, cam_flags, &cam_near, &cam_far, &cam_fov);
	}
	SetField<float>(s, 0x71c, cam_near);
	SetField<float>(s, 0x720, cam_far);
	SetField<float>(s, 0x724, cam_fov);
	SetField<float>(s, 0x728, 1.0f);
	SetField<float>(s, 0x72c, scale);  // (HLX output -> the title's output; copy4_scale.s)
	std::lock_guard guard(g_mutex);
	// This shader can also run for an intermediate TAA image. With HLX, report
	// only the boundary actually accepted for replacement in TakeBoundary below.
	if (GetMode() != Mode::Hlx) {
		g_last_render = (rw << 16u) | (rh & 0xffffu);
		g_last_output = (ow << 16u) | (oh & 0xffffu);
	}
	s.stage       = 4;
	// Intermediate TAA work is not another displayed frame. Only the final
	// composite advances the sequence consumed by FG's temporal history.
	s.id          = CompositeRouteWanted() ? ++g_deferred_taa_sequence : ++g_sequence;
	s.packet      = packet;
	s.shader      = shader;
	g_taa_diag[4].fetch_add(1, std::memory_order_relaxed);
	if (Calibrating()) {
		if (P.taa_composite_table) {
			CalSnapshotAsync(s.id, ud, ud_have, rw, rh); // (its own thread: /proc/self/mem, then the lock; never the translator)
		} else {
			CalSnapshot(s.id, ud, ud_have, rw, rh); // (the same id its guide set gets: FgEmit's seq)
		}
	}
	NoteInvocation(s);
	std::shared_ptr<Snapshot> capture;
	if (CompositeRouteWanted() && rw == s.res[kOutput].t.Width5() + 1u && rh == s.res[kOutput].t.Height5() + 1u) {
		s.import_generation = g_import_uses.Generation();
		g_composite_taa = std::make_shared<Snapshot>(s);
		// Each composite consumes exactly one armed TAA. Share its capture
		// until the TAA boundary takes it out of the pending queue.
		capture = g_composite_taa;
	}
	// (diagnostic) The depth input's values at two moments of play: device depth lies in [0, 1], linear depth does not.
	if (!Common::QuietPlay() && (s.id == 2000 || s.id == 3000) && s.res[kDepth].present && static_cast<uint32_t>(s.res[kDepth].t.Format()) == 13u) {
		const auto*  p = reinterpret_cast<const volatile uint16_t*>(s.res[kDepth].t.Base40());
		const uint32_t n = std::min<uint32_t>(1u << 20u, (s.res[kDepth].t.Width5() + 1u) * (s.res[kDepth].t.Height5() + 1u));
		uint32_t     hist[8] {}, nan = 0;
		float        lo = 1e30f, hi = -1e30f;
		for (uint32_t i = 0; p != nullptr && i < n; i += 3) {
			const uint16_t hbits = p[i];
			const uint32_t e = (hbits >> 10u) & 31u, m = hbits & 1023u;
			const float    v = (hbits & 0x8000u ? -1.0f : 1.0f) *
			                (e == 0 ? std::ldexp(static_cast<float>(m), -24) : e == 31 ? INFINITY : std::ldexp(1.0f + m / 1024.0f, static_cast<int>(e) - 15));
			if (!std::isfinite(v)) { nan++; continue; }
			lo = std::min(lo, v);
			hi = std::max(hi, v);
			hist[v < 0 ? 0 : v < 0.01f ? 1 : v < 0.1f ? 2 : v < 0.5f ? 3 : v <= 1.0f ? 4 : v < 10.0f ? 5 : v < 1000.0f ? 6 : 7]++;
		}
		LogJson("{\"event\":\"depth_values\",\"invocation\":%llu,\"min\":%g,\"max\":%g,\"nonfinite\":%u,"
		        "\"hist\":{\"<0\":%u,\"<0.01\":%u,\"<0.1\":%u,\"<0.5\":%u,\"<=1\":%u,\"<10\":%u,\"<1000\":%u,\">=1000\":%u}}",
		        static_cast<unsigned long long>(s.id), lo, hi, nan, hist[0], hist[1], hist[2], hist[3], hist[4], hist[5], hist[6], hist[7]);
	}
	// KYTY_NATIVE_UPSCALER_LOG_RENDER=1 (diagnostic): every TAA invocation's render size with CLOCK_MONOTONIC ms (the
	// flip trace's clock), to see how the title's dynamic resolution follows the frame time.
	if (static const bool log_render = std::getenv("KYTY_NATIVE_UPSCALER_LOG_RENDER") != nullptr; log_render) {
		struct timespec now {};
		clock_gettime(CLOCK_MONOTONIC, &now);
		LogJson("{\"event\":\"rs\",\"id\":%llu,\"t\":%.2f,\"w\":%u,\"h\":%u}", static_cast<unsigned long long>(s.id),
		        static_cast<double>(now.tv_sec) * 1e3 + static_cast<double>(now.tv_nsec) / 1e6, rw, rh);
	}
	if (s.id <= 3 || s.id % 600 == 0) {
		LogJson("{\"event\":\"taa_capture\",\"ring\":\"%s\",\"invocation\":%llu,\"render\":[%u,%u],\"output\":[%u,%u],\"color_capacity\":[%u,%u],\"output_capacity\":[%u,%u],\"jitter_px\":[%.4f,%.4f],\"scale\":%.5g,"
		        "\"color\":\"0x%llx\",\"depth\":\"0x%llx\",\"motion\":\"0x%llx\",\"output_va\":\"0x%llx\",\"busy\":%llu}",
		        compute_ring ? "compute" : "graphics", static_cast<unsigned long long>(s.id), rw, rh, ow, oh, s.res[kColor].t.Width5() + 1u,
		        s.res[kColor].t.Height5() + 1u,
		        s.res[kOutput].t.Width5() + 1u, s.res[kOutput].t.Height5() + 1u, s.Field<float>(0x6e8), s.Field<float>(0x6ec), scale,
		        static_cast<unsigned long long>(s.res[kColor].t.Base40()), static_cast<unsigned long long>(s.res[kDepth].t.Base40()),
		        static_cast<unsigned long long>(s.res[kMotion].t.Base40()), static_cast<unsigned long long>(s.res[kOutput].t.Base40()),
		        static_cast<unsigned long long>(g_taa_busy.load()));
	}
	// KYTY_UPSCALER_RES_SCAN=rva_lo:rva_hi (diagnostic, once at invocations 600 and 3000, its own thread): the main module's
	// data between those RVAs, searched for the render size (u32 and float pairs) and 2/3, logged as RVAs with context.
	if (static const char* scan = std::getenv("KYTY_UPSCALER_RES_SCAN"); scan != nullptr && (s.id == 600 || s.id == 3000)) {
		const uint64_t lo = std::strtoull(scan, nullptr, 16), hi = std::strchr(scan, ':') ? std::strtoull(std::strchr(scan, ':') + 1, nullptr, 16) : 0;
		const uint32_t sw = rw, sh = rh, id = static_cast<uint32_t>(s.id);
		const uint64_t base = P.base;
		std::thread([lo, hi, sw, sh, id, base] {
			std::vector<uint8_t> buf(1u << 20);
			const float fw = static_cast<float>(sw), fh = static_cast<float>(sh), third = 0.6666667f;
			unsigned hits[3] {};
			uint8_t tab[16] {};
			const bool tab_ok = Read(base + 0x9ab8c20, tab, 16);
			char tabhex[40] {};
			for (int i = 0; i < 16; i++) std::snprintf(tabhex + i * 2, 3, "%02x", tab[i]);
			LogJson("{\"event\":\"res_scan\",\"at\":%u,\"range\":[\"0x%llx\",\"0x%llx\"],\"render\":[%u,%u],\"table_0x9ab8c20\":\"%s\",\"read\":%d}", id,
			        static_cast<unsigned long long>(lo), static_cast<unsigned long long>(hi), sw, sh, tabhex, tab_ok ? 1 : 0);
			for (uint64_t at = lo; at < hi; at += buf.size()) {
				const size_t n = static_cast<size_t>(std::min<uint64_t>(buf.size(), hi - at));
				iovec local {buf.data(), n}, remote {reinterpret_cast<void*>(base + at), n};
				if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != static_cast<ssize_t>(n)) continue;
				for (size_t o = 0; o + 8 <= n; o += 4) {
					uint32_t a, b;
					float    x, y;
					std::memcpy(&a, &buf[o], 4); std::memcpy(&b, &buf[o + 4], 4);
					std::memcpy(&x, &buf[o], 4); std::memcpy(&y, &buf[o + 4], 4);
					int kind = (a == sw && b == sh) ? 0 : (x == fw && y == fh) ? 1 : (x == third) ? 2 : -1;
					if (kind < 0 || hits[kind]++ >= 48) continue;
					char ctx[136] {};
					const size_t c0 = o >= 16 ? o - 16 : 0;
					for (size_t k = 0; k < 48 && c0 + k < n; k++) std::snprintf(ctx + k * 2, 3, "%02x", buf[c0 + k]);
					LogJson("{\"event\":\"res_scan_hit\",\"at\":%u,\"kind\":\"%s\",\"rva\":\"0x%llx\",\"context_from\":\"0x%llx\",\"bytes\":\"%s\"}", id,
					        kind == 0 ? "u32_pair" : kind == 1 ? "f32_pair" : "f32_two_thirds", static_cast<unsigned long long>(at + o),
					        static_cast<unsigned long long>(at + c0), ctx);
				}
			}
			LogJson("{\"event\":\"res_scan_done\",\"at\":%u,\"u32_pairs\":%u,\"f32_pairs\":%u,\"two_thirds\":%u}", id, hits[0], hits[1], hits[2]);
		}).detach();
	}
	if (P.taa_out_consumer_hash != 0) {
		g_consumer_taa = std::make_shared<Snapshot>(s); // taken at the consumer pass (TaaCapture's consumer branch)
		g_consumer_taa_pending.store(true, std::memory_order_release);
		return;
	}
	if (g_pending.size() >= 32) g_pending.pop_front();
	g_pending.push_back(capture ? std::move(capture) : std::make_shared<Snapshot>(s));
	g_pending_count.store(static_cast<uint32_t>(g_pending.size()), std::memory_order_release);
}

bool TakeRasterBoundary(uint64_t packet, uint64_t ps, const uint32_t* ud, uint32_t have,
                        uint64_t output, uint64_t history, uint32_t w, uint32_t h, Boundary* boundary) {
	if (!Prof().taa_raster || !TaaShaderMatch(ps) || GetMode() != Mode::Hlx || !RuntimeVerified() ||
	    g_dev.state.load(std::memory_order_acquire) != 2 || !g_hlx_healthy.load() || (have & 0xffffu) != 0xffffu) return false;
	ShaderTextureResource view {}, history_view {};
	uint64_t consumer = 0;
	std::memcpy(history_view.fields, ud + 8, 32);
	if (!Plain2D(history_view) || static_cast<uint32_t>(history_view.Format()) != 71u || history_view.MetaCompress() ||
	    history_view.WriteCompress() || history == 0 || history_view.Width5() + 1u != w || history_view.Height5() + 1u != h) return false;
	{
		std::lock_guard lock(g_raster_mutex);
		const auto it = g_raster_output_views.find(output);
		if (it == g_raster_output_views.end() || it->second.Width5() + 1u != w || it->second.Height5() + 1u != h ||
		    !g_raster_inputs.valid || g_raster_inputs.output != output) return false;
		view = it->second;
		consumer = g_raster_consumer;
		// The same uncompressed history allocation/layout, at this draw's actual alternating MRT address.
		history_view.fields[0] = static_cast<uint32_t>(history >> 8u);
		history_view.fields[1] = (history_view.fields[1] & ~0xffu) | static_cast<uint32_t>((history >> 40u) & 0xffu);
		g_raster_inputs.history = history_view;
	}
	uint32_t consumer_ud[16] {};
	std::memcpy(consumer_ud, view.fields, 32);
	TaaCapture(packet, consumer, consumer_ud, 0xffu, false);
	if (!TakeBoundary(packet, consumer, false, boundary)) return false;
	boundary->skip_dispatch = boundary->gate != 0; // guides-only boundaries still run the title's draw
	if (!boundary->skip_dispatch) return true;
	static std::atomic<unsigned> replacements {0};
	if (replacements.fetch_add(1) % 600 == 0) LogJson("{\"event\":\"raster_taa_replaced\",\"invocation\":%llu}",
	    static_cast<unsigned long long>(boundary->id));
	return true;
}

namespace {
// While FSR3's memory is released (or moving) and HLX is not producing frames (starting, restarting after a switch),
// nothing would write the title's output: what it draws over it afterwards (rain, particles) would pile up for
// seconds. The title's own colour is scaled into it instead (scale4_a0), every frame, until FSR3 or HLX is back.
// Caller holds g_mutex.
void StandIn(const Snapshot& s, uint32_t slot, unsigned& table, bool compute_ring, std::vector<uint32_t>& ib) {
	const auto&    c = s.res[kColor];
	const auto&    o = s.res[kOutput];
	const uint32_t rw = s.Field<uint32_t>(0x6f8), rh = s.Field<uint32_t>(0x6fc);
	if (g_dev.control.cpu == nullptr || table + 2 > kTablesPerSlot || !c.present || !o.present || !Plain2D(c.t) || !Plain2D(o.t) ||
	    static_cast<uint32_t>(c.t.Format()) != 71 || static_cast<uint32_t>(o.t.Format()) != 71 || rw == 0 || rh == 0 ||
	    rw > c.t.Width5() + 1u || rh > c.t.Height5() + 1u) {
		return;
	}
	const uint32_t ow = o.t.Width5() + 1u, oh = o.t.Height5() + 1u;
	const uint64_t t  = kTables + (slot * kTablesPerSlot + table) * 64u;
	table += 2;
	WriteScaleTable(t, c.t, rw, rh, o.t, ow, oh);
	Region r {};
	EmitDispatch(ib, kCodeScale4A0, t, r, ow, oh, compute_ring, 64);
	static std::atomic<uint64_t> n {0};
	if (n.fetch_add(1) % 300 == 0) {
		LogJson("{\"event\":\"stand_in\",\"invocation\":%llu,\"render\":[%u,%u],\"output\":[%u,%u],\"count\":%llu}",
		        static_cast<unsigned long long>(s.id), rw, rh, ow, oh, static_cast<unsigned long long>(n.load()));
	}
}
bool SkipWanted() {
	static const bool v = [] { // on unless KYTY_NATIVE_UPSCALER_SKIP_FSR3=0 (FSR3 then runs underneath, for A/B tests)
		const char* e = std::getenv("KYTY_NATIVE_UPSCALER_SKIP_FSR3");
		return e == nullptr || e[0] != '0';
	}();
	return v && GetMode() == Mode::Hlx;
}
// Never allocate on the translation worker: a KFD allocation can wait on the GEM lock behind GPU work
// that waits for the stream chunks this very thread owes (watchdog reset, run Ya86gt). Until the buffers
// exist, invocations keep the title's own FSR3 untouched.
bool DeviceReady(const Snapshot& s) {
    const int st = g_dev.state.load(std::memory_order_acquire);
    if (st==0 && Prof().taa_composite_hash_hdr && CompositeRouteWanted() && g_composite_seen.load()<0) return false;
	if (st == 0) {
		g_dev.state.store(1, std::memory_order_release);
		std::thread([copy = s] {
			if (InitDevice(copy)) {
				std::lock_guard lock(g_mutex);
				const bool ready = g_hlx < 0 || g_import_uses.Open();
				g_dev.state.store(ready ? 2 : -2, std::memory_order_release);
			} else if (g_server_state.load() == -1) {
				TeardownHlx(true);
			} else {
				g_dev.state.store(-1, std::memory_order_release);
			}
		}).detach();
	}
	return st == 2;
}
// Whether HLX handles this invocation; once per invocation, so the four jobs agree. Caller holds g_mutex.
bool Decide(Snapshot& s) {
	if (s.use_hlx < 0) {
		// A connected helper given the other FSR 4 DLL (HLX FSR 4 vs Full, which it loads once) goes; the next one gets the
		// chosen DLL. (ApplySettings retires it at the switch already; this covers a helper spawned in between.)
		if (const int up = g_upscaler.load(), full = g_hlx_spawned_full.load();
		    g_hlx.load() >= 0 && full >= 0 && (up == static_cast<int>(UpscalerKind::Hlx) || up == static_cast<int>(UpscalerKind::HlxFull)) &&
		    full != (up == static_cast<int>(UpscalerKind::HlxFull) ? 1 : 0) && !g_hlx_retire.load()) {
			RequestHlxRetirement();
		}
		// (Only once the runtime self-check has passed: until then the title's FSR3 runs untouched.)
		const bool hlx_wanted = GetMode() == Mode::Hlx && g_hlx_healthy.load() && !g_hlx_retire.load() && RuntimeVerified();
		if (!hlx_wanted || !DeviceReady(s)) { // (no helper is started while HLX is not wanted: after a failure, a stop)
			s.use_hlx = 0;
		} else {
			const bool active = ActiveWindow(); // always evaluated, so the window log stays complete
			// (A frame larger than the textures, e.g. before the preset's level applies, keeps the whole FSR3.)
			const bool fits = s.Field<uint32_t>(0x6f8) <= g_dev.region[kColor].w && s.Field<uint32_t>(0x6fc) <= g_dev.region[kColor].h;
			s.use_hlx       = (g_dev.state.load(std::memory_order_acquire) == 2 && active && fits) ? 1 : 0;
			if (!fits && active && g_dev.state.load(std::memory_order_acquire) == 2) { // (KYTY_UPSCALER_FIT: a grow, after a few)
				// (the colour target's whole extent, so a dynamic resolution climbing inside it needs one grow, not several)
				const auto& t  = s.res[kColor].t;
				const bool  tx = s.res[kColor].present && Plain2D(t);
				FitMisfit(false, std::max(s.Field<uint32_t>(0x6f8), tx ? t.Width5() + 1u : 0u), std::max(s.Field<uint32_t>(0x6fc), tx ? t.Height5() + 1u : 0u),
				          g_dev.region[kColor].w, g_dev.region[kColor].h);
			}
		}
		// FSR3's released memory comes back when FSR3 is really wanted (not while a helper restarts for the
		// other network: the picture holds meanwhile).
		if (s.use_hlx == 0 && PoolBlocksFsr3() && (GetMode() != Mode::Hlx || !g_hlx_healthy.load())) {
			PoolPromoteAsync();
		}
	}
	return s.use_hlx == 1;
}
} // namespace


static bool TakeBoundaryLocked(const std::shared_ptr<Snapshot>& s, bool compute_ring, Boundary* out);

namespace {
using PssrLive::Choice;
std::mutex g_pssr_live_mutex;
PssrLive::Transaction g_native_tx;
std::atomic<uint64_t> g_fg_pairs {};
std::atomic<bool> g_pssr_quarantined {};
std::atomic<bool> g_pssr_fg_mem_blocked {};
std::atomic<bool> g_pssr_fg_start_refused {}; // the FG height could not be applied (FG still held buffers)
uint64_t g_native_replies = 0;
const char* g_live_note = "Waiting for native temporal output.";
std::array<PssrProof, kSlots> g_proof {}; // g_mutex
// PREP runs after packet admission published both the reader and proof
// under g_mutex. State 1 cannot be recycled or retired until OutputComplete.
PssrFgOffer MatchFgOfferLocked(const Snapshot& s) {
	const int k = s.fg_set;
	if (k < 0 || k >= kFgSets || !s.live_camera || !PssrFrameGen() || !FgStrictHudless() ||
	    StageCaptureDir() || Calibrating() || !PssrRouteFg(FrameGen())) return {};
	std::unique_lock lock(g_fg.mutex, std::try_to_lock);
	if (!lock || g_fg.set[k].load() != 1 || g_fg.early_writer[k] ||
	    (g_fg.hud_writer[k] && g_fg.hud_writer[k] != s.id)) return {};
	const auto slot = s.id % kSlots;
	return PssrFgOffer::Match(s.id, k, g_pssr_readers[slot], g_proof[slot], g_fg.frame[k].seq, g_fg.generation.load());
}

bool NativeReady(uint32_t h) {
	const auto& g = GtaLiveRender::g;
	return g.max_h.load() == 1440 && g.engine_h.load() == h && g.engine_w.load() == h * 16 / 9 &&
	       g.output_size.load() == ((3840u << 16) | 2160u) && g.request_h.load() == 0 &&
	       (g.engine.load() == int(GtaLiveRender::Engine::Idle) || g.engine.load() == int(GtaLiveRender::Engine::Rejected));
}
bool RequestLocked(Choice next) {
	if (!NativeReady(g_native_tx.committed.height) || g_native_tx.phase != PssrLive::Phase::Idle) return false;
	if (next.fg && (!PssrFrameGen() || !FgStrictHudless() || !LiveFrameGenOptIn())) {
		g_live_note = "Fixed 2x needs native PSSR guides and strict HUD-less pairing.";
		return false;
	}
	next = PssrLive::Normalize(next);
	if (next.fg && !FgQuality::Valid(PssrLive::kOutputHeight, next.fg_lines)) {
		g_live_note = "This frame generation quality is not offered for the 3840 x 2160 output.";
		return false;
	}
	if (next.fg && next.fg_backend == PssrLive::FgBackend::Lsfg && Libs::Graphics::MakoFrameGen::LsfgMissing()[0] != '\0') {
		g_live_note = "LSFG requires libkyty-lsfg.so and Lossless.dll.";
		return false;
	}
	if (next.fg && (!g_native_tx.committed.fg || next.fg_lines != g_native_tx.committed.fg_lines ||
	                next.height != g_native_tx.committed.height || next.fg_backend != g_native_tx.committed.fg_backend)) {
		// Early refusal only; StartFg checks again after the old allocation is really gone. What the running FG holds
		// (its native buffer and the presenter's sized images, both measured) is released before that start.
		const auto ms   = ReadMemState(true);
		const long need = FgNeedMiBFor(next.fg_lines, {next.height * 16u / 9u, next.height}, false,
		                               next.fg_backend == PssrLive::FgBackend::MakoProgram);
		const long held = g_native_tx.committed.fg && g_fg.state.load(std::memory_order_acquire) == 2
		                      ? static_cast<long>((g_fg_native_bytes.load() + g_fg_presenter_bytes.load(std::memory_order_relaxed)) >> 20u) : 0L;
		const long gtt  = ms.gpu < 0 ? ms.gpu : std::max(0L, ms.gpu - held);
		if (!PssrLive::FgStartSafe(ms.available < 0 ? ms.available : ms.available + held, gtt, ms.gpu_limit, ms.stall, need)) {
			std::fprintf(stderr, "[pssr-live] fg request refused by memory guard lines=%u avail=%ld gtt=%ld/%ld need=%ld held=%ld psi=%.2f\n",
			             next.fg_lines, ms.available, ms.gpu, ms.gpu_limit, need, held, ms.stall);
			g_live_note = next.fg_lines == FgQuality::Full(PssrLive::kOutputHeight)
			                  ? "Full-output frame generation does not fit the memory / GTT headroom. Not started."
			                  : "Frame generation at this quality does not fit the memory / GTT headroom. Not started.";
			return false;
		}
	}
	if (!next.dlss && (g_native_tx.committed.dlss || next.height != g_native_tx.committed.height)) {
		const char* home = std::getenv("KYTY_HLX_HOME");
		if (!home || access((std::string(home) + "/helper-khl2/hlx_server.exe.so").c_str(), R_OK)) {
			g_live_note = "FSR 4 requires the separate KHL2 exposure helper.";
			return false;
		}
	}
	if (!g_native_tx.Request(next)) return false;
	g_pssr_fg_mem_blocked.store(false, std::memory_order_release);
	return true;
}
// g_mutex serializes packet admission with both EOP callbacks. The worker
// alone owns helper shutdown. Do not wait for Guest, Wine or GPU here.
bool NativeTick(uint32_t height, uint64_t id) {
	using namespace PssrLive;
	std::lock_guard lock(g_pssr_live_mutex);
	auto& tx = g_native_tx;
	auto& g = GtaLiveRender::g;
	const int st = g_dev.state.load(std::memory_order_acquire);
	const int fg = g_fg.state.load();
	const bool on = FrameGen() != FrameGenMode::Off;
	if (tx.phase == Phase::Boot) {
		bool boot_fg = on;
		if (on && g_fg_paused.load() && st == 2 && fg == 0) {
			// FG chosen at launch and paused: if this quality cannot run in the real headroom, say so and switch it off
			// rather than fail the boot proof or substitute a lower height. (A pause for the helper start alone passes.)
			const auto ms = ReadMemState(true);
			const long need = FgNeedMiBFor(FgLiveLines(), {height * 16u / 9u, height});
			if (!FgStartSafe(ms.available, ms.gpu, ms.gpu_limit, ms.stall, need)) {
				std::fprintf(stderr, "[pssr-live] launch FG at %up does not fit avail=%ld gtt=%ld/%ld need=%ld: switched off\n",
				             FgLiveLines(), ms.available, ms.gpu, ms.gpu_limit, need);
				SetFrameGen(FrameGenMode::Off);
				SetFgStatus("Launch FG switched off. Insufficient memory or GTT headroom for this quality.");
				boot_fg = false;
			}
		}
		tx.target = Normalize({height, g_upscaler.load() == int(UpscalerKind::HlxDlss), boot_fg, boot_fg ? FgLiveLines() : 0u,
		                       boot_fg ? CurrentPssrFgBackend() : FgBackend::Fsr3});
		if (!tx.deadline) tx.deadline = MonoSec() + 40;
	}
	const auto engine = GtaLiveRender::Engine(g.engine.load());
	const int reply = g.replies.load() == g_native_replies ? 0 : engine == GtaLiveRender::Engine::TimedOut ? -2 :
	                  engine == GtaLiveRender::Engine::Rejected ? -1 : engine == GtaLiveRender::Engine::Idle ? 1 : 0;
	const bool retiring = g_hlx_retire.load();
	const int want_backend = tx.target.dlss ? 1 : 0;
	const bool helper_ready = st == 2 && !retiring && g_hlx.load() >= 0 && g_hlx_backend.load() == want_backend;
	const Input in {MonoSec(), height, NativeReady(height), !FgBusy(), on,
	                fg == -1 || g_fg_presenter_failed.load() || g_pssr_fg_start_refused.load(std::memory_order_acquire),
	                (st == 0 || st == -1) && !retiring, g_hlx_healthy.load(), st == -1,
	                st == -2 || fg == -2 || g_pssr_quarantined.load(), reply,
	                helper_ready, id - 1, g_fg_pairs.load(),
	                g_pssr_fg_mem_blocked.load(std::memory_order_acquire),
	                g_fg_live_lines.load(std::memory_order_acquire)};
	const Action a = tx.Step(in);
	g_pssr_verifying.store(tx.phase == Phase::Boot || tx.phase == Phase::Verify, std::memory_order_release);
	const auto target = tx.target;
	if (a != Action::Frame && a != Action::Spatial) {
		std::fprintf(stderr, "[pssr-live] id=%llu action=%s target=%s/%u/fg%u/%s/%up packet_h=%u fg_live=%u pairs=%llu verified=%u rollback=%d reason=%s\n",
		             (unsigned long long)id, ActionName(a), target.dlss ? "dlss" : "fsr4", target.height,
		             unsigned(target.fg), FgBackendKey(target.fg_backend), target.fg_lines, height, in.fg_lines_live,
		             (unsigned long long)in.pairs, tx.verified, tx.rollback, tx.reason);
	}
	switch (a) {
	case Action::StopFg:
		g_pssr_fg_mem_blocked.store(false, std::memory_order_release);
		g_pssr_fg_start_refused.store(false, std::memory_order_release);
		SetFrameGen(FrameGenMode::Off);
		break;
	case Action::StartFg: {
		// FG is drained here (DrainFg waited for FgBusy to clear), so the new height can take effect before allocation.
		if (!SetFgLines(target.fg_lines)) {
			std::fprintf(stderr, "[pssr-live] fg quality %u refused: frame generation still holds buffers\n", target.fg_lines);
			g_pssr_fg_start_refused.store(true, std::memory_order_release);
			break;
		}
		g_pssr_fg_start_refused.store(false, std::memory_order_release);
		const auto ms = ReadMemState(true);
		const long need = FgNeedMiBFor(target.fg_lines, {height * 16u / 9u, height}, false,
		                               target.fg_backend == FgBackend::MakoProgram);
		if (!FgStartSafe(ms.available, ms.gpu, ms.gpu_limit, ms.stall, need)) {
			std::fprintf(stderr, "[pssr-live] fg start blocked by memory guard lines=%u avail=%ld gtt=%ld/%ld need=%ld psi=%.2f\n",
			             target.fg_lines, ms.available, ms.gpu, ms.gpu_limit, need, ms.stall);
			g_pssr_fg_mem_blocked.store(true, std::memory_order_release);
			break;
		}
		g_pssr_fg_mem_blocked.store(false, std::memory_order_release);
		std::fprintf(stderr, "[pssr-live] fg start backend=%s lines=%u avail=%ld gtt=%ld/%ld need=%ld\n",
		             FgBackendKey(target.fg_backend), target.fg_lines, ms.available, ms.gpu, ms.gpu_limit, need);
		int failed = -1;
		g_fg.state.compare_exchange_strong(failed, 0);
		SetFrameGen(ApplyPssrFgBackend(target.fg_backend));
		break;
	}
	case Action::Retire:
		if (st == 2 || st == 1) RequestHlxRetirement();
		return false;
	case Action::Resize:
		g_native_replies = g.replies.load();
		g.request_h.store(target.height, std::memory_order_release);
		return false;
	case Action::Spatial: return false;
	case Action::Start:
		Libs::LibKernel::Memory::DemoteUnusedAutomaticBlocks(true);
		TrimHostHeap();
		g_upscaler.store(int(target.dlss ? UpscalerKind::HlxDlss : UpscalerKind::Hlx));
		g_hlx_healthy.store(true);
		g_hlx_good.store(0);
		g_hlx_reset.store(true);
		if (st == -1) {
			g_server_state.store(0);
			g_dev.state.store(0, std::memory_order_release);
		}
		break;
	case Action::Commit: {
		// Session-only: never rewrite .menu.json so the next launch keeps the verified startup profile.
		const Preset preset = height == 1080 ? Preset::Performance : height == 1296 ? Preset::Balanced : Preset::Quality;
		g_preset.store(int(preset));
		g_level.store(PresetLevelFor(preset, 2160));
		g_live_note = tx.rollback ? "Change failed. Restored last verified settings." :
		              *tx.reason ? tx.reason : "Verified GPU output and title post-processing (session only).";
		break;
	}
	case Action::Rollback:
		g_pssr_fg_mem_blocked.store(false, std::memory_order_release);
		return false;
	case Action::Failed:
		SetFrameGen(FrameGenMode::Off);
		g_live_note = tx.reason;
		break;
	case Action::Frame: break;
	}
	return true;
}
} // namespace

PssrLive::View PssrLive::Status() {
	if (!Loader::GtaPssr::Live()) return {};
	std::lock_guard lock(g_pssr_live_mutex);
	const auto& t = g_native_tx;
	const char* msg = g_live_note;
	switch (t.phase) {
	case Phase::Boot: msg = "Waiting for verified mode 5 frames and the title resize callbacks."; break;
	case Phase::DrainFg: msg = "Draining frame generation."; break;
	case Phase::DrainHelper: msg = "Retiring previous helper. Temporary spatial output."; break;
	case Phase::Resize: msg = "Rebuilding title targets. Temporary spatial output."; break;
	case Phase::Start: msg = "Starting Helix. Temporary spatial output."; break;
	case Phase::Verify: msg = "Checking temporal output, title GPU completion and presentation."; break;
	default: break;
	}
	if (t.rollback && t.Pending()) msg = "Restoring last verified settings.";
	auto shown = t.committed;
	if (t.phase == Phase::Failed) shown = Normalize({shown.height, shown.dlss, false});
	return {shown, true, t.phase == Phase::Idle && NativeReady(t.committed.height), msg};
}
bool PssrLive::Request(Choice next) {
	if (!Loader::GtaPssr::Live()) return false;
	std::lock_guard lock(g_pssr_live_mutex);
	return RequestLocked(next);
}
void PssrLive::Presented(uint64_t id, bool generated) {
	// Real/generated pairs prove a live FG change on both live routes (PssrLive and the TAA route's FgQuality::Switch).
	if (!LiveFrameGenOptIn()) return;
	if (Loader::GtaPssr::Live() && PssrSamples()) LogJson(R"({"event":"pssr_present","parent":%llu,"gen":%d,"time_ms":%.4f})",
	                                                      (unsigned long long)id, generated, MonoSec() * 1e3);
	static FgQuality::PairTracker pairs; // serialized by the presentation thread
	const uint32_t lines = g_fg_live_lines.load(std::memory_order_acquire);
	const bool valid = lines && lines == FgLiveLines() && (!FgGuidesWanted() || lines == g_fg.lines.load()) && FgWanted();
	if (pairs.Present(id, generated, valid)) g_fg_pairs.fetch_add(1);
}

// ---- PSSR packets on the native path (upscaler/pssrBridge.h, KYTY_NATIVE_PSSR) ------------------------------------
namespace {
PssrBridge::Mode PssrMode() {
	static const PssrBridge::Mode m = PssrBridge::ParseMode(std::getenv("KYTY_NATIVE_PSSR"));
	return m;
}
bool PssrSession() {
	// Exclusivity is decided before any TAA work can be armed. This flag
	// never enables Trinity or changes a title preset.
	if (PssrMode() != PssrBridge::Mode::HlxHdr) return false;
	if (Loader::GtaPssr::Enabled() && !Loader::GtaPssr::IsGta()) return true; // BasePssr unlock (Yotei, Wolverine)
	return (Loader::SystemContentIsTrinityMode() || Loader::GtaPssr::Enabled()) &&
	       VerifiedGtaGuideTitle() && GtaProfileBuild() != nullptr &&
	       (Loader::GtaPssr::g_build == nullptr || Loader::GtaPssr::g_build == GtaProfileBuild()); // installed on this one
}
struct PssrState {
	std::mutex              m;
	PssrBridge::LogGate     gate;
	bool                    ready = false;
	uint64_t                pending_reader = 0;
	ShaderTextureResource   expected {};
	float                   projection[16] {};
	Temporal::History       history;
	uint32_t                context_generation = 0;
	PssrBridge::OutputSettle output;            // when the helper follows a new output size
	uint64_t                seen = 0, linear = 0, refused = 0, table = 0;
	uint32_t                w = 0, h = 0;       // the render size the jitter evidence is for
	LiveGuard::JitterRange  jitter;             // the packets' jitter: range (pixels, per pssr.h)
	LiveGuard::JitterPhases phases;             // and its sequence (period, distinct, mean)
};
PssrState g_pssr;
// Called with g_pssr.m and g_mutex held. A non-null reason leaves the
// caller responsible for writing the current colour via the fallback.
const char* TryPssrHlx(uint64_t seq, uint64_t packet, uint64_t id, const Libs::Graphics::Pssr::Request& r,
                       const Libs::Graphics::Pssr::Extension& e, Boundary* out) {
	// Frame generation only as the explicit PSSR FG opt-in, fixed 2x (dynamic FG was never validated on this route).
	const int fg_mode = g_framegen.load();
	const bool fg_ok  = fg_mode == static_cast<int>(FrameGenMode::Off) || (PssrFrameGen() && PssrRouteFg(FrameGenMode(fg_mode)));
	if (GetMode() != Mode::Hlx || !fg_ok || g_output_h.load() != 0) return "settings";
	if (Loader::GtaPssr::Enabled() && !Loader::GtaPssr::IsGta() && !g_hlx_retire.load()) {
		const int st = g_dev.state.load();
		if (const int next = g_base_next.load(); next >= 0 && st == 0) { // the old helper is gone: no frame of its own is left
			g_base_back.store(g_upscaler.load());
			g_upscaler.store(next);
			g_base_next.store(-1);
			g_hlx_reset.store(true);
			LogJson("{\"event\":\"live_upscaler\",\"phase\":\"start\",\"to\":\"%s\"}", UpscalerName(static_cast<UpscalerKind>(next)));
		} else if (const int back = g_base_back.load(); back >= 0 && st == 2 && g_hlx_backend.load() >= 0) {
			g_base_back.store(-1); // its first frame came back
		} else if (back >= 0 && (st == -1 || (st == 0 && !g_hlx_healthy.load()))) {
			g_base_back.store(-1);
			g_upscaler.store(back);
			g_hlx_healthy.store(true);
			int failed = -1;
			g_dev.state.compare_exchange_strong(failed, 0);
			std::lock_guard lock(g_up_note_mutex);
			g_up_note = "The other upscaler did not start: back to the one before.";
		}
	}
	if (!g_hlx_healthy.load() || g_hlx_retire.load() || g_dev.state.load() < 0) return "unavailable";
	const bool base_non_gta = Loader::GtaPssr::Enabled() && !Loader::GtaPssr::IsGta();
	if (g_dev.state.load() == 0) {
		const auto mem = ReadMemState(true);
		if (base_non_gta) {
			static const bool refuse = [] {
				const char* v = std::getenv("KYTY_HLX_MEMORY_GUARD");
				return v != nullptr && v[0] == '1';
			}();
			if (mem.gpu >= 0 && mem.gpu_limit > 0 && mem.gpu + 320 > mem.gpu_limit - 128) return "memory";
			if (refuse && mem.headroom >= 0 && mem.headroom < HlxNeedMiB(0)) return "memory";
		} else {
			const long need = HlxNeedMiB(0) + 256;
			if (mem.gpu < 0 || mem.gpu_limit <= 0 || mem.available < need || !GpuRoomFor(mem, need)) return "memory";
		}
	}
	auto s = std::make_shared<Snapshot>();
	s->id = id;
	s->source_id = e.dispatch_id ? e.dispatch_id : seq;
	s->packet = packet;
	s->stage = kPssrStage;
	const bool exposure_null = PssrBridge::Tex(r.exposure).IsNull();
	s->pssr_cb_sil = PssrCbSilWanted();
	s->pssr_tonemap = !exposure_null && PssrTonemapBridgeWanted();
	s->pssr_flags = PssrBridge::HlxFlags(r, PssrAutoExposureFallback() || (base_non_gta && BaseAutoExposure()), s->pssr_tonemap);
	if (s->pssr_tonemap) s->pssr_exposure = PssrBridge::Tex(r.exposure);
	g_pssr_slot_tm[id % kSlots].store(s->pssr_tonemap, std::memory_order_relaxed);
	s->res[kColor] = {0, PssrBridge::Tex(r.input), true};
	s->res[kDepth] = {0, PssrBridge::Tex(r.depth), true};
	s->res[kMotion] = {0, PssrBridge::Tex(r.motion), true};
	s->res[kOutput] = {0, PssrBridge::Tex(r.output), true};
	if (PssrExposure() && !exposure_null) {
		if (g_dev.control.size <= kControlSize || static_cast<UpscalerKind>(g_upscaler.load()) != UpscalerKind::Hlx) return "exposure_layout";
		s->res[kExposure] = {0, PssrBridge::Tex(r.exposure), true};
	}
	const Temporal::History next {s->source_id, r.context, r.width, r.height, MonoSec()};
	const bool reset = g_pssr.history.Reset(next, (r.flags & Libs::Graphics::Pssr::kReset) ||
	                                                 e.context_generation != g_pssr.context_generation ||
	                                                 (DiagResetId() != 0 && id == DiagResetId()),
	                                           // (HelixSR's DLSS starts a new feature at every render size)
	                                           base_non_gta && static_cast<UpscalerKind>(g_upscaler.load()) != UpscalerKind::HlxDlss);
	SetField<float>(*s, 0x6e8, r.jitter[0]);
	SetField<float>(*s, 0x6ec, r.jitter[1]);
	SetField<float>(*s, 0x6f0, r.motion_scale[0]);
	SetField<float>(*s, 0x6f4, r.motion_scale[1]);
	SetField<uint32_t>(*s, 0x6f8, r.width);
	SetField<uint32_t>(*s, 0x6fc, r.height);
	SetField<uint32_t>(*s, 0x700, e.context_width);
	SetField<uint32_t>(*s, 0x704, e.context_height);
	SetField<float>(*s, 0x710, g_pssr.history.FrameMs(next.time));
	SetField<float>(*s, 0x714, r.pre_exposure);
	SetField<uint8_t>(*s, 0x718, reset);
	// Only the measured GTA scene handoff establishes the meaning of
	// these two floats. Require matching jitter as well as both planes.
	float near_plane = Prof().taa_far, far_plane = Prof().taa_near, fov = Prof().taa_fov;
	if (Loader::GtaPssr::IsGta()) {
		const auto* p = g_pssr.projection;
		Temporal::CameraPlanes camera;
		s->live_camera = PssrBridge::MatchProjection(r, e, p, &camera);
		if (s->live_camera) {
			near_plane = e.depth_range[1]; // reversed finite Z
			far_plane = e.depth_range[0];
			fov = camera.fov_y;
		}
		if (PssrSamples() || e.dispatch_id == 1) {
			LogJson(R"({"event":"pssr_projection","source":%u,"matched":%d,"jitter":[%.8g,%.8g],"range":[%.8g,%.8g],"fov":%.8g})",
			        e.dispatch_id, s->live_camera, -0.5f * r.width * p[8], 0.5f * r.height * p[9], camera.near_plane, camera.far_plane, camera.fov_y);
		}
	} else if (base_non_gta) {
		if ((e.present & Libs::Graphics::Pssr::kHasDepthRange) != 0 &&
		    e.depth_range[0] > 0.0f && e.depth_range[1] > e.depth_range[0]) {
			near_plane = e.depth_range[1]; // reversed Z: FFX/HLX expects far in near_plane, near in far_plane
			far_plane  = e.depth_range[0];
		} else {
			if (near_plane <= 0.0f) near_plane = 10000.0f;
			if (far_plane <= 0.0f) far_plane = 0.1f;
		}
		if (fov <= 0.0f) fov = 1.0f;
		s->live_camera = true;
	}
	SetField<float>(*s, 0x71c, near_plane);
	SetField<float>(*s, 0x720, far_plane);
	SetField<float>(*s, 0x724, fov);
	SetField<float>(*s, 0x728, 1.0f);
	SetField<float>(*s, 0x72c, 1.0f);
	if (base_non_gta && Prof().drs && g_level.load() >= 0 && g_dev.state.load() == 0 && seq < 4) {
		const auto level = LevelSize(g_level.load());
		if (level.first != 0 && (r.width != level.first || r.height != level.second)) {
			return "preset_wait";
		}
	}
	if (base_non_gta && g_dev.state.load() == 2 && g_hlx.load() >= 0 &&
	    !g_pssr.output.Settled(e.context_width, e.context_height, g_dev.region[kOutput].w, g_dev.region[kOutput].h)) {
		return "output_wait"; // a loading screen's smaller output: scaled plainly, the helper stays
	}
	if (!DeviceReady(*s)) return "starting";
	const bool render_fits = base_non_gta ? (r.width <= g_dev.region[kColor].w && r.height <= g_dev.region[kColor].h)
	                                      : (g_dev.region[kColor].w == r.width && g_dev.region[kColor].h == r.height);
	if (g_hlx.load() < 0 || g_layout_flags.load() != s->pssr_flags || !render_fits ||
	    g_dev.region[kOutput].w != e.context_width || g_dev.region[kOutput].h != e.context_height ||
	    g_dev.region[kReactive].w != 1 || g_dev.region[kComposition].w != 1 ||
	    s->res[kExposure].present != bool(g_dev.region[kExposure].bytes)) {
		RequestHlxRetirement();
		g_hlx_reset.store(true);
		return "layout";
	}
	if (!TakeBoundaryLocked(s, false, out)) return "pack";
	if (PssrVerify()) {
		const bool sampled = PssrSamples() || PssrVerifying();
		const bool fg_on = PssrRouteFg(FrameGenMode(fg_mode));
		g_proof[id % kSlots] = {id, {r.height, !PssrExposure(), fg_on, fg_on ? FgLiveLines() : 0u,
		                             fg_on ? CurrentPssrFgBackend() : PssrLive::FgBackend::Fsr3},
		                        s->live_camera, false, s->fg_set, sampled};
	}
	g_pssr.history = next;
	g_pssr.context_generation = e.context_generation;
	return nullptr;
}

// Diagnostics only. Reuse pack.s through the original descriptor. Inspect
// both outputs only after the post-unpack barrier, before the reader retires.
void SamplePssr(Boundary* out, const Libs::Graphics::Pssr::Request& r, bool hlx) {
	const uint64_t base = kControlSize + (out->retire_id % kSlots) * kSampleStride;
	const auto sample = [&](unsigned i, const ShaderTextureResource& image, unsigned n) {
		const Region plane {0, 16u * n * n, n, n, 16, n, 77};
		const uint64_t table = base + 6144 + i * 64;
		WriteTableAt(table, image, plane, g_dev.control.va + base + i * 1024);
		EmitDispatch(i < 4 ? out->before : out->inspect, kCodePack, table, plane, n, n, false);
	};
	if (!PssrBridge::Tex(r.exposure).IsNull()) sample(3, PssrBridge::Tex(r.exposure), 1);
	if (!PssrSamples() && !PssrVerifying()) return;
	// Sample the scene every 32 pixels. A corner alone misses bright content.
	EmitLumaPlane(PssrBridge::Tex(r.input), base + 6528, g_dev.control.va + base + 8192, kLumaW, kLumaH,
	              kLumaW, kLumaH, 32, false, out->before);
	sample(0, PssrBridge::Tex(r.input), 8);
	sample(1, PssrBridge::Tex(r.depth), 8);
	sample(2, PssrBridge::Tex(r.motion), 8);
	sample(4, PssrBridge::Tex(r.output), 8);
	if (hlx) sample(5, g_dev.hlx[kOutput], 8);
}

void CheckPssrExposureJump(uint64_t slot, float exp_x) {
	if (!g_pssr_slot_tm[slot].load(std::memory_order_relaxed)) return;
	if (!std::isfinite(exp_x) || exp_x <= 1e-6f || exp_x >= 1e6f) return;
	static std::atomic<float> last_exp {0.0f};
	const float prev = last_exp.exchange(exp_x, std::memory_order_relaxed);
	if (prev > 1e-6f && (exp_x / prev > 6.0f || prev / exp_x > 6.0f)) g_hlx_reset.store(true);
}

bool ReadPssrSamples(uint64_t id, bool hlx) {
	const uint64_t slot = id % kSlots;
	float planes[6][64][4];
	std::memcpy(planes, g_dev.control.cpu + kControlSize + slot * kSampleStride, sizeof(planes));
	const auto flag = [&](uint64_t off) {
		return *reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + off + slot * 4);
	};
	const bool unpack = hlx && flag(kFlags) == 1 && flag(kFailFlags) == 0;
	const auto* x = planes[3][0];
	const bool tm_bridge = g_pssr_slot_tm[slot].load(std::memory_order_relaxed);
	CheckPssrExposureJump(slot, x[0]);
	unsigned equal = 0, values = 0;
	float peak = 0;
	for (unsigned i = 0; i < 64; ++i) {
		for (unsigned k = 0; k < 3; ++k) {
			peak = std::max(peak, planes[0][i][k]);
			if (unpack) {
				bool match = false;
				if (tm_bridge) {
					const float exp_c = PssrBridge::PerceptualInverse(planes[5][i][k], x[0]);
					const float tol   = std::max(5e-3f, 0.025f * std::max(exp_c, planes[4][i][k]));
					match             = std::fabs(planes[4][i][k] - exp_c) <= tol;
				} else {
					match = planes[4][i][k] == planes[5][i][k];
				}
				if (match) {
					++equal;
					if (planes[4][i][k] != 0) ++values;
				}
			}
		}
	}
	std::array<float, kLumaW * kLumaH> luma {};
	std::memcpy(luma.data(), g_dev.control.cpu + kControlSize + slot * kSampleStride + 8192, sizeof(luma));
	float scene_peak = 0;
	for (float v: luma) if (std::isfinite(v)) scene_peak = std::max(scene_peak, v);
	// Emit valid JSON even for invalid first-frame pixels.
	for (const auto& plane: planes)
		for (const auto& pixel: plane)
			for (const auto channel: pixel)
				if (!std::isfinite(channel)) {
					LogJson(R"({"event":"pssr_invalid_sample","id":%llu})", (unsigned long long)id);
					return false;
				}
	if (PssrSamples()) {
		LogJson(R"({"event":"pssr_samples","id":%llu,"unpack":%d,"rgb_matches":%u,"nonzero":%u,)"
		        R"("scene_peak":%.9g,"color":[%.9g,%.9g,%.9g],"peak":%.9g,"depth":%.9g,"motion":[%.9g,%.9g],)"
		        R"("exposure":[%.9g,%.9g,%.9g,%.9g],"guest":[%.9g,%.9g,%.9g]})",
		        (unsigned long long)id, unpack, equal, values, scene_peak, planes[0][0][0], planes[0][0][1], planes[0][0][2], peak,
		        planes[1][0][0], planes[2][0][0], planes[2][0][1], x[0], x[1], x[2], x[3],
		        planes[4][0][0], planes[4][0][1], planes[4][0][2]);
	}
	return unpack && equal == 192 && values > 0;
}

// A descriptor's shape for the log: no address (only whether it is present), nothing read from guest memory.
std::string PssrDescribe(const uint32_t (&words)[8]) {
	const auto t = PssrBridge::Tex(words);
	if (t.IsNull()) return "null";
	char b[192];
	std::snprintf(b, sizeof(b), "{\"fmt\":%u,\"size\":[%u,%u],\"tile\":%u,\"type\":%u,\"levels\":[%u,%u],\"meta\":%u,\"wc\":%u,\"dst\":%u}",
	              static_cast<unsigned>(t.Format()), t.Width5() + 1u, t.Height5() + 1u, static_cast<unsigned>(t.TileMode()),
	              static_cast<unsigned>(t.Type()), static_cast<unsigned>(t.BaseLevel()), static_cast<unsigned>(t.LastLevel()),
	              t.MetaCompress() ? 1u : 0u, t.WriteCompress() ? 1u : 0u, t.DstSelXYZW());
	return b;
}
} // namespace

uint64_t ObservePssrPass(uint64_t shader, uint64_t table, uint32_t groups_x) {
	if (table < 0x10000 || !Loader::GtaPssr::Enabled()) return 0;
	if (groups_x == 240 || groups_x == 288 || groups_x == 320) {
		// Captured scene CS reads a pointer at user data pair 2 + 0xd0.
		// The projection at dword 16 belongs to this frame's scene.
		// (the build's own hash: 01.003.001 recompiled it with a larger global table, gtaBuild.h)
		const auto* build = Loader::GtaPssr::g_build;
		if (build == nullptr || CodeHash64(shader) != build->scene_projection_cs) return 0;
		uint64_t base = 0;
		float projection[16] {};
		if (TryRead(table + 0xd0, &base, 8) != 8 || base < 0x10000 || base > 0x7fffffffff80ull ||
		    TryRead(base + 64, projection, sizeof(projection)) != sizeof(projection)) return 0;
		std::lock_guard lock(g_pssr.m);
		std::memcpy(g_pssr.projection, projection, sizeof(projection));
		return 0;
	}
	if ((!PssrSamples() && !PssrVerifying()) || groups_x != 60 || CodeHash64(shader) != 0xd4ef2e03d45f2260ull) return 0;
	// This CS loads s8:23 at [s2:3], then image_sample_lz RGB through
	// s16:23. Read exactly its second T#, before the table can be reused.
	ShaderTextureResource view {};
	if (TryRead(table + 32, view.fields, 32) != 32) return 0;
	std::lock_guard lock(g_pssr.m);
	const auto& t = g_pssr.expected;
	if (!g_pssr.pending_reader || t.Base40() != view.Base40() || t.Format() != view.Format() ||
	    t.TileMode() != view.TileMode() || view.MetaCompress() || !PssrBridge::RgbInOrder(view) ||
	    view.Width5() != 3839 || view.Height5() != 2159 || !Temporal::SingleView(view, 3840, 2160)) return 0;
	const uint64_t id = g_pssr.pending_reader;
	g_pssr.pending_reader = 0;
	if (PssrSamples()) {
		LogJson(R"({"event":"pssr_consumer","id":%llu,"hash":"0xd4ef2e03d45f2260","grid":[60,34,1],"output":"0x%llx","ud":2,"word":8})",
		        (unsigned long long)id, (unsigned long long)view.Base40());
	}
	return id;
}

void PssrConsumerComplete(uint64_t id, bool reached) {
	if (PssrVerify()) {
		std::lock_guard lock(g_mutex);
		const auto& proof = g_proof[id % kSlots];
		if (proof.id == id) {
			std::lock_guard tx_lock(g_pssr_live_mutex);
			g_native_tx.Observe(id, proof.choice, reached && proof.camera && proof.rgb);
		}
	}
	if (PssrSamples() || !reached) {
		LogJson(R"({"event":"pssr_consumer_eop","id":%llu,"reached":%d})", (unsigned long long)id, reached);
	}
}

// Do not allocate KFD memory on the translation thread. The staging
// textures and helper are still created asynchronously on a valid packet.
void PreparePssr() {
	if (PssrMode() == PssrBridge::Mode::HlxHdr && (Loader::SystemContentIsTrinityMode() || Loader::GtaPssr::Enabled())) {
		g_pssr.ready = EnsureControl();
		if (Loader::GtaPssr::Enabled()) LogJson(R"({"event":"pssr_control","ready":%d})", g_pssr.ready);
	}
}

bool PssrPacket(uint64_t packet, const uint32_t* body, uint32_t count, bool compute_ring, bool cond_exec, bool barrier,
                Boundary* out) {
	namespace Pssr = Libs::Graphics::Pssr;
	const PssrBridge::Mode mode = PssrMode();
	Pssr::Request          r {};
	Pssr::Extension        e {};
	bool                   has_ext = false;
	const bool             parsed  = Pssr::ParsePacket(body, count, &r, &e, &has_ext);
	const bool is_gta = !Loader::GtaPssr::Enabled() || Loader::GtaPssr::IsGta();
	const PssrBridge::Verdict v    = PssrBridge::Assess(parsed, r, has_ext ? &e : nullptr, compute_ring, cond_exec, barrier, {}, Loader::GtaPssr::Enabled(), is_gta);
	const bool temporal = mode == PssrBridge::Mode::HlxHdr;
	std::lock_guard lock(g_pssr.m);
	const uint64_t  seq = ++g_pssr.seen;
	g_pssr.pending_reader = 0;
	if (PssrVerify()) g_fg_translated.store(0, std::memory_order_release);
	if (mode != PssrBridge::Mode::Off && parsed) {
		if (r.width != g_pssr.w || r.height != g_pssr.h) {
			g_pssr.w = r.width;
			g_pssr.h = r.height;
			g_pssr.jitter.Reset();
			g_pssr.phases.Reset();
		}
		g_pssr.jitter.Add(r.jitter[0], r.jitter[1]);
		g_pssr.phases.Add(r.jitter[0], r.jitter[1]);
	}
	if (mode == PssrBridge::Mode::Off) {
		if (seq == 1) {
			LogJson("{\"event\":\"pssr_packet\",\"mode\":\"off\",\"seq\":1,\"action\":\"none\",\"note\":\"output not written natively\"}");
		}
		return false;
	}
	const char* reason = v.LinearReady() ? "probe" : "unsafe";
	bool hlx = false, linear = false;
	if (v.LinearReady() && (mode == PssrBridge::Mode::Linear || temporal)) {
		uint64_t t = 0;
		if (temporal && PssrSession() && g_pssr.ready) {
			EnsureTaaSettings();
			if (!is_gta && has_ext && Prof().drs) {
				g_last_output.store((e.context_width << 16u) | (e.context_height & 0xffffu), std::memory_order_relaxed);
				if (g_title_state.load(std::memory_order_acquire) == 0) CheckTitle();
				if (g_title_state.load(std::memory_order_acquire) == 1) ApplyLevel();
			}
			if (!is_gta) {
				ApplySteps();
				if (const uint32_t want = g_base_want_h.load(); want != 0 && (r.height == want || e.context_height == 1440 || MonoSec() > g_base_want_until.load())) g_base_want_h.store(0);
			}
			std::lock_guard g(g_mutex);
			const uint32_t slot = (g_sequence + 1) % kSlots;
			if (g_pssr_readers[slot] || g_pssr_spatial[slot]) {
				reason = "busy";
			} else {
				const uint64_t id = ++g_sequence;
				if (PssrVerify() && !NativeTick(r.height, id)) reason = "live_transition";
				else reason = PssrBridge::HlxContract(r, e, v, is_gta) ? TryPssrHlx(seq, packet, id, r, e, out) : "contract";
				hlx = reason == nullptr;
				if (!hlx) {
					t = kTables + slot * kTablesPerSlot * 64u;
					*out = Boundary {};
					g_pssr_spatial[slot] = out->retire_id = id;
				}
			}
		} else if (!temporal && EnsureControl()) {
			*out = Boundary {};
			t = kPssrTables + (g_pssr.table++ % kPssrTableCount) * 128u;
			reason = "requested";
		} else {
			reason = "session_or_control";
		}
		if (t) {
			const auto color = PssrBridge::Tex(r.input), output = PssrBridge::Tex(r.output);
			const uint32_t ow = output.Width5() + 1u, oh = output.Height5() + 1u;
			WriteScaleTable(t, color, r.width, r.height, output, ow, oh);
			EmitDispatch(out->before, kCodeScale4A0, t, Region {}, ow, oh, compute_ring, 64);
			g_pssr.linear++;
			linear = true;
		}
	}
	if (!hlx && !linear) {
		g_pssr.refused++;
		if (temporal) std::fprintf(stderr, "[native PSSR] no safe output for packet %llu (%s)\n",
		                           static_cast<unsigned long long>(seq), reason);
	}
	std::memset(g_pssr.projection, 0, sizeof(g_pssr.projection));
	if (Loader::GtaPssr::Enabled() && (hlx || linear)) {
		g_pssr.pending_reader = out->retire_id;
		g_pssr.expected = PssrBridge::Tex(r.output);
		if ((PssrSamples() || (hlx && (PssrExposure() || PssrVerifying() || PssrTonemapBridgeWanted()))) && g_dev.control.size > kControlSize) SamplePssr(out, r, hlx);
		if (hlx && g_stage_buf.cpu && StageCaptureWanted(out->retire_id)) {
			const ShaderTextureResource src[5] = {PssrBridge::Tex(r.input), PssrBridge::Tex(r.depth), PssrBridge::Tex(r.motion),
			                                      g_dev.hlx[kOutput], PssrBridge::Tex(r.output)};
			for (unsigned i = 0; i < 5; ++i) {
				const auto& reg = kStageRegions[i];
				const uint64_t tab = kStageTables + i * 64u;
				WriteTableAt(tab, src[i], reg, g_stage_buf.va + reg.offset);
				EmitDispatch(i < 3 ? out->before : out->inspect, i == 2 ? kCodePackRg : kCodePack, tab, reg, reg.w, reg.h, false);
			}
			g_stage_pending_blit.store(out->retire_id, std::memory_order_release);
		}
		out->dispatch_id = e.dispatch_id;
		out->output_va = PssrBridge::Tex(r.output).Base40();
		if (PssrSamples() || e.dispatch_id == 1) {
			LogJson(R"({"event":"pssr_views","source":%u,"color":"0x%llx","depth":"0x%llx","motion":"0x%llx","exposure":"0x%llx"})",
			        e.dispatch_id, (unsigned long long)PssrBridge::Tex(r.input).Base40(), (unsigned long long)PssrBridge::Tex(r.depth).Base40(),
			        (unsigned long long)PssrBridge::Tex(r.motion).Base40(), (unsigned long long)PssrBridge::Tex(r.exposure).Base40());
			LogJson(R"({"event":"pssr_boundary","source":%u,"id":%llu,"hlx":%d,"output":"0x%llx"})",
			        e.dispatch_id, (unsigned long long)out->retire_id, hlx, (unsigned long long)out->output_va);
		}
	}
	const uint64_t action = hlx ? 2 : linear ? 1 : 0;
	if (PssrSamples() || g_pssr.gate.Take(PssrBridge::Kind(r, has_ext ? &e : nullptr, v) ^ (action << 62u))) {
		if (temporal && linear && Common::QuietPlay() && !UpscalerDiagnosticsWanted()) {
			std::fprintf(stderr, "[native PSSR] packet %llu using spatial fallback (%s)\n",
			             static_cast<unsigned long long>(seq), reason);
		}
		LogJson("{\"event\":\"pssr_packet\",\"mode\":\"%s\",\"seq\":%llu,\"dispatch\":%u,\"generation\":%u,\"version\":%d,\"source\":%u,\"ring\":\"%s\",\"render\":[%u,%u],"
		        "\"rect\":[%u,%u],\"flags\":%u,\"title_flags\":%u,\"present\":%u,\"issues\":%u,\"jitter\":[%.5f,%.5f],"
		        "\"motion_scale\":[%.5g,%.5g],\"pre_exposure\":%.6g,\"depth_range\":[%.6g,%.6g],\"motion_offset\":[%.5g,%.5g],"
		        "\"motion_gamma\":%.5g,\"sharpness\":%.5g,\"particle_bits\":%u,\"encoding\":%u,\"color_space\":%u,\"context\":[%u,%u],"
		        "\"output\":%s,\"color\":%s,\"depth\":%s,\"motion\":%s,\"exposure\":%s,\"previous_depth\":%s,\"particle_mask\":%s,"
		        "\"linear_refusals\":%u,\"temporal_refusals\":%u,\"action\":\"%s\",\"reason\":\"%s\",\"counts\":{\"linear\":%llu,\"refused\":%llu},"
		        "\"jitter_seq\":{\"n\":%u,\"max_abs\":[%.4f,%.4f],\"range\":\"%s\",\"period\":%u,\"distinct\":%u,\"mean\":[%.4f,%.4f],"
		        "\"phases\":\"%s\"}}",
		        PssrBridge::ModeName(mode), static_cast<unsigned long long>(seq), e.dispatch_id, e.context_generation, has_ext ? 2 : 1, e.source, compute_ring ? "compute" : "gfx",
		        r.width, r.height, r.x, r.y, r.flags, e.title_flags, e.present, e.issues, r.jitter[0], r.jitter[1], r.motion_scale[0],
		        r.motion_scale[1], r.pre_exposure, e.depth_range[0], e.depth_range[1], e.motion_offset[0], e.motion_offset[1],
		        e.motion_gamma, e.sharpness, e.particle_bits, e.encoding, e.color_space, e.context_width, e.context_height,
		        PssrDescribe(r.output).c_str(), PssrDescribe(r.input).c_str(), PssrDescribe(r.depth).c_str(),
		        PssrDescribe(r.motion).c_str(), PssrDescribe(r.exposure).c_str(), PssrDescribe(e.previous_depth).c_str(),
		        PssrDescribe(e.particle_mask).c_str(), v.linear, v.temporal, hlx ? "hlx" : linear ? "linear" : "none", hlx ? "gated" : reason,
		        static_cast<unsigned long long>(g_pssr.linear), static_cast<unsigned long long>(g_pssr.refused), g_pssr.jitter.Count(),
		        g_pssr.jitter.MaxX(), g_pssr.jitter.MaxY(), g_pssr.jitter.Verdict(), g_pssr.phases.Period(), g_pssr.phases.Distinct(),
		        g_pssr.phases.MeanX(), g_pssr.phases.MeanY(), g_pssr.phases.Verdict());
	}
	return hlx || linear;
}

uint64_t StallStampAddr(uint64_t id, unsigned which) {
	if (!StallWanted() || g_dev.control.cpu == nullptr) return 0;
	if (which >= 2) {
		if (g_dev.control.size <= kControlSize || which > 3) return 0;
		return g_dev.control.va + kControlSize + (id % kSlots) * kSampleStride + 7168 + (which - 2) * 8;
	}
	return g_dev.control.va + kStamps + (id % kSlots) * 16u + which * 8u;
}

bool SkipFsr3Dispatch(uint64_t packet) {
	// Zero is the unknown packet address and the initial value of unrecorded jobs.
	if (packet == 0 || (!SkipWanted() && !PoolBlocksFsr3())) {
		return false;
	}
	if (g_pending_count.load(std::memory_order_acquire) == 0 && !g_consumer_taa_pending.load(std::memory_order_acquire)) {
		return false;
	}
	std::lock_guard guard(g_mutex);
	// taa.output_consumer: the title's TAA, just captured, whose result HLX replaces at the consumer pass: when HLX takes
	// this frame, the resolve's own work is not needed (its output and history go unread until HLX stops).
	if (Prof().taa_out_consumer_hash != 0 && g_consumer_taa != nullptr && g_consumer_taa->packet == packet) {
		return SkipWanted() && !Calibrating() && Decide(*g_consumer_taa);
	}
	for (auto& s: g_pending) {
		for (unsigned j = 0; j < 3; j++) {
			if (s->job_packets[j] == packet) {
				const bool hlx = SkipWanted() && Decide(*s);
				if (!hlx && PoolBlocksFsr3()) {
					if (s->use_hlx < 0) Decide(*s); // (starts the promotion when FSR3 is wanted)
					return true;                    // FSR3's memory is released or moving: no FSR3 pass may run
				}
				return hlx;
			}
		}
	}
	return false;
}

// ---- Live render resolution: title adapters ----
// An adapter resizes the title's own render targets on the title's own terms and reports the size it applied; the
// transaction (LiveSwitchTick) owns everything around it: retiring a Helix helper first, confirming the new size on
// the GPU, and restarting Helix at it. Adapters never touch Helix resources.
namespace {
struct LiveRenderAdapter {
    std::span<const Preset> presets;      // sizes already validated through this title's resize path
    bool (*available)();
    uint32_t (*max_height)();             // largest live preset height the title holds
    void (*request)(uint32_t h);          // start the title-side resize
    int (*poll)(uint32_t* w, uint32_t* h); // 1 applied (title's size), 0 in progress, -1 refused or failed
    int (*reason)();                      // positive: refused before resize, negative: size is uncertain
    void (*cancel_pending)();             // drop an unclaimed request after a host timeout
    bool (*matches)(const Snapshot& s, uint32_t w, uint32_t h);
};
// Live-resolution port onto 0.1.5: the checks below came from later guide work. 0.1.5 has no GTA guide capture
// directory and no explicit exposure texture, so both are off; the title check is the same as on the source branch.
const char* GtaCaptureDir() { return nullptr; }
bool ExplicitExposureEnabled() { return false; }
bool VerifiedGtaGuideTitle() {
    static const bool matches = [] {
        std::string title, version;
        return Prof().taa_composite_table && Prof().taa_hash == 0xbe611ec637b50b49ull && // GtaTemporal::kTaa
               Loader::SystemContentParamSfoGetString("TITLE_ID", &title) &&
               Loader::SystemContentParamSfoGetString("APP_VER", &version) &&
               Loader::GtaBuild::Find(title, version) != nullptr; // PPSA38500 01.002.001, PPSA01547 01.003.001
    }();
    return matches;
}
// The running title is one of loader/gtaBuild.h's executables and the profile was made for that exact one.
const Loader::GtaBuild::Build* GtaProfileBuild() {
    static const Loader::GtaBuild::Build* const build = []() -> const Loader::GtaBuild::Build* {
        std::string title, version;
        if (!Loader::SystemContentParamSfoGetString("TITLE_ID", &title) ||
            !Loader::SystemContentParamSfoGetString("APP_VER", &version))
            return nullptr;
        const auto* b = Loader::GtaBuild::Find(title, version);
        return b != nullptr && Prof().sha256 == b->self_sha256 ? b : nullptr;
    }();
    return build;
}
// GTA VI (PPSA38500 01.002.001): the loader's executor raises the title's render-thread reset
// (loader/gtaRenderScaleProbe.h); 2560x1440 (Quality) is the cap: the title's own base PS5 size, inside its fixed
// 728 MiB render-target pool. Ultra Quality (2944x1656) is not offered: it needs ~864 MiB and stops the title.
constexpr uint32_t kGtaLiveMaxHeight = 1440;
constexpr Preset kGtaLivePresets[] = {Preset::UltraPerformance, Preset::Performance, Preset::Balanced, Preset::Quality};
uint64_t g_gta_replies_at = 0;
bool GtaLiveAvailable() {
    using GtaLiveRender::Engine;
    const int e = GtaLiveRender::g.engine.load(std::memory_order_acquire);
    // The TAA live render's setter hook exists for the original executable only (loader/gtaRenderScaleProbe.h).
    return VerifiedGtaGuideTitle() && GtaProfileBuild() != nullptr && GtaProfileBuild()->original &&
           GtaLiveRender::g.output_size.load(std::memory_order_acquire)==((3840u<<16u)|2160u) &&
           e != static_cast<int>(Engine::Unavailable) &&
           e != static_cast<int>(Engine::TimedOut) && GtaLiveRender::g.max_h.load() != 0;
}
uint32_t GtaLiveMaxHeight() { return std::min(GtaLiveRender::g.max_h.load(std::memory_order_acquire), kGtaLiveMaxHeight); }
void GtaLiveRequest(uint32_t h) {
    g_gta_replies_at = GtaLiveRender::g.replies.load(std::memory_order_acquire);
    GtaLiveRender::g.request_h.store(h, std::memory_order_release);
}
int GtaLivePoll(uint32_t* w, uint32_t* h) {
    using GtaLiveRender::Engine;
    auto& g = GtaLiveRender::g;
    if (g.replies.load(std::memory_order_acquire) == g_gta_replies_at) return 0;
    const int e = g.engine.load(std::memory_order_acquire);
    if (e == static_cast<int>(Engine::Rejected) || e == static_cast<int>(Engine::TimedOut)) return -1;
    if (e == static_cast<int>(Engine::Idle)) {
        *w = g.engine_w.load(std::memory_order_acquire);
        *h = g.engine_h.load(std::memory_order_acquire);
        return 1;
    }
    return 0;
}
int GtaLiveReason() {
    return GtaLiveRender::g.engine.load() == static_cast<int>(GtaLiveRender::Engine::TimedOut) ? -1 : GtaLiveRender::g.reject.load();
}
void GtaLiveCancelPending() { GtaLiveRender::g.request_h.exchange(0,std::memory_order_acq_rel); }
bool GtaLiveMatches(const Snapshot& s, uint32_t w, uint32_t h) {
    if (!Implausible(s).empty() || s.Field<uint32_t>(0x6f8)!=w || s.Field<uint32_t>(0x6fc)!=h ||
        s.Field<uint32_t>(0x700)!=w || s.Field<uint32_t>(0x704)!=h) return false;
    const auto& color=s.res[kColor].t;
    const auto& depth=s.res[kDepth].t;
    const auto& motion=s.res[kMotion].t;
    return color.Width5()+1u==w && color.Height5()+1u==h &&
           depth.Width5()+1u>=w && depth.Height5()+1u>=h &&
           motion.Width5()+1u>=w && motion.Height5()+1u>=h;
}
const LiveRenderAdapter kGtaAdapter {kGtaLivePresets, GtaLiveAvailable, GtaLiveMaxHeight, GtaLiveRequest, GtaLivePoll,
                                     GtaLiveReason, GtaLiveCancelPending, GtaLiveMatches};
constexpr Preset kYoteiLivePresets[] = {Preset::Performance, Preset::Quality};
bool YoteiLiveAvailable() {
    static const bool matched=[] {
        std::string title, version;
        return YoteiLiveOptIn() && !YoteiRoundTripTrigger() && Prof().drs && !Prof().taa &&
               Prof().sha256=="0c5377bb5fa74e80d57d4d9589430550721cac658ee4f259b837e371b2c99ca6" &&
               Loader::SystemContentParamSfoGetString("TITLE_ID",&title) && title=="PPSA26344" &&
               Loader::SystemContentParamSfoGetString("APP_VER",&version) && version=="02.002.000" &&
               !std::getenv("KYTY_NATIVE_UPSCALER_DRS") && !std::getenv("KYTY_NATIVE_UPSCALER_RENDER");
    }();
    return matched && GetMode()==Mode::Off && RuntimeVerified() && g_last_output.load()==((3840u<<16u)|2160u);
}
void YoteiLiveRequest(uint32_t h) {
    g_yotei_live_level.store(h==1080 ? 15 : 10,std::memory_order_release);
}
int YoteiLivePoll(uint32_t* w,uint32_t* h) {
    const auto size=g_last_render.load(std::memory_order_acquire);
    *w=size>>16u; *h=size&0xffffu;
    return LevelSize(g_yotei_live_level.load(std::memory_order_acquire))==std::pair{*w,*h} ? 1 : 0;
}
void YoteiLiveCancelPending() { g_yotei_live_level.store(-1,std::memory_order_release); }
bool YoteiLiveMatches(const Snapshot& s,uint32_t w,uint32_t h) {
    if (!Implausible(s).empty() || s.Field<uint32_t>(0x6f8)!=w || s.Field<uint32_t>(0x6fc)!=h ||
        s.Field<uint32_t>(0x700)!=3840 || s.Field<uint32_t>(0x704)!=2160) return false;
    for (unsigned i: {kColor,kDepth,kMotion}) {
        const auto& t=s.res[i].t;
        if (t.Width5()+1u!=w || t.Height5()+1u!=h) return false;
    }
    return true;
}
const LiveRenderAdapter kYoteiAdapter {kYoteiLivePresets,YoteiLiveAvailable,[] { return 1440u; },YoteiLiveRequest,YoteiLivePoll,
                                       [] { return 0; },YoteiLiveCancelPending,YoteiLiveMatches};
const LiveRenderAdapter* LiveAdapter() {
    if (!LiveSwitchOptIn()) return nullptr;
    if (kGtaAdapter.available()) return &kGtaAdapter;
    if (kYoteiAdapter.available()) return &kYoteiAdapter;
    return nullptr;
}
// The presets a live transition may target, at the title's 4K output: never DLAA (native), never above the adapter's
// cap. Without an adapter only the measured fixed size of the live upscaler test (Performance) qualifies.
bool LiveLevelAllowed(int level) {
    if (level < 0) return false;
    const auto* a = LiveAdapter();
    if (!a) return level == 15;
    for (Preset p: a->presets) {
        const int l = PresetLevelFor(p, 2160);
        if (l == level && LevelSize(l).second <= a->max_height()) return true;
    }
    return false;
}
bool LiveSessionAvailable() {
    if (PssrVerify()) return false;
    // Live GTA FG can be suspended by the transaction; other titles must still have FG off.
    // Actual retirement is required in FgDrain before the Helix or title resources are touched.
    if (!LiveSwitchOptIn() || !RuntimeVerified() || Calibrating() ||
        ((FrameGen()!=FrameGenMode::Off || FgBusy()) && !LiveFrameGenOptIn()) || g_auto.load() || EnvMode()!=Mode::Off || !LiveLevelAllowed(g_level.load()) ||
        g_output_h.load()!=0 || g_live_phase.load()==LivePhase::Failed ||
        GtaCaptureDir() || std::getenv("KYTY_GTA_HLX_GHOST") ||
        std::getenv("KYTY_GTA_HLX_REJECTION_GAIN") ||
        ExplicitExposureEnabled()) return false;
    const auto size=LevelSize(g_level.load());
    return g_last_render.load()==((size.first<<16u)|size.second);
}
} // namespace

// GTA's composite path has its own verified live backend transitions. Yotei's live DRS path
// currently runs only with the title's own FSR3.
bool LiveSwitchAvailable() {
    if (BaseLiveSession()) return g_base_next.load() < 0 && g_base_want_h.load() == 0 && !g_hlx_retire.load() && g_hlx_healthy.load() &&
                                  g_dev.state.load(std::memory_order_acquire) == 2 && g_hlx.load() >= 0 && !g_fg_switch_pending.load();
    return LiveSessionAvailable() && VerifiedGtaGuideTitle() && (kGtaAdapter.available() || GtaFixedLiveOptIn());
}
int LiveSwitchPending() {
    if (BaseLiveSession()) {
        if (const int next = g_base_next.load(); next >= 0) return next;
        return g_base_back.load() >= 0 ? g_upscaler.load() : -1;
    }
    return LiveBackend(g_live_request.load(std::memory_order_acquire));
}
bool RequestLiveUpscaler(UpscalerKind target) {
    if (BaseLiveSession()) {
        if (!LiveSwitchAvailable() || !LiveUpscalerTarget(target) || !UpscalerAvailable(target) || CurrentSettings().upscaler == target) return false;
        {
            std::lock_guard lock(g_up_note_mutex);
            g_up_note.clear();
        }
        // HelixSR's DLSS holds about 100 MiB more than FSR 4 at 4K (2026-12-22): never past the GPU's window.
        if (const MemState ms = ReadMemState(true); target == UpscalerKind::HlxDlss && ms.gpu >= 0 && ms.gpu_limit > 0 && ms.gpu + 100 > ms.gpu_limit - 64) {
            std::lock_guard lock(g_up_note_mutex);
            g_up_note = "Not enough GPU memory for HLX DLSS now. Turn frame generation off or lower the resolution first.";
            return false;
        }
        std::lock_guard g(g_mutex);
        g_base_next.store(static_cast<int>(target));
        RequestHlxRetirement();
        LogJson("{\"event\":\"live_upscaler\",\"phase\":\"retire\",\"to\":\"%s\"}", UpscalerName(target));
        return true;
    }
    std::lock_guard lock(g_fg_switch_mutex);
    if (g_fg_switch_pending.load()) return false;
    if (!LiveSwitchAvailable() || target<UpscalerKind::Game || target>=UpscalerKind::Count ||
        !LiveUpscalerTarget(target) || !UpscalerAvailable(target) || CurrentSettings().upscaler==target) return false;
    uint32_t expected=kNoLiveRequest;
    return g_live_request.compare_exchange_strong(expected,EncodeLiveRequest(target),std::memory_order_acq_rel);
}
bool LiveRenderAvailable() {
    if (BaseLiveSession()) return BaseLiveResolution() && g_base_want_h.load() == 0 && g_base_next.load() < 0 && !g_hlx_retire.load() &&
                                  g_dev.state.load(std::memory_order_acquire) == 2 && !g_fg_switch_pending.load();
    return LiveAdapter() != nullptr && LiveSessionAvailable();
}
uint32_t LiveRenderNextHeight(int step) {
    return BaseLiveResolution() ? BaseLive::Next(LevelSize(g_level.load()).second, g_base_launch_h.load(), step,
                                                    StepsTitle() ? BaseLive::kWolverineLowest : BaseLive::kHeights[0]) : 0;
}
std::string LiveRenderHeights() {
    const uint32_t lowest = StepsTitle() ? BaseLive::kWolverineLowest : BaseLive::kHeights[0], launch = g_base_launch_h.load();
    std::string out;
    uint32_t h = lowest;
    for (int i = 0; i < 4 && (i == 0 || h != lowest); i++, h = BaseLive::Next(h, launch, 1, lowest)) out += (i ? ", " : "") + std::to_string(h) + "p";
    return out;
}
std::vector<Preset> LiveRenderPresets() {
    std::vector<Preset> out;
    const auto* a = LiveAdapter();
    if (!a) return out;
    for (Preset p: a->presets) {
        const int l = PresetLevelFor(p, 2160);
        if (l > 0 && LevelSize(l).second <= a->max_height()) out.push_back(p);
    }
    return out;
}
// The API boundary: only a listed preset height, only when nothing else is in flight. An unsupported height (GTA
// VI's Ultra Quality, any DLAA, a test value) is refused here, before the title is touched.
bool RequestLiveRender(uint32_t height) {
    if (BaseLiveSession()) {
        const int level = BaseLive::LevelOf(height);
        if (!LiveRenderAvailable() || level < 0 || level == g_level.load()) return false;
        g_base_want_until.store(MonoSec() + 8.0);
        g_base_want_h.store(height);
        int preset = static_cast<int>(Preset::Custom);
        for (int p = 1; p < static_cast<int>(Preset::Custom); p++) {
            if (PresetLevel(static_cast<Preset>(p)) == level) preset = p;
        }
        g_preset.store(preset);
        g_level.store(level); // (a helper too small for it restarts by itself: TryPssrHlx's "layout")
        LogJson("{\"event\":\"live_render\",\"phase\":\"requested\",\"height\":%u,\"level\":%d}", height, level);
        return true;
    }
    std::lock_guard lock(g_fg_switch_mutex);
    if (g_fg_switch_pending.load()) return false;
    if (!LiveRenderAvailable() || LiveSwitchPending() >= 0) return false;
    bool listed = false;
    for (Preset p: LiveRenderPresets()) listed = listed || LevelSize(PresetLevelFor(p, 2160)).second == height;
    if (!listed) {
        LogJson(R"({"event":"live_render","phase":"refused_unsupported","height":%u})", height);
        return false;
    }
    if (LevelSize(g_level.load()).second == height) return false; // already there
    uint32_t expected = kNoLiveRequest;
    return g_live_request.compare_exchange_strong(expected, EncodeLiveRequest(CurrentSettings().upscaler, height),
                                                  std::memory_order_acq_rel);
}
uint32_t LiveRenderRequested() { if (BaseLiveSession()) return g_base_want_h.load(); return g_live_request.load(std::memory_order_acquire) >> 8u; }
std::pair<uint32_t, uint32_t> LiveRenderConfirmed() {
    const uint32_t v = g_live_render_confirmed.load(std::memory_order_acquire);
    return {v >> 16u, v & 0xffffu};
}
std::string LiveRenderStatus() {
    char b[200];
    const uint32_t req = LiveRenderRequested();
    const auto conf = LiveRenderConfirmed();
    if (req != 0) {
        std::snprintf(b, sizeof(b), "Render: requested %u x %u; the title is %s.", req * 16u / 9u, req,
                      g_live_phase.load() == LivePhase::Confirm ? "verifying the new size on the GPU" : "applying the change");
        return b;
    }
    const int result = g_live_render_result.load(std::memory_order_acquire);
    const int why = g_live_render_reason.load();
    if (result < 0) {
        const char* reason = why == -1 ? "the title did not confirm the resize in time" :
                             why == -2 ? "GPU resources did not confirm the requested size" :
                             why == -3 ? "the verified resize path became unavailable" :
                             why == -4 ? "frame generation did not drain its work; resize was cancelled" : GtaLiveRender::RejectText(why);
        std::snprintf(b, sizeof(b), "Render change failed: %s.", reason);
        return b;
    }
    const auto seen=g_last_render.load(std::memory_order_acquire);
    if (conf.first != 0 && seen==((conf.first<<16u)|conf.second)) {
        std::snprintf(b, sizeof(b), "Render: %u x %u confirmed from game render buffers.", conf.first, conf.second);
        return b;
    }
    return "";
}
std::string LiveSwitchStatus() {
    switch(g_live_phase.load(std::memory_order_acquire)) {
    case LivePhase::FgDrain: return "Live switch: suspending frame generation and draining its GPU work.";
    case LivePhase::Drain: return "Live switch: native TAA while GPU work drains.";
    case LivePhase::Retire: return "Live switch: retiring previous Helix helper.";
    case LivePhase::NativeGap: return "Live switch: native TAA while resources settle.";
    case LivePhase::Starting: return g_live_inplace.load() ? "Live switch: Helix continues at the new size; verifying its first frames."
                                                           : "Live switch: starting and verifying selected Helix network.";
    case LivePhase::Resize: return "Live switch: the title is re-creating its render targets.";
    case LivePhase::Confirm: return "Live switch: verifying the new render size on the GPU.";
    case LivePhase::Failed: return "Live switching stopped. Restart to try again.";
    case LivePhase::Idle: return LiveSwitchPending()>=0 ? "Live switch queued; waiting for a verified render frame." : "";
    }
    return "";
}
namespace {
// KYTY_GTA_LIVE_INPLACE=1: can the running helper take a live render-size step without a restart? Caller holds g_mutex.
LiveGuard::InPlaceInput InPlaceInputFor(UpscalerKind target, uint32_t render_h) {
	LiveGuard::InPlaceInput in;
	const auto cur  = LevelSize(g_level.load());
	in.wanted       = LiveInPlaceWanted();
	in.same_backend = CurrentSettings().upscaler == target;
	in.helper_ready = GetMode() == Mode::Hlx && g_dev.state.load(std::memory_order_acquire) == 2 && g_hlx.load() >= 0 &&
	                  g_hlx_healthy.load() && !g_hlx_retire.load() && g_hlx_good.load() > 0 &&
	                  g_hlx_backend.load() == (target == UpscalerKind::HlxDlss ? 1 : 0);
	in.fg_idle      = FrameGen() == FrameGenMode::Off && !FgBusy();
	in.layout_flags = g_layout_flags.load(std::memory_order_acquire);
	in.cur_w = cur.first, in.cur_h = cur.second;
	in.new_w = render_h * 16u / 9u, in.new_h = render_h;
	auto extent = [](unsigned i) { return LiveGuard::Extent {g_dev.region[i].w, g_dev.region[i].h}; };
	in.color    = extent(kColor);
	in.depth    = extent(kDepth);
	in.motion   = extent(kMotion);
	in.reactive = g_dev.region[kReactive].bytes != 0 ? extent(kReactive) : LiveGuard::Extent {1, 1};
	in.output   = extent(kOutput);
	return in;
}
// The in-place step's settings change: the preset's level at the confirmed size, the upscaler and its helper kept.
// A new render generation: no reuse of the previous size's descriptors, composite constants or jitter samples; the
// next HLX frame starts a new history, and its first frame at this size gets the start's reply window. Caller holds g_mutex.
bool ApplyLevelInPlace(Preset preset, uint32_t w, uint32_t h) {
	const int level = PresetLevelFor(preset, PresetTargetHeight(static_cast<UpscalerKind>(g_upscaler.load()), g_output_h.load()));
	if (LevelSize(level) != std::pair<uint32_t, uint32_t> {w, h}) return false;
	g_preset = static_cast<int>(preset);
	g_level  = level;
	BumpRenderGeneration("live_inplace", level, g_output_h.load());
	g_hlx_reset.store(true);
	g_completed_composite_size.store(0);
	g_last_hlx_ms.store(0);
	g_hlx_good.store(0);
	g_composite_time = 0; // (the first composite at the new size also resets: elapsed 0)
	g_composite_taa.reset();
	g_taa_good_stamp.valid = false;
	{
		std::lock_guard lock(g_jitter_mutex);
		g_jitter_ring.Clear();
	}
	g_hlx_slow_size.store(LiveGuard::PackSize(w, h), std::memory_order_release);
	LogJson("{\"event\":\"settings\",\"upscaler\":\"%s\",\"preset\":\"%s\",\"level\":%d,\"output_h\":%d,\"in_place\":1}",
	        UpscalerName(static_cast<UpscalerKind>(g_upscaler.load())), PresetName(preset), level, g_output_h.load());
	return true;
}
// Caller holds g_mutex at the serial graphics TAA boundary. In a drain,
// only the stage-4 title TAA is allowed; an already-armed composite keeps
// its original backend until its GPU work completes.
bool LiveSwitchTick(const Snapshot& s, bool compute_ring) {
    if (!LiveSwitchOptIn() || compute_ring || s.stage!=4) return false;
    // Keep availability checks and clock/descriptor reads off the normal frame path.
    // The scripted diagnostic still needs its per-frame counters.
    static const bool scripted=[] {
        const auto* v=std::getenv("KYTY_GTA_LIVE_UPSCALER_TEST");
        return v && !std::strcmp(v,"1");
    }();
    if (!scripted && g_live_request.load(std::memory_order_acquire)==kNoLiveRequest) {
        if (g_live_phase.load(std::memory_order_acquire)!=LivePhase::Failed) return false;
        if (GetMode()!=Mode::Hlx) return true; // failed, already back on game reconstruction
    }
    static uint64_t phase_eop=0, frames=0, confirm_frames=0;
    static double phase_time=0;
    static const LiveRenderAdapter* resize_adapter=nullptr;
    static double queued_at=0;
    static FrameGenMode resume_fg=FrameGenMode::Off; // owned by this serial boundary under g_mutex
    static int inplace_told=-1; // the in-place verdict last logged for this request
    const auto eop=g_live_probe_eop.load(std::memory_order_acquire);
    const auto now=MonoSec();
    ++frames;
    const uint32_t rw=s.Field<uint32_t>(0x6f8), rh=s.Field<uint32_t>(0x6fc);
    const auto level_size=LevelSize(g_level.load());
    const bool valid=(LiveSwitchAvailable() || LiveRenderAvailable()) && rw==level_size.first && rh==level_size.second;
    // The test exercises the same request API used by the PS menu.
    static unsigned test_step=0;
    static uint64_t test_eop=0;
    if (scripted && valid && LiveSwitchPending()<0 && g_live_phase.load()==LivePhase::Idle) {
        const auto current=CurrentSettings().upscaler;
        constexpr UpscalerKind sequence[]={UpscalerKind::HlxDlss,UpscalerKind::Hlx,UpscalerKind::HlxDlss,UpscalerKind::Game};
        if (test_step<std::size(sequence) &&
            (test_step==0 ? eop>=900 && frames>=240 :
                eop-test_eop>=180 && (current==UpscalerKind::Game || g_hlx_good.load()>=180))) {
            if (RequestLiveUpscaler(sequence[test_step])) {++test_step;test_eop=eop;}
        }
    }
    const auto phase=g_live_phase.load(std::memory_order_acquire);
    const uint32_t command=g_live_request.load(std::memory_order_acquire);
    const int request=LiveBackend(command);
    if (request<0) {
        if (phase!=LivePhase::Failed) return false;
        // Keep native TAA while previously translated composite work finishes, then switch the settings to Game.
        if (GetMode()==Mode::Hlx && g_dev.state.load()!=1 && g_arm.id==0 && g_inflight.empty() &&
            eop-phase_eop>=60 && now-phase_time>=2.0) {
            auto settings=CurrentSettings();
            settings.upscaler=UpscalerKind::Game;
            ApplySettings(settings);
        }
        return true;
    }
    const auto target=static_cast<UpscalerKind>(request);
    const uint32_t render_h=command>>8u;
    auto transition=[&](LivePhase next,const char* label) {
        phase_eop=eop;phase_time=now;frames=0;
        g_live_phase.store(next,std::memory_order_release);
        std::fprintf(stderr,"[live transition] %s target=%d height=%u render=%ux%u mono=%.3f fg=%d\n",label,request,render_h,rw,rh,now,static_cast<int>(FrameGen()));
        LogJson(R"({"event":"live_switch","phase":"%s","target":%d,"render_h":%u,"render":[%u,%u],"level":%d,"eop":%llu,"mono":%.6f,"device":%d,"backend":%d,"good":%u})",
            label,request,render_h,rw,rh,g_level.load(),(unsigned long long)eop,now,g_dev.state.load(),g_hlx_backend.load(),g_hlx_good.load());
    };
    auto finish=[&](bool ok,const char* label) {
        // Only resume on a verified healthy Helix route, never during a failed/uncertain resize or native TAA.
        if (ok && resume_fg!=FrameGenMode::Off && g_fg.state.load()!=-2 && GetMode()==Mode::Hlx && g_hlx_healthy.load() &&
            g_dev.state.load()==2 && !g_hlx_retire.load()) {
            SetFrameGen(resume_fg);
            std::fprintf(stderr,"[live transition] FG restored, game=%u lines, FG=%u lines\n",LevelSize(g_level.load()).second,FgLiveLines());
        }
        resume_fg=FrameGenMode::Off;
        g_live_inplace.store(false);
        g_hlx_slow_size.store(0);
        inplace_told=-1;
        transition(ok?LivePhase::Idle:LivePhase::Failed,label);
        g_live_request.store(kNoLiveRequest,std::memory_order_release);
        queued_at=0;
        test_eop=eop;
    };
    // The title refused before changing its resources. The previous backend can resume at the verified old size.
    auto render_refused=[&](int reason,const char* label) {
        g_live_render_reason.store(reason,std::memory_order_release);
        g_live_render_result.store(-1,std::memory_order_release);
        if (target==UpscalerKind::Game) {
            finish(true,label);
        } else {
            transition(LivePhase::NativeGap,label);
            g_live_request.store(EncodeLiveRequest(target),std::memory_order_release);
        }
    };
    auto render_failed=[&](int reason,const char* label) {
        if (resize_adapter) resize_adapter->cancel_pending();
        g_live_render_confirmed.store(0,std::memory_order_release);
        g_live_render_reason.store(reason,std::memory_order_relaxed);
        g_live_render_result.store(-1,std::memory_order_release);
        finish(false,label);
    };
    auto start=[&] {
        if (g_dev.state.load(std::memory_order_acquire)!=0 || g_hlx_retire.load() ||
            !g_inflight.empty() || g_arm.id!=0 || GetMode()!=Mode::Off) {
            finish(false,"start_not_idle");return;
        }
        // Do not rely on an optional environment memory guard for live starts.
        const MemState ms=ReadMemState(true);
        if (ms.gpu<0 || ms.gpu_limit<=0 || ms.headroom<HlxNeedMiB(0)+256 ||
            !GpuRoomFor(ms,HlxNeedMiB(0))) {
            {
                std::lock_guard lock(g_up_note_mutex);
                g_up_note="Helix start refused by the memory guard. Game reconstruction is active.";
            }
            LogJson(R"({"event":"live_memory_guard","available_mib":%ld,"swappable_mib":%ld,"gpu_mib":%ld,"gpu_limit_mib":%ld,"need_mib":%ld})",
                    ms.available,ms.swappable,ms.gpu,ms.gpu_limit,HlxNeedMiB(0)+256);
            finish(true,"memory_guard");return;
        }
        g_hlx_good.store(0);g_composite_time=0;
        g_composite_taa.reset();g_taa_good_stamp.valid=false;
        g_hlx_reset.store(true);
        auto settings=CurrentSettings();settings.upscaler=target;
        ApplySettings(settings);
        if (CurrentSettings().upscaler!=target) {finish(false,"start_refused");return;}
        transition(LivePhase::Starting,"start_network");
    };
    auto begin_resize=[&] {
        resize_adapter=nullptr;confirm_frames=0;
        transition(LivePhase::Resize,"title_resize");
    };
    // If the actual render size/config changes, do not start a new backend. A resize in flight is the one case where
    // the size may move. Once draining, keep bypassing new Helix work until teardown is complete.
    if (!valid && (phase==LivePhase::Idle || phase==LivePhase::NativeGap)) {
        finish(false,"configuration_changed");return true;
    }
    switch(phase) {
    case LivePhase::Idle:
        if (queued_at==0) queued_at=now;
        if (render_h==0 && CurrentSettings().upscaler==target) {finish(true,"already_selected");return false;}
        if (LiveFrameGenOptIn() && (FrameGen()!=FrameGenMode::Off || FgBusy())) {
            resume_fg=FrameGen();
            if (resume_fg!=FrameGenMode::Off) SetFrameGen(FrameGenMode::Off);
            transition(LivePhase::FgDrain,"suspend_fg");
            return false; // keep the current Helix backend producing real frames while FG drains
        }
        if (GetMode()==Mode::Off) {
            if (render_h!=0) begin_resize();
            else start();
            return true;
        }
        if (!g_hlx_healthy.load() || g_dev.state.load()<0) {
            finish(false,"old_backend_failed");return true;
        }
        // KYTY_GTA_LIVE_INPLACE=1: a size the running helper's layout holds, same upscaler, same output: the title
        // resizes while HLX keeps its helper (the title's TAA covers the resize and its confirmation, as before).
        if (render_h!=0 && LiveInPlaceWanted()) {
            const auto in=InPlaceInputFor(target,render_h);
            const auto verdict=LiveGuard::DecideInPlace(in);
            if (static_cast<int>(verdict)!=inplace_told) {
                inplace_told=static_cast<int>(verdict);
                LogJson(R"({"event":"live_inplace","phase":"decide","verdict":"%s","from":[%u,%u],"to":[%u,%u],"layout":{"color":[%u,%u],"depth":[%u,%u],"motion":[%u,%u],"reactive":[%u,%u],"output":[%u,%u],"flags":"0x%x"}})",
                        LiveGuard::InPlaceName(verdict),in.cur_w,in.cur_h,in.new_w,in.new_h,in.color.w,in.color.h,in.depth.w,in.depth.h,
                        in.motion.w,in.motion.h,in.reactive.w,in.reactive.h,in.output.w,in.output.h,in.layout_flags);
            }
            if (verdict==LiveGuard::InPlace::Ok && g_arm.id==0) {
                g_live_inplace.store(true);
                resize_adapter=nullptr;confirm_frames=0;
                transition(LivePhase::Resize,"title_resize_inplace");
                return true;
            }
        }
        if (g_dev.state.load()==2 && g_hlx_good.load()>0 && !g_hlx_retire.load() && g_arm.id==0) {
            transition(LivePhase::Drain,"drain_old");
            return true;
        }
        if (now-queued_at>65.0) {finish(false,"old_backend_not_ready");return true;}
        return false;
    case LivePhase::FgDrain:
        if (!FgBusy()) {
            // Old FG work has drained and the private allocations have been retired.
            queued_at=0;
            transition(LivePhase::Idle,"fg_drained");
        } else if (now-phase_time>12.0) {
            // Never resize while the old FG resources are owned; keep the working backend, and allow retry.
            if (render_h!=0) {
                g_live_render_reason.store(-4,std::memory_order_relaxed);
                g_live_render_result.store(-1,std::memory_order_release);
            }
            finish(true,"fg_drain_timeout");
        }
        return false;
    case LivePhase::Drain:
        if (now-phase_time>30.0) {finish(false,"drain_timeout");return true;}
        if (frames>=60 && eop-phase_eop>=60 && now-phase_time>=2.0 &&
            g_arm.id==0 && g_inflight.empty()) {
            RequestHlxRetirement();
            transition(LivePhase::Retire,"retire_helper");
        }
        return true;
    case LivePhase::Retire:
        if (g_dev.state.load()<0) {finish(false,"retire_failed");return true;}
        if (now-phase_time>30.0) {finish(false,"retire_timeout");return true;}
        if (g_dev.state.load(std::memory_order_acquire)==0 && !g_hlx_retire.load()) {
            auto settings=CurrentSettings();settings.upscaler=UpscalerKind::Game;
            ApplySettings(settings);
            g_composite_taa.reset();g_taa_good_stamp.valid=false;g_hlx_good.store(0);
            if (render_h!=0) begin_resize();
            else if (target==UpscalerKind::Game) finish(true,"native_active");
            else transition(LivePhase::NativeGap,"native_gap");
        }
        return true;
    case LivePhase::Resize: {
        // The title's TAA runs meanwhile (this tick keeps it); no Helix device exists (retired above, or never started),
        // or, in place, the kept helper gets no frame until the new size is confirmed and applied.
        if (!resize_adapter) {
            resize_adapter=LiveAdapter();
            if (!resize_adapter) {render_failed(-3,"adapter_gone");return true;}
            resize_adapter->request(render_h);return true;
        }
        // Continue polling the same adapter even if its availability changes after accepting the request.
        uint32_t ew=0,eh=0;
        const int r=resize_adapter->poll(&ew,&eh);
        if (r<0) {
            const int reason=resize_adapter->reason();
            if (reason<=0) render_failed(-1,"title_timeout");
            else render_refused(reason,"title_refused");
            return true;
        }
        if (r==0 && now-phase_time>60.0) {
            render_failed(-1,"title_timeout");return true;
        }
        if (r>0) {
            if (eh!=render_h || ew!=render_h*16u/9u) {
                // The title applied another size than asked: stop, never relabel it.
                render_failed(-2,"title_size_mismatch");return true;
            }
            transition(LivePhase::Confirm,"title_resized");
        }
        return true;
    }
    case LivePhase::Confirm:
        // GPU-derived: the title's TAA reads colour (and depth, motion) at the new size, frame after frame.
        if (resize_adapter->matches(s,render_h*16u/9u,render_h)) {
            ++confirm_frames;
        } else {
            confirm_frames=0;
        }
        if (now-phase_time>20.0) {
            render_failed(-2,"gpu_size_unconfirmed");return true;
        }
        if (confirm_frames>=30 && eop-phase_eop>=30) {
            Preset preset=Preset::Custom;
            for (Preset p: resize_adapter->presets) if (LevelSize(PresetLevelFor(p,2160)).second==render_h) preset=p;
            if (g_live_inplace.load()) {
                // The helper stays: same upscaler, the new preset's level, a new render generation and history.
                if (preset==Preset::Custom || !ApplyLevelInPlace(preset,rw,rh)) {render_failed(-2,"level_mismatch");return true;}
                resize_adapter->cancel_pending();
                g_live_render_confirmed.store((rw<<16u)|rh,std::memory_order_release);
                g_live_render_result.store(1,std::memory_order_release);
                g_live_render_reason.store(0,std::memory_order_release);
                g_live_request.store(EncodeLiveRequest(target),std::memory_order_release);
                transition(LivePhase::Starting,"inplace_applied");
                return true;
            }
            auto settings=CurrentSettings();
            settings.upscaler=UpscalerKind::Game;settings.preset=preset;
            ApplySettings(settings);
            const auto now_size=LevelSize(g_level.load());
            if (now_size.first!=rw || now_size.second!=rh) {render_failed(-2,"level_mismatch");return true;}
            resize_adapter->cancel_pending();
            g_live_render_confirmed.store((rw<<16u)|rh,std::memory_order_release);
            g_live_render_result.store(1,std::memory_order_release);
            g_live_render_reason.store(0,std::memory_order_release);
            g_hlx_reset.store(true);
            if (target==UpscalerKind::Game) finish(true,"render_confirmed");
            else {
                transition(LivePhase::NativeGap,"render_confirmed_native_gap");
                g_live_request.store(EncodeLiveRequest(target),std::memory_order_release);
            }
        }
        return true;
    case LivePhase::NativeGap:
        // Retire already verified the helper exit and KFD teardown. Require a second
        // of real GPU progress, then recheck available RAM and GTT in start().
        if (frames>=30 && eop-phase_eop>=30 && now-phase_time>=1.0) {start();return true;}
        return false;
    case LivePhase::Starting: {
        // In place: the kept helper must complete a composite at the new size; otherwise the safe path takes over
        // at this size (retire, native gap, a new helper), as a non-in-place step would have done.
        if (g_live_inplace.load() && (!g_hlx_healthy.load() || g_dev.state.load()<0 || g_hlx_retire.load() || now-phase_time>20.0)) {
            LogJson(R"({"event":"live_inplace","phase":"fallback","healthy":%d,"device":%d,"retire":%d,"seconds":%.2f,"good":%u})",
                    g_hlx_healthy.load()?1:0,g_dev.state.load(),g_hlx_retire.load()?1:0,now-phase_time,g_hlx_good.load());
            g_live_inplace.store(false);
            g_hlx_slow_size.store(0);
            if (g_dev.state.load()<0) {finish(false,"inplace_backend_failed");return true;}
            if (g_dev.state.load()==2 && !g_hlx_retire.load()) RequestHlxRetirement();
            g_live_request.store(EncodeLiveRequest(target),std::memory_order_release);
            transition(LivePhase::Retire,"inplace_fallback_restart");
            return true;
        }
        if (!g_hlx_healthy.load() || g_dev.state.load()<0 || now-phase_time>65.0) {
            finish(false,"backend_failed_or_timeout");return true;
        }
        uint32_t cw=0,ch=0,ow=0,oh=0;
        if (g_hlx_backend.load()==(target==UpscalerKind::HlxDlss?1:0) &&
            g_hlx_good.load()>0 && CompletedCompositeSize(cw,ch,ow,oh) &&
            cw==level_size.first && ch==level_size.second && ow==3840 && oh==2160) {
            finish(true,g_live_inplace.load()?"inplace_active":"network_active");
        }
        return false;
    }
    case LivePhase::Failed: return false;
    }
    return false;
}
} // namespace

bool TakeBoundary(uint64_t packet, uint64_t shader, bool compute_ring, Boundary* out) {
	if (!Enabled() || g_pending_count.load(std::memory_order_acquire) == 0) {
		return false;
	}
	std::lock_guard guard(g_mutex);
	auto it = std::find_if(g_pending.begin(), g_pending.end(), [&](auto& s) { return s->packet == packet && s->shader == shader; });
	if (it == g_pending.end()) {
		return false;
	}
	auto s = std::move(*it);
	g_pending.erase(it);
	g_pending_count.store(static_cast<uint32_t>(g_pending.size()), std::memory_order_release);
	return TakeBoundaryLocked(s, compute_ring, out);
}

static bool TakeBoundaryLocked(const std::shared_ptr<Snapshot>& s, bool compute_ring, Boundary* out) {
	s->compute_ring = compute_ring;
	const bool pssr = s->stage == kPssrStage;
	if (!pssr && LiveSwitchTick(*s, compute_ring)) {
		if (s->stage == 4 && !compute_ring && Prof().taa_composite_table) {
			ProbeRoute(LiveGuard::Route::LiveTransition, s->Field<uint32_t>(0x6f8), s->Field<uint32_t>(0x6fc));
		}
		return false;
	}
	const Mode mode = GetMode();
	if (!pssr && CompositeRouteWanted() && s->stage != 5 && !Calibrating()) {
		// The game post-processes at render size. Leave an exposed, jittered scene
		// there and do temporal reconstruction once, at the final scene/UI composite.
		// This avoids reconstructing 4K and then shrinking it through the game's TAA target.
		const auto& c = s->res[kColor].t;
		const auto& o = s->res[kOutput].t;
		const uint32_t w = s->Field<uint32_t>(0x6f8), h = s->Field<uint32_t>(0x6fc);
		// (Only while HLX can take the frame at the composite: a stopped or failed helper gives the title its TAA back, and so
		// does a render size other than the preset's, which the composite would refuse: a startup patch that did not apply.)
		const auto level = LevelSize(g_level.load());
		if (s != g_composite_taa || !s->id || s->generation != g_render_generation.load() ||
		    (StrictTemporal() && (compute_ring || !EarlyGuidesWanted()))) return false;
		if (w != o.Width5() + 1u || h != o.Height5() + 1u || w != level.first || h != level.second || !RuntimeVerified() ||
		    !g_hlx_healthy.load() || g_hlx_retire.load() || !DeviceReady(*s)) {
			static std::atomic<unsigned> told {0};
			if (RuntimeVerified() && (w != level.first || h != level.second) && told.fetch_add(1) < 3) {
				const int patch_level = h >= 432 && h <= 2160 && (2160 - h) % 72 == 0 && (3840 - w) % 128 == 0
				                            ? static_cast<int>((2160 - h) / 72) : -1;
				LogJson("{\"event\":\"composite_route_waits\",\"why\":\"preset level vs patch level\",\"preset\":\"%s\","
				        "\"preset_level\":%d,\"patch_level\":%d,\"render\":[%u,%u],\"preset_render\":[%u,%u]}",
				        PresetName(static_cast<Preset>(g_preset.load())), g_level.load(), patch_level, w, h, level.first, level.second);
			}
			const bool size_wait = w != o.Width5() + 1u || h != o.Height5() + 1u || w != level.first || h != level.second;
			ProbeRoute(size_wait ? LiveGuard::Route::WaitSize : LiveGuard::Route::WaitHelper, w, h);
			return false;
		}
		static bool logged_first = false; // under g_mutex
		if (!logged_first) {
			logged_first = true;
			LogJson("{\"event\":\"hlx_startup\",\"phase\":\"replace_game_taa\",\"packet\":\"0x%llx\"}",
			        static_cast<unsigned long long>(s->packet));
		}
		if (StrictTemporal()) {
			for (unsigned i: {kColor, kDepth, kMotion}) {
				const auto& r = g_dev.region[i];
				if (!r.bytes || r.w < w || r.h < h || r.format != static_cast<uint32_t>(s->res[i].t.Format())) return false;
			}
		}
		const uint32_t slot = static_cast<uint32_t>(s->id % kSlots);
		const auto now = AdmissionLocked();
		if (!now.Allows(s->import_generation) || !g_import_uses.Available(s->id, true)) return false;
		const uint64_t tab = kPassthroughTables + slot * 128u;
		static_assert(kPassthroughTables + kSlots * 128u <= kControlSize);
		WriteCopyTable(tab, c, o);
		const float exposure = s->Field<float>(0x72c);
		uint32_t bits = 0;
		std::memcpy(&bits, &exposure, sizeof(bits));
		*reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + tab + 64) = bits;
		g_arm = {s->id, now.generation}; // (this frame's composite reconstructs with exactly these inputs)
		ProbeRoute(LiveGuard::Route::Armed, w, h);
		// Early guides: depth and motion vectors are copied here, where the title's TAA reads them. By the final composite
		// GTA VI has reused their memory for other targets; the composite points HLX and frame generation at these copies.
		auto& early = out->before;
		early.clear();
		early.reserve(192);
		g_early_guides = 0;
		g_early_mask = 0;
		if (EarlyGuidesWanted() && s->res[kDepth].present && s->res[kMotion].present && g_dev.region[kDepth].bytes != 0 &&
		    g_dev.region[kMotion].bytes != 0) {
			const uint64_t base = kEarlyTables + slot * kEarlyStride;
			bool fused = false;
			if (FgGuidesWanted() && RuntimeVerified() &&
				(g_fg.state.load(std::memory_order_acquire) == 2 || (LiveFrameGenOptIn() && FgReady(*s))) &&
				g_dev.control.cpu != nullptr) {
				s->dims[kDepth]  = {std::min(s->res[kDepth].t.Width5() + 1u, w), std::min(s->res[kDepth].t.Height5() + 1u, h)};
				s->dims[kMotion] = {std::min(s->res[kMotion].t.Width5() + 1u, w), std::min(s->res[kMotion].t.Height5() + 1u, h)};
				s->dims[kColor]  = {w, h};
				unsigned early_table = 0;
				fused = FgEmit(*s, slot, early_table, compute_ring, early, true);
				if (s->fg_set >= 0) {
					static bool noted = false;
					if (!noted && UpscalerDiagnosticsWanted()) {
						noted = true;
						LogJson("{\"event\":\"early_framegen\",\"fused\":%d}", fused ? 1 : 0);
					}
					g_early_fg_set = s->fg_set;
					g_early_fg_id  = s->id;
				}
			}
			// Reduced or unavailable FG guides still need both full-size HLX inputs.
			if (!fused) {
				unsigned k = 0;
				for (unsigned i: {kDepth, kMotion}) {
					const auto& region = g_dev.region[i];
					const uint64_t et = base + 128 + k++ * 64u;
					const uint64_t code = i == kDepth && Prof().taa_depth_linear ? kCodeCopy1Rz : CopyCode(region.format);
					WriteCopyTable(et, s->res[i].t, g_dev.hlx[i]);
					EmitDispatch(early, code, et, region, std::min(w, region.w), std::min(h, region.h), compute_ring);
				}
			}
			g_early_guides = s->id;
			if (GameHistoryMaskWanted() && s->res[kReactive].present && g_dev.region[kReactive].bytes != 0 &&
				g_dev.region[kReactive].format == 1u && w <= g_dev.region[kReactive].w &&
				h <= g_dev.region[kReactive].h) {
				const uint64_t et = base + 256;
				WriteCopyTable(et, s->res[kReactive].t, g_dev.hlx[kReactive]);
				EmitDispatch(early, kCodeCopy1, et, g_dev.region[kReactive], w, h, compute_ring);
				g_early_mask = s->id;
				g_dev.cleared_dims[kReactive] = 0; // next zero-fallback frame must clear again
			}
			if (UpscalerDiagnosticsWanted()) {
				static unsigned told = 0; // under g_mutex
				if (told < 2) {
					++told;
					LogJson("{\"event\":\"early_guides\",\"invocation\":%llu,\"render\":[%u,%u]}", static_cast<unsigned long long>(s->id), w, h);
				}
			}
		}
		const bool keep_taa = CompositeKeepsTaa() || s->keep_taa;
		g_composite_kept_taa.store(keep_taa, std::memory_order_relaxed);
		if (!early.empty() || !keep_taa) {
			out->use = g_import_uses.Reserve(s->id, true, g_early_fg_set, MonoSec());
			if (!out->use) { DropCompositeLocked(); return false; }
			if (g_early_fg_set >= 0) {
				std::lock_guard f(g_fg.mutex);
				g_fg.early_writer[g_early_fg_set] = out->use;
			}
		}
		if (keep_taa) { // the title's TAA runs; the composite upscales its result
			if (early.empty()) return false;
			out->id            = 0;
			out->gate          = 0;
			out->skip_dispatch = false;
			return true;
		}
		out->id = 0; // a GPU-only replacement, no helper or FG boundary here
		out->gate = 0;
		out->skip_dispatch = true;
		Region region {};
		if (const uint32_t rank = GlintRank(); rank != 0) {
			*reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + tab + 68) = rank;
			static std::atomic<bool> noted {false};
			if (!noted.exchange(true)) LogJson("{\"event\":\"glint_filter\",\"rank\":%u,\"render\":[%u,%u]}", rank, w, h);
			EmitDispatch(out->before, kCodeGlintTaa, tab, region, w, h, compute_ring, 52);
		} else {
			EmitDispatch(out->before, kCodeCopy4Scale, tab, region, w, h, compute_ring);
		}
		return true;
	}
	// The title's own FSR3 (Mode::Off) inserts nothing unless frame generation wants this frame's guides.
	// (a statically discovered TAA still calibrating: guide and luminance planes only; the title's TAA stays)
	const bool calibrating = !pssr && Calibrating();
	// (PSSR: PssrPacket verified the packet instead of RuntimeVerified; guides only with this frame's matched camera)
	const bool fg      = (pssr ? PssrFrameGen() && s->live_camera : RuntimeVerified()) && FgGuidesWanted() && FgReady(*s) &&
	                g_dev.control.cpu != nullptr;
	// (and, for a resolve with two outputs, until the displayed one is known)
	// PSSR has no title TAA shader for RuntimeVerified/Decide. PssrPacket
	// has checked the v2 contract and the exact device layout under this lock.
	const bool upscale = pssr ? mode == Mode::Hlx
	                     : calibrating || !OutputsDecided() || mode == Mode::Off ? false
	                     : mode == Mode::Hlx                                    ? Decide(*s)
	                                                                            : (DeviceReady(*s) && ActiveWindow());
	// A composite has no guides-only or stand-in success. Reject it before
	// queuing anything or releasing a previously emitted early producer.
	if (s->stage == 5 && (!upscale || mode != Mode::Hlx)) return false;
	if (upscale && mode == Mode::Hlx && !AdmissionLocked().Allows(g_import_uses.Generation())) return false;
	if (!pssr && !g_import_uses.Available(s->id, false)) return false;
	if (!upscale && !pssr && PoolBlocksFsr3()) {
		// FSR3's working memory is released (or moving back): its accumulate pass must not run. Nothing is inserted
		// but the pass's removal (and the guide copies when frame generation wants them).
		Decide(*s);
		out->id            = s->id;
		out->gate          = 0;
		out->gate_ref      = 0;
		out->before.clear();
		out->after.clear();
		out->skip_dispatch = true;
		unsigned table = 0;
		if (fg) {
			FgEmit(*s, static_cast<uint32_t>(s->id % kSlots), table, compute_ring, out->before);
		}
		StandIn(*s, static_cast<uint32_t>(s->id % kSlots), table, compute_ring, out->before);
		if (fg) {
			if (s->fg_set >= 0) {
				s->gated          = false;
				g_inflight[s->id] = s;
				StartWorker();
			}
		}
		return true;
	}
	if (!upscale && !fg) {
		if (s->fg_set >= 0) {
			int expect = 1;
			g_fg.set[s->fg_set].compare_exchange_strong(expect, 0);
			s->fg_set = -1;
		}
		return false;
	}
	// Every resource the mode needs must match the staging layout chosen at init (sizes and formats).
	// This frame's extent: the descriptor's own, clipped to the dispatch's render size for render-size inputs.
	const uint32_t rw = s->Field<uint32_t>(0x6f8), rh = s->Field<uint32_t>(0x6fc);
	for (unsigned i = 0; i < kResCount; i++) {
		const auto& t = s->res[i].t;
		uint32_t    w = t.Width5() + 1u, h = t.Height5() + 1u;
		if (i != kOutput && rw != 0 && rh != 0) {
			w = std::min(w, rw);
			h = std::min(h, rh);
		}
		s->dims[i] = {w, h};
	}
	auto fits = [&](unsigned i, bool ignore_extent = false) {
		const auto& r = g_dev.region[i];
		const auto& t = s->res[i].t;
		if (pssr) {
			const auto format = (i == kDepth || i == kExposure) ? 22u : i == kMotion ? 29u : 71u;
			return s->res[i].present && r.bytes && r.format == format && s->dims[i][0] <= r.w && s->dims[i][1] <= r.h;
		}
		return s->res[i].present && Plain2D(t) && r.bytes != 0 && (ignore_extent || (s->dims[i][0] <= r.w && s->dims[i][1] <= r.h)) &&
		       (static_cast<uint32_t>(t.Format()) == r.format ||
		        (Prof().taa_raster && i == kMotion && static_cast<uint32_t>(t.Format()) == 71u && r.format == 29u) ||
		        // (a table_bicubic_v1 composite's scene, GTA VI's 2_10_10_10: copy4 converts it into the RGBA16F colour region)
		        (s->stage == 5 && i == kColor && Prof().taa_composite_table && r.format == 71u &&
		         static_cast<uint32_t>(t.Format()) == CompositeSceneFormat()));
	};
	static constexpr unsigned kPack[] = {kColor, kDepth, kMotion, kReactive, kComposition, kOutput, kDilatedMotion, kDilatedDepth};
	const uint32_t        slot    = static_cast<uint32_t>(s->id % kSlots);
	out->id                       = s->id;
	out->gate                     = reinterpret_cast<uint64_t>(&g_gates[slot]);
	out->gate_ref                 = static_cast<uint32_t>(s->id);
	out->before.clear();
	out->after.clear();
	out->skip_dispatch = false;
	unsigned table = 0;
	bool     fg_fused_hlx = false;
	if (fg && s->fg_set < 0) {
		// On PSSR mode 5 (where guides_only discards out->before on any HLX rejection), pre-verify HLX
		// input/output fit so hlx_fg_guides.s can fuse FG guides + HLX depth/motion copies into 1 dispatch.
		const bool pssr_hlx_ready =
		    pssr && upscale && mode == Mode::Hlx && fits(kColor) && fits(kDepth) && fits(kMotion) && fits(kOutput) &&
		    (!s->res[kExposure].present || fits(kExposure));
		fg_fused_hlx = FgEmit(*s, slot, table, compute_ring, out->before, false, pssr_hlx_ready);
	}
	// Frame generation's guide copies alone: no gate (the title's FSR3 output stays as it is), only the EOP.
	auto guides_only = [&]() {
		if (s->stage == 5) return false;
		if (s->fg_set < 0) {
			return false;
		}
		if (pssr) {
			// No title reconstruction to keep: PssrPacket discards this boundary (its guide copies too) and writes
			// the spatial fallback. The reserved set never completes, so no flip can pair with it.
			int expect = 1;
			g_fg.set[s->fg_set].compare_exchange_strong(expect, 0);
			s->fg_set = -1;
			return false;
		}
		out->gate     = 0;
		out->gate_ref = 0;
		out->after.clear();
		out->skip_dispatch = false;
		s->gated           = false;
		g_inflight[s->id]  = s;
		StartWorker();
		return true;
	};
	if (!upscale) {
		return guides_only();
	}
	if (mode == Mode::Hlx) {
		// The title's inputs straight into HLX's textures, HLX's output straight into the title's output.
		auto synthetic_mask = [&](unsigned i) {
			return (i == kReactive || i == kComposition) && !s->res[i].present && (Prof().taa || pssr) && g_dev.region[i].bytes != 0;
		};
		// KYTY_UPSCALER_FIT: a region that fails on its extent alone asks for a grow (after a few such invocations).
		auto extent_misfit = [&](unsigned i, bool output) {
			if (FitOn() && fits(i, true)) {
				const auto& t = s->res[i].t;
				FitMisfit(output, std::max(s->dims[i][0], t.Width5() + 1u), std::max(s->dims[i][1], t.Height5() + 1u), g_dev.region[i].w,
				          g_dev.region[i].h);
			}
		};
		for (unsigned i: {kColor, kDepth, kMotion, kReactive, kComposition}) {
			if (!synthetic_mask(i) && !fits(i)) {
				extent_misfit(i, false);
				return guides_only(); // all or nothing: the title's FSR3 output stays
			}
		}
		// HLX's output at another size than the title's (the output resolution setting): scaled into it.
		const auto& out_r  = g_dev.region[kOutput];
		// A larger allocation is capacity, not an upscale request. HLX dispatches only the active output
		// rectangle when a raster title changes it between scenes.
		const bool  scaled = out_r.w < s->dims[kOutput][0] || out_r.h < s->dims[kOutput][1];
		if (g_fit_out_extent.load() && !fits(kOutput)) { // (KYTY_UPSCALER_FIT: a larger output target is a misfit, not a scale)
			extent_misfit(kOutput, true);
			return guides_only();
		}
		FitFitted();
		if (scaled ? !(s->res[kOutput].present && Plain2D(s->res[kOutput].t) && out_r.bytes != 0 && out_r.format == 71 &&
		               static_cast<uint32_t>(s->res[kOutput].t.Format()) == 71 && out_r.w < s->dims[kOutput][0] &&
		               out_r.h < s->dims[kOutput][1] && table + 7 <= kTablesPerSlot)
		           : !fits(kOutput)) {
			return guides_only();
		}
		if (!pssr && s->stage != 5) {
			const auto now = AdmissionLocked();
			if (!now.Allows(now.generation)) return guides_only();
			out->use = g_import_uses.Reserve(s->id, false, -1, MonoSec());
			if (!out->use) return guides_only();
		}
		// A wrapped gate reference must not match an old release in this slot.
		std::atomic_ref<uint32_t>(g_gates[slot]).store(~out->gate_ref, std::memory_order_release);
		g_last_render = (s->dims[kColor][0] << 16u) | (s->dims[kColor][1] & 0xffffu);
		g_last_output = (s->dims[kOutput][0] << 16u) | (s->dims[kOutput][1] & 0xffffu);
		for (unsigned i: {kColor, kDepth, kMotion, kReactive, kComposition}) {
			if (fg_fused_hlx && (i == kDepth || i == kMotion)) continue; // already written by hlx_fg_guides.s
			const uint64_t t = kTables + (slot * kTablesPerSlot + table++) * 64u;
			if (!pssr && (i == kDepth || i == kMotion || i == kReactive) && s->res[i].present && s->res[i].t.Base40() == g_dev.hlx[i].Base40()) continue; // (early guides)
			if (synthetic_mask(i)) { // cleared once per extent: HLX never writes to its mask inputs
				const uint32_t cw = g_dev.region[i].w <= 1u ? 1u : s->dims[kColor][0];
				const uint32_t ch = g_dev.region[i].h <= 1u ? 1u : s->dims[kColor][1];
				const uint64_t want_dims = (static_cast<uint64_t>(cw) << 32u) | ch;
				if (g_dev.cleared_dims[i] != want_dims) {
					WriteCopyTable(t, g_dev.hlx[i], g_dev.hlx[i]);
					EmitDispatch(out->before, kCodeClear1, t, g_dev.region[i], cw, ch, compute_ring);
					g_dev.cleared_dims[i] = want_dims;
				}
				continue;
			}
			if (pssr && i == kColor && (s->pssr_cb_sil || s->pssr_tonemap) && CopyCode(g_dev.region[i].format) == kCodeCopy4 &&
			    table < kTablesPerSlot) {
				table++; // pssr_pack uses two consecutive 64-byte slots (128 B)
				WritePssrPackTable(t, s->res[kColor].t, g_dev.hlx[kColor], s->res[kDepth].t, s->pssr_exposure);
				Region pr = g_dev.region[i];
				pr.pitch  = (s->pssr_cb_sil ? 1u : 0u) | (s->pssr_tonemap ? 2u : 0u);
				EmitDispatch(out->before, kCodePssrPack, t, pr, s->dims[i][0], s->dims[i][1], compute_ring, 28);
				continue;
			}
			WriteCopyTable(t, s->res[i].t, g_dev.hlx[i]);
			if (i == kColor && s->stage == 5 && Prof().taa_composite_table && !CompositeKeepsTaa() && !g_composite_kept_taa.load(std::memory_order_relaxed) && DespeckleMode() != 0 &&
			    CopyCode(g_dev.region[i].format) == kCodeCopy4) { // despeckle4 stores four channels, as copy4 (10x10 LDS tile: 3 blocks = 1536 B)
				static std::atomic<bool> noted {false};
				s->filtered = true;
				const bool glint = DespeckleMode() == 2;
				if (!noted.exchange(true))
					LogJson("{\"event\":\"despeckle\",\"size\":[%u,%u],\"mode\":%d}", s->dims[i][0], s->dims[i][1], DespeckleMode());
				EmitDispatch(out->before, glint ? kCodeDespeckle4G : kCodeDespeckle4, t, g_dev.region[i],
				             s->dims[i][0], s->dims[i][1], compute_ring, glint ? 44 : 24, glint ? 0 : 3);
				continue;
			}
			const uint64_t code = !pssr && i == kDepth && Prof().taa_depth_linear ? kCodeCopy1Rz : CopyCode(g_dev.region[i].format);
			EmitDispatch(out->before, code, t, g_dev.region[i], s->dims[i][0], s->dims[i][1], compute_ring);
		}
		if (pssr && s->res[kExposure].present) {
			if (!fits(kExposure) || table + 2 > kTablesPerSlot) return guides_only(); // (PSSR: releases a reserved FG set)
			const uint64_t t = kTables + (slot * kTablesPerSlot + table++) * 64u;
			WriteCopyTable(t, s->res[kExposure].t, g_dev.hlx[kExposure]);
			EmitDispatch(out->before, kCodeCopy1, t, g_dev.region[kExposure], 1, 1, false);
		}
		if (s->stage == 5) {
			// The same pre-filter scene T# as copy4, plus already packed
			// same-frame guides. No sampling freshly written colour without
			// a barrier. Keep the CPU gate until Done and the staging copy.
			if (g_crops.cpu && s->early_guides && !compute_ring && !fg && table + kCrops.size() <= kTablesPerSlot &&
			    rw == 1920 && rh == 1080 && out_r.w == 3840 && out_r.h == 2160 &&
			    ((s->id >= 600 && s->id < 612) || (s->id >= 1200 && s->id < 1212))) {
				constexpr unsigned inputs[] = {kColor, kDepth, kMotion, kReactive};
				for (unsigned k = 0; k < kCrops.size(); k++) {
					const auto& res = s->res[inputs[k]];
					if (!res.present || (k && res.t.Base40() != g_dev.hlx[inputs[k]].Base40())) continue;
					const auto& r = kCrops[k];
					const uint64_t t = kTables + (slot * kTablesPerSlot + table++) * 64u;
					WriteTableAt(t, res.t, r, g_crops.va + r.offset);
					EmitDispatch(out->before, k == 2 ? kCodePackRg : kCodePack, t, r, r.w, r.h, false);
					s->capture |= 1u << k;
				}
			}
			// TakeComposite commits this job only after validating its gate,
			// generation and sampling draw. Until then nothing is queued.
			out->skip_dispatch = true;
			out->success_flag = g_dev.control.va + kFlags + slot * 4u;
			*reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + kFlags + slot * 4u) = 0u;
			return true;
		}
		const uint64_t t          = kTables + (slot * kTablesPerSlot + table) * 64u;
		const bool     taa_scaled = !pssr && !scaled && Prof().taa && (Prof().taa_raster || Prof().taa_scale.Valid() || CalibratedExposure());
		const bool     pssr_tm    = pssr && !scaled && s->pssr_tonemap && table + 2 <= kTablesPerSlot;
		table += (scaled || taa_scaled || pssr_tm) ? 2 : 1;
		std::vector<uint32_t> d;
		if (taa_scaled) { // HLX's output x the TAA's exposure (the colour HLX saw is before it), alpha 1
			WriteCopyTable(t, g_dev.hlx[kOutput], s->res[kOutput].t);
			const float f = s->Field<float>(0x72c);
			uint32_t    u = 0;
			std::memcpy(&u, &f, 4);
			*reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + t + 64) = u;
			EmitDispatch(d, kCodeCopy4Scale, t, out_r, s->dims[kOutput][0], s->dims[kOutput][1], compute_ring);
		} else if (scaled) {
			WriteScaleTable(t, g_dev.hlx[kOutput], out_r.w, out_r.h, s->res[kOutput].t, s->dims[kOutput][0], s->dims[kOutput][1]);
			EmitDispatch(d, kCodeScale4A0, t, out_r, s->dims[kOutput][0], s->dims[kOutput][1], compute_ring, 64);
		} else if (pssr_tm) {
			WritePssrTmUnpackTable(t, g_dev.hlx[kOutput], s->res[kOutput].t, s->pssr_exposure);
			EmitDispatch(d, kCodePssrTmUnpackA0, t, out_r, s->dims[kOutput][0], s->dims[kOutput][1], compute_ring, 16);
		} else {
			WriteCopyTable(t, g_dev.hlx[kOutput], s->res[kOutput].t);
			EmitDispatch(d, kCodeCopy4A0, t, out_r, s->dims[kOutput][0], s->dims[kOutput][1], compute_ring);
		}
		if (s->raster_history.present && table < kTablesPerSlot) {
			const uint64_t ht = kTables + (slot * kTablesPerSlot + table++) * 64u;
			WriteCopyTable(ht, g_dev.hlx[kOutput], s->raster_history.t);
			EmitDispatch(d, kCodeCopy4A1, ht, out_r, s->dims[kOutput][0], s->dims[kOutput][1], compute_ring);
		}
		if (pssr || s->raster_history.present) {
			// The title has no resolve underneath. A failed Done must write
			// current colour, never unpack stale network output.
			const uint64_t fallback = kPassthroughTables + slot * 128u;
			WriteScaleTable(fallback, s->res[kColor].t, rw, rh, s->res[kOutput].t, s->dims[kOutput][0], s->dims[kOutput][1]);
			std::vector<uint32_t> spatial;
			EmitDispatch(spatial, kCodeScale4A0, fallback, out_r, s->dims[kOutput][0], s->dims[kOutput][1], compute_ring, 64);
			const uint64_t failed = g_dev.control.va + kFailFlags + slot * 4u;
			*reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + kFailFlags + slot * 4u) = 1u;
			out->after.insert(out->after.end(), {Pkt3(0x22, 4, compute_ring), static_cast<uint32_t>(failed),
			    static_cast<uint32_t>(failed >> 32u), 0u, static_cast<uint32_t>(spatial.size())});
			out->after.insert(out->after.end(), spatial.begin(), spatial.end());
		}
		const uint64_t flag = g_dev.control.va + kFlags + slot * 4u;
		*reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + kFlags + slot * 4u) = 0u;
		out->after.push_back(Pkt3(0x22, 4, compute_ring)); // COND_EXEC: skip the unpack unless HLX finished
		out->after.push_back(static_cast<uint32_t>(flag));
		out->after.push_back(static_cast<uint32_t>(flag >> 32u));
		out->after.push_back(0u);
		out->after.push_back(static_cast<uint32_t>(d.size()));
		out->after.insert(out->after.end(), d.begin(), d.end());
		out->skip_dispatch = !Prof().taa_raster && SkipWanted();
		if (pssr) {
			g_pssr_readers[slot] = s->id;
			out->retire_id = s->id;
		}
		g_inflight[s->id] = s;
		StartWorker();
		if (HlxPrerecordWanted()) {
			std::lock_guard wg(g_work_mutex);
			g_work.push_back({s->id, true, true});
			g_work_cv.notify_one();
		}
		return true;
	}
	for (unsigned i: kPack) {
		if ((i == kOutput && mode != Mode::Roundtrip && mode != Mode::Probe) || (i >= kDilatedMotion && mode != Mode::Probe)) {
			continue;
		}
		if (!fits(i)) {
			if (s->id <= 4) {
				LogJson("{\"event\":\"skip_resource\",\"invocation\":%llu,\"name\":\"%s\"}", static_cast<unsigned long long>(s->id), kNames[i]);
			}
			continue;
		}
		const uint64_t t = kTables + (slot * kTablesPerSlot + table++) * 64u;
		WriteTable(t, s->res[i].t, g_dev.region[i]);
		EmitDispatch(out->before, g_dev.region[i].format == 29 ? kCodePackRg : kCodePack, t, g_dev.region[i], s->dims[i][0], s->dims[i][1],
		             compute_ring);
	}
	// Unpack into the game's own output, through its own T#: roundtrip writes back what pack read
	// from it (identity), passthrough writes the jittered colour (same size and format only).
	const unsigned src = (mode == Mode::Roundtrip || mode == Mode::Hlx) ? kOutput : mode == Mode::Passthrough ? kColor : kResCount;
	if (src != kResCount && fits(kOutput) && fits(src) && s->dims[src] == s->dims[kOutput] &&
	    g_dev.region[src].format == g_dev.region[kOutput].format) {
		const uint64_t t = kTables + (slot * kTablesPerSlot + table++) * 64u;
		WriteTable(t, s->res[kOutput].t, g_dev.region[src]);
		std::vector<uint32_t> d;
		EmitDispatch(d, mode == Mode::Hlx ? kCodeUnpackA0 : kCodeUnpack, t, g_dev.region[src], s->dims[kOutput][0], s->dims[kOutput][1],
		             compute_ring);
		const uint64_t flag = g_dev.control.va + kFlags + slot * 4u;
		*reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + kFlags + slot * 4u) = 0u;
		(void)0;
		out->after.push_back(Pkt3(0x22, 4, compute_ring)); // COND_EXEC: skip the unpack unless the CPU set the flag
		out->after.push_back(static_cast<uint32_t>(flag));
		out->after.push_back(static_cast<uint32_t>(flag >> 32u));
		out->after.push_back(0u);
		out->after.push_back(static_cast<uint32_t>(d.size()));
		out->after.insert(out->after.end(), d.begin(), d.end());
	}
	g_inflight[s->id] = s;
	StartWorker();
	return true;
}

bool CompositeShaderMatch(uint64_t ps) {
    const TitleProfile& P = Prof();
    if (ps == 0 || !CompositeRouteWanted() || !RuntimeVerified() || Calibrating()) return false;
    const bool ready = g_dev.state.load(std::memory_order_acquire)==2;
    if (!P.taa_composite_hash_hdr && !ready) return false;
    thread_local FastShaderCache tl_cache;
    const uint32_t gen=g_comp_cache_gen.load(std::memory_order_acquire);
    int match=tl_cache.Lookup(ps,gen);
    if (match<0) {
        static std::map<uint64_t,int> shaders;
        std::lock_guard lock(g_hl_mutex);
        auto it=shaders.find(ps);
        if(it==shaders.end()) {
            const uint64_t hash=CodeHash64(ps);
            if(!hash)return false;
            if(shaders.size()>4096){shaders.clear();g_comp_cache_gen.fetch_add(1,std::memory_order_release);}
            it=shaders.emplace(ps,hash==P.taa_composite_hash?1:(P.taa_composite_hash_hdr && hash==P.taa_composite_hash_hdr?2:0)).first;
        }
        match=it->second;
        tl_cache.Store(ps,match);
    }
    if (!match) return false;
    if (P.taa_composite_hash_hdr) {
        using HlxLifetime::VariantAction;
        switch (HlxLifetime::ObserveVariant(g_composite_seen, match - 1, ready, g_layout_hdr.load())) {
            case VariantAction::Wait: return false;
            case VariantAction::Retire:
                RequestHlxRetirement();
                return false;
            case VariantAction::Compatible: break;
        }
    }
    return ready && g_hlx_healthy.load() && !g_hlx_retire.load() && g_hlx.load() >= 0;
}

bool TakeComposite(uint64_t packet, uint64_t ps, const uint32_t* ud, uint32_t ud_have,
                   Boundary* out, uint64_t* replacement_ud) {
	const TitleProfile& P  = Prof();
	const uint32_t      cu = P.taa_composite_table ? P.taa_composite_ud : 0u; // the user data pair the composite reads through
	if (!CompositeShaderMatch(ps)) return false;
	HlxLifetime::Arm arm;
	{
		std::lock_guard lock(g_mutex);
		arm = g_arm;
		if (!g_composite_taa || !arm.Matches(AdmissionLocked(), g_composite_taa->id, g_composite_taa->generation,
		                                   g_render_generation.load())) return false;
	}
	// Read guest descriptors outside the producer lock. A rejected draw can
	// discard only its own capture, even if a newer TAA arrived meanwhile.
	struct Pending {
		uint64_t id;
		~Pending() {
			if (!id) return;
			std::lock_guard lock(g_mutex);
			if (g_arm.id == id) DropCompositeLocked();
		}
	} pending {arm.id};
	if (cu >= 15u || ((ud_have >> cu) & 3u) != 3u) return false;
	auto reject = [](const char* why, float a, float b, uint32_t w, uint32_t h) {
		static std::atomic<unsigned> noted {0};
		if (noted.fetch_add(1) < 4) LogJson("{\"event\":\"composite_rejected\",\"why\":\"%s\",\"value\":[%.6g,%.6g],\"scene\":[%u,%u]}", why, a, b, w, h);
		return false;
	};
	ShaderTextureResource scene {};
	uint64_t scene_at = 0;
	const uint64_t root = (static_cast<uint64_t>(ud[cu]) | (static_cast<uint64_t>(ud[cu + 1u]) << 32u)) & 0xffffffffffffull;
	// DeS (scene_ui_bicubic_v1): root -> {globals pointer, UI pointer}, globals[0..3] = source w, h, 1/w, 1/h.
	// GTA VI (table_bicubic_v1): root = a table {scene T#, ..., constants pointer}, constants[0..1] = source w, h.
	uint64_t pointers[2] {};
	uint32_t globals[64] {}, table_words[16] {};
	uint64_t consts_va = 0;
	if (P.taa_composite_table) {
		// One locked read for the table (the scene T# is in it), one for the constants. A frame whose TAA the route already
		// replaced must not lose its HLX frame to a busy lock (it would show the jittered scene): the last good reads
		// stand in, while recent (the scene image and the constants' layout stay; only the dither's slice moves).
		static std::mutex cache_mutex;
		static uint64_t cache_imports = 0;
		static LiveGuard::Stamp cache_stamp; // (one render generation only: a resize changes the scene image and constants)
		static ShaderTextureResource cache_scene {};
		static uint64_t   cache_scene_at = 0;
		static uint32_t   cache_table[16] {}, cache_consts[64] {};
		ReadCacheScope    prefetch;
		const uint32_t    tb = P.taa_composite_table_bytes, cb = P.taa_composite_consts_bytes;
		bool ok = prefetch.Add(root, tb) && ResolvePath(ud, ud_have, P.taa_composite_scene, &scene_at) &&
		          TryRead(scene_at, scene.fields, 32) == 32 && TryRead(root, table_words, tb) == tb;
		if (ok) {
			consts_va = (static_cast<uint64_t>(table_words[P.taa_composite_consts_ptr / 4u]) |
			             (static_cast<uint64_t>(table_words[P.taa_composite_consts_ptr / 4u + 1u]) << 32u)) & 0xffffffffffffull;
			ok = consts_va >= 0x10000 && TryRead(consts_va, globals, cb) == cb;
		}
		std::lock_guard lock(cache_mutex);
		const uint64_t generation = g_render_generation.load(std::memory_order_acquire);
		if (ok) {
			cache_imports = arm.imports;
			cache_stamp    = {generation, MonoSec(), true};
			cache_scene    = scene;
			cache_scene_at = scene_at;
			std::memcpy(cache_table, table_words, sizeof(cache_table));
			std::memcpy(cache_consts, globals, sizeof(cache_consts));
		} else {
			if (cache_imports != arm.imports || !LiveGuard::Reusable(cache_stamp, generation, MonoSec(), 0.5)) return false;
			scene    = cache_scene;
			scene_at = cache_scene_at;
			std::memcpy(table_words, cache_table, sizeof(table_words));
			std::memcpy(globals, cache_consts, sizeof(globals));
			g_taa_diag[8].fetch_add(1, std::memory_order_relaxed);
		}
		if (!Plain2D(scene)) return false;
	} else if (!ResolvePath(ud, ud_have, P.taa_composite_scene, &scene_at) || TryRead(scene_at, scene.fields, 32) != 32 || !Plain2D(scene)) {
		return false;
	}
	const uint32_t width = scene.Width5() + 1u, height = scene.Height5() + 1u;
	if (static_cast<uint32_t>(scene.Format()) != CompositeSceneFormat()) {
		return reject("scene format", static_cast<float>(scene.Format()), static_cast<float>(CompositeSceneFormat()), width, height);
	}
	const auto render = LevelSize(g_level.load());
	if (width != render.first || height != render.second) return reject("scene size", static_cast<float>(render.first), static_cast<float>(render.second), width, height);
	if (P.taa_composite_table) {
		// The table's scene T# must be the image this draw samples (the path read above).
		if (std::memcmp(table_words + P.taa_composite_scene_off / 4u, scene.fields, 32) != 0) return reject("scene T# moved", 0, 0, width, height);
	} else if (TryRead(root, pointers, sizeof(pointers)) != sizeof(pointers) ||
	           TryRead(pointers[0] & 0xffffffffffffull, globals, 24 * 4) != 24 * 4) {
		return false;
	}
	float dimensions[2] {};
	std::memcpy(dimensions, globals, sizeof(dimensions));
	if (!std::isfinite(dimensions[0]) || !std::isfinite(dimensions[1]) || std::fabs(dimensions[0] - width) > 0.1f || std::fabs(dimensions[1] - height) > 0.1f) return reject("source dimensions", dimensions[0], dimensions[1], width, height);
	std::unique_lock lock(g_mutex);
	if (!g_composite_taa || !Enabled() || !CompositeRouteWanted() || g_arm.id != arm.id ||
	    !arm.Matches(AdmissionLocked(), g_composite_taa->id, g_composite_taa->generation, g_render_generation.load()) ||
	    (P.taa_composite_hash_hdr && g_layout_hdr.load() != g_composite_seen.load()) ||
	    LevelSize(g_level.load()) != std::pair {width, height} || !g_dev.control.cpu || !g_dev.control.va) return false;
	const auto taa_id = arm.id;
	const auto snapshot = g_composite_taa;
	uint64_t frame_id;
	{
		auto& frame = *snapshot;
		frame.fg_set = -1; // adopt only a still-reserved set for this exact TAA
		if (g_early_guides != 0 && g_early_guides == taa_id) { // the TAA pass's copies, not the reused memory
			frame.early_guides = true;
			frame.res[kDepth].t       = g_dev.hlx[kDepth];
			frame.res[kDepth].handle  = 0;
			frame.res[kMotion].t      = g_dev.hlx[kMotion];
			frame.res[kMotion].handle = 0;
		}
        if (GameHistoryMaskWanted()) {
            const bool fresh = g_early_mask != 0 && g_early_mask == taa_id && frame.res[kReactive].present;
            if (fresh) {
                frame.res[kReactive].t = g_dev.hlx[kReactive];
                frame.res[kReactive].handle = 0;
            } else {
                frame.res[kReactive].present = false;
            }
            if (UpscalerDiagnosticsWanted()) {
                static uint64_t supplied = 0, cleared = 0; // under g_mutex
                const auto n = fresh ? ++supplied : ++cleared;
                if (n == 1 || n % 600 == 0)
                    std::fprintf(stderr, "GTA history mask: HLX %s supplied=%llu cleared=%llu\n",
                                 fresh ? "same-frame guide" : "zero fallback", static_cast<unsigned long long>(supplied),
                                 static_cast<unsigned long long>(cleared));
            }
        }
		if (StrictTemporal() && !frame.early_guides) return false;
		if (frame.Field<uint32_t>(0x6f8) != width || frame.Field<uint32_t>(0x6fc) != height) return false;
		frame.id = ++g_sequence;
		frame.stage = 5;
		frame.packet = packet;
		frame.shader = ps;
		frame.res[kColor].t = scene;
		frame.res[kColor].handle = scene_at;
		frame.res[kOutput].t = g_dev.hlx[kOutput];
		frame.res[kOutput].handle = 0;
		SetField<uint32_t>(frame, 0x700, g_dev.region[kOutput].w);
		SetField<uint32_t>(frame, 0x704, g_dev.region[kOutput].h);
		SetField<float>(frame, 0x72c, 1.0f); // scene has already passed through exposure/post-processing
		if (CompositeKeepsTaa() || g_composite_kept_taa.load(std::memory_order_relaxed)) { // the title's TAA resolved the jitter already
			SetField<float>(frame, 0x6e8, 0.0f);
			SetField<float>(frame, 0x6ec, 0.0f);
		}
		const double now = MonoSec(), elapsed = g_composite_time == 0 ? 0 : now - g_composite_time;
		SetField<float>(frame, 0x710, elapsed > 0.001 && elapsed < 0.1 ? static_cast<float>(elapsed * 1000) : 16.6667f);
		static Temporal::History history; // under g_mutex
		const Temporal::History next {frame.source_id, frame.generation, width, height, now};
		const bool reset = StrictTemporal() ? history.Reset(next, frame.Field<uint8_t>(0x718) != 0) : elapsed == 0 || elapsed > 0.1;
		SetField<uint8_t>(frame, 0x718, reset ? 1 : 0);
		if (StrictTemporal() && CompositeLdr()) {
			// Apply live projection camera planes when extracted from the TAA constant block; otherwise match the
			// helper's reversed-infinite defaults instead of the generic title profile's forward-Z placeholders.
			SetField<float>(frame, 0x714, 1.0f);
			const uint32_t flags = g_layout_flags.load(std::memory_order_acquire);
			if (frame.live_camera) {
				float cam_near = frame.Field<float>(0x71c);
				float cam_far  = frame.Field<float>(0x720);
				float cam_fov  = frame.Field<float>(0x724);
				Temporal::ApplyCameraPlanes(frame.camera, flags, &cam_near, &cam_far, &cam_fov);
				SetField<float>(frame, 0x71c, cam_near);
				SetField<float>(frame, 0x720, cam_far);
				SetField<float>(frame, 0x724, cam_fov);
			} else if ((flags & 0x18u) == 0x18u) {
				SetField<float>(frame, 0x71c, 1e30f);
				SetField<float>(frame, 0x720, 0.1f);
			}
		}
		// Build privately. The worker must not see PREP or an inflight entry
		// until the entire composite has passed validation.
		const bool adopt = g_early_fg_set >= 0 && g_early_fg_id == taa_id;
		if (adopt) {
			std::lock_guard f(g_fg.mutex);
			if (g_fg.set[g_early_fg_set].load() != 1 || g_fg.frame[g_early_fg_set].seq != taa_id) return false;
			frame.fg_set = g_early_fg_set;
		}
		frame_id = frame.id;
		Boundary job;
		const bool built = TakeBoundaryLocked(snapshot, false, &job);
		if (!built || !HlxLifetime::HelperJob(frame_id, job.id, job.gate, job.gate_ref, frame.gated, job.success_flag) ||
		    !arm.Matches(AdmissionLocked(), taa_id, frame.generation, g_render_generation.load()) ||
		    !CompositeRouteWanted() || (P.taa_composite_hash_hdr && g_layout_hdr.load() != g_composite_seen.load()) ||
		    !(job.use = g_import_uses.Reserve(frame_id, false, frame.fg_set, MonoSec()))) {
			if (!adopt && frame.fg_set >= 0) FgComplete(frame.fg_set, false); // never emitted
			g_dev.cleared_dims = {}; // discarded mask clears must run again
			g_hlx_reset.store(true);
			return false;
		}
		*out = std::move(job);
		pending.id = 0;
		g_arm = {};
		g_composite_taa.reset();
		g_composite_time = now;
		history = next;
		// Adopt early fg_guides.s set (already emitted at TAA time while depth/motion were hot in L2).
		if (adopt) {
			const int fk   = g_early_fg_set;
			g_early_fg_set = -1;
			g_early_fg_id  = 0;
			frame.fg_set   = fk;
			{
				std::lock_guard fgl(g_fg.mutex);
				auto& ff    = g_fg.frame[fk];
				ff.seq      = frame.id;
				ff.output_w = frame.Field<uint32_t>(0x700);
				ff.output_h = frame.Field<uint32_t>(0x704);
				ff.frame_ms = frame.Field<float>(0x710);
				ff.reset    = frame.Field<uint8_t>(0x718) != 0;
				if (CompositeKeepsTaa()) {
					ff.jitter[0] = 0.0f;
					ff.jitter[1] = 0.0f;
				}
			}
		}
		g_fg_translated.store(frame.fg_set >= 0 ? frame_id : 0, std::memory_order_release);
	}
	const float output_dimensions[4] = {static_cast<float>(g_dev.region[kOutput].w), static_cast<float>(g_dev.region[kOutput].h),
	                                    1.0f / g_dev.region[kOutput].w, 1.0f / g_dev.region[kOutput].h};
	uint32_t bits[4];
	std::memcpy(bits, output_dimensions, sizeof(bits));
	if (P.taa_composite_table) {
		// A private copy of the table (HLX's output as its scene) pointing at a private copy of the constants (the
		// source size = HLX's output size; the output's inverse size, the dither and the rest stay the title's).
		const uint64_t slot_off = kCompositeWideTables + (frame_id % kSlots) * kCompositeWideBytes;
		static_assert(kCompositeWideTables + kSlots * kCompositeWideBytes <= kControlSize);
		auto*          tcopy    = reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + slot_off);
		auto*          ccopy    = reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + slot_off + 64u);
		const uint64_t cva      = g_dev.control.va + slot_off + 64u;
		for (unsigned i = 0; i < P.taa_composite_consts_bytes / 4u; ++i) ccopy[i] = globals[i];
		ccopy[0] = bits[0];
		ccopy[1] = bits[1];
		for (unsigned i = 0; i < P.taa_composite_table_bytes / 4u; ++i) tcopy[i] = table_words[i];
		for (unsigned i = 0; i < 8; ++i) tcopy[P.taa_composite_scene_off / 4u + i] = g_dev.hlx[kOutput].fields[i];
		tcopy[P.taa_composite_consts_ptr / 4u]      = static_cast<uint32_t>(cva);
		tcopy[P.taa_composite_consts_ptr / 4u + 1u] = static_cast<uint32_t>(cva >> 32u);
		*replacement_ud = g_dev.control.va + slot_off;
	} else {
		// Clone this verified composite's globals. Its cubic source dimensions become
		// 4K, so its normalized scene lookup is 1:1; UI and mirror/crop constants stay.
		const uint64_t table = kCompositeTables + (frame_id % kSlots) * 128u;
		static_assert(kCompositeTables + kSlots * 128u <= kControlSize);
		auto* copy = reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + table);
		const uint64_t global_address = g_dev.control.va + table + 32u;
		copy[0] = static_cast<uint32_t>(global_address);
		copy[1] = static_cast<uint32_t>(global_address >> 32u);
		copy[2] = static_cast<uint32_t>(pointers[1]);
		copy[3] = static_cast<uint32_t>(pointers[1] >> 32u);
		for (unsigned i = 0; i < 24; ++i) copy[8 + i] = globals[i];
		for (unsigned i = 0; i < 4; ++i) copy[8 + i] = bits[i];
		for (unsigned i = 0; i < 8; ++i) copy[8 + 16 + i] = g_dev.hlx[kOutput].fields[i];
		*replacement_ud = g_dev.control.va + table;
	}
	// This composite's explicit U transform cancels the vertex shader's X
	// reversal. Its displayed scene and guides use the native render orientation.
	// (A display-referred scene, GTA VI's, is already encoded: the HUD-less copy takes it as it is.)
	if (!CompositeHdr() && snapshot->fg_set >= 0) {
		std::vector<uint32_t> hud;
		if (EmitHudless(g_dev.hlx[kOutput], frame_id, hud, false, CompositeLdr(), true)) {
			// Failed Done: neither read stale output nor publish a HUD/guide pair.
			AppendOnSuccess(out->after, out->success_flag, hud);
		}
	}
	g_inflight.emplace(frame_id, snapshot);
	StartWorker();
	if (!snapshot->capture && HlxPrerecordWanted()) {
		std::lock_guard wg(g_work_mutex);
		g_work.push_back({frame_id, true, true});
		g_work_cv.notify_one();
	}
	lock.unlock();
	ProbeRoute(LiveGuard::Route::Hlx, width, height);
	static std::atomic<unsigned> logged {0};
	const unsigned seen = logged.fetch_add(1);
	if (seen == 0) {
		LogJson("{\"event\":\"hlx_startup\",\"phase\":\"first_composite\",\"invocation\":%llu}",
		        static_cast<unsigned long long>(frame_id));
	}
	if (seen < 3 || frame_id % 600 == 0) {
		LogJson("{\"event\":\"hlx_composite\",\"invocation\":%llu,\"render\":[%u,%u],\"output\":[%u,%u],\"scene_va\":\"0x%llx\",\"sampled_va\":\"0x%llx\",\"user_data\":%u}",
		        static_cast<unsigned long long>(frame_id), width, height, g_dev.region[kOutput].w, g_dev.region[kOutput].h,
		        static_cast<unsigned long long>(scene.Base40()), static_cast<unsigned long long>(g_dev.hlx[kOutput].Base40()), cu);
	}
	return true;
}
uint32_t CompositeUserData() {
	return Prof().taa_composite_table ? Prof().taa_composite_ud : 0u;
}
bool CompositeDrawCount(uint32_t count) {
	const auto& c = Prof().taa_composite_counts;
	return std::find(c.begin(), c.end(), count) != c.end();
}

FrameGenMode FrameGen() {
	return static_cast<FrameGenMode>(g_framegen.load());
}
bool FgRequiresHudless() { return FgStrictHudless(); }
bool FgHasHudless() {
	return Prof().taa_hl_hash != 0;
}
uint32_t FgDepthFlags() {
	// PSSR guides come only from packets with the reverse-depth flag and a matched finite projection (live_camera).
	if (PssrFrameGen()) return 1u;
	const TitleProfile& P = Prof();
	if (P.taa && P.taa_depth_linear) return 3u; // converted to reversed Z, infinite far (copy1_rz.s, fg_guides.s)
	if (uint32_t f = 0; CalibratedHlxFlags(&f)) {
		return ((f & 0x8u) != 0 ? 1u : 0u) | ((f & 0x10u) != 0 ? 2u : 0u);
	}
	if (P.taa && P.taa_hlx_flags != 0) { // FSR upscale flags: 0x8 depth inverted, 0x10 depth infinite
		return ((P.taa_hlx_flags & 0x8u) != 0 ? 1u : 0u) | ((P.taa_hlx_flags & 0x10u) != 0 ? 2u : 0u);
	}
	return 1u; // Yotei's FSR3 context flags 0x49: inverted, finite (YOTEI_FSR3_HOST_INTERFACE_FINDINGS.md)
}
static std::mutex g_fg_mode_mutex;
void SetFrameGen(FrameGenMode m) {
	if (!TitleSupported()) { // (no profile: only frame generation from the picture alone, FrameGenAnyTitle)
		if (m == FrameGenMode::Off || FrameGenAnyTitle(m)) g_framegen.store(static_cast<int>(m));
		return;
	}
	if (m != FrameGenMode::Off && !FrameGenOutputSupported()) return;
	if (GtaFgQuality() && m != FrameGenMode::Off && !IsMako(m) && !IsLsfg(m)) m = FrameGenMode::Fsr3;
	else if (Prof().taa_dynamic_framegen_only && m == FrameGenMode::Fsr3) m = FrameGenMode::Fsr3Dynamic;
	if (PssrRouteFg(m)) g_pssr_fg_backend.store(static_cast<int>(m), std::memory_order_relaxed);
	g_auto_framegen.store(0); // (the menu's choice replaces a pending automatic start)
	const MemState ms = m == FrameGenMode::Off ? MemState {} : ReadMemState(true);
	std::lock_guard lock(g_fg_mode_mutex);
	g_fg_changes.fetch_add(1);
	if (m != FrameGenMode::Off) g_fg_presenter_failed = false;
	// Live FG: real MemAvailable / GTT start guard with this quality's measured-model need.
	const bool     pssr_mem = GtaFgQuality() && m != FrameGenMode::Off &&
	                          !FgLiveStartSafe(ms, FgGpuMiB());
	const long     start_floor = (GtaFgQuality() && !IsGtaLiveMemoryGuard()) ? 80 : kFgResumeMiB;
	const bool     memory = (ms.headroom >= 0 && ms.headroom < start_floor) || pssr_mem;
	const bool     paused = m != FrameGenMode::Off && memory;
	g_fg_paused           = paused;
	g_framegen            = static_cast<int>(m);
	if (paused) {
		char why[256];
		if (pssr_mem) {
			std::snprintf(why, sizeof(why), "Frame generation waits for memory/GTT headroom: %ld MiB avail, %ld/%ld MiB GTT.",
			              ms.available, ms.gpu, ms.gpu_limit);
		} else {
			std::snprintf(why, sizeof(why), "Frame generation waits for memory: %ld MB free or swappable, %ld MB needed.", ms.headroom, kFgResumeMiB);
		}
		SetFgStatus(why);
	} else {
		SetFgStatus("");
	}
	LogJson("{\"event\":\"framegen\",\"mode\":\"%s\",\"paused\":%d,\"available_mib\":%ld,\"swappable_mib\":%ld,\"stall\":%.1f,\"gpu_mib\":%ld,"
	        "\"gpu_limit_mib\":%ld}",
	        FrameGenName(m), paused ? 1 : 0, ms.available, ms.swappable, ms.stall, ms.gpu, ms.gpu_limit);
}
uint32_t FgPresenterWorkingHeight() {
	return FgWorkingHeight();
}
void FgNoteExternalPresenter(uint32_t display_w, uint32_t display_h, uint64_t bytes) {
	if (!LiveFrameGenOptIn()) return;
	const bool guides = FgGuidesWanted();
	const uint32_t expected = guides ? g_fg.lines.load(std::memory_order_acquire) : FgLiveLines();
	const bool fits = expected != 0 && display_w == display_h * 16u / 9u &&
	                  (display_h == expected || (!VerifiedGtaGuideTitle() && display_h >= 720u && display_h <= expected));
	if (!fits) return;
	const uint32_t report = expected;
	if (g_fg_live_lines.load(std::memory_order_acquire) == report) return;
	g_fg_presenter_bytes.store(bytes, std::memory_order_relaxed);
	g_fg_live_lines.store(report, std::memory_order_release);
	LogJson("{\"event\":\"framegen_quality\",\"side\":\"presenter_external\",\"display\":[%u,%u],\"lines\":%u,\"bytes\":%llu}",
	        display_w, display_h, report, static_cast<unsigned long long>(bytes));
}
void FgNotePresenterMemory(uint32_t display_w, uint32_t display_h, uint64_t bytes) {
	if (!LiveFrameGenOptIn()) return;
	const uint32_t expected = g_fg.lines.load(std::memory_order_acquire);
	const bool fits = expected != 0 && display_w == display_h * 16u / 9u &&
	                  (display_h == expected || (!VerifiedGtaGuideTitle() && display_h >= 720u && display_h <= expected));
	if (!fits) return;
	g_fg_presenter_bytes.store(bytes, std::memory_order_relaxed);
	g_fg_live_lines.store(expected, std::memory_order_release);
	const auto ms = ReadMemState(true);
	LogJson("{\"event\":\"framegen_quality\",\"side\":\"presenter\",\"display\":[%u,%u],\"bytes\":%llu,\"native_lines\":%u,"
	        "\"avail_mib\":%ld,\"gtt_mib\":%ld}",
	        display_w, display_h, static_cast<unsigned long long>(bytes), expected, ms.available, ms.gpu);
}
uint32_t FgLiveOutputHeight() {
	return LiveFrameGenOptIn() ? FgOutputExtent().second : 0u;
}
bool FrameGenOutputSupported() {
	return !GtaFgQuality() || FgQuality::Full(FgOutputExtent().second) != 0;
}
bool LiveFrameGenSession() {
	return LiveFrameGenOptIn() && TitleSupported();
}
void FgPresenterInUse(bool busy) {
	if (!LiveFrameGenOptIn()) return;
	if (!busy) {
		g_fg_live_lines.store(0, std::memory_order_release);
		g_fg_presenter_bytes.store(0, std::memory_order_relaxed);
	}
	g_fg_presenter_busy.store(busy, std::memory_order_release);
}
void FgPresenterFailed() {
	if (!GtaFgQuality() || !FgWanted()) return;
	g_fg_presenter_failed = true;
	SetFrameGen(FrameGenMode::Off);
	SetFgStatus("Frame generation stopped. Could not generate at the requested quality.");
}
bool FgPresenterCanStart() {
	if (!GtaFgQuality()) return true;
	if (!FgWanted()) return false;
	const bool guides = FgGuidesWanted();
	if (guides && g_fg.state.load(std::memory_order_acquire) != 2) return false;
	const auto ms = ReadMemState(true);
	long need = guides ? g_fg_presenter_need.load() : FgGpuMiB();
	if (need < 0) need = FgGpuMiB();
	if (FgLiveStartSafe(ms, need)) return true;
	if (IsGtaLiveMemoryGuard() || g_fg_switch_pending.load(std::memory_order_acquire)) {
		FgPresenterFailed();
		SetFgStatus("Frame generation stopped. Insufficient memory or GTT headroom for the presenter.");
	}
	return false;
}
bool FgBusy() {
	const int st = g_fg.state.load(std::memory_order_acquire);
	return st == -2 || st == 1 || st == 3 || st == 4 || (LiveFrameGenOptIn() && (st == 2 || g_fg_presenter_busy.load(std::memory_order_acquire)));
}
namespace {
// The only writer of the live FG height. Refused unless FG is off and fully released: a buffer sized for one height is
// never reused or interpolated at another (FgRetireOnFlip's cancel path reuses an allocation only at its own height).
bool SetFgLines(uint32_t lines) {
	if (!LiveFrameGenOptIn() || !FgQuality::Valid(FgOutputExtent().second, lines)) return false;
	if (FrameGen() != FrameGenMode::Off || FgBusy()) return false;
	if (lines == FgLiveLines()) return true;
	g_fg_lines.store(lines, std::memory_order_release);
	LogJson("{\"event\":\"framegen_quality\",\"side\":\"select\",\"lines\":%u,\"output_h\":%u}", lines, FgOutputExtent().second);
	return true;
}
// ---- Live FG quality on the TAA live route (the mode-5 route changes it inside PssrLive::Transaction) ----
// A height change while FG runs: FgQuality::Switch drains FG, starts it at the new height behind the real-memory guard,
// and commits only when real/generated pairs come from an interpolator of exactly that height; anything else restores
// the previous height. Stepped at every GPU-reached flip (FgRetireOnFlip), on the tracker thread.
FgQuality::Switch    g_fg_switch;                  // (g_fg_switch_mutex)
PssrLive::FgBackend  g_fg_switch_committed_backend = PssrLive::FgBackend::Fsr3;
PssrLive::FgBackend  g_fg_switch_target_backend    = PssrLive::FgBackend::Fsr3;
std::atomic<bool>    g_fg_switch_mem_blocked {false};
std::atomic<bool>    g_fg_switch_refused {false};
std::string          g_fg_switch_note;             // (g_fg_switch_mutex) the last switch's outcome, for the menu
void FgQualityTick() {
	if (!g_fg_switch_pending.load(std::memory_order_acquire) || Loader::GtaPssr::Live()) return;
	std::lock_guard lock(g_fg_switch_mutex);
	auto&           sw = g_fg_switch;
	const auto      active_backend = sw.rollback ? g_fg_switch_committed_backend : g_fg_switch_target_backend;
	FgQuality::SwitchInput in;
	in.now         = MonoSec();
	in.fg_idle     = !FgBusy();
	in.fg_on       = FrameGen() != FrameGenMode::Off;
	in.fg_failed   = g_fg.state.load(std::memory_order_acquire) == -1 || g_fg_presenter_failed.load() || g_fg_switch_refused.load(std::memory_order_acquire);
	in.mem_blocked = g_fg_switch_mem_blocked.load(std::memory_order_acquire);
	in.live_lines  = g_fg_live_lines.load(std::memory_order_acquire);
	in.pairs       = g_fg_pairs.load();
	// MAKO Dynamic only generates frames when the title misses display refreshes (e.g. <60 FPS); if the title is
	// currently running at full refresh rate in a pause menu, commit once the generator has stayed healthy for 2 s.
	if (sw.phase == FgQuality::Switch::Phase::Verify && active_backend == PssrLive::FgBackend::MakoDynamic &&
	    in.fg_on && !in.fg_failed && !in.mem_blocked && sw.deadline > 0 && in.now >= sw.deadline - 10.0) {
		in.live_lines = sw.target;
		in.pairs      = sw.pairs_at + 3;
	}
	const auto a   = sw.Step(in);
	if (a == FgQuality::SwitchAction::None) return;
	std::fprintf(stderr, "[live FG] quality switch action=%d backend=%s target=%u committed=%u fg_live=%u pairs=%llu rollback=%d reason=%s\n",
	             static_cast<int>(a), PssrLive::FgBackendKey(active_backend), sw.target, sw.committed, in.live_lines,
	             static_cast<unsigned long long>(in.pairs), sw.rollback ? 1 : 0, sw.reason);
	switch (a) {
		case FgQuality::SwitchAction::StopFg:
			SetFrameGen(FrameGenMode::Off);
			break;
		case FgQuality::SwitchAction::StartFg: {
			g_fg_switch_mem_blocked.store(false, std::memory_order_release);
			if (!SetFgLines(sw.target)) {
				g_fg_switch_refused.store(true, std::memory_order_release);
				break;
			}
			g_fg_switch_refused.store(false, std::memory_order_release);
			const auto ms   = ReadMemState(true);
			const long need = FgNeedMiBFor(sw.target, FgRenderExtent(), false,
			                               active_backend == PssrLive::FgBackend::MakoProgram);
			if (!FgLiveStartSafe(ms, need)) {
				std::fprintf(stderr, "[live FG] %s %up blocked by memory guard avail=%ld headroom=%ld gtt=%ld/%ld need=%ld psi=%.2f\n",
				             PssrLive::FgBackendKey(active_backend), sw.target, ms.available, ms.headroom, ms.gpu, ms.gpu_limit, need, ms.stall);
				g_fg_switch_mem_blocked.store(true, std::memory_order_release);
				break;
			}
			int failed = -1;
			g_fg.state.compare_exchange_strong(failed, 0, std::memory_order_acq_rel);
			const auto mode = ApplyPssrFgBackend(active_backend);
			SetFrameGen(mode);
			break;
		}
		case FgQuality::SwitchAction::Commit:
			if (!sw.rollback) g_fg_switch_committed_backend = g_fg_switch_target_backend;
			g_fg_switch_note = sw.rollback ? std::string(sw.reason) + (sw.committed ? " Restored the previous FG setting." : " Frame generation left off.")
			                               : std::string();
			g_fg_switch_pending.store(false, std::memory_order_release);
			break;
		case FgQuality::SwitchAction::Rollback: break; // (drains the failed start, then restarts the committed backend/height)
		case FgQuality::SwitchAction::Failed:
			// Neither choice could be proven: frame generation stays off and says why. Nothing else is substituted.
			SetFrameGen(FrameGenMode::Off);
			g_fg_switch_note = std::string("Frame generation off: ") + sw.reason;
			sw = {};
			g_fg_switch_pending.store(false, std::memory_order_release);
			break;
		case FgQuality::SwitchAction::None: break;
	}
}
} // namespace
// Live FG (menu): GTA VI, Ghost of Yotei, Marvel's Wolverine (both PSSR and FSR3/TAA routes).
// Available while nothing else is in flight; switching off drains and frees GPU/host memory immediately.
bool LiveFrameGenAvailable() {
	if (PssrVerify()) return false; // routed through a complete PssrLive transaction
	if (!LiveFrameGenOptIn() || !TitleSupported() || g_auto.load() || Calibrating()) return false;
	if (!PssrSession() && !RuntimeVerified()) return false;
	if (g_fg_switch_pending.load(std::memory_order_acquire) || g_fg.state.load() == -2 || !FgQuality::Full(FgOutputExtent().second)) return false;
	if (g_live_phase.load(std::memory_order_acquire) != LivePhase::Idle || LiveSwitchPending() >= 0 ||
	    GtaLiveRender::g.request_h.load(std::memory_order_acquire) != 0) return false;
	return FrameGen() != FrameGenMode::Off || // (switching off is always allowed while nothing else is in flight)
	       PssrSession() ||
	       (GetMode() == Mode::Hlx && CurrentSettings().upscaler != UpscalerKind::Game && g_hlx_healthy.load() &&
	        g_dev.state.load(std::memory_order_acquire) == 2 && !g_hlx_retire.load());
}
uint8_t FgLiveBackend() {
	if (!LiveFrameGenOptIn()) return static_cast<uint8_t>(CurrentPssrFgBackend());
	std::lock_guard lock(g_fg_switch_mutex);
	if (g_fg_switch.Pending()) return static_cast<uint8_t>(g_fg_switch_committed_backend);
	return static_cast<uint8_t>(CurrentPssrFgBackend());
}
uint32_t FgLiveQualityLines() {
	if (!LiveFrameGenOptIn()) return 0;
	std::lock_guard lock(g_fg_switch_mutex);
	if (g_fg_switch.Pending()) return g_fg_switch.committed;
	return FrameGen() == FrameGenMode::Off ? 0u : FgLiveLines();
}
bool RequestLiveFrameGen(FrameGenMode m) {
	if (m == FrameGenMode::Off) return RequestLiveFrameGenChoice(false, static_cast<uint8_t>(PssrLive::FgBackend::Fsr3), 0u);
	return RequestLiveFrameGenChoice(true, static_cast<uint8_t>(CurrentPssrFgBackend()), FgLiveLines());
}
bool RequestLiveFrameGenLines(uint32_t lines) {
	if (lines == 0) return RequestLiveFrameGenChoice(false, static_cast<uint8_t>(PssrLive::FgBackend::Fsr3), 0u);
	return RequestLiveFrameGenChoice(true, static_cast<uint8_t>(CurrentPssrFgBackend()), lines);
}
bool RequestLiveFrameGenChoice(bool fg_on, uint8_t backend_u8, uint32_t lines) {
	if (!LiveFrameGenOptIn() || Loader::GtaPssr::Live()) return false; // (the mode-5 route: PssrLive::Request)
	std::lock_guard lock(g_fg_switch_mutex);
	if (g_fg_switch.Pending()) return false;
	const uint32_t out_h = FgOutputExtent().second;
	const bool     on    = FrameGen() != FrameGenMode::Off;
	if (!fg_on || lines == 0) {
		if (on && !LiveFrameGenAvailable()) return false;
		if (on) SetFrameGen(FrameGenMode::Off);
		g_fg_switch.committed = 0;
		g_fg_switch_note.clear();
		return true;
	}
	if (backend_u8 >= static_cast<uint8_t>(PssrLive::FgBackend::Count)) return false;
	const auto backend = static_cast<PssrLive::FgBackend>(backend_u8);
	if (backend == PssrLive::FgBackend::Lsfg && Libs::Graphics::MakoFrameGen::LsfgMissing()[0] != '\0') {
		g_fg_switch_note = "LSFG requires libkyty-lsfg.so and Lossless.dll.";
		return false;
	}
	if (!FgQuality::Valid(out_h, lines)) return false;
	const auto cur_backend = CurrentPssrFgBackend();
	if (on && lines == FgLiveLines() && backend == cur_backend) return true; // idempotent
	if (!LiveFrameGenAvailable()) return false;
	const auto ms = ReadMemState(true);
	// Early refusal may credit the current allocation. StartFg always checks again after actual retirement.
	const long need = FgNeedMiBFor(lines, FgRenderExtent(), false, backend == PssrLive::FgBackend::MakoProgram);
	const long held = on && g_fg.state.load(std::memory_order_acquire) == 2
	                      ? static_cast<long>((g_fg_native_bytes.load() + g_fg_presenter_bytes.load(std::memory_order_relaxed)) >> 20u) : 0L;
	if (!FgLiveStartSafe(ms, need, held)) {
		char why[192];
		std::snprintf(why, sizeof(why), "%s (%up) does not fit: %ld MiB available, %ld/%ld MiB GTT, %ld MiB needed. Unchanged.",
		              PssrLive::FgBackendName(backend), lines, ms.available, ms.gpu, ms.gpu_limit, need);
		g_fg_switch_note = why;
		return false;
	}
	g_fg_switch.committed          = on ? FgLiveLines() : 0u;
	g_fg_switch_committed_backend  = cur_backend;
	g_fg_switch_target_backend     = backend;
	const bool force_same_lines    = on && lines == g_fg_switch.committed && backend != cur_backend;
	if (!g_fg_switch.Request(out_h, lines, force_same_lines)) return false;
	g_fg_switch_mem_blocked.store(false, std::memory_order_release);
	g_fg_switch_refused.store(false, std::memory_order_release);
	g_fg_switch_note.clear();
	g_fg_switch_pending.store(true, std::memory_order_release);
	LogJson("{\"event\":\"framegen_quality\",\"side\":\"switch\",\"backend\":\"%s\",\"from\":%u,\"to\":%u,\"need_mib\":%ld,\"held_mib\":%ld}",
	        PssrLive::FgBackendKey(backend), g_fg_switch.committed, lines, need, held);
	return true;
}
std::string LiveFrameGenStatus() {
	if (!LiveFrameGenOptIn()) return {};
	const int st = g_fg.state.load(std::memory_order_acquire);
	const bool on = FrameGen() != FrameGenMode::Off;
	const auto out = FgOutputExtent();
	const auto describe = [&](const char* what, uint32_t lines) {
		char buf[160];
		std::snprintf(buf, sizeof(buf), "%s %u x %u%s.", what, FgQuality::Width(out.first, out.second, lines), lines,
		              lines == out.second ? " (full output)" : "");
		return std::string(buf);
	};
	{
		std::lock_guard lock(g_fg_switch_mutex);
		if (g_fg_switch.Pending() && !g_fg_switch.target) return "Frame generation failed. Returning to Off.";
		if (g_fg_switch.Pending()) return describe(g_fg_switch.rollback ? "Frame generation: restoring" : "Frame generation: changing to",
		                                           g_fg_switch.target);
		if (!g_fg_switch_note.empty()) return g_fg_switch_note;
	}
	if (on && st == -1) return "Frame generation could not allocate its guide buffers. Select On to retry.";
	if (st == -2) return "FG memory release failed; restart required.";
	if (on && (st == 0 || st == 1 || st == 3 || st == 4)) return describe("Frame generation: starting at", FgLiveLines());
	if (on && st == 2) return describe(g_fg_live_lines.load() == FgLiveLines() ? "Frame generation interpolates at" :
	                                  "Waiting for HUD-less frames at", FgLiveLines());
	if (!on && (st == 3 || st == 4)) return "Frame generation off: draining and releasing GPU memory.";
	if (!on && st == 2) return "Frame generation off.";
	return {};
}
namespace {
void FgMemoryTickRun(int generation, int& high, int& stalled, FrameGenGuard::Wait& last_wait) {
	const MemState ms = ReadMemState(true);
	std::lock_guard lock(g_fg_mode_mutex);
	if ((ms.headroom < 0 && !GtaFgQuality()) || generation != g_fg_changes.load() || FrameGen() == FrameGenMode::Off) return;
	// While HLX starts or changes network (a new helper), frame generation steps aside: its GPU buffers go to the
	// helper, and it comes back once the helper runs and there is room (the user accepts a pause on a switch).
	const bool hlx_starting = GetMode() == Mode::Hlx && g_hlx_healthy.load() && (g_dev.state.load() != 2 || g_hlx_retire.load() ||
	                                                                               g_hlx_backend.load() < 0);
	if (hlx_starting) g_fg_paused = true;
	const bool managed = GtaFgQuality();
	if (!g_fg_paused.load()) {
		// (Running, its own GPU buffers are already in the total.)
		const double stall_lim = managed && IsGtaLiveMemoryGuard() ? PssrLive::kFgPauseMaxPsi : kFgStallPause;
		stalled           = ms.stall > stall_lim ? stalled + 1 : 0;
		const bool unsafe = managed && ((IsGtaLiveMemoryGuard() && !(ms.stall >= 0)) || !FgLiveKeepSafe(ms));
		const bool memory = ms.headroom < kFgPauseMiB || unsafe || stalled >= kFgStallChecks;
		if (memory) { // at once: its buffers stand between a load spike and the OOM killer
			high = 0;
			g_fg_paused = true;
			char why[256];
			if (unsafe) {
				std::snprintf(why, sizeof(why), "Frame generation paused for safety: %ld MiB avail, %ld/%ld MiB GTT. It resumes automatically.",
				              ms.available, ms.gpu, ms.gpu_limit);
			} else if (stalled >= kFgStallChecks) {
				std::snprintf(why, sizeof(why), "Frame generation paused: the system is short of memory (%.0f%% of the time waiting). It resumes by itself.",
				              ms.stall);
			} else {
				std::snprintf(why, sizeof(why), "Frame generation paused: %ld MB free or swappable (it resumes by itself above %ld MB).", ms.headroom,
				              kFgResumeMiB);
			}
			SetFgStatus(why);
			LogJson("{\"event\":\"framegen\",\"paused\":1,\"available_mib\":%ld,\"swappable_mib\":%ld,\"stall\":%.1f,\"gtt_mib\":%ld}", ms.available,
			        ms.swappable, ms.stall, ms.gpu);
		}
	} else {
		// A pause frees the presenter's part; the native guide buffer stays allocated (already in MemAvailable and GTT),
		// so only the presenter's part is still to come.
		const bool native_held   = g_fg.state.load(std::memory_order_acquire) == 2;
		const long resume_need   = managed ? (native_held ? g_fg_presenter_need.load() : FgGpuMiB()) : 0;
		const bool wait_for_memory = managed && !FgLiveStartSafe(ms, resume_need);
		const long eff_headroom  = wait_for_memory ? 0 : ms.headroom;
		const long resume_floor  = (managed && !IsGtaLiveMemoryGuard()) ? 80 : kFgResumeMiB;
		const double stall_floor = (managed && !IsGtaLiveMemoryGuard()) ? 5.0 : kFgStallResume;
		const auto wait = FrameGenGuard::ResumeWait(hlx_starting, eff_headroom, ms.stall,
		                                               resume_floor, stall_floor, kFgResumeChecks, high);
		if (wait == FrameGenGuard::Wait::None) {
			high = 0;
			g_fg_paused = false;
			SetFgStatus("");
			LogJson("{\"event\":\"framegen\",\"paused\":0,\"available_mib\":%ld,\"swappable_mib\":%ld,\"stall\":%.1f,\"gtt_mib\":%ld}",
			        ms.available, ms.swappable, ms.stall, ms.gpu);
		} else {
			char why[256];
			const char* code = "stabilizing";
			switch (wait) {
				case FrameGenGuard::Wait::Upscaler:
					code = "hlx_starting";
					std::snprintf(why, sizeof(why), "Frame generation waits for the upscaler's first completed frame.");
					break;
				case FrameGenGuard::Wait::Memory:
					code = "memory";
					if (wait_for_memory)
						std::snprintf(why, sizeof(why), "FG waiting for headroom. Available %ld MiB, GTT %ld/%ld MiB, need %ld MiB.",
						              ms.available, ms.gpu, ms.gpu_limit, resume_need);
					else
						std::snprintf(why, sizeof(why), "Frame generation waits for memory: %ld MB free or swappable, %ld MB needed.", ms.headroom, kFgResumeMiB);
					break;
				case FrameGenGuard::Wait::Pressure:
					code = "memory_pressure";
					std::snprintf(why, sizeof(why), "Frame generation waits for memory pressure to settle (%.1f%% waiting). It resumes automatically.", ms.stall);
					break;
				default:
					std::snprintf(why, sizeof(why), "Frame generation resumes after memory has stayed available for five seconds.");
					break;
			}
			SetFgStatus(why);
			if (wait != last_wait) {
				LogJson("{\"event\":\"framegen\",\"paused\":1,\"why\":\"%s\",\"available_mib\":%ld,\"swappable_mib\":%ld,\"stall\":%.1f,\"gtt_mib\":%ld,\"gpu_limit_mib\":%ld,\"need_mib\":%ld}",
				        code, ms.available, ms.swappable, ms.stall, ms.gpu, ms.gpu_limit, FgGpuMiB());
			}
		}
		last_wait = wait;
	}
}
std::atomic<bool> g_fg_mem_tick_running {false};
} // namespace
bool FgMemoryTick() {
	// One sampler per uninterrupted FG session. The presenter can restart it
	// after a toggle. A sample from an older session cannot pause its successor.
	static const bool guard = [] {
		const char* v = std::getenv("KYTY_FRAMEGEN_MEMORY_GUARD");
		return v == nullptr || v[0] != '0';
	}();
	if ((guard || IsGtaLiveMemoryGuard()) && !g_fg_mem_tick_running.exchange(true, std::memory_order_acq_rel)) {
		std::thread([generation = g_fg_changes.load()] {
			int high = 0, stalled = 0;
			auto last_wait = FrameGenGuard::Wait::None;
			while (generation == g_fg_changes.load() && FrameGen() != FrameGenMode::Off) {
				FgMemoryTickRun(generation, high, stalled, last_wait);
				std::this_thread::sleep_for(std::chrono::milliseconds(250));
			}
			g_fg_mem_tick_running.store(false, std::memory_order_release);
		}).detach();
	}
	return FgWanted();
}
bool FrameGenActive() {
	return (TitleSupported() || FrameGenAnyTitle(FrameGen())) && FgWanted();
}
namespace {
std::mutex                         g_fg_opt_mutex;
std::map<std::string, std::string> g_fg_opts;
std::atomic<uint32_t>              g_fg_opt_rev {0};
} // namespace
void SetFgOption(const std::string& name, const std::string& value) {
	{
		std::lock_guard lock(g_fg_opt_mutex);
		g_fg_opts[name] = value;
	}
	g_fg_opt_rev.fetch_add(1, std::memory_order_acq_rel);
}
std::string FgOption(const char* name) {
	{
		std::lock_guard lock(g_fg_opt_mutex);
		if (const auto it = g_fg_opts.find(name); it != g_fg_opts.end()) return it->second;
	}
	const char* e = std::getenv(name);
	return e != nullptr ? e : "";
}
uint32_t FgOptionsRevision() {
	return g_fg_opt_rev.load(std::memory_order_acquire);
}
bool FgExternalHudless() {
	static std::atomic<uint32_t> rev {~0u};
	static std::atomic<bool>     on {true};
	const uint32_t               r = FgOptionsRevision();
	if (rev.load(std::memory_order_acquire) != r) {
		const std::string o = FgOption("KYTY_FRAMEGEN_LSFG_HUDLESS");
		on.store(o.empty() || o != "0", std::memory_order_relaxed);
		rev.store(r, std::memory_order_release);
	}
	return on.load(std::memory_order_relaxed);
}
std::string FrameGenStatus() {
	std::lock_guard lock(g_fg_status_mutex);
	return g_fg_status;
}
const char* FrameGenName(FrameGenMode m) {
	switch (m) {
		case FrameGenMode::Off: return "Off";
		case FrameGenMode::Fsr3: return "FSR 3 (2x)";
		case FrameGenMode::Fsr3Dynamic: return "FSR 3 (dynamic 60)";
		case FrameGenMode::Mako: return "MAKO FG (2x)";
		case FrameGenMode::MakoDynamic: return "MAKO FG (dynamic 60)";
		case FrameGenMode::Lsfg: return "LSFG (2x)";
		default: return "?";
	}
}
int FgBufferFd(uint64_t* size, uint64_t* generation) {
	std::lock_guard lock(g_fg.mutex);
	if (g_fg.state.load(std::memory_order_acquire) != 2 || g_fg.buf.fd < 0) return -1;
	*size = g_fg.buf.size;
	if (generation != nullptr) *generation = g_fg.generation;
	return ::fcntl(g_fg.buf.fd, F_DUPFD_CLOEXEC, 0);
}
int FgBufferFd(const FgFrame& frame, uint64_t* size) {
	std::lock_guard lock(g_fg.mutex);
	if (g_fg.state.load(std::memory_order_acquire) != 2 || frame.buffer_generation != g_fg.generation ||
	    frame.set < 0 || static_cast<unsigned>(frame.set) >= kFgSets ||
	    g_fg.set[frame.set].load(std::memory_order_acquire) != 3 || g_fg.frame[frame.set].seq != frame.seq) {
		return -1;
	}
	*size = g_fg.buf.size;
	return ::fcntl(g_fg.buf.fd, F_DUPFD_CLOEXEC, 0);
}
namespace {
std::atomic<uint64_t>                 g_last_boundary {0}; // the newest boundary the GPU has passed (tracker order)
std::array<std::atomic<uint64_t>, 16> g_flip_boundary {};  // by display buffer index
} // namespace
void FgNoteFlip(int index) {
	static const bool trace = YoteiRoundTripTrigger() || RenderBindingTraceEnabled() ||
	                          std::getenv("KYTY_GTA_LIVE_UPSCALER_TEST") != nullptr;
	if (trace || g_live_request.load(std::memory_order_relaxed) != kNoLiveRequest ||
	    (g_live_phase.load(std::memory_order_relaxed) == LivePhase::Failed && GetMode() == Mode::Hlx))
		g_live_probe_eop.fetch_add(1, std::memory_order_relaxed);
	g_flip_boundary[static_cast<unsigned>(index) & 15u].store(g_last_boundary.load(std::memory_order_acquire), std::memory_order_release);
	FgRetireOnFlip(); // (live FG only: a static check otherwise)
}
uint64_t FgFlipBoundary(int index) {
	return index >= 0 ? g_flip_boundary[static_cast<unsigned>(index) & 15u].load(std::memory_order_acquire) : 0;
}
namespace {
// Per display buffer, the boundaries of the last frames drawn into it (translation order, newest last).
struct FgDisplayRecord {
	uint64_t addr = 0;
	uint64_t ids[4] {};
	unsigned n = 0;
};
std::mutex                       g_fg_display_mutex;
std::array<FgDisplayRecord, 16> g_fg_display {};
void FgClearDisplayRecords() { // (the retired buffer's boundaries must never pair with a new one's flips)
	std::lock_guard lock(g_fg_display_mutex);
	g_fg_display = {};
}
// The title's video-out buffers (registration order; written before `addr` is published).
std::array<std::atomic<uint64_t>, 16> g_disp_addr {}, g_disp_size {};
std::atomic<uint32_t>                 g_disp_count {0};
std::atomic<uint64_t>                 g_disp_min {~0ull};
std::atomic<uint64_t>                 g_disp_max {0};
std::atomic<bool>                     g_disp_any {false};
struct FgPairing {
	uint64_t flips = 0, same = 0, earlier = 0, later = 0, no_image = 0, no_tag = 0, stale = 0;
} g_fg_pairing; // (g_fg_display_mutex)
void UpdateDispBounds(uint64_t addr, uint64_t size) {
	const uint64_t end = addr + size;
	uint64_t lo = g_disp_min.load(std::memory_order_relaxed);
	while (addr < lo && !g_disp_min.compare_exchange_weak(lo, addr, std::memory_order_release, std::memory_order_relaxed)) {}
	uint64_t hi = g_disp_max.load(std::memory_order_relaxed);
	while (end > hi && !g_disp_max.compare_exchange_weak(hi, end, std::memory_order_release, std::memory_order_relaxed)) {}
}
} // namespace
int RenderSizeRestart() {
    if(!Prof().taa_has_startup_presets) return 0;
    const bool hlx=CurrentSettings().upscaler!=UpscalerKind::Game;
    return Prof().taa_startup_presets && !hlx ? 1 : !Prof().taa_startup_presets && hlx ? 2 : 0;
}
void NoteTitleHdr(bool hdr) { g_title_hdr.store(hdr,std::memory_order_relaxed); }
void FgAddDisplayBuffer(uint64_t addr, uint64_t size) {
	if (addr == 0 || size == 0) {
		return;
	}
	for (unsigned i = 0; i < g_disp_addr.size(); i++) {
		if (g_disp_addr[i].load(std::memory_order_acquire) == addr) {
			g_disp_size[i].store(size, std::memory_order_release);
			UpdateDispBounds(addr, size);
			return;
		}
	}
	for (unsigned i = 0; i < g_disp_addr.size(); i++) {
		if (g_disp_addr[i].load(std::memory_order_acquire) == 0) {
			g_disp_size[i].store(size, std::memory_order_release);
			g_disp_addr[i].store(addr, std::memory_order_release);
			UpdateDispBounds(addr, size);
			uint32_t c = g_disp_count.load(std::memory_order_relaxed);
			while (i + 1u > c && !g_disp_count.compare_exchange_weak(c, i + 1u, std::memory_order_release, std::memory_order_relaxed)) {}
			g_disp_any.store(true, std::memory_order_release);
			return;
		}
	}
}
bool FgWatchDisplay() {
	return g_disp_any.load(std::memory_order_relaxed) && g_fg.state.load(std::memory_order_relaxed) == 2;
}
bool FgNoteDisplayWrite(uint64_t target) {
	if (target == 0 || g_fg.state.load(std::memory_order_relaxed) != 2) {
		return false;
	}
	// Fast reject 99% of render targets (GBuffers, shadows, post-process) without scanning the display table.
	if (target < g_disp_min.load(std::memory_order_acquire) || target >= g_disp_max.load(std::memory_order_acquire)) {
		return false;
	}
	const uint32_t count = g_disp_count.load(std::memory_order_acquire);
	uint64_t buffer = 0;
	for (unsigned i = 0; i < count && buffer == 0; i++) {
		const uint64_t a = g_disp_addr[i].load(std::memory_order_acquire);
		if (a != 0 && target >= a && target < a + g_disp_size[i].load(std::memory_order_acquire)) {
			buffer = a;
		}
	}
	if (buffer == 0) {
		return false;
	}
	const uint64_t id = g_fg_translated.load(std::memory_order_acquire);
	if (id == 0) {
		return true;
	}
	thread_local uint64_t tl_last_buf = 0, tl_last_id = 0;
	if (tl_last_buf == buffer && tl_last_id == id) {
		return true; // already recorded this frame's display buffer on this thread (skip mutex for subsequent UI draws)
	}
	std::lock_guard  lock(g_fg_display_mutex);
	FgDisplayRecord* r     = nullptr;
	FgDisplayRecord* empty = nullptr;
	for (auto& e: g_fg_display) {
		if (e.addr == buffer) {
			r = &e;
			break;
		}
		if (e.addr == 0 && empty == nullptr) {
			empty = &e;
		}
	}
	if (r == nullptr) {
		if (empty == nullptr) {
			return true;
		}
		r       = empty;
		r->addr = buffer;
	}
	tl_last_buf = buffer;
	tl_last_id  = id;
	if (r->n > 0 && r->ids[(r->n - 1) % 4] == id) {
		return true; // the same frame's further draws (its UI)
	}
	r->ids[r->n % 4] = id;
	r->n++;
	return true;
}
// ---- PSSR frame generation's HUD-less image: the display right after the title's scene blit ----
// GTA VI's PSSR route tone maps PSSR's output into a 4K 2_10_10_10 scene, blits it (with blue-noise dither) into the
// 8_8_8_8 display (kPssrSceneBlitHash) and only then blends its separate UI layer onto that display. A copy of the
// display between the two is the displayed image without UI, bit for bit (same dither), so FidelityFX finds the UI
// exactly where the real frame differs.
namespace {
std::mutex               g_pssr_hl_mutex;
std::map<uint64_t, bool> g_pssr_hl_shaders;
std::atomic<uint32_t>    g_pssr_hl_gen {1};
} // namespace
static bool PssrEdgeWanted() {
	static const bool enabled = [] {
		const char* v = std::getenv("KYTY_PSSR_EDGE_AA");
		return v && !std::strcmp(v, "1");
	}();
	return enabled && Loader::GtaPssr::Enabled() && !g_title_hdr.load(std::memory_order_relaxed);
}

bool PssrSceneBlit(uint64_t ps) {
	if (ps == 0 || (!PssrEdgeWanted() && !(PssrFrameGen() && FgHudlessWanted()) && !StageCaptureDir())) return false;
	thread_local FastShaderCache tl_cache;
	const uint32_t gen = g_pssr_hl_gen.load(std::memory_order_acquire);
	if (const int hit = tl_cache.Lookup(ps, gen); hit >= 0) return hit != 0;
	bool matched = false;
	{
		std::lock_guard lock(g_pssr_hl_mutex);
		auto            it = g_pssr_hl_shaders.find(ps);
		if (it == g_pssr_hl_shaders.end()) {
			const auto hash = CodeHash64(ps);
			if (hash == 0) return false;
			if (g_pssr_hl_shaders.size() > 4096) {
				g_pssr_hl_shaders.clear();
				g_pssr_hl_gen.fetch_add(1, std::memory_order_release);
			}
			it = g_pssr_hl_shaders.emplace(ps, hash == kPssrSceneBlitHash).first;
		}
		matched = it->second;
	}
	tl_cache.Store(ps, matched);
	return matched;
}
// 8331313a reads the 10-bit scene through the first T# at pixel UD2. Reuse
// that very table in the same IB, with the original metadata and lifetime.
// The shader encodes the validated SDR display layout, including its 40-bit VA.
void PssrEdgeAA(uint64_t table, uint64_t display, uint32_t w, uint32_t h, std::vector<uint32_t>& ib) {
	if (!PssrEdgeWanted() || !g_pssr.ready || w != 3840 || h != 2160 || !display || display >> 40 ||
	    table < 0x10000 || table > 0x7fffffffffe0ull) return;
	bool registered = false;
	for (unsigned i = 0, n = g_disp_count.load(std::memory_order_acquire); i < n; ++i) {
		if (g_disp_addr[i].load() == display && g_disp_size[i].load() >= 33423360) registered = true;
	}
	ShaderTextureResource t {};
	if (!registered || TryRead(table, t.fields, 32) != 32 || !Temporal::SingleView(t, w, h) ||
	    t.Width5() != w - 1 || t.Height5() != h - 1 || t.Base40() == display ||
	    static_cast<unsigned>(t.Format()) != 50 || static_cast<unsigned>(t.TileMode()) != 27 ||
	    t.DstSelXYZW() != 0xfac) return;
	Region args {};
	args.pitch = static_cast<uint32_t>(display >> 8);
	EmitDispatch(ib, kCodePssrEdge, table, args, w, h, false, 28);
	static std::atomic<bool> first {true};
	if (first.exchange(false)) std::fprintf(stderr, "[pssr] SDR edge AA enabled before HUD at %ux%u\n", w, h);
}
bool PssrStageBlitCapture(uint64_t table, uint64_t display, uint32_t w, uint32_t h, std::vector<uint32_t>& ib, uint64_t& reader) {
	reader = 0;
	if (!StageCaptureDir() || !g_stage_buf.cpu || !g_pssr.ready || w != 3840 || h != 2160 || !display || display >> 40 ||
	    table < 0x10000 || table > 0x7fffffffffe0ull) return false;
	uint64_t id = g_stage_pending_blit.load(std::memory_order_acquire);
	if (!id) return false;
	ShaderTextureResource tm {};
	if (TryRead(table, tm.fields, 32) != 32 || !Temporal::SingleView(tm, w, h) ||
	    tm.Width5() != w - 1 || tm.Height5() != h - 1 || tm.Base40() == display ||
	    static_cast<unsigned>(tm.Format()) != 50 || static_cast<unsigned>(tm.TileMode()) != 27 ||
	    tm.DstSelXYZW() != 0xfac) return false;
	if (!g_stage_pending_blit.compare_exchange_strong(id, 0, std::memory_order_acq_rel)) return false;
	ShaderTextureResource disp {};
	disp.fields[0] = static_cast<uint32_t>(display >> 8u);
	disp.fields[1] = static_cast<uint32_t>(display >> 40u) | (56u << 20u) | (((w - 1u) & 3u) << 30u);
	disp.fields[2] = ((w - 1u) >> 2u) | ((h - 1u) << 14u);
	disp.fields[3] = 4u | (5u << 3u) | (6u << 6u) | (7u << 9u) | (27u << 20u) | (9u << 28u);
	const ShaderTextureResource src[2] = {tm, disp};
	for (unsigned k = 0; k < 2; ++k) {
		const unsigned idx = 5 + k;
		const auto& reg = kStageRegions[idx];
		const uint64_t tab = kStageTables + idx * 64u;
		WriteTableAt(tab, src[k], reg, g_stage_buf.va + reg.offset);
		EmitDispatch(ib, kCodePack, tab, reg, reg.w, reg.h, false);
	}
	reader = id;
	return true;
}
void PssrStageBlitComplete(uint64_t id, bool reached) {
	if (reached && id) SaveStagePart(id, 5, 2);
}
// `display`: the scene blit's colour target, which the caller validated as 8_8_8_8 UNORM, standard component order,
// tile 27, no DCC, single view. Only a registered video-out buffer of the HUD-less source size qualifies.
bool FgPssrHudlessCopy(uint64_t display, uint32_t w, uint32_t h, std::vector<uint32_t>& ib, uint64_t& reader) {
	reader = 0;
	std::unique_lock lock(g_mutex, std::defer_lock);
	if (PssrVerify()) {
		lock.lock();
		if (!FgStrictHudless()) return false;
	}
	bool registered = false;
	for (unsigned i = 0, n = g_disp_count.load(std::memory_order_acquire); i < n && !registered; i++) {
		registered = g_disp_addr[i].load(std::memory_order_acquire) == display;
	}
	if (!PssrFrameGen() || !FgHudlessWanted()) return false;
	if (display == 0 || !registered || w != g_fg.hl_src_w || h != g_fg.hl_src_h) {
		static std::atomic<unsigned> told {0};
		if (told.fetch_add(1) < 3) {
			LogJson(R"({"event":"pssr_hudless_reject","display":"0x%llx","registered":%d,"size":[%u,%u],"source":[%u,%u]})",
			        (unsigned long long)display, registered ? 1 : 0, w, h, g_fg.hl_src_w, g_fg.hl_src_h);
		}
		return false;
	}
	ShaderTextureResource t {};
	t.fields[0] = static_cast<uint32_t>(display >> 8u);
	t.fields[1] = static_cast<uint32_t>(display >> 40u) | (56u << 20u) | (((w - 1u) & 3u) << 30u); // 8_8_8_8 UNORM
	t.fields[2] = ((w - 1u) >> 2u) | ((h - 1u) << 14u);
	t.fields[3] = 4u | (5u << 3u) | (6u << 6u) | (7u << 9u) | (27u << 20u) | (9u << 28u); // XYZW, tile 27, 2D
	const auto id = g_fg_translated.load(std::memory_order_acquire);
	if (!EmitHudless(t, id, ib, false, true)) return false;
	if (PssrVerify()) reader = id;
	return true;
}

void PssrHudlessComplete(uint64_t id, bool reached) {
	if (PssrSamples()) LogJson(R"({"event":"pssr_hud_eop","id":%llu,"reached":%d})", (unsigned long long)id, reached);
	std::lock_guard lock(g_fg.mutex);
	for (auto& pending: g_fg.hud_writer) {
		if (pending != id) continue;
		if (reached) pending = 0;
		else g_pssr_quarantined.store(true);
	}
}
// The image decides: the guides of the frame that drew the flipped buffer, the newest one no later than the flip
// itself (its GPU-order tag). Titles that flip the previous frame's buffer (the flip follows the next frame's TAA)
// get their own frame's guides, not the next one's; the tag alone is the fallback.
uint64_t FgFlipGuides(uint64_t buffer, int index) {
	const uint64_t tag   = FgFlipBoundary(index);
	const int state = g_fg.state.load(std::memory_order_acquire);
	if (state != 2 && state != 3) return tag; // no allocation with guide sets that a presenter can still take
	const uint64_t limit = tag != 0 ? tag : g_last_boundary.load(std::memory_order_acquire);
	uint64_t       image = 0;
	std::lock_guard lock(g_fg_display_mutex);
	for (const auto& e: g_fg_display) {
		if (e.addr != buffer || buffer == 0) {
			continue;
		}
		for (unsigned i = 0; i < std::min(e.n, 4u); i++) {
			if (e.ids[i] <= limit && e.ids[i] > image) {
				image = e.ids[i];
			}
		}
		break;
	}
	// An image far behind the flip's own tag is stale: the title has stopped drawing this buffer in a way the watch
	// sees (Marvel's Wolverine's gameplay, after its menus), and its guides were recycled long ago. Asking for them
	// would stop frame generation for good; the tag stands in, as it does when there is no image.
	const bool stale = image != 0 && tag != 0 && image + 8 < tag;
	if (stale) image = 0;
	if (UpscalerDiagnosticsWanted()) {
		auto& p = g_fg_pairing;
		p.flips++;
		p.stale += stale;
		p.no_tag += tag == 0;
		p.no_image += image == 0;
		p.same += image != 0 && image == tag;
		p.earlier += image != 0 && tag != 0 && image < tag;
		p.later += image != 0 && tag != 0 && image > tag;
		if (p.flips <= 6 || p.flips % 600 == 0) {
			LogJson("{\"event\":\"framegen_pairing\",\"flips\":%llu,\"buffer\":\"0x%llx\",\"index\":%d,\"tag\":%llu,\"image\":%llu,"
			        "\"same\":%llu,\"image_earlier\":%llu,\"image_later\":%llu,\"no_image\":%llu,\"no_tag\":%llu,\"stale\":%llu}",
			        static_cast<unsigned long long>(p.flips), static_cast<unsigned long long>(buffer), index,
			        static_cast<unsigned long long>(tag), static_cast<unsigned long long>(image), static_cast<unsigned long long>(p.same),
			        static_cast<unsigned long long>(p.earlier), static_cast<unsigned long long>(p.later),
			        static_cast<unsigned long long>(p.no_image), static_cast<unsigned long long>(p.no_tag), static_cast<unsigned long long>(p.stale));
		}
	}
	return image != 0 ? image : tag;
}
bool FgTake(uint64_t after, FgFrame* out, uint64_t want) {
	if (FgStrictHudless() && want == 0) return false;
	std::lock_guard lock(g_fg.mutex);
	if (g_fg.state.load(std::memory_order_acquire)!=2 || !FgWanted()) return false;
	int best = -1;
	for (int i = 0; i < kFgSets; i++) {
		if (g_fg.set[i].load() != 2 || g_fg.early_writer[i] || g_fg.hud_writer[i] || g_fg.frame[i].seq <= after) continue;
		if (want != 0 ? g_fg.frame[i].seq == want : (best < 0 || g_fg.frame[i].seq > g_fg.frame[best].seq)) {
			best = i;
		}
	}
	const uint64_t keep = want != 0 ? want : best >= 0 ? g_fg.frame[best].seq : after + 1;
	for (int i = 0; i < kFgSets; i++) { // older complete frames will never be shown
		int expect = 2;
		if (i != best && !g_fg.early_writer[i] && !g_fg.hud_writer[i] && g_fg.frame[i].seq < keep) {
			g_fg.set[i].compare_exchange_strong(expect, 0);
		}
	}
	int expect = 2;
	if (best < 0 || !g_fg.set[best].compare_exchange_strong(expect, 3)) {
		static unsigned misses = 0; // under g_fg.mutex
		if (UpscalerDiagnosticsWanted() && misses < 12) { // why a flip found no guides
			++misses;
			std::string sets;
			for (int i = 0; i < kFgSets; i++) {
				char b[48];
				std::snprintf(b, sizeof(b), "%s[%d,%llu]", i ? "," : "", g_fg.set[i].load(), static_cast<unsigned long long>(g_fg.frame[i].seq));
				sets += b;
			}
			LogJson("{\"event\":\"framegen_miss\",\"want\":%llu,\"after\":%llu,\"last_boundary\":%llu,\"sets\":[%s]}",
			        static_cast<unsigned long long>(want), static_cast<unsigned long long>(after),
			        static_cast<unsigned long long>(g_last_boundary.load()), sets.c_str());
		}
		return false;
	}
	*out = g_fg.frame[best];
	out->buffer_generation = g_fg.generation.load(std::memory_order_relaxed);
	out->hudless_ok = false;
	if (Prof().taa_hl_rgba8) {
		// GTA owns exactly one HUD-less plane per held guide set.
		const bool same = g_fg.hl_bytes != 0 && g_fg.hl_id[best].load(std::memory_order_acquire) == out->seq;
		if (UpscalerDiagnosticsWanted()) {
			static uint64_t accepted = 0, missing = 0;
			++(same ? accepted : missing);
			if (accepted + missing <= 4 || (accepted + missing) % 600 == 0)
				LogJson(R"({"event":"fg_hud_pairing","matched":%llu,"missing":%llu})",
				        (unsigned long long)accepted, (unsigned long long)missing);
		}
		if (!same && FgStrictHudless()) {
			g_fg.set[best].store(0, std::memory_order_release);
			return false;
		}
		out->hudless_ok = same;
		if (same) out->hudless = {g_fg.hl_base + best * g_fg.hl_bytes, g_fg.hl_fw[best], g_fg.hl_fh[best], g_fg.hl_fw[best]};
	} else if (g_fg.hl_bytes != 0) {
		for (unsigned i = 0; i < g_fg.hl_id.size(); i++) {
			if (g_fg.hl_id[i].load(std::memory_order_acquire) != out->seq) continue;
			out->hudless = {g_fg.hl_base + i * g_fg.hl_bytes, g_fg.hl_fw[i], g_fg.hl_fh[i], g_fg.hl_fw[i]};
			out->hudless_ok = true;
			break;
		}
	}
	return true;
}
void FgRelease(int set) {
	if (set >= 0 && set < kFgSets) {
		int expect = 3;
		g_fg.set[set].compare_exchange_strong(expect, 0);
	}
}

bool EarlyStartWanted() {
	return EarlyStartOn() && !PssrSession();
}

bool BoundaryGated(uint64_t id) {
	std::lock_guard g(g_mutex);
	const auto it = g_inflight.find(id);
	return it != g_inflight.end() && it->second->gated;
}

void BoundarySubmitted(uint64_t id, int fence_fd) {
	if (!EarlyStartOn() || fence_fd < 0) {
		if (fence_fd >= 0) close(fence_fd);
		return;
	}
	{
		std::lock_guard g(g_work_mutex);
		g_work.push_back({id, false, false, true, fence_fd});
	}
	g_work_cv.notify_one();
}

void ImportComplete(uint64_t token, bool reached) {
	std::lock_guard lock(g_mutex);
	if (!reached) {
		if (!g_import_uses.Find(token).token) return;
		// The tracker was abandoned. Keep the reservation and every writer
		// pinned, even if the helper has already exited.
		g_hlx_reset.store(true);
		g_hlx_healthy.store(false);
		RequestHlxRetirement();
		if (FrameGen() != FrameGenMode::Off) SetFrameGen(FrameGenMode::Off);
		return;
	}
	const auto use = g_import_uses.Complete(token, true);
	if (!use.token || use.guides < 0) return;
	std::lock_guard fg(g_fg.mutex);
	const int k = use.guides;
	if (use.early) {
		if (g_fg.early_writer[k] == token) g_fg.early_writer[k] = 0;
		return;
	}
	if (g_fg.frame[k].seq != use.frame) return;
	if (g_fg.hud_writer[k] == use.frame) g_fg.hud_writer[k] = 0;
	const auto flag = g_dev.control.cpu + kFlags + (use.frame % kSlots) * 4u;
	const bool ok = *reinterpret_cast<volatile uint32_t*>(flag) == 1;
	if (!ok) g_fg.hl_id[k].store(0, std::memory_order_release);
	int expect = 1;
	g_fg.set[k].compare_exchange_strong(expect, ok ? 2 : 0);
}

void OutputComplete(uint64_t id, bool reached) {
	std::lock_guard lock(g_mutex);
	const uint64_t slot = id % kSlots;
	auto& reader = g_pssr_readers[slot];
	if (Loader::GtaPssr::Enabled()) {
		if (PssrSamples() || !reached) {
			LogJson(R"({"event":"pssr_output_eop","id":%llu,"reached":%d,"hlx":%d})", (unsigned long long)id, reached, reader == id);
		}
		auto& proof = g_proof[slot];
		if (!reached && PssrVerify()) {
			g_pssr_quarantined.store(true);
			if (proof.id == id && proof.guides >= 0) FgComplete(proof.guides, false);
		}
		if (reached && reader == id && StallWanted() && g_dev.control.size > kControlSize) {
			const auto& t = g_pssr_time[slot];
			const auto* a = reinterpret_cast<volatile uint64_t*>(g_dev.control.cpu + kControlSize + slot * kSampleStride + 7168);
			const auto* b = reinterpret_cast<volatile uint64_t*>(g_dev.control.cpu + kStamps + slot * 16);
			const uint64_t t0 = a[0], t1 = b[0], t2 = b[1], t3 = a[1];
			const bool split = t1 < t.begin && t.begin < t.end && t.end < t2;
			static unsigned samples = 0;
			if (samples < 3600 && t.id == id && t0 && t0 < t1 && t1 < t2 && t2 < t3) {
				++samples;
				LogJson(R"({"event":"pssr_cost","id":%llu,"pack_ms":%.5f,"gate_ms":%.5f,"unpack_ms":%.5f,)"
				        R"("pre_ms":%.5f,"job_ms":%.5f,"post_ms":%.5f,"queue_ms":%.5f,"done_ms":%.5f,"prepared":%d,"tracker":%d})",
				        (unsigned long long)id, (t1 - t0) / 1e5, (t2 - t1) / 1e5, (t3 - t2) / 1e5,
				        split ? (t.begin - t1) / 1e5 : -1., split ? (t.end - t.begin) / 1e5 : -1.,
				        split ? (t2 - t.end) / 1e5 : -1., t.queue_ms, t.done_ms, t.prepared, t.tracker);
			}
		}
		if (reached && g_stage_buf.cpu && StageCaptureWanted(id)) SaveStagePart(id, 0, 5);
		const bool full_sample = PssrSamples() || (PssrVerify() && reader == id && proof.id == id && proof.sampled);
		if (reached && full_sample && g_dev.control.size > kControlSize) {
			const bool rgb = ReadPssrSamples(id, reader == id);
			if (PssrVerify() && proof.id == id) {
				proof.rgb = rgb;
				if (proof.guides >= 0) FgComplete(proof.guides, rgb);
			}
		} else if (reached && PssrVerify() && reader == id && g_dev.control.size > kControlSize) {
			// Steady-state Phase::Idle: no 6-plane readback; preserve 1-float exposure jump check and FG guide release.
			float exp_x = 0.0f;
			std::memcpy(&exp_x, g_dev.control.cpu + kControlSize + slot * kSampleStride + 3072, sizeof(exp_x));
			CheckPssrExposureJump(slot, exp_x);
			const auto flag = [&](uint64_t off) {
				return *reinterpret_cast<volatile uint32_t*>(g_dev.control.cpu + off + slot * 4);
			};
			const bool unpack = flag(kFlags) == 1 && flag(kFailFlags) == 0;
			if (proof.id == id && proof.guides >= 0) FgComplete(proof.guides, unpack);
		}
	}
	if (reader == id && reached) reader = 0;
	auto& spatial = g_pssr_spatial[slot];
	if (spatial == id && reached) spatial = 0;
	// If the tracker was abandoned, quarantine the slot until process exit.
	if (!reached) g_hlx_reset.store(true);
}

void GpuComplete(uint64_t id, bool reached) {
	if (reached) { // (tracker thread, in GPU order with the flips: FgNoteFlip)
		uint64_t last = g_last_boundary.load(std::memory_order_relaxed);
		while (id > last && !g_last_boundary.compare_exchange_weak(last, id, std::memory_order_acq_rel)) {}
	}
	{
		// NativeTick takes the live lock before the queue lock. Never wait
		// for a live request on the tracker. If busy, leave GO to Worker.
		const bool fg_go = FgTrackerGoWanted();
		std::unique_lock live(g_pssr_live_mutex, std::defer_lock);
		const bool live_locked = fg_go && live.try_lock();
		std::lock_guard g(g_work_mutex);
		Work work {id, reached};
		if (StallWanted() || TrackerGoWanted() || fg_go) work.eop_seen = MonoSec();
		if (TrackerGoWanted() || fg_go) {
			const auto fg = g_pssr_go.Fg();
			const bool route = fg.set < 0 ? TrackerGoWanted() && FrameGen() == FrameGenMode::Off :
			    live_locked && PssrRouteFg(FrameGen()) && g_fg.state.load() == 2 && !g_fg_paused.load() &&
			    !g_fg_presenter_failed.load() && !g_pssr_quarantined.load() && !g_hlx_reset.load() &&
			    fg.Current(g_native_tx, g_fg.generation.load(), g_fg.set[fg.set].load(), g_fg.lines.load(), g_fg_live_lines.load());
			// SOCK_SEQPACKET gives all-or-nothing delivery. The worker remains
			// the sole reader and releases the gate only after matching Done.
			work.sent_go = g_work.empty() && g_pssr_go.Complete(id, reached, g_hlx.load(),
			    g_hlx_healthy.load() && !g_hlx_retire.load() && g_hlx_backend.load() == 1 &&
			    g_upscaler.load() == static_cast<int>(UpscalerKind::HlxDlss) &&
			    route, [id](int fd) {
				    WireGo go {kGoMagic, 0u, id};
				    return send(fd, &go, sizeof(go), MSG_DONTWAIT | MSG_NOSIGNAL) == sizeof(go);
			    });
		}
		g_work.push_back(work);
	}
	g_work_cv.notify_one();
}

} // namespace NativeUpscaler

#else
namespace NativeUpscaler {
bool Enabled() {
	return false;
}
void CaptureHost(uint64_t, uint64_t, uint64_t) {}
bool TaaWanted() {
	return false;
}
bool TaaDispatchInterested(uint64_t, bool) {
	return false;
}
void TaaCapture(uint64_t, uint64_t, const uint32_t*, uint32_t, bool) {}
void TaaNoteIndirect(uint64_t, bool) {}
bool TaaRasterConsumerMatch(uint64_t) { return false; }
void TaaRasterCapture(uint64_t, const uint32_t*, uint32_t, uint64_t) {}
bool TaaBoundaryBeforeDispatch() { return false; }
bool TaaRasterShaderMatch(uint64_t) { return false; }
bool TakeRasterBoundary(uint64_t, uint64_t, const uint32_t*, uint32_t, uint64_t, uint64_t, uint32_t, uint32_t, Boundary*) { return false; }
bool DepthTargetWanted() {
	return false;
}
void NoteDepthTarget(uint64_t, uint32_t, uint32_t, uint32_t) {}
bool TakeBoundary(uint64_t, uint64_t, bool, Boundary*) {
	return false;
}
uint32_t CompositeUserData() {
	return 0;
}
bool CompositeDrawCount(uint32_t) {
	return false;
}
bool CompositeShaderMatch(uint64_t) {
	return false;
}
bool TakeComposite(uint64_t, uint64_t, const uint32_t*, uint32_t, Boundary*, uint64_t*) {
	return false;
}
PssrLive::View PssrLive::Status() { return {}; }
bool PssrLive::Request(Choice) { return false; }
void PssrLive::Presented(uint64_t, bool) {}
void PreparePssr() {}
uint64_t ObservePssrPass(uint64_t, uint64_t, uint32_t) { return 0; }
void PssrConsumerComplete(uint64_t, bool) {}
bool PssrPacket(uint64_t, const uint32_t*, uint32_t, bool, bool, bool, Boundary*) {
	return false;
}
bool SkipFsr3Dispatch(uint64_t) {
	return false;
}
bool TitleSupported() {
	return false;
}
Settings CurrentSettings() {
	return {};
}
void        ApplySettings(const Settings&) {}
bool LiveSwitchAvailable() {return false;}
int LiveSwitchPending() {return -1;}
bool RequestLiveUpscaler(UpscalerKind) {return false;}
std::string LiveSwitchStatus() {return {};}
bool LiveRenderAvailable() {return false;}
uint32_t LiveRenderNextHeight(int) {return 0;}
std::string LiveRenderHeights() {return {};}
std::vector<Preset> LiveRenderPresets() {return {};}
bool RequestLiveRender(uint32_t) {return false;}
uint32_t LiveRenderRequested() {return 0;}
std::pair<uint32_t, uint32_t> LiveRenderConfirmed() {return {0, 0};}
std::string LiveRenderStatus() {return {};}
const char* PresetName(Preset) {
	return "";
}
const char* UpscalerName(UpscalerKind) {
	return "";
}
bool UpscalerAvailable(UpscalerKind u) {
	return u != UpscalerKind::HlxFull; // (Game always is: the menu's cycle ends)
}
bool LiveUpscalerTarget(UpscalerKind u) {
	return u != UpscalerKind::HlxFull;
}
int PresetLevel(Preset) {
	return -1;
}
std::pair<uint32_t, uint32_t> LevelSize(int) {
	return {0, 0};
}
std::pair<uint32_t, uint32_t> TargetSize() {
	return {0, 0};
}
std::pair<uint32_t, uint32_t> OutputSize() {
	return {0, 0};
}
bool CompletedCompositeSize(uint32_t&, uint32_t&, uint32_t&, uint32_t&) { return false; }
std::string Status() {
	return "Not available in this build.";
}
void ImportComplete(uint64_t, bool) {}
void OutputComplete(uint64_t, bool) {}
void GpuComplete(uint64_t, bool) {}
bool EarlyStartWanted() {
	return false;
}
void BoundarySubmitted(uint64_t, int) {}
bool BoundaryGated(uint64_t) {
	return false;
}
FrameGenMode FrameGen() {
	return FrameGenMode::Off;
}
bool FgRequiresHudless() { return false; }
bool FgHasHudless() {
	return false;
}
uint32_t FgDepthFlags() {
	return 1u;
}
void        SetFrameGen(FrameGenMode) {}
bool        FrameGenOutputSupported() { return true; }
bool        LiveFrameGenSession() { return false; }
bool        LiveFrameGenAvailable() { return false; }
bool        RequestLiveFrameGen(FrameGenMode) { return false; }
bool        RequestLiveFrameGenLines(uint32_t) { return false; }
bool        RequestLiveFrameGenChoice(bool, uint8_t, uint32_t) { return false; }
uint8_t     FgLiveBackend() { return static_cast<uint8_t>(PssrLive::FgBackend::Fsr3); }
uint32_t    FgLiveQualityLines() { return 0; }
uint32_t    FgLiveOutputHeight() { return 0; }
void        FgNotePresenterMemory(uint32_t, uint32_t, uint64_t) {}
std::string LiveFrameGenStatus() { return {}; }
void        FgPresenterInUse(bool) {}
bool        FgPresenterCanStart() { return true; }
void        FgPresenterFailed() {}
bool        FgBusy() { return false; }
uint32_t    FgPresenterWorkingHeight() { return 0; }
bool        FgMemoryTick() {
	return false;
}
bool FrameGenActive() {
	return false;
}
namespace { // (stub build)
std::mutex                         g_fg_opt_mutex;
std::map<std::string, std::string> g_fg_opts;
std::atomic<uint32_t>              g_fg_opt_rev {0};
} // namespace
void SetFgOption(const std::string& name, const std::string& value) {
	{
		std::lock_guard lock(g_fg_opt_mutex);
		g_fg_opts[name] = value;
	}
	g_fg_opt_rev.fetch_add(1, std::memory_order_acq_rel);
}
std::string FgOption(const char* name) {
	{
		std::lock_guard lock(g_fg_opt_mutex);
		if (const auto it = g_fg_opts.find(name); it != g_fg_opts.end()) return it->second;
	}
	const char* e = std::getenv(name);
	return e != nullptr ? e : "";
}
uint32_t FgOptionsRevision() {
	return g_fg_opt_rev.load(std::memory_order_acquire);
}
bool FgExternalHudless() {
	return false;
}
std::string FrameGenStatus() {
	return {};
}
const char* FrameGenName(FrameGenMode) {
	return "Off";
}
int FgBufferFd(const FgFrame&, uint64_t*) {
	return -1;
}
int FgBufferFd(uint64_t*, uint64_t*) {
	return -1;
}
void FgNoteExternalPresenter(uint32_t, uint32_t, uint64_t) {}
void FgNoteFlip(int) {}
uint64_t FgFlipBoundary(int) {
	return 0;
}
int RenderSizeRestart() { return 0; }
void NoteTitleHdr(bool) {}
void FgAddDisplayBuffer(uint64_t, uint64_t) {}
bool FgHudlessWanted() {
	return false;
}
bool FgHudlessShaderMatch(uint64_t) { return false; }
bool FgHudlessReplayDraw(uint64_t, const uint32_t*, uint32_t, std::vector<uint32_t>&) { return false; }
bool FgHudlessReplayCopy(uint64_t, uint32_t, uint32_t, uint32_t, std::vector<uint32_t>&) { return false; }
bool PssrSceneBlit(uint64_t) { return false; }
void PssrEdgeAA(uint64_t, uint64_t, uint32_t, uint32_t, std::vector<uint32_t>&) {}
bool PssrStageBlitCapture(uint64_t, uint64_t, uint32_t, uint32_t, std::vector<uint32_t>&, uint64_t&) { return false; }
void PssrStageBlitComplete(uint64_t, bool) {}
void PssrHudlessComplete(uint64_t, bool) {}
bool FgPssrHudlessCopy(uint64_t, uint32_t, uint32_t, std::vector<uint32_t>&, uint64_t&) { return false; }
bool FgHudlessDraw(uint64_t, const uint32_t*, uint32_t, std::vector<uint32_t>&, uint64_t&) {
	return false;
}
bool FgWatchDisplay() {
	return false;
}
bool FgNoteDisplayWrite(uint64_t) {
	return false;
}
uint64_t FgFlipGuides(uint64_t, int) {
	return 0;
}
bool FgTake(uint64_t, FgFrame*, uint64_t) {
	return false;
}
void FgRelease(int) {}
} // namespace NativeUpscaler
#endif

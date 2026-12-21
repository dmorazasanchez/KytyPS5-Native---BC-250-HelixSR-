#include "loader/runtimeLinker.h"

#include "common/assert.h"
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/fpEnv.h"
#include "common/hostException.h"
#include "loader/demonsScreamRecovery.h"
#include "common/logging/log.h"
#include "common/platform/sysDbg.h"
#include "graphics/native_gpu/imagePipeline.h"
#include "common/profiler.h"
#include "common/singleton.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "common/virtualMemory.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/native_gpu/nativeShadow.h"
#include "graphics/native_gpu/nativeBlackbox.h"
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"
#include "kernel/fileSystem.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "loader/elf.h"
#include "loader/gamePatch.h"
#include "loader/graphicsSettings.h"
#include "loader/guestInstructionPatcher.h"
#include "loader/jit.h"
#include "loader/addressProbe.h"
#include "loader/astroTiming.h"
#include "loader/basePssr.h"
#include "loader/gtaPssrInstall.h"
#include "loader/gtaRenderScaleProbe.h"
#include "loader/liveRenderScale.h"
#include "loader/padGlyphs.h"
#include "loader/renderResolution.h"
#include "loader/renderDrsBounds.h"
#include "loader/renderFixedTier.h"
#include "loader/renderModeTable.h"
#include "loader/renderStepTable.h"
#if defined(KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER) && defined(__linux__) && defined(__x86_64__)
#include "loader/pssrUnlockInstall.h" // KYTY_PSSR_BASE: PSSR on the base console (PPSA38500 01.002.001)
#endif
#include "loader/symbolDatabase.h"
#include "loader/systemContent.h"
#include "loader/basicMenuOverlay.h"
#include "loader/keroseneProbe.h"
#include "loader/trainerPhone.h"
#if defined(__linux__)
#include <xxhash.h>
#endif
#include "loader/x64InstructionEmulator.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <fmt/format.h>
#include <magic_enum.hpp>
#include <memory>
#include <vector>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h>
#else
#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX
#include <asm/prctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#endif
#endif

#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
#include <dlfcn.h>
#include <execinfo.h>
#endif

namespace Libs::LibKernel {
void SetProgName(const std::string& name);
} // namespace Libs::LibKernel

namespace Loader {

#if defined(KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER)
namespace {
// KYTY_LIVE_RENDER_SCALE ("menu" from PPSA38500's title defaults, else off; 0 off; the open-world title PPSA38500
// 01.002.001 only, checked by its
// bytes): changes the render scale while the game runs, through the engine's own device reset.
//   value: "<scale at start>[;<seconds>=<scale>]...", e.g. "0.6666667;90=0.5;130=0.6666667", or "menu[;...]": the
//   scale the game starts with (its own, the render preset's, or the Render resolution rows' choice; see below), and the
//   Home menu's "Render resolution" rows (gameMenu.cpp, loader/liveRenderScale.h) change it.
// At start the title's scale setter (RVA 0x62eadc0, the TAA scaler's vtable slot 0x50, 18 bytes: it stores two floats
// at [obj+0x90]) is replaced by "mov rax, [g_live_scale]; mov [rdi+0x90], rax; ret", so the scale comes from here.
// The setter is taken as shipped (a float it loads RIP-relative; the balanced and performance preset patches point it
// at another float) or as the other presets' patch (mov eax, imm32).
// At each step (seconds after this point) or menu choice, the pair is stored and the title's reset flag (RVA 0xe3bdd40,
// the byte its own function 0x852f9a0 sets after a graphics-settings apply or an HDR change) is set: the next frame
// frees the render heap, runs the 48 reset callbacks (render size recomputed, render targets recreated) and plans the
// heap again (where the 728 MiB budget assert sits: above 2560x1440 it stops the game, as at start; the menu does not
// offer more than the game started with or 2560x1440). Steps and menu choices share one request slot and one thread:
// a request made while a reset runs is applied after it, the last one wins. Every reset is logged with the render size
// the title computed (RVA 0xd6fabb0/4) once the flag is clear again.
// Found statically (render-scale vtable 0xa34c4e0, object 0xb3d2db0, reset list 0xe3bd538); not used by the default
// path. The scale is clamped by the title to [0.2, 1].
// The Home menu's Render resolution rows (loader/renderResolution.h) drive it in "menu" mode: their choice is kept in
// the menu file as KYTY_RENDER_RESOLUTION, and at the next start the scale the game starts with is that choice's
// (Scale: a percent of the setter's own scale, Fixed: a height at the output), only when the game starts with its own
// TAA (HLX's render size comes from its render preset, which the setter must then keep). No line, or "game": the
// setter's own scale, as before.
alignas(8) volatile uint64_t g_live_scale = 0;
// The setter's float in this executable as shipped: 2560x1440 at the 4K output, as on a PS5 (title-defaults README).
constexpr float kLivePs5Scale = 0.6666667f;

constexpr uint64_t kLiveSetter = 0x62eadc0, kLiveFlagFn = 0x852f9a0, kLiveFlag = 0xe3bdd40, kLiveSize = 0xd6fabb0;
// The render loop's (0x8bd0fc0) frame check: "test r14b, 1; jne +0x1d; cmp byte [reset flag], 0; jne +0x14" at
// RVA 0x8bd27a5, followed by the release of the game thread's next frame (a semaphore signal at 0x8bd27c1) and, when
// the flag is set, the reset at 0x8bd2966 with that release deferred until after it. The game sets the flag before this
// check; set from another thread after it, the reset runs while the next frame's workers are already running and
// they fault on the allocator's per-thread table the reset tears down (pc 0x11f1d06, address 0xff8).
constexpr uint64_t kLiveFrameCheck = 0x8bd27a5, kLiveFrameCheckFlagCmp = 0x8bd27ab, kLiveFrameRelease = 0x8bd27b4,
                   kLiveFrameDeferred = 0x8bd27c8;
volatile uint8_t* g_live_pending = nullptr; // in the stub's page: a request the render loop turns into the reset flag

std::mutex              g_live_mutex;
std::condition_variable g_live_cv;
uint64_t                g_live_base    = 0; // the executable's base once the setter is replaced; 0: off
float                   g_live_start   = 0.0f;
float                   g_live_game    = 0.0f; // the setter's own at start (the game's, or its render preset patch's)
float                   g_live_target  = 0.0f; // the last request
float                   g_live_applied = 0.0f; // the last one stored with a reset asked for
bool                    g_live_busy    = false;
bool                    g_live_pssr    = false; // KYTY_PSSR_LIVE: the scale is PssrUnlock::g_scale (set once at setup)

// KYTY_LIVE_RENDER_SCALE_SYNC (on with the live render scale; 0: off, the reset flag is written from Kyty's thread as
// before): the frame check above jumps to a stub that, on the render loop's own thread, turns Kyty's pending request into
// the reset flag right before the game reads it, so the game defers the next frame and resets as for its own requests.
// The check's 15 bytes are replaced only when they are the ones expected here; the stub's page (one, never freed) is
// Kyty's.
bool LiveInstallFrameCheck(uint64_t base) {
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
	const char* v = std::getenv("KYTY_LIVE_RENDER_SCALE_SYNC");
	if (v != nullptr && std::strcmp(v, "0") == 0) {
		::printf("live render scale: KYTY_LIVE_RENDER_SCALE_SYNC=0: the reset flag is set from Kyty's thread\n");
		return false;
	}
	auto*                site       = reinterpret_cast<uint8_t*>(base + kLiveFrameCheck);
	static const uint8_t kHead[8]   = {0x41, 0xf6, 0xc6, 0x01, 0x75, 0x1d, 0x80, 0x3d};
	static const uint8_t kTail[3]   = {0x00, 0x75, 0x14};
	int32_t              disp       = 0;
	std::memcpy(&disp, site + 8, 4);
	if (std::memcmp(site, kHead, 8) != 0 || std::memcmp(site + 12, kTail, 3) != 0 ||
	    base + kLiveFrameCheckFlagCmp + 7 + static_cast<int64_t>(disp) != base + kLiveFlag) {
		::printf("live render scale: the render loop's frame check is not the expected one; the reset flag is set from "
		         "Kyty's thread\n");
		return false;
	}
	void* page = ::mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (page == MAP_FAILED) {
		::printf("live render scale: no page for the frame-check stub; the reset flag is set from Kyty's thread\n");
		return false;
	}
	auto*          c    = static_cast<uint8_t*>(page);
	size_t         n    = 0;
	const uint64_t flag = base + kLiveFlag;
	const auto     put  = [&](std::initializer_list<uint8_t> b) { for (auto x: b) c[n++] = x; };
	const auto     u64  = [&](uint64_t x) { std::memcpy(c + n, &x, 8); n += 8; };
	const auto     rel8 = [&](size_t at) { c[at] = static_cast<uint8_t>(n - (at + 1)); }; // forward jcc rel8 to here
	const auto     jabs = [&](uint64_t to) { put({0xff, 0x25, 0, 0, 0, 0}); u64(to); };     // jmp [rip+0]; dq to
	constexpr size_t kPending = 0x800;
	put({0x41, 0xf6, 0xc6, 0x01}); // test r14b, 1
	put({0x75, 0});                // jne deferred
	const size_t j_def1 = n - 1;
	put({0x80, 0x3d}); // cmp byte [rip+pending], 0
	{ const int32_t d = static_cast<int32_t>(kPending - (n + 5)); std::memcpy(c + n, &d, 4); n += 4; }
	put({0x00});
	put({0x74, 0}); // je check
	const size_t j_chk = n - 1;
	put({0xc6, 0x05}); // mov byte [rip+pending], 0
	{ const int32_t d = static_cast<int32_t>(kPending - (n + 5)); std::memcpy(c + n, &d, 4); n += 4; }
	put({0x00});
	put({0x51, 0x48, 0xb9}); u64(flag); // push rcx; mov rcx, flag
	put({0xc6, 0x01, 0x01, 0x59});      // mov byte [rcx], 1; pop rcx
	rel8(j_chk);
	put({0x51, 0x48, 0xb9}); u64(flag); // check: push rcx; mov rcx, flag
	put({0x80, 0x39, 0x00, 0x59});      // cmp byte [rcx], 0; pop rcx (flags kept)
	put({0x75, 0});                     // jne deferred
	const size_t j_def2 = n - 1;
	jabs(base + kLiveFrameRelease); // flag clear: the game releases the next frame as before
	rel8(j_def1);
	rel8(j_def2);
	jabs(base + kLiveFrameDeferred); // deferred: the game resets, then releases
	EXIT_IF(n > kPending);
	g_live_pending = c + kPending;
	*g_live_pending = 0;
	Common::VirtualMemory::FlushInstructionCache(reinterpret_cast<uint64_t>(c), n);
	uint8_t jmp[15] {0xff, 0x25, 0, 0, 0, 0};
	const uint64_t to = reinterpret_cast<uint64_t>(c);
	std::memcpy(jmp + 6, &to, 8);
	jmp[14] = 0xcc;
	std::memcpy(site, jmp, 15);
	Common::VirtualMemory::FlushInstructionCache(base + kLiveFrameCheck, 15);
	::printf("live render scale: the render loop's frame check at 0x%llx takes requests (stub 0x%llx)\n",
	         static_cast<unsigned long long>(base + kLiveFrameCheck), static_cast<unsigned long long>(to));
	return true;
#else
	(void)base;
	return false;
#endif
}

uint64_t LiveScalePair(float s) {
	uint32_t b = 0;
	std::memcpy(&b, &s, 4);
	return (static_cast<uint64_t>(b) << 32u) | b;
}

void LiveScaleWorker(uint64_t base) {
	auto*      flag = reinterpret_cast<volatile uint8_t*>(base + kLiveFlag);
	auto*      size = reinterpret_cast<volatile uint32_t*>(base + kLiveSize);
	const auto wait_clear = [flag] {
		const auto set = std::chrono::steady_clock::now();
		while (*flag != 0 && std::chrono::steady_clock::now() - set < std::chrono::seconds(10)) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - set).count();
	};
	for (;;) {
		float s = 0.0f;
		{
			std::unique_lock lock(g_live_mutex);
			g_live_busy = false;
			g_live_cv.wait(lock, [] { return g_live_target != g_live_applied; });
			s              = g_live_target;
			g_live_applied = s;
			g_live_busy    = true;
		}
		wait_clear(); // a reset the title asked for itself runs first
		const uint32_t w0 = size[0], h0 = size[1];
		if (g_live_pssr) {
			const auto*    ps = PssrUnlock::Active();
			const uint32_t h  = PssrUnlock::SetLiveHeight(static_cast<uint32_t>(std::lround(s * static_cast<float>(ps->title->output_h))));
			::printf("live render scale: PSSR path, scale %.7f asks for %u lines (the path's range %u..%u)\n", s, h,
			         ps->title->min_render_h, ps->title->max_render_h);
		} else {
			g_live_scale = LiveScalePair(s);
		}
		if (g_live_pending != nullptr) {
			std::atomic_thread_fence(std::memory_order_seq_cst);
			*g_live_pending = 1;
			::printf("live render scale: scale %.7f, reset requested at the frame check (render size %ux%u)\n", s, w0, h0);
			std::fflush(stdout);
			const auto set = std::chrono::steady_clock::now();
			while (*g_live_pending != 0 && std::chrono::steady_clock::now() - set < std::chrono::seconds(10)) {
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			::printf("live render scale: request %s after %.0f ms\n", *g_live_pending == 0 ? "taken by the frame check" : "still pending",
			         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - set).count());
			std::fflush(stdout);
		} else {
			*flag = 1;
			::printf("live render scale: scale %.7f, reset requested (render size %ux%u)\n", s, w0, h0);
			std::fflush(stdout);
		}
		const double ms = wait_clear();
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		::printf("live render scale: scale %.7f, flag %s after %.0f ms, render size now %ux%u\n", s, *flag == 0 ? "cleared" : "still set",
		         ms, size[0], size[1]);
		std::fflush(stdout);
	}
}

void LiveRenderScaleSetup(const Program* program) {
	const char* v = std::getenv("KYTY_LIVE_RENDER_SCALE");
	if (v == nullptr || *v == '\0' || std::strcmp(v, "0") == 0 || program == nullptr) return;
	const char* pssr      = std::getenv("KYTY_NATIVE_PSSR");
	const char* pssr_live = std::getenv("KYTY_PSSR_LIVE");
	if ((pssr != nullptr && (std::strcmp(pssr, "hlx-hdr") == 0 || std::strcmp(pssr, "linear") == 0)) ||
	    (pssr_live != nullptr && std::strcmp(pssr_live, "1") == 0)) {
		::printf("live render scale: skipped (native PSSR route owns mode-5 live resize)\n");
		return;
	}
	std::vector<std::pair<double, float>> steps;
	char*       end  = nullptr;
	const bool  menu = std::strncmp(v, "menu", 4) == 0;
	float       s0   = menu ? 0.0f : std::strtof(v, &end);
	if (menu) end = const_cast<char*>(v + 4);
	for (const char* p = end; p != nullptr && *p == ';';) {
		char*        e1 = nullptr;
		char*        e2 = nullptr;
		const double t  = std::strtod(p + 1, &e1);
		if (e1 == p + 1 || *e1 != '=') break;
		const float s = std::strtof(e1 + 1, &e2);
		if (e2 == e1 + 1) break;
		steps.emplace_back(t, s);
		p = e2;
	}
	if (!menu && !(s0 >= 0.2f && s0 <= 1.0f)) {
		::printf("live render scale: KYTY_LIVE_RENDER_SCALE=%s not understood, off\n", v);
		return;
	}
	const uint64_t base   = program->base_vaddr;
	auto*          setter = reinterpret_cast<uint8_t*>(base + kLiveSetter);
	// vbroadcastss xmm0, [rip+disp32]; vmovlps [rdi+0x90], xmm0; ret (any disp32), or mov eax, imm32; mov [rdi+0x90], eax;
	// mov [rdi+0x94], eax; ret
	static const uint8_t kLoadHead[5]    = {0xc4, 0xe2, 0x79, 0x18, 0x05};
	static const uint8_t kLoadTail[9]    = {0xc5, 0xf8, 0x13, 0x87, 0x90, 0x00, 0x00, 0x00, 0xc3};
	static const uint8_t kPresetTail[13] = {0x89, 0x87, 0x90, 0x00, 0x00, 0x00, 0x89, 0x87, 0x94, 0x00, 0x00, 0x00, 0xc3};
	const auto*          flag_fn         = reinterpret_cast<const uint8_t*>(base + kLiveFlagFn);
	int32_t              rel             = 0;
	std::memcpy(&rel, flag_fn + 2, 4);
	const bool load      = std::memcmp(setter, kLoadHead, 5) == 0 && std::memcmp(setter + 5 + 4, kLoadTail, 9) == 0;
	const bool imm       = setter[0] == 0xb8 && std::memcmp(setter + 5, kPresetTail, 13) == 0;
	const bool setter_ok = load || imm || pssr; // (the setter is not touched on the PSSR path)
	const bool flag_ok   = flag_fn[0] == 0xc6 && flag_fn[1] == 0x05 && flag_fn[6] == 0x01 && flag_fn[7] == 0xc3 &&
	                     base + kLiveFlagFn + 7 + static_cast<int64_t>(rel) == base + kLiveFlag;
	if (!setter_ok || !flag_ok) {
		::printf("live render scale: this executable is not the one it was found in (setter %d, reset flag %d), off\n",
		         setter_ok ? 1 : 0, flag_ok ? 1 : 0);
		return;
	}
	float game = s0;
	if (pssr) { // the PSSR path's scale at start (the player's render choice, set by the installer)
		s0   = std::bit_cast<float>(__atomic_load_n(reinterpret_cast<const uint32_t*>(&PssrUnlock::g_scale), __ATOMIC_ACQUIRE));
		game = s0;
	} else if (menu) { // the scale the setter stores now: the game's own or the render preset's
		int32_t disp = 0;
		std::memcpy(&disp, setter + 5, 4);
		std::memcpy(&s0, load ? reinterpret_cast<const uint8_t*>(base + kLiveSetter + 9 + static_cast<int64_t>(disp)) : setter + 1, 4);
		if (!(s0 >= 0.2f && s0 <= 1.0f)) {
			::printf("live render scale: the game's scale %.7f is outside [0.2, 1], off\n", s0);
			return;
		}
		game = s0;
		// The Render resolution rows' choice for this start (KYTY_RENDER_RESOLUTION from the menu file), with the game's
		// own TAA only: an HLX or FSR 3.1.4 (Kyty) start sizes its upscaler for the render preset ("auto" switches to HLX).
		const char* rr = std::getenv("KYTY_RENDER_RESOLUTION");
		const auto  c  = RenderResolution::Parse(rr);
		if (c.kind == RenderResolution::Kind::Scale || c.kind == RenderResolution::Kind::Fixed) {
			const char* up  = std::getenv("KYTY_UPSCALER");
			const char* nu  = std::getenv("KYTY_NATIVE_UPSCALER");
			const bool  taa = (up == nullptr || *up == '\0' || std::strcmp(up, "game") == 0) && (nu == nullptr || std::strcmp(nu, "hlx") != 0);
			const char* vo  = std::getenv("KYTY_VIDEO_OUT_RESOLUTION");
			const int   out = vo != nullptr && std::strcmp(vo, "1080") == 0 ? 1080 : 2160;
			const float top = std::max(kLivePs5Scale, game);
			if (taa) {
				s0 = static_cast<float>(RenderResolution::ScaleFor(c, game, top, out));
			}
			::printf("render resolution: KYTY_RENDER_RESOLUTION=%s: %s (the game's scale %.7f, up to %.7f, output %d lines)\n", rr,
			         taa ? "applied at start" : "not applied: the start's upscaler is not the game's TAA", game, top, out);
			// With a Kyty upscaler the render size is its startup preset's (the run script picks the preset nearest the
			// choice: G39): said when it is not the size asked (gaps.md G47 B5).
			const char* pre = std::getenv("KYTY_UPSCALE_PRESET");
			int         ph  = 0;
			for (const auto& e: ImagePipeline::Catalog::kPresetHeights) {
				if (pre != nullptr && std::strcmp(pre, e.preset) == 0) ph = e.height;
			}
			// A Scale the preset matches is no fallback: Scale is a percent of the PS5's own size here, not of the patched
			// setter (gaps.md G61; Scale 50 % = 720p = ultra_performance).
			const char*  patch = std::getenv("KYTY_RENDER_PRESET_PATCH");
			const double base  = RenderResolution::BaseScale(game, kLivePs5Scale, patch != nullptr && *patch != '\0');
			const int    want  = c.kind == RenderResolution::Kind::Fixed ? c.value : RenderResolution::HeightOf(RenderResolution::ScaleFor(c, base, top, out), out);
			if (!taa && want != ph) {
				const std::string asked = c.kind == RenderResolution::Kind::Fixed ? std::to_string(c.value) + "p" : "Scale " + std::to_string(c.value) + " %";
				ImagePipeline::ReportFallback("render", asked, ph > 0 ? std::to_string(ph) + "p (the " + pre + " preset)" : "the upscaler's preset size",
				                              "with Kyty's upscalers the render size is a preset's, set at start");
			}
		}
	}
	g_live_scale         = LiveScalePair(s0);
	const uint64_t where = pssr ? reinterpret_cast<uint64_t>(&PssrUnlock::g_scale) : reinterpret_cast<uint64_t>(&g_live_scale);
	if (!pssr) {
		uint8_t code[18] {0x48, 0xa1}; // mov rax, [moffs64]
		std::memcpy(code + 2, &where, 8);
		const uint8_t store[8] = {0x48, 0x89, 0x87, 0x90, 0x00, 0x00, 0x00, 0xc3}; // mov [rdi+0x90], rax; ret
		std::memcpy(code + 10, store, 8);
		std::memcpy(setter, code, 18);
		Common::VirtualMemory::FlushInstructionCache(base + kLiveSetter, 18);
	}
	{
		std::scoped_lock lock(g_live_mutex);
		g_live_pssr  = pssr;
		g_live_base  = base;
		g_live_game  = game;
		g_live_start = g_live_target = g_live_applied = s0;
	}
	::printf("live render scale: %s at 0x%llx reads 0x%llx, scale %.7f at start%s, %zu step(s)\n",
	         pssr ? "the PSSR render method (KYTY_PSSR_LIVE)" : "setter",
	         static_cast<unsigned long long>(pssr ? base + PssrUnlock::Active()->title->scale_site : base + kLiveSetter),
	         static_cast<unsigned long long>(where), s0,
	         menu ? " (the game's; live render scale: menu row on)" : "", steps.size());
	LiveInstallFrameCheck(base);
	std::thread(LiveScaleWorker, base).detach();
	if (steps.empty()) return;
	std::thread([steps] {
		const auto start = std::chrono::steady_clock::now();
		for (const auto& [t, s]: steps) {
			std::this_thread::sleep_until(start + std::chrono::duration<double>(t));
			::printf("live render scale: t=%.0f s, scale %.7f requested\n", t, s);
			std::fflush(stdout);
			LiveRenderScale::Request(s);
		}
	}).detach();
}
} // namespace
#endif

namespace LiveRenderScale {
#if defined(KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER)
bool Active() {
	std::scoped_lock lock(g_live_mutex);
	return g_live_base != 0;
}
float StartScale() {
	std::scoped_lock lock(g_live_mutex);
	return g_live_start;
}
float GameScale() {
	std::scoped_lock lock(g_live_mutex);
	return g_live_game;
}
float Ps5Scale() {
	return kLivePs5Scale;
}
float MaxScale() {
	std::scoped_lock lock(g_live_mutex);
	return std::max(kLivePs5Scale, g_live_game);
}
float Scale() {
	std::scoped_lock lock(g_live_mutex);
	return g_live_target;
}
bool Busy() {
	std::scoped_lock lock(g_live_mutex);
	return g_live_busy || g_live_target != g_live_applied;
}
std::pair<uint32_t, uint32_t> RenderSize() {
	std::scoped_lock lock(g_live_mutex);
	if (g_live_base == 0) return {0, 0};
	const auto* size = reinterpret_cast<const volatile uint32_t*>(g_live_base + kLiveSize);
	return {size[0], size[1]};
}
bool Pssr() {
	std::scoped_lock lock(g_live_mutex);
	return g_live_base != 0 && g_live_pssr;
}
// The title takes output * scale and drops the fraction: a scale a hair under a whole size (0.3333333 for a third: the
// float is 0.33333331) gave 1279x719, a size no upscaler preset has. Such a scale is raised by the few float steps that
// reach the whole size it means, on both axes of both outputs; a scale that means a fraction stays as it is.
float SnapScale(float scale) {
	for (int i = 0; i < 16; i++) {
		bool under = false;
		for (const float axis: {3840.0f, 2160.0f, 1920.0f, 1080.0f}) {
			const float px = axis * scale;
			under = under || (std::ceil(px) - px > 0.0f && std::ceil(px) - px < 0.02f);
		}
		if (!under) break;
		scale = std::nextafter(scale, 2.0f);
	}
	return scale;
}
void Request(float scale) {
	{
		std::scoped_lock lock(g_live_mutex);
		if (g_live_base == 0 || !(scale >= 0.2f && scale <= 1.0f)) return;
		scale = std::min(SnapScale(scale), 1.0f);
		g_live_target = scale;
	}
	g_live_cv.notify_one();
}
#else
bool Active() { return false; }
float StartScale() { return 0.0f; }
float GameScale() { return 0.0f; }
float Ps5Scale() { return 0.0f; }
float MaxScale() { return 0.0f; }
float Scale() { return 0.0f; }
bool Busy() { return false; }
std::pair<uint32_t, uint32_t> RenderSize() { return {0, 0}; }
void Request(float /*scale*/) {}
bool Pssr() { return false; }
#endif
} // namespace LiveRenderScale

Program::Program() = default;

Program::~Program() = default;

static void FreeTlsBlock(ThreadLocalStorage::Block* block) {
	if (block == nullptr || block->ptr == nullptr) {
		return;
	}

	if (block->free_func != nullptr) {
		block->free_func(block->ptr);
	} else if (block->vm_alloc) {
		EXIT_IF(!Libs::LibKernel::Memory::FreeGuestMemory(reinterpret_cast<uint64_t>(block->ptr),
		                                                  block->alloc_size));
	} else {
		delete[] block->ptr;
	}

	block->ptr        = nullptr;
	block->free_func  = nullptr;
	block->vm_alloc   = false;
	block->alloc_size = 0;
}

static uint64_t AlignUp(uint64_t value, uint64_t alignment) {
	return alignment != 0 ? (value + alignment - 1) & ~(alignment - 1) : value;
}

ThreadLocalStorage::~ThreadLocalStorage() {
	for (auto& [_, block]: tlss) {
		FreeTlsBlock(&block);
	}
}

using atexit_func_t = KYTY_SYSV_ABI void (*)();
using entry_func_t  = KYTY_SYSV_ABI void (*)(EntryParams* params, atexit_func_t atexit_func);
using module_ini_fini_func_t = KYTY_SYSV_ABI int (*)(size_t args, const void* argp,
                                                     module_func_t func);

enum class BindType { Unknown, Local, Global, Weak };

struct RelocationInfo {
	bool        resolved   = false;
	BindType    bind       = BindType::Unknown;
	SymbolType  type       = SymbolType::Unknown;
	uint64_t    value      = 0;
	uint64_t    vaddr      = 0;
	uint64_t    base_vaddr = 0;
	std::string name;
	std::string dbg_name;
	bool        bind_self = false;
};

struct StubbedImportRecord {
	uint32_t    index       = 0;
	uint64_t    patch_vaddr = 0;
	uint64_t    thunk_vaddr = 0;
	std::string name;
	SymbolType  type = SymbolType::Unknown;
	BindType    bind = BindType::Unknown;
	std::string program;
	bool        called = false;
};

static std::vector<StubbedImportRecord> g_stubbed_imports;
static std::atomic_uint32_t             g_unresolved_stub_call_log_count {0};
static std::vector<uint64_t>            g_unresolved_stub_thunk_pages;
static uint64_t                         g_unresolved_stub_thunk_offset = 0;
static constexpr uint64_t               UNRESOLVED_STUB_PAGE_SIZE      = 4096;

static KYTY_SYSV_ABI uint64_t UnresolvedImportStub(uint64_t record_id);

static bool PatchGuestMemory64(uint64_t vaddr, uint64_t value) {
	auto* ptr     = reinterpret_cast<uint64_t*>(vaddr);
	bool  changed = (*ptr != value);
	std::memcpy(ptr, &value, sizeof(value));
	return changed;
}

static uint64_t AllocateUnresolvedImportThunk(uint64_t record_id) {
	constexpr uint64_t thunk_size = 34;

	if (g_unresolved_stub_thunk_pages.empty() ||
	    g_unresolved_stub_thunk_offset + thunk_size > UNRESOLVED_STUB_PAGE_SIZE) {
		auto page = Libs::LibKernel::Memory::AllocateRuntimeMemory(
		    0, UNRESOLVED_STUB_PAGE_SIZE, Common::VirtualMemory::Mode::ExecuteReadWrite,
		    "unresolved_import_thunk");
		EXIT_NOT_IMPLEMENTED(page == 0);
		g_unresolved_stub_thunk_pages.push_back(page);
		g_unresolved_stub_thunk_offset = 0;
	}

	auto* code = reinterpret_cast<uint8_t*>(g_unresolved_stub_thunk_pages.back() +
	                                        g_unresolved_stub_thunk_offset);
	g_unresolved_stub_thunk_offset += thunk_size;

	uint8_t bytes[thunk_size] = {
	    0x48, 0x83, 0xec, 0x08,               // sub rsp, 8
	    0x48, 0xbf, 0, 0, 0, 0, 0, 0, 0, 0, // mov rdi, record_id
	    0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, // mov rax, UnresolvedImportStub
	    0xff, 0xd0,                           // call rax
	    0x48, 0x83, 0xc4, 0x08,               // add rsp, 8
	    0x0f, 0x57, 0xc0,                     // xorps xmm0, xmm0
	    0xc3,                                 // ret
	};
	const auto target = reinterpret_cast<uint64_t>(UnresolvedImportStub);
	std::memcpy(bytes + 6, &record_id, sizeof(record_id));
	std::memcpy(bytes + 16, &target, sizeof(target));
	std::memcpy(code, bytes, sizeof(bytes));
	Common::VirtualMemory::FlushInstructionCache(reinterpret_cast<uint64_t>(code), thunk_size);
	return reinterpret_cast<uint64_t>(code);
}

static uint64_t RegisterStubbedImport(uint32_t index, const Program* program,
                                      const RelocationInfo& ri) {
	for (const auto& record: g_stubbed_imports) {
		if (record.patch_vaddr == ri.vaddr) {
			return record.thunk_vaddr;
		}
	}

	StubbedImportRecord record {};
	record.index       = index;
	record.patch_vaddr = ri.vaddr;
	record.name        = ri.name;
	record.type        = ri.type;
	record.bind        = ri.bind;
	record.program     = Common::PathToString(program->file_name);
	g_stubbed_imports.push_back(record);
	const auto record_id                     = g_stubbed_imports.size() - 1;
	const auto thunk                         = AllocateUnresolvedImportThunk(record_id);
	g_stubbed_imports[record_id].thunk_vaddr = thunk;
	return thunk;
}

static thread_local uint64_t t_unresolved_stub_calls = 0;

void (*g_reference_fault_hook)(uint64_t pc, uint64_t address) = nullptr;

uint64_t UnresolvedImportStubCalls() {
	return t_unresolved_stub_calls;
}

static KYTY_SYSV_ABI uint64_t UnresolvedImportStub(uint64_t record_id) {
	Common::DebugCounters::Add(Common::DebugCounters::Counter::UnresolvedImportCalls);
	t_unresolved_stub_calls++;
	if (record_id >= g_stubbed_imports.size()) {
		printf("Unresolved import stub called: <bad-record>\n");
		return 0;
	}
	auto& record = g_stubbed_imports[record_id];
	if (__atomic_exchange_n(&record.called, true, __ATOMIC_RELAXED)) {
		return 0;
	}
	const auto log_index = g_unresolved_stub_call_log_count.fetch_add(1);
	// A size query or a patch answered with 0 makes the caller work on nothing.
	const bool risky = record.name.find("GetSize") != std::string::npos ||
	                   record.name.find("QueryMemory") != std::string::npos ||
	                   record.name.find("Patch") != std::string::npos;
	printf("Unresolved import stub called%s: %s (%s)\n", risky ? " (returns 0 where the caller needs a value)" : "",
	       record.name.c_str(), record.program.c_str());
	LOGF("Unresolved import stub called [%u]: patch_vaddr=0x%016" PRIx64
	     " jmprela_index=%" PRIu32 " symbol=%s type=%s bind=%s program=%s\n",
	     log_index, record.patch_vaddr, record.index, record.name.c_str(),
	     magic_enum::enum_name(record.type), magic_enum::enum_name(record.bind),
	     record.program.c_str());
	return 0;
}

constexpr uint64_t SYSTEM_RESERVED  = 0x800000000u;
constexpr uint64_t CODE_BASE_INCR   = 0x010000000u;
constexpr uint64_t INVALID_OFFSET   = 0x040000000u;
constexpr uint64_t CODE_BASE_OFFSET = 0x100000000u;
constexpr uint64_t INVALID_MEMORY   = SYSTEM_RESERVED + INVALID_OFFSET;

static uint64_t g_desired_base_addr = SYSTEM_RESERVED + CODE_BASE_OFFSET;
static uint64_t g_invalid_memory    = 0;

static Program*              g_tls_main_program        = nullptr;
static thread_local Program* g_tls_cached_main_program = nullptr;
static thread_local uint8_t* g_tls_cached_main_tcb     = nullptr;

static KYTY_SYSV_ABI void RunEntry(uint64_t addr, EntryParams* params, atexit_func_t atexit_func,
                                   void* stack_top) {
#if defined(__x86_64__) || defined(_M_X64)
	auto* func = reinterpret_cast<entry_func_t>(addr);

	if (stack_top != nullptr) {
		const auto aligned_stack_top =
		    reinterpret_cast<uintptr_t>(stack_top) & ~static_cast<uintptr_t>(0x0f);
		const auto guest_rsp = aligned_stack_top - 2u * sizeof(uintptr_t);
		const auto guest_rbp = guest_rsp;

		auto* guest_root_frame = reinterpret_cast<uintptr_t*>(guest_rbp);
		guest_root_frame[0]    = 0;
		guest_root_frame[1]    = 0;

#if defined(__APPLE__)
		// Clang on macOS can allocate plain "r" inputs to r12/r13, which the template
		// clobbers before consuming them. Pin the inputs to registers the SysV guest
		// preserves without changing register allocation on Windows or Linux.
		register entry_func_t func_reg asm("rbx")      = func;
		register uintptr_t    guest_rsp_reg asm("r14") = guest_rsp;
		register uintptr_t    guest_rbp_reg asm("r15") = guest_rbp;
#endif

#if defined(__APPLE__)
		asm volatile(
		    "pushq %%r12\n\t"
		    "pushq %%r13\n\t"
		    "movq %%rsp, %%r12\n\t"
		    "movq %%rbp, %%r13\n\t"
		    "movq %[guest_rsp], %%rsp\n\t"
		    "movq %[guest_rbp], %%rbp\n\t"
		    "callq *%[func]\n\t"
		    "movq %%r13, %%rbp\n\t"
		    "movq %%r12, %%rsp\n\t"
		    "popq %%r13\n\t"
		    "popq %%r12\n\t"
		    :
		    : [func] "r"(func_reg), "D"(params),
		      "S"(atexit_func), [guest_rsp] "r"(guest_rsp_reg), [guest_rbp] "r"(guest_rbp_reg)
		    : "cc", "memory", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "xmm0", "xmm1", "xmm2",
		      "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11", "xmm12",
		      "xmm13", "xmm14", "xmm15");
#elif KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		// Windows stack probes use the TEB stack limits during the guest stack switch.
		// bounds, which describe the host stack and are invalid while RSP is in guest memory.
		register entry_func_t func_reg asm("rbx")     = func;
		register uintptr_t    guest_rsp_reg asm("r8") = guest_rsp;
		register uintptr_t    guest_rbp_reg asm("r9") = guest_rbp;
		asm volatile("pushq %%r12\n\t"
		             "pushq %%r13\n\t"
		             "pushq %%r14\n\t"
		             "pushq %%r15\n\t"
		             "movq %%gs:0x08, %%r14\n\t"
		             "movq %%gs:0x10, %%r15\n\t"
		             "xorq %%rcx, %%rcx\n\t"
		             "movq %%rcx, %%gs:0x08\n\t"
		             "movq %%rcx, %%gs:0x10\n\t"
		             "movq %%rsp, %%r12\n\t"
		             "movq %%rbp, %%r13\n\t"
		             "movq %[guest_rsp], %%rsp\n\t"
		             "movq %[guest_rbp], %%rbp\n\t"
		             "callq *%[func]\n\t"
		             "movq %%r13, %%rbp\n\t"
		             "movq %%r12, %%rsp\n\t"
		             "movq %%r14, %%gs:0x08\n\t"
		             "movq %%r15, %%gs:0x10\n\t"
		             "popq %%r15\n\t"
		             "popq %%r14\n\t"
		             "popq %%r13\n\t"
		             "popq %%r12\n\t"
		             : [guest_rsp] "+r"(guest_rsp_reg), [guest_rbp] "+r"(guest_rbp_reg)
		             : [func] "r"(func_reg), "D"(params), "S"(atexit_func)
		             : "cc", "memory", "rax", "rcx", "rdx", "r10", "r11", "xmm0", "xmm1", "xmm2",
		               "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11",
		               "xmm12", "xmm13", "xmm14", "xmm15");
#else
		// Clobbers prevent inputs from being allocated to r12/r13.
		asm volatile("movq %%rsp, %%r12\n\t"
		             "movq %%rbp, %%r13\n\t"
		             "movq %[guest_rsp], %%rsp\n\t"
		             "movq %[guest_rbp], %%rbp\n\t"
		             "callq *%[func]\n\t"
		             "movq %%r13, %%rbp\n\t"
		             "movq %%r12, %%rsp\n\t"
		             :
		             : [func] "r"(func), "D"(params),
		               "S"(atexit_func), [guest_rsp] "r"(guest_rsp), [guest_rbp] "r"(guest_rbp)
		             : "cc", "memory", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "r12", "r13",
		               "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8",
		               "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
#endif
		return;
	}

	uintptr_t guest_root_frame[2] = {};

#if defined(__APPLE__)
	register entry_func_t func_reg asm("rbx")      = func;
	register uintptr_t    guest_rbp_reg asm("r14") = reinterpret_cast<uintptr_t>(guest_root_frame);
#endif

#if defined(__APPLE__) || KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	asm volatile("pushq %%r12\n\t"
	             "pushq %%r13\n\t"
	             "movq %%rbp, %%r12\n\t"
	             "movq %[guest_rbp], %%rbp\n\t"
	             "callq *%[func]\n\t"
	             "movq %%r12, %%rbp\n\t"
	             "popq %%r13\n\t"
	             "popq %%r12\n\t"
	             :
#if defined(__APPLE__)
	             : [func] "r"(func_reg), "D"(params),
	               "S"(atexit_func), [guest_rbp] "r"(guest_rbp_reg)
#else
	             : [func] "r"(func), "D"(params),
	               "S"(atexit_func), [guest_rbp] "r"(guest_root_frame)
#endif
	             : "cc", "memory", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "xmm0", "xmm1",
	               "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10", "xmm11",
	               "xmm12", "xmm13", "xmm14", "xmm15");
#else
	// Keep inputs out of r12.
	asm volatile("movq %%rbp, %%r12\n\t"
	             "movq %[guest_rbp], %%rbp\n\t"
	             "callq *%[func]\n\t"
	             "movq %%r12, %%rbp\n\t"
	             :
	             : [func] "r"(func), "D"(params),
	               "S"(atexit_func), [guest_rbp] "r"(guest_root_frame)
	             : "cc", "memory", "rax", "rcx", "rdx", "r8", "r9", "r10", "r11", "r12", "xmm0",
	               "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10",
	               "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
#endif
#else
	(void)stack_top;
	reinterpret_cast<entry_func_t>(addr)(params, atexit_func);
#endif
}

#if defined(KYTY_VIRTUAL_MEMORY_ALLOCATION_TESTS)
struct MainEntryStackTestState {
	bool      called = false;
	uintptr_t rsp    = 0;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	uintptr_t teb_stack_base  = UINTPTR_MAX;
	uintptr_t teb_stack_limit = UINTPTR_MAX;
#endif
};

static KYTY_SYSV_ABI void TestMainEntryStackCallback(EntryParams* params,
                                                     atexit_func_t /*atexit_func*/) {
	auto* state = reinterpret_cast<MainEntryStackTestState*>(const_cast<char*>(params->argv[0]));
	asm volatile("pushq %%r15\n\t"
	             "pushq %%r14\n\t"
	             "popq %%r14\n\t"
	             "popq %%r15\n\t"
	             :
	             :
	             : "memory");
	asm volatile("movq %%rsp, %0" : "=r"(state->rsp) : : "memory");
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	asm volatile("movq %%gs:0x08, %0\n\t"
	             "movq %%gs:0x10, %1\n\t"
	             : "=r"(state->teb_stack_base), "=r"(state->teb_stack_limit)
	             :
	             : "memory");
#endif
	state->called = true;
}

bool TestMainEntryUsesGuestStack() {
	constexpr uint64_t stack_size = 0x10000;
	const auto         stack_base = Libs::LibKernel::Memory::AllocateRuntimeMemory(
	    0, stack_size, Common::VirtualMemory::Mode::ReadWrite, "main_entry_stack_test");
	if (stack_base == 0) {
		return false;
	}

	MainEntryStackTestState state {};
	EntryParams             params {};
	params.argv[0] = reinterpret_cast<const char*>(&state);
	std::memset(reinterpret_cast<void*>(stack_base), 0xcd, stack_size);
	auto* root_frame = reinterpret_cast<const uintptr_t*>(stack_base + stack_size) - 2;

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	uintptr_t original_teb_stack_base  = 0;
	uintptr_t original_teb_stack_limit = 0;
	asm volatile("movq %%gs:0x08, %0\n\t"
	             "movq %%gs:0x10, %1\n\t"
	             : "=r"(original_teb_stack_base), "=r"(original_teb_stack_limit)
	             :
	             : "memory");
#endif

	RunEntry(reinterpret_cast<uint64_t>(TestMainEntryStackCallback), &params, nullptr,
	         reinterpret_cast<void*>(stack_base + stack_size));

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	uintptr_t restored_teb_stack_base  = 0;
	uintptr_t restored_teb_stack_limit = 0;
	asm volatile("movq %%gs:0x08, %0\n\t"
	             "movq %%gs:0x10, %1\n\t"
	             : "=r"(restored_teb_stack_base), "=r"(restored_teb_stack_limit)
	             :
	             : "memory");
	const bool teb_ok = state.teb_stack_base == 0 && state.teb_stack_limit == 0 &&
	                    restored_teb_stack_base == original_teb_stack_base &&
	                    restored_teb_stack_limit == original_teb_stack_limit;
#else
	constexpr bool teb_ok = true;
#endif

	const bool rsp_ok  = state.rsp >= stack_base && state.rsp < stack_base + stack_size;
	const bool root_ok = root_frame[0] == 0 && root_frame[1] == 0;
	const bool freed   = Libs::LibKernel::Memory::FreeGuestMemory(stack_base, stack_size);
	return state.called && rsp_ok && root_ok && teb_ok && freed;
}

bool TestModuleRelocationUsesWritableHostMapping() {
	constexpr uint64_t page_size = 0x4000;
	constexpr uint64_t value     = 0x4b59545950415443;
	const auto         base      = Libs::LibKernel::Memory::AllocateProgramMemory(
	    0, page_size, Common::VirtualMemory::Mode::ReadWrite, "host_only_patch_test");
	if (base == 0) {
		return false;
	}
	Libs::LibKernel::Memory::SetProgramMemoryProtection(base, page_size,
	                                                    Common::VirtualMemory::Mode::Read);

	Libs::LibKernel::Memory::VirtualQueryInfo before {};
	Libs::LibKernel::Memory::VirtualQueryInfo after {};
	const bool                                before_ok =
	    Libs::LibKernel::Memory::KernelVirtualQuery(reinterpret_cast<const void*>(base), 0, &before,
	                                                sizeof(before)) == 0;
	const bool changed  = PatchGuestMemory64(base, value);
	const bool after_ok = Libs::LibKernel::Memory::KernelVirtualQuery(
	                          reinterpret_cast<const void*>(base), 0, &after, sizeof(after)) == 0;
	const bool value_ok = *reinterpret_cast<const uint64_t*>(base) == value;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	MEMORY_BASIC_INFORMATION mbi {};
	const bool               host_mode_ok =
	    VirtualQuery(reinterpret_cast<const void*>(base), &mbi, sizeof(mbi)) != 0 &&
	    mbi.Protect == PAGE_READWRITE;
#else
	constexpr bool host_mode_ok = true;
#endif
	const bool freed = Libs::LibKernel::Memory::FreeGuestMemory(base, page_size);

	return before_ok && after_ok && changed && value_ok && host_mode_ok && freed &&
	       before.protection == after.protection;
}
#endif

static uint64_t GetAlignedSize(const Elf64_Phdr* p) {
	return (p->p_align != 0 ? (p->p_memsz + (p->p_align - 1)) & ~(p->p_align - 1) : p->p_memsz);
}

static void DbgDumpSymbols(const std::string& folder, Elf64_Sym* symbols, uint64_t size,
                           const char* names) {
	auto folder_str = Common::FixDirectorySlash(folder);

	Common::File::CreateDirectories(folder_str);

	Common::File f;
	f.Create(folder_str + "symbols.txt");

	for (auto* sym = symbols;
	     reinterpret_cast<uint8_t*>(sym) < reinterpret_cast<uint8_t*>(symbols) + size; sym++) {
		f.Printf("----\n");
		f.Printf("st_name = %" PRIu32 ", %s\n", sym->st_name, names + sym->st_name);
		f.Printf("st_info = 0x%02" PRIx8 "\n", sym->st_info);
		f.Printf("st_other = 0x%02" PRIx8 "\n", sym->st_other);
		f.Printf("st_shndx = 0x%04" PRIx16 "\n", sym->st_shndx);
		f.Printf("st_value = 0x%016" PRIx64 "\n", sym->st_value);
		f.Printf("st_size = %" PRIu64 "\n", sym->st_size);
	}

	f.Close();
}

static void DbgDumpRela(const std::string& folder, Elf64_Rela* records, uint64_t size,
                        const char* /*names*/, const char* file_name) {
	auto folder_str = Common::FixDirectorySlash(folder);

	Common::File::CreateDirectories(folder_str);

	Common::File f;
	f.Create(folder_str + file_name);

	for (auto* r = records;
	     reinterpret_cast<uint8_t*>(r) < reinterpret_cast<uint8_t*>(records) + size; r++) {
		f.Printf("----\n"
		         "r_offset = 0x%016" PRIx64 "\n"
		         "r_info = 0x%016" PRIx64 "\n"
		         "r_addend = %" PRId64 "\n",
		         r->r_offset, r->r_info, r->r_addend);
	}

	f.Close();
}

static Common::VirtualMemory::Mode GetMode(Elf64_Word flags) {
	switch (flags) {
		case PF_R: return Common::VirtualMemory::Mode::Read;
		case PF_W: return Common::VirtualMemory::Mode::Write;
		case PF_R | PF_W: return Common::VirtualMemory::Mode::ReadWrite;
		case PF_X: return Common::VirtualMemory::Mode::Execute;
		case PF_X | PF_R: return Common::VirtualMemory::Mode::ExecuteRead;
		case PF_X | PF_W: return Common::VirtualMemory::Mode::ExecuteWrite;
		case PF_X | PF_W | PF_R: return Common::VirtualMemory::Mode::ExecuteReadWrite;

		default: return Common::VirtualMemory::Mode::NoAccess;
	}
}

struct GuestStackFrame {
	GuestStackFrame* next;
	uintptr_t        return_address;
};

static bool IsReadableRange(uint64_t addr, uint64_t size);

static int WalkGuestStack(uint64_t rbp, uint64_t rsp, void** stack, int capacity) {
	constexpr uintptr_t STACK_SIZE = 1024u * 1024u;
	const uintptr_t     code_start = SYSTEM_RESERVED + CODE_BASE_OFFSET;
	const uintptr_t     stack_end  = rsp + STACK_SIZE;
	if (stack == nullptr || capacity <= 0 || rsp == 0 || rbp < rsp || stack_end < rsp ||
	    g_desired_base_addr <= code_start) {
		return 0;
	}

	auto* frame = reinterpret_cast<GuestStackFrame*>(rbp);

	int depth = 0;
	while (depth < capacity) {
		const auto frame_addr = reinterpret_cast<uintptr_t>(frame);
		if (frame_addr < rsp || frame_addr > stack_end - sizeof(GuestStackFrame) ||
		    !IsReadableRange(frame_addr, sizeof(GuestStackFrame)) ||
		    frame->return_address < code_start || frame->return_address >= g_desired_base_addr) {
			break;
		}
		stack[depth++] = reinterpret_cast<void*>(frame->return_address);
		if (reinterpret_cast<uintptr_t>(frame->next) <= frame_addr) {
			break;
		}
		frame = frame->next;
	}
	return depth;
}

// Probe diagnostic ranges without raising another fault.
static bool IsReadableRange(uint64_t addr, uint64_t size) {
	if (addr == 0 || size == 0) {
		return false;
	}

	const uint64_t end = addr + size;
	if (end < addr) {
		return false;
	}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	uint64_t current = addr;
	while (current < end) {
		MEMORY_BASIC_INFORMATION mbi {};
		if (VirtualQuery(reinterpret_cast<const void*>(current), &mbi, sizeof(mbi)) == 0 ||
		    mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
			return false;
		}
		const auto region_end = reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
		if (region_end <= current) {
			return false;
		}
		current = std::min(region_end, end);
	}
#elif defined(__APPLE__)
	// Walk the Mach regions covering the range and require read permission. The fatal
	// report dumps memory behind raw register values, and a fault inside the reporter
	// re-enters the signal handler and wedges the reporting thread.
	uint64_t current = addr;
	while (current < end) {
		mach_vm_address_t              region_addr = current;
		mach_vm_size_t                 region_size = 0;
		vm_region_basic_info_data_64_t info {};
		mach_msg_type_number_t         count       = VM_REGION_BASIC_INFO_COUNT_64;
		mach_port_t                    object_name = MACH_PORT_NULL;
		if (mach_vm_region(mach_task_self(), &region_addr, &region_size, VM_REGION_BASIC_INFO_64,
		                   reinterpret_cast<vm_region_info_t>(&info), &count,
		                   &object_name) != KERN_SUCCESS ||
		    region_addr > current || (info.protection & VM_PROT_READ) == 0) {
			return false;
		}
		current = region_addr + region_size;
	}
#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX
	const auto page_size = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
	if (page_size == 0) {
		return false;
	}

	for (uint64_t current = addr; current < end;) {
		uint8_t probe = 0;

		iovec local {&probe, sizeof(probe)};
		iovec remote {reinterpret_cast<void*>(current), sizeof(probe)};

		if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) !=
		    static_cast<ssize_t>(sizeof(probe))) {
			return false;
		}

		const uint64_t next = (current & ~(page_size - 1)) + page_size;
		if (next <= current) { // wrapped at the top of the address space
			break;
		}
		current = next;
	}
#else
	(void)end;
#endif
	return true;
}

static KYTY_MS_ABI uint8_t* TlsMainGetAddr();

#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
// `mov <reg>, gs:[0]` (PatchProgram's form of the guest's fs:[0] read) on a thread whose gs base is not
// set yet: the base becomes the thread's TCB, whose first qword points to itself, and the read runs again.
static bool SetGuestThreadPointer(const Common::HostException::ExceptionInfo& info) {
	if (info.type != Common::HostException::ExceptionType::AccessViolation || g_tls_main_program == nullptr) {
		return false;
	}
	const auto* code = reinterpret_cast<const uint8_t*>(info.exception_address);
	if (!g_tls_main_program->elf || info.exception_address < g_tls_main_program->base_vaddr ||
	    info.exception_address >= g_tls_main_program->base_vaddr + g_tls_main_program->base_size_aligned) {
		return false;
	}
	// The fault address is the instruction's first byte: operand-size prefixes a compiler pads the read with
	// (66 66 66 64 48 8b 04 25 ...) come before the segment prefix.
	for (int i = 0; i < 4 && code[0] == 0x66; i++) {
		code++;
	}
	if (code[0] != 0x65 || (code[1] != 0x48 && code[1] != 0x4C) || code[2] != 0x8B || (code[3] & 0xc7u) != 0x04u ||
	    code[4] != 0x25 || (code[5] | code[6] | code[7] | code[8]) != 0) {
		return false;
	}
	uint64_t base = 0;
	if (syscall(SYS_arch_prctl, ARCH_GET_GS, &base) != 0 || base != 0) {
		return false;
	}
	return syscall(SYS_arch_prctl, ARCH_SET_GS, reinterpret_cast<uint64_t>(TlsMainGetAddr())) == 0;
}
#endif

static bool KytyExceptionHandler(const Common::HostException::ExceptionInfo& exception_info) {
	const auto* info = &exception_info;
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && defined(__x86_64__)
	if (DemonsScreamRecovery::TryRecoverDemonsScreamAssert(info)) return true;
#endif

#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
	if (SetGuestThreadPointer(*info)) {
		return true;
	}
#endif

	if (info->type == Common::HostException::ExceptionType::IllegalInstruction &&
	    Loader::X64InstructionEmulator::TryEmulate(info->native_context)) {
		Common::DebugCounters::Add(Common::DebugCounters::Counter::EmulatedInstructions);
		return true;
	}

	// A general-protection SIGSEGV (Linux reports the vector) has no fault address or access type,
	// so none of the page-fault layers below can claim it; it still gets the guest report.
	const bool general_protection =
	    info->type == Common::HostException::ExceptionType::AccessViolation &&
	    info->trap_number == 13;

	// `int 0x41` (cd 41) is how some PS5 titles (RAGE's among them) raise a fatal assert. User mode
	// reaches the kernel-only vector as #GP with error code (0x41 << 3) | 2 = 0x20a.
	const bool guest_int41 = general_protection && IsReadableRange(info->exception_address, 2) &&
	                         reinterpret_cast<const uint8_t*>(info->exception_address)[0] == 0xcd &&
	                         reinterpret_cast<const uint8_t*>(info->exception_address)[1] == 0x41;

	if (info->type == Common::HostException::ExceptionType::AccessViolation &&
	    !general_protection) {
		using CoreAccess = Common::HostException::AccessViolationType;
		using GpuAccess  = Libs::Graphics::PageFaultAccess;
		GpuAccess access;
		switch (info->access_violation_type) {
			case CoreAccess::Read: access = GpuAccess::Read; break;
			case CoreAccess::Write: access = GpuAccess::Write; break;
			case CoreAccess::Execute: access = GpuAccess::Execute; break;
			case CoreAccess::Unknown: return false;
		}
		// KYTY_LOD_STATS_TRAP: who reads the texture LOD statistics Kyty writes for GET_LOD_STATS.
		if (Libs::Graphics::NativeGpu::LodStatsTrapFault(info->access_violation_vaddr, info->exception_address,
		                                                 access == GpuAccess::Write, info->native_context)) {
			return true;
		}
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
		// KYTY_CMD_TRAP: CPU writes to guest command memory, traced (diagnostics).
		if (Libs::Graphics::NativeGpu::CmdTrapFault(info->access_violation_vaddr, info->exception_address,
		                                            access == GpuAccess::Write, info->native_context)) {
			return true;
		}
#endif
		if (Libs::LibKernel::Memory::HandleGpuFault(access, info->access_violation_vaddr)) {
			Common::DebugCounters::Add(Common::DebugCounters::Counter::GpuFaults);
			return true;
		}
		if (const auto length =
		        Libs::Graphics::ShaderRecompiler::IR::SrtWalkerLoadLength(info->exception_address)) {
			Loader::X64InstructionEmulator::SkipLoad(info->native_context, length);
			return true;
		}
		// A guest range briefly unmapped while the emulator replaced its mapping: wait until it
		// is mapped again and retry the access. A retry that then hits GPU tracking comes back
		// here and is resolved above.
		const auto transient =
		    Libs::LibKernel::Memory::WaitForTransientUnmap(info->access_violation_vaddr);
		if (transient != 0 && Libs::LibKernel::Memory::RetryTransientUnmapFault(
		                          info->access_violation_vaddr, transient)) {
			return true;
		}
	}
	// A reference library call that faults goes back to its caller (does not return otherwise).
	if (g_reference_fault_hook != nullptr) {
		g_reference_fault_hook(info->exception_address, info->access_violation_vaddr);
	}
	// Report whatever guest context can be read safely before terminating: which guest thread
	// faulted, the register file, the faulting code bytes and the top of its stack.
	{
		char thread_name[64] = "(host thread)";
		if (auto self = Libs::LibKernel::PthreadSelfOrNull(); self != nullptr) {
			if (Libs::LibKernel::PthreadGetname(self, thread_name) != 0) {
				std::snprintf(thread_name, sizeof(thread_name), "(unnamed guest thread)");
			}
		}
		std::printf("--- Guest fault context ---\n");
		std::printf("thread: %s\n", thread_name);
		if (info->trap_number >= 0) {
			std::printf("trap: %" PRId64 "%s, error code 0x%" PRIx64 "\n", info->trap_number,
			            info->trap_number == 14   ? " (page fault)"
			            : info->trap_number == 13 ? " (general protection)"
			                                      : "",
			            info->error_code);
		}
		if (guest_int41) {
			std::printf("guest fatal assert (int 0x41) at pc 0x%016" PRIx64
			            ": the title stopped itself; this is not an emulator memory fault\n",
			            info->exception_address);
		}
		std::printf("rax=%016" PRIx64 " rbx=%016" PRIx64 " rcx=%016" PRIx64 " rdx=%016" PRIx64 "\n"
		            "rsi=%016" PRIx64 " rdi=%016" PRIx64 " rbp=%016" PRIx64 " rsp=%016" PRIx64 "\n"
		            "r8 =%016" PRIx64 " r9 =%016" PRIx64 " r10=%016" PRIx64 " r11=%016" PRIx64 "\n"
		            "r12=%016" PRIx64 " r13=%016" PRIx64 " r14=%016" PRIx64 " r15=%016" PRIx64 "\n",
		            info->rax, info->rbx, info->rcx, info->rdx, info->rsi, info->rdi, info->rbp,
		            info->rsp, info->r8, info->r9, info->r10, info->r11, info->r12, info->r13,
		            info->r14, info->r15);
		if (IsReadableRange(info->exception_address - 48, 96)) {
			const auto* code = reinterpret_cast<const uint8_t*>(info->exception_address - 48);
			std::printf("code (pc-48 .. pc+48, fault at byte 48):");
			for (int i = 0; i < 96; i++) {
				std::printf("%s%02x", (i % 16 == 0) ? "\n " : " ", code[i]);
			}
			std::printf("\n");
		}
		if (IsReadableRange(info->rsp, 32 * sizeof(uint64_t))) {
			const auto* stack = reinterpret_cast<const uint64_t*>(info->rsp);
			std::printf("stack:");
			for (int i = 0; i < 32; i++) {
				std::printf("%s %016" PRIx64, (i % 4 == 0) ? "\n " : "", stack[i]);
			}
			std::printf("\n");
		}
		// Guest return addresses along the rbp chain. Lock-free on purpose (FindProgramByAddr takes
		// the linker mutex): only the main program is named, as eboot+<ELF vaddr>.
		{
			void*       guest_frames[32];
			const int   depth        = WalkGuestStack(info->rbp, info->rsp, guest_frames,
			                                          static_cast<int>(std::size(guest_frames)));
			const auto* main_program = g_tls_main_program;
			std::printf("guest frames (rbp chain, %d):\n", depth);
			for (int i = 0; i < depth; i++) {
				const auto addr = reinterpret_cast<uint64_t>(guest_frames[i]);
				if (main_program != nullptr && addr >= main_program->base_vaddr &&
				    addr < main_program->base_vaddr + main_program->base_size_aligned) {
					std::printf("  [%2d] %016" PRIx64 " eboot+0x%" PRIx64 "\n", i, addr,
					            addr - main_program->base_vaddr);
				} else {
					std::printf("  [%2d] %016" PRIx64 "\n", i, addr);
				}
			}
		}
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
		// Host frames as module+offset, so a crash in emulator code can be symbolized afterwards
		// (llvm-symbolizer --obj=kyty_emulator 0xOFFSET) without knowing the PIE load base.
		auto print_frame = [](const char* what, uint64_t addr) {
			Dl_info dl {};
			if (dladdr(reinterpret_cast<void*>(addr), &dl) != 0 && dl.dli_fname != nullptr) {
				std::printf("  %s %016" PRIx64 " %s+0x%" PRIx64 "%s%s\n", what, addr, dl.dli_fname,
				            addr - reinterpret_cast<uint64_t>(dl.dli_fbase), dl.dli_sname != nullptr ? " " : "",
				            dl.dli_sname != nullptr ? dl.dli_sname : "");
			} else {
				std::printf("  %s %016" PRIx64 " (no module)\n", what, addr);
			}
		};
		std::printf("host frames:\n");
		print_frame("pc   ", info->exception_address);
		void*     frames[32];
		const int count = backtrace(frames, 32);
		for (int i = 0; i < count; i++) {
			print_frame("frame", reinterpret_cast<uint64_t>(frames[i]));
		}
#endif
		std::fflush(stdout);
	}
	EXIT("Unhandled host exception: type=%u code=%u pc=0x%016" PRIx64
	     " access=%u address=0x%016" PRIx64 "\n",
	     static_cast<unsigned>(info->type), info->native_code, info->exception_address,
	     static_cast<unsigned>(info->access_violation_type), info->access_violation_vaddr);
}

static void EncodeId64(uint16_t in_id, std::string* out_id) {
	static const char* str = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
	if (in_id < 0x40u) {
		*out_id += str[in_id];
	} else {
		if (in_id < 0x1000u) {
			*out_id += str[static_cast<uint16_t>(in_id >> 6u) & 0x3fu];
			*out_id += str[in_id & 0x3fu];
		} else {
			*out_id += str[static_cast<uint16_t>(in_id >> 12u) & 0x3fu];
			*out_id += str[static_cast<uint16_t>(in_id >> 6u) & 0x3fu];
			*out_id += str[in_id & 0x3fu];
		}
	}
}

template <class T>
static void GetDynDataOs(Elf64* elf, T* out, Elf64_Sxword tag) {
	if (const auto* dyn = elf->GetDynValue(tag); dyn != nullptr) {
		*out = elf->GetDynamicData<T>(dyn->d_un.d_ptr);
	}
}

template <class T>
static void GetDynData(Elf64* elf, uint64_t base_vaddr, T* out, Elf64_Sxword tag) {
	if (const auto* dyn = elf->GetDynValue(tag); dyn != nullptr) {
		*out = reinterpret_cast<T>(base_vaddr + dyn->d_un.d_ptr);
	}
}

template <class T>
static void GetDynValue(Elf64* elf, T* out, Elf64_Sxword tag) {
	if (const auto* dyn = elf->GetDynValue(tag); dyn != nullptr) {
		*out = dyn->d_un.d_val;
	}
}

template <class T>
static void GetDynValues(Elf64* elf, T* out, Elf64_Sxword tag) {
	for (const auto* dyn: elf->GetDynList(tag)) {
		out->push_back(dyn->d_un.d_val);
	}
}

template <class T>
static void GetDynPtr(Elf64* elf, T* out, Elf64_Sxword tag) {
	if (const auto* dyn = elf->GetDynValue(tag); dyn != nullptr) {
		*out = dyn->d_un.d_ptr;
	}
}

static void KYTY_SYSV_ABI ProgramExitHandler() {
	Common::Singleton<RuntimeLinker>::Instance()->StopAllModules();

	LOGF("exit!!!\n");
}

template <class T>
static void GetDynModules(Elf64* elf, T* out, const char* names, Elf64_Sxword tag) {
	std::vector<uint64_t> needed_modules;
	GetDynValues(elf, &needed_modules, tag);
	for (auto need: needed_modules) {
		ModuleId id {};
		// id.id            = static_cast<int>((need >> 48u) & 0xffffu);
		EncodeId64(static_cast<uint16_t>((need >> 48u) & 0xffffu), &id.id);
		id.version_major = static_cast<int>((need >> 40u) & 0xffu);
		id.version_minor = static_cast<int>((need >> 32u) & 0xffu);
		id.name          = names + (need & 0xffffffff);
		out->push_back(id);
	}
}

template <class T>
static void GetDynLibs(Elf64* elf, T* out, const char* names, Elf64_Sxword tag) {
	std::vector<uint64_t> needed_modules;
	GetDynValues(elf, &needed_modules, tag);
	for (auto need: needed_modules) {
		LibraryId id {};
		// id.id      = static_cast<int>((need >> 48u) & 0xffffu);
		EncodeId64(static_cast<uint16_t>((need >> 48u) & 0xffffu), &id.id);
		id.version = static_cast<int>((need >> 32u) & 0xffffu);
		id.name    = names + (need & 0xffffffff);
		out->push_back(id);
	}
}

static RelocationInfo GetRelocationInfo(Elf64_Rela* r, Program* program) {
	KYTY_PROFILER_FUNCTION();

	RelocationInfo ret;
	// SymbolRecord   sr {};

	auto         type    = r->GetType();
	auto         symbol  = r->GetSymbol();
	Elf64_Sxword addend  = r->r_addend;
	auto*        symbols = program->dynamic_info->symbol_table;
	auto*        names   = program->dynamic_info->str_table;
	ret.base_vaddr       = program->base_vaddr;
	ret.vaddr            = ret.base_vaddr + r->r_offset;
	ret.bind_self        = false;

	switch (type) {
		case R_X86_64_GLOB_DAT:
		case R_X86_64_JUMP_SLOT: addend = 0; [[fallthrough]];
		case R_X86_64_64: {
			auto         sym          = symbols[symbol];
			auto         bind         = sym.GetBind();
			auto         sym_type     = sym.GetType();
			uint64_t     symbol_vaddr = 0;
			SymbolRecord sr {};
			switch (sym_type) {
				case STT_NOTYPE: ret.type = SymbolType::NoType; break;
				case STT_FUNC: ret.type = SymbolType::Func; break;
				case STT_OBJECT: ret.type = SymbolType::Object; break;
				default: EXIT("unknown symbol type: %d\n", (int)sym_type);
			}
			switch (bind) {
				case STB_LOCAL:
					symbol_vaddr = ret.base_vaddr + sym.st_value;
					ret.bind     = BindType::Local;
					break;
				case STB_GLOBAL: ret.bind = BindType::Global; [[fallthrough]];
				case STB_WEAK: {
					ret.bind = (ret.bind == BindType::Unknown ? BindType::Weak : ret.bind);
					ret.name = names + sym.st_name;
					program->rt->Resolve(ret.name, ret.type, program, &sr, &ret.bind_self);
					symbol_vaddr = sr.vaddr;
				} break;
				default: EXIT("unknown bind: %d\n", (int)bind);
			}
			ret.resolved = (symbol_vaddr != 0);
			ret.value    = (ret.resolved ? symbol_vaddr + addend : 0);
			ret.name     = sr.name;
			ret.dbg_name = sr.dbg_name;
		} break;
		case R_X86_64_RELATIVE:
			ret.value    = ret.base_vaddr + addend;
			ret.resolved = true;
			break;
		case R_X86_64_DTPMOD64:
			ret.value    = reinterpret_cast<uint64_t>(program);
			ret.resolved = true;
			ret.type     = SymbolType::TlsModule;
			ret.bind     = BindType::Local;
			ret.dbg_name = Common::PathToString(program->file_name);
			break;
		default: EXIT("unknown type: %d\n", (int)type);
	}

	return ret;
}

static bool RelocateRecord(uint32_t index, Elf64_Rela* r, Program* program, bool jmprela_table) {
	KYTY_PROFILER_FUNCTION();

	const auto ri      = GetRelocationInfo(r, program);
	auto       value   = ri.value;
	bool       stubbed = false;
	if (!ri.resolved) {
		const bool weak = ri.bind == BindType::Weak || !program->fail_if_global_not_resolved;
		if (!weak) {
			LOGF("Stubbed: %s\n",
			     fmt::format("[{:016x}] <- {:016x}, {}, {}, {}, {}", ri.vaddr, ri.value, ri.name,
			                 magic_enum::enum_name(ri.type), magic_enum::enum_name(ri.bind),
			                 ri.dbg_name).c_str());
		}
		if (ri.type == SymbolType::Object) {
			value = g_invalid_memory;
		} else {
			value   = RegisterStubbedImport(index, program, ri);
			stubbed = true;
		}
	}

	const bool patched = PatchGuestMemory64(ri.vaddr, value);
	// KYTY_LOG_UNRESOLVED=1: every import left to a stub, on the console, to see what a title needs at once.
	static const bool log_unresolved = [] {
		const char* v = std::getenv("KYTY_LOG_UNRESOLVED");
		return v != nullptr && v[0] == '1';
	}();
	if (patched && stubbed && log_unresolved) {
		printf("Unresolved import: %s\n", ri.name.c_str());
	}
	if (patched && stubbed) {
		LOGF("Relocate: unresolved %s import patched to stub [%u] [%016" PRIx64 "] <- %016" PRIx64
		     ", %s, %s, %s, %s\n",
		     jmprela_table ? "PLT" : "non-PLT", index, ri.vaddr, value, ri.name.c_str(),
		     magic_enum::enum_name(ri.type), magic_enum::enum_name(ri.bind),
		     Common::PathToString(program->file_name).c_str());
	}

	if (program->dbg_print_reloc && patched && !ri.bind_self &&
	    (ri.bind == BindType::Global || ri.bind == BindType::Weak ||
	     ri.type == SymbolType::TlsModule)) {
		LOGF("Relocate: %s\n",
		     fmt::format("[{:016x}] <- {:016x}, {}, {}, {}, {}", ri.vaddr, ri.value, ri.name,
		                 magic_enum::enum_name(ri.type), magic_enum::enum_name(ri.bind),
		                 ri.dbg_name).c_str());
	}
	return ri.resolved;
}

static void ForEachRelocation(Program* program, auto&& func) {
	const auto& info = *program->dynamic_info;
	for (uint32_t i = 0; i < info.rela_table_total_size / sizeof(Elf64_Rela); ++i) {
		func(info.rela_table + i, i, false);
	}
	for (uint32_t i = 0; i < info.jmprela_table_size / sizeof(Elf64_Rela); ++i) {
		func(info.jmprela_table + i, i, true);
	}
}

static KYTY_MS_ABI uint8_t* TlsMainGetAddr() {
	EXIT_IF(g_tls_main_program == nullptr);

	if (g_tls_cached_main_program == g_tls_main_program && g_tls_cached_main_tcb != nullptr) {
		return g_tls_cached_main_tcb;
	}

	g_tls_cached_main_program = g_tls_main_program;
	g_tls_cached_main_tcb =
	    RuntimeLinker::TlsGetAddr(g_tls_main_program) + g_tls_main_program->tls.tcb_offset;
	return g_tls_cached_main_tcb;
}

static KYTY_SYSV_ABI void GuestFatalTrap(uint32_t code, uint64_t site) {
	static std::atomic_uint32_t logged {0};
	if (logged.fetch_add(1) < 64) {
		char thread_name[64] = "(host thread)";
		if (auto self = Libs::LibKernel::PthreadSelfOrNull(); self != nullptr) {
			if (Libs::LibKernel::PthreadGetname(self, thread_name) != 0) {
				std::snprintf(thread_name, sizeof(thread_name), "(unnamed guest thread)");
			}
		}
		std::printf("Guest fatal trap 0x%08" PRIx32 " at 0x%016" PRIx64 " on %s: continuing\n", code, site, thread_name);
		LOGF("Guest fatal trap 0x%08" PRIx32 " at 0x%016" PRIx64 " on %s: continuing\n", code, site, thread_name);
	}
}

// Stands in for a guest's `mov fs:[0x28], code; int 0x45`: logs the code and leaves the function, which
// keeps its frame pointer in rbp.
static uint64_t AllocateFatalTrapThunk(uint32_t code, uint64_t site) {
	constexpr uint64_t thunk_size = 41;

	if (g_unresolved_stub_thunk_pages.empty() ||
	    g_unresolved_stub_thunk_offset + thunk_size > UNRESOLVED_STUB_PAGE_SIZE) {
		auto page = Libs::LibKernel::Memory::AllocateRuntimeMemory(
		    0, UNRESOLVED_STUB_PAGE_SIZE, Common::VirtualMemory::Mode::ExecuteReadWrite,
		    "unresolved_import_thunk");
		EXIT_NOT_IMPLEMENTED(page == 0);
		g_unresolved_stub_thunk_pages.push_back(page);
		g_unresolved_stub_thunk_offset = 0;
	}

	auto* thunk = reinterpret_cast<uint8_t*>(g_unresolved_stub_thunk_pages.back() +
	                                         g_unresolved_stub_thunk_offset);
	g_unresolved_stub_thunk_offset += thunk_size;

	uint8_t bytes[thunk_size] = {
	    0x53,                                 // push rbx
	    0x48, 0x89, 0xe3,                     // mov rbx, rsp
	    0x48, 0x83, 0xe4, 0xf0,               // and rsp, -16
	    0xbf, 0, 0, 0, 0,                     // mov edi, code
	    0x48, 0xbe, 0, 0, 0, 0, 0, 0, 0, 0, // mov rsi, site
	    0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, // mov rax, GuestFatalTrap
	    0xff, 0xd0,                           // call rax
	    0x48, 0x89, 0xdc,                     // mov rsp, rbx
	    0x5b,                                 // pop rbx
	    0x5d,                                 // pop rbp
	    0xc3,                                 // ret
	};
	const auto target = reinterpret_cast<uint64_t>(GuestFatalTrap);
	std::memcpy(bytes + 9, &code, sizeof(code));
	std::memcpy(bytes + 15, &site, sizeof(site));
	std::memcpy(bytes + 25, &target, sizeof(target));
	std::memcpy(thunk, bytes, sizeof(bytes));
	Common::VirtualMemory::FlushInstructionCache(reinterpret_cast<uint64_t>(thunk), thunk_size);
	return reinterpret_cast<uint64_t>(thunk);
}

static void PatchProgram(Program* program, uint64_t address, uint64_t size) {
	EXIT_IF(program == nullptr);
	EXIT_IF(program->elf == nullptr);

	if (size >= 12) {
		// Replace guest stack-canary/errno stores through fs:[0x28] with nops.
		// Windows x64 cannot host guest FS directly, and an unpatched shared-library access faults
		// at address 0x28.
		const uint8_t fs_store_pattern[8] = {0x64, 0xc7, 0x04, 0x25, 0x28, 0x00, 0x00, 0x00};
		auto*         start_ptr           = reinterpret_cast<uint8_t*>(address);
		auto*         end_ptr             = start_ptr + size - 12;

		for (auto* ptr = start_ptr; ptr <= end_ptr; ptr++) {
			if (memcmp(ptr, fs_store_pattern, sizeof(fs_store_pattern)) == 0) {
				LOGF("Patch fs:[0x28] store at addr: [%016" PRIx64 "]\n",
				     reinterpret_cast<uint64_t>(ptr));
				if (ptr + 16 < start_ptr + size && ptr[12] == 0xcd && ptr[13] == 0x45 &&
				    ptr[14] == 0x90 && ptr[15] == 0x0f && ptr[16] == 0x0b) {
					uint32_t code = 0;
					std::memcpy(&code, ptr + 8, sizeof(code));
					const uint64_t thunk = AllocateFatalTrapThunk(code, reinterpret_cast<uint64_t>(ptr));
					ptr[0] = 0x48; // mov rax, thunk
					ptr[1] = 0xb8;
					std::memcpy(ptr + 2, &thunk, sizeof(thunk));
					ptr[10] = 0xff; // jmp rax
					ptr[11] = 0xe0;
					std::memset(ptr + 12, 0x90, 5);
				} else {
					std::memset(ptr, 0x90, 12);
				}
			}
		}
	}

#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
	// mov <reg>, qword ptr fs:[0] -> mov <reg>, qword ptr gs:[0]: the gs base is the guest thread's TCB
	// (SetGuestThreadPointer). The instruction stays what it was: a call in its place would push its return
	// address into the red zone a leaf function keeps its locals in.
	if (!program->elf->IsShared() && program->tls.handler_vaddr != 0 && size >= 9) {
		auto* start_ptr = reinterpret_cast<uint8_t*>(address);
		auto* end_ptr   = start_ptr + size - 9;
		for (auto* ptr = start_ptr; ptr <= end_ptr; ptr++) {
			if (ptr[0] == 0x64 && (ptr[1] == 0x48 || ptr[1] == 0x4C) && ptr[2] == 0x8B && (ptr[3] & 0xc7u) == 0x04u &&
			    ptr[4] == 0x25 && (ptr[5] | ptr[6] | ptr[7] | ptr[8]) == 0) {
				EXIT_NOT_IMPLEMENTED(((ptr[3] >> 3u) & 7u) == 4u && ptr[1] == 0x48); // rsp
				ptr[0] = 0x65;
				ptr += 8;
			}
		}
	}
#else
	if (!program->elf->IsShared() && program->tls.handler_vaddr != 0 &&
	    size >= Jit::Call9::GetSize()) {
		// Replace:
		//   66 66 66
		//   mov <reg>, qword ptr fs:[0x00]
		// with:
		//   call <handler>
		//   mov <reg>,rax
		//   nop ...
		// <reg> is any of rax..rdi (REX.W) or r8..r15 (REX.WR); rsp never holds the thread pointer.
		const uint8_t zero_displacement[4] = {};

		EXIT_IF(Jit::Call9::GetSize() != 9);

		auto* start_ptr = reinterpret_cast<uint8_t*>(address);
		auto* end_ptr   = start_ptr + size - Jit::Call9::GetSize();

		for (auto* ptr = start_ptr; ptr <= end_ptr; ptr++) {
			auto*  inst_ptr     = ptr;
			size_t prefix_count = 0;
			while (prefix_count < 3 && inst_ptr < start_ptr + size && *inst_ptr == 0x66) {
				inst_ptr++;
				prefix_count++;
			}

			if (inst_ptr + Jit::Call9::GetSize() > start_ptr + size) {
				break;
			}

			const uint8_t rex   = inst_ptr[1];
			const uint8_t modrm = inst_ptr[3];
			if (inst_ptr[0] == 0x64 && (rex == 0x48 || rex == 0x4C) && inst_ptr[2] == 0x8B &&
			    (modrm & 0xc7u) == 0x04u && inst_ptr[4] == 0x25 &&
			    memcmp(inst_ptr + 5, zero_displacement, sizeof(zero_displacement)) == 0) {
				LOGF("Patch tls at addr: [%016" PRIx64 "]\n", reinterpret_cast<uint64_t>(inst_ptr));

				const auto reg = ((modrm >> 3u) & 7u) | ((rex & 0x04u) << 1u);
				EXIT_NOT_IMPLEMENTED(reg == 4u);

				// A raw scan can encounter a 0x66 in the preceding instruction, so do not
				// overwrite it. Call9 starts with REX.W to neutralize genuine 0x66
				// prefixes on AMD processors (before it could turn E8 into callw 16bit).
				auto* code = new (inst_ptr) Jit::Call9;
				code->SetFunc(reg == 0
				                  ? program->tls.handler_vaddr
				                  : program->tls.handler_vaddr + Jit::TlsRegStub::GetOffset(reg));
				ptr += prefix_count + Jit::Call9::GetSize() - 1;
			}
		}
	}
#endif
}

uint64_t RuntimeLinker::GetEntry() {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (const auto* p: m_programs) {
		if (p->elf != nullptr && !p->elf->IsShared()) {
			return p->elf->GetEntry() + p->base_vaddr;
		}
	}
	return 0;
}

uint64_t RuntimeLinker::GetProcParam() {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (const auto* p: m_programs) {
		if (p->elf != nullptr && !p->elf->IsShared()) {
			return p->proc_param_vaddr;
		}
	}
	return 0;
}

void RuntimeLinker::DbgDump(const std::string& folder) {
	KYTY_PROFILER_FUNCTION();

	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (const auto* p: m_programs) {
		auto folder_str = Common::FixDirectorySlash(folder);
		folder_str += Common::FilenameWithoutDirectory(Common::PathToGenericString(p->file_name));

		EXIT_IF(p->elf == nullptr);

		p->elf->DbgDump(folder_str);

		if (p->dynamic_info != nullptr) {
			EXIT_NOT_IMPLEMENTED(p->dynamic_info->symbol_table_entry_size != 0 &&
			                     p->dynamic_info->symbol_table_entry_size != sizeof(Elf64_Sym));
			EXIT_NOT_IMPLEMENTED(p->dynamic_info->rela_table_entry_size != 0 &&
			                     p->dynamic_info->rela_table_entry_size != sizeof(Elf64_Rela));
			// EXIT_NOT_IMPLEMENTED(p->dynamic_info->jmprela_table == nullptr);
			// EXIT_NOT_IMPLEMENTED(p->dynamic_info->rela_table == nullptr);
			// EXIT_NOT_IMPLEMENTED(p->dynamic_info->symbol_table == nullptr);

			if (p->dynamic_info->symbol_table != nullptr) {
				DbgDumpSymbols(folder_str, p->dynamic_info->symbol_table,
				               p->dynamic_info->symbol_table_total_size,
				               p->dynamic_info->str_table);
			}
			if (p->dynamic_info->jmprela_table != nullptr) {
				DbgDumpRela(folder_str, p->dynamic_info->jmprela_table,
				            p->dynamic_info->jmprela_table_size, p->dynamic_info->str_table,
				            "jmprela_table.txt");
			}
			if (p->dynamic_info->rela_table != nullptr) {
				DbgDumpRela(folder_str, p->dynamic_info->rela_table,
				            p->dynamic_info->rela_table_total_size, p->dynamic_info->str_table,
				            "rela_table.txt");
			}
		}

		if (p->export_symbols != nullptr) {
			p->export_symbols->DbgDump(folder_str, "export_symbols.txt");
		}
		if (p->import_symbols != nullptr) {
			p->import_symbols->DbgDump(folder_str, "import_symbols.txt");
		}
	}
}

void RuntimeLinker::RelocateAll() {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (auto* p: m_programs) {
		Relocate(p);
	}
}

void RuntimeLinker::RelocateProgram(Program* program) {
	Common::LockGuard lock(m_mutex);

	EXIT_IF(program == nullptr);
	EXIT_IF(std::find(m_programs.begin(), m_programs.end(), program) == m_programs.end());

	RelocateAll();
	if (!GamePatch::ApplyPending(program)) {
		EXIT("Failed to apply pending game cheat\n");
	}
}

void RuntimeLinker::UnloadProgram(Program* program) {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	auto it = std::find(m_programs.begin(), m_programs.end(), program);
	EXIT_IF(it == m_programs.end());
	m_programs.erase(it);
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
	if (Libs::Graphics::NativeGpu::BlackboxOn()) { // KYTY_BLACKBOX=1: the manifest's module table
		Libs::Graphics::NativeGpu::BlackboxNoteModule(program->file_name.filename().string().c_str(), program->base_vaddr,
		                                              program->mapped_size, false);
	}
#endif

	for (auto* importer: m_programs) {
		const auto& info = *importer->dynamic_info;
		const auto rela_count =
		    static_cast<uint32_t>(info.rela_table_total_size / sizeof(Elf64_Rela));
		ForEachRelocation(importer, [&](Elf64_Rela* r, uint32_t index, bool jmprela) {
			const auto bit_index = (jmprela ? rela_count : 0) + index;
			auto&      bits      = importer->rela_bits[bit_index >> 3u];
			const auto mask      = 1u << (bit_index & 7u);
			const auto type      = r->GetType();
			if ((bits & mask) == 0 || (type != R_X86_64_64 && type != R_X86_64_GLOB_DAT &&
			                           type != R_X86_64_JUMP_SLOT)) {
				return;
			}
			const auto& symbol = info.symbol_table[r->GetSymbol()];
			if (symbol.GetBind() != STB_GLOBAL && symbol.GetBind() != STB_WEAK) {
				return;
			}
			const auto value =
			    *reinterpret_cast<const uint64_t*>(importer->base_vaddr + r->r_offset);
			const auto address = value - (type == R_X86_64_64 ? r->r_addend : 0);
			if (address < program->base_vaddr ||
			    address >= program->base_vaddr + program->mapped_size) {
				return;
			}
			SymbolType symbol_type;
			switch (symbol.GetType()) {
				case STT_NOTYPE: symbol_type = SymbolType::NoType; break;
				case STT_FUNC: symbol_type = SymbolType::Func; break;
				case STT_OBJECT: symbol_type = SymbolType::Object; break;
				default: return;
			}
			const std::string name = info.str_table + symbol.st_name;
			if (program->export_symbols->FindByNid(name.substr(0, name.find('#')), symbol_type,
			                                       address) != nullptr) {
				bits &= ~mask;
				if (RelocateRecord(index, r, importer, jmprela)) {
					bits |= mask;
				}
			}
		});
	}
	DeleteProgram(program);
}

RuntimeLinker::RuntimeLinker(): m_symbols(std::make_unique<SymbolDatabase>()) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
}

RuntimeLinker::~RuntimeLinker() {
	Clear();
}

Program* RuntimeLinker::LoadProgram(const std::filesystem::path& elf_name) {
	KYTY_PROFILER_FUNCTION();

	Common::LockGuard lock(m_mutex);

	static int32_t id_seq = 0;

	LOGF("Loading: %s\n", Common::PathToString(elf_name).c_str());

	auto  program_owner = std::make_unique<Program>();
	auto* program       = program_owner.get();

	program->rt        = this;
	program->file_name = elf_name;
	program->unique_id = ++id_seq;

	program->elf = std::make_unique<Elf64>();
	program->elf->Open(elf_name);

	if (program->elf->IsValid()) {
		LoadProgramToMemory(program);
		ParseProgramDynamicInfo(program);
		CreateSymbolDatabase(program);
	} else {
		EXIT("elf is not valid: %s\n", Common::PathToString(elf_name).c_str());
	}

	m_programs.push_back(program_owner.release());
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
	// KYTY_BLACKBOX=1: title code is anonymous memory, so the black box's manifest names each module (off: one branch).
	if (Libs::Graphics::NativeGpu::BlackboxOn()) {
		Libs::Graphics::NativeGpu::BlackboxNoteModule(program->file_name.filename().string().c_str(), program->base_vaddr,
		                                              program->mapped_size, true);
	}
#endif

	if (!program->elf->IsShared()) {
		program->fail_if_global_not_resolved = false;
		Libs::LibKernel::SetProgName(elf_name.filename().string());
	}

	if (Common::ToLower(Common::DirectoryWithoutFilename(Common::PathToGenericString(elf_name)))
	        .ends_with("_module/")) {
		program->fail_if_global_not_resolved = false;
	}

	return program;
}

std::vector<Program*> RuntimeLinker::LoadReferencePrograms(const std::vector<std::filesystem::path>& elf_names) {
	std::vector<Program*> programs;
	{
		Common::LockGuard lock(m_mutex);
		for (const auto& name: elf_names) {
			auto* program                        = LoadProgram(name);
			program->reference_only              = true;
			program->fail_if_global_not_resolved = false;
			programs.push_back(program);
		}
	}
	// All loaded before any is relocated, so they resolve against each other.
	for (auto* program: programs) {
		RelocateProgram(program);
	}
	return programs;
}

uint64_t RuntimeLinker::FindExportByNid(const Program* program, const std::string& nid) {
	if (program == nullptr || program->export_symbols == nullptr) {
		return 0;
	}
	const auto* rec = program->export_symbols->FindByNid(nid, SymbolType::Func);
	return rec != nullptr ? rec->vaddr : 0;
}

void RuntimeLinker::SaveMainProgram(const std::filesystem::path& elf_name) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	for (const auto* p: m_programs) {
		EXIT_IF(p->elf == nullptr);

		if (!p->elf->IsShared()) {
			p->elf->Save(elf_name);
			break;
		}
	}
}

void RuntimeLinker::SaveProgram(Program* program, const std::filesystem::path& elf_name) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);

	if (auto it = std::find(m_programs.begin(), m_programs.end(), program);
	    it != m_programs.end()) {
		EXIT_IF((*it)->elf == nullptr);

		(*it)->elf->Save(elf_name);
	} else {
		EXIT("program not found");
	}
}

void RuntimeLinker::Execute(const std::filesystem::path& game_patch) {
	KYTY_PROFILER_THREAD("Thread_Main");

	Libs::LibKernel::PthreadInitSelfForMainThread();
	auto* main_stack_top = Libs::LibKernel::PthreadCreateMainGuestStack();

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	// Guest code has no Windows stack probes and may jump over the guard page. Module
	// initializers execute on the host stack too, so grow it before calling any guest code.
	size_t expanded_size = 0;
	while (expanded_size < static_cast<size_t>(768) * 1024) {
		const auto stack = SysStackUsage();
		*reinterpret_cast<uint32_t*>(stack.guard_addr) = 0;
		expanded_size += stack.guard_size;
	}
#endif

	// The runtime automatically loads libc; other PRXs are requested by the application.
	const auto libc_path = Libs::LibKernel::FileSystem::GetRealFilename("/app0/sce_module/libc.prx");
	auto* libc = Common::File::IsFileExisting(libc_path) ? LoadProgram(libc_path) : nullptr;
	RelocateAll();

#if defined(KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER) && defined(__linux__)
	AstroTiming::Install(m_programs.empty() ? nullptr : m_programs.front());
#endif

	std::filesystem::path render_preset_path;
#if defined(KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER)
	// Profile-derived render presets apply before the title constructs its render graph. Keep this plan separate
	// from the user's cheats, so their original file remains the source of live cheat selections.
	if (const char* preset = std::getenv("KYTY_RENDER_PRESET_PATCH"); preset != nullptr && *preset != '\0') {
		render_preset_path = preset;
		if (!GamePatch::Apply(preset, m_programs.empty() ? nullptr : m_programs.front(), m_programs)) {
			EXIT("Failed to apply render preset\n");
		}
		const auto applied = GamePatch::ListCheats();
		if (applied.empty() || std::any_of(applied.begin(), applied.end(), [](const auto& c) { return !c.applied; })) {
			EXIT("Render preset did not match the loaded executable\n");
		}
		GamePatch::Clear(); // these writes are all within the module; no live cheats or code caves to retain
	}
#if defined(__linux__) && defined(__x86_64__)
	// KYTY_PSSR_BASE=1: before any other change to the code it checks (a render preset patch comes first and is checked
	// against); refuses with a logged reason and leaves the title as it is, stops only on a failed flush after writing.
	if (!PssrUnlock::Install(m_programs.empty() ? nullptr : m_programs.front())) {
		EXIT("PSSR base-console path: instruction cache flush failed after the code was changed\n");
	}
#endif
	LiveRenderScaleSetup(m_programs.empty() ? nullptr : m_programs.front()); // KYTY_LIVE_RENDER_SCALE ("menu" in PPSA38500's title defaults)
	if (!m_programs.empty()) { // Wolverine 01.001.005's Render resolution rows (renderStepTable.cpp; checks its bytes)
		RenderStepTable::Setup(m_programs.front()->base_vaddr, m_programs.front()->base_size);
		// Demon's Souls 01.007.000's (renderModeTable.cpp; checks its bytes, writes before the game builds its targets)
		RenderModeTable::Setup(m_programs.front()->base_vaddr, m_programs.front()->base_size);
		// Saros 01.005.002's (renderDrsBounds.cpp; checks its bytes, live: Unreal Engine's dynamic resolution bounds)
		RenderDrsBounds::Setup(m_programs.front()->base_vaddr, m_programs.front()->base_size);
		// Astro Bot 01.019.000's (renderFixedTier.cpp; checks its bytes, live: the game's own Fixed Resolution setting)
		RenderFixedTier::Setup(m_programs.front()->base_vaddr, m_programs.front()->base_size);
	}
#endif
	AddressProbe::Setup(m_programs.empty() ? nullptr : m_programs.front()); // KYTY_PROBE / KYTY_POKE, diagnosis only

	if (!game_patch.empty()) {
		if (!GamePatch::Apply(game_patch, m_programs.empty() ? nullptr : m_programs.front(),
		                      m_programs)) {
			EXIT("Failed to apply game cheat\n");
		}
	}
	// KYTY_PAD_GLYPHS (off by default; PPSA38500 01.002.001 only, checks its bytes): the controller-glyph switch's prompt
	// archive, signature skip and platform tag, after the user's game patches and before the game runs
	if (!m_programs.empty()) {
		PadGlyphs::Setup(m_programs.front()->base_vaddr, m_programs.front()->base_size);
	}
#if defined(KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER) && defined(__linux__) && defined(__x86_64__)
	if (!GtaPssr::Install(m_programs.empty() ? nullptr : m_programs.front())) {
		EXIT("Selective PSSR prerequisites failed\n");
	}
	if (!BasePssr::Install(m_programs.empty() ? nullptr : m_programs.front())) {
		EXIT("PSSR unlock prerequisites failed (KYTY_PSSR_UNLOCK)\n");
	}
	GtaRenderScaleProbe::Install(m_programs.empty() ? nullptr : m_programs.front());
#endif
	GraphicsSettings::Initialize(m_programs.empty() ? nullptr : m_programs.front(), render_preset_path);
	Common::WriteFpEnv(Common::GuestFpEnv);
	if (libc != nullptr && libc->dynamic_info->init_vaddr != 0) {
		StartModule(libc, 0, nullptr, nullptr);
	}


#if defined(__linux__)
    // Exclusive selection, even for direct core launches outside the selector.
    const char* path = std::getenv("KYTY_KEROSENE_PROBE_PATH");
    const char* basic_path = std::getenv("KYTY_EXPERIMENTAL_BASIC_MENU_PRX");
    const bool both = path && *path && basic_path && *basic_path;
    if (both) std::printf("Offline trainer: competing hooks refused\n");
    if (path && *path && !both) {
        auto* main = m_programs.empty() ? nullptr : m_programs.front();
        std::string title, version;
        const bool compatible = main && main->mapped_size >= 0xe7c54e8 &&
            SystemContentParamSfoGetString("TITLE_ID", &title) &&
            SystemContentParamSfoGetString("APP_VER", &version) &&
            title == "PPSA38500" && version == "01.002.001" &&
            main->file_name.filename() == "eboot.bin" &&




            !Config::IsNetworkConnected() && !Config::PsnEmulationEnabled();
        if (compatible) {
            uint64_t text_size=0, text_offset=0;
            const auto* h=main->elf->GetEhdr();
            const auto* ph=main->elf->GetPhdr();
            if(h&&ph)for(uint32_t i=0;i<h->e_phnum;++i)
                if(ph[i].p_type==PT_LOAD && (ph[i].p_flags&1) && ph[i].p_vaddr==0) { text_size=ph[i].p_filesz; text_offset=ph[i].p_offset; }
            // Hash original file-backed executable bytes, not patched guest memory.
            // Stream only on opt-in, using the existing SELF/ELF reader.
            bool exact = text_size == 0x8f692dc;
            if (exact) {
                auto hash = std::unique_ptr<XXH64_state_t, decltype(&XXH64_freeState)>(
                    XXH64_createState(), &XXH64_freeState);
                exact = hash && XXH64_reset(hash.get(), 0) == XXH_OK;
                std::vector<uint8_t> buf(1u << 20);
                for (uint64_t offset = 0; exact && offset < text_size; offset += buf.size()) {
                    auto n = std::min<uint64_t>(text_size - offset, buf.size());
                    main->elf->LoadSegment(reinterpret_cast<uint64_t>(buf.data()), text_offset + offset, n);
                    exact = XXH64_update(hash.get(), buf.data(), n) == XXH_OK;
                }
                exact = exact && XXH64_digest(hash.get()) == 0xcfaba91b54f1c88dULL;
            }
            unsigned blocked = 0;
            const auto cheats = GamePatch::ListCheats();
            for (const auto& range: GamePatch::AppliedRanges()) {
                const bool live = std::any_of(cheats.begin(), cheats.end(), [&](const auto& item) {
                    return item.live && item.name == range.mod_name;
                });
                if (range.enabled || live)
                    blocked |= KeroseneProbe::Conflict(range.rva, range.size, range.mod_name);
            }
            static uint64_t oxygen_address = 0;
            oxygen_address = main->base_vaddr + 0x248edb4;
            struct OriginalImage { Elf64* elf; uint64_t base, offset, size; };
            OriginalImage original {main->elf.get(), main->base_vaddr, text_offset, text_size};
            const int rc = !exact ? -15 : KeroseneProbe::Install(
                path, main->base_vaddr, text_size, []() -> void* { return TlsMainGetAddr(); },
                [] { return !Config::IsNetworkConnected() && !Config::PsnEmulationEnabled(); },
                [](bool on) {
                    return KeroseneProbe::ToggleScuba(*reinterpret_cast<uint8_t*>(oxygen_address), on, [] {
                        return Common::VirtualMemory::FlushInstructionCache(oxygen_address, 1);
                    });
                }, blocked, [](bool start) {
                    return TrainerPhone::sequence.command(start, [] {
                        return !Config::IsNetworkConnected() && !Config::PsnEmulationEnabled();
                    }, TrainerPhone::Millis());
                }, [](void* ctx, uint64_t addr, void* out, size_t n) {
                    auto& image = *static_cast<OriginalImage*>(ctx);
                    if (!out || addr < image.base || addr - image.base > image.size ||
                        n > image.size - (addr - image.base)) return -1;
                    image.elf->LoadSegment(reinterpret_cast<uint64_t>(out),
                                           image.offset + addr - image.base, n);
                    return 0;
                }, &original);
            std::printf("Kerosene probe: install result %d\n",rc);
            if(rc==-99) EXIT("Kerosene probe could not restore original script bytes\n");
        }else std::printf("Kerosene probe: refused (exact offline game required)\n");
    }

    // Explicit, local, offline experiment. Do not autoload arbitrary modules or scan directories.
    // The test launcher verifies the original release SHA-256 before supplying this path.
    if (const char* requested = both ? nullptr : basic_path;
        requested != nullptr && *requested != '\0') {
        std::string title, version;
        const auto* start = std::getenv("KYTY_EXPERIMENTAL_BASIC_MENU_START");
        const auto plugin_path = std::filesystem::path(requested);
        auto* main = m_programs.empty() ? nullptr : m_programs.front();
        std::error_code ec;
        const auto size = std::filesystem::file_size(plugin_path, ec);
        const bool compatible = main && main->base_size > 0x6aad968 &&
            SystemContentParamSfoGetString("TITLE_ID", &title) &&
            SystemContentParamSfoGetString("APP_VER", &version) &&
            title == "PPSA38500" && version == "01.002.001" &&
            main->file_name.filename() == "eboot.bin" &&
            ReadFromElf(main, main->base_vaddr + 0x10000) == 0x097401a83041b00full &&
            ReadFromElf(main, main->base_vaddr + 0x6aad960) == 0xffb80723ed76158bull &&
            ReadFromElf(main, main->base_vaddr + 0x50f36d2) == 0xc12ef8c5c957f0c5ull &&
            ReadFromElf(main, main->base_vaddr + 0xa727e9) == 0x0001f486107ac1c4ull;
        if (!compatible || Config::IsNetworkConnected() || Config::PsnEmulationEnabled() ||
            !plugin_path.is_absolute() || plugin_path.filename() != "BasicMenu.prx" ||
            ec || size != 221265) {
            std::printf("BasicMenu: refused (exact game, offline mode and original release required)\n");
        } else {
            auto* plugin = LoadProgram(plugin_path);
            if (!plugin->elf->IsShared() || !plugin->dynamic_info ||
                !plugin->dynamic_info->init_vaddr ||
                plugin->dynamic_info->init_vaddr >= plugin->base_size) {
                std::printf("BasicMenu: rejected invalid shared module entry\n");
                UnloadProgram(plugin);
            } else {
                size_t unresolved = 0, imports = 0;
                ForEachRelocation(plugin, [&](Elf64_Rela* r, uint32_t, bool) {
                    const auto type = r->GetType();
                    if (type == R_X86_64_RELATIVE || type == R_X86_64_DTPMOD64) return;
                    ++imports;
                    const auto ri = GetRelocationInfo(r, plugin);
                    if (!ri.resolved) {
                        ++unresolved;
                        std::printf("BasicMenu: unresolved %s\n", ri.name.c_str());
                    }
                });
                std::printf("BasicMenu: preflight %zu symbol relocations, %zu unresolved\n", imports, unresolved);
                if (unresolved || !start || std::strcmp(start, "1") != 0) {
                    std::printf("BasicMenu: not started (audit only or unresolved imports)\n");
                    UnloadProgram(plugin);
                } else {
                    RelocateProgram(plugin);
                    // Exact release v1.1: original Overlay::Poll begins at RVA 0xaff0,
                    // Snapshot is at RVA 0x51598. Replace Poll only, before module_start.
                    // It runs on the trainer's own thread, after Menu::Tick/Publish.
                    // The stock PS5 check compares the extent returned by virtual-query,
                    // not the file size. Kyty may include a dynlib or TLS reservation.
                    // Measure the exact same named, committed eboot ranges, then verify
                    // the original four relocated function pointers before adapting
                    // the size constant. Never force Ready() or bypass the PSN gate.
                    using Libs::LibKernel::Memory::VirtualQueryInfo;
                    using Libs::LibKernel::Memory::KernelVirtualQuery;
                    uint64_t lo = 0, hi = 0, cursor = 0;
                    for (int i = 0; i < 8192; ++i) {
                        VirtualQueryInfo q{};
                        if (KernelVirtualQuery(reinterpret_cast<const void*>(cursor),1,&q,sizeof(q)) < 0 ||
                            q.end <= cursor || q.end <= q.start) break;
                        if (q.is_committed && std::strstr(q.name,"eboot")) {
                            if (!lo) lo=q.start;
                            hi=q.end;
                        }
                        cursor=q.end;
                    }
                    const uint64_t measured = hi > lo ? hi-lo : 0;
                    constexpr uint64_t table_rva = 0x9ece1d0;
                    constexpr std::array<uint64_t,4> function_rvas{0x53775c0,0x5377ac0,0x5377d50,0x53780c0};
                    constexpr std::array<size_t,4> slots{2,3,4,6};
                    VirtualQueryInfo table_info{};
                    const uint64_t table_addr=main->base_vaddr+table_rva;
                    bool table_ok=main->base_size>table_rva+128 &&
                        KernelVirtualQuery(reinterpret_cast<const void*>(table_addr),0,&table_info,sizeof(table_info))==0 &&
                        table_info.is_committed && (table_info.protection&1) &&
                        table_info.start<=table_addr && table_info.end>=table_addr+128;
                    if (table_ok) {
                        for (size_t i=0;i<slots.size();++i) {
                            uint64_t ptr=0;
                            std::memcpy(&ptr,reinterpret_cast<const void*>(table_addr+slots[i]*8),8);
                            const auto expected=main->base_vaddr+function_rvas[i];
                            std::printf("BasicMenu: table[%zu]=%llx expected=%llx\n",slots[i],
                                static_cast<unsigned long long>(ptr),static_cast<unsigned long long>(expected));
                            table_ok=table_ok && ptr==expected;
                        }
                    }
                    std::printf("BasicMenu: eboot base=%llx named range=%llx-%llx size=%llx mapped=%llx table=%s\n",
                        static_cast<unsigned long long>(main->base_vaddr),static_cast<unsigned long long>(lo),
                        static_cast<unsigned long long>(hi),static_cast<unsigned long long>(measured),
                        static_cast<unsigned long long>(main->mapped_size),table_ok?"verified":"mismatch");
                    // Preserve the comparison and all following checks; only normalize
                    // the expected extent when the actual validated emulator range differs.
                    constexpr uint8_t expected_cmp[]{0x48,0x81,0xfe,0x00,0x80,0x7c,0x0e,0x75,0x59};
                    auto* cmp=reinterpret_cast<uint8_t*>(plugin->base_vaddr+0xf5);
                    const bool map_ok=lo==main->base_vaddr && measured>=0xe7c8000 &&
                        measured<=main->mapped_size+0x4000 && measured<=0x7fffffff &&
                        std::memcmp(cmp,expected_cmp,sizeof(expected_cmp))==0;
                    if (map_ok && table_ok) {
                        const uint32_t extent=static_cast<uint32_t>(measured);
                        std::memcpy(cmp+3,&extent,sizeof(extent));
                        Common::VirtualMemory::FlushInstructionCache(plugin->base_vaddr+0xf5,7);
                        std::printf("BasicMenu: verified image extent adapted, original version/NP gates retained\n");
                    } else {
                        std::printf("BasicMenu: image validation mismatch; original lock retained\n");
                    }
                    // The v1.1 vehicle God Mode loop calls a ped-only health function
                    // with a vehicle handle. Two observed crashes returned to RVA 0x19ff.
                    // Leave the preceding vehicle repair call and all player health paths intact.
                    constexpr uint64_t vehicle_health_rva = 0x19eb;
                    constexpr uint8_t expected_vehicle_health[] = {
                        0xb8,0xb0,0xc3,0xf0,0x04,0x48,0x03,0x05,0xd1,0xa6,
                        0x02,0x00,0x8b,0xbb,0x9c,0x00,0x00,0x00,0xff,0xd0};
                    auto* vehicle_health = reinterpret_cast<uint8_t*>(plugin->base_vaddr + vehicle_health_rva);
                    const bool vehicle_health_ok =
                        plugin->base_size >= vehicle_health_rva + sizeof(expected_vehicle_health) &&
                        std::memcmp(vehicle_health, expected_vehicle_health, sizeof(expected_vehicle_health)) == 0;
                    constexpr uint64_t poll_rva = 0xaff0, snapshot_rva = 0x51598;
                    constexpr uint8_t expected[] = {0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x54,0x53,0x48};
                    auto* poll = reinterpret_cast<uint8_t*>(plugin->base_vaddr + poll_rva);
                    if (!vehicle_health_ok || plugin->base_size < snapshot_rva + sizeof(BasicMenuOverlay::Snapshot) ||
                        std::memcmp(poll, expected, sizeof(expected)) != 0) {
                        std::printf("BasicMenu: overlay or vehicle repair ABI mismatch; not started\n");
                        UnloadProgram(plugin);
                    } else {
                        // NOP only the exact indirect CALL. All other code stays original.
                        vehicle_health[18] = 0x90;
                        vehicle_health[19] = 0x90;
                        EXIT_IF(!Common::VirtualMemory::FlushInstructionCache(plugin->base_vaddr + vehicle_health_rva + 18, 2));
                        std::printf("BasicMenu: vehicle God Mode uses repair only (ped health call suppressed)\n");
                        // movabs rax, address; jmp rax. No original framebuffer
                        // drawing, no change to Menu::Tick or action handlers.
                        uint8_t bridge[12] = {0x48,0xb8,0,0,0,0,0,0,0,0,0xff,0xe0};
                        const auto entry = reinterpret_cast<uint64_t>(&BasicMenuOverlay::Publish);
                        std::memcpy(bridge+2,&entry,sizeof(entry));
                        std::memcpy(poll,bridge,sizeof(bridge));
                        EXIT_IF(!Common::VirtualMemory::FlushInstructionCache(plugin->base_vaddr+poll_rva,sizeof(bridge)));
                        BasicMenuOverlay::address.store(plugin->base_vaddr+snapshot_rva,std::memory_order_release);
                        std::printf("BasicMenu: native overlay bridge installed\n");
                        plugin->load_count = 1;
                        const int rc = StartModule(plugin, 0, nullptr, nullptr);
                        std::printf("BasicMenu: module_start returned %d\n", rc);
                    }
                }
            }
        }
        std::fflush(stdout);
    }
#endif

	LOGF_COLOR(Log::Color::BrightYellow, "---\n--- Execute: %s\n---\n", "Main");

	if (auto entry = GetEntry(); entry != 0) {
		const auto& arguments = Config::GetGuestArguments();
		const auto params_size = offsetof(EntryParams, argv) +
		                         (arguments.size() + 2) * sizeof(const char*);
		auto* params = reinterpret_cast<EntryParams*>(
		    (reinterpret_cast<uintptr_t>(main_stack_top) - params_size - 0x100u) &
		    ~static_cast<uintptr_t>(0x0f));
		std::memset(params, 0, params_size);
		for (const auto& argument: arguments) {
			params->argv[params->argc++] = argument.c_str();
		}

		LOGF("stack_addr = %" PRIx64 "\n", reinterpret_cast<uint64_t>(params));

		RunEntry(entry, params, ProgramExitHandler,
		         reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(params) - 0x1000u));
	}
}

void RuntimeLinker::Clear() {
	// EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());

	Common::LockGuard lock(m_mutex);
	GraphicsSettings::Clear();
	GamePatch::Clear();

	for (auto* p: m_programs) {
		DeleteProgram(p);
	}
	m_programs.clear();
	for (const auto page: g_unresolved_stub_thunk_pages) {
		EXIT_IF(!Libs::LibKernel::Memory::FreeGuestMemory(page, UNRESOLVED_STUB_PAGE_SIZE));
	}
	g_unresolved_stub_thunk_pages.clear();
	g_unresolved_stub_thunk_offset = 0;
	g_stubbed_imports.clear();
	g_unresolved_stub_call_log_count.store(0);
	if (g_invalid_memory != 0) {
		EXIT_IF(!Libs::LibKernel::Memory::FreeGuestMemory(g_invalid_memory, 4096));
		g_invalid_memory = 0;
	}
	g_tls_main_program        = nullptr;
	g_tls_cached_main_program = nullptr;
	g_tls_cached_main_tcb     = nullptr;
	g_desired_base_addr       = SYSTEM_RESERVED + CODE_BASE_OFFSET;
	m_symbols.reset();
}

void RuntimeLinker::Resolve(const std::string& name, SymbolType type, Program* program,
                            SymbolRecord* out_info, bool* bind_self) {
	KYTY_PROFILER_FUNCTION();

	Common::LockGuard lock(m_mutex);

	EXIT_IF(out_info == nullptr);

	auto ids = Common::Split(name, '#');

	if (bind_self != nullptr) {
		*bind_self = false;
	}

	if (ids.size() == 3 && program->reference_only) {
		// A reference library links to itself first, then to the other reference libraries (the real
		// driver under the real libSceAgc), and only then to the emulator.
		if (const auto* own = program->export_symbols != nullptr ? program->export_symbols->FindByNid(ids.at(0), type)
		                                                       : nullptr;
		    own != nullptr) {
			*out_info = *own;
			if (bind_self != nullptr) {
				*bind_self = true;
			}
			return;
		}
		// The real driver's per-process state needs its device, so of it only helpers that touch no
		// state are linked; the driver's region for libSceAgc comes from the emulator's driver.
		static const char* const kDriverHelpers[] = {"VhLnEiTuuWo", "-vc-xL+G8u0", "+b34-CLWc0s", "LEnn-4ARRJM"};
		static const char* const kEmulatorDriver[] = {"Um-jkyDy9rI"};
		for (const char* nid: kEmulatorDriver) {
			if (ids.at(0) == nid && m_symbols != nullptr) {
				if (const auto* rec = m_symbols->FindByNid(nid, type); rec != nullptr) {
					*out_info = *rec;
					return;
				}
			}
		}
		// Only imports of the driver's library: the driver exports some libkernel NIDs too
		// (scePthreadMutexLock), which must stay the emulator's.
		const LibraryId* import_lib = FindLibrary(*program, ids.at(1));
		const bool       from_driver = import_lib != nullptr && import_lib->name.find("Driver") != std::string::npos;
		for (auto* p: m_programs) {
			if (from_driver && p != program && p->reference_only && p->export_symbols != nullptr) {
				if (const auto* rec = p->export_symbols->FindByNid(ids.at(0), type); rec != nullptr) {
					bool helper = type != SymbolType::Func;
					for (const char* h: kDriverHelpers) {
						helper = helper || ids.at(0) == h;
					}
					if (helper) {
						*out_info = *rec;
					} else {
						out_info->vaddr    = 0;
						out_info->name     = name;
						out_info->dbg_name = "";
					}
					return;
				}
			}
		}
	}

	if (ids.size() == 3) {
		const LibraryId* l = FindLibrary(*program, ids.at(1));
		const ModuleId*  m = FindModule(*program, ids.at(2));

		auto resolve_by_nid = [this, type, program](const std::string& nid, SymbolRecord* out) -> bool {
			EXIT_IF(out == nullptr);

			if (m_symbols != nullptr) {
				if (const auto* rec = m_symbols->FindByNid(nid, type); rec != nullptr) {
					*out = *rec;
					return true;
				}
			}

			for (auto* p: m_programs) {
				if (p != nullptr && p->export_symbols != nullptr && (!p->reference_only || p == program)) {
					if (const auto* rec = p->export_symbols->FindByNid(nid, type); rec != nullptr) {
						*out = *rec;
						return true;
					}
				}
			}

			return false;
		};

		if (l != nullptr && m != nullptr) {
			SymbolResolve sr {};
			sr.name                 = ids.at(0);
			sr.library              = l->name;
			sr.library_version      = l->version;
			sr.module               = m->name;
			sr.module_version_major = m->version_major;
			sr.module_version_minor = m->version_minor;
			sr.type                 = type;

			const SymbolRecord* rec = nullptr;

			if (m_symbols != nullptr) {
				rec = m_symbols->Find(sr);
			}

			if (rec == nullptr) {
				for (auto* p: m_programs) {
					if (p->reference_only && p != program) {
						continue;
					}
					const auto& libs = p->dynamic_info->export_libs;
					const auto& modules = p->dynamic_info->export_modules;
					if (p->export_symbols == nullptr ||
					    std::find(libs.begin(), libs.end(), *l) == libs.end() ||
					    std::find(modules.begin(), modules.end(), *m) == modules.end()) {
						continue;
					}
					rec = p->export_symbols->Find(sr);
					if (rec != nullptr) {
						if (bind_self != nullptr) {
							*bind_self = (p == program);
						}
						break;
					}
				}
			}

			if (rec == nullptr) {
				if (resolve_by_nid(sr.name, out_info)) {
					if (program->reference_only && type == SymbolType::Func &&
					    out_info->name.find("[Graphics5") != std::string::npos) {
						out_info->vaddr    = 0;
						out_info->dbg_name = "";
						return;
					}
					LOGF("PS5 NID fallback: %s -> %s\n", sr.name.c_str(), out_info->name.c_str());
					return;
				}
			}

			if (rec != nullptr && program->reference_only && type == SymbolType::Func &&
			    rec->name.find("[Graphics5") != std::string::npos) {
				// The reference library must not drive the emulator's GPU: its calls into the HLE
				// graphics libraries become counted stubs.
				rec = nullptr;
			}
			if (rec != nullptr) {
				*out_info = *rec;
			} else {
				out_info->vaddr    = 0;
				out_info->name     = SymbolDatabase::GenerateName(sr);
				out_info->dbg_name = "";
			}
		} else {
			if (resolve_by_nid(ids.at(0), out_info)) {
				LOGF("PS5 NID fallback: %s -> %s (missing lib/module metadata)\n",
				     ids.at(0).c_str(), out_info->name.c_str());
				return;
			}

			EXIT("l == nullptr || m == nullptr");
		}
	} else {
		out_info->vaddr    = 0;
		out_info->name     = name;
		out_info->dbg_name = "";
	}
}

uint64_t RuntimeLinker::ReadFromElf(Program* program, uint64_t vaddr) {
	EXIT_IF(program == nullptr);
	EXIT_IF(program->base_vaddr == 0 || program->base_size == 0);
	EXIT_IF(program->elf == nullptr);

	uint64_t ret = 0;

	const auto* ehdr = program->elf->GetEhdr();
	const auto* phdr = program->elf->GetPhdr();

	EXIT_IF(phdr == nullptr || ehdr == nullptr);

	for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
		if (phdr[i].p_memsz != 0 && (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_OS_RELRO)) {
			uint64_t segment_addr      = phdr[i].p_vaddr + program->base_vaddr;
			uint64_t segment_file_size = phdr[i].p_filesz;

			if (vaddr >= segment_addr && vaddr < segment_addr + segment_file_size) {
				program->elf->LoadSegment(reinterpret_cast<uint64_t>(&ret),
				                          phdr[i].p_offset + vaddr - segment_addr, sizeof(ret));
				break;
			}
		}
	}

	return ret;
}

Program* RuntimeLinker::FindProgramById(int32_t id) {
	Common::LockGuard lock(m_mutex);

	// Id 0 is reserved for main program
	if (id == 0 && !m_programs.empty()) {
		return m_programs.front();
	}

	for (auto* p: m_programs) {
		if (p->unique_id == id) {
			return p;
		}
	}

	return nullptr;
}

std::vector<int32_t> RuntimeLinker::GetProgramIds() {
	Common::LockGuard    lock(m_mutex);
	std::vector<int32_t> ids(m_programs.size());
	std::ranges::transform(m_programs, ids.begin(), &Program::unique_id);
	return ids;
}

Program* RuntimeLinker::FindProgramByFileName(const std::filesystem::path& elf_name) {
	Common::LockGuard lock(m_mutex);

	auto fixed_name = Common::FixFilenameSlash(Common::PathToGenericString(elf_name));
	for (auto* p: m_programs) {
		if (Common::EqualNoCase(Common::FixFilenameSlash(Common::PathToGenericString(p->file_name)),
		                        fixed_name)) {
			return p;
		}
	}

	return nullptr;
}

Program* RuntimeLinker::FindProgramByAddr(uint64_t vaddr) {
	Common::LockGuard lock(m_mutex);

	for (auto* p: m_programs) {
		const auto* ehdr = p->elf->GetEhdr();
		const auto* phdr = p->elf->GetPhdr();

		EXIT_IF(phdr == nullptr || ehdr == nullptr);

		for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
			if (phdr[i].p_memsz != 0 &&
			    (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_OS_RELRO)) {
				uint64_t segment_addr = phdr[i].p_vaddr + p->base_vaddr;
				uint64_t segment_size = GetAlignedSize(phdr + i);

				if (vaddr >= segment_addr && vaddr < segment_addr + segment_size) {
					return p;
				}
			}
		}
	}

	return nullptr;
}

void RuntimeLinker::StackTrace(uint64_t frame_ptr, uint64_t stack_ptr) {
	void* stack[20];
	int   depth = WalkGuestStack(frame_ptr, stack_ptr, stack, static_cast<int>(std::size(stack)));

	LOGF("Stack trace [thread = %d]:\n", Common::Thread::GetThreadIdUnique());

	for (int i = 0; i < depth; i++) {
		auto  vaddr = reinterpret_cast<uint64_t>(stack[i]);
		auto* p     = FindProgramByAddr(vaddr);
		LOGF("[%d] %016" PRIx64 ", off=%016" PRIx64 ", %s\n", i, vaddr,
		     (p == nullptr ? 0 : vaddr - p->base_vaddr),
		     (p == nullptr
		          ? "???"
		          : Common::FilenameWithoutDirectory(Common::PathToGenericString(p->file_name))
		                .c_str()));
	}
}

void RuntimeLinker::StopAllModules() {
	Common::LockGuard lock(m_mutex);

	for (auto* p: m_programs) {
		if (p->elf->IsShared() && p->dynamic_info->fini_vaddr != 0) {
			StopModule(p, 0, nullptr, nullptr);
		}
	}
}

int RuntimeLinker::StartModule(Program* program, size_t args, const void* argp,
                               module_func_t func) {
	EXIT_IF(program == nullptr);
	EXIT_IF(program->dynamic_info == nullptr);
	EXIT_IF(program->elf == nullptr);
	EXIT_IF(!program->elf->IsShared());

	EXIT_IF(std::find(m_programs.begin(), m_programs.end(), program) == m_programs.end());

	LOGF_COLOR(Log::Color::BrightYellow, "---\n--- Start module: %s\n---\n",
	           Common::PathToString(program->file_name).c_str());

	return reinterpret_cast<module_ini_fini_func_t>(program->dynamic_info->init_vaddr +
	                                                program->base_vaddr)(args, argp, func);
}

int RuntimeLinker::StopModule(Program* program, size_t args, const void* argp, module_func_t func) {
	EXIT_IF(program == nullptr);
	EXIT_IF(program->dynamic_info == nullptr);
	EXIT_IF(program->elf == nullptr);
	EXIT_IF(!program->elf->IsShared());

	EXIT_IF(std::find(m_programs.begin(), m_programs.end(), program) == m_programs.end());

	LOGF_COLOR(Log::Color::BrightYellow, "---\n--- Stop module: %s\n---\n",
	           Common::PathToString(program->file_name).c_str());

	int result = reinterpret_cast<module_ini_fini_func_t>(program->dynamic_info->fini_vaddr +
	                                                      program->base_vaddr)(args, argp, func);

	Libs::LibKernel::PthreadDeleteStaticObjects(program);

	return result;
}

uint8_t* RuntimeLinker::TlsGetAddr(Program* program) {
	EXIT_IF(program == nullptr);

	Common::LockGuard lock(program->tls.mutex);

	auto& tls = program->tls.tlss[Common::Thread::GetThreadIdUnique()];

	if (tls.ptr == nullptr) {
		constexpr uint64_t TCB_SIZE  = 0x40;
		constexpr uint64_t TCB_ALIGN = 0x20;

		const auto tcb_offset =
		    program->tls.tcb_offset != 0 ? program->tls.tcb_offset : program->tls.image_size;
		const auto alloc_size = AlignUp(tcb_offset, TCB_ALIGN) + TCB_SIZE;
		tls.ptr        = reinterpret_cast<uint8_t*>(Libs::LibKernel::Memory::AllocateRuntimeMemory(
		    0, alloc_size, Common::VirtualMemory::Mode::ReadWrite, "thread_local_storage"));
		tls.free_func  = nullptr;
		tls.vm_alloc   = true;
		tls.alloc_size = alloc_size;

		EXIT_IF(tls.ptr == nullptr);

		std::memset(tls.ptr, 0, alloc_size);

		if (!program->tls.init_image.empty()) {
			std::memcpy(tls.ptr, program->tls.init_image.data(), program->tls.init_image.size());
		} else {
			std::memcpy(tls.ptr, reinterpret_cast<void*>(program->tls.image_vaddr),
			            program->tls.init_size);
		}

		auto* tcb = reinterpret_cast<uint64_t*>(tls.ptr + tcb_offset);
		tcb[0]    = reinterpret_cast<uint64_t>(tcb);
		tcb[7]    = reinterpret_cast<uint64_t>(tcb);
	}

	return tls.ptr;
}

void RuntimeLinker::DeleteTls(Program* program, int thread_id) {
	EXIT_IF(program == nullptr);

	if (thread_id == Common::Thread::GetThreadIdUnique() && g_tls_cached_main_program == program) {
		g_tls_cached_main_program = nullptr;
		g_tls_cached_main_tcb     = nullptr;
	}
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
	if (thread_id == Common::Thread::GetThreadIdUnique() && program == g_tls_main_program) {
		syscall(SYS_arch_prctl, ARCH_SET_GS, 0ull);
	}
#endif

	Common::LockGuard lock(program->tls.mutex);

	if (auto it = program->tls.tlss.find(thread_id); it != program->tls.tlss.end()) {
		FreeTlsBlock(&it->second);
		program->tls.tlss.erase(it);
	}
}

constexpr uint64_t GUEST_PAGE_SIZE = 0x4000;

static uint64_t CalcBaseSize(const Elf64_Ehdr* ehdr, const Elf64_Phdr* phdr) {
	uint64_t base_size = 0;
	for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
		if (phdr[i].p_memsz != 0 && (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_OS_RELRO)) {
			uint64_t last_addr = phdr[i].p_vaddr + GetAlignedSize(phdr + i);
			if (last_addr > base_size) {
				base_size = last_addr;
			}
		}
	}
	return base_size;
}

// A module's E, R and RW LOAD segments use flexible memory in 16 KiB pages; GNU_RELRO adds none
// since it lies inside an RW LOAD.
uint64_t CalcFlexibleMemorySize(const Elf64_Phdr* phdr, Elf64_Half phnum) {
	uint64_t size = 0;
	for (Elf64_Half i = 0; i < phnum; i++) {
		const auto flags = phdr[i].p_flags;
		if (phdr[i].p_type == PT_LOAD &&
		    (flags == PF_X || flags == PF_R || flags == (PF_R | PF_W))) {
			size += AlignUp(phdr[i].p_memsz, GUEST_PAGE_SIZE);
		}
	}
	return size;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
void RuntimeLinker::LoadProgramToMemory(Program* program) {
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(program == nullptr || program->base_vaddr != 0 || program->base_size != 0 ||
	        program->elf == nullptr);

	// static uint64_t desired_base_addr = DESIRED_BASE_ADDR;

	bool is_shared   = program->elf->IsShared();
	bool is_next_gen = program->elf->IsNextGen();

	EXIT_NOT_IMPLEMENTED(!is_shared && !is_next_gen);

	const auto* ehdr = program->elf->GetEhdr();
	const auto* phdr = program->elf->GetPhdr();

	EXIT_IF(phdr == nullptr || ehdr == nullptr);

	program->base_size = CalcBaseSize(ehdr, phdr);
	EXIT_IF(program->base_size > UINT64_MAX - (GUEST_PAGE_SIZE - 1));
	program->base_size_aligned = AlignUp(program->base_size, GUEST_PAGE_SIZE);

	uint64_t tls_handler_size = is_shared ? 0 : Jit::SafeCall::GetSize();
	EXIT_IF(tls_handler_size > UINT64_MAX - program->base_size_aligned);
	program->mapped_size = program->base_size_aligned + tls_handler_size;
	const bool emulate_amd = Config::AmdCpuEnabled();
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	const bool protect_memory_faults = Config::RedZoneProtectionEnabled();
#else
	const bool protect_memory_faults = false;
#endif
	const uint64_t tsc_multiplier =
	    Config::GuestTscEnabled() ? Libs::LibKernel::KernelGuestTscMultiplier() : 0;
	const bool patch_guest_instructions =
	    protect_memory_faults || emulate_amd || tsc_multiplier != 0;

	constexpr uint64_t INSTRUCTION_TRAMPOLINE_SIZE = 8u * 1024u * 1024u;
	if (patch_guest_instructions) {
		EXIT_IF(INSTRUCTION_TRAMPOLINE_SIZE > UINT64_MAX - program->mapped_size);
		program->mapped_size += INSTRUCTION_TRAMPOLINE_SIZE;
	}

	program->base_vaddr = Libs::LibKernel::Memory::AllocateProgramMemory(
	    g_desired_base_addr, program->mapped_size, Common::VirtualMemory::Mode::ExecuteReadWrite,
	    Common::PathToString(program->file_name.filename()).c_str());
	EXIT_IF(program->base_vaddr == 0);
	program->flexible_size = CalcFlexibleMemorySize(phdr, ehdr->e_phnum);
	Libs::LibKernel::Memory::ChargeFlexibleMemory(program->flexible_size);

	if (patch_guest_instructions) {
		const auto trampoline_addr           = program->base_vaddr + program->base_size_aligned;
		program->instruction_trampoline_size = INSTRUCTION_TRAMPOLINE_SIZE;
		RegisterGuestInstructionPatchModule(
		    reinterpret_cast<void*>(program->base_vaddr), program->base_size_aligned,
		    reinterpret_cast<void*>(trampoline_addr), program->instruction_trampoline_size);
	}
	if (!is_shared) {
		program->tls.handler_vaddr =
		    program->base_vaddr + program->base_size_aligned + program->instruction_trampoline_size;
	}

	g_desired_base_addr += CODE_BASE_INCR * (1 + program->mapped_size / CODE_BASE_INCR);

	EXIT_IF(program->base_size_aligned < program->base_size);
	LOGF("base_vaddr             = 0x%016" PRIx64 "\n"
	     "base_size              = 0x%016" PRIx64 "\n"
	     "base_size_aligned      = 0x%016" PRIx64 "\n"
	     "mapped_size            = 0x%016" PRIx64 "\n",
	     program->base_vaddr, program->base_size, program->base_size_aligned, program->mapped_size);
	if (!is_shared) {
		LOGF("tls_handler_size       = 0x%016" PRIx64 "\n", tls_handler_size);
	}

#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && defined(__x86_64__)
	DemonsScreamRecovery::ConfigureFromEnvironment();
#endif
	if (!Common::HostException::InstallHandler(KytyExceptionHandler)) {
		EXIT("Failed to install the required vectored exception handler\n");
	}

	std::vector<std::pair<uint64_t, uint64_t>> executable_segments;
	uint64_t                                   eh_frame_header_addr = 0;
	uint64_t                                   eh_frame_header_size = 0;

	for (Elf64_Half i = 0; i < ehdr->e_phnum; i++) {
		if (phdr[i].p_memsz != 0 && (phdr[i].p_type == PT_LOAD || phdr[i].p_type == PT_OS_RELRO)) {
			uint64_t segment_addr        = phdr[i].p_vaddr + program->base_vaddr;
			uint64_t segment_file_size   = phdr[i].p_filesz;
			uint64_t segment_memory_size = GetAlignedSize(phdr + i);
			auto     mode                = GetMode(phdr[i].p_flags);

			LOGF("[%d] addr        = 0x%016" PRIx64 "\n"
			     "[%d] file_size   = %" PRIu64 "\n"
			     "[%d] memory_size = %" PRIu64 "\n"
			     "[%d] mode        = %s\n",
			     i, segment_addr, i, segment_file_size, i, segment_memory_size, i,
			     magic_enum::enum_name(mode));

			program->elf->LoadSegment(segment_addr, phdr[i].p_offset, segment_file_size);

			bool skip_protect = (phdr[i].p_type == PT_LOAD && is_next_gen &&
			                     mode == Common::VirtualMemory::Mode::NoAccess);

			if (Common::VirtualMemory::IsExecute(mode)) {
				PatchProgram(program, segment_addr, segment_memory_size);
				executable_segments.emplace_back(segment_addr, segment_file_size);
			}

			if (!skip_protect) {
				Libs::LibKernel::Memory::SetProgramMemoryProtection(segment_addr,
				                                                    segment_memory_size, mode);

				if (Common::VirtualMemory::IsExecute(mode)) {
					Common::VirtualMemory::FlushInstructionCache(segment_addr, segment_memory_size);
				}
			}
		}

		if (phdr[i].p_type == PT_TLS) {
			EXIT_IF(phdr[i].p_vaddr >= program->base_size);

			program->tls.image_vaddr = phdr[i].p_vaddr + program->base_vaddr;
			program->tls.init_size   = std::min(phdr[i].p_filesz, GetAlignedSize(phdr + i));
			program->tls.image_size  = GetAlignedSize(phdr + i);
			program->tls.tcb_offset  = program->tls.image_size;

			LOGF("tls addr = 0x%016" PRIx64 "\n"
			     "tls init   = %" PRIu64 "\n"
			     "tls size   = %" PRIu64 "\n"
			     "tls offset = %" PRIu64 "\n",
			     program->tls.image_vaddr, program->tls.init_size, program->tls.image_size,
			     program->tls.tcb_offset);
		}

		if (phdr[i].p_type == PT_OS_PROCPARAM) {
			EXIT_IF(program->proc_param_vaddr != 0);
			EXIT_IF(phdr[i].p_vaddr >= program->base_size);

			program->proc_param_vaddr = phdr[i].p_vaddr + program->base_vaddr;
		}

		if (patch_guest_instructions && phdr[i].p_type == PT_GNU_EH_FRAME) {
			eh_frame_header_addr = phdr[i].p_vaddr + program->base_vaddr;
			eh_frame_header_size = phdr[i].p_memsz;
		}
	}

	if (patch_guest_instructions) {
		std::vector<uintptr_t> function_starts;
		const bool             have_function_starts =
		    DecodeEhFrameFunctionStarts(eh_frame_header_addr, eh_frame_header_size,
		                                &function_starts) &&
		    !function_starts.empty();
		const auto module_name = Common::PathToString(program->file_name.filename());
		if (!have_function_starts) {
			Log::WriteToConsoleAndLog(fmt::format(
			    "Guest instruction patches: {} not applied (function boundaries unavailable)\n",
			    module_name));
		}
		GuestInstructionPatchResult totals {};
		for (const auto& [segment_addr, segment_size]: executable_segments) {
			const auto result = PatchGuestInstructions(
			    segment_addr, segment_size, function_starts, protect_memory_faults, emulate_amd,
			    GetGuestInstructionHostFeatures(), tsc_multiplier);
			totals.reciprocal_sqrt += result.reciprocal_sqrt;
			totals.extrq += result.extrq;
			totals.insertq += result.insertq;
			totals.rdpid += result.rdpid;
			totals.clwb += result.clwb;
			totals.rdtsc += result.rdtsc;
			if (protect_memory_faults) {
				LOGF("Windows guest red-zone patching: %s, functions=%" PRIu64 ", red_zone=%" PRIu64
				     ", memory=%" PRIu64 ", patched=%" PRIu64 ", short=%" PRIu64 ", stack=%" PRIu64
				     ", control=%" PRIu64 ", unrelocatable=%" PRIu64 "\n",
				     module_name.c_str(),
				     result.function_count, result.red_zone_function_count,
				     result.memory_instruction_count, result.patched_memory_instruction_count,
				     result.short_memory_instruction_count,
				     result.stack_dependent_memory_instruction_count,
				     result.control_flow_memory_instruction_count,
				     result.unrelocatable_memory_instruction_count);
			}
		}
		if (totals.rdtsc.found != 0) {
			Log::WriteToConsoleAndLog(
			    fmt::format("Guest TSC: {} (RDTSC/RDTSCP: native={}, skipped={})\n", module_name,
			                totals.rdtsc.native, totals.rdtsc.Skipped()));
		}
		if (emulate_amd && have_function_starts) {
			InstructionPatchCounts combined {};
			std::string            details;
			for (const auto& [name, counts]: {std::pair {"VRSQRTPS", totals.reciprocal_sqrt},
			                                  {"EXTRQ", totals.extrq},
			                                  {"INSERTQ", totals.insertq},
			                                  {"RDPID", totals.rdpid},
			                                  {"CLWB", totals.clwb}}) {
				combined += counts;
				if (!details.empty()) details += "; ";
				details += fmt::format("{}: native={}, trapped={}, skipped={}", name, counts.native,
				                       counts.trapped, counts.Skipped());
			}
			const auto  found   = combined.found;
			const auto  skipped = combined.Skipped();
			const char* status  = found == 0         ? "no matching instructions"
			                      : skipped == found ? "not patched"
			                      : skipped != 0     ? "partially patched"
			                                         : "patched";
			Log::WriteToConsoleAndLog(
			    fmt::format("AMD CPU compatibility: {} {} ({})\n", module_name, status, details));
		}
	}

	if (!is_shared) {
		SetupTlsHandler(program);
	}

	LOGF("entry = 0x%016" PRIx64 "\n", program->elf->GetEntry() + program->base_vaddr);
}

void RuntimeLinker::DeleteProgram(Program* p) {
	auto program = std::unique_ptr<Program>(p);
	if (g_tls_main_program == program.get()) {
		g_tls_main_program = nullptr;
	}
	if (g_tls_cached_main_program == program.get()) {
		g_tls_cached_main_program = nullptr;
		g_tls_cached_main_tcb     = nullptr;
	}
	for (auto& record: g_stubbed_imports) {
		if (record.patch_vaddr >= program->base_vaddr &&
		    record.patch_vaddr < program->base_vaddr + program->mapped_size) {
			record.patch_vaddr = 0;
		}
	}

	if (program->base_vaddr != 0 || program->mapped_size != 0) {
		EXIT_IF(program->base_vaddr == 0 || program->mapped_size == 0);
		if (program->instruction_trampoline_size != 0) {
			UnregisterGuestInstructionPatchModule(reinterpret_cast<void*>(program->base_vaddr));
		}
		EXIT_IF(
		    !Libs::LibKernel::Memory::FreeGuestMemory(program->base_vaddr, program->mapped_size));
		Libs::LibKernel::Memory::ReleaseFlexibleMemory(program->flexible_size);
	}
}

void RuntimeLinker::ParseProgramDynamicInfo(Program* program) {
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(program == nullptr);
	EXIT_IF(program->elf == nullptr);
	EXIT_IF(program->dynamic_info != nullptr);

	program->dynamic_info = std::make_unique<DynamicInfo>();

	auto* elf = program->elf.get();

	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_HASH) && elf->HasDynValue(DT_HASH));
	GetDynDataOs(elf, &program->dynamic_info->hash_table, DT_OS_HASH);
	GetDynData(elf, program->base_vaddr, &program->dynamic_info->hash_table, DT_HASH);
	GetDynValue(elf, &program->dynamic_info->hash_table_size, DT_OS_HASHSZ);

	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_STRTAB) && elf->HasDynValue(DT_STRTAB));
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_STRSZ) && elf->HasDynValue(DT_STRSZ));
	GetDynDataOs(elf, &program->dynamic_info->str_table, DT_OS_STRTAB);
	GetDynData(elf, program->base_vaddr, &program->dynamic_info->str_table, DT_STRTAB);
	GetDynValue(elf, &program->dynamic_info->str_table_size, DT_OS_STRSZ);
	GetDynValue(elf, &program->dynamic_info->str_table_size, DT_STRSZ);

	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_SYMTAB) && elf->HasDynValue(DT_SYMTAB));
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_SYMENT) && elf->HasDynValue(DT_SYMENT));
	GetDynDataOs(elf, &program->dynamic_info->symbol_table, DT_OS_SYMTAB);
	GetDynData(elf, program->base_vaddr, &program->dynamic_info->symbol_table, DT_SYMTAB);
	GetDynValue(elf, &program->dynamic_info->symbol_table_total_size, DT_OS_SYMTABSZ);
	GetDynValue(elf, &program->dynamic_info->symbol_table_entry_size, DT_OS_SYMENT);
	GetDynValue(elf, &program->dynamic_info->symbol_table_entry_size, DT_SYMENT);

	GetDynPtr(elf, &program->dynamic_info->init_vaddr, DT_INIT);
	GetDynPtr(elf, &program->dynamic_info->fini_vaddr, DT_FINI);
	GetDynPtr(elf, &program->dynamic_info->init_array_vaddr, DT_INIT_ARRAY);
	GetDynPtr(elf, &program->dynamic_info->fini_array_vaddr, DT_FINI_ARRAY);
	GetDynPtr(elf, &program->dynamic_info->preinit_array_vaddr, DT_PREINIT_ARRAY);
	GetDynValue(elf, &program->dynamic_info->init_array_size, DT_INIT_ARRAYSZ);
	GetDynValue(elf, &program->dynamic_info->fini_array_size, DT_FINI_ARRAYSZ);
	GetDynValue(elf, &program->dynamic_info->preinit_array_size, DT_PREINIT_ARRAYSZ);

	Elf64_Sxword jmprel_type = 0;
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_PLTREL) && elf->HasDynValue(DT_PLTREL));
	GetDynValue(elf, &jmprel_type, DT_OS_PLTREL);
	GetDynValue(elf, &jmprel_type, DT_PLTREL);

	EXIT_NOT_IMPLEMENTED(jmprel_type != DT_RELA);
	if (jmprel_type == DT_RELA) {
		EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_JMPREL) && elf->HasDynValue(DT_JMPREL));
		EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_PLTRELSZ) && elf->HasDynValue(DT_PLTRELSZ));
		GetDynDataOs(elf, &program->dynamic_info->jmprela_table, DT_OS_JMPREL);
		GetDynData(elf, program->base_vaddr, &program->dynamic_info->jmprela_table, DT_JMPREL);
		GetDynValue(elf, &program->dynamic_info->jmprela_table_size, DT_OS_PLTRELSZ);
		GetDynValue(elf, &program->dynamic_info->jmprela_table_size, DT_PLTRELSZ);
	}

	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_RELA) && elf->HasDynValue(DT_RELA));
	GetDynDataOs(elf, &program->dynamic_info->rela_table, DT_OS_RELA);
	GetDynData(elf, program->base_vaddr, &program->dynamic_info->rela_table, DT_RELA);
	GetDynValue(elf, &program->dynamic_info->rela_table_total_size, DT_OS_RELASZ);
	GetDynValue(elf, &program->dynamic_info->rela_table_total_size, DT_RELASZ);
	GetDynValue(elf, &program->dynamic_info->rela_table_entry_size, DT_OS_RELAENT);
	GetDynValue(elf, &program->dynamic_info->rela_table_entry_size, DT_RELAENT);
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->rela_table_total_size % sizeof(Elf64_Rela) != 0 ||
	                     program->dynamic_info->jmprela_table_size % sizeof(Elf64_Rela) != 0);
	const auto rela_count = program->dynamic_info->rela_table_total_size / sizeof(Elf64_Rela);
	const auto jmprela_count = program->dynamic_info->jmprela_table_size / sizeof(Elf64_Rela);
	program->rela_bits.resize((rela_count + jmprela_count + 7u) / 8u);

	GetDynValue(elf, &program->dynamic_info->relative_count, DT_RELACOUNT);

	GetDynValue(elf, &program->dynamic_info->debug, DT_DEBUG);
	GetDynValue(elf, &program->dynamic_info->flags, DT_FLAGS);
	GetDynValue(elf, &program->dynamic_info->textrel, DT_TEXTREL);

	EXIT_NOT_IMPLEMENTED(program->dynamic_info->debug != 0);
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->textrel != 0);

	uint64_t so_name = 0;
	GetDynValue(elf, &so_name, DT_SONAME);
	program->dynamic_info->so_name = program->dynamic_info->str_table + so_name;

	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_NEEDED_MODULE) &&
	                     elf->HasDynValue(DT_OS_NEEDED_MODULE_1));
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_MODULE_INFO) &&
	                     elf->HasDynValue(DT_OS_MODULE_INFO_1));
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_IMPORT_LIB) &&
	                     elf->HasDynValue(DT_OS_IMPORT_LIB_1));
	EXIT_NOT_IMPLEMENTED(elf->HasDynValue(DT_OS_EXPORT_LIB) &&
	                     elf->HasDynValue(DT_OS_EXPORT_LIB_1));
	GetDynModules(elf, &program->dynamic_info->import_modules, program->dynamic_info->str_table,
	              DT_OS_NEEDED_MODULE);
	GetDynModules(elf, &program->dynamic_info->import_modules, program->dynamic_info->str_table,
	              DT_OS_NEEDED_MODULE_1);
	GetDynModules(elf, &program->dynamic_info->export_modules, program->dynamic_info->str_table,
	              DT_OS_MODULE_INFO);
	GetDynModules(elf, &program->dynamic_info->export_modules, program->dynamic_info->str_table,
	              DT_OS_MODULE_INFO_1);
	GetDynLibs(elf, &program->dynamic_info->import_libs, program->dynamic_info->str_table,
	           DT_OS_IMPORT_LIB);
	GetDynLibs(elf, &program->dynamic_info->import_libs, program->dynamic_info->str_table,
	           DT_OS_IMPORT_LIB_1);
	GetDynLibs(elf, &program->dynamic_info->export_libs, program->dynamic_info->str_table,
	           DT_OS_EXPORT_LIB);
	GetDynLibs(elf, &program->dynamic_info->export_libs, program->dynamic_info->str_table,
	           DT_OS_EXPORT_LIB_1);
}

void RuntimeLinker::Relocate(Program* program) {
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(program == nullptr);

	if (g_invalid_memory == 0) {
		g_invalid_memory = Libs::LibKernel::Memory::AllocateRuntimeMemory(
		    INVALID_MEMORY, 4096, Common::VirtualMemory::Mode::NoAccess, "invalid_memory", true);
		EXIT_NOT_IMPLEMENTED(g_invalid_memory == 0);
	}

	LOGF_COLOR(Log::Color::White, "--- Relocate program: %s ---\n",
	           Common::PathToString(program->file_name).c_str());

	EXIT_NOT_IMPLEMENTED(program->dynamic_info->symbol_table_entry_size != sizeof(Elf64_Sym));
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->rela_table_entry_size != sizeof(Elf64_Rela));
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->jmprela_table == nullptr);
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->rela_table == nullptr);
	EXIT_NOT_IMPLEMENTED(program->dynamic_info->symbol_table == nullptr);

	const auto rela_count = static_cast<uint32_t>(
	    program->dynamic_info->rela_table_total_size / sizeof(Elf64_Rela));

	ForEachRelocation(program, [&](Elf64_Rela* r, uint32_t index, bool jmprela) {
		const auto bit_index = (jmprela ? rela_count : 0) + index;
		if ((program->rela_bits[bit_index >> 3u] & (1u << (bit_index & 7u))) == 0 &&
		    RelocateRecord(index, r, program, jmprela)) {
			program->rela_bits[bit_index >> 3u] |= 1u << (bit_index & 7u);
		}
	});

	if (program->tls.image_vaddr != 0 && program->tls.init_size != 0 &&
	    program->tls.init_image.empty()) {
		const auto* src = reinterpret_cast<const uint8_t*>(program->tls.image_vaddr);
		program->tls.init_image.assign(src, src + program->tls.init_size);
	}
}

const ModuleId* RuntimeLinker::FindModule(const Program& program, const std::string& id) {
	const auto& import_modules = program.dynamic_info->import_modules;

	if (auto it = std::find_if(import_modules.begin(), import_modules.end(),
	                           [&id](const auto& module) { return module.id == id; });
	    it != import_modules.end()) {
		return &(*it);
	}

	const auto& export_modules = program.dynamic_info->export_modules;

	if (auto it = std::find_if(export_modules.begin(), export_modules.end(),
	                           [&id](const auto& module) { return module.id == id; });
	    it != export_modules.end()) {
		return &(*it);
	}

	return nullptr;
}

const LibraryId* RuntimeLinker::FindLibrary(const Program& program, const std::string& id) {
	const auto& import_libs = program.dynamic_info->import_libs;

	if (auto it = std::find_if(import_libs.begin(), import_libs.end(),
	                           [&id](const auto& lib) { return lib.id == id; });
	    it != import_libs.end()) {
		return &(*it);
	}

	const auto& export_libs = program.dynamic_info->export_libs;

	if (auto it = std::find_if(export_libs.begin(), export_libs.end(),
	                           [&id](const auto& lib) { return lib.id == id; });
	    it != export_libs.end()) {
		return &(*it);
	}

	return nullptr;
}

void RuntimeLinker::CreateSymbolDatabase(Program* program) {
	KYTY_PROFILER_FUNCTION();

	EXIT_IF(program == nullptr);
	EXIT_IF(program->export_symbols != nullptr);
	EXIT_IF(program->import_symbols != nullptr);

	program->export_symbols = std::make_unique<SymbolDatabase>();
	program->import_symbols = std::make_unique<SymbolDatabase>();

	auto syms = [](Program* program, SymbolDatabase* symbols, bool is_export) {
		if (program->dynamic_info->symbol_table == nullptr ||
		    program->dynamic_info->str_table == nullptr) {
			return;
		}

		for (auto* sym = program->dynamic_info->symbol_table;
		     reinterpret_cast<uint8_t*>(sym) <
		     reinterpret_cast<uint8_t*>(program->dynamic_info->symbol_table) +
		         program->dynamic_info->symbol_table_total_size;
		     sym++) {
			std::string id   = std::string(program->dynamic_info->str_table + sym->st_name);
			auto        bind = sym->GetBind();
			auto        type = sym->GetType();
			auto        ids  = Common::Split(id, '#');

			if (ids.size() == 3) {
				const auto* l = FindLibrary(*program, ids.at(1));
				const auto* m = FindModule(*program, ids.at(2));

				if (l != nullptr && m != nullptr && (bind == STB_GLOBAL || bind == STB_WEAK) &&
				    (type == STT_FUNC || type == STT_OBJECT || type == STT_NOTYPE) &&
				    is_export == (sym->st_value != 0)) {
					SymbolResolve sr {};
					sr.name                 = ids.at(0);
					sr.library              = l->name;
					sr.library_version      = l->version;
					sr.module               = m->name;
					sr.module_version_major = m->version_major;
					sr.module_version_minor = m->version_minor;
					switch (type) {
						case STT_NOTYPE: sr.type = SymbolType::NoType; break;
						case STT_FUNC: sr.type = SymbolType::Func; break;
						case STT_OBJECT: sr.type = SymbolType::Object; break;
						default: sr.type = SymbolType::Unknown; break;
					}
					symbols->Add(sr, (is_export ? sym->st_value + program->base_vaddr : 0));
				}
			}
		}
	};

	syms(program, program->export_symbols.get(), true);
	syms(program, program->import_symbols.get(), false);
}

void RuntimeLinker::SetupTlsHandler(Program* program) {
	EXIT_IF(program == nullptr);
	EXIT_IF(g_tls_main_program != nullptr);
	EXIT_IF(program->elf == nullptr);
	EXIT_IF(program->elf->IsShared());
	EXIT_IF(program->tls.handler_vaddr == 0);

	g_tls_main_program = program;
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
	Libs::Graphics::NativeGpu::CmdTrapSetCode(program->base_vaddr, program->base_vaddr + program->base_size_aligned);
#endif

	auto* code = new (reinterpret_cast<void*>(program->tls.handler_vaddr)) Jit::SafeCall;

	code->SetFunc(TlsMainGetAddr);

	for (uint8_t reg = 1; reg < 16; reg++) {
		if (reg == 4) {
			continue;
		}

		auto* stub = new (reinterpret_cast<void*>(program->tls.handler_vaddr +
		                                          Jit::TlsRegStub::GetOffset(reg))) Jit::TlsRegStub;
		stub->SetFunc(program->tls.handler_vaddr);
		stub->SetOutputReg(reg);
	}

	EXIT_IF(!Libs::LibKernel::Memory::ProtectGuestMemory(program->tls.handler_vaddr,
	                                                     Jit::SafeCall::GetSize(),
	                                                     Common::VirtualMemory::Mode::Execute));
	Common::VirtualMemory::FlushInstructionCache(program->tls.handler_vaddr,
	                                             Jit::SafeCall::GetSize());
}

void RuntimeLinker::DeleteTlss(int thread_id) {
	Common::LockGuard lock(m_mutex);

	for (auto* p: m_programs) {
		DeleteTls(p, thread_id);
	}
}

void RuntimeLinker::SetApplicationHeapApi(void* const api[10]) {
	Common::LockGuard lock(m_mutex);

	if (api == nullptr || api[0] == nullptr || api[1] == nullptr) {
		m_application_heap_malloc         = nullptr;
		m_application_heap_free           = nullptr;
		m_application_heap_posix_memalign = nullptr;
		return;
	}

	m_application_heap_malloc = reinterpret_cast<application_heap_malloc_func_t>(api[0]);
	m_application_heap_free   = reinterpret_cast<application_heap_free_func_t>(api[1]);
	m_application_heap_posix_memalign =
	    reinterpret_cast<application_heap_posix_memalign_func_t>(api[6]);
}

void* RuntimeLinker::ApplicationHeapMemalign(uint64_t alignment, uint64_t size) {
	Common::LockGuard lock(m_mutex);

	if (m_application_heap_posix_memalign != nullptr) {
		void* ptr = nullptr;
		return m_application_heap_posix_memalign(&ptr, alignment, size) == 0 ? ptr : nullptr;
	}

	return nullptr;
}

void* RuntimeLinker::ApplicationHeapMalloc(uint64_t size) {
	Common::LockGuard lock(m_mutex);

	return m_application_heap_malloc != nullptr ? m_application_heap_malloc(size) : nullptr;
}

} // namespace Loader

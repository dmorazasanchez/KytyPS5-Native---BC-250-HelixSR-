#include "graphics/native_gpu/nativeQssr.h"

#include "graphics/native_gpu/gemBacking.h"

#if !KYTY_GEM_BACKING_SUPPORTED

namespace Libs {
namespace LibC {
void InitLibC_1(Loader::SymbolDatabase* s);
}
void InitLibKernel_1(Loader::SymbolDatabase* s);
void InitAgcDriver_1(Loader::SymbolDatabase* s);
} // namespace Libs

namespace Libs::Graphics::NativeGpu::NativeQssr {
std::string PrxPath() { return {}; }
bool        Available() { return false; }
bool        OutputFormatSupported(uint32_t) { return false; }
QssrStarted Start(const QssrStartConfig&) { return {}; }
bool        Emit(const QssrDispatchInput&, std::vector<uint32_t>&) { return false; }
} // namespace Libs::Graphics::NativeGpu::NativeQssr

#else

#include "common/abi.h"
#include "graphics/native_gpu/nativePm4.h"
#include "kernel/memory.h"
#include "libs/libs.h"
#include "loader/runtimeLinker.h"
#include "loader/symbolDatabase.h"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace Libs {
namespace LibC {
void InitLibC_1(Loader::SymbolDatabase* s);
}
void InitLibKernel_1(Loader::SymbolDatabase* s);
void InitAgcDriver_1(Loader::SymbolDatabase* s);
} // namespace Libs

namespace Libs::Graphics::NativeGpu::NativeQssr {
namespace {

namespace Mem = Libs::LibKernel::Memory;

struct MemoryRequirements {
	uint64_t block_size  = 0;
	uint64_t alignment   = 0;
	uint64_t block_count = 0;
};

struct DirectMemoryBlock {
	uint64_t offset = 0;
	uint64_t size   = 0;
};

struct ContextParameters {
	uint32_t                 profile     = 0;
	uint32_t                 reserved    = 0;
	const void*              shared      = nullptr;
	const DirectMemoryBlock* blocks      = nullptr;
	uint64_t                 block_count = 0;
	const char*              name        = nullptr;
	uint16_t                 width       = 0;
	uint16_t                 height      = 0;
	uint32_t                 color_space = 0;
};
static_assert(offsetof(ContextParameters, width) == 0x28);

struct DispatchParameters {
	const uint32_t* output        = nullptr;
	const uint32_t* color         = nullptr;
	const uint32_t* motion        = nullptr;
	const uint32_t* depth         = nullptr;
	const uint32_t* exposure      = nullptr;
	const uint32_t* particle_mask = nullptr;
	float           pre_exposure  = 1.0f;
	uint32_t        x             = 0;
	uint32_t        y             = 0;
	uint32_t        width         = 0;
	uint32_t        height        = 0;
	float           jitter[2]     = {0.0f, 0.0f};
	float           motion_scale[2]  = {1.0f, 1.0f};
	float           motion_offset[2] = {0.0f, 0.0f};
	float           depth_range[2]   = {0.1f, 10000.0f};
	uint8_t         reset         = 0;
	uint8_t         reserved      = 0;
	uint8_t         encoding      = 0;
	uint8_t         particle_bits = 0;
	uint32_t        flags         = 0;
	float           sharpness     = 0.0f;
};
static_assert(sizeof(DispatchParameters) == 0x70);

struct AgcCb {
	uint32_t* bottom      = nullptr;
	uint32_t* top         = nullptr;
	uint32_t* cursor_up   = nullptr;
	uint32_t* cursor_down = nullptr;
	void*     callback    = nullptr;
	void*     user_data   = nullptr;
	uint32_t  reserved_dw = 0;
};
static_assert(sizeof(AgcCb) == 0x38);

using InitFn          = int(KYTY_SYSV_ABI*)();
using GetCtxReqFn     = int(KYTY_SYSV_ABI*)(MemoryRequirements*, const ContextParameters*);
using CreateCtxFn     = int(KYTY_SYSV_ABI*)(void**, const ContextParameters*);
using ReleaseCtxFn    = int(KYTY_SYSV_ABI*)(void*);
using DispatchFn      = int(KYTY_SYSV_ABI*)(void*, AgcCb*, const DispatchParameters*);
using DispatchAsyncFn = int(KYTY_SYSV_ABI*)(void*, AgcCb*, const DispatchParameters*, void*);

// A KFD-backed GPU buffer mapped at IDENTICAL CPU VA == GPU VA, completely outside guest DirectMemory.
struct SameVaBuf {
	uint32_t handle     = 0;
	int      fd         = -1;
	uint64_t kfd_handle = 0;
	uint64_t va         = 0;
	uint64_t size       = 0;
	int64_t  dmem_phys  = -1; // fallback if KFD same-VA mmap unavailable

	bool Alloc(uint64_t bytes, bool uncached, const char* tag) {
		Free();
		const uint64_t sz = (bytes + 0xffffull) & ~0xffffull;
		GemBacking*    gem = Mem::GetGemBacking();
		if (gem != nullptr && gem->CreateKfdBuffer(sz, uncached, &handle, &fd, &va, &kfd_handle)) {
			void* p = ::mmap(reinterpret_cast<void*>(va), sz, PROT_READ | PROT_WRITE,
			                 MAP_SHARED | MAP_FIXED_NOREPLACE, fd, 0);
			if (p == reinterpret_cast<void*>(va)) {
				size = sz;
				std::memset(p, 0, sz);
				return true;
			}
			if (p != MAP_FAILED) ::munmap(p, sz);
			gem->FreeKfdBuffer(handle, fd, kfd_handle);
			handle     = 0;
			fd         = -1;
			kfd_handle = 0;
			va         = 0;
		}
		// Fallback: guest DirectMemory (still GPU-visible at CPU VA == GPU VA).
		int64_t phys = 0;
		if (Mem::KernelAllocateDirectMemory(0, Mem::KernelGetDirectMemorySize(), sz, 0x10000, 0, &phys) != 0) {
			std::fprintf(stderr, "[native QSSR] %s alloc failed (%llu B)\n", tag, static_cast<unsigned long long>(sz));
			return false;
		}
		void* addr = nullptr;
		if (Mem::KernelMapNamedDirectMemory(&addr, sz, 0x33, 0, phys, 0x10000, tag) != 0) {
			Mem::KernelCheckedReleaseDirectMemory(phys, sz);
			return false;
		}
		dmem_phys = phys;
		va        = reinterpret_cast<uint64_t>(addr);
		size      = sz;
		std::memset(addr, 0, sz);
		if (gem != nullptr) gem->PromoteGuestRange(va, sz);
		return true;
	}

	void Free() {
		if (va == 0) return;
		if (dmem_phys >= 0) {
			Mem::KernelMunmap(va, size);
			Mem::KernelCheckedReleaseDirectMemory(dmem_phys, size);
		} else {
			::munmap(reinterpret_cast<void*>(va), size);
			if (GemBacking* gem = Mem::GetGemBacking(); gem != nullptr) {
				gem->FreeKfdBuffer(handle, fd, kfd_handle);
			}
		}
		handle     = 0;
		fd         = -1;
		kfd_handle = 0;
		va         = 0;
		size       = 0;
		dmem_phys  = -1;
	}

	~SameVaBuf() { Free(); }
	SameVaBuf()                            = default;
	SameVaBuf(const SameVaBuf&)            = delete;
	SameVaBuf& operator=(const SameVaBuf&) = delete;
	SameVaBuf(SameVaBuf&& o) noexcept
	    : handle(o.handle), fd(o.fd), kfd_handle(o.kfd_handle), va(o.va), size(o.size), dmem_phys(o.dmem_phys) {
		o.handle = 0;
		o.fd = -1;
		o.kfd_handle = 0;
		o.va = 0;
		o.size = 0;
		o.dmem_phys = -1;
	}
};

// Private mapping table for libScePsmlMfsr2b.prx's KernelMapDirectMemory / KernelMunmap hooks.
// Intercepted ONLY in QSSR's private RuntimeLinker symbol table so QSSR never touches guest DMEM!
std::mutex                    g_map_mutex;
std::map<uint64_t, SameVaBuf> g_ctx_maps;
constexpr int64_t             kQssrSentinelOffset = 0x515353520000ll; // "QSSR" magic offset

int KYTY_SYSV_ABI QssrIsTrinityMode() {
	return 0; // Mfsr2b runs on base PS5 / Oberon; works even if the title runs in Pro mode.
}

int KYTY_SYSV_ABI QssrAgcInit(uint32_t* /*state*/, uint32_t /*ver*/) {
	return 0; // Never overwrite the game's AGC version or consume a register-defaults slot.
}

int KYTY_SYSV_ABI QssrMapDirectMemory(void** addr, size_t len, int /*prot*/, int /*flags*/,
                                      int64_t direct_memory_start, size_t /*alignment*/) {
	if (addr == nullptr || len == 0) return static_cast<int>(0x80020016u); // EINVAL
	if (direct_memory_start != kQssrSentinelOffset) {
		return Mem::KernelMapDirectMemory(addr, len, 0x33, 0, direct_memory_start, 0x10000);
	}
	SameVaBuf buf;
	if (!buf.Alloc(len, false, "qssr_ctx")) {
		return static_cast<int>(0x8002000cu); // ENOMEM
	}
	const uint64_t va = buf.va;
	{
		std::lock_guard lock(g_map_mutex);
		g_ctx_maps.emplace(va, std::move(buf));
	}
	*addr = reinterpret_cast<void*>(va);
	return 0;
}

int KYTY_SYSV_ABI QssrMapNamedDirectMemory(void** addr, size_t len, int prot, int flags,
                                           int64_t direct_memory_start, size_t alignment, const char* /*name*/) {
	return QssrMapDirectMemory(addr, len, prot, flags, direct_memory_start, alignment);
}

int KYTY_SYSV_ABI QssrMunmap(uint64_t vaddr, size_t len) {
	{
		std::lock_guard lock(g_map_mutex);
		if (const auto it = g_ctx_maps.find(vaddr); it != g_ctx_maps.end()) {
			g_ctx_maps.erase(it);
			return 0;
		}
	}
	return Mem::KernelMunmap(vaddr, len);
}

struct Module {
	std::unique_ptr<Loader::RuntimeLinker> linker;
	Loader::Program*                       prog           = nullptr;
	InitFn                                 init           = nullptr;
	GetCtxReqFn                            get_ctx_req    = nullptr;
	CreateCtxFn                            create_ctx     = nullptr;
	ReleaseCtxFn                           release_ctx    = nullptr;
	DispatchFn                             dispatch       = nullptr;
	DispatchAsyncFn                        dispatch_async = nullptr;
	bool                                   tried          = false;
	bool                                   ready          = false;
};

std::mutex g_mod_mutex;
Module&    Mod() {
	static auto* m = new Module(); // lives for process lifetime (never frees PRX split mprotect ranges on exit)
	return *m;
}

bool EnsureLoaded() {
	std::lock_guard lock(g_mod_mutex);
	Module&         m = Mod();
	if (m.ready) return true;
	if (m.tried) return false;
	m.tried = true;

	const std::string path = PrxPath();
	if (path.empty()) {
		std::fprintf(stderr, "[native QSSR] libScePsmlMfsr2b.prx not found (add your own via --setup-qssr or Settings > Updates)\n");
		return false;
	}
	if (Mem::GetGemBacking() == nullptr) {
		std::fprintf(stderr, "[native QSSR] GemBacking unavailable\n");
		return false;
	}

	m.linker = std::make_unique<Loader::RuntimeLinker>();
	Libs::LibC::InitLibC_1(m.linker->Symbols());
	Libs::InitLibKernel_1(m.linker->Symbols());
	Libs::InitAgcDriver_1(m.linker->Symbols());
	// Override ONLY these 5 symbols in QSSR's private symbol table (never affects the game's linker!).
	auto override_fn = [&](const char* nid, void* fn) {
		if (const auto* rec = m.linker->Symbols()->FindByNid(nid, Loader::SymbolType::Func); rec != nullptr) {
			const_cast<Loader::SymbolRecord*>(rec)->vaddr = reinterpret_cast<uint64_t>(fn);
		}
	};
	override_fn("tU5e3f9gSiU", reinterpret_cast<void*>(&QssrIsTrinityMode));
	override_fn("23LRUSvYu1M", reinterpret_cast<void*>(&QssrAgcInit));
	override_fn("L-Q3LEjIbgA", reinterpret_cast<void*>(&QssrMapDirectMemory));
	override_fn("NcaWUxfMNIQ", reinterpret_cast<void*>(&QssrMapNamedDirectMemory));
	override_fn("cQke9UuBQOk", reinterpret_cast<void*>(&QssrMunmap));

	m.prog = m.linker->LoadProgram(path);
	if (m.prog == nullptr) {
		std::fprintf(stderr, "[native QSSR] failed to load %s\n", path.c_str());
		return false;
	}
	m.prog->fail_if_global_not_resolved = false;
	m.linker->RelocateProgram(m.prog);
	if (const int sr = m.linker->StartModule(m.prog, 0, nullptr, nullptr); sr != 0) {
		std::fprintf(stderr, "[native QSSR] StartModule failed: 0x%08x\n", sr);
		return false;
	}

	auto find = [&](const char* nid) { return Loader::RuntimeLinker::FindExportByNid(m.prog, nid); };
	m.init           = reinterpret_cast<InitFn>(find("qK6Ll0jePDs"));
	m.get_ctx_req    = reinterpret_cast<GetCtxReqFn>(find("+f2lu7RLR8w"));
	m.create_ctx     = reinterpret_cast<CreateCtxFn>(find("TYJO30eBgDU"));
	m.release_ctx    = reinterpret_cast<ReleaseCtxFn>(find("SRRwSchoJ8Q"));
	m.dispatch       = reinterpret_cast<DispatchFn>(find("PZazHznDmRk"));
	m.dispatch_async = reinterpret_cast<DispatchAsyncFn>(find("YunkoDVGHH4"));
	if (!m.init || !m.get_ctx_req || !m.create_ctx || !m.release_ctx || !m.dispatch || !m.dispatch_async) {
		std::fprintf(stderr, "[native QSSR] missing required exports in %s\n", path.c_str());
		return false;
	}
	const int ir = m.init();
	if (ir != 0) {
		std::fprintf(stderr, "[native QSSR] init() failed: 0x%08x\n", ir);
		return false;
	}
	m.ready = true;
	std::fprintf(stderr, "[native QSSR] loaded %s (native BC-250 GFX10.13 compute)\n", path.c_str());
	return true;
}

uint32_t BppOf(uint32_t format) {
	switch (format) {
		case 1: return 1;
		case 7:
		case 13: return 2;
		case 71:
		case 65:
		case 64: return 8;
		case 77: return 16;
		default: return 4;
	}
}

uint64_t SurfaceBytes256B(uint32_t w, uint32_t h, uint32_t format) {
	const uint32_t bpp = BppOf(format);
	const uint32_t tw  = bpp >= 8u ? 8u : 8u;
	const uint32_t th  = bpp >= 8u ? 4u : 8u;
	const uint32_t aw  = (w + tw - 1u) & ~(tw - 1u);
	const uint32_t ah  = (h + th - 1u) & ~(th - 1u);
	return static_cast<uint64_t>(aw) * ah * bpp;
}

std::array<uint32_t, 8> MakeTexture256B(uint64_t va, uint32_t w, uint32_t h, uint32_t format) {
	std::array<uint32_t, 8> t {};
	t[0] = static_cast<uint32_t>(va >> 8u);
	t[1] = static_cast<uint32_t>(va >> 40u) | (((w - 1u) & 3u) << 30u) | (format << 20u);
	t[2] = ((w - 1u) >> 2u) | ((h - 1u) << 14u);
	t[3] = (9u << 28u) | (1u << 20u) | 0xfacu; // 2D, SW_256B_S (tile=1), XYZW
	return t;
}

// Sanity check that a T# is 2D, 1 mip, base slice 0, and non-zero address.
bool ValidTex2D(const std::array<uint32_t, 8>& t) {
	const uint64_t base40 = (static_cast<uint64_t>(t[0]) | (static_cast<uint64_t>(t[1] & 0xffu) << 32u)) << 8u;
	const uint32_t type   = t[3] >> 28u;
	const uint32_t last_m = (t[3] >> 16u) & 0xfu;
	const uint32_t base_s = (t[4] >> 16u) & 0x1fffu;
	const uint32_t depth  = t[4] & 0x1fffu;
	return base40 != 0 && type == 9u && last_m == 0u && base_s == 0u && depth == 0u;
}

// Verify translated IB contains no CLEAR_STATE (0x12) or CONTEXT_CONTROL (0x28) that would disturb game gfx state.
bool SafeInlineComputeIb(std::span<const uint32_t> ib) {
	size_t i = 0;
	while (i < ib.size()) {
		const uint32_t hdr  = ib[i];
		const uint32_t type = hdr >> 30u;
		if (type == 2u || hdr == 0xffff1000u) { // Type-2 NOP or AMD GFX10 1-dword Type-3 filler NOP
			i++;
			continue;
		}
		if (type != 3u) {
			std::fprintf(stderr, "[native QSSR] SafeInlineComputeIb: bad type=%u hdr=0x%08x at dw=%zu\n", type, hdr, i);
			return false;
		}
		const uint32_t count = ((hdr >> 16u) & 0x3fffu) + 1u;
		const uint32_t op    = (hdr >> 8u) & 0xffu;
		if (i + 1u + count > ib.size()) {
			std::fprintf(stderr, "[native QSSR] SafeInlineComputeIb: trunc op=0x%02x count=%u at dw=%zu/%zu\n", op, count, i, ib.size());
			return false;
		}
		if (op == 0x12u || op == 0x28u || op == 0x69u) { // CLEAR_STATE / CONTEXT_CONTROL / SET_CONTEXT_REG
			std::fprintf(stderr, "[native QSSR] SafeInlineComputeIb: forbidden op=0x%02x at dw=%zu\n", op, i);
			return false;
		}
		i += 1u + count;
	}
	return true;
}

struct Session {
	static constexpr uint32_t kRingSlots   = 8;
	static constexpr uint32_t kCbSlotBytes = 64u * 1024u;
	static constexpr uint32_t kScratchOff  = kRingSlots * kCbSlotBytes;

	void*      ctx          = nullptr;
	uint32_t   ctx_w        = 0;
	uint32_t   ctx_h        = 0;
	uint64_t   total_bytes  = 0;
	SameVaBuf  cb_ring; // 8 * 64 KiB + 4 KiB scratch (uncached KFD, CPU VA == GPU VA)
	SameVaBuf  scratch_color;
	SameVaBuf  scratch_depth;
	SameVaBuf  scratch_motion;
	SameVaBuf  scratch_output;
	uint32_t   ring_idx     = 0;
	uint64_t   emit_count   = 0;
	std::mutex emit_mutex;

	~Session() {
		if (ctx != nullptr) {
			if (const auto rel = Mod().release_ctx; rel != nullptr) {
				rel(ctx);
			}
			ctx = nullptr;
		}
	}
};

std::mutex               g_active_mutex;
std::shared_ptr<Session> g_active;

bool ReadableFile(const std::string& p) {
	return !p.empty() && ::access(p.c_str(), R_OK) == 0;
}

} // namespace

std::string PrxPath() {
	if (const char* env = std::getenv("KYTY_QSSR_PRX"); env != nullptr && ReadableFile(env)) {
		return env;
	}
	if (const char* data = std::getenv("KYTYPS5_DATA_ROOT"); data != nullptr && data[0] != '\0') {
		std::string p = std::string(data) + "/qssr/libScePsmlMfsr2b.prx";
		if (ReadableFile(p)) return p;
	}
	if (const char* xdg = std::getenv("XDG_DATA_HOME"); xdg != nullptr && xdg[0] != '\0') {
		for (const char* sub: {"/KytyPS5-Beta/qssr/libScePsmlMfsr2b.prx", "/KytyPS5-Native/qssr/libScePsmlMfsr2b.prx"}) {
			std::string p = std::string(xdg) + sub;
			if (ReadableFile(p)) return p;
		}
	}
	if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
		for (const char* sub: {"/.local/share/KytyPS5-Beta/qssr/libScePsmlMfsr2b.prx",
		                       "/.local/share/KytyPS5-Native/qssr/libScePsmlMfsr2b.prx"}) {
			std::string p = std::string(home) + sub;
			if (ReadableFile(p)) return p;
		}
	}
	char exe[4096] {};
	if (const ssize_t n = ::readlink("/proc/self/exe", exe, sizeof(exe) - 1); n > 0) {
		std::filesystem::path dir = std::filesystem::path(std::string(exe, static_cast<size_t>(n))).parent_path();
		std::string           p   = (dir / "qssr" / "libScePsmlMfsr2b.prx").string();
		if (ReadableFile(p)) return p;
	}
	return {};
}

bool Available() {
	return !PrxPath().empty();
}

bool OutputFormatSupported(uint32_t fmt) {
	// Exact IMG_FORMAT bitmask 0x20804100041 (+0x1e) from libScePsmlMfsr2b.prx @ 0x749f:
	// 30 (k11_11_10UNorm), 36 (k11_11_10Float), 50 (k10_10_10_2UNorm),
	// 56 (k8_8_8_8UNorm), 65 (k16_16_16_16UNorm), 71 (k16_16_16_16Float).
	return fmt == 30u || fmt == 36u || fmt == 50u || fmt == 56u || fmt == 65u || fmt == 71u;
}

QssrStarted Start(const QssrStartConfig& cfg) {
	QssrStarted out;
	if (!EnsureLoaded()) return out;

	// Mfsr2b requires intermediate/output dimensions to be multiples of 8 and <= 3840x2160.
	const uint32_t ctx_w = std::clamp((cfg.output_w + 7u) & ~7u, 64u, 3840u);
	const uint32_t ctx_h = std::clamp((cfg.output_h + 7u) & ~7u, 64u, 2160u);

	ContextParameters cp {};
	cp.profile     = 0;
	cp.width       = static_cast<uint16_t>(ctx_w);
	cp.height      = static_cast<uint16_t>(ctx_h);
	cp.color_space = cfg.color_space <= 1u ? cfg.color_space : 0u;

	MemoryRequirements req {};
	int                r = Mod().get_ctx_req(&req, &cp);
	if (r != 0 || req.block_size == 0 || req.block_count != 1) {
		std::fprintf(stderr, "[native QSSR] getContextInitRequirement(%ux%u) failed: 0x%08x\n", ctx_w, ctx_h, r);
		return out;
	}

	auto sess   = std::make_shared<Session>();
	sess->ctx_w = ctx_w;
	sess->ctx_h = ctx_h;

	DirectMemoryBlock blk {static_cast<uint64_t>(kQssrSentinelOffset), req.block_size};
	cp.blocks      = &blk;
	cp.block_count = 1;
	cp.name        = "KytyQssr";
	r              = Mod().create_ctx(&sess->ctx, &cp);
	if (r != 0 || sess->ctx == nullptr) {
		std::fprintf(stderr, "[native QSSR] createContext(%ux%u, %.1f MiB) failed: 0x%08x\n", ctx_w, ctx_h,
		             static_cast<double>(req.block_size) / (1024.0 * 1024.0), r);
		out.no_room = (r == static_cast<int>(0x8002000cu));
		return out;
	}
	uint64_t total = req.block_size;

	const uint64_t ring_bytes = Session::kScratchOff + 4096u;
	if (!sess->cb_ring.Alloc(ring_bytes, true, "qssr_cb_ring")) {
		out.no_room = true;
		return out;
	}
	total += sess->cb_ring.size;

	const uint32_t rw = std::max(cfg.max_render_w, 64u);
	const uint32_t rh = std::max(cfg.max_render_h, 64u);
	auto alloc_scratch = [&](bool want, SameVaBuf& buf, uint32_t w, uint32_t h, uint32_t fmt, const char* tag,
	                         std::array<uint32_t, 8>& tex) -> bool {
		if (!want) return true;
		const uint64_t sz = SurfaceBytes256B(w, h, fmt);
		if (!buf.Alloc(sz, false, tag)) return false;
		tex = MakeTexture256B(buf.va, w, h, fmt);
		total += buf.size;
		return true;
	};
	const uint32_t out_fmt = OutputFormatSupported(cfg.output_format) ? cfg.output_format : 71u;
	if (!alloc_scratch(cfg.scratch_color, sess->scratch_color, rw, rh, cfg.color_format, "qssr_sc_color", out.color_t) ||
	    !alloc_scratch(cfg.scratch_depth, sess->scratch_depth, rw, rh, cfg.depth_format, "qssr_sc_depth", out.depth_t) ||
	    !alloc_scratch(cfg.scratch_motion, sess->scratch_motion, rw, rh, cfg.motion_format, "qssr_sc_motion", out.motion_t) ||
	    !alloc_scratch(cfg.scratch_output, sess->scratch_output, ctx_w, ctx_h, out_fmt, "qssr_sc_output", out.output_t)) {
		out.no_room = true;
		return out;
	}

	sess->total_bytes = total;
	{
		std::lock_guard lock(g_active_mutex);
		g_active = sess;
	}

	out.ok          = true;
	out.total_bytes = total;
	out.ctx_w       = ctx_w;
	out.ctx_h       = ctx_h;
	out.release     = [owned = std::move(sess)]() mutable {
		{
			std::lock_guard lock(g_active_mutex);
			if (g_active == owned) g_active.reset();
		}
		// Wait until any in-progress Emit on `owned` finishes, then release context & KFD buffers.
		{
			std::lock_guard emit_lock(owned->emit_mutex);
		}
		owned.reset();
	};
	std::fprintf(stderr, "[native QSSR] started %ux%u (%.2f MiB, scratch: c=%d d=%d m=%d o=%d)\n", ctx_w, ctx_h,
	             static_cast<double>(total) / (1024.0 * 1024.0), cfg.scratch_color ? 1 : 0, cfg.scratch_depth ? 1 : 0,
	             cfg.scratch_motion ? 1 : 0, cfg.scratch_output ? 1 : 0);
	return out;
}

bool Emit(const QssrDispatchInput& in, std::vector<uint32_t>& out_ib) {
	std::shared_ptr<Session> sess;
	{
		std::lock_guard lock(g_active_mutex);
		sess = g_active;
	}
	if (!sess || sess->ctx == nullptr) return false;
	if (!ValidTex2D(in.color) || !ValidTex2D(in.depth) || !ValidTex2D(in.motion) || !ValidTex2D(in.output)) {
		return false;
	}
	const uint32_t out_fmt = (in.output[1] >> 20u) & 0x1ffu;
	if (!OutputFormatSupported(out_fmt)) return false;
	if (in.render_w == 0 || in.render_h == 0 || in.render_w > sess->ctx_w || in.render_h > sess->ctx_h ||
	    in.render_w * 5u < sess->ctx_w || in.render_h * 5u < sess->ctx_h) {
		return false;
	}

	std::lock_guard emit_lock(sess->emit_mutex);
	const uint32_t  slot       = sess->ring_idx++ & (Session::kRingSlots - 1u);
	auto*           cb_mem     = reinterpret_cast<uint32_t*>(sess->cb_ring.va + static_cast<uint64_t>(slot) * Session::kCbSlotBytes);
	const uint64_t  scratch_va = sess->cb_ring.va + Session::kScratchOff;

	AgcCb cb {};
	cb.bottom      = cb_mem;
	cb.top         = cb_mem + (Session::kCbSlotBytes / 4u);
	cb.cursor_up   = cb.bottom;
	cb.cursor_down = cb.top;

	const bool use_srgb = in.perceptual_srgb;
	const bool has_exp  = in.has_exposure && !use_srgb && ValidTex2D(in.exposure);
	const bool auto_exp = in.auto_exposure && !has_exp && !use_srgb;

	float near_z = (std::isfinite(in.near_z) && in.near_z > 0.0f) ? in.near_z : 0.1f;
	float far_z  = (in.far_z > near_z && (!std::isnan(in.far_z))) ? in.far_z : std::max(near_z * 1000.0f, 10000.0f);

	DispatchParameters dp {};
	dp.output           = in.output.data();
	dp.color            = in.color.data();
	dp.motion           = in.motion.data();
	dp.depth            = in.depth.data();
	dp.exposure         = has_exp ? in.exposure.data() : nullptr;
	dp.particle_mask    = nullptr;
	dp.pre_exposure     = (std::isfinite(in.pre_exposure) && in.pre_exposure > 0.0f) ? in.pre_exposure : 1.0f;
	dp.x                = in.render_x;
	dp.y                = in.render_y;
	dp.width            = in.render_w;
	dp.height           = in.render_h;
	dp.jitter[0]        = std::isfinite(in.jitter[0]) ? in.jitter[0] : 0.0f;
	dp.jitter[1]        = std::isfinite(in.jitter[1]) ? in.jitter[1] : 0.0f;
	dp.motion_scale[0]  = std::isfinite(in.mv_scale[0]) ? in.mv_scale[0] : 1.0f;
	dp.motion_scale[1]  = std::isfinite(in.mv_scale[1]) ? in.mv_scale[1] : 1.0f;
	dp.motion_offset[0] = std::isfinite(in.mv_offset[0]) ? in.mv_offset[0] : 0.0f;
	dp.motion_offset[1] = std::isfinite(in.mv_offset[1]) ? in.mv_offset[1] : 0.0f;
	dp.depth_range[0]   = near_z;
	dp.depth_range[1]   = far_z;
	dp.reset            = (in.reset || sess->emit_count == 0) ? 1u : 0u;
	dp.encoding         = use_srgb ? 1u : 0u;
	dp.flags            = (in.reverse_depth ? 1u : 0u) | (auto_exp ? 2u : 0u);
	dp.sharpness        = std::isfinite(in.sharpness) ? std::clamp(in.sharpness, 0.0f, 1.0f) : 0.0f;

	const int dr = in.compute_ring ? Mod().dispatch_async(sess->ctx, &cb, &dp, nullptr)
	                               : Mod().dispatch(sess->ctx, &cb, &dp);
	if (dr != 0) {
		if (sess->emit_count < 4) {
			std::fprintf(stderr, "[native QSSR] dispatch failed: 0x%08x (render=%ux%u ctx=%ux%u fmt=%u)\n", dr,
			             in.render_w, in.render_h, sess->ctx_w, sess->ctx_h, out_fmt);
		}
		return false;
	}
	const size_t used_dw = static_cast<size_t>(cb.cursor_up - cb.bottom);
	if (used_dw == 0 || used_dw > Session::kCbSlotBytes / 4u) return false;

	// Translate QSSR's AGC PM4 into pure native BC-250 compute PM4 with NO graphics preamble!
	class QssrOracle final: public LabelOracle {
	public:
		bool GpuWritable(uint64_t) override { return true; }
		Plan PlanWait(const WaitCond&) override { return Plan::Native; }
	};
	QssrOracle    oracle;
	Pm4Translator tr;
	tr.SetComputeRing(in.compute_ring);
	tr.SetNativeLabels(&oracle, scratch_va);
	tr.SetNoPreamble(true);
	tr.SetTranslateFast(true);
	const auto tr_res = tr.Translate({cb.bottom, used_dw});
	if (!tr_res.ok || tr_res.ib.empty() || !SafeInlineComputeIb(tr_res.ib)) {
		if (sess->emit_count < 4) {
			std::fprintf(stderr, "[native QSSR] PM4 translate rejected (ok=%d dw=%zu op=0x%02x)\n", tr_res.ok ? 1 : 0,
			             tr_res.ib.size(), tr_res.unknown_op);
		}
		return false;
	}

	size_t emit_dw = tr_res.ib.size();
	while (emit_dw > 0 && tr_res.ib[emit_dw - 1] == 0xffff1000u) emit_dw--;
	out_ib.insert(out_ib.end(), tr_res.ib.begin(), tr_res.ib.begin() + static_cast<ptrdiff_t>(emit_dw));
	sess->emit_count++;
	return true;
}

} // namespace Libs::Graphics::NativeGpu::NativeQssr

#endif

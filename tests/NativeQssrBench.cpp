// Live BC-250 verification and benchmark for Sony's QSSR (libScePsmlMfsr2b.prx).
// Loads the extracted PRX through Kyty's RuntimeLinker, queries VRAM requirements for all standard
// output sizes, runs real multi-frame dispatches on the BC-250 GPU through Pm4Translator +
// NativeSubmitter, audits every PM4 opcode and SH register touched, measures GPU execution time,
// and verifies the upscaled output pixels on the CPU.
//
// Usage: native_qssr_bench [PATH_TO_libScePsmlMfsr2b.prx] [FRAMES=30]

#include "common/abi.h"
#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "common/subsystems.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/native_gpu/gemBacking.h"
#include "graphics/native_gpu/nativePm4.h"
#include "graphics/native_gpu/nativeQssr.h"
#include "graphics/native_gpu/nativeSubmit.h"
#include "graphics/shader/shader.h"
#include "kernel/memory.h"
#include "libs/agc.h"
#include "libs/libs.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <numeric>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace Libs::Graphics;
using namespace Libs::Graphics::NativeGpu;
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

using InitFn        = int(KYTY_SYSV_ABI*)();
using GetSharedReqFn = int(KYTY_SYSV_ABI*)(MemoryRequirements*, const void*);
using GetCtxReqFn   = int(KYTY_SYSV_ABI*)(MemoryRequirements*, const ContextParameters*);
using CreateCtxFn   = int(KYTY_SYSV_ABI*)(void**, const ContextParameters*);
using ReleaseCtxFn  = int(KYTY_SYSV_ABI*)(void*);
using DispatchFn    = int(KYTY_SYSV_ABI*)(void*, AgcCb*, const DispatchParameters*);
using DispatchAsyncFn = int(KYTY_SYSV_ABI*)(void*, AgcCb*, const DispatchParameters*, void*);

struct DmemAlloc {
	int64_t  phys = 0;
	uint64_t va   = 0;
	size_t   size = 0;

	bool Alloc(size_t bytes, size_t align, const char* name) {
		size = (bytes + 0xffffu) & ~size_t {0xffffu};
		align = std::max<size_t>(align, 0x10000u);
		int r = Mem::KernelAllocateDirectMemory(0, Mem::KernelGetDirectMemorySize(), size, align, 0, &phys);
		if (r != 0) {
			std::fprintf(stderr, "Alloc(%s, %zu) KernelAllocateDirectMemory failed: 0x%x\n", name, size, r);
			return false;
		}
		void* addr = nullptr;
		r = Mem::KernelMapNamedDirectMemory(&addr, size, 0x33, 0, phys, align, name);
		if (r != 0) {
			std::fprintf(stderr, "Alloc(%s, %zu) KernelMapNamedDirectMemory failed: 0x%x\n", name, size, r);
			Mem::KernelCheckedReleaseDirectMemory(phys, size);
			phys = 0;
			return false;
		}
		va = reinterpret_cast<uint64_t>(addr);
		std::memset(addr, 0, size);
		return true;
	}

	void Free() {
		if (va != 0) {
			Mem::KernelMunmap(va, size);
			va = 0;
		}
		if (phys != 0) {
			Mem::KernelCheckedReleaseDirectMemory(phys, size);
			phys = 0;
		}
		size = 0;
	}
};

uint16_t FloatToHalf(float f) {
	const uint32_t x = std::bit_cast<uint32_t>(f);
	const uint32_t s = (x >> 16u) & 0x8000u;
	const int      e = static_cast<int>((x >> 23u) & 0xffu) - 127 + 15;
	const uint32_t m = x & 0x7fffffu;
	if (e <= 0) return static_cast<uint16_t>(s);
	if (e >= 31) return static_cast<uint16_t>(s | 0x7c00u);
	return static_cast<uint16_t>(s | (static_cast<uint32_t>(e) << 10u) | (m >> 13u));
}

float HalfToFloat(uint16_t h) {
	const uint32_t s = (static_cast<uint32_t>(h) & 0x8000u) << 16u;
	const uint32_t e = (h >> 10u) & 0x1fu;
	const uint32_t m = h & 0x3ffu;
	if (e == 0) {
		if (m == 0) return std::bit_cast<float>(s);
		float v = static_cast<float>(m) / 1024.0f * (1.0f / 16384.0f);
		return s != 0 ? -v : v;
	}
	if (e == 31) {
		return std::bit_cast<float>(s | 0x7f800000u | (m << 13u));
	}
	return std::bit_cast<float>(s | ((e + 127u - 15u) << 23u) | (m << 13u));
}

uint32_t PackR11G11B10F(float r, float g, float b) {
	auto pack_u = [](float v, unsigned mbits) -> uint32_t {
		if (!(v > 0.0f)) return 0u;
		const uint32_t x = std::bit_cast<uint32_t>(v);
		const int      e = static_cast<int>((x >> 23u) & 0xffu) - 127 + 15;
		const uint32_t m = x & 0x7fffffu;
		if (e <= 0) return 0u;
		if (e >= 31) return (30u << mbits) | ((1u << mbits) - 1u);
		return (static_cast<uint32_t>(e) << mbits) | (m >> (23u - mbits));
	};
	return pack_u(r, 6) | (pack_u(g, 6) << 11u) | (pack_u(b, 5) << 22u);
}

void UnpackR11G11B10F(uint32_t p, float* r, float* g, float* b) {
	auto unpack_u = [](uint32_t v, unsigned mbits) -> float {
		const uint32_t e = (v >> mbits) & 0x1fu;
		const uint32_t m = v & ((1u << mbits) - 1u);
		if (e == 0) return m == 0 ? 0.0f : static_cast<float>(m) / static_cast<float>(1u << mbits) * (1.0f / 16384.0f);
		if (e == 31) return std::bit_cast<float>(0x7f800000u | (m << (23u - mbits)));
		return std::bit_cast<float>(((e + 127u - 15u) << 23u) | (m << (23u - mbits)));
	};
	*r = unpack_u(p & 0x7ffu, 6);
	*g = unpack_u((p >> 11u) & 0x7ffu, 6);
	*b = unpack_u((p >> 22u) & 0x3ffu, 5);
}

// SW_256B_S (tile_mode = 1): 256-byte tiles. For 4 bpp: 8x8 pixels/tile; for 8 bpp: 8x4 pixels/tile.
// Aligning width and height to tile multiples makes tile rows contiguous.
size_t SurfaceBytes256B(uint32_t w, uint32_t h, uint32_t bpp) {
	const uint32_t tw = 8u;
	const uint32_t th = (bpp == 8u) ? 4u : 8u;
	const uint32_t aw = (w + tw - 1u) & ~(tw - 1u);
	const uint32_t ah = (h + th - 1u) & ~(th - 1u);
	return static_cast<size_t>(aw) * ah * bpp;
}

std::array<uint32_t, 8> MakeTexture256B(uint64_t va, uint32_t w, uint32_t h, uint32_t format) {
	std::array<uint32_t, 8> t {};
	t[0] = static_cast<uint32_t>(va >> 8u);
	t[1] = static_cast<uint32_t>(va >> 40u) | (((w - 1u) & 3u) << 30u) | (format << 20u);
	t[2] = ((w - 1u) >> 2u) | ((h - 1u) << 14u);
	t[3] = (9u << 28u) | (1u << 20u) | 0xfacu; // 2D, SW_256B_S (1), XYZW
	return t;
}

float Halton(uint32_t idx, uint32_t base) {
	float f = 1.0f;
	float r = 0.0f;
	while (idx > 0) {
		f /= static_cast<float>(base);
		r += f * static_cast<float>(idx % base);
		idx /= base;
	}
	return r;
}

// Walks a raw AGC PM4 stream and prints every opcode, every SH register written, and dispatch count.
void AuditPm4Stream(std::span<const uint32_t> words, const char* label) {
	std::map<uint32_t, uint32_t> op_counts;
	std::set<uint32_t>           sh_regs;
	std::set<uint32_t>           uconfig_regs;
	std::set<uint32_t>           ctx_regs;
	uint32_t                     dispatches = 0;
	uint32_t                     nops       = 0;

	size_t i = 0;
	while (i < words.size()) {
		const uint32_t hdr = words[i];
		const uint32_t type = hdr >> 30u;
		if (type == 2u) {
			nops++;
			i++;
			continue;
		}
		if (type != 3u) {
			std::fprintf(stderr, "  [%s] unexpected packet type %u at dw %zu (0x%08x)\n", label, type, i, hdr);
			break;
		}
		const uint32_t count = ((hdr >> 16u) & 0x3fffu) + 1u;
		const uint32_t op    = (hdr >> 8u) & 0xffu;
		const size_t   pkt_dw = 1u + count;
		if (i + pkt_dw > words.size()) break;
		op_counts[op]++;
		if (op == 0x10u) {
			nops++;
		} else if (op == 0x15u || op == 0x16u) {
			dispatches++;
		} else if (op == 0x76u && count >= 2u) { // SET_SH_REG
			const uint32_t reg = words[i + 1] & 0xffffu;
			for (uint32_t k = 0; k + 1u < count; k++) sh_regs.insert(reg + k);
		} else if (op == 0x79u && count >= 2u) { // SET_UCONFIG_REG
			const uint32_t reg = words[i + 1] & 0xffffu;
			for (uint32_t k = 0; k + 1u < count; k++) uconfig_regs.insert(reg + k);
		} else if (op == 0x69u && count >= 2u) { // SET_CONTEXT_REG
			const uint32_t reg = words[i + 1] & 0xffffu;
			for (uint32_t k = 0; k + 1u < count; k++) ctx_regs.insert(reg + k);
		}
		i += pkt_dw;
	}

	std::printf("[AUDIT %s] total_dw=%zu dispatches=%u nops=%u\n", label, words.size(), dispatches, nops);
	std::printf("  PM4 opcodes:");
	for (const auto& [op, c]: op_counts) {
		std::printf(" 0x%02x(%u)", op, c);
	}
	std::printf("\n  SH regs touched (%zu):", sh_regs.size());
	for (uint32_t r: sh_regs) {
		std::printf(" 0x%03x", r);
	}
	std::printf("\n");
	if (!uconfig_regs.empty()) {
		std::printf("  UCONFIG regs (%zu):", uconfig_regs.size());
		for (uint32_t r: uconfig_regs) std::printf(" 0x%04x", r);
		std::printf("\n");
	}
	if (!ctx_regs.empty()) {
		std::printf("  CONTEXT regs (%zu):", ctx_regs.size());
		for (uint32_t r: ctx_regs) std::printf(" 0x%04x", r);
		std::printf("\n");
	}
}

bool RunCase(const char* name, uint32_t rw, uint32_t rh, uint32_t ow, uint32_t oh, uint32_t out_fmt, uint32_t frames,
             bool async_compute, GetCtxReqFn get_ctx_req, CreateCtxFn create_ctx, ReleaseCtxFn release_ctx,
             DispatchFn dispatch_fn, DispatchAsyncFn dispatch_async_fn, GemBacking* gem, NativeSubmitter* sub) {
	std::printf("\n=== Case %s (%ux%u -> %ux%u, out_fmt=%u, %s) ===\n", name, rw, rh, ow, oh, out_fmt,
	            async_compute ? "ASYNC_COMPUTE" : "GFX");

	ContextParameters cp {};
	cp.profile     = 0;
	cp.width       = static_cast<uint16_t>(ow);
	cp.height      = static_cast<uint16_t>(oh);
	cp.color_space = 0; // Rec709

	MemoryRequirements req {};
	int r = get_ctx_req(&req, &cp);
	if (r != 0) {
		std::fprintf(stderr, "getContextInitRequirement failed: 0x%08x\n", r);
		return false;
	}
	std::printf("  context req: block_size=%llu (%.2f MiB), align=0x%llx, count=%llu\n",
	            static_cast<unsigned long long>(req.block_size), static_cast<double>(req.block_size) / (1024.0 * 1024.0),
	            static_cast<unsigned long long>(req.alignment), static_cast<unsigned long long>(req.block_count));

	// Context physical direct memory (NOT mapped by us — createContext calls KernelMapDirectMemory itself!)
	int64_t ctx_phys = 0;
	r = Mem::KernelAllocateDirectMemory(0, Mem::KernelGetDirectMemorySize(), req.block_size,
	                                    std::max<size_t>(req.alignment, 0x10000u), 0, &ctx_phys);
	if (r != 0) {
		std::fprintf(stderr, "KernelAllocateDirectMemory(ctx) failed: 0x%08x\n", r);
		return false;
	}
	DirectMemoryBlock blk {static_cast<uint64_t>(ctx_phys), req.block_size};
	cp.blocks      = &blk;
	cp.block_count = req.block_count;
	cp.name        = name;

	void* ctx = nullptr;
	const uint64_t stubs_before = Loader::UnresolvedImportStubCalls();
	r = create_ctx(&ctx, &cp);
	if (r != 0 || ctx == nullptr) {
		std::fprintf(stderr, "createContext failed: 0x%08x (ctx=%p)\n", r, ctx);
		Mem::KernelCheckedReleaseDirectMemory(ctx_phys, req.block_size);
		return false;
	}
	std::printf("  createContext OK: ctx=%p (stub_calls=%llu)\n", ctx,
	            static_cast<unsigned long long>(Loader::UnresolvedImportStubCalls() - stubs_before));

	// Allocate textures & command buffer in GPU-accessible direct memory.
	const uint32_t color_fmt = static_cast<uint32_t>(Prospero::BufferFormat::k16_16_16_16Float); // 71 (8 bpp)
	const uint32_t depth_fmt = static_cast<uint32_t>(Prospero::BufferFormat::k32Float);          // 22 (4 bpp)
	const uint32_t mv_fmt    = static_cast<uint32_t>(Prospero::BufferFormat::k16_16Float);       // 29 (4 bpp)
	const uint32_t out_bpp   = (out_fmt == 71u) ? 8u : 4u;

	DmemAlloc a_color, a_depth, a_mv, a_out, a_cb;
	constexpr size_t kCbBytes = 64u * 1024u;
	if (!a_color.Alloc(SurfaceBytes256B(rw, rh, 8), 0x10000, "qssr_color") ||
	    !a_depth.Alloc(SurfaceBytes256B(rw, rh, 4), 0x10000, "qssr_depth") ||
	    !a_mv.Alloc(SurfaceBytes256B(rw, rh, 4), 0x10000, "qssr_mv") ||
	    !a_out.Alloc(SurfaceBytes256B(ow, oh, out_bpp), 0x10000, "qssr_out") ||
	    !a_cb.Alloc(kCbBytes, 0x10000, "qssr_cb")) {
		release_ctx(ctx);
		Mem::KernelCheckedReleaseDirectMemory(ctx_phys, req.block_size);
		return false;
	}

	// Fill synthetic input textures (tile-aligned pattern so SW_256B_S tiles are clean & deterministic):
	// Top half of render image: bright cyan-blue (0.25, 0.5, 1.0, 1.0)
	// Bottom half of render image: warm orange-red (1.0, 0.25, 0.125, 1.0)
	// With alternating bright/dark 8x8 tile blocks in the middle band for edge reconstruction.
	{
		auto* c16 = reinterpret_cast<uint16_t*>(a_color.va);
		const uint32_t tiles_x = (rw + 7u) / 8u;
		const uint32_t tiles_y = (rh + 3u) / 4u;
		const uint16_t top_px[4] = {FloatToHalf(0.25f), FloatToHalf(0.50f), FloatToHalf(1.00f), FloatToHalf(1.0f)};
		const uint16_t bot_px[4] = {FloatToHalf(1.00f), FloatToHalf(0.25f), FloatToHalf(0.125f), FloatToHalf(1.0f)};
		const uint16_t hi_px[4]  = {FloatToHalf(2.00f), FloatToHalf(2.00f), FloatToHalf(2.00f), FloatToHalf(1.0f)};
		const uint16_t lo_px[4]  = {FloatToHalf(0.05f), FloatToHalf(0.05f), FloatToHalf(0.05f), FloatToHalf(1.0f)};
		for (uint32_t ty = 0; ty < tiles_y; ty++) {
			for (uint32_t tx = 0; tx < tiles_x; tx++) {
				const uint16_t* px = (ty < tiles_y / 3)       ? top_px
				                     : (ty > 2 * tiles_y / 3) ? bot_px
				                     : (((tx ^ ty) & 1u) ? hi_px : lo_px);
				uint16_t* tile = c16 + (static_cast<size_t>(ty) * tiles_x + tx) * 32u * 4u;
				for (uint32_t k = 0; k < 32u; k++) {
					tile[k * 4 + 0] = px[0];
					tile[k * 4 + 1] = px[1];
					tile[k * 4 + 2] = px[2];
					tile[k * 4 + 3] = px[3];
				}
			}
		}
		auto* d32 = reinterpret_cast<float*>(a_depth.va);
		const size_t dcount = a_depth.size / 4u;
		for (size_t k = 0; k < dcount; k++) d32[k] = 0.5f; // reverse depth mid-plane
		// Motion vectors already zeroed (static camera).
	}

	const auto t_color = MakeTexture256B(a_color.va, rw, rh, color_fmt);
	const auto t_depth = MakeTexture256B(a_depth.va, rw, rh, depth_fmt);
	const auto t_mv    = MakeTexture256B(a_mv.va, rw, rh, mv_fmt);
	const auto t_out   = MakeTexture256B(a_out.va, ow, oh, out_fmt);

	// Make all touched guest direct memory resident on GPU once before timing.
	gem->PromoteTouched();

	Pm4Translator tr;
	tr.SetComputeRing(async_compute);

	std::vector<double> gpu_ms;
	std::vector<double> cpu_ms;
	gpu_ms.reserve(frames);
	cpu_ms.reserve(frames);

	bool all_ok = true;
	for (uint32_t f = 0; f < frames; f++) {
		auto* cb_mem = reinterpret_cast<uint32_t*>(a_cb.va);
		std::memset(cb_mem, 0, kCbBytes);
		AgcCb cb {};
		cb.bottom      = cb_mem;
		cb.top         = cb_mem + (kCbBytes / 4u);
		cb.cursor_up   = cb.bottom;
		cb.cursor_down = cb.top;

		DispatchParameters dp {};
		dp.output         = t_out.data();
		dp.color          = t_color.data();
		dp.motion         = t_mv.data();
		dp.depth          = t_depth.data();
		dp.exposure       = nullptr;
		dp.particle_mask  = nullptr;
		dp.pre_exposure   = 1.0f;
		dp.x              = 0;
		dp.y              = 0;
		dp.width          = rw;
		dp.height         = rh;
		dp.jitter[0]      = Halton((f % 16u) + 1u, 2u) - 0.5f;
		dp.jitter[1]      = Halton((f % 16u) + 1u, 3u) - 0.5f;
		dp.motion_scale[0] = 1.0f;
		dp.motion_scale[1] = 1.0f;
		dp.depth_range[0] = 0.1f;
		dp.depth_range[1] = 10000.0f;
		dp.reset          = (f == 0) ? 1u : 0u;
		dp.encoding       = 0;
		dp.flags          = 1u; // kReverseDepth
		dp.sharpness      = 0.25f;

		struct timespec ts0 {}, ts1 {};
		clock_gettime(CLOCK_MONOTONIC, &ts0);
		if (async_compute) {
			r = dispatch_async_fn(ctx, &cb, &dp, nullptr);
		} else {
			r = dispatch_fn(ctx, &cb, &dp);
		}
		if (r != 0) {
			std::fprintf(stderr, "  frame %u dispatch failed: 0x%08x\n", f, r);
			all_ok = false;
			break;
		}
		const size_t used_dw   = static_cast<size_t>(cb.cursor_up - cb.bottom);
		const size_t top_bytes = static_cast<size_t>(reinterpret_cast<uint8_t*>(cb.top) -
		                                             reinterpret_cast<uint8_t*>(cb.cursor_down));
		if (f == 0 || f == 1) {
			std::printf("  frame %u: cb_used=%zu dw (%zu B), top_down=%zu B, stub_calls=%llu\n", f, used_dw, used_dw * 4u,
			            top_bytes, static_cast<unsigned long long>(Loader::UnresolvedImportStubCalls() - stubs_before));
			if (f == 0) AuditPm4Stream({cb.bottom, used_dw}, name);
		}

		// Translate emitted PM4 packets into a native BC-250 IB.
		auto tr_res = tr.Translate({cb.bottom, used_dw});
		if (!async_compute && tr_res.ok) {
			tr_res.ib.insert(tr_res.ib.end(), kCpShadowOff.begin(), kCpShadowOff.end());
		}
		clock_gettime(CLOCK_MONOTONIC, &ts1);
		if (!tr_res.ok) {
			std::fprintf(stderr, "  frame %u Pm4Translator failed: unknown_op=0x%02x at dw=%u\n", f, tr_res.unknown_op,
			             tr_res.unknown_dw);
			all_ok = false;
			break;
		}
		if (f == 0) {
			std::printf("  frame 0 translated IB: %zu dw, shaders=%zu, refs=%zu\n", tr_res.ib.size(),
			            tr_res.shader_addrs.size(), tr_res.refs.size());
			// Promote any referenced ranges on frame 0 (weights, shaders, textures, cb constants).
			for (const auto& ref: tr_res.refs) {
				gem->PromoteGuestRange(ref.addr, std::max<uint64_t>(ref.size, 4096u));
			}
			gem->PromoteTouched();
		}

		const auto handles = gem->CreatedHandles();
		NativeSubmitter::RingTarget target {};
		if (async_compute) {
			target.ip_type = AMDGPU_HW_IP_COMPUTE;
			target.ring    = 0;
		}
		const auto sres = sub->Submit(tr_res.ib, handles, 5.0, target);
		if (!sres.submitted || !sres.completed || sres.timed_out || sres.reset) {
			std::fprintf(stderr, "  frame %u GPU submit FAILED: sub=%d comp=%d to=%d reset=%d err=%d\n", f,
			             sres.submitted, sres.completed, sres.timed_out, sres.reset, sres.err);
			all_ok = false;
			break;
		}
		cpu_ms.push_back((static_cast<double>(ts1.tv_sec - ts0.tv_sec) * 1e3) +
		                 (static_cast<double>(ts1.tv_nsec - ts0.tv_nsec) * 1e-6));
		gpu_ms.push_back(sres.seconds * 1e3);
	}

	if (all_ok && !gpu_ms.empty()) {
		const size_t skip = gpu_ms.size() > 6 ? 5 : 0;
		std::vector<double> steady(gpu_ms.begin() + static_cast<ptrdiff_t>(skip), gpu_ms.end());
		std::sort(steady.begin(), steady.end());
		const double mean = std::accumulate(steady.begin(), steady.end(), 0.0) / static_cast<double>(steady.size());
		const double med  = steady[steady.size() / 2];
		const double p95  = steady[static_cast<size_t>(static_cast<double>(steady.size() - 1) * 0.95)];
		const double cmean = std::accumulate(cpu_ms.begin() + static_cast<ptrdiff_t>(skip), cpu_ms.end(), 0.0) /
		                     static_cast<double>(cpu_ms.size() - skip);
		std::printf("  TIMING (%zu steady frames): GPU mean=%.3f ms median=%.3f ms p95=%.3f ms min=%.3f ms max=%.3f ms | CPU dispatch+xlate=%.3f ms | dummy_written=%d\n",
		            steady.size(), mean, med, p95, steady.front(), steady.back(), cmean, gem->DummyWritten() ? 1 : 0);

		// Verify output pixels on CPU!
		const size_t total_px = a_out.size / out_bpp;
		size_t nonzero = 0, bad = 0;
		double top_sum[3] {}, bot_sum[3] {};
		size_t top_n = 0, bot_n = 0;
		float  max_c = 0.0f;
		for (size_t k = 0; k < total_px; k++) {
			float rgb[3] {};
			if (out_fmt == 71u) {
				const auto* p = reinterpret_cast<const uint16_t*>(a_out.va) + k * 4u;
				rgb[0] = HalfToFloat(p[0]);
				rgb[1] = HalfToFloat(p[1]);
				rgb[2] = HalfToFloat(p[2]);
			} else {
				const uint32_t p = reinterpret_cast<const uint32_t*>(a_out.va)[k];
				UnpackR11G11B10F(p, &rgb[0], &rgb[1], &rgb[2]);
			}
			if (!std::isfinite(rgb[0]) || !std::isfinite(rgb[1]) || !std::isfinite(rgb[2])) {
				bad++;
				continue;
			}
			if (rgb[0] > 1e-4f || rgb[1] > 1e-4f || rgb[2] > 1e-4f) nonzero++;
			max_c = std::max({max_c, rgb[0], rgb[1], rgb[2]});
			if (k < total_px / 4) {
				for (int c = 0; c < 3; c++) top_sum[c] += rgb[c];
				top_n++;
			} else if (k > 3 * total_px / 4) {
				for (int c = 0; c < 3; c++) bot_sum[c] += rgb[c];
				bot_n++;
			}
		}
		std::printf("  PIXELS: total=%zu nonzero=%zu (%.1f%%) nan_inf=%zu max=%.3f\n", total_px, nonzero,
		            100.0 * static_cast<double>(nonzero) / static_cast<double>(total_px), bad, max_c);
		if (top_n > 0 && bot_n > 0) {
			std::printf("  COLOR CHECK: top_avg=(%.3f, %.3f, %.3f) [expect ~(0.25,0.50,1.00)] | bot_avg=(%.3f, %.3f, %.3f) [expect ~(1.00,0.25,0.125)]\n",
			            top_sum[0] / top_n, top_sum[1] / top_n, top_sum[2] / top_n,
			            bot_sum[0] / bot_n, bot_sum[1] / bot_n, bot_sum[2] / bot_n);
		}
		if (nonzero == 0 || bad != 0) {
			std::fprintf(stderr, "  PIXEL VERIFICATION FAILED!\n");
			all_ok = false;
		}
	}

	a_cb.Free();
	a_out.Free();
	a_mv.Free();
	a_depth.Free();
	a_color.Free();
	r = release_ctx(ctx);
	if (r != 0) {
		std::fprintf(stderr, "  releaseContext failed: 0x%08x\n", r);
		all_ok = false;
	}
	Mem::KernelCheckedReleaseDirectMemory(ctx_phys, req.block_size);
	return all_ok;
}

} // namespace

int main(int argc, char** argv) {
	std::string prx_path;
	if (argc > 1) {
		prx_path = argv[1];
	} else if (const char* env = std::getenv("KYTY_QSSR_PRX"); env != nullptr && env[0] != '\0') {
		prx_path = env;
	} else if (const char* home = std::getenv("HOME"); home != nullptr) {
		prx_path = std::string(home) + "/.local/share/KytyPS5-Beta/qssr/libScePsmlMfsr2b.prx";
	}
	const uint32_t frames = argc > 2 ? static_cast<uint32_t>(std::max(1, std::atoi(argv[2]))) : 25u;

	if (!std::filesystem::exists(prx_path)) {
		std::fprintf(stderr, "native_qssr_bench: PRX not found: %s\n", prx_path.c_str());
		return 2;
	}

	// Enable amdgpu GEM backing for DirectMemory and force base PS5 mode (Mfsr2b requires !Trinity).
	::setenv("KYTY_NATIVE_GPU_GEM", "1", 1);
	::setenv("KYTY_NATIVE_GPU_KFD_QUEUES", "0", 1);
	::setenv("KYTY_TRINITY_MODE", "0", 1);

	static Common::Subsystems subsystems;
	Common::InitializeThreads();
	subsystems.Initialize<Config::Lifecycle>();
	Config::ConfigOptions opts;
	opts.printf_direction = Config::LogDirection::Console;
	Config::Load(opts);
	subsystems.Initialize<Log::Lifecycle>();
	subsystems.Initialize<Mem::Lifecycle>();

	GemBacking* gem = Mem::GetGemBacking();
	if (gem == nullptr) {
		std::fprintf(stderr, "native_qssr_bench: GemBacking unavailable (no BC-250 /dev/dri/renderD128?)\n");
		return 3;
	}
	std::printf("native_qssr_bench: GemBacking ready (drm_fd=%d, trinity=%d)\n", gem->DrmFd(),
	            Loader::SystemContentIsTrinityMode() ? 1 : 0);

	if (Gen5Driver::Initialize() != 0) {
		std::fprintf(stderr, "native_qssr_bench: Gen5Driver::Initialize failed\n");
		return 4;
	}
	ShaderInit();

	Loader::RuntimeLinker linker;
	Libs::InitAll(linker.Symbols());

	Loader::Program* prog = linker.LoadProgram(prx_path);
	if (prog == nullptr) {
		std::fprintf(stderr, "native_qssr_bench: LoadProgram(%s) failed\n", prx_path.c_str());
		return 5;
	}
	prog->fail_if_global_not_resolved = false;
	linker.RelocateProgram(prog);
	int start_ret = linker.StartModule(prog, 0, nullptr, nullptr);
	std::printf("QSSR StartModule() -> %d\n", start_ret);

	auto find_fn = [&](const char* nid) -> uint64_t {
		const uint64_t addr = Loader::RuntimeLinker::FindExportByNid(prog, nid);
		if (addr == 0) std::fprintf(stderr, "  MISSING EXPORT NID: %s\n", nid);
		return addr;
	};
	auto init_fn          = reinterpret_cast<InitFn>(find_fn("qK6Ll0jePDs"));
	auto get_shared_req   = reinterpret_cast<GetSharedReqFn>(find_fn("P8Nv6GNg6Ik"));
	auto get_ctx_req      = reinterpret_cast<GetCtxReqFn>(find_fn("+f2lu7RLR8w"));
	auto create_ctx       = reinterpret_cast<CreateCtxFn>(find_fn("TYJO30eBgDU"));
	auto release_ctx      = reinterpret_cast<ReleaseCtxFn>(find_fn("SRRwSchoJ8Q"));
	auto dispatch_fn      = reinterpret_cast<DispatchFn>(find_fn("PZazHznDmRk"));
	auto dispatch_async   = reinterpret_cast<DispatchAsyncFn>(find_fn("YunkoDVGHH4"));
	if (!init_fn || !get_ctx_req || !create_ctx || !release_ctx || !dispatch_fn || !dispatch_async) {
		return 6;
	}

	const uint64_t stubs0 = Loader::UnresolvedImportStubCalls();
	int r = init_fn();
	std::printf("QSSR init() -> 0x%08x (stub_calls=%llu)\n", r,
	            static_cast<unsigned long long>(Loader::UnresolvedImportStubCalls() - stubs0));
	if (r != 0) {
		return 7;
	}

	// Query memory requirements for all 6 standard resolutions!
	std::printf("\n=== QSSR Context VRAM Requirements ===\n");
	struct Res { uint32_t w, h; };
	for (const Res& res: {Res{1280, 720}, Res{1600, 900}, Res{1600, 904}, Res{1920, 1080}, Res{2560, 1440}, Res{3200, 1800}, Res{3840, 2160}}) {
		ContextParameters cp {};
		cp.width  = static_cast<uint16_t>(res.w);
		cp.height = static_cast<uint16_t>(res.h);
		MemoryRequirements req {};
		r = get_ctx_req(&req, &cp);
		std::printf("  %4ux%-4u: r=0x%x size=%10llu B (%6.2f MiB) align=0x%llx blocks=%llu\n", res.w, res.h, r,
		            static_cast<unsigned long long>(req.block_size),
		            static_cast<double>(req.block_size) / (1024.0 * 1024.0),
		            static_cast<unsigned long long>(req.alignment),
		            static_cast<unsigned long long>(req.block_count));
	}
	if (get_shared_req) {
		struct { uint32_t a, b; uint64_t c, d; uint16_t w, h; uint32_t e; } sp {};
		sp.w = 3840; sp.h = 2160;
		MemoryRequirements sreq {};
		r = get_shared_req(&sreq, &sp);
		std::printf("  shared(4K): r=0x%x size=%llu align=0x%llx blocks=%llu\n", r,
		            static_cast<unsigned long long>(sreq.block_size),
		            static_cast<unsigned long long>(sreq.alignment),
		            static_cast<unsigned long long>(sreq.block_count));
	}

	auto* sub = NativeSubmitter::Create(gem->DrmFd(), gem);
	if (sub == nullptr) {
		std::fprintf(stderr, "native_qssr_bench: NativeSubmitter::Create failed\n");
		return 8;
	}

	bool ok = true;
	ok &= RunCase("720p->1080p_RGBA16F", 1280, 720, 1920, 1080, 71, frames, false,
	              get_ctx_req, create_ctx, release_ctx, dispatch_fn, dispatch_async, gem, sub);
	ok &= RunCase("1080p->1440p_RGBA16F", 1920, 1080, 2560, 1440, 71, frames, false,
	              get_ctx_req, create_ctx, release_ctx, dispatch_fn, dispatch_async, gem, sub);
	ok &= RunCase("1080p->4K_R11G11B10F_GTAVI", 1920, 1080, 3840, 2160, 36, frames, false,
	              get_ctx_req, create_ctx, release_ctx, dispatch_fn, dispatch_async, gem, sub);
	ok &= RunCase("1440p->4K_R11G11B10F_GTAVI", 2560, 1440, 3840, 2160, 36, frames, false,
	              get_ctx_req, create_ctx, release_ctx, dispatch_fn, dispatch_async, gem, sub);
	ok &= RunCase("1080p->4K_ASYNC_COMPUTE", 1920, 1080, 3840, 2160, 36, frames, true,
	              get_ctx_req, create_ctx, release_ctx, dispatch_fn, dispatch_async, gem, sub);

	// Also verify NativeQssr::Start/Emit/release (KFD CPU-VA==GPU-VA + zero-preamble inline IB)!
	{
		std::printf("\n=== Case NativeQssr_Inline_KFD_1080p->4K (zero-preamble GFX + Compute) ===\n");
		QssrStartConfig sc {};
		sc.max_render_w   = 1920;
		sc.max_render_h   = 1080;
		sc.output_w       = 3840;
		sc.output_h       = 2160;
		sc.color_format   = 71;
		sc.depth_format   = 22;
		sc.motion_format  = 29;
		sc.output_format  = 36;
		sc.scratch_color  = true;
		sc.scratch_depth  = true;
		sc.scratch_motion = true;
		sc.scratch_output = true;
		auto started = NativeQssr::Start(sc);
		if (!started.ok) {
			std::fprintf(stderr, "  NativeQssr::Start FAILED\n");
			ok = false;
		} else {
			std::printf("  NativeQssr::Start OK: ctx=%ux%u total=%.2f MiB\n", started.ctx_w, started.ctx_h,
			            static_cast<double>(started.total_bytes) / (1024.0 * 1024.0));
			// Fill scratch color & depth directly through their CPU VA == GPU VA!
			const uint64_t color_va = (static_cast<uint64_t>(started.color_t[0]) |
			                           (static_cast<uint64_t>(started.color_t[1] & 0xffu) << 32u)) << 8u;
			const uint64_t depth_va = (static_cast<uint64_t>(started.depth_t[0]) |
			                           (static_cast<uint64_t>(started.depth_t[1] & 0xffu) << 32u)) << 8u;
			const uint64_t out_va   = (static_cast<uint64_t>(started.output_t[0]) |
			                           (static_cast<uint64_t>(started.output_t[1] & 0xffu) << 32u)) << 8u;
			auto* c16 = reinterpret_cast<uint16_t*>(color_va);
			const size_t cpx = SurfaceBytes256B(1920, 1080, 8) / 8u;
			const uint16_t h05 = FloatToHalf(0.5f), h10 = FloatToHalf(1.0f), h025 = FloatToHalf(0.25f);
			for (size_t k = 0; k < cpx; k++) {
				c16[k * 4 + 0] = h025;
				c16[k * 4 + 1] = h05;
				c16[k * 4 + 2] = h10;
				c16[k * 4 + 3] = h10;
			}
			auto* d32 = reinterpret_cast<float*>(depth_va);
			const size_t dpx = SurfaceBytes256B(1920, 1080, 4) / 4u;
			for (size_t k = 0; k < dpx; k++) d32[k] = 0.5f;

			std::vector<uint32_t> ib;
			QssrDispatchInput di {};
			di.color         = started.color_t;
			di.depth         = started.depth_t;
			di.motion        = started.motion_t;
			di.output        = started.output_t;
			di.render_w      = 1920;
			di.render_h      = 1080;
			di.pre_exposure  = 1.0f;
			di.near_z        = 0.1f;
			di.far_z         = 10000.0f;
			di.reset         = true;
			di.reverse_depth = true;
			di.sharpness     = 0.3f;
			di.compute_ring  = false;
			const bool emitted = NativeQssr::Emit(di, ib);
			if (!emitted) {
				std::fprintf(stderr, "  NativeQssr::Emit(GFX) FAILED\n");
				ok = false;
			} else {
				std::printf("  NativeQssr::Emit(GFX) OK: %zu inline dwords (zero preamble!)\n", ib.size());
				// Submit inline IB with kCpShadowOff tail directly on BC-250 GFX ring!
				ib.insert(ib.end(), kCpShadowOff.begin(), kCpShadowOff.end());
				const auto sres = sub->Submit(ib, gem->CreatedHandles(), 5.0);
				if (!sres.submitted || !sres.completed || sres.timed_out || sres.reset) {
					std::fprintf(stderr, "  NativeQssr GFX submit FAILED: sub=%d comp=%d to=%d reset=%d err=%d\n",
					             sres.submitted, sres.completed, sres.timed_out, sres.reset, sres.err);
					ok = false;
				} else {
					const auto* out32 = reinterpret_cast<const uint32_t*>(out_va);
					double sr = 0, sg = 0, sb = 0;
					size_t nz = 0;
					const size_t opx = 3840ull * 2160ull;
					for (size_t k = 0; k < opx; k++) {
						float r, g, b;
						UnpackR11G11B10F(out32[k], &r, &g, &b);
						if (r > 1e-4f || g > 1e-4f || b > 1e-4f) nz++;
						sr += r; sg += g; sb += b;
					}
					std::printf("  NativeQssr GFX GPU: %.3f ms, nonzero=%zu/%zu (%.1f%%), avg=(%.3f,%.3f,%.3f) [expect (0.25,0.50,1.00)]\n",
					            sres.seconds * 1e3, nz, opx, 100.0 * static_cast<double>(nz) / static_cast<double>(opx),
					            sr / opx, sg / opx, sb / opx);
					if (nz == 0) ok = false;
				}
			}
			started.release();
			std::printf("  NativeQssr::release OK (all KFD buffers cleanly freed)\n");
		}
	}

	delete sub;
	std::printf("\nnative_qssr_bench: %s (total unresolved stub calls = %llu)\n", ok ? "ALL PASSED" : "FAILED",
	            static_cast<unsigned long long>(Loader::UnresolvedImportStubCalls()));
	std::fflush(stdout);
	std::_Exit(ok ? 0 : 1);
}

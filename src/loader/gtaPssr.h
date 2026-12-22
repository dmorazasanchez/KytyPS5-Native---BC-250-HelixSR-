#pragma once

// Base-mode mfsr2 route for the exact executables in gtaBuild.h. Only the loader may publish a
// session, once, before guest entry. This never changes the reported SoC.
#include "loader/gtaBuild.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace Loader::GtaPssr {

// The original build's addresses (tests and documentation). The running route reads the active build (g_build).
constexpr uint32_t kSoc = GtaBuild::kPpsa38500.soc, kPool = GtaBuild::kPpsa38500.pool, kSize = GtaBuild::kPpsa38500.size;
constexpr uint64_t kMiB    = 1u << 20;
constexpr uint64_t kBudget = 12800 * kMiB; // existing base GTA launcher plan
constexpr uint64_t kBlock  = 2 * kMiB;
constexpr uint32_t kShared = 123, kContext = 32;

// Each check (GtaBuild::Build::checks) is a cmp byte [rip + disp32],1 on the cached SoC, immediately guarding either the
// mode 5 methods or a test of the PSML support bit. Do not alter the SoC cache, its guard, or any of the other preset
// reads.
inline bool Matches(const uint8_t* p, uint32_t rva, uint32_t soc) {
	return GtaBuild::IsSocCheck(p, rva, soc);
}
// Same Performance pin as tools/live-render-ab. Continue at the height
// store and the original epilogue. The +0x60 post-size method is untouched.
constexpr std::array<uint8_t, 13> kPin {0xc7, 0x06, 0x80, 0x07, 0,    0,   0xb8,
                                        0x38, 0x04, 0,    0,    0xeb, 0x50};

// Mode 5 +0x58 is distinct from the TAA setter. Load one aligned
// scale value, then resume the title's own multiply, truncate and stores
// at size + 0x42 (62e6c07 in 01.002.001, 61f5727 in 01.003.001: the same code). The only runtime write is data, never
// executable memory.
inline uint32_t scale_bits = 0x3f000000;
inline std::array<uint8_t, 16> ScaleLoad() {
	std::array<uint8_t, 16> code {0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, // movabs rax, &scale_bits
	                              0xc5, 0xfa, 0x10, 0x00,             // vmovss xmm0, [rax]
	                              0xeb, 0x32};                        // jmp 62e6c07
	const uint64_t address = reinterpret_cast<uintptr_t>(&scale_bits);
	std::memcpy(code.data() + 2, &address, sizeof(address));
	return code;
}

constexpr bool SupportedSize(uint32_t w, uint32_t h) {
	return (w == 1920 && h == 1080) || (w == 2304 && h == 1296) || (w == 2560 && h == 1440);
}

struct Renderer {
	uint32_t soc, support, mode, render_w, render_h, post_w, post_h, display_w, display_h;
	uint64_t pages;
	bool     Ready(bool live = false) const {
		return !soc && (support & 0x10) && mode == 5 && SupportedSize(render_w, render_h) && (live || render_h == 1080) &&
		       post_w == 3840 && post_h == 2160 && display_w == post_w && display_h == post_h &&
		       pages == 0x2d80;
	}
};
enum class Stage { Initialize, Shared, Context, Dispatch, ReleaseContext, ReleaseShared };
struct Session {
	uintptr_t base;
	bool live;
	bool (*check)(Stage, uint64_t, uint64_t);
	bool blocks_apart = false;
	bool (*check_blocks)(Stage, const uint64_t*, uint64_t) = nullptr;
	bool     custom_blocks  = false;
	uint64_t shared_blocks  = 0;
	uint64_t context_blocks = 0;
};
inline std::atomic<const Session*> active {};
// The executable the published session was installed on (set before `active`).
inline const GtaBuild::Build* g_build = nullptr;
inline bool                        Enabled() {
	return active.load(std::memory_order_acquire) != nullptr;
}
inline bool IsGta() {
	return Enabled() && g_build != nullptr;
}
inline bool Live() {
	const auto* s = active.load(std::memory_order_acquire);
	return s && s->live;
}
inline bool BlocksApart() {
	const auto* s = active.load(std::memory_order_acquire);
	return s && s->blocks_apart;
}
inline bool CustomBlocks() {
	const auto* s = active.load(std::memory_order_acquire);
	return s && s->custom_blocks;
}
inline uint64_t SessionSharedBlocks() {
	const auto* s = active.load(std::memory_order_acquire);
	return s ? s->shared_blocks : 0;
}
inline uint64_t SessionContextBlocks() {
	const auto* s = active.load(std::memory_order_acquire);
	return s ? s->context_blocks : 0;
}
inline bool Check(Stage stage, uint64_t addr = 0, uint64_t bytes = 0) {
	const auto* session = active.load(std::memory_order_acquire);
	return session && session->check(stage, addr, bytes);
}
inline bool CheckBlocks(Stage stage, const uint64_t* offsets, uint64_t count) {
	const auto* session = active.load(std::memory_order_acquire);
	return session && session->check_blocks && session->check_blocks(stage, offsets, count);
}

// `budget`: the title's direct memory (GTA VI's install requires exactly kBudget).
template <class Block>
bool Contiguous(const Block* blocks, uint64_t count, uint64_t expected, uint64_t budget = kBudget) {
	if (!blocks || !expected || expected > budget / kBlock || count != expected ||
	    blocks[0].offset % kBlock || blocks[0].offset > budget - count * kBlock)
		return false;
	for (uint64_t i = 0; i < count; ++i) {
		if (blocks[i].offset != blocks[0].offset + i * kBlock || blocks[i].size != kBlock)
			return false;
	}
	return true;
}

// Non-contiguous 2 MiB blocks (one direct-memory allocation per block, e.g. Ghost of Yotei).
template <class Block>
bool Apart(const Block* blocks, uint64_t count, uint64_t expected, uint64_t budget, const uint64_t* avoid = nullptr,
           uint64_t avoid_count = 0) {
	if (!blocks || !expected || count != expected || budget < kBlock) return false;
	for (uint64_t i = 0; i < count; ++i) {
		const uint64_t o = blocks[i].offset;
		if (blocks[i].size != kBlock || o % kBlock != 0 || o > budget - kBlock) return false;
		for (uint64_t j = 0; j < i; ++j) {
			if (blocks[j].offset == o) return false;
		}
		for (uint64_t j = 0; j < avoid_count; ++j) {
			if (avoid[j] == o) return false;
		}
	}
	return true;
}

} // namespace Loader::GtaPssr

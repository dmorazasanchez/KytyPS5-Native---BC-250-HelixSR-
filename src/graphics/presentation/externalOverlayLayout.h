#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_EXTERNALOVERLAYLAYOUT_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_EXTERNALOVERLAYLAYOUT_H_

// KYTY_EXTERNAL_OVERLAY_SHM: the shared-memory picture another program draws for the presenter to blend over the
// game (externalOverlay.h). The layout is the one Vice Suite's Kyty port writes (kyty/vs-overlay.c and
// src/overlay/Overlay.cpp there): a 16 KiB header, then one 3840x2160 RGBA8 picture with premultiplied alpha, zero
// where nothing is drawn, in 64 KiB tiles of 128x128 pixels in a PS5 display buffer's order. Plain C++ (no Vulkan) so
// that the tests build it on their own.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace Libs::Graphics::ExternalOverlayLayout {

constexpr uint64_t kMagic        = 0x31594C52564F5356ull; // "VSOVRLY1"
constexpr uint32_t kHeaderBytes  = 0x4000u;
constexpr uint32_t kWidth        = 3840u;
constexpr uint32_t kHeight       = 2160u;
constexpr uint32_t kTileBytes    = 0x10000u; // 128x128 pixels
constexpr uint32_t kTilesX       = 30u;
constexpr uint32_t kPictureBytes = 0x1FE0000u;
constexpr uint32_t kTiles        = kPictureBytes / kTileBytes; // 510: 17 rows of 30
constexpr uint32_t kElements     = 4u;                         // menu, quick GPS, toast, speedometer
constexpr uint32_t kAllElements  = (1u << kElements) - 1u;

struct Rect {
	uint32_t x, y, w, h;
};

struct Header {
	uint64_t          magic;          // kMagic, written last
	uint32_t          version;        // 2 and up: seq is odd while a draw is under way
	volatile uint32_t seq;            // up with every finished change
	volatile uint32_t live;           // bit i: element i is showing
	uint32_t          width, height;  // kWidth, kHeight
	uint32_t          picture_offset; // kHeaderBytes
	Rect              rect[kElements]; // where element i may draw, shadow included
	volatile uint64_t beat_ms;        // the writer's clock, at every poll: it stops when the writer does
};
static_assert(offsetof(Header, rect) == 32 && offsetof(Header, beat_ms) == 96 && sizeof(Header) == 104);

// Byte offset of pixel (x, y) in the picture (Vice Suite's TiledOffset). Mirrored in gpu_video_out_external.frag.
constexpr uint32_t TiledOffset(uint32_t x, uint32_t y) {
	const uint32_t o = ((x & 3u) << 2u) | ((y & 7u) << 4u) | (((x >> 2u) & 1u) << 7u) |
	                   ((((x >> 3u) ^ (y >> 3u)) & 1u) << 8u) | ((((x >> 4u) ^ (y >> 4u)) & 1u) << 9u) |
	                   ((((x >> 6u) ^ (y >> 5u)) & 1u) << 10u) | ((((x >> 5u) ^ (y >> 6u)) & 1u) << 11u) |
	                   (((y >> 3u) & 1u) << 12u) | (((x >> 4u) & 1u) << 13u) | (((y >> 6u) & 1u) << 14u) |
	                   (((x >> 6u) & 1u) << 15u);
	return (((y >> 7u) * kTilesX + (x >> 7u)) << 16u) | o;
}

// r clipped to the picture (w or h 0: nothing of it is inside).
constexpr Rect Clip(Rect r) {
	if (r.x >= kWidth || r.y >= kHeight) return {0, 0, 0, 0};
	r.w = r.w < kWidth - r.x ? r.w : kWidth - r.x;
	r.h = r.h < kHeight - r.y ? r.h : kHeight - r.y;
	return r;
}

// Sets need[t] for every tile t with a pixel of r.
inline void MarkTiles(const Rect& rect, std::array<bool, kTiles>& need) {
	const Rect r = Clip(rect);
	if (r.w == 0 || r.h == 0) return;
	for (uint32_t ty = r.y >> 7u; ty <= (r.y + r.h - 1u) >> 7u; ty++) {
		for (uint32_t tx = r.x >> 7u; tx <= (r.x + r.w - 1u) >> 7u; tx++) need[ty * kTilesX + tx] = true;
	}
}

// What a tile holds, to tell a changed tile from an unchanged one (xxHash64's round on four lanes).
inline uint64_t HashTile(const uint8_t* tile) {
	constexpr uint64_t kP1 = 0x9E3779B185EBCA87ull, kP2 = 0xC2B2AE3D27D4EB4Full;
	const auto round = [](uint64_t acc, uint64_t in) {
		acc += in * kP2;
		acc = (acc << 31u) | (acc >> 33u);
		return acc * kP1;
	};
	uint64_t lane[4] = {kP1 + kP2, kP2, 0, 0 - kP1};
	for (uint32_t i = 0; i < kTileBytes; i += 32u) {
		uint64_t w[4];
		std::memcpy(w, tile + i, sizeof(w));
		for (int k = 0; k < 4; k++) lane[k] = round(lane[k], w[k]);
	}
	uint64_t h = lane[0] ^ (lane[1] * 7u) ^ (lane[2] * 13u) ^ (lane[3] * 31u);
	h ^= h >> 33u;
	h *= kP2;
	return h ^ (h >> 29u);
}

// Takes whole pictures out of the writer's file into two buffers the GPU reads in turn: a picture goes into the
// buffer the GPU is not reading, and becomes current only if no draw began or ran meanwhile (seq even and the same
// before and after), so a half-drawn card never shows. A tile is copied only when it changed since that buffer last
// got it. Only tiles of the elements showing are looked at.
class Snapshot {
public:
	struct Result {
		bool     published = false;
		uint32_t hashed    = 0; // tiles looked at
		uint32_t copied    = 0; // tiles copied
	};

	Snapshot() {
		m_hash.fill(0);
		m_version.fill(0);
		for (auto& have: m_have) have.fill(kUnknown);
	}

	// free[b]: the GPU no longer reads buffer b.
	Result Update(const Header& header, const uint8_t* picture, uint8_t* const dst[2], const bool free[2]) {
		Result         result;
		const bool     bracketed = header.version >= 2u;
		const uint32_t seq       = header.seq;
		std::atomic_thread_fence(std::memory_order_acquire);
		const uint32_t live = header.live & kAllElements;
		if (m_current >= 0 && seq == m_seq && live == m_live) return result;
		if (bracketed && (seq & 1u) != 0u) return result; // a draw is under way: next time
		const int target = m_current < 0 ? 0 : 1 - m_current;
		if (!free[target]) return result;
		std::array<bool, kTiles> need {};
		for (uint32_t e = 0; e < kElements; e++) {
			if ((live & (1u << e)) != 0u) MarkTiles(header.rect[e], need);
		}
		uint32_t copied[kTiles];
		for (uint32_t t = 0; t < kTiles; t++) {
			if (!need[t]) continue;
			const uint8_t* src = picture + static_cast<size_t>(t) * kTileBytes;
			const uint64_t h   = HashTile(src);
			result.hashed++;
			if (h != m_hash[t] || m_version[t] == 0) {
				m_hash[t]    = h;
				m_version[t] = ++m_counter;
			}
			if (m_have[target][t] != m_version[t]) {
				std::memcpy(dst[target] + static_cast<size_t>(t) * kTileBytes, src, kTileBytes);
				m_have[target][t]        = m_version[t];
				copied[result.copied++] = t;
			}
		}
		std::atomic_thread_fence(std::memory_order_acquire);
		if (bracketed && header.seq != seq) {
			// A draw began while the tiles were read: they may mix two pictures. Look at them all again next time.
			for (uint32_t t = 0; t < kTiles; t++) {
				if (need[t]) m_version[t] = 0;
			}
			for (uint32_t i = 0; i < result.copied; i++) m_have[target][copied[i]] = kUnknown;
			return result;
		}
		m_current        = target;
		m_seq            = seq;
		m_live           = live;
		result.published = true;
		return result;
	}

	[[nodiscard]] int      Current() const { return m_current; } // -1: nothing taken yet
	[[nodiscard]] uint32_t Live() const { return m_live; }       // the elements showing in the current picture

private:
	static constexpr uint64_t kUnknown = ~0ull;
	std::array<uint64_t, kTiles>                m_hash {};
	std::array<uint64_t, kTiles>                m_version {}; // 0: look again
	std::array<std::array<uint64_t, kTiles>, 2> m_have {};
	uint64_t                                    m_counter = 0;
	int                                         m_current = -1;
	uint32_t                                    m_seq     = 0;
	uint32_t                                    m_live    = 0;
};

} // namespace Libs::Graphics::ExternalOverlayLayout

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_EXTERNALOVERLAYLAYOUT_H_

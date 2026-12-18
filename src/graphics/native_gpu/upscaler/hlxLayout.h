// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>

namespace HlxWire {

// Private Kyty <-> helper protocol, independent of the PSML packet ABI.
// KHL1 ends just before exposure. KHL2 appends a seventh DMA-BUF, never
// changing the position of output or the size of the per-frame messages.
constexpr uint32_t kSix = 0x314c484b, kSeven = 0x324c484b;
struct Region {
	uint64_t offset;
	uint32_t w, h, pitch, format, bpp, pad;
};
struct Layout {
	uint32_t magic, count;
	uint64_t total;
	Region   r[6];
	uint32_t flags, pad;
	Region   exposure;

	const Region& At(unsigned i) const { return i == 6 ? exposure : r[i]; }
	size_t Bytes() const { return magic == kSeven ? sizeof(Layout) : offsetof(Layout, exposure); }
	size_t ReplyBytes() const { return magic == kSeven ? 64 : 56; }

	bool Valid(size_t bytes) const {
		if (bytes != Bytes()) return false;
		if (magic == kSix) return count == 6;
		if (magic != kSeven || count != 7 || flags != 0x49 || pad) return false;
		// Closed KHL2 FSR4 exposure profile for the three verified GTA VI PSSR render sizes
		// (1080p/1296p/1440p -> 4K): no auto exposure, masks, early submission, arbitrary strides or aliases.
		const uint32_t rw = r[0].w, rh = r[0].h;
		const bool     size_ok = (rw == 1920 && rh == 1080) || (rw == 2304 && rh == 1296) || (rw == 2560 && rh == 1440);
		if (!size_ok) return false;
		constexpr uint32_t fmt[] = {71, 22, 29, 1, 1, 71, 22};
		constexpr uint32_t bpp[] = {8, 4, 4, 1, 1, 8, 4};
		uint64_t           at    = 0;
		for (unsigned i = 0; i < 7; ++i) {
			const auto&    t     = At(i);
			const uint32_t w     = i < 3 ? rw : i == 5 ? 3840 : 1;
			const uint32_t h     = i < 3 ? rh : i == 5 ? 2160 : 1;
			const uint32_t pitch = ((w * bpp[i] + 255u) & ~255u) / bpp[i];
			if (t.w != w || t.h != h || t.format != fmt[i] || t.bpp != bpp[i] || t.pitch != pitch ||
			    t.offset != at || t.pad)
				return false;
			at = (at + static_cast<uint64_t>(pitch) * h * bpp[i] + 65535) & ~uint64_t(65535);
		}
		return total == at;
	}
};
struct Reply {
	uint32_t magic;
	int32_t  status;
	uint64_t size[7];
};
static_assert(sizeof(Region) == 32 && offsetof(Layout, exposure) == 216 && sizeof(Layout) == 248);
static_assert(offsetof(Reply, size) == 8 && sizeof(Reply) == 64);

} // namespace HlxWire

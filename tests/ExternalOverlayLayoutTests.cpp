// ExternalOverlayLayout (src/graphics/presentation/externalOverlayLayout.h): the tiled order against vs-overlay's own
// tables (an independent formula), the tiles an element covers, and Snapshot's rules: whole pictures only, the
// buffer the GPU is not reading, changed tiles only.
#include "graphics/presentation/externalOverlayLayout.h"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

using namespace Libs::Graphics::ExternalOverlayLayout;

namespace {

int g_failures = 0;
void Check(bool ok, const char* what) {
	if (!ok) {
		std::fprintf(stderr, "FAIL: %s\n", what);
		g_failures++;
	}
}

// vs-overlay.c's build_tile_tables / fb_px, as written there.
uint32_t VsOverlayOffset(uint32_t x, uint32_t y) {
	const uint32_t tx_block = x >> 7;
	const uint32_t tx_o = ((x & 3) << 2) | (((x >> 2) & 1) << 7) | (((x >> 3) & 1) << 8) | (((x >> 4) & 1) << 9) |
	                      (((x >> 6) & 1) << 10) | (((x >> 5) & 1) << 11) | (((x >> 4) & 1) << 13) | (((x >> 6) & 1) << 15);
	const uint32_t ty_block = (y >> 7) * 30u;
	const uint32_t ty_o = ((y & 7) << 4) | (((y >> 3) & 1) << 8) | (((y >> 4) & 1) << 9) | (((y >> 5) & 1) << 10) |
	                      (((y >> 6) & 1) << 11) | (((y >> 3) & 1) << 12) | (((y >> 6) & 1) << 14);
	return ((ty_block + tx_block) << 16) | (tx_o ^ ty_o);
}

void TestTiledOrder() {
	std::vector<uint8_t> seen(kPictureBytes / 4, 0);
	bool same = true, inside = true, unique = true;
	for (uint32_t y = 0; y < kHeight; y++) {
		for (uint32_t x = 0; x < kWidth; x++) {
			const uint32_t o = TiledOffset(x, y);
			same &= o == VsOverlayOffset(x, y);
			inside &= o + 4 <= kPictureBytes && (o & 3u) == 0;
			if (inside) {
				unique &= seen[o / 4] == 0;
				seen[o / 4] = 1;
			}
		}
	}
	Check(same, "TiledOffset matches vs-overlay's tables for every pixel");
	Check(inside, "every pixel lies inside the picture, 4-byte aligned");
	Check(unique, "no two pixels share bytes");
	Check(TiledOffset(128, 0) == kTileBytes && TiledOffset(0, 128) == kTilesX * kTileBytes, "a tile is 128x128, 30 a row");
}

void TestTiles() {
	std::array<bool, kTiles> need {};
	MarkTiles({2868 - 40, 416 - 40, 916 + 80, 1200}, need); // a panel-like rectangle: x 2828-3823, y 376-1575
	uint32_t n = 0;
	for (bool b: need) n += b ? 1u : 0u;
	Check(n == 8u * 11u, "panel rectangle covers tile columns 22-29 and rows 2-12");
	Check(need[2 * kTilesX + 22] && need[12 * kTilesX + 29] && !need[2 * kTilesX + 21] && !need[13 * kTilesX + 22] &&
	          !need[1 * kTilesX + 22],
	      "the right tiles");
	std::array<bool, kTiles> none {};
	MarkTiles({4000, 0, 10, 10}, none);
	MarkTiles({0, 0, 0, 10}, none);
	bool any = false;
	for (bool b: none) any |= b;
	Check(!any, "rectangles outside the picture or empty cover nothing");
	const Rect c = Clip({3800, 2100, 500, 500});
	Check(c.w == 40 && c.h == 60, "clipped to the picture");
}

struct File {
	std::unique_ptr<uint8_t[]> bytes {new uint8_t[kHeaderBytes + kPictureBytes]()};
	Header&                    h() { return *reinterpret_cast<Header*>(bytes.get()); }
	uint8_t*                   picture() { return bytes.get() + kHeaderBytes; }
	void Pixel(uint32_t x, uint32_t y, uint32_t v) { std::memcpy(picture() + TiledOffset(x, y), &v, 4); }
	uint32_t PixelOf(const uint8_t* pic, uint32_t x, uint32_t y) {
		uint32_t v;
		std::memcpy(&v, pic + TiledOffset(x, y), 4);
		return v;
	}
};

void TestSnapshot() {
	File f;
	f.h().magic          = kMagic;
	f.h().version        = 2;
	f.h().width          = kWidth;
	f.h().height         = kHeight;
	f.h().picture_offset = kHeaderBytes;
	f.h().rect[0]        = {2828, 376, 996, 1200}; // menu
	f.h().rect[2]        = {100, 100, 600, 200};   // toast
	std::vector<uint8_t> a(kPictureBytes, 0xEE), b(kPictureBytes, 0xEE);
	uint8_t* const       dst[2] = {a.data(), b.data()};
	const bool           both[2] = {true, true};
	Snapshot             s;

	f.h().live = 1;
	f.h().seq  = 2;
	for (uint32_t y = 400; y < 1500; y++)
		for (uint32_t x = 2900; x < 3700; x++) f.Pixel(x, y, 0x80000000u | (x * 7u + y));
	auto r = s.Update(f.h(), f.picture(), dst, both);
	Check(r.published && s.Current() == 0 && s.Live() == 1, "first picture goes to buffer 0");
	Check(r.hashed == 88 && r.copied == 88, "all of the menu's 8x11 tiles copied, nothing else");
	Check(f.PixelOf(a.data(), 3000, 1000) == (0x80000000u | (3000u * 7u + 1000u)), "pixel copied");
	Check(a[TiledOffset(10, 10)] == 0xEE, "tiles of hidden elements left alone");

	r = s.Update(f.h(), f.picture(), dst, both);
	Check(!r.published && r.hashed == 0, "same seq and elements: nothing to do");

	f.h().seq = 3; // a draw under way
	f.Pixel(3000, 1000, 0xFF0000FFu);
	r = s.Update(f.h(), f.picture(), dst, both);
	Check(!r.published && r.copied == 0 && s.Current() == 0, "odd seq: not taken");

	f.h().seq = 4;
	const bool zero_busy[2] = {true, false};
	r = s.Update(f.h(), f.picture(), dst, zero_busy);
	Check(!r.published && r.copied == 0, "the other buffer still read by the GPU: wait");

	r = s.Update(f.h(), f.picture(), dst, both);
	Check(r.published && s.Current() == 1, "next picture goes to the other buffer");
	Check(r.copied == 88, "buffer 1 had nothing yet: all of the menu's tiles");
	Check(f.PixelOf(b.data(), 3000, 1000) == 0xFF0000FFu && f.PixelOf(a.data(), 3000, 1000) != 0xFF0000FFu,
	      "new pixel in the new buffer, the old one keeps its picture");

	f.h().seq = 6;
	f.Pixel(3001, 1001, 0x11223344u);
	r = s.Update(f.h(), f.picture(), dst, both);
	Check(r.published && s.Current() == 0 && r.copied == 1, "back to buffer 0: only the tile that changed since it had it");
	Check(f.PixelOf(a.data(), 3000, 1000) == 0xFF0000FFu && f.PixelOf(a.data(), 3001, 1001) == 0x11223344u,
	      "buffer 0 has both changes");

	f.h().seq  = 8;
	f.h().live = 1u | 4u;
	f.Pixel(200, 150, 0xAABBCCDDu);
	r = s.Update(f.h(), f.picture(), dst, both);
	Check(r.published && s.Current() == 1 && s.Live() == 5, "a toast appears");
	Check(r.copied == 1 + 6 * 3, "buffer 1: the tile changed since it had it, and the toast's 6x3 tiles");
	Check(f.PixelOf(b.data(), 200, 150) == 0xAABBCCDDu && f.PixelOf(b.data(), 3001, 1001) == 0x11223344u,
	      "buffer 1 up to date");

	File v1;
	v1.h()         = f.h();
	v1.h().version = 1;
	v1.h().seq     = 9; // version 1 has no draw bracket: odd is a count like any other
	Snapshot old;
	r = old.Update(v1.h(), v1.picture(), dst, both);
	Check(r.published, "version 1 pictures are taken whatever seq is");
}

} // namespace

int main() {
	TestTiledOrder();
	TestTiles();
	TestSnapshot();
	if (g_failures != 0) {
		std::fprintf(stderr, "ExternalOverlayLayoutTests: %d failed\n", g_failures);
		return 1;
	}
	std::fprintf(stderr, "ExternalOverlayLayoutTests: all passed\n");
	return 0;
}

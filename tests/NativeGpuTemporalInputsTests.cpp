// PPSA38500's TAA-route inputs under KYTY_PPSA38500_TEMPORAL (upscaler/temporalInputs.h): creation flags for the display-referred
// scene, the image checks, the R8 reactive mask, the live camera planes from the projection matrix, and history restarts.
// Pure, so it runs everywhere. Cases and the captured projection values follow dmorazasanchez's tests for the same
// checks (68c0ce0f5, a195117ee, tests/NativeGpuPssrBridgeTests.cpp in his fork).
#include "graphics/native_gpu/upscaler/temporalInputs.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace T = NativeUpscaler::Temporal;
using Texture = Libs::Graphics::ShaderTextureResource;

namespace {

int g_checks = 0;
void Check(bool value, const char* message) {
	++g_checks;
	if (!value) {
		std::fprintf(stderr, "NativeGpuTemporalInputsTests: failed: %s\n", message);
		std::abort();
	}
}

constexpr uint32_t kRgba16f = 71, kR32f = 22, kRg16f = 29, kRgba8 = 10, kR8 = 1;

Texture Tex(uint32_t w, uint32_t h, uint32_t format, uint64_t address, uint32_t tile = 27) {
	Texture t {};
	t.fields[0] = static_cast<uint32_t>(address >> 8u);
	t.fields[1] = static_cast<uint32_t>(address >> 40u) | (((w - 1u) & 3u) << 30u) | (format << 20u);
	t.fields[2] = ((w - 1u) >> 2u) | ((h - 1u) << 14u);
	t.fields[3] = (9u << 28u) | (tile << 20u) | 0xfacu; // 2D, X Y Z W in order
	return t;
}

void TestFlags() {
	Check(T::DisplayFlags(0x79, true) == 0x158, "PPSA38500 calibrated flags, FSR 4: 0x158");
	Check(T::DisplayFlags(0x79, false) == 0x58, "other backends: 0x58, as without the switch");
	Check(T::DisplayFlags(0x179, false) == 0x58, "no perceptual flag for other backends");
}

void TestOffsets() {
	Check(T::ValidOffsets(-0.5f, 0.25f, 1920, -1080), "limiting jitter, signed scale");
	Check(!T::ValidOffsets(NAN, 0, 1, 1), "NaN jitter");
	Check(!T::ValidOffsets(0.6f, 0, 1, 1), "jitter beyond half a pixel");
	Check(!T::ValidOffsets(0, 0, 0, 1), "zero motion scale");
}

void TestViews() {
	const Texture c = Tex(2560, 1440, kRgba16f, 0x200000000ull), d = Tex(2560, 1440, kR32f, 0x300000000ull),
	              m = Tex(2560, 1440, kRg16f, 0x400000000ull), o = Tex(2560, 1440, kRgba16f, 0x100000000ull);
	Check(T::Ppsa38500Views(c, d, m, o, 2560, 1440), "native TAA views");
	Check(!T::Ppsa38500Views(c, d, m, o, 1920, 1080), "render size is the images' size");
	Check(!T::Ppsa38500Views(c, d, m, Tex(3840, 2160, kRgba16f, 0x100000000ull), 2560, 1440), "output at the render size");
	Check(!T::Ppsa38500Views(c, d, m, Tex(2560, 1440, kRgba8, 0x100000000ull), 2560, 1440), "output format");
	Check(!T::Ppsa38500Views(c, d, Tex(2560, 1440, kRg16f, 0x100000000ull), o, 2560, 1440), "motion aliases output");
	Texture m2 = m;
	m2.fields[3] ^= 8u;
	Check(!T::Ppsa38500Views(c, d, m2, o, 2560, 1440), "motion swizzle");
	Check(T::Ppsa38500Views(Tex(2944, 1656, kRgba16f, 0x200000000ull), Tex(2944, 1656, kR32f, 0x300000000ull),
	                  Tex(2944, 1656, kRg16f, 0x400000000ull), Tex(2944, 1656, kRgba16f, 0x100000000ull), 2944, 1656),
	      "ultra_quality's 2944x1656");
	Check(!T::Ppsa38500Views(Tex(4096, 2304, kRgba16f, 0x200000000ull), Tex(4096, 2304, kR32f, 0x300000000ull),
	                   Tex(4096, 2304, kRg16f, 0x400000000ull), Tex(4096, 2304, kRgba16f, 0x100000000ull), 4096, 2304),
	      "above the 4K output");

	const Texture mask = Tex(2560, 1440, kR8, 0x500000000ull);
	Check(T::Ppsa38500MaskView(mask, c, d, m, o, 2560, 1440), "R8 reactive mask");
	Check(!T::Ppsa38500MaskView(Tex(2560, 1440, kRgba8, 0x500000000ull), c, d, m, o, 2560, 1440), "mask must be R8");
	Check(!T::Ppsa38500MaskView(Tex(1920, 1080, kR8, 0x500000000ull), c, d, m, o, 2560, 1440), "mask at the render size");
	Check(!T::Ppsa38500MaskView(Tex(2560, 1440, kR8, 0x200000000ull), c, d, m, o, 2560, 1440), "mask must not alias colour");
	Check(!T::Ppsa38500MaskView(Tex(2560, 1440, kR8, 0x100000000ull), c, d, m, o, 2560, 1440), "mask must not alias output");
	Texture bad = mask;
	bad.fields[3] ^= 1u;
	Check(!T::Ppsa38500MaskView(bad, c, d, m, o, 2560, 1440), "mask read from R");
	Check(!T::Ppsa38500MaskView(Texture {}, c, d, m, o, 2560, 1440), "no mask");
}

void TestCamera() {
	// Captured from PPSA38500's TAA block [2, 656, 0] dwords 16..31 (David, a195117ee).
	float proj[16] {};
	proj[0]  = 3.515013f;     // cot(fovY/2) / (16/9)
	proj[5]  = 6.248912f;     // cot(fovY/2)
	proj[8]  = 0.0001953125f; // jitter X
	proj[9]  = 0.0002400548f; // jitter Y
	proj[10] = 1.500023e-05f; // near / (far - near)
	proj[11] = -1.0f;
	proj[14] = 0.1500023f;    // near * far / (far - near)
	T::CameraPlanes cam {};
	Check(T::ExtractReversedZCamera(proj, 1920, 1080, &cam), "live PPSA38500 projection");
	Check(!cam.infinite && std::fabs(cam.near_plane - 0.15f) < 1e-4f, "0.15 m near plane");
	Check(std::fabs(cam.far_plane - 10000.0f) < 1.0f, "10000 m far plane");
	Check(std::fabs(cam.fov_y - 2.0f * std::atan(1.0f / 6.248912f)) < 1e-5f, "vertical FOV");
	Check(T::ExtractReversedZCamera(proj, 2560, 1440, &cam), "same aspect at 1440p");

	float n = 0, f = 0, v = 0;
	T::ApplyCameraPlanes(cam, T::kInverted | T::kInfinite | T::kDynamic | T::kPerceptual, &n, &f, &v);
	Check(n == 1e30f && std::fabs(f - 0.15f) < 1e-4f && std::fabs(v - cam.fov_y) < 1e-6f, "0x158: near 1e30, far = near plane");
	T::ApplyCameraPlanes(cam, T::kInverted | T::kDynamic, &n, &f, &v);
	Check(std::fabs(n - 10000.0f) < 1.0f && std::fabs(f - 0.15f) < 1e-4f, "reversed finite: swapped");
	T::ApplyCameraPlanes(cam, T::kDynamic, &n, &f, &v);
	Check(std::fabs(n - 0.15f) < 1e-4f && std::fabs(f - 10000.0f) < 1.0f, "forward finite: as is");

	float inf[16] {};
	inf[0]  = 0.9f;
	inf[5]  = 1.6f;
	inf[11] = -1.0f;
	inf[14] = 0.25f;
	Check(T::ExtractReversedZCamera(inf, 1920, 1080, &cam) && cam.infinite && std::fabs(cam.near_plane - 0.25f) < 1e-5f,
	      "infinite reversed-Z");

	auto bad = [&](unsigned i, float value) {
		float p[16];
		std::memcpy(p, proj, sizeof(p));
		p[i] = value;
		T::CameraPlanes out {};
		return !T::ExtractReversedZCamera(p, 1920, 1080, &out);
	};
	Check(bad(11, 1.0f), "rejects m23 != -1");
	Check(bad(15, 1.0f), "rejects m33 != 0 (ortho, identity)");
	Check(bad(0, 6.248912f), "rejects another aspect ratio");
	Check(bad(14, -0.15f), "rejects negative m32");
	Check(bad(5, NAN), "rejects NaN");
	float zero[16] {};
	Check(!T::ExtractReversedZCamera(zero, 1920, 1080, &cam), "rejects an unread (zero) block");
}

void TestHistory() {
	const T::History h {1, 4, 1920, 1080, 2.0}, next {2, 4, 1920, 1080, 2.033};
	Check(T::History {}.Reset(h, false), "first frame");
	Check(!h.Reset(next, false), "next invocation keeps history");
	Check(h.Reset(next, true), "caller's reset");
	Check(h.Reset({3, 4, 1920, 1080, 2.033}, false), "missed invocation");
	Check(h.Reset({2, 5, 1920, 1080, 2.033}, false), "new render level");
	Check(h.Reset({2, 4, 2560, 1440, 2.033}, false), "new size");
	Check(h.Reset({2, 4, 1920, 1080, 2.5}, false), "pause");
}

} // namespace

int main() {
	TestFlags();
	TestOffsets();
	TestViews();
	TestCamera();
	TestHistory();
	std::printf("NativeGpuTemporalInputsTests: %d checks passed\n", g_checks);
	return 0;
}

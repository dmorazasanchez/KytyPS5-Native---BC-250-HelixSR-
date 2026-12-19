// SPDX-License-Identifier: MIT
// HLX DLSS on HelixSR's own Vulkan entry points (NVSDK_NGX_VULKAN_*), opt-in: KYTY_HLX_BACKEND=vulkan (or
// KYTYPS5_HLX_BACKEND=vulkan) with KYTY_UPSCALER=hlx_dlss_e. Everything else, and every failed check before the layout
// reply, stays on hlx_server.cpp's D3D12 path (vkd3d-proton), which is the default.
//
// The Vulkan route is David Morazá Sánchez's (dmorazasanchez/KytyPS5-Native---BC-250-HelixSR-, release v0.1.5,
// commit b1fdfcc, beta/hlx-helper): vk/hlx_run_vulkan.inc is his hlx_server.cpp from its FFX typedefs through
// RunVulkan(), vk/hlx_dlss_ngx.h and vk/hlx_wire.h are his headers. Changes here: they are compiled inside namespace
// hlxvk (this helper's own wire structs and NGX parameter object have the same names), the Done reply is sent in this
// Kyty's 32-byte form, and Layout.pad keeps only the two pipelining bits (kLayoutWantSubmitted, kLayoutEarlyStart), which
// this Kyty sets only with KYTY_HLX_PRERECORD / _EARLY_RELEASE / _EARLY_START (all off by default).
// The Vulkan device is created through Wine's winevulkan; the images are made on the host device and exported as fds
// through the Wine 11.0 object layout, as the D3D12 path does.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define VK_NO_PROTOTYPES
#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include "ffx_api.h"
#include "ffx_api_types.h"
#include "ffx_api_vk.h"
#include "ffx_upscale.h"
#include "nvsdk_ngx_defs.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <errno.h>
#include <functional>
#include <poll.h>
#include <sched.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace hlxvk {
#define HLX_VK_ONLY_NO_D3D12
#include "vk/hlx_dlss_ngx.h"
#include "vk/hlx_wire.h"
#include "vk/hlx_run_vulkan.inc"
} // namespace hlxvk

// Why the Vulkan route asked for was not taken: sent to Kyty in the layout reply (hlx_server.cpp, gaps.md G50).
char g_hlx_vk_why[96] = "";

// Returns -1 when the Vulkan route is not taken (the caller continues on D3D12), else the helper's exit code.
int HlxVulkanTry(int conn, const void* layout, size_t layout_size, const char* dlss_path, const char* dlss_appdata) {
	const char* backend = getenv("KYTYPS5_HLX_BACKEND"); // survives a launcher's KYTY_* scrub
	if (backend == nullptr || backend[0] == '\0') backend = getenv("KYTY_HLX_BACKEND");
	if (backend == nullptr || strcmp(backend, "vulkan") != 0) return -1;
	const char* upscaler = getenv("KYTY_UPSCALER");
	if (upscaler == nullptr || strcmp(upscaler, "hlx_dlss_e") != 0) {
		printf("HLX_SERVER backend=vulkan is for HLX DLSS only (KYTY_UPSCALER=%s): D3D12\n", upscaler ? upscaler : "");
		snprintf(g_hlx_vk_why, sizeof(g_hlx_vk_why), "the Vulkan route is for HLX DLSS only");
		return -1;
	}
	if (layout_size != sizeof(hlxvk::Layout) || dlss_path == nullptr) {
		printf("HLX_SERVER backend=vulkan: %s: D3D12\n", dlss_path == nullptr ? "no helixsr.dll" : "layout size differs");
		snprintf(g_hlx_vk_why, sizeof(g_hlx_vk_why), "%s", dlss_path == nullptr ? "no helixsr.dll" : "Kyty's layout differs from the helper's");
		return -1;
	}
	HMODULE dll = LoadLibraryA(dlss_path);
	if (dll == nullptr) {
		const unsigned long err = GetLastError();
		printf("HLX_SERVER backend=vulkan: LoadLibrary(%s) err=%lu: D3D12\n", dlss_path, err);
		snprintf(g_hlx_vk_why, sizeof(g_hlx_vk_why), "helixsr.dll did not load (error %lu)", err);
		return -1;
	}
	if (!hlxvk::HlxDlssVk::ProbeVulkanReady(dll)) {
		printf("HLX_SERVER backend=vulkan: helixsr.dll has no Vulkan kernels: D3D12\n");
		snprintf(g_hlx_vk_why, sizeof(g_hlx_vk_why), "this helixsr.dll has no Vulkan kernels");
		return -1;
	}
	// The helper's own Vulkan instance must not load gamescope's WSI layer (as in the fork's main()).
	unsetenv("ENABLE_GAMESCOPE_WSI");
	unsetenv("GAMESCOPE_LIMITER_FILE");
	unsetenv("GAMESCOPE_WAYLAND_DISPLAY");
	unsetenv("vk_xwayland_wait_ready");
	setenv("DISABLE_GAMESCOPE_WSI", "1", 1);
	SetEnvironmentVariableA("ENABLE_GAMESCOPE_WSI", nullptr);
	SetEnvironmentVariableA("GAMESCOPE_LIMITER_FILE", nullptr);
	SetEnvironmentVariableA("GAMESCOPE_WAYLAND_DISPLAY", nullptr);
	SetEnvironmentVariableA("vk_xwayland_wait_ready", nullptr);
	SetEnvironmentVariableA("DISABLE_GAMESCOPE_WSI", "1");
	hlxvk::Layout lay {};
	memcpy(&lay, layout, sizeof(lay));
	lay.pad &= hlxvk::kLayoutWantSubmitted | hlxvk::kLayoutEarlyStart; // (0 unless Kyty's pipelining switches are on)
	printf("HLX_SERVER backend vulkan (HelixSR NVSDK_NGX_VULKAN_*, KYTY_HLX_BACKEND)\n");
	return hlxvk::RunVulkan(conn, lay, std::string(), dlss_path, dll, dlss_appdata, true);
}

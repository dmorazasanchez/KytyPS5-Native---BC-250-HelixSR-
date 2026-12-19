// dmorazasanchez/KytyPS5-Native---BC-250-HelixSR- v0.1.5 (b1fdfcc), beta/hlx-helper/hlx_wire.h, unchanged.
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

constexpr uint32_t kLayoutMagic = 0x314c484bu; // "KHL1"
constexpr uint32_t kFrameMagic  = 0x3146484bu; // "KHF1"
constexpr uint32_t kPrepMagic   = 0x3150484bu; // "KHP1"
constexpr uint32_t kGoMagic     = 0x3147484bu; // "KHG1"
constexpr uint32_t kDoneMagic   = 0x3144484bu; // "KHD1"
constexpr uint32_t kSubmittedMagic      = 0x3153484bu; // "KHS1": the frame's job is submitted (Layout.pad & 1 asks for it)
constexpr uint32_t kLayoutWantSubmitted = 1u;
// KYTY_HLX_EARLY_START (Layout.pad bit 1): a Go with this magic carries a sync_file (SCM_RIGHTS), the fence of the
// title's GPU job up to the boundary: the prepared job is submitted at once and waits for it on the GPU. Notes then
// carry status bit 1 so Kyty knows this helper takes it.
constexpr uint32_t kLayoutEarlyStart = 2u;
constexpr uint32_t kGoFenceMagic     = 0x4647484bu; // "KHGF"
struct Submitted {
	uint32_t magic;
	int32_t  status;
	uint64_t id;
};
struct GoMsg {
	uint32_t magic;
	uint32_t cancel;
	uint64_t id;
};
enum : uint32_t { kColor, kDepth, kMotion, kReactive, kComposition, kOutput, kRegions };
struct WireRegion {
	uint64_t offset;
	uint32_t w, h, pitch, format, bpp, pad;
};
struct Layout {
	uint32_t   magic, count;
	uint64_t   total;
	WireRegion r[kRegions];
	uint32_t   flags, pad;
};
// Ends with what serves the frames (Kyty's hlxWire.h WireLayoutReply, gaps.md G50).
constexpr uint32_t kRunsMagic = 0x3152484bu, kRunsVulkan = 2;
struct LayoutReply {
	uint32_t magic;
	int32_t  status;
	uint64_t size[kRegions];
	uint32_t runs_magic, runs;
	char     why[96];
};
static_assert(sizeof(LayoutReply) == 160, "Kyty's WireLayoutReply");
struct Frame {
	uint32_t magic, reset;
	uint64_t id;
	uint32_t rw, rh, ow, oh;
	float    jitter[2], mv_scale[2], pre_exposure, frame_ms;
	uint32_t backend, pad; // 0 HLX FSR 4, 1 HLX DLSS Model E
	float    camera_near, camera_far, fov_y, meters_per_unit;
	uint32_t sharpen;
	float    sharpness;
};
constexpr size_t kFrameV1 = offsetof(Frame, camera_near);
struct Done {
	uint32_t magic;
	int32_t  status;
	uint64_t id;
	float    gpu_ms_total, gpu_ms_hlx, cpu_ms;
	uint32_t pad;
	uint64_t gpu_ts_begin, gpu_ts_end; // the job's raw GPU clock (top / bottom of pipe) when sampled, else 0
};

inline double HlxNow() {
	timespec t {};
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec * 1e-6;
}

inline bool HlxSendLayoutReply(int conn, const LayoutReply& rep, const int fds[kRegions]) {
	iovec  io {const_cast<LayoutReply*>(&rep), sizeof(rep)};
	char   ctl[CMSG_SPACE(sizeof(int) * kRegions)] {};
	msghdr m {};
	m.msg_iov    = &io;
	m.msg_iovlen = 1;
	if (rep.status == 0) {
		m.msg_control    = ctl;
		m.msg_controllen = sizeof(ctl);
		auto c           = CMSG_FIRSTHDR(&m);
		c->cmsg_level    = SOL_SOCKET;
		c->cmsg_type     = SCM_RIGHTS;
		c->cmsg_len      = CMSG_LEN(sizeof(int) * kRegions);
		memcpy(CMSG_DATA(c), fds, sizeof(int) * kRegions);
	}
	const bool ok = sendmsg(conn, &m, MSG_NOSIGNAL) == (ssize_t)sizeof(rep) && rep.status == 0;
	for (uint32_t i = 0; i < kRegions; i++) {
		if (fds[i] >= 0) close(fds[i]);
	}
	return ok;
}

int RunD3D12Fallback(int conn, const Layout& lay, const char* fsr4_path, const char* dlss_path,
                     HMODULE preloaded_dlss, const char* dlss_appdata);

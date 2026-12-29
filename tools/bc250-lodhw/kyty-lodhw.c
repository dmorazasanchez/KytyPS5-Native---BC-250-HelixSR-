// kyty-lodhw: the privileged half of GET_LOD_STATS on the BC-250, the part the PS5 kernel and ME do.
//
// The GPU's PRT LOD statistics reporter (CP_PRT_LOD_STATS_CNTL0..3, absolute dwords 0x20ad..0x20b0)
// counts texture samples per counter bank for every T# with MIP_STATS_CNT_EN and, when CNTL3's
// REPORT_AND_RESET is set, writes a 0x40-byte header plus one 8-byte record per bank to a GPU VA in a
// given VMID and resets the counters. The registers are privileged MMIO, so Kyty asks this helper to
// do it at each GET_LOD_STATS packet. Registers are accessed through debugfs amdgpu_regs, which keeps
// GFX powered for the access. Besides the reporter it reads any register (op 4, for probing what the
// PS5 kernel programs) and writes the few registers kWritable lists (op 5): what the PS5 kernel sets
// differently from Linux. A golden table in /etc/kyty/ps5-golden.conf (lines "dword mask value name",
// kept out of the repository) can be applied entry by entry and restored (ops 7-9); its registers
// are writable through op 5 too. Nothing persists past a reboot. Several clients can be connected at
// once; register access is serialized.
//
// Protocol on the unix socket (default /run/kyty-lodhw.sock): the client sends 16 bytes
// {uint32 op, uint32 size, uint64 va}; the reply is 8 bytes {int32 status, uint32 value}.
//   op 1: the VMID the kernel last gave a reserved-VMID VM (RLC_SPM_MC_CNTL[3:0]); value = VMID.
//   op 2: report `size` bytes at GPU VA `va` in that VMID; status 0 once REPORT_AND_RESET cleared.
//   op 3 | pasid << 8: the same in whichever VMID the kernel last mapped to `pasid` on the gfx hub
//      (IH_VMID_n_LUT, written at every VMID assignment); value = that VMID. The client's PASID is the
//      "pasid:" line of its DRM fd's /proc fdinfo. No VMID has to be reserved.
//   op 4: read register `size` (absolute dword offset); value = its contents.
//   op 5: write the low 32 bits of `va` to register `size`, if kWritable lists it; value = read back.
//   op 6: jump table entry `va` of engine `size` (0 PFP, 1 ME, 2 CE) through CP_*_UCODE_ADDR/DATA.
//   op 7: apply golden entry `size` ((reg & ~mask) | (value & mask)), all with 0xffffffff; value = the
//      register afterwards (one entry) or how many entries changed (all). The old value is kept.
//   op 8: restore golden entry `size` (all with 0xffffffff) to the value it had before op 7.
//   op 9: golden entry `size`: status -ENOENT past the end; value = its register; `va` unused.
//   Op 7 with `va` 1 also restores what it applied when this client disconnects.
// Banked and masked writes for the PS5 per-VMID, per-pipe and per-queue state (ops 10-13). `sel` is
// GRBM_GFX_CNTL's layout, PIPEID[1:0] MEID[3:2] VMID[7:4] QUEUEID[10:8], plus bit 11 to select at all:
//   op 10 | sel << 8: register `size` = (reg & ~mask) | (value & mask), `va` = value | mask << 32, if
//      kBanked (or, unselected, kWritable or the golden table) allows it for that selection; value =
//      read back. The first old value per register and selection is kept and put back by op 11 or
//      when the client disconnects.
//   op 11 | sel << 8: restore register `size` (all of this client's with 0xffffffff); value = count.
//   op 12 | sel << 8: read register `size` with that selection.
//   op 13 | pasid << 8: value = the gfx VMID (1-7) the kernel last gave `pasid`; -ESRCH if none.
//   op 14 | vmids << 8: invalidate the gfx hub TLB of KFD's VMIDs (8-15) in the mask, the way the PS5
//      kernel invalidates a title's VMID itself; status 0 once acknowledged (-ETIMEDOUT after 10 ms).
//      KFD's own flushes go through ioctls that wait for every fence of the VM, a CS job among them.
//   op 15 | entry << 8: RCIU CAM entry `entry` the way the PS5 kernel writes one (its 0x9edd55d0): the
//      entry into CPG_RCIU_CAM_INDEX, then three CPG_RCIU_CAM_DATA writes, phase 0 = `size` (register |
//      PIPE0_EN << 24 | PIPE1_EN << 25), phase 1 = mask (`va` low), phase 2 = value (`va` high). Only the
//      entries kRciu lists, with their PS5 contents. The CP's register interface then forces those bits
//      in every write of that register, from any packet. `size` 0xffffffff reads the entry instead
//      (index, then three DATA reads): value = phase 0. What the entry held before goes back when the
//      client disconnects.
//   op 16: GFXOFF off while this client is connected (debugfs amdgpu_gfxoff, a request count in the
//      kernel: 0 adds a request to keep GFX powered, 1 drops it), as a PS5 title's GPU never powers its
//      graphics block down between submissions; GFXOFF cost ASTRO BOT five times the late frames. The
//      helper holds one request while any client asks and drops it when the last one disconnects. When the last
//      holder (a title) has gone, the page cache is dropped and memory compacted a few seconds later
//      (MemCleanup, once Steam is back; KYTY_LODHW_DROP_CACHES=0 turns that off). While a holder is connected, the evdev touch pad node
//      of every DualSense, DualSense Edge and DualShock 4 is grabbed, so the compositor moves no cursor with it
//      over the title (PadGrab; KYTY_LODHW_PAD_GRAB=0 turns that off).
//   op 17 | vmid << 8, size = pasid: every wave of gfx-hub VMID `vmid` (1-7) killed, as the PS5 kernel ends a hung
//      title's waves and as amdgpu's soft recovery does on gfx9 (gfx_v9_0_ring_soft_recovery; gfx10 has none): SQ_CMD
//      = CMD 3 (KILL) | MODE 1 (broadcast) | CHECK_VMID | vmid << 28. Only when IH_VMID_n_LUT says that VMID serves
//      `pasid` and the client process holds a DRM fd with that PASID (its /proc fdinfo): a client kills its own waves
//      and no one else's. KFD's VMIDs (8-15) are refused, since KFD ends its own queues' waves, unless the helper is
//      built with -DKYTY_LODHW_SQKILL_KFD (probing only). value = the SQ_CMD word written.
// Build: cc -O2 -pthread -o kyty-lodhw kyty-lodhw.c. Run as root: kyty-lodhw [socket path] [socket group gid]

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/input.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

enum {
	kCntl0      = 0x20ad,
	kCntl1      = 0x20ae,
	kCntl2      = 0x20af,
	kCntl3      = 0x20b0,
	kCpfStatus  = 0x1260 + 0x0e27,
	kSpmMcCntl  = 0xA000 + 0x4c71,
	kIhVmidLut  = 0x10A0, // IH_VMID_0_LUT (OSSSYS seg0 0x10A0): the PASID each gfx-hub VMID serves
	kInvReq     = 0x28b3, // GCVM_INVALIDATE_ENG16_REQ: amdgpu gives its rings 0-13 and keeps 17
	kInvAck     = 0x28c5, // GCVM_INVALIDATE_ENG16_ACK
	kSqCmd      = 0x1260 + 0x111b, // SQ_CMD (GC segment 0)
	kReport     = 1u << 19,
	kCachePol   = 1u << 28,
	kEnable     = 1u << 29, // always set by the PS5 kernel
	kMaxReport  = 0x4000,
	kMmioDwords = 0x20000, // register MMIO aperture: 512 KiB
};

// GC registers the PS5 kernel programs differently from Linux (ps5-kernel-gc-findings, section 6).
// Absolute dword offsets: GC segment 0 is 0x1260.
static const struct {
	uint32_t    reg;
	const char* name;
} kWritable[] = {
    {0x1260 + 0x13ac, "DB_DEBUG"},       {0x1260 + 0x13af, "DB_DEBUG4"},   {0x1260 + 0x1423, "CB_HW_CONTROL_3"},
    {0x1260 + 0x1422, "CB_HW_CONTROL_4"}, {0x1260 + 0x12e2, "TA_CNTL_AUX"}, {0x1260 + 0x1588, "UTCL1_CTRL"},
    // The GDS partition of the VMIDs KFD gives user-mode compute queues (8-15). amdgpu programs it only
    // for the VMIDs of its own jobs; the PS5 kernel gives the game's queues a static one at base 0.
    {0x1260 + 0x20b0, "GDS_VMID8_BASE"},  {0x1260 + 0x20b1, "GDS_VMID8_SIZE"},  {0x1260 + 0x20b2, "GDS_VMID9_BASE"},
    {0x1260 + 0x20b3, "GDS_VMID9_SIZE"},  {0x1260 + 0x20b4, "GDS_VMID10_BASE"}, {0x1260 + 0x20b5, "GDS_VMID10_SIZE"},
    {0x1260 + 0x20b6, "GDS_VMID11_BASE"}, {0x1260 + 0x20b7, "GDS_VMID11_SIZE"}, {0x1260 + 0x20b8, "GDS_VMID12_BASE"},
    {0x1260 + 0x20b9, "GDS_VMID12_SIZE"}, {0x1260 + 0x20ba, "GDS_VMID13_BASE"}, {0x1260 + 0x20bb, "GDS_VMID13_SIZE"},
    {0x1260 + 0x20bc, "GDS_VMID14_BASE"}, {0x1260 + 0x20bd, "GDS_VMID14_SIZE"}, {0x1260 + 0x20be, "GDS_VMID15_BASE"},
    {0x1260 + 0x20bf, "GDS_VMID15_SIZE"},
};

// Registers ops 10-12 select through GRBM_GFX_CNTL: what the PS5 kernel programs per VMID (the game's
// VMIDs here: the gfx VMID amdgpu gives the VM, KFD's 8-15), per gfx pipe and per compute queue, and
// the global ones that go with them.
enum { kGlobal, kVmid, kGfxPipe, kHqd };
enum { kSel = 1u << 11, kSavedMax = 256 };
static const struct {
	uint32_t    reg;
	int         bank;
	const char* name;
} kBanked[] = {
    {0x1260 + 0x100d, kGfxPipe, "GFX_PIPE_CONTROL"},
    {0x1260 + 0x10aa, kVmid, "SH_MEM_BASES"},
    {0x1260 + 0x10ad, kVmid, "SH_MEM_CONFIG"},
    {0x1260 + 0x11df, kVmid, "SPI_USER_ACCUM_VMID_CNTL"},
    {0x1260 + 0x11ef, kGlobal, "SPI_CONFIG_CNTL_1"},
    {0x1260 + 0x1fad, kHqd, "CP_HQD_PERSISTENT_STATE"},
    {0x1260 + 0x1fba, kHqd, "CP_HQD_PQ_CONTROL"},
    {0x1260 + 0x1fdb, kHqd, "CP_HQD_GDS_RESOURCE_STATE"},
    // GWS and OA of KFD's VMIDs, which amdgpu leaves empty (the PS5 title's VMID has 32 and 8).
    {0x1260 + 0x20c8, kGlobal, "GDS_GWS_VMID8"},  {0x1260 + 0x20c9, kGlobal, "GDS_GWS_VMID9"},
    {0x1260 + 0x20ca, kGlobal, "GDS_GWS_VMID10"}, {0x1260 + 0x20cb, kGlobal, "GDS_GWS_VMID11"},
    {0x1260 + 0x20cc, kGlobal, "GDS_GWS_VMID12"}, {0x1260 + 0x20cd, kGlobal, "GDS_GWS_VMID13"},
    {0x1260 + 0x20ce, kGlobal, "GDS_GWS_VMID14"}, {0x1260 + 0x20cf, kGlobal, "GDS_GWS_VMID15"},
    {0x1260 + 0x20d8, kGlobal, "GDS_OA_VMID8"},   {0x1260 + 0x20d9, kGlobal, "GDS_OA_VMID9"},
    {0x1260 + 0x20da, kGlobal, "GDS_OA_VMID10"},  {0x1260 + 0x20db, kGlobal, "GDS_OA_VMID11"},
    {0x1260 + 0x20dc, kGlobal, "GDS_OA_VMID12"},  {0x1260 + 0x20dd, kGlobal, "GDS_OA_VMID13"},
    {0x1260 + 0x20de, kGlobal, "GDS_OA_VMID14"},  {0x1260 + 0x20df, kGlobal, "GDS_OA_VMID15"},
};
enum { kHqdActive = 0x1260 + 0x1fab, kHqdVmid = 0x1260 + 0x1fac };

// RCIU CAM (CPG_RCIU_CAM_INDEX / DATA) and the entries the PS5 kernel programs for Oberon C0.
enum { kRciuIndex = 0x1260 + 0x1f44, kRciuData = 0x1260 + 0x1f45, kRciuEntries = 32 };
static const struct {
	uint32_t    entry, phase0, mask, value;
	const char* name;
} kRciu[] = {
    // PA_SC_SHADER_CONTROL.LOAD_COLLISION_WAVEID always 1, on both gfx pipes.
    {19, 0xa310u | 1u << 24 | 1u << 25, 4u, 4u, "PA_SC_SHADER_CONTROL.LOAD_COLLISION_WAVEID"},
};


// CP jump table access (GC segment 1 is 0xA000): {address register, data register} per engine.
static const uint32_t kJt[3][2] = {{0xA000 + 0x5814, 0xA000 + 0x5815}, {0xA000 + 0x5816, 0xA000 + 0x5817},
                                   {0xA000 + 0x5818, 0xA000 + 0x5819}};

static pthread_mutex_t g_hw = PTHREAD_MUTEX_INITIALIZER;
static int             g_gfxoff = -1;      // debugfs amdgpu_gfxoff
static uint32_t        g_gfxoff_holders;   // clients that asked for GFXOFF off (op 16)

// One request to the kernel's GFXOFF count: 0 keeps GFX powered, 1 allows GFXOFF again. 0 or -errno.
static int GfxoffRequest(uint32_t allow) {
	return g_gfxoff >= 0 && pwrite(g_gfxoff, &allow, 4, 0) == 4 ? 0 : -EIO;
}

// After a title: once the last GFXOFF holder (a running title, op 16) has gone and none came back within
// kMemSettleSec, the page cache and slab caches are dropped and memory is compacted (/proc/sys/vm/drop_caches 3,
// compact_memory 1). A title leaves gigabytes of its files in the page cache, and the next one asks for ~12 GiB of
// GTT faster than reclaim frees that cache: ASTRO BOT started right after another title was OOM-killed and only
// came up on the second try. KYTY_LODHW_DROP_CACHES=0 in the service's environment turns it off.
// The cleanup waits for Steam: it runs once Steam's UI (a steamwebhelper process) has been up for kSteamSettleSec,
// or after kSteamWaitSec without Steam. A compaction while Steam was down (the run script unloads it for the title)
// left Steam, at its next start, ignoring the Steam Controller (2026) until its Steam button was pressed: 9 of 9 starts
// after one, 0 of 5 without, and a compaction with Steam running did not (2026-12-14, ISSUES.md). The cause inside
// Steam is not known. KYTY_LODHW_CLEANUP_WAIT_STEAM=0 runs it kMemSettleSec after the title, as before.
static const unsigned  kMemSettleSec   = 3;
static const unsigned  kSteamSettleSec = 20;
static const unsigned  kSteamWaitSec   = 180;
static pthread_mutex_t g_mem = PTHREAD_MUTEX_INITIALIZER;
static uint64_t        g_mem_gen; // the latest departure; an older cleanup thread stands down

static long MemAvailableMiB(void) {
	FILE* f = fopen("/proc/meminfo", "re");
	long  kb = -1;
	if (f != NULL) {
		char line[128];
		while (fgets(line, sizeof(line), f) != NULL) {
			if (sscanf(line, "MemAvailable: %ld kB", &kb) == 1) {
				break;
			}
		}
		fclose(f);
	}
	return kb < 0 ? -1 : kb / 1024;
}

static int WriteProc(const char* path, const char* value) {
	const int fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0) {
		return -errno;
	}
	const ssize_t n = write(fd, value, strlen(value));
	const int     r = n == (ssize_t)strlen(value) ? 0 : -errno;
	close(fd);
	return r;
}

static double MemNow(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

// A process named steamwebhelper (Steam's UI) runs.
static int SteamUiRunning(void) {
	DIR* d = opendir("/proc");
	if (d == NULL) {
		return 0;
	}
	int            found = 0;
	struct dirent* e;
	while (!found && (e = readdir(d)) != NULL) {
		if (e->d_name[0] < '1' || e->d_name[0] > '9') {
			continue;
		}
		char path[16 + sizeof(e->d_name)];
		snprintf(path, sizeof(path), "/proc/%s/comm", e->d_name);
		FILE* f = fopen(path, "re");
		if (f == NULL) {
			continue;
		}
		char comm[32] = {0};
		if (fgets(comm, sizeof(comm), f) != NULL) {
			found = strncmp(comm, "steamwebhelper", 14) == 0;
		}
		fclose(f);
	}
	closedir(d);
	return found;
}

// A title is running again, or a later departure does the cleanup.
static int MemCleanupStale(uint64_t gen) {
	pthread_mutex_lock(&g_hw);
	const int back = g_gfxoff_holders != 0;
	pthread_mutex_unlock(&g_hw);
	pthread_mutex_lock(&g_mem);
	const int stale = gen != g_mem_gen;
	pthread_mutex_unlock(&g_mem);
	return back || stale;
}

static void* MemCleanup(void* arg) {
	const uint64_t  gen    = (uint64_t)(uintptr_t)arg;
	struct timespec settle = {(time_t)kMemSettleSec, 0};
	nanosleep(&settle, NULL); // the title's GPU buffers are freed after its process has gone
	if (MemCleanupStale(gen)) {
		return NULL;
	}
	const char* w = getenv("KYTY_LODHW_CLEANUP_WAIT_STEAM");
	if (w == NULL || w[0] != '0') {
		unsigned up = 0, waited = 0;
		for (; waited < kSteamWaitSec && up < kSteamSettleSec; waited++) {
			struct timespec one = {1, 0};
			nanosleep(&one, NULL);
			if (MemCleanupStale(gen)) {
				return NULL;
			}
			up = SteamUiRunning() ? up + 1 : 0;
		}
		fprintf(stderr, "kyty-lodhw: after the title: %s after %u s\n",
		        up >= kSteamSettleSec ? "Steam's UI is up, cleaning up" : "no Steam UI, cleaning up anyway", waited + kMemSettleSec);
	}
	const long   before = MemAvailableMiB();
	const double t0     = MemNow();
	sync();
	const int    dropped = WriteProc("/proc/sys/vm/drop_caches", "3");
	const double t1      = MemNow();
	const int    compact = WriteProc("/proc/sys/vm/compact_memory", "1");
	const double t2      = MemNow();
	fprintf(stderr, "kyty-lodhw: after the title: caches dropped %s (%.0f ms), memory compacted %s (%.0f ms), MemAvailable %ld -> %ld MiB\n",
	        dropped == 0 ? "ok" : strerror(-dropped), (t1 - t0) * 1e3, compact == 0 ? "ok" : strerror(-compact), (t2 - t1) * 1e3, before,
	        MemAvailableMiB());
	return NULL;
}

// The last GFXOFF holder just left (with g_hw held).
static void ScheduleMemCleanup(void) {
	const char* v = getenv("KYTY_LODHW_DROP_CACHES");
	if (v != NULL && v[0] == '0') {
		return;
	}
	pthread_mutex_lock(&g_mem);
	const uint64_t gen = ++g_mem_gen;
	pthread_mutex_unlock(&g_mem);
	pthread_t t;
	if (pthread_create(&t, NULL, MemCleanup, (void*)(uintptr_t)gen) == 0) {
		pthread_detach(t);
	}
}

// While a title runs (a GFXOFF holder, op 16), the evdev touch pad node of every connected DualSense, DualSense
// Edge and DualShock 4 is grabbed (EVIOCGRAB). The compositor (gamescope, KWin) reads that node as a touchpad and
// moved the mouse cursor with it over the title; under the grab it gets no events. The title reads the touch pad
// through hidraw (SDL's HIDAPI driver), which the grab does not touch. The grab goes once the last holder has
// gone, so the desktop has its touch pad back; the helper rescans every kPadScanMs for controllers connected
// later. A global udev rule (LIBINPUT_IGNORE_DEVICE) took the touch pad from the desktop as well.
// The same goes for the keyboard and mouse a Steam Controller (2026) presents itself (its firmware's "lizard mode",
// 28DE:1302/1303/1304): over USB its A sent Enter next to the gamepad's A, which reached the title through the
// compositor as Options (KytyPS5's default Enter binding). Steam and SDL read that controller through hidraw.
// KYTY_LODHW_PAD_GRAB=0 in the service's environment turns it off.
static const unsigned kPadScanMs = 1000;
enum { kPadMax = 8 };
struct PadGrab {
	int   fd; // -1: the grab was refused (another process holds one); tried again at every scan
	dev_t rdev;
	int   seen;
	char  node[32];
};
static struct PadGrab g_pads[kPadMax];
static unsigned       g_npads;

// The touch pad input device hid-playstation (and hid-sony) registers next to the controller: "Sony Interactive
// Entertainment DualSense Wireless Controller Touchpad" over USB, "DualSense Wireless Controller Touchpad" over
// Bluetooth, "... DualSense Edge Wireless Controller Touchpad", "... Wireless Controller Touchpad" (DualShock 4).
static int PadIsControllerTouchpad(const char* name) {
	static const char kSuffix[] = "Wireless Controller Touchpad";
	const size_t      n         = strlen(name);
	return n >= sizeof(kSuffix) - 1 && strcmp(name + n - (sizeof(kSuffix) - 1), kSuffix) == 0;
}

// The keyboard/mouse node of a Steam Controller (2026): name "... Steam Controller", USB ids 28DE:1302/1303/1304.
static int PadIsSteamControllerLizard(const char* sysdir, const char* name) {
	if (strstr(name, "Steam Controller") == NULL) {
		return 0;
	}
	char     path[320];
	unsigned vid = 0, pid = 0;
	snprintf(path, sizeof(path), "%s/device/id/vendor", sysdir);
	FILE* f = fopen(path, "re");
	if (f == NULL || fscanf(f, "%x", &vid) != 1) {
		if (f != NULL) {
			fclose(f);
		}
		return 0;
	}
	fclose(f);
	snprintf(path, sizeof(path), "%s/device/id/product", sysdir);
	f = fopen(path, "re");
	if (f == NULL || fscanf(f, "%x", &pid) != 1) {
		if (f != NULL) {
			fclose(f);
		}
		return 0;
	}
	fclose(f);
	return vid == 0x28de && (pid == 0x1302 || pid == 0x1303 || pid == 0x1304);
}

static void PadForget(unsigned i, const char* why) {
	if (g_pads[i].fd >= 0) {
		close(g_pads[i].fd); // ends the grab
		fprintf(stderr, "kyty-lodhw: touch pad %s %s\n", g_pads[i].node, why);
	}
	g_pads[i] = g_pads[--g_npads];
}

static void PadScan(void) {
	// A grabbed node whose controller went away reads ENODEV; its device number can come back with the next
	// controller, so it goes before the scan. The events the grab collects are dropped.
	for (unsigned i = 0; i < g_npads;) {
		g_pads[i].seen = 0;
		if (g_pads[i].fd >= 0) {
			struct input_event ev[64];
			ssize_t            r;
			while ((r = read(g_pads[i].fd, ev, sizeof(ev))) > 0) {
			}
			if (r < 0 && errno == ENODEV) {
				PadForget(i, "gone");
				continue;
			}
		}
		i++;
	}
	glob_t g;
	if (glob("/sys/class/input/event*", 0, NULL, &g) == 0) {
		for (size_t k = 0; k < g.gl_pathc; k++) {
			char path[300];
			char name[256] = "";
			snprintf(path, sizeof(path), "%s/device/name", g.gl_pathv[k]);
			FILE* f = fopen(path, "re");
			if (f == NULL) {
				continue;
			}
			const int got = fgets(name, sizeof(name), f) != NULL;
			fclose(f);
			name[strcspn(name, "\n")] = '\0';
			if (!got || (!PadIsControllerTouchpad(name) && !PadIsSteamControllerLizard(g.gl_pathv[k], name))) {
				continue;
			}
			const char* base = strrchr(g.gl_pathv[k], '/');
			char        node[32];
			snprintf(node, sizeof(node), "/dev/input/%s", base != NULL ? base + 1 : "");
			struct stat st;
			if (stat(node, &st) != 0) {
				continue;
			}
			unsigned i = 0;
			while (i < g_npads && g_pads[i].rdev != st.st_rdev) {
				i++;
			}
			const int fresh = i == g_npads;
			if (!fresh) {
				g_pads[i].seen = 1;
				if (g_pads[i].fd >= 0) {
					continue;
				}
			} else if (g_npads < kPadMax) {
				g_pads[g_npads] = (struct PadGrab){.fd = -1, .rdev = st.st_rdev, .seen = 1};
				snprintf(g_pads[g_npads].node, sizeof(g_pads[g_npads].node), "%s", node);
				g_npads++;
			} else {
				continue;
			}
			const int fd = open(node, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
			if (fd >= 0 && ioctl(fd, EVIOCGRAB, 1) == 0) {
				g_pads[i].fd = fd;
				fprintf(stderr, "kyty-lodhw: touch pad %s (%s) grabbed while the title runs\n", node, name);
				continue;
			}
			const int err = errno;
			if (fd >= 0) {
				close(fd);
			}
			if (fresh) {
				fprintf(stderr, "kyty-lodhw: touch pad %s (%s) not grabbed: %s\n", node, name, strerror(err));
			}
		}
		globfree(&g);
	}
	for (unsigned i = 0; i < g_npads;) {
		if (!g_pads[i].seen) {
			PadForget(i, "gone");
			continue;
		}
		i++;
	}
}

static void* PadGrabThread(void* arg) {
	(void)arg;
	const struct timespec tick = {(time_t)(kPadScanMs / 1000), (long)(kPadScanMs % 1000) * 1000000L};
	for (;;) {
		pthread_mutex_lock(&g_hw);
		const int title = g_gfxoff_holders != 0;
		pthread_mutex_unlock(&g_hw);
		if (title) {
			PadScan();
		} else {
			while (g_npads != 0) {
				PadForget(g_npads - 1, "released");
			}
		}
		nanosleep(&tick, NULL);
	}
	return NULL;
}

static uint32_t Rd(uint32_t reg);
static int      Wr(uint32_t reg, uint32_t v);
static uint32_t RdSel(uint32_t reg, uint32_t sel);
static int      WrSel(uint32_t reg, uint32_t sel, uint32_t v);

static void RciuWrite(uint32_t entry, const uint32_t phase[3]) {
	Wr(kRciuIndex, entry);
	for (int i = 0; i < 3; i++) {
		Wr(kRciuData, phase[i]);
	}
}

static void RciuRead(uint32_t entry, uint32_t phase[3]) {
	Wr(kRciuIndex, entry);
	for (int i = 0; i < 3; i++) {
		phase[i] = Rd(kRciuData);
	}
}

#define kGoldenPath "/etc/kyty/ps5-golden.conf"
static struct Golden {
	uint32_t reg, mask, value, saved;
	int      applied;
	char     name[40];
} g_golden[128];
static uint32_t g_golden_count;

// Entries whose register reads all ones (blocked for the host while PSP owns it) are skipped.
static void LoadGolden(void) {
	FILE* f = fopen(kGoldenPath, "re");
	if (f == NULL) {
		return;
	}
	char line[256];
	while (fgets(line, sizeof(line), f) != NULL && g_golden_count < sizeof(g_golden) / sizeof(g_golden[0])) {
		struct Golden e;
		memset(&e, 0, sizeof(e));
		if (line[0] == '#' || sscanf(line, "%x %x %x %39s", &e.reg, &e.mask, &e.value, e.name) < 3) {
			continue;
		}
		if (e.reg >= kMmioDwords || Rd(e.reg) == 0xffffffffu) {
			fprintf(stderr, "kyty-lodhw: golden %s 0x%05x not accessible, skipped\n", e.name, e.reg);
			continue;
		}
		g_golden[g_golden_count++] = e;
	}
	fclose(f);
	fprintf(stderr, "kyty-lodhw: %u golden entries from %s\n", g_golden_count, kGoldenPath);
}

static uint32_t ApplyGolden(struct Golden* e) {
	const uint32_t cur  = Rd(e->reg);
	const uint32_t want = (cur & ~e->mask) | (e->value & e->mask);
	if (!e->applied) {
		e->saved   = cur;
		e->applied = 1;
	}
	if (want != cur) {
		Wr(e->reg, want);
		fprintf(stderr, "kyty-lodhw: golden %s 0x%08x -> 0x%08x\n", e->name, cur, want);
	}
	return Rd(e->reg);
}

static void RestoreGolden(struct Golden* e) {
	if (e->applied) {
		Wr(e->reg, e->saved);
		e->applied = 0;
		fprintf(stderr, "kyty-lodhw: golden %s restored to 0x%08x\n", e->name, e->saved);
	}
}

static int g_regs = -1;

// amdgpu_regs takes a GRBM_GFX_CNTL selection in the file offset (bit 61; ME [33:24], PIPE [43:34],
// QUEUE [53:44], VMID [58:54]), applies it under srbm_mutex and selects 0 again afterwards.
static off_t Off(uint32_t reg, uint32_t sel) {
	uint64_t o = (uint64_t)reg * 4;
	if ((sel & kSel) != 0) {
		o |= 1ull << 61 | (uint64_t)((sel >> 2) & 3u) << 24 | (uint64_t)(sel & 3u) << 34 | (uint64_t)((sel >> 8) & 7u) << 44 |
		     (uint64_t)((sel >> 4) & 0xfu) << 54;
	}
	return (off_t)o;
}

static uint32_t RdSel(uint32_t reg, uint32_t sel) {
	uint32_t v = 0;
	if (pread(g_regs, &v, 4, Off(reg, sel)) != 4) {
		return 0xffffffffu;
	}
	return v;
}

static int WrSel(uint32_t reg, uint32_t sel, uint32_t v) {
	return pwrite(g_regs, &v, 4, Off(reg, sel)) == 4 ? 0 : -errno;
}

static uint32_t Rd(uint32_t reg) { return RdSel(reg, 0); }
static int      Wr(uint32_t reg, uint32_t v) { return WrSel(reg, 0, v); }

static double Now(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

// Waits for the previous report to finish (REPORT_AND_RESET clear), up to `seconds`.
static int Idle(double seconds) {
	const double end = Now() + seconds;
	for (;;) {
		const uint32_t c3 = Rd(kCntl3);
		if (c3 == 0xffffffffu) {
			return -EIO;
		}
		if ((c3 & kReport) == 0) {
			return 0;
		}
		if (Now() > end) {
			return -ETIMEDOUT;
		}
		usleep(20);
	}
}

static int Report(uint64_t va, uint32_t size, uint32_t vmid) {
	if (size < 0x40 || size > kMaxReport || (va & 0x3f) != 0 || (va >> 48) != 0 || vmid == 0 || vmid > 15) {
		return -EINVAL;
	}
	int r = Idle(0.01);
	if (r != 0) {
		return r;
	}
	if ((r = Wr(kCntl0, size)) != 0 || (r = Wr(kCntl1, (uint32_t)(va >> 6))) != 0 ||
	    (r = Wr(kCntl2, (uint32_t)(va >> 38) & 0x3ffu)) != 0 ||
	    (r = Wr(kCntl3, kEnable | kCachePol | kReport | (vmid << 23))) != 0) {
		return r;
	}
	return Idle(0.01);
}

static const char* WritableName(uint32_t reg) {
	for (size_t i = 0; i < sizeof(kWritable) / sizeof(kWritable[0]); i++) {
		if (kWritable[i].reg == reg) {
			return kWritable[i].name;
		}
	}
	for (uint32_t i = 0; i < g_golden_count; i++) {
		if (g_golden[i].reg == reg) {
			return g_golden[i].name;
		}
	}
	return NULL;
}

// The name op 10 writes `reg` under for selection `sel`, or NULL when it may not: banked registers only
// with a selection their bank has (a compute queue only while it is KFD's, active in VMID 8-15), the
// others only unselected.
static const char* BankedName(uint32_t reg, uint32_t sel) {
	const uint32_t pipe = sel & 3u, me = (sel >> 2) & 3u, vmid = (sel >> 4) & 0xfu, queue = (sel >> 8) & 7u;
	if (sel >= 2 * kSel) {
		return NULL;
	}
	for (size_t i = 0; i < sizeof(kBanked) / sizeof(kBanked[0]); i++) {
		if (kBanked[i].reg != reg) {
			continue;
		}
		switch (kBanked[i].bank) {
			case kGlobal: return sel == 0 ? kBanked[i].name : NULL;
			case kVmid: return (sel & kSel) != 0 && pipe == 0 && me == 0 && queue == 0 && vmid != 0 ? kBanked[i].name : NULL;
			case kGfxPipe: return (sel & kSel) != 0 && pipe < 2 && me == 0 && queue == 0 && vmid == 0 ? kBanked[i].name : NULL;
			default:
				return (sel & kSel) != 0 && (me == 1 || me == 2) && vmid == 0 && (RdSel(kHqdActive, sel) & 1u) != 0 &&
				               (RdSel(kHqdVmid, sel) & 0xfu) >= 8
				           ? kBanked[i].name
				           : NULL;
		}
	}
	return sel == 0 ? WritableName(reg) : NULL;
}

struct Saved {
	uint32_t reg, sel, old, set;
};

// Puts one op 10 write back, unless it went to a compute queue that is no longer mapped (its next
// mapping loads the queue's MQD anyway). The value found first shows whether something rewrote it.
static void RestoreSaved(const struct Saved* e) {
	const char*    name = BankedName(e->reg, e->sel);
	const uint32_t cur  = RdSel(e->reg, e->sel);
	if (name == NULL) {
		fprintf(stderr, "kyty-lodhw: 0x%05x [sel 0x%03x] not restored (queue unmapped), reads 0x%08x\n", e->reg, e->sel, cur);
		return;
	}
	WrSel(e->reg, e->sel, e->old);
	fprintf(stderr, "kyty-lodhw: %s [sel 0x%03x] 0x%08x (set 0x%08x) restored to 0x%08x\n", name, e->sel, cur, e->set, e->old);
}

// Whether process `pid` holds a DRM fd whose fdinfo has "pasid:\t<pasid>" (amdgpu's line for the fd's VM).
static int PidHasPasid(pid_t pid, uint32_t pasid) {
	char pattern[64];
	snprintf(pattern, sizeof(pattern), "/proc/%d/fdinfo/*", (int)pid);
	glob_t g;
	if (glob(pattern, 0, NULL, &g) != 0) {
		return 0;
	}
	int found = 0;
	for (size_t i = 0; i < g.gl_pathc && !found; i++) {
		FILE* f = fopen(g.gl_pathv[i], "re");
		if (f == NULL) {
			continue;
		}
		char line[128];
		while (fgets(line, sizeof(line), f) != NULL) {
			unsigned v = 0;
			if (sscanf(line, "pasid: %u", &v) == 1) {
				found = v == pasid;
				break;
			}
		}
		fclose(f);
	}
	globfree(&g);
	return found;
}

// Op 17: SQ_CMD KILL for every wave of `vmid`, if `pasid` owns it and is the client's. 0 or -errno.
static int SqKill(int c, uint32_t vmid, uint32_t pasid, uint32_t* word) {
#ifdef KYTY_LODHW_SQKILL_KFD
	const uint32_t last = 15;
#else
	const uint32_t last = 7;
#endif
	if (vmid == 0 || vmid > last || pasid == 0) {
		return -EINVAL;
	}
	struct ucred cr;
	socklen_t    len = sizeof(cr);
	if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cr, &len) != 0 || !PidHasPasid(cr.pid, pasid)) {
		return -EPERM;
	}
	if (Rd(kIhVmidLut + vmid) != pasid) {
		return -ESRCH;
	}
	// With GFXOFF the SQ is powered down and the write is lost; a client that hangs keeps GFX busy anyway, but
	// hold a request for the write as op 16 does.
	const int gfxoff = g_gfxoff_holders == 0 && GfxoffRequest(0) == 0;
	*word = 3u | 1u << 4 | 1u << 7 | vmid << 28;
	const int r = Wr(kSqCmd, *word);
	if (gfxoff) {
		GfxoffRequest(1);
	}
	fprintf(stderr, "kyty-lodhw: SQ_CMD 0x%08x: waves of VMID %u (pasid %u, pid %d) killed%s\n", *word, vmid, pasid, (int)cr.pid,
	        r == 0 ? "" : " (write failed)");
	return r;
}

// One connected client. Only a client that issued reports leaves the reporter to be reset.
static void* Client(void* arg) {
	const int     c       = (int)(intptr_t)arg;
	unsigned long reports = 0, failures = 0;
	struct Saved* saved   = calloc(kSavedMax, sizeof(struct Saved));
	uint32_t      nsaved  = 0;
	int           golden  = 0; // op 7 asked to restore the golden table at disconnect
	uint32_t      rciu_old[kRciuEntries][3];
	uint32_t      rciu_set = 0; // entries op 15 changed, put back at disconnect
	int           gfxoff_held = 0; // op 16 asked to keep GFX powered
	for (;;) {
		struct {
			uint32_t op, size;
			uint64_t va;
		} q;
		if (recv(c, &q, sizeof(q), 0) != (ssize_t)sizeof(q)) {
			break;
		}
		struct {
			int32_t  status;
			uint32_t value;
		} rep = {0, 0};
		pthread_mutex_lock(&g_hw);
		if (q.op == 1) {
			rep.value = Rd(kSpmMcCntl) & 0xfu;
		} else if (q.op == 2) {
			rep.status = Report(q.va, q.size, Rd(kSpmMcCntl) & 0xfu);
			if (rep.status == 0) {
				reports++;
			} else if (failures++ < 8) {
				fprintf(stderr, "kyty-lodhw: report of 0x%x bytes at 0x%llx failed: %s\n", q.size,
				        (unsigned long long)q.va, strerror(-rep.status));
			}
		} else if ((q.op & 0xffu) == 3) {
			const uint32_t pasid = q.op >> 8;
			uint32_t       vmid  = 0;
			for (uint32_t v = 1; v < 16 && pasid != 0; v++) {
				if (Rd(kIhVmidLut + v) == pasid) {
					vmid = v;
					break;
				}
			}
			rep.value  = vmid;
			rep.status = vmid == 0 ? -ESRCH : Report(q.va, q.size, vmid);
			// The VMID could have gone to another VM meanwhile; the report then landed there.
			if (rep.status == 0 && Rd(kIhVmidLut + vmid) != pasid) {
				rep.status = -EAGAIN;
			}
			if (rep.status == 0) {
				reports++;
			} else if (failures++ < 8) {
				fprintf(stderr, "kyty-lodhw: report for pasid %u (VMID %u) at 0x%llx failed: %s\n", pasid, vmid,
				        (unsigned long long)q.va, strerror(-rep.status));
			}
		} else if (q.op == 4) {
			rep.status = q.size < kMmioDwords ? 0 : -EINVAL;
			rep.value  = rep.status == 0 ? Rd(q.size) : 0;
		} else if (q.op == 5) {
			const char* name = WritableName(q.size);
			if (name == NULL) {
				rep.status = -EPERM;
			} else {
				const uint32_t old = Rd(q.size);
				rep.status         = Wr(q.size, (uint32_t)q.va);
				rep.value          = Rd(q.size);
				fprintf(stderr, "kyty-lodhw: %s 0x%08x -> 0x%08x (reads 0x%08x)\n", name, old, (uint32_t)q.va, rep.value);
			}
		} else if (q.op == 6) {
			if (q.size > 2 || q.va >= 0x100) {
				rep.status = -EINVAL;
			} else {
				rep.status = Wr(kJt[q.size][0], (uint32_t)q.va);
				rep.value  = rep.status == 0 ? Rd(kJt[q.size][1]) : 0;
			}
		} else if (q.op == 7 || q.op == 8) {
			golden |= q.op == 7 && q.va == 1;
			if (q.size == 0xffffffffu) {
				for (uint32_t i = 0; i < g_golden_count; i++) {
					const uint32_t before = Rd(g_golden[i].reg);
					if (q.op == 7) {
						rep.value += ApplyGolden(&g_golden[i]) != before;
					} else {
						RestoreGolden(&g_golden[i]);
					}
				}
			} else if (q.size < g_golden_count) {
				if (q.op == 7) {
					rep.value = ApplyGolden(&g_golden[q.size]);
				} else {
					RestoreGolden(&g_golden[q.size]);
					rep.value = Rd(g_golden[q.size].reg);
				}
			} else {
				rep.status = -ENOENT;
			}
		} else if (q.op == 9) {
			rep.status = q.size < g_golden_count ? 0 : -ENOENT;
			rep.value  = rep.status == 0 ? g_golden[q.size].reg : 0;
		} else if ((q.op & 0xffu) == 10) {
			const uint32_t sel  = q.op >> 8;
			const uint32_t mask = (uint32_t)(q.va >> 32);
			const char*    name = BankedName(q.size, sel);
			uint32_t       i    = 0;
			while (i < nsaved && (saved[i].reg != q.size || saved[i].sel != sel)) {
				i++;
			}
			if (name == NULL || mask == 0) {
				rep.status = name == NULL ? -EPERM : -EINVAL;
			} else if (i == nsaved && (saved == NULL || nsaved == kSavedMax)) {
				rep.status = -ENOSPC;
			} else {
				const uint32_t old  = RdSel(q.size, sel);
				const uint32_t want = (old & ~mask) | ((uint32_t)q.va & mask);
				if (i == nsaved) {
					saved[nsaved++] = (struct Saved) {q.size, sel, old, want};
				}
				saved[i].set = want;
				rep.status   = want != old ? WrSel(q.size, sel, want) : 0;
				rep.value    = RdSel(q.size, sel);
				if (want != old) {
					fprintf(stderr, "kyty-lodhw: %s [sel 0x%03x] 0x%08x -> 0x%08x (reads 0x%08x)\n", name, sel, old, want, rep.value);
				}
			}
		} else if ((q.op & 0xffu) == 11) {
			const uint32_t sel = q.op >> 8;
			for (uint32_t i = nsaved; i-- > 0;) {
				if (q.size == 0xffffffffu || (saved[i].reg == q.size && saved[i].sel == sel)) {
					RestoreSaved(&saved[i]);
					memmove(&saved[i], &saved[i + 1], (nsaved - i - 1) * sizeof(saved[0]));
					nsaved--;
					rep.value++;
				}
			}
		} else if ((q.op & 0xffu) == 12) {
			const uint32_t sel = q.op >> 8;
			rep.status         = q.size < kMmioDwords && sel < 2 * kSel ? 0 : -EINVAL;
			rep.value          = rep.status == 0 ? RdSel(q.size, sel) : 0;
		} else if ((q.op & 0xffu) == 13) {
			const uint32_t pasid = q.op >> 8;
			rep.status           = -ESRCH;
			for (uint32_t v = 1; v < 8 && pasid != 0; v++) {
				if (Rd(kIhVmidLut + v) == pasid) {
					rep.value  = v;
					rep.status = 0;
					break;
				}
			}
		} else if ((q.op & 0xffu) == 14) {
			// Legacy invalidation (L2 PTEs and PDEs, L1 PTEs) of KFD's VMIDs in the mask, on an
			// engine amdgpu leaves free; the ACK bits clear on the request and are set once done.
			const uint32_t mask = (q.op >> 8) & 0xffffu;
			rep.status          = mask != 0 && (mask & 0xffu) == 0 ? 0 : -EINVAL;
			if (rep.status == 0) {
				Wr(kInvReq, 0x00f80000u | mask);
				const double end = Now() + 0.01;
				uint32_t     ack = 0;
				while (((ack = Rd(kInvAck)) & mask) != mask && Now() < end) {
				}
				rep.value  = ack;
				rep.status = (ack & mask) == mask ? 0 : -ETIMEDOUT;
			}
		} else if ((q.op & 0xffu) == 15) {
			const uint32_t entry = q.op >> 8;
			size_t         k     = 0;
			while (k < sizeof(kRciu) / sizeof(kRciu[0]) && kRciu[k].entry != entry) {
				k++;
			}
			if (q.size == 0xffffffffu && entry < kRciuEntries) {
				uint32_t phase[3];
				RciuRead(entry, phase);
				rep.value = phase[0];
				fprintf(stderr, "kyty-lodhw: RCIU CAM %u reads 0x%08x 0x%08x 0x%08x\n", entry, phase[0], phase[1], phase[2]);
			} else if (k == sizeof(kRciu) / sizeof(kRciu[0]) || q.size != kRciu[k].phase0 || (uint32_t)q.va != kRciu[k].mask ||
			           (uint32_t)(q.va >> 32) != kRciu[k].value) {
				rep.status = -EPERM;
			} else {
				if ((rciu_set & (1u << entry)) == 0) {
					RciuRead(entry, rciu_old[entry]);
					rciu_set |= 1u << entry;
				}
				const uint32_t phase[3] = {kRciu[k].phase0, kRciu[k].mask, kRciu[k].value};
				RciuWrite(entry, phase);
				uint32_t now[3];
				RciuRead(entry, now);
				rep.value = now[0];
				fprintf(stderr, "kyty-lodhw: RCIU CAM %u (%s) 0x%08x 0x%08x 0x%08x -> 0x%08x 0x%08x 0x%08x (reads 0x%08x 0x%08x 0x%08x)\n",
				        entry, kRciu[k].name, rciu_old[entry][0], rciu_old[entry][1], rciu_old[entry][2], phase[0], phase[1], phase[2],
				        now[0], now[1], now[2]);
			}
		} else if (q.op == 16) {
			if (!gfxoff_held) {
				rep.status = g_gfxoff_holders == 0 ? GfxoffRequest(0) : 0;
				if (rep.status == 0) {
					gfxoff_held = 1;
					g_gfxoff_holders++;
					fprintf(stderr, "kyty-lodhw: GFXOFF off (%u clients)\n", g_gfxoff_holders);
				}
			}
			rep.value = g_gfxoff_holders;
		} else if ((q.op & 0xffu) == 17) {
			rep.status = SqKill(c, q.op >> 8, q.size, &rep.value);
		} else {
			rep.status = -EINVAL;
		}
		pthread_mutex_unlock(&g_hw);
		if (send(c, &rep, sizeof(rep), MSG_NOSIGNAL) != (ssize_t)sizeof(rep)) {
			break;
		}
	}
	close(c);
	if (gfxoff_held) {
		pthread_mutex_lock(&g_hw);
		if (--g_gfxoff_holders == 0) {
			GfxoffRequest(1);
			ScheduleMemCleanup(); // the title has gone: its file cache next
		}
		fprintf(stderr, "kyty-lodhw: GFXOFF request dropped (%u clients left)\n", g_gfxoff_holders);
		pthread_mutex_unlock(&g_hw);
	}
	if (rciu_set != 0) {
		pthread_mutex_lock(&g_hw);
		for (uint32_t e = 0; e < kRciuEntries; e++) {
			if ((rciu_set & (1u << e)) != 0) {
				RciuWrite(e, rciu_old[e]);
				fprintf(stderr, "kyty-lodhw: RCIU CAM %u put back to 0x%08x 0x%08x 0x%08x\n", e, rciu_old[e][0], rciu_old[e][1],
				        rciu_old[e][2]);
			}
		}
		pthread_mutex_unlock(&g_hw);
	}
	if (nsaved != 0 || golden) {
		// The client is gone: what it changed goes back, last change first.
		pthread_mutex_lock(&g_hw);
		for (uint32_t i = nsaved; i-- > 0;) {
			RestoreSaved(&saved[i]);
		}
		for (uint32_t i = 0; golden && i < g_golden_count; i++) {
			RestoreGolden(&g_golden[i]);
		}
		pthread_mutex_unlock(&g_hw);
	}
	free(saved);
	if (reports != 0 || failures != 0) {
		// The client is gone: leave the reporter idle with no buffer behind it.
		pthread_mutex_lock(&g_hw);
		Idle(0.05);
		Wr(kCntl3, 0);
		Wr(kCntl2, 0);
		Wr(kCntl1, 0);
		Wr(kCntl0, 0);
		pthread_mutex_unlock(&g_hw);
		fprintf(stderr, "kyty-lodhw: client done, %lu reports, %lu failures\n", reports, failures);
	}
	return NULL;
}

// Opens the card's debugfs files. Called again, it puts the new files under the descriptors already in use.
static int OpenCard(void) {
	glob_t g;
	if (glob("/sys/kernel/debug/dri/*/amdgpu_regs", 0, NULL, &g) != 0 || g.gl_pathc == 0) {
		fprintf(stderr, "kyty-lodhw: no debugfs amdgpu_regs (run as root, debugfs mounted)\n");
		return -1;
	}
	char path[512];
	snprintf(path, sizeof(path), "%s", g.gl_pathv[0]);
	globfree(&g);
	const int regs = open(path, O_RDWR | O_CLOEXEC);
	if (regs < 0) {
		fprintf(stderr, "kyty-lodhw: open %s: %s\n", path, strerror(errno));
		return -1;
	}
	char* slash = strrchr(path, '/');
	snprintf(slash + 1, sizeof(path) - (size_t)(slash + 1 - path), "amdgpu_gfxoff");
	const int gfxoff = open(path, O_WRONLY | O_CLOEXEC);
	if (gfxoff < 0) {
		fprintf(stderr, "kyty-lodhw: no %s, op 16 unavailable\n", path);
	}
	if (g_regs < 0) {
		g_regs = regs;
	} else {
		dup3(regs, g_regs, O_CLOEXEC);
		close(regs);
	}
	if (g_gfxoff < 0 || gfxoff < 0) {
		if (g_gfxoff >= 0) {
			close(g_gfxoff);
		}
		g_gfxoff = gfxoff;
	} else {
		dup3(gfxoff, g_gfxoff, O_CLOEXEC);
		close(gfxoff);
	}
	return 0;
}

// amdgpu bound to the card again (a system sleep does it) leaves the open files dead: every access fails.
static void ReopenCardIfGone(void) {
	uint32_t v = 0;
	pthread_mutex_lock(&g_hw);
	if (pread(g_regs, &v, 4, Off(kCpfStatus, 0)) != 4 && OpenCard() == 0) {
		fprintf(stderr, "kyty-lodhw: amdgpu was bound again, registers reopened (CP_CPF_STATUS 0x%08x)\n", Rd(kCpfStatus));
	}
	pthread_mutex_unlock(&g_hw);
}

int main(int argc, char** argv) {
	const char* path = argc > 1 ? argv[1] : "/run/kyty-lodhw.sock";
	const int   gid  = argc > 2 ? atoi(argv[2]) : -1;
	if (OpenCard() != 0) {
		return 1;
	}
	LoadGolden();
	{
		const char* v = getenv("KYTY_LODHW_PAD_GRAB");
		pthread_t   t;
		if ((v == NULL || v[0] != '0') && pthread_create(&t, NULL, PadGrabThread, NULL) == 0) {
			pthread_detach(t);
		}
	}

	const int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
	struct sockaddr_un a;
	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
	unlink(path);
	if (s < 0 || bind(s, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(s, 4) != 0) {
		fprintf(stderr, "kyty-lodhw: socket %s: %s\n", path, strerror(errno));
		return 1;
	}
	if (gid >= 0) {
		if (chown(path, 0, (gid_t)gid) != 0 || chmod(path, 0660) != 0) {
			fprintf(stderr, "kyty-lodhw: chown/chmod %s: %s\n", path, strerror(errno));
		}
	} else {
		chmod(path, 0666);
	}
	fprintf(stderr, "kyty-lodhw: listening on %s (CNTL3 now 0x%08x, CP_CPF_STATUS 0x%08x)\n", path, Rd(kCntl3),
	        Rd(kCpfStatus));

	for (;;) {
		const int c = accept4(s, NULL, NULL, SOCK_CLOEXEC);
		if (c < 0) {
			continue;
		}
		ReopenCardIfGone();
		pthread_t t;
		if (pthread_create(&t, NULL, Client, (void*)(intptr_t)c) != 0) {
			close(c);
			continue;
		}
		pthread_detach(t);
	}
}

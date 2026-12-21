// MAKO FG frame generation in Kyty's presenter (makoFrameGen.h). The program, mako-fg-host, is the user's; this file
// is Kyty's own client for its socket messages (protocol 3: the layout below is the program's, checked at Hello by its
// version and request size), written from MAKO's integration guide (engine/docs/mako-fg/LINUX.md) and the message
// format it points to. No MAKO source is copied here.
//
// Per real frame, on the presenter's queue:
//   1. the real frame -> shared input A or B (alternating), a compute copy; the submission signals timeline value v;
//   2. Schedule: one request {0.5} (or {} to prime the history) over the context's socket; the program waits for v on
//      the GPU and signals v + 1 when the generated frame is in the shared output;
//   3. a second submission waits for v + 1 and copies the output into a presenter frame, shown at the flip's vblank;
//      the real frame follows at the next one (as FSR 3's 2x, swapchain.cpp TryFrameGen).
// Ownership of the shared images passes through VK_QUEUE_FAMILY_EXTERNAL each time, in GENERAL layout (the program's
// rule). If the program ends or stops answering, the timeline is signalled from here so no presenter submission
// waits for it, and frame generation stays off.
//
// LSFG (Impl::lsfg, makoFrameGen.h) runs the same steps with libkyty-lsfg.so's calls in place of the messages: klsfg_open
// takes the same five descriptors, klsfg_schedule is Schedule {0.5} and klsfg_history Schedule {} (MAKO Renderer's
// backend counts the timeline exactly as the program does: it serves both). The library runs in Kyty's process, so
// there is no socket to watch: a thread waits for each generated frame's value and, after 1 s without it, signals the
// timeline from here and has the next frame re-open the context (a fresh history).
#include "graphics/presentation/window/makoFrameGen.h"
#include "graphics/presentation/makoModel.h"
#include "graphics/native_gpu/nativeUpscaler.h"
#include "graphics/presentation/window/makoRuntime.h"

#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/presentation/window/lsfgHudIn.spv.h"
#include "graphics/presentation/window/lsfgHudOut.spv.h"
#include "graphics/presentation/window/makoCopy.spv.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <condition_variable>
#include <deque>
#include <vector>

#if defined(__linux__)
#include <dlfcn.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ; // NOLINT
#endif

namespace Libs::Graphics::MakoFrameGen {

bool Selected() {
	static const bool selected = [] {
		const char* v = std::getenv("KYTY_FRAMEGEN");
		return v != nullptr && (std::strcmp(v, "mako") == 0 || std::strcmp(v, "mako_dynamic") == 0);
	}();
	return selected;
}

bool DynamicSelected() {
	static const bool dynamic = [] {
		const char* v = std::getenv("KYTY_FRAMEGEN");
		return v != nullptr && std::strcmp(v, "mako_dynamic") == 0;
	}();
	return dynamic;
}

int PaceMode() {
	static const int mode = [] {
		const char* v = std::getenv("KYTY_MAKO_FG_PACE");
		const int   m = v == nullptr || v[0] == '\0' ? 2 : v[0] == '0' ? 0 : v[0] == '1' ? 1 : 2;
		if (Selected()) {
			static const char* const what[] = {"the real frame at the next tick or flip",
			                                   "the real frame half an interval after the generated one is done",
			                                   "the real frame midway between the generated one and the next one's predicted time"};
			std::fprintf(stderr, "[MAKO FG] pacing: KYTY_MAKO_FG_PACE=%d (%s)\n", m, what[m]);
		}
		return m;
	}();
	return mode;
}

bool Paced() {
	return PaceMode() != 0;
}

#if defined(__linux__)

namespace {

// ---- mako-fg-host's messages (host-endian, one layout for 32- and 64-bit clients) ----
constexpr uint32_t kProtocol   = 3;
constexpr int      kHostFd     = 3; // the program finds its control socket here
constexpr size_t   kMaxTimes   = 32;
constexpr int      kSetupSecs  = 120; // starting the program, opening a context (shader compilation)
constexpr int      kReplySecs  = 3;
constexpr int32_t  kEncSdr8    = 0; // VK_FORMAT_R8G8B8A8_UNORM, display-encoded SDR
constexpr int32_t  kEncHdr10Pq = 3; // VK_FORMAT_A2B10G10R10_UNORM_PACK32, BT.2100 PQ
enum Op : uint32_t { OpHello = 1, OpDevices = 2, OpSupports = 3, OpOpen = 4, OpSchedule = 5 };
struct alignas(8) Request {
	uint32_t op = 0, count = 0;
	uint64_t timeout = 0;
	int32_t  device = 0, encoding = 0, period = 0;
	uint32_t half = 0, width = 0, height = 0; // (Schedule: width is the Motion Boost level, 0 here)
	float    flow = 0.0F, times[kMaxTimes] {}, interval = 0.0F;
};
static_assert(sizeof(Request) == 176);
struct Reply {
	int32_t  failed = 0;
	uint32_t first = 0, second = 0;
	char     text[4084] {};
};
constexpr ssize_t kReplyHeader = static_cast<ssize_t>(offsetof(Reply, text));
struct GpuInfo {
	int32_t  index;
	uint32_t vendor, id;
	char     pci[32], name[256];
	uint8_t  driver_uuid[16], device_uuid[16];
};

const char* Env(const char* name) {
	const char* v = std::getenv(name);
	return v != nullptr && v[0] != '\0' ? v : nullptr;
}

int MotionPeriod() {
	static const int period = [] {
		const char* v = Env("KYTY_MAKO_FG_MODE");
		if (v == nullptr) return 2;
		if (std::strcmp(v, "quality") == 0) return 1;
		if (std::strcmp(v, "performance") == 0) return 3;
		if (std::strcmp(v, "extra-performance") == 0) return 4;
		return 2; // balanced
	}();
	return period;
}

// Motion-analysis resolution: KYTY_MAKO_FG_FLOW %, else MAKO's default (80 %, scaled down above 1440 lines).
float FlowScale(uint32_t height) {
	static const int percent = [] {
		const char* v = Env("KYTY_MAKO_FG_FLOW");
		const int   p = v != nullptr ? std::atoi(v) : 0;
		return p >= 25 && p <= 100 ? p : 0;
	}();
	if (percent != 0) return static_cast<float>(percent) / 100.0F;
	float f = 0.8F;
	if (height > 1440) f = 0.8F * 1440.0F / static_cast<float>(height);
	return std::max(0.25F, f);
}

void ReplyTimeout(int socket, int seconds) {
	const timeval limit {seconds, 0};
	(void)setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
}

bool Receive(int socket, Reply* reply) {
	ssize_t r = 0;
	do {
		r = recv(socket, reply, sizeof(*reply), 0);
	} while (r < 0 && errno == EINTR);
	return r >= kReplyHeader;
}

// One request, one reply. False: no usable answer (`why` says), or the program refused (its text in `why`).
bool Call(int socket, const Request& request, Reply* reply, std::string* why) {
	if (send(socket, &request, sizeof(request), MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof(request)) || !Receive(socket, reply)) {
		*why = "mako-fg-host stopped responding";
		return false;
	}
	if (reply->failed != 0) {
		reply->text[sizeof(reply->text) - 1] = '\0';
		*why = reply->text;
		return false;
	}
	return true;
}

#define KYTY_MAKO_VK_FUNCS(X)                                                                                                  \
	X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindImageMemory) \
	X(vkGetMemoryFdKHR) X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateSemaphore) X(vkDestroySemaphore)                   \
	X(vkGetSemaphoreFdKHR) X(vkSignalSemaphore) X(vkGetSemaphoreCounterValue) X(vkWaitSemaphores) X(vkCreateSampler) X(vkDestroySampler)           \
	X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout)            \
	X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) X(vkCreateComputePipelines) X(vkDestroyPipeline)                     \
	X(vkCmdPipelineBarrier) X(vkCmdBindPipeline) X(vkCmdPushDescriptorSetKHR) X(vkCmdPushConstants) X(vkCmdDispatch)

struct Fns {
#define KYTY_MAKO_VK_MEMBER(n) PFN_##n n = nullptr;
	KYTY_MAKO_VK_FUNCS(KYTY_MAKO_VK_MEMBER)
#undef KYTY_MAKO_VK_MEMBER
	const char* missing = nullptr;

	bool Load(VkDevice device) {
		auto gdpa = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
		if (gdpa == nullptr) {
			missing = "vkGetDeviceProcAddr";
			return false;
		}
#define KYTY_MAKO_VK_LOAD(n)                                                                                                   \
	n = reinterpret_cast<PFN_##n>(gdpa(device, #n));                                                                           \
	if (n == nullptr) {                                                                                                        \
		missing = #n;                                                                                                          \
		return false;                                                                                                          \
	}
		KYTY_MAKO_VK_FUNCS(KYTY_MAKO_VK_LOAD)
#undef KYTY_MAKO_VK_LOAD
		return true;
	}
};

struct PushConstants {
	int32_t width, height, mode;
};

// ---- LSFG: libkyty-lsfg.so (tools/kyty-lsfg/kyty_lsfg.cpp), interface version 2 ----
constexpr int kLsfgAbi = 2;
struct LsfgApi {
	void* (*create)(const char*, int, char*, int)                                                        = nullptr;
	int (*packed_hdr10)(void*)                                                                           = nullptr;
	int (*open)(void*, int, int, int, int, uint32_t, uint32_t, int, float, int, int, float*, char*, int) = nullptr;
	int (*schedule)(void*, int64_t, char*, int)                                                          = nullptr;
	int (*history)(void*, int64_t, char*, int)                                                           = nullptr;
	int (*profile)(void*, double*, double*)                                                              = nullptr;
	int (*lost)(void*)                                                                                   = nullptr;
	void (*close)(void*)                                                                                 = nullptr;
	void (*destroy)(void*)                                                                               = nullptr;
	std::string why; // empty: loaded
	std::string path;
};

std::string Home() {
	const char* h = std::getenv("HOME");
	return h != nullptr ? h : "";
}

// Where the library may be: KYTY_LSFG_LIB, next to the emulator, ~/.local/lib/kyty-lsfg/.
std::vector<std::string> LsfgLibPaths() {
	std::vector<std::string> paths;
	if (const char* e = Env("KYTY_LSFG_LIB")) paths.emplace_back(e);
	std::array<char, 4096> exe {};
	if (const ssize_t n = readlink("/proc/self/exe", exe.data(), exe.size() - 1); n > 0) {
		std::string dir(exe.data(), static_cast<size_t>(n));
		paths.push_back(dir.substr(0, dir.rfind('/')) + "/libkyty-lsfg.so");
	}
	paths.push_back(Home() + "/.local/lib/kyty-lsfg/libkyty-lsfg.so");
	return paths;
}

// The user's Lossless.dll: KYTY_FRAMEGEN_LSFG_DLL, else Steam's Lossless Scaling, else ~/Lossless.dll ("" if none).
std::string LsfgDll() {
	if (const char* e = Env("KYTY_FRAMEGEN_LSFG_DLL")) return access(e, R_OK) == 0 ? e : "";
	for (const auto& p: {Home() + "/.local/share/Steam/steamapps/common/Lossless Scaling/Lossless.dll", Home() + "/Lossless.dll"}) {
		if (access(p.c_str(), R_OK) == 0) return p;
	}
	return "";
}

const LsfgApi& LsfgLoad() {
	static const LsfgApi api = [] {
		LsfgApi a {};
		void*   h = nullptr;
		for (const auto& p: LsfgLibPaths()) {
			h = dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL);
			if (h != nullptr) {
				a.path = p;
				break;
			}
		}
		if (h == nullptr) {
			const char* e = dlerror();
			a.why         = std::string("libkyty-lsfg.so not found (") + (e != nullptr ? e : "no such file") + ")";
			return a;
		}
		auto sym = [&](auto& f, const char* name) {
			f = reinterpret_cast<std::remove_reference_t<decltype(f)>>(dlsym(h, name));
			return f != nullptr;
		};
		int (*abi)() = nullptr;
		if (!sym(abi, "klsfg_abi_version") || abi() != kLsfgAbi) {
			a.why = a.path + " has another interface version (rebuild it from this Kyty's tools/kyty-lsfg)";
			return a;
		}
		if (!(sym(a.create, "klsfg_create") && sym(a.packed_hdr10, "klsfg_packed_hdr10") && sym(a.open, "klsfg_open") &&
		      sym(a.schedule, "klsfg_schedule") && sym(a.history, "klsfg_history") && sym(a.profile, "klsfg_profile") &&
		      sym(a.lost, "klsfg_lost") && sym(a.close, "klsfg_close") && sym(a.destroy, "klsfg_destroy"))) {
			a.why = a.path + " lacks an entry point";
		}
		return a;
	}();
	return api;
}

// A setting: set live (the debug control socket's "framegen lsfg key=value") or from the environment.
float LsfgOpt(const char* name, float def, float lo, float hi) {
	const std::string o = NativeUpscaler::FgOption(name);
	if (o.empty()) return def;
	const float v = static_cast<float>(std::atof(o.c_str()));
	return v >= lo && v <= hi ? v : def;
}

struct HudInPc {
	int32_t  width, height;
	uint32_t hl_offset, hl_pitch, packed10;
	int32_t  mode;
	float    threshold;
	uint32_t debug;
};

} // namespace

const char* LsfgMissing() {
	static const char* const missing = [] {
		bool lib = false;
		for (const auto& p: LsfgLibPaths()) lib = lib || access(p.c_str(), R_OK) == 0;
		return !lib ? "missing:lsfg_library" : LsfgDll().empty() ? "missing:lsfg_dll" : "";
	}();
	return missing;
}

struct Generator::Impl {
	Impl(GraphicContext& graphics, CommandScheduler& scheduler)
	    : g(graphics), sched(scheduler), dev(static_cast<VkDevice>(graphics.device)) {}
	~Impl() { Shutdown(); }

	GraphicContext&   g;
	CommandScheduler& sched;
	VkDevice          dev;
	Fns               fn {};
	bool              lsfg = false; // Backend::Lsfg: libkyty-lsfg.so in place of the program

	const char* Tag() const { return lsfg ? "[LSFG]" : "[MAKO FG]"; }

	bool              started = false;
	bool              failed  = false;
	std::atomic<bool> lost {false};

	// The program and its watcher
	int         control = -1;
	int         stop_fd = -1;
	std::thread watcher;
	int32_t     device = -1;
	std::string label;

	// The copy pass
	VkSampler             sampler    = VK_NULL_HANDLE;
	VkShaderModule        module     = VK_NULL_HANDLE;
	VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
	VkPipelineLayout      layout     = VK_NULL_HANDLE;
	VkPipeline            pipeline   = VK_NULL_HANDLE;

	// One context: inputs 0 and 1, output 2, the timeline (bounded: replaced only when the size or encoding changes,
	// freed with the Generator, which the presenter drops when frame generation goes off)
	struct Shared {
		VkImage        image  = VK_NULL_HANDLE;
		VkDeviceMemory memory = VK_NULL_HANDLE;
		VkImageView    view   = VK_NULL_HANDLE;
	};
	int                   ctx = -1;
	std::array<Shared, 3> img {};
	VkSemaphore           timeline = VK_NULL_HANDLE;
	std::mutex            timeline_mutex; // the watcher may signal it
	std::atomic<uint64_t> wait_max {0};   // the highest value a presenter submission waits for
	vk::Extent2D          extent {};
	int32_t               encoding = -1;
	bool                  linear   = false;
	uint64_t              value    = 1; // the timeline value the next input signals
	uint64_t              inputs   = 0; // inputs written in this context (A for even, B for odd)
	bool                  prime    = true;
	uint64_t              pending_wait = 0;
	uint64_t              last_tick    = 0;
	std::chrono::steady_clock::time_point last_real {};
	float                 interval = 0.0F;
	uint64_t              generated = 0, primed = 0;

	// KYTY_MAKO_FG_LATENCY=1 (diagnostic, read once, off by default): a thread waits on the shared timeline for each
	// generated frame and every 600 frames prints, in ms: `input` from Kyty's submission of the real frame's copy to its
	// completion (how long that copy queues on the GPU), `mako` from there to the program's output (its work, queueing
	// included), and `total`. Bounded: at most 64 frames waiting; older ones are dropped.
	struct Pending {
		uint64_t in_value, out_value;
		double   t0;
	};
	double                  input_t = 0; // when the current input's copy was submitted (steady s)
	std::mutex              lat_mutex;
	std::condition_variable lat_cv;
	std::deque<Pending>     lat_queue;
	bool                    lat_stop = false;
	std::thread             lat_thread;

	static double Now() {
		return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}
	static bool LatencyLog() {
		static const bool on = [] {
			const char* v = Env("KYTY_MAKO_FG_LATENCY");
			return v != nullptr && v[0] == '1';
		}();
		return on;
	}
	// Waits (in 20 ms steps, so CloseContext and Lose are not held up) until the timeline reaches `v`. False: the
	// timeline went away or the program was lost.
	bool WaitValue(uint64_t v) {
		for (;;) {
			{
				std::lock_guard tl(timeline_mutex);
				if (timeline == VK_NULL_HANDLE || lost.load()) return false;
				VkSemaphoreWaitInfo wi {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
				wi.semaphoreCount = 1;
				wi.pSemaphores    = &timeline;
				wi.pValues        = &v;
				const VkResult r  = fn.vkWaitSemaphores(dev, &wi, 20'000'000);
				if (r == VK_SUCCESS) return true;
				if (r != VK_TIMEOUT) return false;
			}
			std::lock_guard lock(lat_mutex);
			if (lat_stop) return false;
		}
	}
	void LatencyThread() {
		std::vector<float> in_ms, mako_ms, total_ms;
		auto q = [](std::vector<float>& v, double p) {
			std::sort(v.begin(), v.end());
			return v.empty() ? 0.0 : static_cast<double>(v[std::min(v.size() - 1, static_cast<size_t>(p * v.size()))]);
		};
		for (;;) {
			Pending e {};
			{
				std::unique_lock lock(lat_mutex);
				lat_cv.wait(lock, [&] { return lat_stop || !lat_queue.empty(); });
				if (lat_stop) return;
				e = lat_queue.front();
				lat_queue.pop_front();
			}
			if (!WaitValue(e.in_value)) continue;
			const double t_in = Now();
			if (!WaitValue(e.out_value)) continue;
			const double t_out = Now();
			in_ms.push_back(static_cast<float>((t_in - e.t0) * 1000.0));
			mako_ms.push_back(static_cast<float>((t_out - t_in) * 1000.0));
			total_ms.push_back(static_cast<float>((t_out - e.t0) * 1000.0));
			if (total_ms.size() == 600) {
				std::fprintf(stderr,
				             "[MAKO FG] latency, last 600 frames, ms p10/p50/p90/max: input %.1f/%.1f/%.1f/%.1f, mako %.1f/%.1f/%.1f/%.1f, "
				             "total %.1f/%.1f/%.1f/%.1f\n",
				             q(in_ms, .1), q(in_ms, .5), q(in_ms, .9), q(in_ms, 1), q(mako_ms, .1), q(mako_ms, .5), q(mako_ms, .9),
				             q(mako_ms, 1), q(total_ms, .1), q(total_ms, .5), q(total_ms, .9), q(total_ms, 1));
				in_ms.clear();
				mako_ms.clear();
				total_ms.clear();
			}
		}
	}
	void LatencyStop() {
		{
			std::lock_guard lock(lat_mutex);
			lat_stop = true;
		}
		lat_cv.notify_all();
		if (lat_thread.joinable()) lat_thread.join();
	}

	void Off(const std::string& why) {
		if (!failed) std::fprintf(stderr, "%s off: %s\n", Tag(), why.c_str());
		failed = true;
	}

	// The program is gone or hung: no presenter submission may wait for it any longer.
	void Lose(const char* why) {
		bool expected = false;
		if (!lost.compare_exchange_strong(expected, true)) return;
		std::fprintf(stderr, "%s off: %s\n", Tag(), why);
		std::lock_guard lock(timeline_mutex);
		ReleaseWaits();
	}

	void ReleaseWaits() { // timeline_mutex held
		const uint64_t w = wait_max.load();
		if (timeline == VK_NULL_HANDLE || w == 0) return;
		uint64_t now = 0;
		if (fn.vkGetSemaphoreCounterValue(dev, timeline, &now) == VK_SUCCESS && now < w) {
			VkSemaphoreSignalInfo si {VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
			si.semaphore = timeline;
			si.value     = w;
			(void)fn.vkSignalSemaphore(dev, &si);
		}
	}

	[[nodiscard]] bool Broken() const { return failed || lost.load(); }

	bool Start() {
		started = true;
		if (lsfg) return LsfgStart();
		// KYTY_MAKO_FG_HOST, else the program the Decky plugin's Setup tab downloaded (makoModel.h).
		const std::string host_path = MakoModel::HostPath();
		if (host_path.empty()) {
			Off("no mako-fg-host: KYTY_MAKO_FG_HOST is not set and MAKO FG's program is not downloaded (choosing Original MAKO FG program on the MAKO FG variant row offers the download; or the Decky plugin's Setup tab)");
			return false;
		}
		const char* host = host_path.c_str();
		if (!g.external_semaphore_fd_enabled) {
			Off("the device has no VK_KHR_external_semaphore_fd");
			return false;
		}
		if (!fn.Load(dev)) {
			Off(std::string("missing Vulkan function ") + fn.missing);
			return false;
		}
		if (!CreatePass()) {
			Off("the copy pass could not be created");
			return false;
		}
		if (!Spawn(host)) return false;
		std::fprintf(stderr, "MAKO FG: program %s (%s), %s, GPU %d, motion period %d\n", host,
		             Env("KYTY_MAKO_FG_HOST") != nullptr ? "KYTY_MAKO_FG_HOST" : "the downloaded one", label.c_str(), device,
		             MotionPeriod());
		return true;
	}

	bool Spawn(const char* host) {
		std::array<int, 2> sv {-1, -1};
		if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv.data()) != 0) {
			Off("socketpair failed");
			return false;
		}
		// The program's environment: Kyty's, without preloads or a frame-generation layer of its own.
		std::vector<std::string> vars {"DISABLE_MAKO=1", "DISABLE_VK_LAYER_VALVE_steam_overlay_1=1",
		                               "DISABLE_VK_LAYER_VALVE_steam_fossilize_1=1"};
		for (char** e = environ; e != nullptr && *e != nullptr; e++) {
			const std::string v(*e);
			if (v.rfind("LD_PRELOAD=", 0) == 0 || v.rfind("ENABLE_MAKO=", 0) == 0 || v.rfind("DISABLE_MAKO=", 0) == 0) continue;
			vars.push_back(v);
		}
		std::vector<char*> envp;
		for (auto& v: vars) envp.push_back(v.data());
		envp.push_back(nullptr);
		std::string              program(host);
		std::string              package = MakoModel::HostPackage(); // (KYTY_MAKO_FG_PACKAGE, or the downloaded program's)
		std::vector<char*>       argv {program.data()};
		if (!package.empty()) argv.push_back(package.data());
		argv.push_back(nullptr);
		posix_spawn_file_actions_t actions;
		posix_spawnattr_t          attributes;
		sigset_t                   none;
		sigset_t                   all;
		sigemptyset(&none);
		sigfillset(&all);
		posix_spawn_file_actions_init(&actions);
		posix_spawn_file_actions_adddup2(&actions, sv[1], kHostFd);
		posix_spawnattr_init(&attributes);
		posix_spawnattr_setsigmask(&attributes, &none);
		posix_spawnattr_setsigdefault(&attributes, &all);
		posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
		pid_t      pid    = 0;
		const int  result = posix_spawn(&pid, program.c_str(), &actions, &attributes, argv.data(), envp.data());
		posix_spawn_file_actions_destroy(&actions);
		posix_spawnattr_destroy(&attributes);
		close(sv[1]);
		if (result != 0) {
			close(sv[0]);
			Off(std::string("cannot start ") + host + ": " + std::strerror(result));
			return false;
		}
		while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
		} // (the first process exits at once; the program goes on in the background)
		control = sv[0];
		ReplyTimeout(control, kSetupSecs);
		std::string why;
		Reply       reply;
		Request     hello {};
		hello.op = OpHello;
		if (!Call(control, hello, &reply, &why)) {
			Off("hello: " + why);
			return false;
		}
		if (reply.first != kProtocol || reply.second != sizeof(Request)) {
			char text[160];
			std::snprintf(text, sizeof(text), "mako-fg-host speaks protocol %u with %u-byte requests, Kyty %u with %zu", reply.first,
			              reply.second, kProtocol, sizeof(Request));
			Off(text);
			return false;
		}
		reply.text[sizeof(reply.text) - 1] = '\0';
		label                              = reply.text;
		// The GPU: the one Kyty renders on (device UUID), on the same driver build (driver UUID).
		VkPhysicalDeviceIDProperties ids {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
		VkPhysicalDeviceProperties2  p2 {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
		p2.pNext = &ids;
		VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceProperties2(static_cast<VkPhysicalDevice>(g.physical_device), &p2);
		Request devices {};
		devices.op = OpDevices;
		if (!Call(control, devices, &reply, &why)) {
			Off("devices: " + why);
			return false;
		}
		const size_t                count = std::min<size_t>(reply.first, sizeof(reply.text) / sizeof(GpuInfo));
		std::vector<GpuInfo>        gpus(count);
		std::memcpy(gpus.data(), reply.text, count * sizeof(GpuInfo));
		for (const auto& gpu: gpus) {
			if (std::memcmp(gpu.device_uuid, ids.deviceUUID, VK_UUID_SIZE) != 0) continue;
			if (std::memcmp(gpu.driver_uuid, ids.driverUUID, VK_UUID_SIZE) != 0) {
				Off("mako-fg-host loaded another Vulkan driver than Kyty's (check VK_DRIVER_FILES)");
				return false;
			}
			device = gpu.index;
		}
		if (device < 0) {
			Off("mako-fg-host does not list Kyty's GPU");
			return false;
		}
		ReplyTimeout(control, kReplySecs);
		stop_fd = eventfd(0, EFD_CLOEXEC);
		watcher = std::thread([this] {
			sigset_t all_signals;
			sigfillset(&all_signals);
			pthread_sigmask(SIG_BLOCK, &all_signals, nullptr);
			std::array<pollfd, 2> p {pollfd {control, POLLRDHUP, 0}, pollfd {stop_fd, POLLIN, 0}};
			while (poll(p.data(), p.size(), -1) < 0 && errno == EINTR) {
			}
			if ((p[1].revents & POLLIN) != 0) return;
			Lose("mako-fg-host ended");
		});
		return true;
	}

	bool CreatePass() {
		VkSamplerCreateInfo si {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
		si.magFilter    = VK_FILTER_NEAREST;
		si.minFilter    = VK_FILTER_NEAREST;
		si.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
		if (fn.vkCreateSampler(dev, &si, nullptr, &sampler) != VK_SUCCESS) return false;
		VkShaderModuleCreateInfo mi {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
		mi.codeSize = sizeof(kMakoCopySpv);
		mi.pCode    = kMakoCopySpv;
		if (fn.vkCreateShaderModule(dev, &mi, nullptr, &module) != VK_SUCCESS) return false;
		std::array<VkDescriptorSetLayoutBinding, 2> b {};
		b[0].binding         = 0;
		b[0].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		b[0].descriptorCount = 1;
		b[0].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
		b[1].binding         = 1;
		b[1].descriptorType  = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		b[1].descriptorCount = 1;
		b[1].stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
		VkDescriptorSetLayoutCreateInfo li {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
		li.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
		li.bindingCount = static_cast<uint32_t>(b.size());
		li.pBindings    = b.data();
		if (fn.vkCreateDescriptorSetLayout(dev, &li, nullptr, &set_layout) != VK_SUCCESS) return false;
		VkPushConstantRange pr {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PushConstants)};
		VkPipelineLayoutCreateInfo pli {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
		pli.setLayoutCount         = 1;
		pli.pSetLayouts            = &set_layout;
		pli.pushConstantRangeCount = 1;
		pli.pPushConstantRanges    = &pr;
		if (fn.vkCreatePipelineLayout(dev, &pli, nullptr, &layout) != VK_SUCCESS) return false;
		VkComputePipelineCreateInfo ci {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
		ci.stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		ci.stage.stage  = VK_SHADER_STAGE_COMPUTE_BIT;
		ci.stage.module = module;
		ci.stage.pName  = "main";
		ci.layout       = layout;
		return fn.vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline) == VK_SUCCESS;
	}

	int32_t MemoryType(uint32_t bits) const {
		const auto& m = g.physical_device_memory_properties;
		for (uint32_t i = 0; i < m.memoryTypeCount; i++) {
			if ((bits & (1u << i)) != 0 && (m.memoryTypes[i].propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal)) {
				return static_cast<int32_t>(i);
			}
		}
		return -1;
	}

	// An image the program imports: exactly STORAGE | SAMPLED, optimal, exclusive, dedicated memory, opaque fd. (`fd`
	// null: Kyty's own image, not exported: LSFG's UI layer.)
	bool CreateShared(Shared* s, VkFormat format, int* fd) {
		VkExternalMemoryImageCreateInfo ext {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
		ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
		VkImageCreateInfo ci {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
		ci.pNext         = fd != nullptr ? &ext : nullptr;
		ci.imageType     = VK_IMAGE_TYPE_2D;
		ci.format        = format;
		ci.extent        = {extent.width, extent.height, 1};
		ci.mipLevels     = 1;
		ci.arrayLayers   = 1;
		ci.samples       = VK_SAMPLE_COUNT_1_BIT;
		ci.tiling        = VK_IMAGE_TILING_OPTIMAL;
		ci.usage         = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
		ci.sharingMode   = VK_SHARING_MODE_EXCLUSIVE;
		ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		if (fn.vkCreateImage(dev, &ci, nullptr, &s->image) != VK_SUCCESS) return false;
		VkMemoryRequirements req {};
		fn.vkGetImageMemoryRequirements(dev, s->image, &req);
		const int32_t type = MemoryType(req.memoryTypeBits);
		if (type < 0) return false;
		VkMemoryDedicatedAllocateInfo dedicated {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
		dedicated.image = s->image;
		VkExportMemoryAllocateInfo exp {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
		exp.pNext       = &dedicated;
		exp.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
		VkMemoryAllocateInfo ai {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
		ai.pNext           = fd != nullptr ? static_cast<const void*>(&exp) : static_cast<const void*>(&dedicated);
		ai.allocationSize  = req.size;
		ai.memoryTypeIndex = static_cast<uint32_t>(type);
		if (fn.vkAllocateMemory(dev, &ai, nullptr, &s->memory) != VK_SUCCESS) return false;
		if (fn.vkBindImageMemory(dev, s->image, s->memory, 0) != VK_SUCCESS) return false;
		VkImageViewCreateInfo vi {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
		vi.image            = s->image;
		vi.viewType         = VK_IMAGE_VIEW_TYPE_2D;
		vi.format           = format;
		vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		if (fn.vkCreateImageView(dev, &vi, nullptr, &s->view) != VK_SUCCESS) return false;
		if (fd == nullptr) return true;
		VkMemoryGetFdInfoKHR gi {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
		gi.memory     = s->memory;
		gi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
		return fn.vkGetMemoryFdKHR(dev, &gi, fd) == VK_SUCCESS && *fd >= 0;
	}

	bool OpenContext(vk::Extent2D size, int32_t enc) {
		extent   = size;
		encoding = enc;
		// (LSFG: HDR10 as half floats holding the PQ code values when its device cannot store A2B10G10R10.)
		const VkFormat format = enc != kEncHdr10Pq                ? VK_FORMAT_R8G8B8A8_UNORM
		                        : lsfg && !lsfg_packed            ? VK_FORMAT_R16G16B16A16_SFLOAT
		                                                          : VK_FORMAT_A2B10G10R10_UNORM_PACK32;
		std::array<int, 5> fds {-1, -1, -1, -1, -1}; // context socket, input A, input B, timeline, output
		auto               close_all = [&] {
            for (int& fd: fds) {
                if (fd >= 0) close(fd);
                fd = -1;
            }
		};
		for (int i = 0; i < 3; i++) {
			if (!CreateShared(&img[i], format, &fds[i == 2 ? 4 : 1 + i])) {
				close_all();
				Off("the shared images could not be created");
				return false;
			}
		}
		VkExportSemaphoreCreateInfo es {VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO};
		es.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
		VkSemaphoreTypeCreateInfo st {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
		st.pNext         = &es;
		st.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
		st.initialValue  = 0;
		VkSemaphoreCreateInfo sc {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
		sc.pNext = &st;
		VkSemaphoreGetFdInfoKHR sg {VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR};
		sg.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
		{
			std::lock_guard lock(timeline_mutex);
			if (fn.vkCreateSemaphore(dev, &sc, nullptr, &timeline) != VK_SUCCESS) timeline = VK_NULL_HANDLE;
		}
		sg.semaphore = timeline;
		if (timeline == VK_NULL_HANDLE || fn.vkGetSemaphoreFdKHR(dev, &sg, &fds[3]) != VK_SUCCESS || fds[3] < 0) {
			close_all();
			Off("the shared timeline could not be created");
			return false;
		}
		if (lsfg) return LsfgOpen(fds, format);
		std::array<int, 2> sv {-1, -1};
		if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv.data()) != 0) {
			close_all();
			Off("socketpair failed");
			return false;
		}
		fds[0] = sv[1];
		Request open {};
		open.op       = OpOpen;
		open.count    = 1; // one output: 2x
		open.device   = device;
		open.encoding = enc;
		open.period   = MotionPeriod();
		open.half     = 1; // FP16 storage, as MAKO's own default
		open.width    = extent.width;
		open.height   = extent.height;
		open.flow     = FlowScale(extent.height);
		alignas(cmsghdr) std::array<char, CMSG_SPACE(sizeof(int) * 5)> space {};
		iovec  part {&open, sizeof(open)};
		msghdr message {};
		message.msg_iov        = &part;
		message.msg_iovlen     = 1;
		message.msg_control    = space.data();
		message.msg_controllen = CMSG_SPACE(sizeof(int) * fds.size());
		auto* item             = CMSG_FIRSTHDR(&message);
		item->cmsg_level       = SOL_SOCKET;
		item->cmsg_type        = SCM_RIGHTS;
		item->cmsg_len         = CMSG_LEN(sizeof(int) * fds.size());
		std::memcpy(CMSG_DATA(item), fds.data(), sizeof(int) * fds.size());
		const bool sent = sendmsg(control, &message, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof(open));
		close_all(); // (the program has its own copies now)
		ctx = sv[0];
		if (!sent) {
			Lose("mako-fg-host stopped responding (open)");
			return false;
		}
		ReplyTimeout(ctx, kSetupSecs);
		Reply reply;
		if (!Receive(ctx, &reply)) {
			Lose("mako-fg-host stopped responding (open)");
			return false;
		}
		if (reply.failed != 0) {
			reply.text[sizeof(reply.text) - 1] = '\0';
			Off(std::string("open: ") + reply.text);
			return false;
		}
		ReplyTimeout(ctx, kReplySecs);
		std::fprintf(stderr, "[MAKO FG] context %ux%u %s, motion period %d, flow %.3f, analysis %ux%u, %.0f MB shared\n",
		             extent.width, extent.height, enc == kEncHdr10Pq ? "HDR10 PQ" : "SDR 8-bit", open.period,
		             static_cast<double>(open.flow), reply.first, reply.second,
		             3.0 * extent.width * extent.height * 4.0 / (1024.0 * 1024.0));
		value  = 1;
		inputs = 0;
		prime  = true;
		return true;
	}

	void CloseContext() {
		{
			std::lock_guard lock(lat_mutex);
			lat_queue.clear();
		}
		if (lsfg) LsfgClose();
		if (ctx >= 0) {
			if (!lost.load()) {
				// The program closes its end once the context's GPU work has finished.
				shutdown(ctx, SHUT_WR);
				char    c = 0;
				ssize_t r = 0;
				do {
					r = recv(ctx, &c, 1, 0);
				} while (r < 0 && errno == EINTR);
				if (r < 0) Lose("mako-fg-host did not close its context");
			}
			close(ctx);
			ctx = -1;
		}
		if (last_tick != 0) {
			sched.Wait(last_tick);
			last_tick = 0;
		}
		std::lock_guard lock(timeline_mutex);
		for (auto& s: img) {
			if (s.view != VK_NULL_HANDLE) fn.vkDestroyImageView(dev, s.view, nullptr);
			if (s.image != VK_NULL_HANDLE) fn.vkDestroyImage(dev, s.image, nullptr);
			if (s.memory != VK_NULL_HANDLE) fn.vkFreeMemory(dev, s.memory, nullptr);
			s = {};
		}
		if (timeline != VK_NULL_HANDLE) fn.vkDestroySemaphore(dev, timeline, nullptr);
		timeline = VK_NULL_HANDLE;
		wait_max = 0;
		extent   = {};
		encoding = -1;
		hud_ready = false;
	}

	void Shutdown() {
		LatencyStop();
		if (fn.vkDestroyImage != nullptr) CloseContext();
		if (lsfg) LsfgShutdown();
		if (watcher.joinable()) {
			const uint64_t one = 1;
			(void)write(stop_fd, &one, sizeof(one));
			watcher.join();
		}
		if (stop_fd >= 0) close(stop_fd);
		if (control >= 0) close(control); // (the program ends when its control socket closes)
		stop_fd = control = -1;
		if (fn.vkDestroyPipeline != nullptr) {
			if (pipeline != VK_NULL_HANDLE) fn.vkDestroyPipeline(dev, pipeline, nullptr);
			if (layout != VK_NULL_HANDLE) fn.vkDestroyPipelineLayout(dev, layout, nullptr);
			if (set_layout != VK_NULL_HANDLE) fn.vkDestroyDescriptorSetLayout(dev, set_layout, nullptr);
			if (module != VK_NULL_HANDLE) fn.vkDestroyShaderModule(dev, module, nullptr);
			if (sampler != VK_NULL_HANDLE) fn.vkDestroySampler(dev, sampler, nullptr);
		}
		std::fprintf(stderr, "%s stopped: %llu frames generated, %llu histories primed\n", Tag(),
		             static_cast<unsigned long long>(generated), static_cast<unsigned long long>(primed));
	}

	void Ownership(VkCommandBuffer cmd, VkImage image, bool acquire, VkAccessFlags access) const {
		VkImageMemoryBarrier b {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
		b.srcAccessMask       = acquire ? 0 : access;
		b.dstAccessMask       = acquire ? access : 0;
		b.oldLayout           = VK_IMAGE_LAYOUT_GENERAL;
		b.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
		b.srcQueueFamilyIndex = acquire ? VK_QUEUE_FAMILY_EXTERNAL : g.queue_family;
		b.dstQueueFamilyIndex = acquire ? g.queue_family : VK_QUEUE_FAMILY_EXTERNAL;
		b.image               = image;
		b.subresourceRange    = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		if (acquire) {
			// (Also orders this copy after everything submitted before it: the program's last batch was waited for.)
			VkMemoryBarrier m {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
			m.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
			m.dstAccessMask = access;
			fn.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &m, 0,
			                        nullptr, 1, &b);
		} else {
			fn.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0,
			                        nullptr, 1, &b);
		}
	}

	void Copy(VkCommandBuffer cmd, VkImageView src, VkImageLayout src_layout, VkImageView dst, int mode) const {
		VkDescriptorImageInfo s {sampler, src, src_layout};
		VkDescriptorImageInfo d {VK_NULL_HANDLE, dst, VK_IMAGE_LAYOUT_GENERAL};
		std::array<VkWriteDescriptorSet, 2> w {};
		for (uint32_t i = 0; i < 2; i++) {
			w[i].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			w[i].dstBinding      = i;
			w[i].descriptorCount = 1;
			w[i].descriptorType  = i == 0 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
			w[i].pImageInfo      = i == 0 ? &s : &d;
		}
		fn.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
		fn.vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 2, w.data());
		const PushConstants pc {static_cast<int32_t>(extent.width), static_cast<int32_t>(extent.height), mode};
		fn.vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
		fn.vkCmdDispatch(cmd, (extent.width + 7) / 8, (extent.height + 7) / 8, 1);
	}

	bool RecordInput(VkCommandBuffer cmd, const FrameRef& real, SubmitInfo* submit) {
		if (!started && !Start()) return false;
		if (Broken()) return false;
		if (lsfg) LsfgBeforeInput();
		const int32_t enc = real.hdr ? kEncHdr10Pq : kEncSdr8;
		if (!(lsfg ? lsfg_ctx : ctx >= 0) || real.extent != extent || enc != encoding) {
			CloseContext();
			if (Broken() || !OpenContext(real.extent, enc)) return false;
		}
		linear = real.linear && !real.hdr;
		// The time since the last real frame; a long gap (a pause, a load) starts a new history.
		const auto now = std::chrono::steady_clock::now();
		const auto gap = std::chrono::duration<float>(now - last_real).count();
		last_real      = now;
		if (gap <= 0.0F || gap > 0.25F) {
			prime    = true;
			interval = 0.0F;
		} else {
			interval = gap;
		}
		const Shared& in = img[inputs & 1u];
		// LSFG with the title's HUD-less frame: that frame is the input, and the UI layer is kept for the output.
		NativeUpscaler::FgFrame f {};
		hud_ready = lsfg && TakeHudless(real, &f);
		Ownership(cmd, in.image, true, VK_ACCESS_SHADER_WRITE_BIT);
		if (hud_ready) {
			HudInput(cmd, real, f, in.view);
		} else {
			Copy(cmd, static_cast<VkImageView>(real.view), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, in.view, linear ? 1 : 0);
		}
		Ownership(cmd, in.image, false, VK_ACCESS_SHADER_WRITE_BIT);
		submit->AddSignal(static_cast<vk::Semaphore>(timeline), value);
		input_t = Now();
		return true;
	}

	bool Schedule() {
		if (Broken()) return false;
		if (lsfg) return LsfgSchedule();
		Request r {};
		r.op       = OpSchedule;
		r.interval = interval;
		if (!prime) {
			r.count    = 1;
			r.times[0] = 0.5F;
		}
		Reply       reply;
		std::string why;
		if (!Call(ctx, r, &reply, &why)) {
			// No answer: the program may be hung; nothing of Kyty's waits for this batch yet.
			Lose(("schedule: " + why).c_str());
			return false;
		}
		inputs++;
		if (prime) {
			prime = false;
			value += 1;
			primed++;
			return false;
		}
		pending_wait = value + 1;
		if (LatencyLog()) {
			if (!lat_thread.joinable()) lat_thread = std::thread([this] { LatencyThread(); });
			{
				std::lock_guard lock(lat_mutex);
				if (lat_queue.size() >= 64) lat_queue.pop_front();
				lat_queue.push_back({value, value + 1, input_t});
			}
			lat_cv.notify_one();
		}
		value += 2;
		wait_max = pending_wait;
		Generated();
		return true;
	}

	void Generated() {
		generated++;
		if (generated <= 3 || generated % 3600 == 0) {
			std::fprintf(stderr, "%s %llu frames generated (interval %.1f ms)\n", Tag(), static_cast<unsigned long long>(generated),
			             static_cast<double>(interval) * 1000.0);
		}
	}

	void LatencyNote() { // (KYTY_MAKO_FG_LATENCY: the input's value and the output's, before `value` moves on)
		if (!LatencyLog()) return;
		if (!lat_thread.joinable()) lat_thread = std::thread([this] { LatencyThread(); });
		{
			std::lock_guard lock(lat_mutex);
			if (lat_queue.size() >= 64) lat_queue.pop_front();
			lat_queue.push_back({value, value + 1, input_t});
		}
		lat_cv.notify_one();
	}

	void RecordOutput(VkCommandBuffer cmd, const FrameRef& output, SubmitInfo* submit) {
		const Shared& out = img[2];
		Ownership(cmd, out.image, true, VK_ACCESS_SHADER_READ_BIT);
		if (hud_ready) {
			HudOutput(cmd, out.view, static_cast<VkImageView>(output.view), linear ? 2 : 0);
		} else {
			Copy(cmd, out.view, VK_IMAGE_LAYOUT_GENERAL, static_cast<VkImageView>(output.view), linear ? 2 : 0);
		}
		Ownership(cmd, out.image, false, VK_ACCESS_SHADER_READ_BIT);
		submit->AddWait(static_cast<vk::Semaphore>(timeline), pending_wait, vk::PipelineStageFlagBits::eComputeShader);
	}

	// ======== LSFG (Backend::Lsfg) ========
	void*                   lsfg_inst   = nullptr; // klsfg_create's handle (the backend's instance and device)
	bool                    lsfg_ctx    = false;   // a context is open (the descriptors were handed over)
	bool                    lsfg_packed = false;   // the backend's device stores A2B10G10R10 (HDR10 packed)
	bool                    lsfg_fp16   = true;
	bool                    lsfg_timing = false;   // KYTY_FRAMEGEN_LSFG_TIMING=1
	uint32_t                lsfg_rev    = 0;       // NativeUpscaler::FgOptionsRevision at the last open
	std::thread             lsfg_watch;
	std::mutex              lsfg_wm;
	std::condition_variable lsfg_wcv;
	std::deque<std::pair<uint64_t, uint64_t>> lsfg_wq; // (lsfg_wm) the values generated frames are due at, with their context
	bool                    lsfg_wstop = false; // (lsfg_wm)
	std::atomic<uint64_t>   lsfg_gen {0};       // the context (LsfgClose counts them): a value of another one is not waited for
	std::atomic<bool>       lsfg_stuck {false};
	uint64_t                lsfg_profiled = 0;
	std::vector<double>     lsfg_span, lsfg_pre;
	// The HUD-less feed: the guide buffer (imported), the guide sets held until their submission completes, the UI layer.
	VkShaderModule                       hud_in_module = VK_NULL_HANDLE, hud_out_module = VK_NULL_HANDLE;
	VkDescriptorSetLayout                hud_in_set = VK_NULL_HANDLE, hud_out_set = VK_NULL_HANDLE;
	VkPipelineLayout                     hud_in_layout = VK_NULL_HANDLE, hud_out_layout = VK_NULL_HANDLE;
	VkPipeline                           hud_in_pipe = VK_NULL_HANDLE, hud_out_pipe = VK_NULL_HANDLE;
	bool                                 hud_failed = false, hud_ready = false, hud_noted = false;
	Shared                               ui {};
	VkFormat                             ui_format = VK_FORMAT_UNDEFINED;
	vk::Extent2D                         ui_extent {};
	bool                                 ui_fresh = true; // (its layout is still UNDEFINED)
	vk::Buffer                           guides     = nullptr;
	vk::DeviceMemory                     guides_mem = nullptr;
	uint64_t                             guides_gen = 0, last_seq = 0, hud_frames = 0, hud_missed = 0;
	int                                  pending_set = -1;
	std::deque<std::pair<int, uint64_t>> held; // (guide set, the tick of the submission that read it)

	bool LsfgStart() {
		if (!g.external_semaphore_fd_enabled) {
			Off("the device has no VK_KHR_external_semaphore_fd");
			return false;
		}
		if (!fn.Load(dev)) {
			Off(std::string("missing Vulkan function ") + fn.missing);
			return false;
		}
		if (!CreatePass()) {
			Off("the copy pass could not be created");
			return false;
		}
		const auto& api = LsfgLoad();
		if (!api.why.empty()) {
			Off(api.why);
			return false;
		}
		lsfg_rev    = NativeUpscaler::FgOptionsRevision();
		const char* t = Env("KYTY_FRAMEGEN_LSFG_TIMING");
		lsfg_timing = t != nullptr && t[0] == '1';
		if (!LsfgCreate()) return false;
		std::fprintf(stderr, "[LSFG] %s\n", api.path.c_str());
		return true;
	}

	bool LsfgCreate() {
		const auto&       api = LsfgLoad();
		const std::string dll = LsfgDll();
		if (dll.empty()) {
			Off("Lossless.dll not found (Lossless Scaling in Steam, ~/Lossless.dll or KYTY_FRAMEGEN_LSFG_DLL)");
			return false;
		}
		lsfg_fp16 = LsfgOpt("KYTY_FRAMEGEN_FP16", 1.0F, 0.0F, 1.0F) != 0.0F;
		std::array<char, 512> err {};
		const auto            t0 = std::chrono::steady_clock::now();
		lsfg_inst                = api.create(dll.c_str(), lsfg_fp16 ? 1 : 0, err.data(), static_cast<int>(err.size()));
		if (lsfg_inst == nullptr) {
			Off(std::string("the backend did not start: ") + err.data());
			return false;
		}
		lsfg_packed = api.packed_hdr10(lsfg_inst) != 0;
		std::fprintf(stderr, "[LSFG] backend ready in %.0f ms (%s, %s, HDR10 %s)\n",
		             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), dll.c_str(),
		             lsfg_fp16 ? "FP16" : "FP32", lsfg_packed ? "packed" : "as half floats");
		return true;
	}

	// Before each input: a context the watcher gave up on, or changed settings (the control socket), is re-opened.
	void LsfgBeforeInput() {
		if (lsfg_stuck.exchange(false)) {
			const bool device_lost = lsfg_inst != nullptr && LsfgLoad().lost(lsfg_inst) != 0;
			std::fprintf(stderr, "[LSFG] no frame from the backend within 1 s%s: re-opening\n", device_lost ? " (its device was lost)" : "");
			CloseContext();
		}
		const uint32_t rev = NativeUpscaler::FgOptionsRevision();
		if (rev == lsfg_rev) return;
		lsfg_rev = rev;
		if (lsfg_ctx) {
			std::fprintf(stderr, "[LSFG] settings changed: re-opening\n");
			CloseContext();
		}
		if ((LsfgOpt("KYTY_FRAMEGEN_FP16", 1.0F, 0.0F, 1.0F) != 0.0F) != lsfg_fp16 && lsfg_inst != nullptr) {
			LsfgLoad().destroy(lsfg_inst);
			lsfg_inst = nullptr;
			(void)LsfgCreate();
		}
	}

	// OpenContext's LSFG half: the shared images and the timeline exist; the library takes their descriptors.
	bool LsfgOpen(std::array<int, 5>& fds, VkFormat format) {
		const auto& api = LsfgLoad();
		if (lsfg_inst == nullptr) {
			for (int& fd: fds) {
				if (fd >= 0) close(fd);
				fd = -1;
			}
			return false; // (Off already said why)
		}
		const bool  perf     = LsfgOpt("KYTY_FRAMEGEN_LSFG_PERF", 0.0F, 0.0F, 1.0F) != 0.0F;
		const float flow     = LsfgOpt("KYTY_FRAMEGEN_LSFG_FLOW", 1.0F, 0.25F, 1.0F);
		const int   enc      = encoding != kEncHdr10Pq ? 0 : lsfg_packed ? 1 : 2; // (klsfg_open's encodings)
		float       applied  = flow;
		std::array<char, 512> err {};
		// (The library owns the four descriptors from here, also when it fails.)
		const int ok = api.open(lsfg_inst, fds[1], fds[2], fds[4], fds[3], extent.width, extent.height, enc, flow, perf ? 1 : 0,
		                        lsfg_timing ? 1 : 0, &applied, err.data(), static_cast<int>(err.size()));
		fds = {-1, -1, -1, -1, -1};
		if (ok == 0) {
			Off(std::string("open: ") + err.data());
			return false;
		}
		lsfg_ctx = true;
		std::fprintf(stderr, "[LSFG] context %ux%u %s, %s model, flow scale %.2f (applied %.2f), %.0f MB shared\n", extent.width,
		             extent.height, enc == 0 ? "SDR 8-bit" : enc == 1 ? "HDR10 PQ packed" : "HDR10 PQ half float", perf ? "performance" : "quality",
		             static_cast<double>(flow), static_cast<double>(applied),
		             3.0 * extent.width * extent.height * (format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8.0 : 4.0) / (1024.0 * 1024.0));
		value  = 1;
		inputs = 0;
		prime  = true;
		if (!lsfg_watch.joinable()) lsfg_watch = std::thread([this] { LsfgWatch(); });
		return true;
	}

	// Waits until the timeline reaches `v`, at most `ms` milliseconds (20 ms steps, so CloseContext is not held up).
	// True: reached, or nothing to wait for any more (no timeline, the watcher stops).
	bool LsfgReached(uint64_t v, int ms, uint64_t gen) {
		const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
		for (;;) {
			{
				std::lock_guard tl(timeline_mutex);
				if (timeline == VK_NULL_HANDLE || gen != lsfg_gen.load()) return true;
				VkSemaphoreWaitInfo wi {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
				wi.semaphoreCount = 1;
				wi.pSemaphores    = &timeline;
				wi.pValues        = &v;
				const VkResult r  = fn.vkWaitSemaphores(dev, &wi, 20'000'000);
				if (r == VK_SUCCESS) return true;
				if (r != VK_TIMEOUT) return false;
			}
			{
				std::lock_guard lock(lsfg_wm);
				if (lsfg_wstop) return true;
			}
			if (std::chrono::steady_clock::now() >= until) return false;
		}
	}

	// The watcher: each generated frame's value within 1 s, else the presenter's waits are released and the next
	// input re-opens the context.
	void LsfgWatch() {
		for (;;) {
			std::pair<uint64_t, uint64_t> v {};
			{
				std::unique_lock lock(lsfg_wm);
				lsfg_wcv.wait(lock, [&] { return lsfg_wstop || !lsfg_wq.empty(); });
				if (lsfg_wstop) return;
				v = lsfg_wq.front();
				lsfg_wq.pop_front();
			}
			if (LsfgReached(v.first, 1000, v.second)) continue;
			{
				std::lock_guard tl(timeline_mutex);
				if (v.second != lsfg_gen.load()) continue;
				ReleaseWaits();
			}
			{
				std::lock_guard lock(lsfg_wm);
				lsfg_wq.clear();
			}
			lsfg_stuck = true;
		}
	}

	void LsfgWatchFor(uint64_t v) {
		{
			std::lock_guard lock(lsfg_wm);
			lsfg_wq.emplace_back(v, lsfg_gen.load());
		}
		lsfg_wcv.notify_one();
	}

	bool LsfgSchedule() {
		const auto& api = LsfgLoad();
		if (!lsfg_ctx) return false;
		if (api.lost(lsfg_inst) != 0) {
			Lose("LSFG's device was lost");
			return false;
		}
		LsfgProfile(api);
		const auto ns = static_cast<int64_t>(static_cast<double>(interval) * 1e9);
		std::array<char, 256> err {};
		if (prime) { // the first frame of a history: the backend's history only, no output (value + 1 is not signalled)
			if (api.history(lsfg_inst, ns, err.data(), static_cast<int>(err.size())) == 0) {
				Lose((std::string("history: ") + err.data()).c_str());
				return false;
			}
			inputs++;
			prime = false;
			value += 1;
			primed++;
			return false;
		}
		if (api.schedule(lsfg_inst, ns, err.data(), static_cast<int>(err.size())) == 0) {
			Lose((std::string("schedule: ") + err.data()).c_str());
			return false;
		}
		inputs++;
		pending_wait = value + 1;
		LatencyNote();
		value += 2;
		wait_max = pending_wait;
		LsfgWatchFor(pending_wait);
		Generated();
		return true;
	}

	// KYTY_FRAMEGEN_LSFG_TIMING=1: the last batch's GPU times on the backend's device, once its value is reached (no
	// wait), and every 300 frames their summary.
	void LsfgProfile(const LsfgApi& api) {
		if (!lsfg_timing || wait_max == 0 || lsfg_profiled == wait_max) return;
		uint64_t now = 0;
		if (fn.vkGetSemaphoreCounterValue(dev, timeline, &now) != VK_SUCCESS || now < wait_max) return;
		lsfg_profiled = wait_max;
		double span = 0, pre = 0;
		if (api.profile(lsfg_inst, &span, &pre) == 0 || span <= 0) return;
		lsfg_span.push_back(span * 1e-3);
		lsfg_pre.push_back(pre * 1e-3);
		if (lsfg_span.size() < 300) return;
		auto line = [](std::vector<double>& v, char* out, size_t n) {
			std::sort(v.begin(), v.end());
			double sum = 0;
			for (double x: v) sum += x;
			std::snprintf(out, n, "mean %.2f, p50 %.2f, p95 %.2f, max %.2f", sum / static_cast<double>(v.size()), v[v.size() / 2],
			              v[v.size() * 95 / 100], v.back());
			v.clear();
		};
		std::array<char, 128> a {}, b {};
		line(lsfg_span, a.data(), a.size());
		line(lsfg_pre, b.data(), b.size());
		std::fprintf(stderr, "[LSFG] backend GPU ms over 300 frames: %s (motion/preprocess %s)\n", a.data(), b.data());
	}

	// CloseContext's LSFG half: every value a presenter submission waits for reached (by the backend, or after 1 s from
	// here), the presenter's submissions done, then the backend's context closed (it waits for its own work).
	void LsfgClose() {
		{
			std::lock_guard lock(lsfg_wm);
			lsfg_wq.clear();
		}
		if (!lsfg_ctx) return;
		if (!LsfgReached(wait_max.load(), 1000, lsfg_gen.load())) {
			std::lock_guard tl(timeline_mutex);
			ReleaseWaits();
		}
		if (last_tick != 0) {
			sched.Wait(last_tick);
			last_tick = 0;
		}
		ReleaseHeld(true);
		LsfgLoad().close(lsfg_inst);
		{
			std::lock_guard tl(timeline_mutex); // (the watcher's pending value belongs to the closed context)
			lsfg_gen++;
		}
		lsfg_ctx      = false;
		lsfg_profiled = 0;
	}

	void LsfgShutdown() {
		{
			std::lock_guard lock(lsfg_wm);
			lsfg_wstop = true;
		}
		lsfg_wcv.notify_all();
		if (lsfg_watch.joinable()) lsfg_watch.join();
		if (lsfg_inst != nullptr) LsfgLoad().destroy(lsfg_inst);
		lsfg_inst = nullptr;
		ReleaseHeld(true);
		if (pending_set >= 0) NativeUpscaler::FgRelease(pending_set);
		pending_set = -1;
		FreeGuides();
		if (fn.vkDestroyImage != nullptr) {
			if (ui.view != VK_NULL_HANDLE) fn.vkDestroyImageView(dev, ui.view, nullptr);
			if (ui.image != VK_NULL_HANDLE) fn.vkDestroyImage(dev, ui.image, nullptr);
			if (ui.memory != VK_NULL_HANDLE) fn.vkFreeMemory(dev, ui.memory, nullptr);
			ui = {};
		}
		if (fn.vkDestroyPipeline != nullptr) {
			for (VkPipeline p: {hud_in_pipe, hud_out_pipe}) {
				if (p != VK_NULL_HANDLE) fn.vkDestroyPipeline(dev, p, nullptr);
			}
			for (VkPipelineLayout l: {hud_in_layout, hud_out_layout}) {
				if (l != VK_NULL_HANDLE) fn.vkDestroyPipelineLayout(dev, l, nullptr);
			}
			for (VkDescriptorSetLayout l: {hud_in_set, hud_out_set}) {
				if (l != VK_NULL_HANDLE) fn.vkDestroyDescriptorSetLayout(dev, l, nullptr);
			}
			for (VkShaderModule m: {hud_in_module, hud_out_module}) {
				if (m != VK_NULL_HANDLE) fn.vkDestroyShaderModule(dev, m, nullptr);
			}
		}
		if (hud_frames + hud_missed != 0) {
			std::fprintf(stderr, "[LSFG] HUD-less feed: %llu frames, %llu without the HUD-less frame\n",
			             static_cast<unsigned long long>(hud_frames), static_cast<unsigned long long>(hud_missed));
		}
	}

	// ---- The HUD-less feed ----
	void ReleaseHeld(bool all) {
		while (!held.empty() && (all || held.size() > 3 || sched.IsFree(held.front().second))) {
			if (!sched.IsFree(held.front().second)) sched.Wait(held.front().second);
			NativeUpscaler::FgRelease(held.front().first);
			held.pop_front();
		}
	}

	void FreeGuides() {
		if (guides) g.device.destroyBuffer(guides);
		if (guides_mem) g.device.freeMemory(guides_mem);
		guides     = nullptr;
		guides_mem = nullptr;
	}

	// The guide buffer, imported from its DMA-BUF (as makoRuntime.cpp's EnsureGuideBuffer), re-imported when the native
	// path made a new one.
	bool EnsureGuides() {
		uint64_t  size = 0, gen = 0;
		const int fd = NativeUpscaler::FgBufferFd(&size, &gen);
		if (fd < 0) return false;
		if (guides && gen == guides_gen) {
			close(fd);
			return true;
		}
		if (!g.dma_buf_import_enabled) {
			close(fd);
			return false;
		}
		if (last_tick != 0) sched.Wait(last_tick);
		ReleaseHeld(true);
		FreeGuides();
		vk::ExternalMemoryBufferCreateInfo ext {};
		ext.handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;
		vk::BufferCreateInfo info {};
		info.pNext       = &ext;
		info.size        = size;
		info.usage       = vk::BufferUsageFlagBits::eStorageBuffer;
		info.sharingMode = vk::SharingMode::eExclusive;
		const auto b     = g.device.createBuffer(info);
		uint32_t   types = 0;
		vk::MemoryRequirements req {};
		if (b.result == vk::Result::eSuccess) {
			req              = g.device.getBufferMemoryRequirements(b.value);
			const auto props = g.device.getMemoryFdPropertiesKHR(vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT, fd);
			types            = props.result == vk::Result::eSuccess ? props.value.memoryTypeBits & req.memoryTypeBits : 0u;
		}
		if (types == 0) {
			close(fd);
			if (b.result == vk::Result::eSuccess) g.device.destroyBuffer(b.value);
			return false;
		}
		vk::ImportMemoryFdInfoKHR imp {};
		imp.handleType = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;
		imp.fd         = fd; // (owned by the import from here)
		vk::MemoryAllocateInfo ai {};
		ai.pNext           = &imp;
		ai.allocationSize  = req.size;
		ai.memoryTypeIndex = static_cast<uint32_t>(std::countr_zero(types));
		const auto mem     = g.device.allocateMemory(ai);
		if (mem.result != vk::Result::eSuccess) {
			close(fd);
			g.device.destroyBuffer(b.value);
			return false;
		}
		if (g.device.bindBufferMemory(b.value, mem.value, 0) != vk::Result::eSuccess) {
			g.device.freeMemory(mem.value);
			g.device.destroyBuffer(b.value);
			return false;
		}
		guides     = b.value;
		guides_mem = mem.value;
		guides_gen = gen;
		std::fprintf(stderr, "[LSFG] guide buffer imported for the HUD-less feed (%llu MiB)\n", static_cast<unsigned long long>(size >> 20u));
		return true;
	}

	bool MakePass(const uint32_t* code, size_t size, std::initializer_list<VkDescriptorType> types, uint32_t push, VkShaderModule* m,
	              VkDescriptorSetLayout* sl, VkPipelineLayout* pl, VkPipeline* p) {
		VkShaderModuleCreateInfo mi {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
		mi.codeSize = size;
		mi.pCode    = code;
		if (fn.vkCreateShaderModule(dev, &mi, nullptr, m) != VK_SUCCESS) return false;
		std::vector<VkDescriptorSetLayoutBinding> b;
		for (VkDescriptorType t: types) {
			VkDescriptorSetLayoutBinding x {};
			x.binding         = static_cast<uint32_t>(b.size());
			x.descriptorType  = t;
			x.descriptorCount = 1;
			x.stageFlags      = VK_SHADER_STAGE_COMPUTE_BIT;
			b.push_back(x);
		}
		VkDescriptorSetLayoutCreateInfo li {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
		li.flags        = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
		li.bindingCount = static_cast<uint32_t>(b.size());
		li.pBindings    = b.data();
		if (fn.vkCreateDescriptorSetLayout(dev, &li, nullptr, sl) != VK_SUCCESS) return false;
		VkPushConstantRange        pr {VK_SHADER_STAGE_COMPUTE_BIT, 0, push};
		VkPipelineLayoutCreateInfo pli {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
		pli.setLayoutCount         = 1;
		pli.pSetLayouts            = sl;
		pli.pushConstantRangeCount = 1;
		pli.pPushConstantRanges    = &pr;
		if (fn.vkCreatePipelineLayout(dev, &pli, nullptr, pl) != VK_SUCCESS) return false;
		VkComputePipelineCreateInfo ci {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
		ci.stage.sType  = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
		ci.stage.stage  = VK_SHADER_STAGE_COMPUTE_BIT;
		ci.stage.module = *m;
		ci.stage.pName  = "main";
		ci.layout       = *pl;
		return fn.vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, nullptr, p) == VK_SUCCESS;
	}

	bool EnsureHudPasses() {
		if (hud_failed) return false;
		if (hud_in_pipe != VK_NULL_HANDLE) return true;
		using T = VkDescriptorType;
		const bool ok =
		    MakePass(kLsfgHudInSpv, sizeof(kLsfgHudInSpv),
		             {T::VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, T::VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, T::VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
		              T::VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
		             sizeof(HudInPc), &hud_in_module, &hud_in_set, &hud_in_layout, &hud_in_pipe) &&
		    MakePass(kLsfgHudOutSpv, sizeof(kLsfgHudOutSpv),
		             {T::VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, T::VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, T::VK_DESCRIPTOR_TYPE_STORAGE_IMAGE},
		             sizeof(PushConstants), &hud_out_module, &hud_out_set, &hud_out_layout, &hud_out_pipe);
		if (!ok) {
			hud_failed = true;
			std::fprintf(stderr, "[LSFG] the HUD-less feed's passes could not be created: interpolating the real frames\n");
		}
		return ok;
	}

	// The UI layer: the real frame's pixels where its UI is (alpha 1), at the shared images' size and format.
	bool EnsureUi() {
		const VkFormat format = encoding != kEncHdr10Pq ? VK_FORMAT_R8G8B8A8_UNORM
		                        : lsfg_packed           ? VK_FORMAT_A2B10G10R10_UNORM_PACK32
		                                                : VK_FORMAT_R16G16B16A16_SFLOAT;
		if (ui.image != VK_NULL_HANDLE && ui_format == format && ui_extent == extent) return true;
		if (last_tick != 0) sched.Wait(last_tick);
		if (ui.view != VK_NULL_HANDLE) fn.vkDestroyImageView(dev, ui.view, nullptr);
		if (ui.image != VK_NULL_HANDLE) fn.vkDestroyImage(dev, ui.image, nullptr);
		if (ui.memory != VK_NULL_HANDLE) fn.vkFreeMemory(dev, ui.memory, nullptr);
		ui        = {};
		ui_fresh  = true;
		ui_format = format;
		ui_extent = extent;
		if (!CreateShared(&ui, format, nullptr)) {
			hud_failed = true;
			std::fprintf(stderr, "[LSFG] the HUD-less feed's UI layer could not be created: interpolating the real frames\n");
			return false;
		}
		return true;
	}

	// This flip's HUD-less frame (the guides of the real frame's boundary), when the feed is on and the title gives one
	// at the frame's size. The guide set is held until the input's submission completes.
	bool TakeHudless(const FrameRef& real, NativeUpscaler::FgFrame* f) {
		ReleaseHeld(false);
		if (pending_set >= 0) { // (a set taken for an input whose submission never came)
			NativeUpscaler::FgRelease(pending_set);
			pending_set = -1;
		}
		if (hud_failed || !NativeUpscaler::FgHasHudless() || !NativeUpscaler::FgExternalHudless()) return false;
		if (!NativeUpscaler::FgTake(last_seq, f, real.guides)) {
			hud_missed++;
			return false;
		}
		last_seq = std::max(last_seq, f->seq);
		const bool packed10 = real.format == vk::Format::eA2B10G10R10UnormPack32;
		if (!f->hudless_ok || f->hudless.width != real.extent.width || f->hudless.height != real.extent.height ||
		    (!packed10 && real.format != vk::Format::eR8G8B8A8Unorm) || !EnsureGuides() ||
		    !EnsureHudPasses() || !EnsureUi()) {
			NativeUpscaler::FgRelease(f->set);
			hud_missed++;
			return false;
		}
		pending_set = f->set;
		hud_frames++;
		if (!hud_noted) {
			hud_noted = true;
			std::fprintf(stderr, "[LSFG] interpolating the title's HUD-less frames, the UI from the real frame (format %d, UI threshold %.4f)\n",
			             static_cast<int>(real.format), static_cast<double>(UiThreshold(packed10)));
		}
		return true;
	}

	static float UiThreshold(bool packed10) {
		static const float steps = [] {
			const char* e = Env("KYTY_FRAMEGEN_LSFG_UI_THRESHOLD");
			const float v = e != nullptr ? static_cast<float>(std::atof(e)) : 1.5F;
			return v > 0.0F ? v : 1.5F;
		}();
		return steps / (packed10 ? 1023.0F : 255.0F);
	}

	// lsfgHudIn.comp: the HUD-less frame into the shared input `dst`, and the UI layer.
	void HudInput(VkCommandBuffer cmd, const FrameRef& real, const NativeUpscaler::FgFrame& f, VkImageView dst) {
		VkImageMemoryBarrier ub {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
		ub.srcAccessMask       = VK_ACCESS_SHADER_READ_BIT;
		ub.dstAccessMask       = VK_ACCESS_SHADER_WRITE_BIT;
		ub.oldLayout           = ui_fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL;
		ub.newLayout           = VK_IMAGE_LAYOUT_GENERAL;
		ub.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		ub.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		ub.image               = ui.image;
		ub.subresourceRange    = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
		fn.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1,
		                        &ub);
		ui_fresh = false;
		VkDescriptorImageInfo  src {sampler, static_cast<VkImageView>(real.view), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
		VkDescriptorBufferInfo gb {static_cast<VkBuffer>(guides), 0, VK_WHOLE_SIZE};
		VkDescriptorImageInfo  in {VK_NULL_HANDLE, dst, VK_IMAGE_LAYOUT_GENERAL};
		VkDescriptorImageInfo  layer {VK_NULL_HANDLE, ui.view, VK_IMAGE_LAYOUT_GENERAL};
		std::array<VkWriteDescriptorSet, 4> w {};
		for (uint32_t i = 0; i < 4; i++) {
			w[i].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			w[i].dstBinding      = i;
			w[i].descriptorCount = 1;
		}
		w[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		w[0].pImageInfo     = &src;
		w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		w[1].pBufferInfo    = &gb;
		w[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		w[2].pImageInfo     = &in;
		w[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		w[3].pImageInfo     = &layer;
		const bool  packed10 = real.format == vk::Format::eA2B10G10R10UnormPack32;
		const char* dbg      = Env("KYTY_FRAMEGEN_LSFG_UI_DEBUG");
		const HudInPc pc {static_cast<int32_t>(extent.width),
		                  static_cast<int32_t>(extent.height),
		                  static_cast<uint32_t>(f.hudless.offset / 4),
		                  f.hudless.pitch,
		                  packed10 ? 1u : 0u,
		                  linear ? 1 : 0,
		                  UiThreshold(packed10),
		                  dbg != nullptr && dbg[0] == '1' ? 1u : 0u};
		fn.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, hud_in_pipe);
		fn.vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, hud_in_layout, 0, 4, w.data());
		fn.vkCmdPushConstants(cmd, hud_in_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
		fn.vkCmdDispatch(cmd, (extent.width + 7) / 8, (extent.height + 7) / 8, 1);
	}

	// lsfgHudOut.comp: the generated frame with the UI layer over it into the presenter's frame.
	void HudOutput(VkCommandBuffer cmd, VkImageView generated, VkImageView dst, int mode) const {
		VkDescriptorImageInfo s0 {sampler, generated, VK_IMAGE_LAYOUT_GENERAL};
		VkDescriptorImageInfo s1 {sampler, ui.view, VK_IMAGE_LAYOUT_GENERAL};
		VkDescriptorImageInfo d {VK_NULL_HANDLE, dst, VK_IMAGE_LAYOUT_GENERAL};
		std::array<VkWriteDescriptorSet, 3> w {};
		for (uint32_t i = 0; i < 3; i++) {
			w[i].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			w[i].dstBinding      = i;
			w[i].descriptorCount = 1;
			w[i].descriptorType  = i < 2 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
			w[i].pImageInfo      = i == 0 ? &s0 : i == 1 ? &s1 : &d;
		}
		fn.vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, hud_out_pipe);
		fn.vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, hud_out_layout, 0, 3, w.data());
		const PushConstants pc {static_cast<int32_t>(extent.width), static_cast<int32_t>(extent.height), mode};
		fn.vkCmdPushConstants(cmd, hud_out_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
		fn.vkCmdDispatch(cmd, (extent.width + 7) / 8, (extent.height + 7) / 8, 1);
	}
};

Generator::Generator(GraphicContext& graphics, CommandScheduler& scheduler, Backend backend) {
	if (backend == Backend::Lsfg) {
		m_impl       = std::make_unique<Impl>(graphics, scheduler);
		m_impl->lsfg = true;
	} else if (LocalSelected()) {
		m_local = MakeLocal(graphics, scheduler); // no program is started
	} else {
		m_impl = std::make_unique<Impl>(graphics, scheduler);
	}
	m_in_use = !Failed();
	if (m_in_use) NativeUpscaler::FgPresenterInUse(true); // (the live FG session waits for the presenter to release its images)
}
Generator::~Generator() {
	m_local.reset();
	m_impl.reset();
	if (m_in_use) NativeUpscaler::FgPresenterInUse(false);
}

bool Generator::Failed() const {
	if (m_local) return LocalFailed(*m_local);
	return m_impl->Broken();
}

bool Generator::IsLsfg() const {
	return m_impl != nullptr && m_impl->lsfg;
}

void Generator::Reset() {
	if (m_local) return LocalReset(*m_local);
	m_impl->prime = true;
}

bool Generator::RecordInput(vk::CommandBuffer command, const FrameRef& real, SubmitInfo* submit) {
	if (m_local) return LocalRecordInput(*m_local, command, real, submit);
	return m_impl->RecordInput(static_cast<VkCommandBuffer>(command), real, submit);
}

bool Generator::Schedule() {
	if (m_local) return LocalSchedule(*m_local);
	return m_impl->Schedule();
}

void Generator::RecordOutput(vk::CommandBuffer command, const FrameRef& output, SubmitInfo* submit) {
	if (m_local) return LocalRecordOutput(*m_local, command, output, submit);
	m_impl->RecordOutput(static_cast<VkCommandBuffer>(command), output, submit);
}

void Generator::Submitted(uint64_t tick) {
	if (m_local) return LocalSubmitted(*m_local, tick);
	m_impl->last_tick = std::max(m_impl->last_tick, tick);
	if (m_impl->pending_set >= 0) { // (LSFG's HUD-less feed: the input's guide set, until this submission completes)
		m_impl->held.emplace_back(m_impl->pending_set, tick);
		m_impl->pending_set = -1;
	}
}

bool Generator::CanDynamic() const {
	return m_local != nullptr;
}

bool Generator::TakeGuides(NativeUpscaler::FgFrame* out, uint64_t boundary) {
	return m_local && LocalTakeGuides(*m_local, out, boundary);
}

bool Generator::RecordInputDynamic(vk::CommandBuffer command, const FrameRef& real, const NativeUpscaler::FgFrame* guides) {
	if (!m_local) {
		if (guides != nullptr) NativeUpscaler::FgRelease(guides->set);
		return false;
	}
	return LocalRecordInputDynamic(*m_local, command, real, guides);
}

void Generator::RecordOutputAt(vk::CommandBuffer command, const FrameRef& output, float t) {
	if (m_local) LocalRecordOutputAt(*m_local, command, output, t);
}

#else // not Linux: MAKO FG's program is Linux-only

struct Generator::Impl {};
void LocalDeleter::operator()(Local* /*p*/) const {}
const char* LsfgMissing() {
	return "missing:lsfg_build";
}
Generator::Generator(GraphicContext& /*graphics*/, CommandScheduler& /*scheduler*/, Backend /*backend*/): m_impl(std::make_unique<Impl>()) {}
Generator::~Generator() = default;
bool Generator::Failed() const {
	return true;
}
bool Generator::IsLsfg() const {
	return false;
}
void Generator::Reset() {}
bool Generator::RecordInput(vk::CommandBuffer /*command*/, const FrameRef& /*real*/, SubmitInfo* /*submit*/) {
	return false;
}
bool Generator::Schedule() {
	return false;
}
void Generator::RecordOutput(vk::CommandBuffer /*command*/, const FrameRef& /*output*/, SubmitInfo* /*submit*/) {}
void Generator::Submitted(uint64_t /*tick*/) {}

#endif

} // namespace Libs::Graphics::MakoFrameGen

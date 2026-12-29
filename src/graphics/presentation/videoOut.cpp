#include "graphics/presentation/videoOut.h"
#include "graphics/native_gpu/frameLedgerStamp.h"
#include "graphics/native_gpu/frameLedgerWriters.h"
#include "graphics/native_gpu/nativePassCapture.h"

#include "common/abi.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/liveFlags.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "graphics/guest_gpu/gpu_defs.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/tile.h"
#include "graphics/host_gpu/renderer/image/imageInfo.h"
#include "graphics/host_gpu/renderer/commandBuffer.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/native_gpu/nativeShadow.h"
#include "graphics/picture/control/cadenceSwitches.h"
#include "graphics/presentation/displayVblank.h"
#include "graphics/presentation/earlyFrame.h"
#include "graphics/presentation/performanceOverlay.h"
#include "graphics/presentation/presentLoop.h"
#include "graphics/presentation/presenter.h"
#include "graphics/native_gpu/nativeUpscaler.h"
#include "graphics/presentation/renderDoc.h"
#include "graphics/presentation/systemOverlay.h"
#include "graphics/presentation/vblankStamp.h"
#include "graphics/presentation/openxrHeadset.h"
#include "graphics/presentation/vrr.h"
#include "graphics/presentation/window/frameGenSetting.h"
#include "graphics/presentation/window/directPresent.h"
#include "graphics/presentation/postFx.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "libs/errno.h"
#include "libs/hmd2.h"
#include "libs/hmd2Picture.h"
#include "libs/libs.h"
#include "loader/graphicsSettings.h"
#include "loader/renderModeTable.h"
#include "loader/systemContent.h"
#include "loader/timeStep.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <array>
#include <atomic>
#include <chrono>
#include <ctime>
#include <fmt/format.h>
#include <limits>
#include <list>
#include <mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Libs::Graphics {
struct GraphicContext;
} // namespace Libs::Graphics

namespace Libs::VideoOut {

LIB_NAME("VideoOut", "VideoOut");

namespace EventQueue = LibKernel::EventQueue;

constexpr int      VIDEO_OUT_EVENT_FLIP                                 = 0;
constexpr int      VIDEO_OUT_EVENT_VBLANK                               = 1;
constexpr int      VIDEO_OUT_EVENT_PRE_VBLANK_START                     = 2;
constexpr int      VIDEO_OUT_EVENT_SET_MODE                             = 8;
// The id of the VRR status event: from a title that sorts its events by sceVideoOutGetEventId and reads the VRR state again at this one.
constexpr int      VIDEO_OUT_EVENT_VRR_STATUS                           = 16;
constexpr int      VIDEO_OUT_TRUE                                       = 1;
constexpr int      VIDEO_OUT_FALSE                                      = 0;
constexpr int      VIDEO_OUT_BUS_TYPE_MAIN                              = 0;
constexpr int      VIDEO_OUT_BUS_TYPE_OVERLAY                           = 1;
constexpr int      VIDEO_OUT_BUS_TYPE_SUB                               = 2;
constexpr int      VIDEO_OUT_BUS_TYPE_HMD2_MAIN                          = 32;
constexpr int      VIDEO_OUT_FLIP_MODE_VSYNC                            = 1;
constexpr int      VIDEO_OUT_FLIP_MODE_HSYNC                            = 2;
constexpr int      VIDEO_OUT_FLIP_MODE_VSYNC_MULTI                      = 4;
constexpr int      VIDEO_OUT_FLIP_MODE_SLAVE                            = 8;
constexpr int      VIDEO_OUT_FLIP_MODE_MASTER                           = 9;
constexpr int      VIDEO_OUT_BUFFER_INDEX_BLACK                         = -2;
constexpr int      VIDEO_OUT_BUFFER_INDEX_BLANK                         = -1;
constexpr int      VIDEO_OUT_BUFFER_NUM_MAX                             = 16;
constexpr size_t   VIDEO_OUT_FLIP_QUEUE_CAPACITY                        = 16;
// The flips a port may hold queued while the title records them, before libSceAgc's SetFlip waits for the
// display (SubmitEopFlip with wait_for_slot): the one the display shows next and the one being recorded.
// A title that records flips faster than its display (a 60 fps start on rate 1, or a scene that runs ahead)
// then waits at the third, as on a console whose display cannot take them, instead of filling the 16-deep
// queue. At the title's own flip rate that queue never drains, so every frame it held would reach the
// screen that many frames late for the rest of the run (16 flips at 30 fps: 533 ms).
// VIDEO_OUT_FLIP_QUEUE_CAPACITY stays the API's hard limit (used by titles that do not wait, and by CPU
// flips). The depth must be at least 2: waiting with one flip pending would wait for a display that has
// nothing it may show.
constexpr size_t   VIDEO_OUT_FLIP_QUEUE_SUBMIT_DEPTH                     = 2;
constexpr int      VIDEO_OUT_BUFFER_ATTRIBUTE_NUM_MAX                   = 4;
constexpr uint64_t VIDEO_OUT_OUTPUT_MODE_DEFAULT                        = 0x0000000000000001ULL;
constexpr uint64_t VIDEO_OUT_OUTPUT_MODE_119_88HZ                       = 0x000000000000000FULL;
// The first word of the output options as a console initializes them; the other 15 are 0.
constexpr uint32_t VIDEO_OUT_OUTPUT_OPTIONS_INITIAL                     = 0x00FF0000u;
constexpr uint64_t VIDEO_OUT_REFRESH_RATE_59_94HZ                       = 3;
constexpr uint64_t VIDEO_OUT_REFRESH_RATE_119_88HZ                      = 13;
constexpr int      VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_UNCOMPRESSED     = 0;
constexpr int      VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_COMPRESSED       = 1;
constexpr int      VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_HMD2              = 0x10;
constexpr uint64_t VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_STRICT_COLORIMETRY = 8;
constexpr uint64_t VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_ALPHA_PREMULTIPLIED = 32;

enum class VideoOutEventKind : uintptr_t {
	Flip           = VIDEO_OUT_EVENT_FLIP,
	Vblank         = VIDEO_OUT_EVENT_VBLANK,
	PreVblankStart = VIDEO_OUT_EVENT_PRE_VBLANK_START,
	OutputMode     = VIDEO_OUT_EVENT_SET_MODE,
	VrrStatus      = VIDEO_OUT_EVENT_VRR_STATUS,
};

enum class FlipRequestSource { Cpu, GpuEop };

struct VideoOutEventState;

struct VideoOutEventRegistration {
	EventQueue::KernelEqueue            handle = EventQueue::KERNEL_EQUEUE_INVALID;
	std::shared_ptr<VideoOutEventState> state;
	VideoOutEventKind                   kind = VideoOutEventKind::Flip;
};

using VideoOutEventRegistrationRef = std::shared_ptr<VideoOutEventRegistration>;
using VideoOutEventQueues          = std::vector<VideoOutEventRegistrationRef>;

struct VideoOutEventState {
	Common::Mutex       mutex;
	VideoOutEventQueues flip;
	VideoOutEventQueues pre_vblank;
	VideoOutEventQueues vblank;
	VideoOutEventQueues output_mode;
	VideoOutEventQueues vrr_status;
};

struct VideoOutBufferAttribute2 {
	uint32_t reserved0;
	uint32_t tiling_mode;
	uint32_t aspect_ratio;
	uint32_t width;
	uint32_t height;
	uint32_t pitch_in_pixel;
	uint64_t option;
	uint64_t pixel_format;
	uint64_t dcc_cb_register_clear_color;
	uint32_t dcc_control;
	uint32_t pad0;
	uint64_t reserved1[3];
};

// PS5 layout
struct VideoOutFlipStatus {
	uint64_t count                    = 0;
	uint64_t processTime              = 0;
	uint64_t tsc                      = 0; // of the flip
	int64_t  flipArg                  = 0;
	uint64_t submitTsc                = 0;
	uint64_t processTimeCounter       = 0;
	int32_t  gcQueueNum               = 0;
	int32_t  flipPendingNum           = 0;
	int32_t  currentBuffer            = 0;
	uint32_t reserved2                = 0;
	uint64_t submitProcessTimeCounter = 0;
	uint64_t reserved3[7]             = {};
};

// PS5 layout
struct VideoOutVblankStatus {
	uint64_t count              = 0;
	uint64_t processTime        = 0;
	uint64_t reserved           = 0;
	uint64_t processTimeCounter = 0;
	uint8_t  flags              = 0;
	uint8_t  phase              = 0;
	uint8_t  pad1[6]            = {};
};

struct VideoOutOutputStatus {
	uint32_t resolution   = 0;
	uint32_t dynamicRange = 0;
	uint64_t refreshRate  = 0;
	uint64_t flags        = 0;
	uint64_t reserved[3]  = {};
};
static_assert(sizeof(VideoOutOutputStatus) == 0x30); // Also used by VideoOutVrrStatus.

struct VideoOutOutputOptions {
	uint32_t internalData[16] = {};
};

struct VideoOutColorSettings {
	float    gamma       = 1.0f;
	uint32_t reserved[3] = {};
};

struct VideoOutBuffers {
	const void* data;
	const void* metadata;
	const void* reserved[2];
};

struct VideoOutBuffer {
	int      group_index      = -1;
	uint64_t data_address     = 0;
	uint64_t metadata_address = 0;

	[[nodiscard]] bool Occupied() const noexcept { return group_index >= 0; }
};

struct BufferAttributeGroup {
	VideoOutBufferAttribute2 attribute {};
	int                      category = VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_UNCOMPRESSED;
	bool                     occupied = false;

	[[nodiscard]] Graphics::ImageInfo ImageInfo(const VideoOutBuffer& buffer) const;
};

// Direct presentation (KYTY_DIRECT_PRESENT=1). On the PS5 the display engine scans the display buffer
// itself out; here a display buffer that became one VRAM scan-out BO at registration
// (NativeGpu::ShadowCarveDisplayBuffer) is a DRI3 pixmap of the window, and its flips are
// PresentPixmaps (Graphics::DirectPresenter) instead of copies through Kyty's Vulkan presenter.
struct DirectSlot {
	uint32_t pixmap  = 0; // 0: the buffer's flips take the Vulkan path
	uint32_t width   = 0;
	uint32_t height  = 0;
	uint64_t address = 0; // the carved range, released at unregistration (size 0: not carved)
	uint64_t size    = 0;
	// Ranges carved for the presenter's imports (KYTY_PRESENT_TILED_IMPORT / KYTY_PRESENT_DCC_IMPORT: the pixels and
	// the registered metadata), released at unregistration as well, so a larger buffer registered later over the same
	// memory may replace their carves (GemBacking::CarveGuestRange). Size 0: none.
	struct Range {
		uint64_t address = 0;
		uint64_t size    = 0;
	};
	std::array<Range, 2> import_carves {};
};

// On the PS5 the display engine reads a buffer from the vblank that shows it until the vblank that
// shows another, and only then may the title render into it again. Here the reader is the display
// (Xwayland, gamescope, a DCN plane) from the buffer's PresentPixmap to its IdleNotify.
struct DisplayHold {
	uint32_t          presents  = 0; // PresentPixmaps of the buffer whose IdleNotify has not come
	uint64_t          flip_id   = 0; // the request of the last of them, as IsSafeForRendering counts it
	FlipRequestSource source    = FlipRequestSource::Cpu;
	uint64_t          eop_order = 0;
	double            since     = 0; // monotonic seconds: the last present, or when it left the screen
};

// One moment on the three clocks a title has: process time, its counter, the TSC (TimesAt).
struct GuestTimes {
	uint64_t process_us = 0, process_counter = 0, tsc = 0;
};

struct VideoOutConfig {
	Common::Mutex                       mutex;
	Common::CondVar                     vblank_cond;
	std::shared_ptr<VideoOutEventState> events      = std::make_shared<VideoOutEventState>();
	uint64_t                            generation  = 0; // Bumped on every open and close.
	bool                                opened      = false;
	int                                 bus         = 0;
	VideoOutConfig*                     master      = nullptr;
	uint32_t                            slave_count = 0;
	int                                 title_flip_rate = -1; // What the title asked for (VideoOutSetFlipRate); -1: nothing yet. What holds: FlipRateOf.
	uint32_t                            global_blend_space = 0; // VideoOutSetGlobalBlendSpace; nothing reads it yet
	uint64_t                            output_mode = VIDEO_OUT_OUTPUT_MODE_DEFAULT;
	float                               gamma       = 1.0f;
	double                              vblank_stamp = 0, flip_stamp = 0; // monotonic seconds of the times last given (TimesAt); they never go back
	GuestTimes                          vblank_given, flip_given;         // ... and the times themselves
	double                              waited_from  = 0;                 // when the last sceVideoOutWaitVblank began
	uint64_t                            pre_vblanks = 0;
	uint64_t                            ticks       = 0;    // of the vblank thread, which runs at the fastest port's rate
	bool                                on_vblank   = true; // whether the tick now is a vblank of this port
	uint64_t                            flip_vblank = 0; // vblank_status.count at the last flip.
	double                              vrr_flip_time = 0; // VRR: monotonic seconds of the last flip shown
	VideoOutFlipStatus                  flip_status;
	uint64_t                            current_flip_id = 0; // the request that put flip_status.currentBuffer on screen
	// That request's source and, for an EOP flip reserved by SubmitEopFlip, the order in which its
	// end-of-pipe release ran (FlipQueue::TakeEopFlip; 0: not such a flip). See IsSafeForRendering.
	FlipRequestSource                   current_flip_source    = FlipRequestSource::Cpu;
	uint64_t                            current_flip_eop_order = 0;
	VideoOutVblankStatus                vblank_status;
	std::array<VideoOutBuffer, VIDEO_OUT_BUFFER_NUM_MAX>                 buffers;
	std::array<BufferAttributeGroup, VIDEO_OUT_BUFFER_ATTRIBUTE_NUM_MAX> groups;
	std::array<Hmd2::ReprojectionPicture, VIDEO_OUT_BUFFER_NUM_MAX>      headset_pictures; // the headset port's buffers as registered
	// sceVideoOutGetBufferLabelAddress: one 64-bit label per display buffer. The GPU's flip release
	// (AgcDcbSetFlip) writes 1, and FlipQueue::Flip writes 0 once another buffer is on screen; a
	// WaitUntilSafeForRendering waits for 0. Plain host memory the guest shares, zeroed at Open. It
	// lives as long as the driver, so a release still in flight after Close never writes freed memory.
	alignas(64) std::array<uint64_t, VIDEO_OUT_BUFFER_NUM_MAX> labels {};
	// Direct presentation, per buffer index from its registration. `holds` outlive the registration
	// and the port: they end at the display's IdleNotify (FlipQueue::OnDirectIdle).
	std::array<DirectSlot, VIDEO_OUT_BUFFER_NUM_MAX>  direct {};
	std::array<DisplayHold, VIDEO_OUT_BUFFER_NUM_MAX> holds {};
	uint64_t direct_last_target = 0;     // target MSC of the port's last direct present (0: none yet)
	bool     last_shown_direct  = false; // the buffer on screen was shown directly, not by Kyty's presenter
	uint64_t direct_shown       = 0;     // direct flips shown on this port
};

// What the display reads, or is about to read, of the title's own buffers (direct presentation), for the translator of the
// native renderer. It asks while it holds locks that callers of video out take too, so this is read without one. It may say
// yes too often, never too rarely: the exact answer is FlipQueue::DisplayKeeps, which the renderer asks once it holds none.
class DisplayUse {
public:
	// An EOP flip of buffer `index` with interrupt context `ctx` is in a command buffer; its release has not run.
	void Recorded(uint32_t ctx, int index) { m_recorded[ctx & 0xffu].store(static_cast<uint8_t>(index + 1), std::memory_order_seq_cst); }
	// Its release has run (`Keep` has the buffer by then), or it is gone.
	void Released(uint32_t ctx) { m_recorded[ctx & 0xffu].store(0, std::memory_order_seq_cst); }
	void Keep(uint32_t buffers) { m_kept.store(buffers, std::memory_order_seq_cst); } // a bit for each buffer
	void FromCpu(bool on) { m_cpu.store(on, std::memory_order_seq_cst); }             // the title flips from the CPU, or has not flipped yet

	// `flips`: contexts of the flips released ahead of the work that asks.
	[[nodiscard]] bool May(int index, std::span<const uint32_t> flips) const {
		if (index < 0 || index >= VIDEO_OUT_BUFFER_NUM_MAX) {
			return false;
		}
		m_asked.store(true, std::memory_order_relaxed);
		// The flips first: one whose release runs meanwhile is in the kept buffers before it leaves here.
		const auto shows = [this, index](uint32_t ctx) { return m_recorded[ctx & 0xffu].load(std::memory_order_seq_cst) == index + 1; };
		return std::any_of(flips.begin(), flips.end(), shows) || (m_kept.load(std::memory_order_seq_cst) >> static_cast<uint32_t>(index) & 1u) != 0 ||
		       m_cpu.load(std::memory_order_seq_cst);
	}
	// Whether anybody has asked since the last call. A title that never does would draw into a buffer that it gets back later than it thinks.
	bool TakeAsked() { return m_asked.exchange(false, std::memory_order_relaxed); }

private:
	std::array<std::atomic<uint8_t>, 256> m_recorded {}; // by the context's low byte (EopFlipContext): the buffer's index + 1
	std::atomic<uint32_t>                 m_kept {0};
	std::atomic<bool>                     m_cpu {true};
	mutable std::atomic<bool>             m_asked {false};
};
static_assert(VIDEO_OUT_BUFFER_NUM_MAX <= 32);

// Frame generation has the title's buffers until the display is through with them (FlipQueue::Lend). A title that draws into its buffer late in the frame never
// notices. The GPU of one that does it first stands still for that time, and a copy is cheaper: this tells.
class LendWatch {
public:
	[[nodiscard]] bool Dear() const { return m_dear.load(std::memory_order_relaxed); } // any thread
	// The GPU is at the title's wait for the buffer. `stands`: the buffer is still lent, else it goes on.
	void AtWait(int index, bool stands, double now) {
		if (m_since != 0 && (!stands || index != m_index)) {
			m_stood += now - std::exchange(m_since, 0);
		}
		if (stands && m_since == 0) {
			m_index = index;
			m_since = now;
		}
	}
	// A flip is lent. `shortest`: the time of one at the title's rate.
	void Flip(double now, double shortest) {
		if (now - std::exchange(m_last, now) > kPause) { // the first one, or none was lent for a while
			m_since = 0;
			m_flips = 0;
		} else if (++m_flips == kFlips) {
			m_flips = 0;
			// Standing costs nothing for as long as the title keeps its rate. (Once may be a hitch.)
			const double lost = std::min(m_stood, now - m_began - kFlips * shortest) / kFlips;
			m_lost            = lost > kDear ? m_lost + 1 : 0;
			if (m_lost == 2) {
				m_dear.store(true, std::memory_order_relaxed);
				std::fprintf(stderr,
				             "direct present: the title waits for its buffers while frame generation has them (%.1f ms a flip), they are copied from now on\n",
				             lost * 1e3);
			}
			m_all_stood += m_stood;
			if (++m_windows == kTold) {
				std::fprintf(stderr, "direct present: %u flips went to frame generation as they are; the title's GPU stood %.2f ms a flip waiting for a buffer\n",
				             kTold * kFlips, m_all_stood * 1e3 / (kTold * kFlips));
				m_all_stood = 0;
				m_windows   = 0;
			}
		}
		if (m_flips == 0) {
			m_began = now;
			m_stood = 0;
		}
	}

private:
	static constexpr uint32_t kFlips = 32;
	static constexpr uint32_t kTold  = 32; // times that
	static constexpr double   kDear  = 1.5e-3; // s a flip: about what the copy costs
	static constexpr double   kPause = 0.25;   // s

	int               m_index = -1;
	double            m_since = 0; // 0: it does not stand
	double            m_stood = 0; // since m_began, when the first of these flips was
	double            m_began = 0;
	double            m_last  = 0;
	uint32_t          m_flips = 0;
	uint32_t          m_lost  = 0; // times in a row that it was dear
	std::atomic<bool> m_dear {false};
	double            m_all_stood = 0; // for the log
	uint32_t          m_windows   = 0;
};

class FlipQueue {
public:
	FlipQueue(Graphics::Presenter& presenter, uint32_t width, uint32_t height)
	    : m_presenter(presenter), m_width(width), m_height(height), m_direct(presenter.Direct()) {}
	~FlipQueue();
	KYTY_CLASS_NO_COPY(FlipQueue);

	// `capacity`: the port's pending flips allowed, VIDEO_OUT_FLIP_QUEUE_CAPACITY or the submit depth.
	bool Reserve(VideoOutConfig& cfg, int index, int flip_mode, int64_t flip_arg, FlipRequestSource source,
	             uint64_t& request_id, size_t capacity = VIDEO_OUT_FLIP_QUEUE_CAPACITY);
	void Cancel(VideoOutConfig& cfg);
	// False: the frame was prepared ahead (PrepareAhead), nothing went into `buffer` and Complete may follow at once.
	bool Prepare(uint64_t request_id, Graphics::CommandBuffer& buffer);
	void Complete(uint64_t request_id);
	// GPU thread, native rendering. The frame of the reserved EOP flip with interrupt context `ctx` is copied now,
	// when the command buffer that ends in its release has just been queued to the GPU and nothing of the title's
	// behind it: the copy then runs right after that frame's own work, and not behind whatever was queued by the
	// time the interrupt arrives. The flip itself goes on as before (TakeEopFlip, Prepare, Complete, Flip).
	// True when the copy went into `buffer`; DrawAhead follows the buffer's submission.
	bool PrepareAhead(uint32_t ctx, Graphics::CommandBuffer& buffer);
	// The swapchain image of the frame PrepareAhead copied last, when its flip shows that frame alone.
	void DrawAhead();
	// `on_gpu_thread`: the caller is the GPU thread, which alone moves CPU flips into m_requests, so
	// a port full of CPU flips with nothing in m_requests can never drain there.
	// `timeout_us`: 0 waits until a slot frees; otherwise false when the port did not drain in time.
	bool WaitForSubmitSlot(VideoOutConfig& cfg, bool on_gpu_thread,
	                       size_t capacity = VIDEO_OUT_FLIP_QUEUE_CAPACITY, uint32_t timeout_us = 0);
	// `vrr`: the vblank at monotonic second `now` is a VRR one (Vrr::Active), whose flips are due by time.
	// While the headset shows a picture, every port flips at the vblank, as on the console, where each has a display of its
	// own; else one flip (or one group of master and slaves) of all ports.
	bool Flip(bool vrr = false, double now = 0);
	// One refresh of the display before the next vblank, at a fixed rate: the frame of the flip that is due then is shown now if EarlyFrame wants it. The
	// flip stays pending and is done at that vblank, by Flip, as if nothing had happened.
	void ShowEarly();
	// KYTY_VRR_TRACE: the submit and ready times (DirectNow) of the last flip Flip showed under VRR.
	// The vblank thread, before a vblank's flips: when that vblank was due, and how long one lasts.
	void AtVblank(double due, double period) {
		m_vblank_due    = due;
		m_vblank_period = period;
	}
	// The same thread, at its end: KYTY_LOG_FLIPS=1 says once a minute how far the times read are behind the due ones (vblankStamp.h).
	void LogStamps(double vblank_late);
	void LastShownTimes(double* submit, double* ready) {
		Common::LockGuard lock(m_mutex);
		*submit = m_last_shown_submit;
		*ready  = m_last_shown_ready;
	}
	void GetFlipStatus(VideoOutConfig& cfg, VideoOutFlipStatus& out);
	bool     IsSafeForRendering(VideoOutConfig& cfg, int index, uint64_t before, uint64_t eop_mark);
	// The reserved, not yet submitted EOP flip whose interrupt context is `ctx`; it then gets the
	// next end-of-pipe order, so a repeated interrupt does not prepare it twice.
	bool TakeEopFlip(uint32_t ctx, uint64_t& request_id);
	void DropEopOrder(uint64_t request_id);
	uint64_t NextRequestId() {
		Common::LockGuard lock(m_mutex);
		return m_next_request_id;
	}
	// How many EOP flip releases have run so far (the last order TakeEopFlip gave).
	uint64_t EopOrder() {
		Common::LockGuard lock(m_mutex);
		return m_eop_order;
	}

	// Direct presentation (KYTY_DIRECT_PRESENT=1; null presenter otherwise, and nothing below runs).
	[[nodiscard]] Graphics::DirectPresenter* Direct() const noexcept { return m_direct; }
	// Off for the session: the display stopped answering, it copies instead of flipping, or the
	// connection is lost. Flips requested from then on take the Vulkan path.
	[[nodiscard]] bool DirectOff() {
		Common::LockGuard lock(m_mutex);
		return m_direct == nullptr || m_direct_off;
	}
	// VRR: when Flip may show the first group it can show (the due time of its first port's next flip)
	// or PumpDirect may send a direct flip it holds back (PumpDirectLocked), whichever is sooner;
	// infinity when neither can be. `serial` gets the count of the queue's changes for
	// VrrWait, `pending` whether any flip is pending at all.
	double VrrShowableAt(const Vrr::Timing& timing, uint64_t& serial, bool& pending);
	// Waits until the queue changed after `serial` or monotonic second `until`.
	void     VrrWait(uint64_t serial, double until);
	uint64_t VrrSerial() {
		Common::LockGuard lock(m_mutex);
		return m_vrr_serial;
	}
	// PumpDirectLocked from a thread that holds no lock: the vblank thread sends the direct flip that VRR
	// held back until it was due. True when it sent one.
	bool PumpDirect();
	// VRR: whether the display has shown a direct flip since the last call, which is what this vblank came for.
	bool TakeDirectVblank() {
		Common::LockGuard lock(m_mutex);
		return std::exchange(m_direct_vblank, 0.0) != 0.0;
	}

	// The PS5 kernel's queueing of a flip to the display: a reserved request whose buffer is a
	// directly shown display buffer goes to the display now (at the EOP interrupt or the CPU submit),
	// with no GPU work. False, and nothing changed, when the request takes the Vulkan path.
	// `complete_follows`: the caller will still call Complete for it (SubmitFlipFromGpu).
	bool TryDirect(uint64_t request_id, bool complete_follows);
	// Whether the reserved EOP flip with interrupt context `ctx` goes to the display directly as things are now.
	bool GoesDirect(uint32_t ctx);
	// With frame generation on: the frame of the reserved flip becomes the title's buffer itself, if it can be, and Prepare copies nothing. The generator reads
	// it and the display shows it (Presenter::LendFrame), and it is kept from the title as a direct flip's is, until the presenter calls OnDirectIdle.
	void Lend(uint64_t request_id);
	// Native rendering has come to a WaitUntilSafeForRendering of the buffer: whether the display still reads it, or a flip
	// ahead of the wait still brings it there, so that what follows must not draw into it yet. As the buffer's label on the
	// PS5, for direct flips alone: Kyty's presenter shows a copy, and the buffer behind it is the title's again at once.
	// `flips`: contexts of the EOP flips released ahead of the wait; those whose release has not run yet count as well.
	// `passed`: the GPU is done with everything ahead of the wait. A title that flips from the CPU does so once it has seen
	// a frame done, so before that nobody knows of the flips ahead.
	// After a yes the renderer is told (ShadowWakeHeld) when it may have changed.
	bool DisplayKeeps(VideoOutConfig& cfg, int index, std::span<const uint32_t> flips, bool passed);
	// Any thread, no lock taken: false when DisplayKeeps would say no.
	[[nodiscard]] bool DisplayMayKeep(int index, std::span<const uint32_t> flips) const { return m_direct != nullptr && m_use.May(index, flips); }
	// DirectPresenter callbacks, on its event thread.
	void OnDirectComplete(uint64_t token, uint64_t msc, uint64_t ust_us, Graphics::DirectCompleteMode mode);
	void OnDirectIdle(uint64_t token);
	void OnDirectLost();
	// The vblank thread, every tick: a display that stopped answering does not hang the title.
	void DirectWatchdog(double now);

private:
	// A direct request goes Reserved -> Ready (TryDirect) -> Presenting (sent to the display) and is
	// erased at its CompleteNotify (OnDirectComplete).
	enum class RequestState { Reserved, Recording, Ready, Presenting };

	struct Request {
		uint64_t                    id;
		uint64_t                    group;
		VideoOutConfig*             cfg;
		VideoOutConfig*             master;
		uint64_t                    generation;
		int                         index;
		int64_t                     flip_arg;
		uint64_t                    submit_ptc;
		uint64_t                    submit_tsc;
		FlipRequestSource           source;
		RequestState                state;
		Graphics::Presenter::Frame* frame;
		bool                        premultiplied_alpha;
		bool                        shown; // ShowEarly presented `frame`, which is the presenter's again
		// PrepareAhead copied `frame` while the request was still reserved, or it is lent (Lend): the surface it read, or is.
		uint64_t ahead_source;
		// EOP flip reserved by SubmitEopFlip: the order in which its end-of-pipe release ran (its
		// interrupt arrived and queued the preparation); 0 while it has not run.
		uint64_t eop_order;
		int      flip_mode;
		bool     direct;      // shown by a PresentPixmap of `pixmap`, not by the Vulkan presenter
		uint32_t pixmap;
		double   direct_sent;     // monotonic seconds when it was sent to the display
		double   direct_deadline; // the watchdog's limit for its CompleteNotify
		double   submit_time = 0; // KYTY_VRR_TRACE: DirectNow when the title submitted the flip
		double   ready_time  = 0; // KYTY_VRR_TRACE: DirectNow when its frame was done (Ready)
	};
	double     m_last_shown_submit = 0, m_last_shown_ready = 0;
	double     m_vblank_due = 0, m_vblank_period = 0; // AtVblank
	Stamp::Lateness m_vblanks_late, m_flips_late;     // LogStamps
	EarlyFrame m_early; // the main port's; the vblank thread alone
	void SignalDoneLocked();
	void PublishKeptLocked(); // DisplayUse::Keep, from the requests and the display's holds
	void WakeNativeLocked();  // it may have changed what native rendering waits for (DisplayKeeps)
	// A change that may let Flip show a group: wakes a VrrWait.
	void VrrChangedLocked() {
		m_vrr_serial++;
		if (m_vrr_waiting) {
			m_vrr_cond.SignalAll();
		}
	}
	// The first group Flip can show (0: none); see Flip.
	// (`except`: a port whose flips are passed over)
	uint64_t ShowableGroupLocked(const VideoOutConfig* except = nullptr) const;
	// Flip's work for the first showable group that is not of port `except`; `port` gets the port of the group it took.
	bool FlipGroup(bool vrr, double now, const VideoOutConfig* except, const VideoOutConfig** port);
	// Whether a pending request of the buffer holds it (IsSafeForRendering).
	static bool HoldsBuffer(const Request& r, uint64_t before, uint64_t eop_mark);
	// Whether a request of r's port older than r and outside r's group is still pending.
	bool OlderPendingOnPort(const Request& r) const;
	// Whether a request of r's port older than r has not reached the display yet: one for the Vulkan
	// presenter (until Flip shows it), or a direct one not sent yet.
	bool OlderUnsentOnPort(const Request& r) const;
	// The buffer's label goes to 0 (WaitUntilSafeForRendering may pass) once it is off the screen, the
	// display no longer holds it, and no pending request other than `except_id` that shows it again
	// has written 1 (an EOP flip whose release has not run has written nothing).
	void MaybeClearLabelLocked(VideoOutConfig& cfg, int index, uint64_t except_id);
	// Sends the port's ready direct requests to the display in request order, each after every older
	// request of the port reached it; under VRR also not before it is due (the vblank thread sends it
	// then, PumpDirect). Holds cfg.mutex and m_mutex. True when it sent one.
	bool PumpDirectLocked(VideoOutConfig& cfg, double now);
	// Whether the display can take the request's buffer as the title wrote it. Holds cfg.mutex and m_mutex.
	bool TakesDirectLocked(const VideoOutConfig& cfg, const Request& r) const;
	// Flips that frame generation is to show may be lent.
	[[nodiscard]] bool Lends() const { return m_direct != nullptr && !m_lend.Dear() && m_presenter.LendsBuffers(); }
	// The display, or the presenter for it, has the request's buffer until OnDirectIdle. Holds cfg.mutex and m_mutex.
	void HoldLocked(VideoOutConfig& cfg, const Request& r, double now);
	// What Flip does when it shows a request, for a direct one: the flip status, the Flip event, the
	// label of the buffer it took off the screen. Holds its cfg.mutex and m_mutex; erases it.
	std::list<Request>::iterator CompleteDirectLocked(std::list<Request>::iterator it, double now);

	Graphics::Presenter& m_presenter;
	const uint32_t       m_width;
	const uint32_t       m_height;
	Common::Mutex        m_mutex;
	Common::CondVar      m_submit_slot_cond_var;
	Common::CondVar      m_done_cond_var;
	// KYTY_PACE_GRACE_V2: Flip waits on this for the one request still recording; Complete signals it.
	Common::CondVar      m_grace_cond_var;
	bool                 m_grace_waiting = false;
	// When the last eight fixed-refresh flips were shown (FlipLogMs), oldest at m_grace_next; 0 = not a run.
	std::array<double, 8> m_grace_shown {};
	size_t               m_grace_next = 0;
	std::list<Request>   m_requests;
	std::list<Request>   m_cpu_requests;
	std::list<Request>   m_cancelled_requests;
	bool                 m_gpu_waiting     = false;
	bool                 m_native_waiting  = false; // native rendering holds work back until the display lets a buffer go (DisplayKeeps)
	bool                 m_cpu_flips       = true;  // the main port's last flip request came from the CPU; before the first one it may
	DisplayUse           m_use;
	LendWatch            m_lend;
	uint64_t             m_asked_request   = 0; // the newest one behind which the title's GPU asked for a buffer (DisplayMayKeep); 0: it never has
	uint64_t             m_next_request_id = 1;
	uint64_t             m_eop_order       = 0;
	Common::CondVar      m_vrr_cond;
	uint64_t             m_vrr_serial  = 0;
	bool                 m_vrr_waiting = false;

	struct DirectToken {
		VideoOutConfig* cfg;
		int             index;
	};
	Graphics::DirectPresenter* m_direct = nullptr;
	// GPU thread only: the frame PrepareAhead copied, for DrawAhead.
	Graphics::Presenter::Frame* m_ahead_draw = nullptr;
	// Every PresentPixmap until its IdleNotify: which buffer the display holds for it.
	std::unordered_map<uint64_t, DirectToken> m_direct_tokens;
	// Direct requests from SubmitFlipFromGpu, whose caller still calls Complete.
	std::unordered_set<uint64_t> m_direct_noop_completes;
	// Ports other than the main one that have a frame on screen: Kyty's presenter composes them.
	std::unordered_set<const VideoOutConfig*> m_side_shown;
	double   m_direct_vblank = 0; // when the display last said it shows a direct flip, for a VRR vblank to follow; 0: none new
	uint32_t m_copy_streak   = 0;
	bool     m_direct_off    = false; // no new direct requests this session
	bool     m_direct_failed = false; // nothing more is sent; what was sent completes as skipped
	uint64_t m_direct_skips  = 0;
};

struct VideoOutDriver::Impl {
public:
	static constexpr std::array VIDEO_OUT_BUSES {VIDEO_OUT_BUS_TYPE_MAIN,
	                                             VIDEO_OUT_BUS_TYPE_OVERLAY, VIDEO_OUT_BUS_TYPE_SUB,
	                                             VIDEO_OUT_BUS_TYPE_HMD2_MAIN};
	static constexpr int VIDEO_OUT_NUM_MAX = VIDEO_OUT_BUSES.size() + 1;

	Impl(uint32_t width, uint32_t height, Graphics::Presenter& presenter)
	    : width(width), height(height), m_renderer(presenter.Renderer()), m_presenter(presenter),
	      m_flip_queue(presenter, width, height) {
		EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
		RegisterDirectCallbacks();
		Vrr::Start();
		m_present_thread = std::jthread([this](std::stop_token token) { PresentThread(token); });
	}
	~Impl();
	KYTY_CLASS_NO_COPY(Impl);

	int             Open(int bus_type, int index);
	bool            Close(int handle);
	VideoOutConfig* Get(int handle);
	int             SetFlipMaster(int slave_handle, int master_handle);
	int             ClearFlipMaster(int slave_handle);
	// The labels are members of the fixed port array, so finding one needs no lock.
	bool FindLabel(uint64_t addr, int& handle, int& index) const;

	FlipQueue&               GetFlipQueue() { return m_flip_queue; }
	Graphics::RenderContext& Renderer() const noexcept { return m_renderer; }
	Graphics::Presenter&     GetPresenter() const noexcept { return m_presenter; }
	bool                     IsHdrSupported() const noexcept { return m_presenter.IsHdrSupported(); }

	void VblankBegin();
	void VblankEnd(double due, double period);
	// The present thread, once a vblank: a change of what titles are told of VRR (Vrr::TitleSees) sends its event on every open port.
	void TellVrrChange();
	void PresentThread(std::stop_token token);
	// VRR: waits for the vblank after one at monotonic second `last_vblank` (Vrr::NextVblank) and
	// returns its time; `for_flip` tells whether it comes for a flip rather than one period after the last.
	// Returns when the vblank came (now); `scheduled` is when it was due.
	double VrrWaitForVblank(std::stop_token& token, double last_vblank, bool& for_flip, double& scheduled);

	const uint32_t width; // The output size of every port.
	const uint32_t height;

private:
	void RegisterDirectCallbacks();
	// Direct presentation's vblank-thread work: the watchdog and the swapchain's release.
	void MaintainDirect();
	// Before Kyty's presenter draws the system overlay over its last frame (see the definition).
	bool OverlayFrameReady();
	[[nodiscard]] bool IsOpenedLocked(int handle) const {
		return handle > 0 && handle < VIDEO_OUT_NUM_MAX && m_video_out_ctx[handle].opened;
	}

	Common::Mutex            m_mutex;
	VideoOutConfig           m_video_out_ctx[VIDEO_OUT_NUM_MAX];
	Graphics::RenderContext& m_renderer;
	Graphics::Presenter&     m_presenter;
	FlipQueue                m_flip_queue;
	// The overlay's copy of a directly shown buffer (OverlayFrameReady), all on the vblank thread but
	// the hand-over: for which direct flip of the main port it was asked and when, the copy the GPU
	// thread's completion hands over, which one is the presenter's main layer, and over which one the
	// overlay was presented.
	struct OverlayCopy {
		Common::Mutex               mutex;
		uint64_t                    serial = 0;
		Graphics::Presenter::Frame* frame  = nullptr;
	};
	uint64_t                     m_overlay_asked_serial = 0;
	double                       m_overlay_asked_time   = 0;
	std::shared_ptr<OverlayCopy> m_overlay_copy         = std::make_shared<OverlayCopy>();
	uint64_t                     m_overlay_ready_serial = 0;
	uint64_t                     m_overlay_shown_serial = 0;
	uint64_t                     m_vrr_skip_serial      = ~uint64_t {0}; // see VrrWaitForVblank
	bool                         m_vrr_told             = false;         // see TellVrrChange
	std::jthread             m_present_thread;
};

static std::unique_ptr<VideoOutDriver> g_video_out_driver;

static VideoOutDriver::Impl& DriverState() {
	EXIT_IF(g_video_out_driver == nullptr);
	return g_video_out_driver->State();
}

static uintptr_t VideoOutEventId(VideoOutEventKind kind) {
	return static_cast<uintptr_t>(kind);
}

static VideoOutEventQueues& VideoOutEventQueuesFor(VideoOutEventState& state,
                                                   VideoOutEventKind   kind) {
	switch (kind) {
		case VideoOutEventKind::Flip: return state.flip;
		case VideoOutEventKind::Vblank: return state.vblank;
		case VideoOutEventKind::PreVblankStart: return state.pre_vblank;
		case VideoOutEventKind::OutputMode: return state.output_mode;
		case VideoOutEventKind::VrrStatus: return state.vrr_status;
	}
	EXIT("unsupported video-out event kind\n");
	return state.flip;
}

static intptr_t MakeVideoOutEventData(intptr_t current_data, void* trigger_data) {
	const uint64_t old_data = static_cast<uint64_t>(current_data);
	uint64_t       counter  = (old_data >> 12u) & 0xfu;
	if (counter != 0xfu) {
		counter++;
	}

	const uint64_t time    = LibKernel::KernelReadTsc() & 0xfffu;
	const uint64_t payload = static_cast<uint64_t>(reinterpret_cast<intptr_t>(trigger_data));

	return static_cast<intptr_t>(time | (counter << 12u) |
	                             ((payload & 0x0000ffffffffffffULL) << 16u));
}

static void ResetVideoOutEvent(EventQueue::KernelEqueueEvent* event) {
	EXIT_IF(event == nullptr);
	event->triggered    = false;
	event->event.fflags = 0;
	event->event.data   = 0;
}

static void TriggerVideoOutEvent(EventQueue::KernelEqueueEvent* event, void* trigger_data) {
	EXIT_IF(event == nullptr);

	// One event counts every occurrence until it is delivered.
	event->event.fflags = std::min(event->event.fflags + 1u, 0xfu);
	event->event.data   = MakeVideoOutEventData(event->event.data, trigger_data);
	event->triggered    = true;
}

static void RemoveVideoOutEventQueue(EventQueue::KernelEqueue       eq,
                                     EventQueue::KernelEqueueEvent* event) {
	if (event == nullptr || event->filter.data == nullptr) {
		return;
	}

	auto* registration = static_cast<VideoOutEventRegistration*>(event->filter.data);
	auto  state        = registration->state;
	if (registration->handle != eq || !state) {
		return;
	}
	auto&             queues = VideoOutEventQueuesFor(*state, registration->kind);
	Common::LockGuard lock(state->mutex);
	const auto        entry =
	    std::find_if(queues.begin(), queues.end(), [registration](const auto& candidate) {
		    return candidate.get() == registration;
	    });
	if (entry != queues.end()) {
		queues.erase(entry);
	}
}

static void TriggerVideoOutEvents(VideoOutConfig& video_out, VideoOutEventKind kind,
                                  void* trigger_data) {
	VideoOutEventQueues queues;
	{
		Common::LockGuard lock(video_out.events->mutex);
		queues = VideoOutEventQueuesFor(*video_out.events, kind);
	}
	static const bool log = [] {
		const char* v = std::getenv("KYTY_LOG_FLIPS");
		return v != nullptr && v[0] == '1';
	}();
	if (log && !queues.empty()) {
		struct timespec ts {};
		clock_gettime(CLOCK_MONOTONIC, &ts);
		std::fprintf(stderr, "vo [%.2f] event %d data %" PRIu64 " queues %zu\n",
		             static_cast<double>(ts.tv_sec) * 1e3 + static_cast<double>(ts.tv_nsec) * 1e-6, static_cast<int>(kind),
		             static_cast<uint64_t>(reinterpret_cast<uintptr_t>(trigger_data)), queues.size());
	}
	for (const auto& registration: queues) {
		const auto result =
		    EventQueue::KernelTriggerEvent(registration->handle, VideoOutEventId(kind),
		                                   EventQueue::KERNEL_EVFILT_VIDEO_OUT, trigger_data);
		EXIT_NOT_IMPLEMENTED(result != OK && result != LibKernel::KERNEL_ERROR_EBADF &&
		                     result != LibKernel::KERNEL_ERROR_ENOENT);
	}
}

static void DeleteVideoOutEvents(const VideoOutEventQueues& queues, VideoOutEventKind kind) {
	for (const auto& registration: queues) {
		const auto result = EventQueue::KernelDeleteEvent(
		    registration->handle, VideoOutEventId(kind), EventQueue::KERNEL_EVFILT_VIDEO_OUT);
		EXIT_NOT_IMPLEMENTED(result != OK && result != LibKernel::KERNEL_ERROR_EBADF &&
		                     result != LibKernel::KERNEL_ERROR_ENOENT);
	}
}

static int RegisterVideoOutEvent(int handle, EventQueue::KernelEqueue eq, VideoOutEventKind kind,
                                 void* udata) {
	auto* video_out = DriverState().Get(handle);
	if (video_out == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}

	Common::LockGuard lock(video_out->mutex);
	if (!video_out->opened) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}
	if (kind == VideoOutEventKind::OutputMode) {
		LOGF("\t eq     = 0x%016" PRIx64 "\n"
		     "\t handle = %d\n"
		     "\t udata  = 0x%016" PRIx64 "\n",
		     static_cast<uint64_t>(eq), handle, reinterpret_cast<uint64_t>(udata));
	}
	if (eq == EventQueue::KERNEL_EQUEUE_INVALID) {
		return VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
	}
	if (!EventQueue::KernelPinEqueue(eq)) {
		return VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
	}
	auto        event_state         = video_out->events;
	auto&       queues              = VideoOutEventQueuesFor(*event_state, kind);
	// A PS5 (11.60, two runs) sends no output mode event at first. Kept here: a title that waits for the first one would wait for good.
	const bool  initially_triggered = kind == VideoOutEventKind::OutputMode;
	void* const initial_trigger_data =
	    initially_triggered ? reinterpret_cast<void*>(video_out->output_mode) : nullptr;

	EventQueue::KernelEqueueEvent event {};
	event.triggered    = initially_triggered;
	event.event.ident  = VideoOutEventId(kind);
	event.event.filter = EventQueue::KERNEL_EVFILT_VIDEO_OUT;
	event.event.udata  = udata;
	event.event.fflags = initially_triggered ? 1u : 0u;
	event.event.data   = initially_triggered ? MakeVideoOutEventData(0, initial_trigger_data) : 0;
	event.filter.delete_event_func = RemoveVideoOutEventQueue;
	event.filter.reset_func        = ResetVideoOutEvent;
	event.filter.trigger_func      = TriggerVideoOutEvent;

	VideoOutEventRegistrationRef registration;
	bool                         add_queue = false;
	{
		Common::LockGuard event_lock(event_state->mutex);
		const auto        existing =
		    std::find_if(queues.begin(), queues.end(),
			             [eq](const auto& candidate) { return candidate->handle == eq; });
		if (existing != queues.end()) {
			registration = *existing;
		} else {
			registration = std::make_shared<VideoOutEventRegistration>(
			    VideoOutEventRegistration {.handle = eq, .state = event_state, .kind = kind});
			queues.push_back(registration);
			add_queue = true;
		}
	}
	event.filter.data  = registration.get();
	event.filter.owner = registration;
	const int result   = EventQueue::KernelAddEvent(eq, event);
	if (result != OK && add_queue) {
		Common::LockGuard event_lock(event_state->mutex);
		const auto        added = std::find(queues.begin(), queues.end(), registration);
		if (added != queues.end()) {
			queues.erase(added);
		}
	}
	return result == LibKernel::KERNEL_ERROR_EBADF ? VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE : result;
}

static int DeleteVideoOutEvent(int handle, EventQueue::KernelEqueue eq, VideoOutEventKind kind) {
	auto* video_out = DriverState().Get(handle);
	if (video_out == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}
	Common::LockGuard lock(video_out->mutex);
	if (!video_out->opened) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}
	if (!EventQueue::KernelPinEqueue(eq)) {
		return VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
	}
	const int result = EventQueue::KernelDeleteEvent(eq, VideoOutEventId(kind),
	                                                 EventQueue::KERNEL_EVFILT_VIDEO_OUT);
	if (result == LibKernel::KERNEL_ERROR_EBADF) {
		return VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
	}
	return result == LibKernel::KERNEL_ERROR_ENOENT ? OK : result;
}

// KYTY_FLIP_RATE=0|1|2|40 overrides the title's rate (0: a flip at every vblank, 1: every second, 2: every third; 40: 25 ms, Vrr::CAP_40);
// anything else leaves the title's own. A title that caps itself at 30 fps (rate 1) on a host with room for more then
// flips up to the vblank frequency; a title whose own timing follows its frame rate may then run fast. The in-game
// menu (Upscaling page) switches it while the game runs: VideoOutSetFlipRateOverride.
static std::atomic<int> g_flip_rate_override {[] {
	const char* v = std::getenv("KYTY_FLIP_RATE");
	if (v != nullptr && std::string_view(v) == "40") return Vrr::CAP_40;
	return v != nullptr && v[0] >= '0' && v[0] <= '2' && v[1] == '\0' ? v[0] - '0' : -1;
}()};

// The flip rate that holds for a port, whether its title ever asks for one or not: the override, else the title's, else every vblank.
static uint32_t TitleVblankHzNow();
static uint32_t PortVblankHz(const VideoOutConfig& cfg);
static int      FlipRateOf(const VideoOutConfig& cfg) {
	const int forced = VideoOutFlipRateOverride();
	if (forced == Vrr::CAP_40) return Vrr::FlipRateOfCap(forced, PortVblankHz(cfg), Vrr::Takes40(Vrr::Active(), Vrr::DisplayHz()));
	return forced >= 0 ? forced : std::max(cfg.title_flip_rate, 0);
}

// A flip is due once FlipRateOf + 1 vblanks have passed since the last flip, so a late frame flips
// at the next vblank.
static bool IsFlipDueLocked(const VideoOutConfig& cfg) {
	const auto interval = static_cast<uint64_t>(FlipRateOf(cfg)) + 1;
	if (!cfg.on_vblank) {
		return false;
	}

	return interval <= 1 || cfg.vblank_status.count - cfg.flip_vblank >= interval;
}

// Open ports whose title set another output mode than the default one (VideoOutConfigureOutput): what gives a title a
// configured rate of 119 Hz or more (Vrr::TitleVblankHz).
static std::atomic<int> g_high_rate_ports {0};
// The flip rate the title set last (VideoOutTitleFlipRate); -1: none, or its port is closed. For the menu, which must not wait for a port.
static std::atomic<int> g_title_flip_rate {-1};

// Under the port's mutex.
static void SetOutputModeLocked(VideoOutConfig& cfg, uint64_t mode) {
	const bool was  = cfg.output_mode != VIDEO_OUT_OUTPUT_MODE_DEFAULT;
	const bool is   = mode != VIDEO_OUT_OUTPUT_MODE_DEFAULT;
	cfg.output_mode = mode;
	if (was != is) {
		g_high_rate_ports.fetch_add(is ? 1 : -1, std::memory_order_relaxed);
		if (cfg.bus == VIDEO_OUT_BUS_TYPE_HMD2_MAIN && Config::VrEnabled()) { // (else nobody has a headset, and the TV keeps its VRR)
			Vrr::SetHeadset(is);
		}
		std::fprintf(stderr, "video out: the port of bus %d %s the high-rate output mode\n", cfg.bus, is ? "takes" : "leaves");
	}
}

// KYTY_VBLANK_HIGH_RATE=always: with a rate set by hand (--vblank-frequency), every title gets it, as before;
// otherwise a configured 119 Hz or more only reaches a title that asked for it. With the display's rate (no rate set)
// it does nothing (Vrr::HighRateAlwaysApplies).
static bool HighRateAlways() {
	static const bool always = [] {
		const char* v = std::getenv("KYTY_VBLANK_HIGH_RATE");
		return v != nullptr && std::string_view(v) == "always";
	}();
	return always;
}

// The vblank rate the title gets now (Vrr::TitleVblankHz); it follows the title's output mode as it changes.
// The output's rate now: the configured one, or without one the display's (Vrr::OutputHz), which follows gamescope.
static uint32_t OutputHzNow() {
	return Vrr::OutputHz(Config::GetVblankFrequency(), Config::VblankFrequencyAuto(), Vrr::DisplayHz());
}

static uint32_t TitleVblankHzNow() {
	return Vrr::TitleVblankHz(OutputHzNow(), g_high_rate_ports.load(std::memory_order_relaxed) > 0,
	                          Vrr::HighRateAlwaysApplies(HighRateAlways(), Config::VblankFrequencyAuto()));
}

// The vblank rate of one port. A title with a headset has its port at 120 a second and the TV's at 60, and counts time
// in the TV's: PPSA01317 ran at twice its speed when both had 120. For every title, with a headset or not, and without a
// switch: a second port in the default mode beside a main port at 120 gets 60.
static uint32_t PortVblankHz(const VideoOutConfig& cfg) {
	return Vrr::TitleVblankHz(OutputHzNow(), cfg.output_mode != VIDEO_OUT_OUTPUT_MODE_DEFAULT,
	                          Vrr::HighRateAlwaysApplies(HighRateAlways(), Config::VblankFrequencyAuto()));
}

// The timing of VRR vblanks now: the output mode's period and the display's highest refresh.
// KYTY_VRR_ANCHOR (read once). Under VRR the vblank thread times the next vblank (Vrr::NextVblank) and a port's
// next flip (Vrr::FlipDue, from vrr_flip_time) from the previous ones. Unset: from the time the thread woke for them,
// as before, so its wake-up lateness (Linux's default timer slack is 50 us) adds to every period and 60 vblanks a
// second come at ~59.8. =1: from the time they were due, when the thread woke less than kVrrAnchorMax after that; a
// later vblank (a frame that came late, a preempted thread) still counts from when it came. =0 or =1: every 600 VRR
// vblanks one line with how late the thread woke (mean, max, count over kVrrAnchorMax) and how many were anchored.
static int VrrAnchorMode() {
	static const int mode = [] {
		const char* v = std::getenv("KYTY_VRR_ANCHOR");
		return v != nullptr && (v[0] == '0' || v[0] == '1') && v[1] == '\0' ? v[0] - '0' : -1;
	}();
	return mode;
}
constexpr double kVrrAnchorMax = 0.0005;

static Vrr::Timing VrrTimingNow() {
	auto timing = Vrr::MakeTiming(TitleVblankHzNow(), Vrr::PictureHz());
	timing.cap  = VideoOutFlipRateOverride() == Vrr::CAP_40 ? Vrr::CAP_40_FRAME : 0.0;
	return timing;
}

// With VRR the flip rate counts time, not vblanks, which then come with the frames
// (Vrr::FlipDue): in vblanks of the port's own rate, where `timing` has the fastest port's.
static double VrrFlipDue(const VideoOutConfig& cfg, Vrr::Timing timing) {
	timing.period = 1.0 / static_cast<double>(PortVblankHz(cfg));
	return Vrr::FlipDue(cfg.vrr_flip_time, FlipRateOf(cfg), timing);
}

// A tenth of a millisecond of slack covers the clock reads between the vblank thread's wait and this check.
static bool IsFlipDueLocked(const VideoOutConfig& cfg, double now, const Vrr::Timing& timing) {
	return now + 1e-4 >= VrrFlipDue(cfg, timing);
}

static bool IsValidBufferIndex(int index) {
	return index >= VIDEO_OUT_BUFFER_INDEX_BLACK && index < VIDEO_OUT_BUFFER_NUM_MAX;
}

static bool IsSpecialBufferIndex(int index) {
	return index == VIDEO_OUT_BUFFER_INDEX_BLANK || index == VIDEO_OUT_BUFFER_INDEX_BLACK;
}

static bool IsValidFlipMode(int mode) {
	return (mode >= VIDEO_OUT_FLIP_MODE_VSYNC && mode <= VIDEO_OUT_FLIP_MODE_VSYNC_MULTI) ||
	       mode == VIDEO_OUT_FLIP_MODE_SLAVE || mode == VIDEO_OUT_FLIP_MODE_MASTER;
}

// The end-of-pipe interrupt context of an EOP flip request (sceVideoOutSubmitEopFlip). Bit 27 marks a
// kernel context as the PS5 kernel's do, so the interrupt goes to VideoOut and not to the title's
// event queues (RenderContext::TriggerInterrupt). Bits 8..13 stay 0, so libSceAgc's flip marker
// decodes it with p = 0. At most 16 requests per port are pending, so the low byte of the request id
// tells them apart.
constexpr uint32_t VIDEO_OUT_EOP_FLIP_CONTEXT = 0x08000000u;

static uint32_t EopFlipContext(uint64_t request_id) {
	return VIDEO_OUT_EOP_FLIP_CONTEXT | static_cast<uint32_t>(request_id & 0xffu);
}

// Set once the headset port shows eye images. The window then shows them instead of the main port,
// so the picture is visible without a headset.
static std::atomic<bool> g_headset_mirror {false};
// The TV shows the headset's picture and the main port's flips are hidden. Only in VR mode: a title may leave it and keep the port.
static bool HeadsetOnTv() {
	return g_headset_mirror.load(std::memory_order_relaxed) && Hmd2::InVrMode();
}

// Display buffers that stop being shown directly: their pixmaps go, and their carves stop being
// registered display buffers (the VRAM BO and the guest mapping stay; GemBacking reuses a carve when
// the range is registered again). Called without VideoOut locks: freeing a pixmap talks to the X
// server, and the carve's release takes GemBacking's lock, which no VideoOut lock may be held under.
static void ReleaseDirectSlots(Graphics::Presenter& presenter, Graphics::DirectPresenter* direct, std::span<const DirectSlot> slots) {
	for (const auto& slot: slots) {
		if (slot.pixmap != 0 && direct != nullptr) {
			direct->RemoveBuffer(slot.pixmap);
			presenter.ForgetLent(slot.pixmap);
		}
		if (slot.size != 0) {
			Graphics::NativeGpu::ShadowReleaseDisplayBuffer(slot.address, slot.size);
		}
		for (const auto& r: slot.import_carves) {
			if (r.size != 0) {
				Graphics::NativeGpu::ShadowReleaseDisplayBuffer(r.address, r.size);
			}
		}
	}
}

static int ReserveFlipRequest(VideoOutDriver::Impl& driver, int handle, int index, int flip_mode,
                              int64_t flip_arg, FlipRequestSource source, uint64_t& request_id,
                              size_t capacity = VIDEO_OUT_FLIP_QUEUE_CAPACITY) {
	auto* video_out = driver.Get(handle);
	if (video_out == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}
	if (!IsValidFlipMode(flip_mode)) {
		return VIDEO_OUT_ERROR_INVALID_FLIP_MODE;
	}
	if (!IsValidBufferIndex(index)) {
		return VIDEO_OUT_ERROR_INVALID_INDEX;
	}

	Common::LockGuard lock(video_out->mutex);
	if ((video_out->master != nullptr) != (flip_mode == VIDEO_OUT_FLIP_MODE_SLAVE) ||
	    (video_out->slave_count != 0) != (flip_mode == VIDEO_OUT_FLIP_MODE_MASTER)) {
		return VIDEO_OUT_ERROR_INVALID_FLIP_MODE;
	}
	// The headset port can flip before its reprojection buffers are registered; those show blank.
	if (!video_out->opened ||
	    (!IsSpecialBufferIndex(index) && !video_out->buffers[index].Occupied() &&
	     video_out->bus != VIDEO_OUT_BUS_TYPE_HMD2_MAIN)) {
		return VIDEO_OUT_ERROR_INVALID_INDEX;
	}
	if (!driver.GetFlipQueue().Reserve(*video_out, index, flip_mode, flip_arg, source, request_id, capacity)) {
		return VIDEO_OUT_ERROR_FLIP_QUEUE_FULL;
	}
	return OK;
}

// Native rendering (KYTY_NATIVE_GPU_DISPLAY_COPY): the presenter takes the buffer from a plain copy that a pass on the
// GPU fills right before each flip (ShadowAddDisplayCopy), so a buffer registered with DCC stays as the title made
// it. Called before the buffer's first ImageInfo, which is where the buffer would lose its DCC otherwise.
static void AddNativeDisplayCopy(const BufferAttributeGroup& group, const VideoOutBuffer& buffer, const uint64_t* label) {
	const int  mode       = Graphics::NativeGpu::DisplayCopyMode();
	const bool compressed = group.category == VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_COMPRESSED && buffer.metadata_address != 0;
	if (mode == 0 || (mode == 2 && !compressed)) {
		return;
	}
	Graphics::VideoOutPixelFormatInfo format {};
	if (!Graphics::DecodeVideoOutPixelFormat(group.attribute.pixel_format, format)) {
		return;
	}
	Graphics::NativeGpu::NativeDisplaySurface s {};
	// The channels as they lie in memory, so the copy is exact: sRGB is read and written as UNORM.
	switch (format.guest_format) {
		case Graphics::Prospero::BufferFormat::k8_8_8_8Srgb: s.format = static_cast<uint32_t>(Graphics::Prospero::BufferFormat::k8_8_8_8UNorm); break;
		case Graphics::Prospero::BufferFormat::k10_10_10_2UNorm:
		case Graphics::Prospero::BufferFormat::k16_16_16_16Float: s.format = static_cast<uint32_t>(format.guest_format); break;
		default: return;
	}
	// The buffer's footprint is that of the same buffer registered without DCC.
	BufferAttributeGroup plain_group                   = group;
	plain_group.category                               = VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_UNCOMPRESSED;
	plain_group.attribute.dcc_control                  = 0;
	plain_group.attribute.dcc_cb_register_clear_color = 0;
	VideoOutBuffer plain_buffer                        = buffer;
	plain_buffer.metadata_address                      = 0;
	const auto info                                    = plain_group.ImageInfo(plain_buffer);
	s.address                                          = buffer.data_address;
	s.size                                             = info.data.size;
	s.label                                            = reinterpret_cast<uint64_t>(label);
	s.width                                            = group.attribute.width;
	s.height                                           = group.attribute.height;
	s.tile_mode                                        = static_cast<uint32_t>(info.tile_mode);
	if (compressed) {
		Graphics::TileSizeAlign meta {};
		if (!Graphics::TileGetDccSize(group.attribute.width, group.attribute.height, 1, format.bytes_per_element, 1, info.tile_mode, meta)) {
			return;
		}
		s.metadata      = buffer.metadata_address;
		s.metadata_size = meta.size;
	}
	// One plain buffer per video-out buffer, kept for the process: its other registrations (a title registers one
	// buffer under several indices, with different formats) and a later one with the same footprint share it.
	struct Plain {
		uint64_t address = 0;
		uint64_t size    = 0;
		uint64_t release = 0; // KYTY_PRESENT_DCC_IMPORT=3: NativeDisplaySurface::plain_release / plain_size
		uint64_t blocks  = 0;
	};
	static std::mutex                          mutex;
	static std::unordered_map<uint64_t, Plain> plains;
	std::lock_guard<std::mutex>                lock(mutex);
	auto&                                      plain = plains[s.address];
	// KYTY_PRESENT_DCC_IMPORT=3: inside whole GEM blocks of the backing that hold nothing else, so that giving them back
	// frees all the memory the buffer made resident. Blocks are cut by backing offset, and runtime memory's VA and
	// backing offset differ by a multiple of 16 KiB only, while the buffer needs a 64 KiB aligned VA: the allocation
	// is the buffer rounded up to blocks plus two blocks, so that the whole blocks inside it hold the aligned buffer.
	// When the backing offset is not known, nothing is given back. The two extra blocks are VA only: nothing touches
	// them, so they never become resident.
	const bool     whole = Graphics::NativeGpu::DccImportFreesPlain() && compressed;
	const uint64_t block = Graphics::NativeGpu::ShadowGemBlockSize();
	if (plain.size != s.size) {
		constexpr uint64_t align = 65536;
		const uint64_t     span  = whole ? ((s.size + block - 1u) & ~(block - 1u)) + 2u * block : s.size + align;
		const uint64_t     base  = LibKernel::Memory::AllocateRuntimeMemory(0, span, Common::VirtualMemory::Mode::ReadWrite,
		                                                                     "video_out_plain");
		if (base == 0) {
			return;
		}
		uint64_t start   = (base + align - 1u) & ~(align - 1u);
		uint64_t release = 0;
		uint64_t blocks  = 0;
		uint64_t offset  = 0;
		if (whole && Graphics::NativeGpu::ShadowBackingOffsetOf(base, &offset)) {
			const uint64_t first  = base + ((block - (offset % block)) % block); // the first block boundary of the backing
			const uint64_t inside = (base + span - first) / block * block;     // whole blocks from there
			const uint64_t at     = (first + align - 1u) & ~(align - 1u);
			if (at + s.size <= first + inside) {
				start   = at;
				release = first;
				blocks  = inside;
			}
		}
		if (whole) {
			std::fprintf(stderr, "video out: KYTY_PRESENT_DCC_IMPORT=3: plain copy at 0x%llx (allocation 0x%llx +0x%llx, backing offset "
			             "0x%llx): %s 0x%llx +0x%llx\n", static_cast<unsigned long long>(start), static_cast<unsigned long long>(base),
			             static_cast<unsigned long long>(span), static_cast<unsigned long long>(offset),
			             blocks != 0 ? "given back later as blocks" : "nothing to give back,", static_cast<unsigned long long>(release),
			             static_cast<unsigned long long>(blocks));
		}
		plain = {start, s.size, release, blocks};
	}
	s.plain         = plain.address;
	s.plain_release = whole ? plain.release : 0;
	s.plain_size    = whole ? plain.blocks : 0;
	(void)Graphics::NativeGpu::ShadowAddDisplayCopy(s);
}

// The size of one texture's part in a headset picture's plain copy. Foveated eyes are spread out, at the size the headset
// asks for; without a headset, and for all others, it is the texture's.
static vk::Extent2D HeadsetEyeSize(const Hmd2::ReprojectionPicture& picture) {
	if (picture.spread != nullptr) {
		if (const auto wanted = Vr::OpenXrEyeSize(); wanted.width != 0 && wanted.height != 0) {
			return wanted;
		}
	}
	return {picture.width, picture.height};
}

// The attributes of a headset picture's plain copy: its textures side by side.
static VideoOutBufferAttribute2 HeadsetAttribute(const Hmd2::ReprojectionPicture& picture) {
	const auto               eye = HeadsetEyeSize(picture);
	VideoOutBufferAttribute2 attribute {};
	attribute.pixel_format = picture.pixel_format;
	attribute.width        = eye.width * picture.count;
	attribute.height       = eye.height;
	return attribute;
}

// The plain copies of headset pictures (ComposeHeadsetPicture), one per buffer index and kept: the presenter may still
// read the copy of the flip before.
struct HeadsetPlain {
	uint64_t address = 0;
	uint64_t size    = 0;
};
static std::mutex                                         g_headset_plain_mutex;
static std::array<HeadsetPlain, VIDEO_OUT_BUFFER_NUM_MAX> g_headset_plains;

// Behind the pixels: where each column and row of the eyes comes from in their textures (NativeEyePicture::map), and the room for that.
static uint64_t HeadsetMapRoom(const Hmd2::ReprojectionPicture& picture) {
	const auto eye = HeadsetEyeSize(picture);
	return sizeof(float) * (eye.width + eye.height) * picture.count;
}
static uint64_t HeadsetMapSize(const Hmd2::ReprojectionPicture& picture) {
	return picture.spread != nullptr ? HeadsetMapRoom(picture) : 0;
}

// The bytes a picture's plain copy takes, without its map; 0 for a picture that cannot be shown.
static uint64_t HeadsetPixelsSize(const Hmd2::ReprojectionPicture& picture) {
	Graphics::VideoOutPixelFormatInfo format {};
	if (picture.count == 0 || !Graphics::DecodeVideoOutPixelFormat(picture.pixel_format, format)) {
		return 0;
	}
	Graphics::TileSizeAlign size {};
	const auto eye = HeadsetEyeSize(picture);
	Graphics::TileGetTextureTotalSize(format.guest_format, eye.width * picture.count, eye.height, 1, 1,
	                                  Graphics::Prospero::TileMode::kRenderTarget, false, size);
	return size.size;
}

// Makes room for a picture of buffer `index`. On the title's thread, at registration and when it describes a flip: an
// allocation waits for the title's other memory calls, and one of those (an unmap) can wait for the GPU thread, which
// makes the copies. Not under g_headset_plain_mutex for the same reason. A copy only grows, and what it had is not given
// back (the GPU may still use it, and nobody counts by whom). A title's first registration is as large as its eyes, so with
// the room for the map from the start that is not expected; if it happens, by half at least, so that all a buffer has
// outgrown stays below twice what it has.
static void ReserveHeadsetPlain(int index, const Hmd2::ReprojectionPicture& picture) {
	constexpr uint64_t align = 65536;
	uint64_t           size  = HeadsetPixelsSize(picture) + HeadsetMapRoom(picture);
	if (picture.spread_from && picture.spread == nullptr) {
		// Whether its tables can be used is only known at the flip: room for both sizes.
		static const auto any    = std::make_shared<const Hmd2::SpreadTables>();
		auto              spread = picture;
		spread.spread            = any;
		size                     = std::max(size, HeadsetPixelsSize(spread) + HeadsetMapRoom(spread));
	}
	auto& plain = g_headset_plains[static_cast<size_t>(index)];
	{
		std::lock_guard<std::mutex> lock(g_headset_plain_mutex);
		if (plain.size >= size) {
			return;
		}
		if (plain.size != 0) {
			std::fprintf(stderr, "video out: headset picture: the plain copy of buffer %d grows, %llu MiB stay unused\n", index, static_cast<unsigned long long>(plain.size >> 20u));
			size = std::max(size, plain.size + plain.size / 2);
		}
	}
	const uint64_t base = LibKernel::Memory::AllocateRuntimeMemory(0, size + align, Common::VirtualMemory::Mode::ReadWrite, "headset_plain");
	std::lock_guard<std::mutex> lock(g_headset_plain_mutex);
	if (base != 0 && plain.size < size) {
		plain = {(base + align - 1u) & ~(align - 1u), size};
	}
}

void ReserveHeadsetPicture(int index, const Hmd2::ReprojectionPicture& picture) {
	if (g_video_out_driver != nullptr && index >= 0 && index < VIDEO_OUT_BUFFER_NUM_MAX) {
		ReserveHeadsetPlain(index, picture);
	}
}

// The picture of a headset flip as plain pixels, both eyes in one image: `info` describes it. The title's textures stay as
// they are, with their DCC, and are read as it describes them (NativeGpu::ShadowCopyEyes), as the console's reprojection
// reads them. False when the picture cannot be made, with the reason in the log.
static bool ComposeHeadsetPicture(int index, const Hmd2::ReprojectionPicture& picture, Graphics::ImageInfo& info) {
	const char*                 why = nullptr;
	std::lock_guard<std::mutex> lock(g_headset_plain_mutex);
	const auto&                 plain = g_headset_plains[static_cast<size_t>(index)];
	const uint64_t              pixels = HeadsetPixelsSize(picture);
	if (pixels == 0) {
		why = "the title described none that can be shown";
	} else if (plain.size < pixels + HeadsetMapSize(picture)) {
		why = "no memory for its plain copy";
	}
	if (why == nullptr) {
		const BufferAttributeGroup group {.attribute = HeadsetAttribute(picture), .occupied = true};
		info = group.ImageInfo({.group_index = 0, .data_address = plain.address});
		// The channels as they lie in memory: sRGB is read and written as UNORM.
		const uint32_t format = static_cast<uint32_t>(info.guest_format == Graphics::Prospero::BufferFormat::k8_8_8_8Srgb
		                                                  ? Graphics::Prospero::BufferFormat::k8_8_8_8UNorm
		                                                  : info.guest_format);
		auto textures = picture.textures;
		for (auto& t: textures) {
			t[1] = (t[1] & ~(0x1ffu << 20u)) | (format << 20u);
		}
		Graphics::NativeGpu::NativeEyePicture eyes {};
		eyes.eyes            = std::span(textures).first(picture.count);
		eyes.width           = info.extent.width / picture.count;
		std::vector<float> map;
		if (picture.spread != nullptr) {
			const size_t w = eyes.width, h = info.extent.height;
			map.resize((w + h) * picture.count);
			for (size_t eye = 0; eye < picture.count; eye++) {
				const auto part = std::span(map).subspan((w + h) * eye, w + h);
				Hmd2::ResampleSpreadTable(picture.spread->columns[eye], part.first(w));
				Hmd2::ResampleSpreadTable(picture.spread->rows[eye], part.subspan(w));
			}
			eyes.map    = map;
			eyes.map_at = plain.address + pixels;
		}
		eyes.plain.plain     = plain.address;
		eyes.plain.size      = plain.size; // (all of it is made resident at the first flip, whatever that shows)
		eyes.plain.width     = info.extent.width;
		eyes.plain.height    = info.extent.height;
		eyes.plain.format    = format;
		eyes.plain.tile_mode = static_cast<uint32_t>(info.tile_mode);
		why                  = Graphics::NativeGpu::ShadowCopyEyes(eyes);
	}
	// Said at each change of what is shown, at most 64 times a run.
	static std::string told;
	static int         tells = 0;
	const std::string  now   = why != nullptr ? fmt::format("black: {}", why)
	                                          : fmt::format("{} texture(s) of {}x{}, {}, format 0x{:016x}{}", picture.count, picture.width, picture.height,
	                                                        picture.stereo ? "both eyes" : "flat", picture.pixel_format,
	                                                        picture.spread != nullptr ? fmt::format(", spread out to {}x{} an eye", info.extent.width / picture.count, info.extent.height) : "");
	if (now != told && tells < 64) {
		told = now;
		tells++;
		std::fprintf(stderr, "video out: headset picture: %s\n", now.c_str());
	}
	return why == nullptr;
}

Graphics::ImageInfo BufferAttributeGroup::ImageInfo(const VideoOutBuffer& buffer) const {
	auto compression = Graphics::ClassifyVideoOutCompression(
	    category == VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_COMPRESSED, buffer.metadata_address,
	    attribute.dcc_control, attribute.dcc_cb_register_clear_color);
	if (attribute.reserved0 != 0 || attribute.aspect_ratio != 0 || attribute.width == 0 ||
	    attribute.height == 0 || attribute.width > 16384 || attribute.height > 16384 ||
	    attribute.pitch_in_pixel != 0 ||
	    (attribute.option & ~(VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_STRICT_COLORIMETRY |
	                          VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_ALPHA_PREMULTIPLIED)) != 0 ||
	    attribute.tiling_mode != 0 || attribute.pad0 != 0 || attribute.reserved1[0] != 0 ||
	    attribute.reserved1[1] != 0 || attribute.reserved1[2] != 0 || buffer.data_address == 0 ||
	    compression == Graphics::VideoOutCompression::Unsupported) {
		EXIT("unsupported or invalid video-out surface attributes\n");
	}
	Graphics::VideoOutPixelFormatInfo pixel_format {};
	if (!Graphics::DecodeVideoOutPixelFormat(attribute.pixel_format, pixel_format)) {
		EXIT("unsupported video-out pixel format: 0x%016" PRIx64 "\n", attribute.pixel_format);
	}
	const auto          tile_mode = Graphics::Prospero::TileMode::kRenderTarget;
	Graphics::ImageInfo info {};
	info.data            = {buffer.data_address, 0};
	info.pixel_format    = pixel_format.format;
	info.guest_format    = pixel_format.guest_format;
	info.type            = Graphics::Prospero::ImageType::kColor2D;
	info.extent          = {attribute.width, attribute.height, 1};
	info.resources       = {1, 1};
	info.bytes_per_block = pixel_format.bytes_per_element;
	info.samples         = 1;
	info.tile_mode       = tile_mode;
	info.bgra16          = pixel_format.bgra16;
	info.UpdateSize();
	if (info.data.size == 0 || info.tiling.block.block_size != 65536 ||
	    (buffer.data_address & 65535u) != 0) {
		EXIT("invalid video-out surface footprint or alignment\n");
	}
	NativeUpscaler::FgAddDisplayBuffer(buffer.data_address, info.data.size); // (frame generation: whose image a flip shows)
	// Natively rendered display buffers hold plain pixels (ShadowDisplayWithoutDcc).
	if (compression != Graphics::VideoOutCompression::Uncompressed &&
	    Graphics::NativeGpu::ShadowDisplayWithoutDcc(buffer.data_address, info.data.size)) {
		compression = Graphics::VideoOutCompression::Uncompressed;
	}
	if (compression != Graphics::VideoOutCompression::Uncompressed) {
		Graphics::TileSizeAlign dcc_size {};
		if (!Graphics::TileGetDccSize(attribute.width, attribute.height, 1,
		                              pixel_format.bytes_per_element, 1, tile_mode, dcc_size)) {
			EXIT("invalid video-out DCC footprint\n");
		}
		info.metadata.range       = {buffer.metadata_address, dcc_size.size};
		info.metadata.kind        = Graphics::ImageMetadataKind::Dcc;
		info.metadata.compression = compression;
	}
	if (info.data.address == 0 || info.data.size == 0 || info.extent.width == 0 || info.extent.height == 0 || info.pitch == 0 ||
	    info.bytes_per_block == 0 || !Graphics::IsSupportedVideoOutFormat(info)) {
		EXIT("unsupported normalized video-out format\n");
	}
	return info;
}

VideoOutDriver::VideoOutDriver(uint32_t width, uint32_t height, Graphics::Presenter& presenter)
    : m_impl(std::make_unique<Impl>(width, height, presenter)) {}

VideoOutDriver::~VideoOutDriver() = default;

VideoOutDriver::Impl& VideoOutDriver::State() noexcept {
	return *m_impl;
}

VideoOutDriver& VideoOutInit(uint32_t width, uint32_t height, Graphics::Presenter& presenter) {
	EXIT_IF(g_video_out_driver != nullptr);
	g_video_out_driver = std::make_unique<VideoOutDriver>(width, height, presenter);
	return *g_video_out_driver;
}

void VideoOutShutdown() {
	g_video_out_driver.reset();
}

VideoOutDriver::Impl::~Impl() {
	// No DirectPresenter callback runs into the queue from here on (SetCallbacks waits for one in
	// progress); presents still in flight are never completed, which no one waits for any more.
	if (auto* direct = m_flip_queue.Direct(); direct != nullptr) {
		direct->SetCallbacks({});
		m_presenter.SetLentBack({});
	}
	if (m_present_thread.joinable()) {
		m_present_thread.request_stop();
		m_present_thread.join();
	}
	for (int handle = 1; handle < VideoOutDriver::Impl::VIDEO_OUT_NUM_MAX; handle++) {
		if (m_video_out_ctx[handle].master != nullptr) {
			(void)Close(handle);
		}
	}
	for (int handle = 1; handle < VideoOutDriver::Impl::VIDEO_OUT_NUM_MAX; handle++) {
		(void)Close(handle);
	}
}

int VideoOutDriver::Impl::Open(int bus_type, int index) {
	const auto bus = std::find(VIDEO_OUT_BUSES.begin(), VIDEO_OUT_BUSES.end(), bus_type);
	if (bus == VIDEO_OUT_BUSES.end()) {
		return VIDEO_OUT_ERROR_INVALID_VALUE;
	}
	EXIT_NOT_IMPLEMENTED(index != 0);
	Common::LockGuard lock(m_mutex);

	const int handle = static_cast<int>(bus - VIDEO_OUT_BUSES.begin()) + 1;
	if (m_video_out_ctx[handle].opened) {
		return VIDEO_OUT_ERROR_RESOURCE_BUSY;
	}
	auto&             config = m_video_out_ctx[handle];
	Common::LockGuard config_lock(config.mutex);

	{
		Common::LockGuard event_lock(config.events->mutex);
		EXIT_IF(!config.events->flip.empty());
		EXIT_IF(!config.events->pre_vblank.empty());
		EXIT_IF(!config.events->vblank.empty());
		EXIT_IF(!config.events->output_mode.empty());
		EXIT_IF(!config.events->vrr_status.empty());
	}
	EXIT_IF(config.title_flip_rate != -1);
	for (const auto& buffer: config.buffers) {
		EXIT_IF(buffer.Occupied());
	}
	for (const auto& group: config.groups) {
		EXIT_IF(group.occupied);
	}

	config.opened = true;
	config.bus    = bus_type;
	if (++config.generation == 0) {
		EXIT("video-out port generation wrapped\n");
	}
	SetOutputModeLocked(config, VIDEO_OUT_OUTPUT_MODE_DEFAULT);
	config.flip_status               = VideoOutFlipStatus();
	config.flip_status.flipArg       = -1;
	config.flip_status.currentBuffer = -1;
	config.pre_vblanks               = 0;
	config.flip_vblank               = 0;
	config.vblank_status             = VideoOutVblankStatus();
	config.vblank_stamp = config.flip_stamp = config.waited_from = 0;
	config.vblank_given = config.flip_given = {};
	for (auto& label: config.labels) {
		std::atomic_ref<uint64_t>(label).store(0, std::memory_order_release);
	}

	return handle;
}

bool VideoOutDriver::Impl::Close(int handle) {
	std::array<DirectSlot, VIDEO_OUT_BUFFER_NUM_MAX> direct_slots {};
	const bool closed = [&] {
		Common::LockGuard lock(m_mutex);

		if (!IsOpenedLocked(handle)) {
			return false;
		}

		auto&               config = m_video_out_ctx[handle];
		VideoOutEventQueues flip_events;
		VideoOutEventQueues pre_vblank_events;
		VideoOutEventQueues vblank_events;
		VideoOutEventQueues output_mode_events;
		VideoOutEventQueues vrr_status_events;
		VideoOutConfig* master = nullptr;
		{
			Common::LockGuard config_lock(config.mutex);
			EXIT_IF(config.slave_count != 0);
			config.opened = false;
			SetOutputModeLocked(config, VIDEO_OUT_OUTPUT_MODE_DEFAULT);
			if (++config.generation == 0) {
				EXIT("video-out port generation wrapped\n");
			}
			{
				Common::LockGuard event_lock(config.events->mutex);
				flip_events        = std::move(config.events->flip);
				pre_vblank_events  = std::move(config.events->pre_vblank);
				vblank_events      = std::move(config.events->vblank);
				output_mode_events = std::move(config.events->output_mode);
				vrr_status_events  = std::move(config.events->vrr_status);
			}
			if (std::exchange(config.title_flip_rate, -1) >= 0) {
				g_title_flip_rate.store(-1, std::memory_order_relaxed);
			}
			master             = config.master;
			config.master      = nullptr;

			for (const auto& buffer: config.buffers) {
				if (buffer.Occupied() &&
				    (buffer.group_index >= VIDEO_OUT_BUFFER_ATTRIBUTE_NUM_MAX ||
				     buffer.data_address == 0 || !config.groups[buffer.group_index].occupied)) {
					EXIT("inconsistent registered video-out buffer state\n");
				}
			}
			for (auto& buffer: config.buffers) {
				if (Picture::LedgerOn() && buffer.Occupied() && config.bus == VIDEO_OUT_BUS_TYPE_MAIN) {
					Picture::TheFlipLedger().RemoveSurface(buffer.data_address);
				}
				buffer = VideoOutBuffer {};
			}
			for (auto& group: config.groups) {
				group = BufferAttributeGroup {};
			}
			direct_slots = config.direct;
			config.direct.fill(DirectSlot {});
			config.vblank_cond.SignalAll();
		}
		if (master != nullptr) {
			Common::LockGuard master_lock(master->mutex);
			master->slave_count--;
		}
		m_flip_queue.Cancel(config);
		if (config.bus == VIDEO_OUT_BUS_TYPE_HMD2_MAIN) {
			g_headset_mirror = false;
			Hmd2::DropFlipPictures();
		}
		m_presenter.ClearLayer(config.bus);
		DeleteVideoOutEvents(flip_events, VideoOutEventKind::Flip);
		DeleteVideoOutEvents(pre_vblank_events, VideoOutEventKind::PreVblankStart);
		DeleteVideoOutEvents(vblank_events, VideoOutEventKind::Vblank);
		DeleteVideoOutEvents(output_mode_events, VideoOutEventKind::OutputMode);
		DeleteVideoOutEvents(vrr_status_events, VideoOutEventKind::VrrStatus);
		return true;
	}();
	// Outside VideoOut's locks: freeing a pixmap talks to the X server, and the carve's release takes
	// GemBacking's lock, which is never taken under a VideoOut lock. Presents of these pixmaps still in
	// flight complete and go idle as usual.
	ReleaseDirectSlots(m_presenter, m_flip_queue.Direct(), direct_slots);
	return closed;
}

VideoOutConfig* VideoOutDriver::Impl::Get(int handle) {
	Common::LockGuard lock(m_mutex);

	return IsOpenedLocked(handle) ? m_video_out_ctx + handle : nullptr;
}

bool VideoOutDriver::Impl::FindLabel(uint64_t addr, int& handle, int& index) const {
	for (int h = 1; h < VIDEO_OUT_NUM_MAX; h++) {
		const auto base = reinterpret_cast<uint64_t>(m_video_out_ctx[h].labels.data());
		if (addr >= base && addr < base + sizeof(m_video_out_ctx[h].labels)) {
			handle = h;
			index  = static_cast<int>((addr - base) / sizeof(uint64_t));
			return true;
		}
	}
	return false;
}

int VideoOutDriver::Impl::SetFlipMaster(int slave_handle, int master_handle) {
	Common::LockGuard lock(m_mutex);
	if (!IsOpenedLocked(slave_handle) || !IsOpenedLocked(master_handle)) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}
	auto& slave  = m_video_out_ctx[slave_handle];
	auto& master = m_video_out_ctx[master_handle];
	if (&slave == &master) {
		return VIDEO_OUT_ERROR_UNSUPPORTED_OPERATION;
	}
	Common::LockGuard first_lock(m_video_out_ctx[std::min(slave_handle, master_handle)].mutex);
	Common::LockGuard second_lock(m_video_out_ctx[std::max(slave_handle, master_handle)].mutex);
	if (slave.master != nullptr || slave.slave_count != 0 || master.master != nullptr) {
		return VIDEO_OUT_ERROR_UNSUPPORTED_OPERATION;
	}
	if (slave.flip_status.flipPendingNum != 0 || master.flip_status.flipPendingNum != 0) {
		return VIDEO_OUT_ERROR_RESOURCE_BUSY;
	}
	slave.master = &master;
	master.slave_count++;
	return OK;
}

// A port without a master: UNSUPPORTED_OPERATION, and INVALID_HANDLE for one that is not open (PS5 12.70, not from inside a title; AnyPS5's libSceVideoOut
// notes). With flips of either port waiting it is refused as SetFlipMaster is, so that no flip waits for a master that is gone; what a console does then is not
// known.
int VideoOutDriver::Impl::ClearFlipMaster(int slave_handle) {
	Common::LockGuard lock(m_mutex);
	if (!IsOpenedLocked(slave_handle)) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}
	auto& slave = m_video_out_ctx[slave_handle];
	// (only this class changes `master`, under m_mutex)
	if (slave.master == nullptr) {
		return VIDEO_OUT_ERROR_UNSUPPORTED_OPERATION;
	}
	auto&             master = *slave.master;
	Common::LockGuard first_lock(std::min(&slave, &master)->mutex); // (by address, which is by handle: as SetFlipMaster takes them)
	Common::LockGuard second_lock(std::max(&slave, &master)->mutex);
	if (slave.flip_status.flipPendingNum != 0 || master.flip_status.flipPendingNum != 0) {
		return VIDEO_OUT_ERROR_RESOURCE_BUSY;
	}
	slave.master = nullptr;
	master.slave_count--;
	return OK;
}

// KYTY_VIDEO_OUT_STAMP_DUE=1: vblanks and flips carry the time they were due (vblankStamp.h), as on a console, and not the time Kyty's thread got to them. Off:
// until it is measured what it changes. A time given is then a little before the moment the title is told of it, as it is on a console; it is never before the one
// given last, for a flip not before its frame was done, and for a vblank not before a title began to wait for it (sceVideoOutWaitVblank). A title that waits by an
// event can have begun up to Kyty's own lateness after the vblank's time: a difference it takes without a sign would wrap. Read once.
static std::atomic<bool> g_stamp_due {[] {
	const char* v = std::getenv("KYTY_VIDEO_OUT_STAMP_DUE");
	return v != nullptr && v[0] == '1' && v[1] == '\0';
}()};

static double DirectNow();

// The title's clocks at monotonic second `at`, which is not after now; without the switch, now. `last`: what the title was given before of the same kind (a port's
// vblanks, or its flips), and what it is given now. The thread can lose the CPU between the two looks at the time here, and the clocks are then read later than `at`
// is counted back from; the next times would be before these. So each value is at least the last.
static GuestTimes TimesAt(double at, GuestTimes& last) {
	const double ago = g_stamp_due.load(std::memory_order_relaxed) ? std::max(DirectNow() - at, 0.0) : 0.0;
	GuestTimes   t {LibKernel::KernelGetProcessTime(), LibKernel::KernelGetProcessTimeCounter(), LibKernel::KernelReadTsc()};
	if (ago > 0.0) {
		const auto less  = [](uint64_t v, double by) { return v - std::min(v, static_cast<uint64_t>(by)); };
		const auto ticks = ago * static_cast<double>(LibKernel::KernelGetProcessTimeCounterFrequency());
		t                = {less(t.process_us, ago * 1e6), less(t.process_counter, ticks), less(t.tsc, ticks)};
	}
	last = {std::max(t.process_us, last.process_us), std::max(t.process_counter, last.process_counter), std::max(t.tsc, last.tsc)};
	return last;
}

void VideoOutDriver::Impl::VblankBegin() {
	Common::LockGuard lock(m_mutex);

	for (int i = 1; i < VIDEO_OUT_NUM_MAX; i++) {
		auto& ctx = m_video_out_ctx[i];
		if (ctx.opened) {
			ctx.mutex.Lock();
			ctx.on_vblank = ctx.ticks++ % Vrr::TicksPerVblank(TitleVblankHzNow(), PortVblankHz(ctx)) == 0;
			if (ctx.on_vblank) {
				TriggerVideoOutEvents(ctx, VideoOutEventKind::PreVblankStart,
				                      reinterpret_cast<void*>(++ctx.pre_vblanks));
			}
			ctx.mutex.Unlock();
		}
	}
}

void VideoOutDriver::Impl::TellVrrChange() {
	const bool sees = Vrr::TitleSees();
	if (sees == m_vrr_told) {
		return;
	}
	m_vrr_told = sees;
	std::fprintf(stderr, "video out: the title is told that VRR is %s\n", sees ? "in use" : "no longer in use");
	Common::LockGuard lock(m_mutex);
	for (int i = 1; i < VIDEO_OUT_NUM_MAX; i++) {
		auto& ctx = m_video_out_ctx[i];
		if (ctx.opened) {
			Common::LockGuard ctx_lock(ctx.mutex);
			// (what a console puts into the event's data is not known; the title that takes it asks for the state again)
			TriggerVideoOutEvents(ctx, VideoOutEventKind::VrrStatus, reinterpret_cast<void*>(static_cast<uintptr_t>(sees ? 1 : 0)));
		}
	}
}

// The shortest time a frame of the title stays on the screen, in seconds; 0: its own rate holds, and it has not said which.
static double ShortestFrame(const VideoOutConfig& cfg) {
	const uint32_t hz = PortVblankHz(cfg);
	if (hz == 0 || (VideoOutFlipRateOverride() < 0 && cfg.title_flip_rate < 0)) return 0.0;
	const double vblanks = static_cast<double>(FlipRateOf(cfg) + 1) / static_cast<double>(hz);
	return VideoOutFlipRateOverride() == Vrr::CAP_40 ? std::max(vblanks, Vrr::CAP_40_FRAME) : vblanks;
}

void VideoOutDriver::Impl::VblankEnd(double due, double period) {
	const double now = DirectNow();
	m_flip_queue.LogStamps(now - Stamp::Vblank(due, now, period));
	Common::LockGuard lock(m_mutex);
	const bool        time_step = Loader::TimeStep::Active();

	for (int i = 1; i < VIDEO_OUT_NUM_MAX; i++) {
		auto& ctx = m_video_out_ctx[i];
		if (ctx.opened) {
			ctx.mutex.Lock();
			if (!ctx.on_vblank) {
				ctx.mutex.Unlock();
				continue;
			}
			ctx.vblank_status.count++;
			ctx.vblank_stamp                     = std::max({Stamp::Vblank(due, now, period), ctx.vblank_stamp, ctx.waited_from});
			const auto times                     = TimesAt(ctx.vblank_stamp, ctx.vblank_given);
			ctx.vblank_status.processTime        = times.process_us;
			ctx.vblank_status.reserved           = times.tsc;
			ctx.vblank_status.processTimeCounter = times.process_counter;

			TriggerVideoOutEvents(ctx, VideoOutEventKind::Vblank,
			                      reinterpret_cast<void*>(ctx.vblank_status.count));
			ctx.vblank_cond.SignalAll();
			// (a port that has shown nothing is not the one the title draws for)
			const bool   shows = time_step && ctx.flip_status.count > 0;
			const double frame = shows ? ShortestFrame(ctx) : 0.0;
			ctx.mutex.Unlock();
			if (shows) Loader::TimeStep::Keep(frame);
		}
	}
}

static double DirectNow();

double VideoOutDriver::Impl::VrrWaitForVblank(std::stop_token& token, double last_vblank, bool& for_flip,
                                              double& scheduled) {
	const auto timing = VrrTimingNow();
	uint64_t   serial = 0;
	const auto next_flip = [&] {
		VrrFlip flip;
		flip.due = m_flip_queue.VrrShowableAt(timing, serial, flip.pending);
		// A flip the last vblank came for but did not show (its port closed meanwhile) waits for the next
		// change of the queue, so the vblanks do not follow it every millisecond.
		if (serial == m_vrr_skip_serial) flip.due = std::numeric_limits<double>::infinity();
		return flip;
	};
	const auto wait = [&](double until) {
		if (!token.stop_requested()) m_flip_queue.VrrWait(serial, until);
		return !token.stop_requested();
	};
	const VrrVblank vblank = WaitForVrrVblank(m_presenter, timing, last_vblank, next_flip, DirectNow, wait);
	for_flip               = vblank.for_flip;
	scheduled              = vblank.scheduled;
	return vblank.at;
}

void VideoOutDriver::Impl::PresentThread(std::stop_token token) {
	using Clock = std::chrono::steady_clock;
	uint32_t hz          = 0;
	uint32_t last_output = 0;
	auto     period      = Clock::duration {};

	std::chrono::nanoseconds total_wait {};
	bool                     vrr             = false;
	double                   vrr_last_vblank = 0;
	// KYTY_VRR_ANCHOR's lateness line (VrrAnchorMode): this thread's counts since the last line.
	uint32_t vrr_n = 0, vrr_over = 0, vrr_anchored = 0;
	double   vrr_late_sum = 0, vrr_late_max = 0;
	while (!token.stop_requested()) {
		// The rate follows the title's output mode (TitleVblankHzNow); the VRR path reads it per vblank (VrrTimingNow).
		const uint32_t output = OutputHzNow();
		if (const uint32_t hz_now = TitleVblankHzNow(); hz_now != hz || output != last_output) {
			// Said at every change; not at the start for a rate that was set and is given as it is (as before).
			const bool automatic = Config::VblankFrequencyAuto();
			if (hz != 0 || automatic || hz_now != output) {
				std::fprintf(stderr, "video out: %u vblanks a second (output at %u Hz, %s%s)\n", hz_now, output,
				             automatic ? "from the display" : "as set",
				             output < Vrr::HIGH_RATE_HZ ? ""
				             : Vrr::HighRateAlwaysApplies(HighRateAlways(), automatic) ? "; KYTY_VBLANK_HIGH_RATE=always"
				             : hz_now == output       ? "; the title asked for the high-rate output mode"
				                                      : "; the title has not asked for a high-rate output mode");
			}
			if (hz_now != hz) {
				hz         = hz_now;
				period     = Clock::duration(std::chrono::seconds(1)) / hz;
				total_wait = {};
			}
			last_output = output;
		}
		TellVrrChange();
		// VRR (Vrr::Active): the vblank comes when a flip is ready and due, or one period after the
		// last (longer while a flip is pending, up to the display's lowest refresh).
		// It follows gamescope's VRR as it turns on and off; either way the next vblank comes at once.
		if (const bool vrr_now = Vrr::Active(); vrr_now != vrr) {
			vrr               = vrr_now;
			total_wait        = {};
			vrr_last_vblank   = DirectNow();
			m_vrr_skip_serial = ~uint64_t {0};
			std::fprintf(stderr, "video out: vblanks %s\n",
			             vrr ? "follow the flips (VRR)" : "at a fixed rate");
		}
		if (vrr) {
			bool         for_flip  = false;
			double       scheduled = 0;
			const double now       = VrrWaitForVblank(token, vrr_last_vblank, for_flip, scheduled);
			if (token.stop_requested()) {
				break;
			}
			const double late   = now - scheduled;
			const bool   anchor = VrrAnchorMode() == 1 && late >= 0 && late < kVrrAnchorMax;
			const double at     = anchor ? scheduled : now; // the time the next vblank and flip are counted from
			if (VrrAnchorMode() >= 0) {
				vrr_n++;
				vrr_late_sum += std::max(late, 0.0);
				vrr_late_max = std::max(vrr_late_max, late);
				vrr_over += late >= kVrrAnchorMax ? 1u : 0u;
				vrr_anchored += anchor ? 1u : 0u;
				if (vrr_n == 600) {
					std::fprintf(stderr,
					             "video out: VRR vblanks, last 600: woke %.1f us late on average, max %.1f us, %u over %.1f ms; "
					             "%u counted from their due time (KYTY_VRR_ANCHOR=%d)\n",
					             vrr_late_sum / vrr_n * 1e6, vrr_late_max * 1e6, vrr_over, kVrrAnchorMax * 1e3, vrr_anchored,
					             VrrAnchorMode());
					vrr_n = vrr_over = vrr_anchored = 0;
					vrr_late_sum = vrr_late_max = 0;
				}
			}
			vrr_last_vblank = at;
			m_flip_queue.AtVblank(at, std::chrono::duration<double>(period).count());
			VblankBegin();
			// A direct flip held back until it is due goes to the display at its vblank.
			bool presented = m_flip_queue.TakeDirectVblank();
			presented |= m_flip_queue.PumpDirect();
			presented |= m_flip_queue.Flip(true, at);
			// Frame generation, as on the fixed-rate path below: at the dynamic cadence this vblank's image; at 2x nothing is shown here, but
			// what has to go for lack of memory goes, though the game does not flip.
			presented = m_presenter.FrameGenTick() || presented;
			// KYTY_VRR_TRACE=<file> (diagnostic, read once): one CSV row per VRR vblank: when the thread woke, when the
			// vblank was scheduled, the time it counts from, whether it came for a flip and showed one, and for a shown
			// flip when the title submitted it and when its frame was done. Buffered, closed at exit; ~60 rows a second.
			static FILE* vrr_trace = [] {
				const char* path = std::getenv("KYTY_VRR_TRACE");
				FILE*       f    = path != nullptr && path[0] != '\0' ? std::fopen(path, "w") : nullptr;
				if (f != nullptr) {
					std::fprintf(f, "wake_s,scheduled_s,at_s,for_flip,presented,submit_s,ready_s\n");
					std::fprintf(stderr, "video out: KYTY_VRR_TRACE: one row per VRR vblank to %s\n", path);
				}
				return f;
			}();
			if (vrr_trace != nullptr) {
				double submit = 0, ready = 0;
				if (presented) {
					m_flip_queue.LastShownTimes(&submit, &ready);
				}
				std::fprintf(vrr_trace, "%.6f,%.6f,%.6f,%d,%d,%.6f,%.6f\n", now, scheduled, at, for_flip ? 1 : 0,
				             presented ? 1 : 0, presented ? submit : 0.0, presented ? ready : 0.0);
			}
			m_vrr_skip_serial = for_flip && !presented ? m_flip_queue.VrrSerial() : ~uint64_t {0};
			if (!presented && m_presenter.NeedsSystemOverlayRefresh() && OverlayFrameReady()) {
				if (!m_presenter.PresentLastFrame()) {
					m_presenter.Present(m_presenter.PrepareBlankFrame(width, height, true));
				}
			}
			VblankEnd(at, std::chrono::duration<double>(period).count());
			MaintainDirect();
			continue;
		}
		const auto sleep_begin = Clock::now();
		// Without it a plain frame may go out one refresh before the vblank of its flip, where a vblank lasts several (earlyFrame.h).
		const bool        early_on  = Picture::Control::ReadPaceSettings().mode != Picture::FrameGen::PaceMode::Off;
		const int         refreshes = Vrr::RefreshesPerVblank(hz, Vrr::PictureHz());
		const auto        refresh   = std::chrono::duration_cast<std::chrono::nanoseconds>(period) / refreshes;
		const bool        early     = early_on && refreshes > 1 && !Graphics::FrameGen::Enabled() && !Vrr::InUseOnDisplay();
		WaitForFixedVblank(m_presenter, [&] { return std::chrono::nanoseconds(total_wait - (Clock::now() - sleep_begin)); }, refresh, early,
		                   [this] { m_flip_queue.ShowEarly(); },
		                   [&token](std::chrono::nanoseconds time) {
			                   Common::Thread::SleepNano(static_cast<uint64_t>(time.count()));
			                   return !token.stop_requested();
		                   });
		if (token.stop_requested()) {
			break;
		}
		const auto frame_begin = Clock::now();
		const bool on_time     = total_wait.count() > 0;
		const double due       = std::chrono::duration<double>((sleep_begin + total_wait).time_since_epoch()).count(); // (behind sleep_begin when it is late)
		total_wait -= frame_begin - sleep_begin;

		m_flip_queue.AtVblank(due, std::chrono::duration<double>(period).count());
		VblankBegin();
		const uint32_t shown_hz = Vrr::DisplayHz();
		DisplayVblank::Reading display;
		const bool             known  = Graphics::FrameGen::Enabled() && !Vrr::InUseOnDisplay() && DisplayVblank::Read(&display);
		const FixedVblank      vblank = VblankAt(std::chrono::duration<double>(frame_begin.time_since_epoch()).count(), std::chrono::duration<double>(period).count(), refreshes,
		                                         Vrr::PictureHz(), known ? &display : nullptr, Vrr::ByDisplay());
		bool presented = AtFixedVblank(m_presenter, vblank, [this] { return m_flip_queue.Flip(); });
		if (!presented && m_presenter.NeedsSystemOverlayRefresh() && OverlayFrameReady()) {
			if (!m_presenter.PresentLastFrame()) {
				m_presenter.Present(m_presenter.PrepareBlankFrame(width, height, true));
			}
			presented = true;
		}
		if (!presented && total_wait.count() < 0) {
			bool any_open = false;
			{
				Common::LockGuard lock(m_mutex);
				for (int handle = 1; handle < VideoOutDriver::Impl::VIDEO_OUT_NUM_MAX; handle++) {
					any_open |= m_video_out_ctx[handle].opened;
				}
			}
			if (!any_open) {
				m_presenter.Present(m_presenter.PrepareBlankFrame(width, height, true));
			}
		}
		VblankEnd(due, std::chrono::duration<double>(period).count());
		MaintainDirect();

		total_wait += period - (Clock::now() - frame_begin);
		// A tick that came on time keeps its lead to the display's vblank (DisplayVblank); one that is
		// catching up says nothing about the timer's phase.
		if (const auto follow = DisplayVblank::Chosen(); follow.follow && on_time) {
			DisplayVblank::Reading display;
			const bool             read = DisplayVblank::Read(&display);
			const double           tick = std::chrono::duration<double>(frame_begin.time_since_epoch()).count();
			const double step = DisplayVblank::Step(tick, std::chrono::duration<double>(period).count(), read ? &display : nullptr, Vrr::InUseOnDisplay(), shown_hz, follow.lead);
			total_wait += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::duration<double>(step));
		}
		if (total_wait.count() < 0) {
			Common::DebugCounters::Add(Common::DebugCounters::Counter::LateVblanks);
		}
	}
}

// KYTY_LOG_FLIPS=1: every flip request through the queue (reserve, prepare, complete, present) and
// each refusal of IsSafeForRendering, to find what holds a display buffer.
// KYTY_LOG_FLIPS=1: each flip request's life and every refusal to render into a buffer, on stderr.
static bool LogFlips() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_LOG_FLIPS");
		return v != nullptr && v[0] == '1';
	}();
	return on;
}

// Milliseconds on the monotonic clock, for the flip log's timeline.
static double FlipLogMs() {
	struct timespec ts {};
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return static_cast<double>(ts.tv_sec) * 1e3 + static_cast<double>(ts.tv_nsec) * 1e-6;
}

// KYTY_LOG_FLIPS=1 also logs what the title asks about flips and vblanks (a status call only when its
// answer changed), so a frame the title starts late shows what it was waiting for.
static void VoLog(const char* what, int64_t a = 0, int64_t b = 0, int64_t c = 0) {
	std::fprintf(stderr, "vo [%.2f] %s %" PRId64 " %" PRId64 " %" PRId64 "\n", FlipLogMs(), what, a, b, c);
}

// Monotonic seconds, for direct presentation's watchdog and display holds.
static double DirectNow() {
	return FlipLogMs() * 1e-3;
}

void VideoOutDriver::Impl::RegisterDirectCallbacks() {
	auto* direct = m_flip_queue.Direct();
	if (direct == nullptr) {
		return;
	}
	Graphics::DirectPresentCallbacks callbacks;
	callbacks.complete = [this](uint64_t token, uint64_t msc, uint64_t ust_us, Graphics::DirectCompleteMode mode) {
		m_flip_queue.OnDirectComplete(token, msc, ust_us, mode);
	};
	callbacks.idle = [this](uint64_t token) { m_flip_queue.OnDirectIdle(token); };
	// Every direct flip checks the window's size (DirectPresenter::WindowIs), so a resize needs nothing here.
	callbacks.resized = [](uint32_t width, uint32_t height) {
		if (LogFlips()) {
			std::fprintf(stderr, "flip [%.2f]: direct present: window is %ux%u\n", FlipLogMs(), width, height);
		}
	};
	callbacks.lost = [this] { m_flip_queue.OnDirectLost(); };
	direct->SetCallbacks(std::move(callbacks));
	m_presenter.SetLentBack([this](uint64_t flip) { m_flip_queue.OnDirectIdle(flip); });
}

void VideoOutDriver::Impl::MaintainDirect() {
	if (m_flip_queue.Direct() == nullptr) {
		return;
	}
	// A direct flip VRR held back until it was due, when VRR went off meanwhile.
	m_flip_queue.PumpDirect();
	m_flip_queue.DirectWatchdog(DirectNow());
	m_presenter.MaintainDirect();
}

// Kyty's presenter draws the system overlay (game menu, toasts, cursor) over the last frame it
// presented itself. When the main port's last flip was shown directly, that frame is older than what
// is on screen, so the buffer on screen is first copied into a presenter frame on the GPU thread, as a
// CPU flip is prepared, once per directly shown flip. True when the presenter may present now: always
// when the last flip was not direct (as without direct presentation); otherwise once that copy is
// the presenter's main layer, or 200 ms after it was asked for (the overlay then goes over the older
// frame rather than not at all). With no overlay visible over the direct flip on screen, nothing
// needs repainting: false.
bool VideoOutDriver::Impl::OverlayFrameReady() {
	if (m_flip_queue.Direct() == nullptr) {
		return true;
	}
	// A copy the GPU thread has finished.
	Graphics::Presenter::Frame* copy        = nullptr;
	uint64_t                    copy_serial = 0;
	{
		Common::LockGuard lock(m_overlay_copy->mutex);
		copy        = std::exchange(m_overlay_copy->frame, nullptr);
		copy_serial = m_overlay_copy->serial;
	}
	auto&               main    = m_video_out_ctx[1]; // VIDEO_OUT_BUSES[0], the main bus
	const double        now     = DirectNow();
	const bool          plane   = m_presenter.DrawsOverDirect(); // the overlay needs no copy: the display lays it over the flip
	const bool          overlay = Graphics::GetSystemOverlayVisualState().active && !plane;
	uint64_t            serial  = 0;
	bool                direct  = false;
	Graphics::ImageInfo info;
	uint64_t            video_out_format = 0;
	bool                ask = false;
	{
		Common::LockGuard lock(main.mutex);
		direct = main.opened && main.last_shown_direct;
		serial = main.direct_shown;
		// Only for an overlay: a copy per direct flip would be the work direct flips save.
		if (direct && overlay && m_overlay_asked_serial != serial) {
			m_overlay_asked_serial = serial;
			m_overlay_asked_time   = now;
			const int index        = main.flip_status.currentBuffer;
			if (index >= 0 && index < VIDEO_OUT_BUFFER_NUM_MAX && main.buffers[index].Occupied() &&
			    main.buffers[index].group_index < VIDEO_OUT_BUFFER_ATTRIBUTE_NUM_MAX &&
			    main.groups[main.buffers[index].group_index].occupied) {
				const auto& group = main.groups[main.buffers[index].group_index];
				info              = group.ImageInfo(main.buffers[index]);
				video_out_format  = group.attribute.pixel_format;
				ask               = true;
			}
		}
	}
	// It becomes the main layer only while its flip is still the last one shown. Vulkan flips are
	// presented on this thread, so none comes between this check and SetMainLayer; a direct flip that
	// completes meanwhile only makes the next call ask for a newer copy.
	if (copy != nullptr) {
		if (direct && copy_serial == serial) {
			m_presenter.SetMainLayer(*copy);
			m_overlay_ready_serial = serial;
		} else {
			m_presenter.Discard(*copy);
		}
	}
	if (ask) {
		auto&      presenter = m_presenter;
		const bool queued    = m_renderer.GetGpu().SubmitHostTask(
		    [&presenter, info, video_out_format](Graphics::CommandBuffer& command) -> void* {
			    return &presenter.PrepareFrame(command, info, video_out_format, Graphics::HeadsetPicture::None);
		    },
		    [&presenter, slot = m_overlay_copy, serial](void* frame) {
			    Common::LockGuard lock(slot->mutex);
			    if (slot->frame != nullptr) {
				    presenter.Discard(*slot->frame);
			    }
			    slot->frame  = static_cast<Graphics::Presenter::Frame*>(frame);
			    slot->serial = serial;
		    });
		if (!queued) {
			m_overlay_asked_time = now - 1.0;
		}
	}
	if (!direct) {
		return true;
	}
	// The window shows the direct flip itself; a present is needed only to draw the overlay, or to
	// take it away again after it was drawn over this flip (over its copy, made then).
	if (plane || (!overlay && m_overlay_shown_serial != serial)) {
		return false;
	}
	const bool ready = m_overlay_ready_serial == serial || now - m_overlay_asked_time > 0.2;
	if (ready) {
		m_overlay_shown_serial = serial;
	}
	return ready;
}

bool FlipQueue::Reserve(VideoOutConfig& cfg, int index, int flip_mode, int64_t flip_arg, FlipRequestSource source,
                        uint64_t& request_id, size_t capacity) {
	Common::LockGuard lock(m_mutex);

	// A newer slave request replaces the one not yet captured by a master flip.
	if (cfg.master != nullptr) {
		for (auto* queue: {&m_requests, &m_cpu_requests}) {
			for (auto it = queue->begin(); it != queue->end();) {
				if (it->cfg != &cfg || it->group != 0) {
					++it;
					continue;
				}
				cfg.flip_status.flipPendingNum--;
				cfg.flip_status.gcQueueNum -= it->source == FlipRequestSource::GpuEop;
				if (it->state == RequestState::Ready) {
					m_presenter.Discard(*it->frame);
					it = queue->erase(it);
				} else {
					auto cancelled = it++;
					m_cancelled_requests.splice(m_cancelled_requests.end(), *queue, cancelled);
				}
			}
		}
		SignalDoneLocked();
	}
	if (static_cast<size_t>(cfg.flip_status.flipPendingNum) >= capacity) {
		Common::DebugCounters::Add(Common::DebugCounters::Counter::FlipsRejected);
		return false;
	}
	auto& pending = source == FlipRequestSource::GpuEop ? m_requests : m_cpu_requests;

	Request r {};
	r.id         = m_next_request_id++;
	r.group      = cfg.master == nullptr ? r.id : 0;
	r.cfg        = &cfg;
	r.master     = cfg.master;
	r.generation = cfg.generation;
	r.index      = index;
	r.flip_arg   = flip_arg;
	r.submit_ptc = LibKernel::KernelGetProcessTimeCounter();
	r.submit_tsc = LibKernel::KernelReadTsc();
	r.submit_time = DirectNow();
	r.source     = source;
	r.state      = RequestState::Reserved;
	r.flip_mode  = flip_mode;
	if (cfg.slave_count != 0) {
		for (auto* queue: {&m_requests, &m_cpu_requests}) {
			for (auto& slave: *queue) {
				if (slave.master == &cfg && slave.group == 0) {
					slave.group = r.id;
				}
			}
		}
	}

	pending.push_back(r);
	request_id = r.id;
	VrrChangedLocked();
	if (m_direct != nullptr && cfg.bus == VIDEO_OUT_BUS_TYPE_MAIN) {
		m_cpu_flips = source == FlipRequestSource::Cpu;
		m_use.FromCpu(m_cpu_flips);
		if (m_use.TakeAsked()) {
			m_asked_request = r.id;
		}
		m_use.Recorded(EopFlipContext(r.id), m_cpu_flips || index < 0 || index >= VIDEO_OUT_BUFFER_NUM_MAX ? -1 : index);
	}
	if (LogFlips()) {
		std::fprintf(stderr, "flip [%.2f] %" PRIu64 ": reserved buffer %d from the %s (pending %d, current %d)\n", FlipLogMs(), r.id, index,
		     source == FlipRequestSource::GpuEop ? "GPU" : "CPU", cfg.flip_status.flipPendingNum + 1,
		     cfg.flip_status.currentBuffer);
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::FlipsRequested);

	cfg.flip_status.flipPendingNum++;
	cfg.flip_status.submitProcessTimeCounter = r.submit_ptc;
	if (source == FlipRequestSource::GpuEop) {
		cfg.flip_status.gcQueueNum++;
	}

	return true;
}

FlipQueue::~FlipQueue() {
	for (auto* queue: {&m_requests, &m_cpu_requests, &m_cancelled_requests}) {
		for (auto& request: *queue) {
			if (request.frame != nullptr) {
				m_presenter.Discard(*request.frame);
			}
		}
	}
}

void FlipQueue::Cancel(VideoOutConfig& cfg) {
	std::vector<Graphics::Presenter::Frame*> frames;
	m_mutex.Lock();
	// A direct request at the display is not waited for: its CompleteNotify may never come. It is kept
	// with the cancelled ones until it does (or the watchdog drops it); its IdleNotify still ends the
	// display's hold through the token.
	while (std::any_of(m_requests.begin(), m_requests.end(), [&cfg](const auto& r) {
		return r.cfg == &cfg && r.state == RequestState::Presenting && !r.direct;
	})) {
		m_done_cond_var.Wait(&m_mutex);
	}
	for (auto* queue: {&m_requests, &m_cpu_requests}) {
		for (auto it = queue->begin(); it != queue->end();) {
			if (it->cfg != &cfg) {
				++it;
				continue;
			}
			if (it->state == RequestState::Reserved || it->state == RequestState::Recording ||
			    (it->direct && it->state == RequestState::Presenting)) {
				auto cancelled = it++;
				m_cancelled_requests.splice(m_cancelled_requests.end(), *queue, cancelled);
				continue;
			}
			if (it->frame != nullptr) {
				frames.push_back(it->frame);
			}
			it = queue->erase(it);
		}
	}
	m_side_shown.erase(&cfg);
	SignalDoneLocked();
	m_submit_slot_cond_var.SignalAll();
	m_mutex.Unlock();
	for (auto* frame: frames) {
		m_presenter.Discard(*frame);
	}
	Common::LockGuard lock(cfg.mutex);
	cfg.flip_status.flipPendingNum = 0;
	cfg.flip_status.gcQueueNum     = 0;
	cfg.direct_last_target         = 0;
	cfg.last_shown_direct          = false;
}

void FlipQueue::Lend(uint64_t request_id) {
	if (!Lends() || Picture::LedgerStampOn()) { // (the stamp is read when the frame is copied)
		return;
	}
	const auto find = [this, request_id]() -> Request* {
		for (auto* queue: {&m_requests, &m_cpu_requests}) {
			const auto it = std::find_if(queue->begin(), queue->end(), [request_id](const auto& r) { return r.id == request_id; });
			if (it != queue->end()) {
				return &*it;
			}
		}
		return nullptr;
	};
	VideoOutConfig* cfg = nullptr;
	{
		Common::LockGuard lock(m_mutex);
		if (const Request* r = find(); r != nullptr) {
			cfg = r->cfg;
		}
	}
	if (cfg == nullptr) {
		return;
	}
	Graphics::ImageInfo info;
	uint64_t            format = 0;
	uint32_t            pixmap = 0;
	{
		Common::LockGuard cfg_lock(cfg->mutex);
		Common::LockGuard lock(m_mutex);
		const Request*    r = find();
		const bool        asks = m_asked_request != 0 && r != nullptr && r->id - std::min(r->id, m_asked_request) <= 8; // (still, every few frames)
		if (!asks || r->state != RequestState::Reserved || r->frame != nullptr || !TakesDirectLocked(*cfg, *r)) {
			return;
		}
		const auto& buffer = cfg->buffers[r->index];
		const auto& group  = cfg->groups[buffer.group_index];
		info               = group.ImageInfo(buffer);
		format             = group.attribute.pixel_format;
		pixmap             = cfg->direct[r->index].pixmap;
	}
	auto* frame = m_presenter.LendFrame(info, format, pixmap, request_id);
	if (frame == nullptr) {
		return;
	}
	{
		Common::LockGuard cfg_lock(cfg->mutex);
		Common::LockGuard lock(m_mutex);
		if (Request* r = find(); r != nullptr) {
			const double now = DirectNow();
			HoldLocked(*cfg, *r, now);
			r->frame        = frame;
			r->ahead_source = info.data.address;
			m_lend.Flip(now, Vrr::FlipDue(0.0, FlipRateOf(*cfg), VrrTimingNow()));
			return;
		}
	}
	m_presenter.Discard(*frame); // its port was closed meanwhile
}

bool FlipQueue::Prepare(uint64_t request_id, Graphics::CommandBuffer& buffer) {
	if (LogFlips()) {
		std::fprintf(stderr, "flip [%.2f] %" PRIu64 ": prepare\n", FlipLogMs(), request_id);
	}
	VideoOutConfig*             cfg          = nullptr;
	uint64_t                    generation   = 0;
	int                         index        = 0;
	Graphics::Presenter::Frame* ahead        = nullptr; // copied by PrepareAhead, or lent
	uint64_t                    ahead_source = 0;
	int64_t                     flip_arg     = 0;
	Lend(request_id); // (while the flip is still reserved, so that DisplayKeeps does not say no in between)
	{
		Common::LockGuard lock(m_mutex);
		// A GPU request is already in m_requests: reserved just before by SubmitFlipFromGpu, or by
		// SubmitEopFlip when the command buffer was written and taken by its interrupt (TakeEopFlip).
		// A CPU request moves there now.
		auto request = std::find_if(m_requests.begin(), m_requests.end(),
		                            [request_id](const auto& r) { return r.id == request_id; });
		if (request == m_requests.end()) {
			auto pending = std::find_if(m_cpu_requests.begin(), m_cpu_requests.end(),
			                            [request_id](const auto& r) { return r.id == request_id; });
			if (pending == m_cpu_requests.end()) {
				return true; // Cancelled before recording; Complete releases it.
			}
			// In request order: an EOP flip reserved when its command buffer was written may already
			// wait there, and a flip submitted before it must not be shown after it.
			const auto position = std::find_if(m_requests.begin(), m_requests.end(),
			                                   [request_id](const auto& r) { return r.id > request_id; });
			request = m_requests.insert(position, *pending);
			m_cpu_requests.erase(pending);
		}
		// Shown directly (TryDirect): nothing to record.
		if (request->direct) {
			return true;
		}
		if (request->state != RequestState::Reserved) {
			EXIT("cannot prepare video-out request id=%" PRIu64 "\n", request_id);
		}
		request->state = RequestState::Recording;
		cfg            = request->cfg;
		generation     = request->generation;
		index          = request->index;
		ahead          = request->frame;
		ahead_source   = request->ahead_source;
		flip_arg       = request->flip_arg;
	}

	bool                special = IsSpecialBufferIndex(index);
	Graphics::ImageInfo source_info;
	bool                current = false;
	bool                premultiplied_alpha = false;
	uint64_t            video_out_format    = 0;
	bool                headset             = false;
	bool                main                = false;
	Hmd2::ReprojectionPicture registered_picture;
	{
		Common::LockGuard lock(cfg->mutex);
		current = cfg->generation == generation;
		headset = cfg->bus == VIDEO_OUT_BUS_TYPE_HMD2_MAIN;
		main    = cfg->bus == VIDEO_OUT_BUS_TYPE_MAIN;
		special = special || (headset && !cfg->buffers[index].Occupied());
		if (current && !special) {
			const auto& surface = cfg->buffers[index];
			if (!surface.Occupied()) {
				EXIT("cannot prepare flip from an unregistered surface, id=%" PRIu64
				     " index=%d\n",
				     request_id, index);
			}
			const auto& group   = cfg->groups[surface.group_index];
			source_info         = group.ImageInfo(surface);
			video_out_format    = group.attribute.pixel_format;
			premultiplied_alpha = (group.attribute.option &
			                       VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_ALPHA_PREMULTIPLIED) != 0;
			registered_picture = headset ? cfg->headset_pictures[index] : Hmd2::ReprojectionPicture {};
		}
	}
	const uint64_t registered = source_info.data.address; // (below it may become the plain copy's)
	if (!current) {
		Common::LockGuard lock(m_mutex);
		const auto        request =
		    std::find_if(m_requests.begin(), m_requests.end(),
		                 [request_id](const auto& r) { return r.id == request_id; });
		if (request != m_requests.end()) {
			m_cancelled_requests.splice(m_cancelled_requests.end(), m_requests, request);
		}
		return true;
	}
	Graphics::Presenter::Frame* frame   = ahead;
	auto                        picture = Graphics::HeadsetPicture::None;
	bool                        black   = false;
	if (headset && !special) {
		// What this flip shows, not what the buffer was registered as: the title describes it anew for each flip.
		Hmd2::ReprojectionPicture eyes;
		if (!Hmd2::TakeFlipPicture(index, flip_arg, eyes)) {
			eyes = registered_picture;
		}
		std::shared_ptr<const Hmd2::SpreadTables> tables; // for the headset's end, which then gets the eyes as they are
		if (Vr::OpenXrSpreadsOut()) {
			tables.swap(eyes.spread);
		}
		black            = !ComposeHeadsetPicture(index, eyes, source_info); // (waits for the GPU: not under the port's lock)
		picture          = eyes.stereo ? Graphics::HeadsetPicture::SideBySide : Graphics::HeadsetPicture::Flat;
		Vr::OpenXrPictureHead(eyes.head, eyes.drawn, std::move(tables));
		video_out_format = eyes.pixel_format;
	}
	if (headset && (special || black)) {
		Vr::OpenXrQueueBlack(buffer); // (without this the headset keeps the last picture)
	}
	if (black) {
		frame = &m_presenter.PrepareBlankFrame(m_width, m_height, true, &buffer);
	} else if (special) {
		frame = &m_presenter.PrepareBlankFrame(m_width, m_height,
		                                       index == VIDEO_OUT_BUFFER_INDEX_BLACK, &buffer);
	} else {
		// Native rendering: the buffer's plain copy, which a pass on the GPU fills for this flip (the pass may run
		// now and be waited for, so not under the port's lock).
		if (ahead != nullptr) {
			source_info.data.address = ahead_source;
		} else if (uint64_t plain = 0; Graphics::NativeGpu::ShadowDisplayPlain(reinterpret_cast<uint64_t>(&cfg->labels[static_cast<size_t>(index)]),
		                                                                EopFlipContext(request_id), &plain)) {
			source_info.data.address = plain;
		}
		// BC-250 native GPU shadow path: dump and optionally show the natively rendered surface,
		// which the shadow submit already left in guest memory. No-op unless shadow mode is on.
		Graphics::NativeGpu::ShadowOnFlip(source_info.data.address, source_info.data.size,
		                                  source_info.extent.width, source_info.extent.height,
		                                  source_info.bytes_per_block,
		                                  static_cast<uint32_t>(source_info.pixel_format),
		                                  static_cast<uint32_t>(source_info.tile_mode), EopFlipContext(request_id));
		Graphics::NativeGpu::ShadowYieldGfxRing();
		const auto prepare_t0 = std::chrono::steady_clock::now();
		if (ahead == nullptr) {
			frame = &m_presenter.PrepareFrame(buffer, source_info, video_out_format, picture);
		}
		// Frame generation: the guides of this flip's frame, copied now or ahead (PrepareAhead). The tag
		// FgFlipGuides reads was set at the flip's interrupt (TakeEopFlip), which comes before this either way.
		// This is the only place that decides whose they are: both generators take what the frame says.
		const uint64_t     today = NativeUpscaler::FgFlipGuides(source_info.data.address, index);
		Picture::FlipFrame ledger;
		if (Picture::LedgerOn() && main) {
			ledger = Picture::LedgerCompare(request_id, registered, today);
			Picture::LedgerWritersFlip(ledger);
			if (Picture::LedgerStampOn()) {
				Picture::StampNames(request_id, ledger.shown);
				if (ahead == nullptr) { // (else PrepareAhead has had it read)
					m_presenter.ReadStamp(buffer, *frame, request_id, Picture::FrameStamp().Ways());
				}
			}
		}
		m_presenter.SetFrameGuides(*frame, Picture::LedgerGuides(ledger, today));
		Graphics::NativeGpu::ShadowFlipStats(
		    std::chrono::duration<double>(std::chrono::steady_clock::now() - prepare_t0).count());
	}

	Common::LockGuard lock(m_mutex);
	auto prepared = std::find_if(m_requests.begin(), m_requests.end(),
	                             [request_id](const auto& r) { return r.id == request_id; });
	if (prepared != m_requests.end()) {
		if (headset && !special && !black) {
			g_headset_mirror = true; // (not for a flip Cancel has taken out: the port is closing and clears this after Cancel)
		}
	} else {
		prepared = std::find_if(m_cancelled_requests.begin(), m_cancelled_requests.end(),
		                        [request_id](const auto& r) { return r.id == request_id; });
	}
	prepared->frame               = frame;
	prepared->premultiplied_alpha = premultiplied_alpha;
	return ahead == nullptr;
}

static bool DirectBlockedByHost(Graphics::Presenter& presenter);

// Flips ahead (EopFlipAhead, PrepareAhead): decided by the pipeline's worker (nativeShadow.cpp: KYTY_FLIP_AHEAD, live,
// default 0) and, from etisare's dev, never while frame generation is on (see FlipAheadOn there): those flips are copied
// at their interrupt. The frame's guides are set by Prepare for both paths.
bool FlipQueue::PrepareAhead(uint32_t ctx, Graphics::CommandBuffer& buffer) {
	m_ahead_draw = nullptr;
	if (NativeUpscaler::FrameGen() != NativeUpscaler::FrameGenMode::Off) {
		return false;
	}
	if ((ctx & 0x0fffff00u) != VIDEO_OUT_EOP_FLIP_CONTEXT || !Graphics::NativeGpu::ShadowShowsNativeFrames()) {
		return false;
	}
	const bool direct = m_direct != nullptr && !DirectBlockedByHost(m_presenter);
	uint64_t        request_id = 0;
	VideoOutConfig* cfg        = nullptr;
	uint64_t        generation = 0;
	int             index      = 0;
	bool            alone      = false; // the flip shows this frame and nothing else
	{
		Common::LockGuard lock(m_mutex);
		const auto request = std::find_if(m_requests.begin(), m_requests.end(), [ctx](const auto& r) {
			return r.source == FlipRequestSource::GpuEop && r.state == RequestState::Reserved && r.eop_order == 0 &&
			       r.frame == nullptr && !r.direct && EopFlipContext(r.id) == (ctx & 0x0fffffffu);
		});
		if (request == m_requests.end() || IsSpecialBufferIndex(request->index)) {
			return false;
		}
		request_id = request->id;
		cfg        = request->cfg;
		generation = request->generation;
		index      = request->index;
		alone      = request->group == request->id;
	}
	Graphics::ImageInfo source_info;
	uint64_t            video_out_format    = 0;
	bool                premultiplied_alpha = false;
	{
		Common::LockGuard lock(cfg->mutex);
		if (cfg->generation != generation || cfg->bus == VIDEO_OUT_BUS_TYPE_HMD2_MAIN || !cfg->buffers[index].Occupied()) {
			return false; // Prepare deals with it
		}
		// A direct flip has no copy; it goes to the display from its interrupt.
		if (direct) {
			Common::LockGuard queue_lock(m_mutex);
			const auto        request = std::find_if(m_requests.begin(), m_requests.end(), [request_id](const auto& r) { return r.id == request_id; });
			if (request == m_requests.end() || TakesDirectLocked(*cfg, *request)) {
				return false;
			}
		}
		const auto& surface = cfg->buffers[index];
		const auto& group   = cfg->groups[surface.group_index];
		source_info         = group.ImageInfo(surface);
		video_out_format    = group.attribute.pixel_format;
		premultiplied_alpha = (group.attribute.option & VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_ALPHA_PREMULTIPLIED) != 0;
		alone = alone && cfg->bus == VIDEO_OUT_BUS_TYPE_MAIN && cfg->master == nullptr && cfg->slave_count == 0 &&
		        !HeadsetOnTv();
	}
	// The copy is only right ahead of the frame when the GPU makes it: the plain copy's pass in the same command
	// buffer, and the surface read in place.
	const uint64_t label   = reinterpret_cast<uint64_t>(&cfg->labels[static_cast<size_t>(index)]);
	uint64_t       plain   = 0;
	const int      carried = Graphics::NativeGpu::ShadowDisplayPlainCarried(label, EopFlipContext(request_id), &plain);
	if (carried < 0) {
		return false;
	}
	if (carried > 0) {
		source_info.data.address = plain;
	}
	if (!m_presenter.SourceOnGpu(source_info)) {
		return false;
	}
	if (carried > 0) {
		(void)Graphics::NativeGpu::ShadowDisplayPlain(label, EopFlipContext(request_id), &plain); // as Prepare takes it
	}
	Graphics::NativeGpu::ShadowYieldGfxRing();
	auto* frame = &m_presenter.PrepareFrame(buffer, source_info, video_out_format, Graphics::HeadsetPicture::None);
	if (Picture::LedgerStampOn() && cfg->bus == VIDEO_OUT_BUS_TYPE_MAIN) {
		m_presenter.ReadStamp(buffer, *frame, request_id, Picture::FrameStamp().Ways());
	}

	Common::LockGuard lock(m_mutex);
	const auto        by_id = [request_id](const auto& r) { return r.id == request_id; };
	auto              prepared = std::find_if(m_requests.begin(), m_requests.end(), by_id);
	const bool        live     = prepared != m_requests.end();
	if (!live) {
		// Cancelled meanwhile: Complete retires it with the frame, as one cancelled while Prepare recorded.
		prepared = std::find_if(m_cancelled_requests.begin(), m_cancelled_requests.end(), by_id);
		if (prepared == m_cancelled_requests.end()) {
			m_presenter.Discard(*frame);
			return true;
		}
	}
	prepared->frame               = frame;
	prepared->premultiplied_alpha = premultiplied_alpha;
	prepared->ahead_source        = source_info.data.address;
	if (live && alone) {
		m_ahead_draw = frame;
	}
	return true;
}

void FlipQueue::DrawAhead() {
	if (auto* frame = std::exchange(m_ahead_draw, nullptr); frame != nullptr) {
		m_presenter.RenderAhead(*frame);
	}
}

void FlipQueue::Complete(uint64_t request_id) {
	if (LogFlips()) {
		std::fprintf(stderr, "flip [%.2f] %" PRIu64 ": recording complete\n", FlipLogMs(), request_id);
	}
	m_mutex.Lock();
	// SubmitFlipFromGpu's request went to the display directly; it may be gone already.
	if (m_direct_noop_completes.erase(request_id) != 0) {
		m_mutex.Unlock();
		return;
	}
	auto request = std::find_if(m_requests.begin(), m_requests.end(),
	                            [request_id](const auto& r) { return r.id == request_id; });
	if (request != m_requests.end()) {
		request->state      = RequestState::Ready;
		request->ready_time = DirectNow();
		if (m_grace_waiting) {
			m_grace_cond_var.SignalAll();
		}
		VrrChangedLocked();
		WakeNativeLocked(); // (a flip that was copied after all does not keep its buffer)
		m_mutex.Unlock();
		return;
	}
	auto  cancelled = std::find_if(m_cancelled_requests.begin(), m_cancelled_requests.end(),
	                               [request_id](const auto& r) { return r.id == request_id; });
	auto* frame     = cancelled->frame;
	m_cancelled_requests.erase(cancelled);
	m_done_cond_var.SignalAll();
	m_mutex.Unlock();
	if (frame != nullptr) {
		m_presenter.Discard(*frame);
	}
}

bool FlipQueue::WaitForSubmitSlot(VideoOutConfig& cfg, bool on_gpu_thread, size_t capacity,
                                  uint32_t timeout_us) {
	Common::LockGuard lock(m_mutex);
	auto belongs_to_port = [&cfg](const auto& request) { return request.cfg == &cfg; };
	auto pending         = [&] {
		return static_cast<size_t>(
		    std::count_if(m_requests.begin(), m_requests.end(), belongs_to_port) +
		    std::count_if(m_cpu_requests.begin(), m_cpu_requests.end(), belongs_to_port));
	};
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(timeout_us);
	while (pending() >= capacity) {
		// Another thread (the title's, recording a SetFlip) waits while the GPU thread prepares and
		// the video out shows the CPU flips.
		if (on_gpu_thread && m_requests.empty()) {
			EXIT("video-out queue is saturated by CPU flips queued behind the current EOP\n");
		}
		if (timeout_us == 0) {
			if (on_gpu_thread && Graphics::GuestGpu::DrainInSubmitWait() && Graphics::GuestGpu::IsGpuThread()) {
				// KYTY_GPU_DRAIN_IN_SUBMIT_WAIT=1 (KytyPS5#2615): host work queued for the GPU thread
				// (SendCommandSync: an unmap, a write-back wait, a buffer readback) runs while it waits
				// here, so a thread that frees the slot only after its job returns is not held by it.
				auto& gpu = m_presenter.Renderer().GetGpu();
				if (gpu.HasPendingCommands()) {
					m_mutex.Unlock();
					gpu.RunPendingCommands();
					m_mutex.Lock();
					continue;
				}
				// SendCommand does not signal this wait (it takes no video-out lock): look again
				// after at most a millisecond.
				m_submit_slot_cond_var.WaitFor(&m_mutex, 1000);
				continue;
			}
			m_submit_slot_cond_var.Wait(&m_mutex);
			continue;
		}
		const auto now = std::chrono::steady_clock::now();
		if (now >= deadline) {
			return false;
		}
		const auto left = std::chrono::duration_cast<std::chrono::microseconds>(deadline - now).count();
		m_submit_slot_cond_var.WaitFor(&m_mutex,
		                              static_cast<uint32_t>(std::min<int64_t>(left, 1000000)));
	}
	return true;
}

void FlipQueue::PublishKeptLocked() {
	if (m_direct == nullptr) {
		return;
	}
	uint32_t kept = 0;
	for (const auto& [token, held]: m_direct_tokens) {
		kept |= 1u << static_cast<uint32_t>(held.index);
	}
	for (const auto* queue: {&m_requests, &m_cpu_requests}) {
		for (const auto& r: *queue) {
			const bool released = r.source == FlipRequestSource::Cpu || r.eop_order != 0;
			if (r.index >= 0 && r.index < VIDEO_OUT_BUFFER_NUM_MAX && (r.direct || (released && r.state == RequestState::Reserved))) {
				kept |= 1u << static_cast<uint32_t>(r.index);
			}
		}
	}
	m_use.Keep(kept);
}

void FlipQueue::WakeNativeLocked() {
	PublishKeptLocked();
	if (m_native_waiting) {
		m_native_waiting = false;
		Graphics::NativeGpu::ShadowWakeHeld();
	}
}

void FlipQueue::SignalDoneLocked() {
	m_done_cond_var.SignalAll();
	VrrChangedLocked();
	WakeNativeLocked();
	// A stalled GPU cannot drain and shut down without re-checking under m_mutex, so it is alive here.
	if (m_gpu_waiting) {
		m_gpu_waiting = false;
		m_presenter.Renderer().GetGpu().Wake();
	}
}

// A display buffer is safe for rendering once it is neither displayed nor waiting to be. Only flips
// requested before `before` count: on the PS5 the GPU checks this before the frame's end-of-pipe
// event lets the title request the next flip, so a later request of the same buffer (possible here,
// where the check runs after the frame's GPU work, or behind it) cannot hold the wait forever. That
// holds for the buffer on screen too: when a later flip has already shown it (the check ran late,
// after the frame's own flip), the PS5's GPU passed the wait before that flip existed. Holding it
// until the next vblank instead made each frame miss one, and My First GT stayed at 30 fps.
//
// An EOP flip reserved when its command buffer was written (SubmitEopFlip, libSceAgc's SetFlip)
// counts by the GPU order of its release instead: on the PS5 the wait reads the buffer's label at its
// own place in the GPU's work, where only flips whose release ran before it have written 1. So such a
// flip holds the buffer when its release ran by the wait's `eop_mark` (EopFlipOrder() when the
// command processor reached the wait), and never while its release has not run.
bool FlipQueue::HoldsBuffer(const Request& r, uint64_t before, uint64_t eop_mark) {
	if (r.source == FlipRequestSource::GpuEop && r.eop_order != 0) {
		return r.eop_order <= eop_mark;
	}
	if (r.source == FlipRequestSource::GpuEop && r.state == RequestState::Reserved) {
		return false;
	}
	// A CPU flip, or a GPU flip reserved at its end of pipe and prepared at once (the R_FLIP path).
	return r.id < before;
}

bool FlipQueue::IsSafeForRendering(VideoOutConfig& cfg, int index, uint64_t before, uint64_t eop_mark) {
	Common::LockGuard lock(m_mutex);
	auto matches = [&cfg, index, before, eop_mark](const auto& r) {
		return r.cfg == &cfg && r.index == index && HoldsBuffer(r, before, eop_mark);
	};
	const bool shown_holds =
	    cfg.flip_status.currentBuffer == index &&
	    (cfg.current_flip_source == FlipRequestSource::GpuEop && cfg.current_flip_eop_order != 0
	         ? cfg.current_flip_eop_order <= eop_mark
	         : cfg.current_flip_id < before);
	// A directly shown buffer stays held after it left the screen, until the display's IdleNotify
	// (the PS5's display engine reading it until the next vblank). Counted like the buffer on screen:
	// a wait placed before the release of the flip that showed it is not held by it.
	const auto& hold          = cfg.holds[index >= 0 && index < VIDEO_OUT_BUFFER_NUM_MAX ? index : 0];
	const bool  display_holds = index >= 0 && index < VIDEO_OUT_BUFFER_NUM_MAX && hold.presents != 0 &&
	                           (hold.source == FlipRequestSource::GpuEop && hold.eop_order != 0
	                                ? hold.eop_order <= eop_mark
	                                : hold.flip_id < before);
	const bool safe = !shown_holds && !display_holds && std::none_of(m_requests.begin(), m_requests.end(), matches) &&
	                  std::none_of(m_cpu_requests.begin(), m_cpu_requests.end(), matches);
	m_gpu_waiting = !safe;
	if (LogFlips()) {
		// The first check that holds a buffer, and the one that lets it go.
		static int      last_index    = -1;
		static uint64_t last_before   = 0;
		static uint64_t last_eop_mark = 0;
		static bool     last_safe     = true;
		if (safe != last_safe || index != last_index || before != last_before || eop_mark != last_eop_mark) {
			last_index    = index;
			last_before   = before;
			last_eop_mark = eop_mark;
			last_safe     = safe;
			std::fprintf(stderr,
			             "flip [%.2f]: buffer %d %s for rendering (current %d from flip %" PRIu64 " eop %" PRIu64
			             ", flips before %" PRIu64 ", releases up to %" PRIu64 ", display holds %u from flip %" PRIu64 ")\n",
			             FlipLogMs(), index, safe ? "safe" : "not safe", cfg.flip_status.currentBuffer, cfg.current_flip_id,
			             cfg.current_flip_eop_order, before, eop_mark, display_holds ? hold.presents : 0u,
			             display_holds ? hold.flip_id : 0);
			for (const auto* queue: {&m_requests, &m_cpu_requests}) {
				for (const auto& r: *queue) {
					if (safe) {
						break;
					}
					std::fprintf(stderr, "\t %s request %" PRIu64 ": buffer %d, state %d, eop %" PRIu64 "\n",
					             queue == &m_requests ? "GPU-side" : "CPU", r.id, r.index, static_cast<int>(r.state), r.eop_order);
				}
			}
		}
	}
	return safe;
}

// A flip whose preparation was refused (the GPU thread is gone) no longer holds its buffer.
void FlipQueue::DropEopOrder(uint64_t request_id) {
	Common::LockGuard lock(m_mutex);
	for (auto* queue: {&m_requests, &m_cancelled_requests}) {
		for (auto& r: *queue) {
			if (r.id == request_id && r.state == RequestState::Reserved) {
				r.eop_order = 0;
			}
		}
	}
}

bool FlipQueue::TakeEopFlip(uint32_t ctx, uint64_t& request_id) {
	if ((ctx & 0x0fffff00u) != VIDEO_OUT_EOP_FLIP_CONTEXT) {
		return false;
	}
	Common::LockGuard lock(m_mutex);
	// A port closed (or a slave request replaced) before the interrupt left the request cancelled;
	// it is still prepared, which retires it.
	for (auto* queue: {&m_requests, &m_cancelled_requests}) {
		const auto request = std::find_if(queue->begin(), queue->end(), [ctx](const auto& r) {
			return r.source == FlipRequestSource::GpuEop && r.state == RequestState::Reserved &&
			       r.eop_order == 0 && EopFlipContext(r.id) == (ctx & 0x0fffffffu);
		});
		if (request != queue->end()) {
			request->eop_order = ++m_eop_order;
			request_id         = request->id;
			PublishKeptLocked(); // before the release counts as run
			m_use.Released(ctx);
			// The release wrote 1 into the label before its interrupt; a Flip that took the buffer off the screen in
			// between saw no EOP order yet and cleared it. With the order given, Flip leaves the label alone.
			if (queue == &m_requests && request->index >= 0 && request->index < VIDEO_OUT_BUFFER_NUM_MAX) {
				std::atomic_ref<uint64_t>(request->cfg->labels[request->index]).store(1, std::memory_order_release);
				// Frame generation: this interrupt comes from the label tracker in GPU order, as the tracker's flip points do,
				// so the last boundary before it is this flip's frame's (titles flip this way through libSceAgc's SetFlip).
				NativeUpscaler::FgNoteFlip(request->index);
			}
			if (LogFlips()) {
				std::fprintf(stderr, "flip [%.2f] %" PRIu64 ": end-of-pipe interrupt 0x%08" PRIx32 "\n", FlipLogMs(),
				             request_id, ctx);
			}
			return true;
		}
	}
	if (LogFlips()) {
		std::fprintf(stderr, "flip [%.2f]: end-of-pipe interrupt 0x%08" PRIx32 " matches no reserved flip\n", FlipLogMs(), ctx);
	}
	return false;
}

bool FlipQueue::OlderPendingOnPort(const Request& r) const {
	auto older = [&r](const Request& o) { return o.cfg == r.cfg && o.id < r.id && o.group != r.group; };
	return std::any_of(m_requests.begin(), m_requests.end(), older) ||
	       std::any_of(m_cpu_requests.begin(), m_cpu_requests.end(), older);
}

// The first group that can be shown: every request of it is ready (none still on the CPU side), and no
// older flip of any of its ports is pending outside it, so each port shows its flips in request order.
// A group that is not ready holds back only its own ports: an EOP flip reserved when its command buffer
// was written (SubmitEopFlip) stays Reserved for the frame's whole GPU time, and the other ports' flips
// do not wait for it.
// A direct request is not Kyty's to present (TryDirect sent it or will), but it still holds back the
// newer flips of its port until the display completed it (OlderPendingOnPort).
uint64_t FlipQueue::ShowableGroupLocked(const VideoOutConfig* except) const {
	for (const auto& owner: m_requests) {
		if (owner.group != owner.id || owner.direct || (except != nullptr && owner.cfg == except)) {
			continue;
		}
		const uint64_t candidate = owner.id;
		if (std::any_of(m_cpu_requests.begin(), m_cpu_requests.end(),
		                [candidate](const auto& r) { return r.group == candidate; }) ||
		    std::any_of(m_requests.begin(), m_requests.end(), [this, candidate](const auto& r) {
			    return r.group == candidate && (r.state != RequestState::Ready || OlderPendingOnPort(r));
		    })) {
			continue;
		}
		return candidate;
	}
	return 0;
}

double FlipQueue::VrrShowableAt(const Vrr::Timing& timing, uint64_t& serial, bool& pending) {
	std::array<VideoOutConfig*, 2> cfgs {}; // the first showable group's port, the first unsent direct flip's
	{
		Common::LockGuard lock(m_mutex);
		serial               = m_vrr_serial;
		pending              = !m_requests.empty() || !m_cpu_requests.empty();
		const uint64_t group = ShowableGroupLocked();
		const auto     owner = std::find_if(m_requests.begin(), m_requests.end(), [group](const auto& r) { return r.id == group; });
		if (group != 0 && owner != m_requests.end()) {
			cfgs[0] = owner->cfg;
		}
		// The display itself holds a direct flip until it is due (HoldsFlips): the vblank then follows the picture.
		if (m_direct_vblank != 0) {
			return m_direct_vblank;
		}
		const auto direct = std::find_if(m_requests.begin(), m_requests.end(), [this](const auto& r) {
			return r.direct && r.state == RequestState::Ready && !OlderUnsentOnPort(r);
		});
		if (direct != m_requests.end() && direct->cfg != cfgs[0]) {
			cfgs[1] = direct->cfg;
		}
	}
	// Ports are members of the driver, so the port outlives the request; Flip and PumpDirect check it again.
	double due = std::numeric_limits<double>::infinity();
	for (auto* cfg: cfgs) {
		if (cfg != nullptr) {
			Common::LockGuard lock(cfg->mutex);
			due = std::min(due, VrrFlipDue(*cfg, timing));
		}
	}
	return due;
}

void FlipQueue::VrrWait(uint64_t serial, double until) {
	Common::LockGuard lock(m_mutex);
	m_vrr_waiting = true;
	for (double now = DirectNow(); m_vrr_serial == serial && now < until; now = DirectNow()) {
		(void)m_vrr_cond.WaitFor(&m_mutex, static_cast<uint32_t>(std::min((until - now) * 1e6 + 1.0, 1e6)));
	}
	m_vrr_waiting = false;
}

// KYTY_PACE_GRACE_V2=<ms> (off by default, at most 5 ms): at fixed refresh, when no flip is ready at a vblank but the
// title has shown a flip at each of the last eight, wait up to <ms> for the one request still recording instead of
// repeating the previous frame for a whole refresh. GT7 at 60 Hz: 2.5 ms halved the intervals over 30 ms (#47).
// Live: KYTY_PACE_GRACE_V2_US=<us> in the live file overrides it while the title runs (0 = off), for A/B in one session.
static int PaceGraceV2Us() {
	static const int start_us = [] {
		const char* value = std::getenv("KYTY_PACE_GRACE_V2");
		if (value == nullptr) {
			return 0;
		}
		const double ms = std::strtod(value, nullptr);
		return ms > 0.0 ? static_cast<int>(std::min(ms, 5.0) * 1000.0) : 0;
	}();
	static const Common::Live::Int live("KYTY_PACE_GRACE_V2_US", start_us);
	const int us = live.Get();
	return us > 0 ? std::min(us, 5000) : 0;
}

void FlipQueue::LogStamps(double vblank_late) {
	if (!LogFlips()) {
		return;
	}
	m_vblanks_late.Add(vblank_late);
	if (!m_vblanks_late.Full()) {
		return;
	}
	const auto v = m_vblanks_late.Take(), f = m_flips_late.Take();
	std::fprintf(stderr,
	             "video out: times read behind the due ones: %zu vblanks: mean %.1f us, 99 %% within %.1f, max %.1f; %zu flips: mean %.1f us, 99 %% within %.1f, max %.1f; the title is given the "
	             "%s\n",
	             v.n, v.mean * 1e6, v.p99 * 1e6, v.max * 1e6, f.n, f.mean * 1e6, f.p99 * 1e6, f.max * 1e6,
	             g_stamp_due.load(std::memory_order_relaxed) ? "due ones (KYTY_VIDEO_OUT_STAMP_DUE=1)" : "ones read");
}

bool FlipQueue::Flip(bool vrr, double now) {
	const VideoOutConfig* first     = nullptr;
	bool                  presented = FlipGroup(vrr, now, nullptr, &first);
	// A title with a headset flips the main port and the headset's for every frame. One of them a vblank made that two
	// vblanks a frame.
	if (first != nullptr && HeadsetOnTv()) {
		const VideoOutConfig* second = nullptr;
		presented                    = FlipGroup(vrr, now, first, &second) || presented;
	}
	return presented;
}

bool FlipQueue::FlipGroup(bool vrr, double now, const VideoOutConfig* except, const VideoOutConfig** port) {
	KYTY_PROFILER_BLOCK("FlipQueue::Flip");

	const int  grace_setting = PaceGraceV2Us();
	// (the headset's port, flipped after the main one of the same vblank, is not waited for)
	const int  grace_us      = vrr || except != nullptr ? 0 : grace_setting;
	const bool grace         = grace_us > 0;
	m_mutex.Lock();
	const double checked = grace ? FlipLogMs() : 0.0;
	uint64_t     group   = ShowableGroupLocked(except);
	if (grace && group == 0) {
		// Only the request the title is recording right now (or a lone non-direct CPU reservation) can be waited for;
		// anything else that is not ready would not become ready within a fraction of a refresh.
		auto eligible = [this] {
			if (m_requests.empty()) {
				return m_cpu_requests.size() <= 1 && (m_cpu_requests.empty() || !m_cpu_requests.front().direct);
			}
			return m_requests.size() == 1 && m_cpu_requests.empty() && !m_requests.front().direct &&
			       m_requests.front().state == RequestState::Recording;
		};
		// Eight flips shown at consecutive fixed ticks: 8 refreshes of the output's period (16.67 ms at 60 Hz, 20 ms at
		// 50 Hz, 8.34 ms at 120 Hz) plus 6 ms of slack.
		const double period_ms = 1000.0 / static_cast<double>(std::max<uint32_t>(TitleVblankHzNow(), 1u));
		const double oldest    = m_grace_shown[m_grace_next];
		if (oldest > 0.0 && checked >= oldest && checked - oldest <= 8.0 * period_ms + 6.0 && eligible()) {
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(grace_us);
			m_grace_waiting     = true;
			do {
				const auto left =
				    std::chrono::duration_cast<std::chrono::microseconds>(deadline - std::chrono::steady_clock::now()).count();
				if (left <= 0) {
					break;
				}
				(void)m_grace_cond_var.WaitFor(&m_mutex, static_cast<uint32_t>(left));
				group = ShowableGroupLocked(except);
			} while (group == 0 && eligible());
			m_grace_waiting = false;
		}
	}
	if (grace_setting > 0 && except == nullptr && (vrr || group == 0)) {
		m_grace_shown.fill(0.0);
	}
	if (group == 0) {
		m_mutex.Unlock();
		return false;
	}
	*port = std::find_if(m_requests.begin(), m_requests.end(), [group](const auto& r) { return r.id == group; })->cfg;
	std::array<Request, VideoOutDriver::Impl::VIDEO_OUT_BUSES.size()> requests {};
	size_t count = 0;
	for (auto& request: m_requests) {
		if (request.group == group) {
			EXIT_IF(count == requests.size());
			request.state = RequestState::Presenting;
			requests[count++] = request;
		}
	}
	m_mutex.Unlock();

	// Present and complete the whole group at one Vblank, taking the port locks in bus order. The
	// present runs without them: Cancel waits for Presenting requests, so their frames and ports
	// stay valid.
	std::sort(requests.begin(), requests.begin() + count,
	          [](const auto& a, const auto& b) { return a.cfg->bus < b.cfg->bus; });
	bool       due    = true;
	const auto timing = vrr ? VrrTimingNow() : Vrr::Timing {};
	std::array<Graphics::Presenter::Layer, VideoOutDriver::Impl::VIDEO_OUT_BUSES.size()> layers {};
	size_t                      layer_count = 0;
	Graphics::Presenter::Frame* hidden      = nullptr; // The main port behind the headset image, or a headset port that shows none.
	const bool                  on_tv       = HeadsetOnTv();
	for (size_t i = 0; i < count; i++) {
		auto&             r = requests[i];
		Common::LockGuard lock(r.cfg->mutex);
		due &= r.cfg->generation == r.generation;
		if (r.id == group) {
			due &= vrr ? IsFlipDueLocked(*r.cfg, now, timing) : IsFlipDueLocked(*r.cfg);
		}
		if ((r.cfg->bus == VIDEO_OUT_BUS_TYPE_MAIN && on_tv) || (r.cfg->bus == VIDEO_OUT_BUS_TYPE_HMD2_MAIN && !on_tv)) {
			hidden = r.frame;
		} else if (!r.shown) {
			const bool headset    = r.cfg->bus == VIDEO_OUT_BUS_TYPE_HMD2_MAIN;
			layers[layer_count++] = {r.frame, headset ? VIDEO_OUT_BUS_TYPE_MAIN : r.cfg->bus,
			                         r.premultiplied_alpha};
		}
	}
	if (due) {
		if (hidden != nullptr) {
			m_presenter.Discard(*hidden);
		}
		if (layer_count != 0) {
			m_presenter.Present(std::span(layers.data(), layer_count));
		}
		if (requests[0].cfg->bus == 0) {
			Graphics::PerformanceOverlayRecordFlip(m_width, m_height);
		}
	}

	for (size_t i = 0; i < count; i++) {
		requests[i].cfg->mutex.Lock();
	}
	m_mutex.Lock();
	for (auto it = m_requests.begin(); it != m_requests.end();) {
		if (it->group != group) {
			++it;
			continue;
		}
		if (!due) {
			it++->state = RequestState::Ready;
			continue;
		}
		auto&     r        = *it;
		const int previous = r.cfg->flip_status.currentBuffer;
		if (r.cfg->bus == VIDEO_OUT_BUS_TYPE_MAIN) {
			m_early.Flipped(r.cfg->vblank_status.count - r.cfg->flip_vblank, r.shown);
		}
		r.cfg->flip_vblank = r.cfg->vblank_status.count;
		if (vrr) {
			r.cfg->vrr_flip_time = now;
			m_last_shown_submit  = r.submit_time;
			m_last_shown_ready   = r.ready_time;
		}
		r.cfg->flip_status.count++;
		const double at_stamp = DirectNow();
		const double released = Stamp::Flip(Stamp::Vblank(m_vblank_due, at_stamp, m_vblank_period), r.ready_time, at_stamp);
		if (LogFlips()) m_flips_late.Add(at_stamp - released);
		r.cfg->flip_stamp                           = std::max(released, r.cfg->flip_stamp);
		const auto times                            = TimesAt(r.cfg->flip_stamp, r.cfg->flip_given);
		r.cfg->flip_status.processTime              = times.process_us;
		r.cfg->flip_status.processTimeCounter       = times.process_counter;
		r.cfg->flip_status.tsc                      = times.tsc;
		r.cfg->flip_status.submitTsc                = r.submit_tsc;
		r.cfg->flip_status.submitProcessTimeCounter = r.submit_ptc;
		r.cfg->flip_status.flipArg                  = r.flip_arg;
		r.cfg->flip_status.currentBuffer            = r.index;
		r.cfg->current_flip_id                      = r.id;
		r.cfg->current_flip_source                  = r.source;
		r.cfg->current_flip_eop_order               = r.eop_order;
		r.cfg->last_shown_direct                    = false;
		if (r.cfg->bus != VIDEO_OUT_BUS_TYPE_MAIN) {
			m_side_shown.insert(r.cfg);
		}
		// The buffer this flip takes off the screen is safe for rendering again (MaybeClearLabelLocked);
		// one shown directly before stays held until the display's IdleNotify.
		if (previous >= 0 && previous < VIDEO_OUT_BUFFER_NUM_MAX && previous != r.index) {
			if (r.cfg->holds[previous].presents != 0) {
				r.cfg->holds[previous].since = DirectNow();
			}
			MaybeClearLabelLocked(*r.cfg, previous, r.id);
		}
		if (LogFlips()) {
			std::fprintf(stderr, "flip [%.2f] %" PRIu64 ": buffer %d displayed\n", FlipLogMs(), r.id, r.index);
		}
		r.cfg->flip_status.flipPendingNum--;
		r.cfg->flip_status.gcQueueNum -= r.source == FlipRequestSource::GpuEop;
		TriggerVideoOutEvents(*r.cfg, VideoOutEventKind::Flip, reinterpret_cast<void*>(r.flip_arg));
		r.cfg->vblank_cond.SignalAll();
		it = m_requests.erase(it);
	}
	if (grace) {
		if (due) {
			m_grace_shown[m_grace_next] = checked;
			m_grace_next = (m_grace_next + 1) % m_grace_shown.size();
		} else {
			m_grace_shown.fill(0.0);
		}
	}
	SignalDoneLocked();
	m_submit_slot_cond_var.SignalAll();
	m_mutex.Unlock();
	for (size_t i = count; i != 0; i--) {
		requests[i - 1].cfg->mutex.Unlock();
	}
	// Direct requests that waited behind this one go to the display now.
	if (due && m_direct != nullptr) {
		PumpDirect();
	}
	if (due) {
		Graphics::RenderDocOnGuestFlip(m_presenter.Renderer());
		if (Config::GraphicsDebugDumpEnabled() &&
		    Config::GetPrintfDirection() != Config::LogDirection::Silent) {
			LOGF("Flip done: %d\n", requests[0].index);
		}
	}
	return due;
}

void FlipQueue::ShowEarly() {
	m_mutex.Lock();
	const uint64_t group = ShowableGroupLocked();
	Request*       only  = nullptr; // a flip of the main port, by itself
	for (auto& r: m_requests) {
		if (r.group == group && group != 0) {
			only = only == nullptr && r.id == group && r.cfg->bus == VIDEO_OUT_BUS_TYPE_MAIN && r.frame != nullptr ? &r : nullptr;
			if (only == nullptr) break;
		}
	}
	if (only == nullptr || HeadsetOnTv()) {
		m_mutex.Unlock();
		return;
	}
	only->state     = RequestState::Presenting; // (Cancel waits for it, as in Flip)
	const Request r = *only;
	m_mutex.Unlock();

	bool show = false;
	{
		Common::LockGuard lock(r.cfg->mutex);
		show = r.cfg->generation == r.generation && !r.cfg->last_shown_direct && m_early.May(r.cfg->vblank_status.count - r.cfg->flip_vblank, FlipRateOf(*r.cfg));
	}
	if (show) {
		const Graphics::Presenter::Layer layer {r.frame, r.cfg->bus, r.premultiplied_alpha};
		m_presenter.Present(std::span(&layer, 1));
	}

	Common::LockGuard lock(m_mutex);
	const auto        it = std::find_if(m_requests.begin(), m_requests.end(), [&r](const auto& o) { return o.id == r.id; });
	it->state            = RequestState::Ready;
	it->shown            = show;
	it->frame            = show ? nullptr : r.frame;
	SignalDoneLocked();
}

bool FlipQueue::OlderUnsentOnPort(const Request& r) const {
	auto older = [&r](const Request& o) {
		return o.cfg == r.cfg && o.id < r.id && (!o.direct || o.state == RequestState::Ready);
	};
	return std::any_of(m_requests.begin(), m_requests.end(), older) ||
	       std::any_of(m_cpu_requests.begin(), m_cpu_requests.end(), older);
}

void FlipQueue::MaybeClearLabelLocked(VideoOutConfig& cfg, int index, uint64_t except_id) {
	if (index < 0 || index >= VIDEO_OUT_BUFFER_NUM_MAX || index == cfg.flip_status.currentBuffer ||
	    cfg.holds[index].presents != 0) {
		return;
	}
	auto shows = [&cfg, index, except_id](const Request& o) {
		return o.cfg == &cfg && o.index == index && o.id != except_id &&
		       !(o.source == FlipRequestSource::GpuEop && o.state == RequestState::Reserved && o.eop_order == 0);
	};
	if (std::any_of(m_requests.begin(), m_requests.end(), shows) ||
	    std::any_of(m_cpu_requests.begin(), m_cpu_requests.end(), shows)) {
		return;
	}
	std::atomic_ref<uint64_t>(cfg.labels[index]).store(0, std::memory_order_release);
}

// Whether the system overlay or a debug path needs Kyty's presenter for this flip. On the PS5 the
// system software draws its UI on a display plane of its own; here Kyty's presenter draws it into
// the frame, so while it is visible the frame is a Vulkan copy.
// Unless the display gives it a plane of its own too (DrawsOverDirect), as on the PS5.
static bool DirectBlockedByHost(Graphics::Presenter& presenter) {
	// DirectPresentWanted() is false too while a flip dump is wanted (KYTY_NATIVE_GPU_DUMP_FLIPS, a
	// pending "dump N" on the control socket): dumps run in ShadowOnFlip, at the Vulkan path's preparation.
	// Frame generation takes every flip, for it shows pictures of its own between them; the buffer can be what it takes (Lend).
	if (!Graphics::NativeGpu::DirectPresentWanted() || !Graphics::DirectPresentLive() || presenter.HdrSwapchainEverUsed() || presenter.HoldsFrames()) {
		return true;
	}
	if (presenter.DrawsOverDirect()) {
		return false;
	}
	const auto visual = Graphics::GetSystemOverlayVisualState();
	return visual.active || visual.external || Graphics::PerformanceOverlayEnabled();
}

bool FlipQueue::TakesDirectLocked(const VideoOutConfig& cfg, const Request& r) const {
	if (m_direct_off || m_direct_failed || !m_direct->Usable() || !cfg.opened || cfg.generation != r.generation || r.index < 0 ||
	    r.index >= VIDEO_OUT_BUFFER_NUM_MAX) {
		return false;
	}
	const auto& slot = cfg.direct[r.index];
	// Shown 1:1 on the window, alone, as the title wrote it: a registered direct buffer of the main
	// port, no flip master or slave, no headset image or other port composed over it, no colour change.
	return slot.pixmap != 0 && cfg.buffers[r.index].Occupied() && cfg.buffers[r.index].data_address == slot.address &&
	       cfg.bus == VIDEO_OUT_BUS_TYPE_MAIN && cfg.master == nullptr && cfg.slave_count == 0 && r.group == r.id &&
	       !HeadsetOnTv() && m_side_shown.empty() && cfg.gamma == 1.0f && !Graphics::PostFx::Active() &&
	       (cfg.output_mode == VIDEO_OUT_OUTPUT_MODE_DEFAULT || cfg.output_mode == VIDEO_OUT_OUTPUT_MODE_119_88HZ) &&
	       m_direct->WindowIs(slot.width, slot.height);
}

bool FlipQueue::GoesDirect(uint32_t ctx) {
	if (m_direct == nullptr || (ctx & 0x0fffff00u) != VIDEO_OUT_EOP_FLIP_CONTEXT || DirectBlockedByHost(m_presenter)) {
		return false;
	}
	const auto reserved = [ctx](const Request& r) {
		return r.source == FlipRequestSource::GpuEop && r.state == RequestState::Reserved && r.eop_order == 0 &&
		       EopFlipContext(r.id) == (ctx & 0x0fffffffu);
	};
	VideoOutConfig* cfg = nullptr;
	{
		Common::LockGuard lock(m_mutex);
		if (const auto it = std::find_if(m_requests.begin(), m_requests.end(), reserved); it != m_requests.end()) {
			cfg = it->cfg;
		}
	}
	if (cfg == nullptr) {
		return false;
	}
	Common::LockGuard cfg_lock(cfg->mutex);
	Common::LockGuard lock(m_mutex);
	const auto        it = std::find_if(m_requests.begin(), m_requests.end(), reserved);
	return it != m_requests.end() && it->cfg == cfg && TakesDirectLocked(*cfg, *it);
}

bool FlipQueue::DisplayKeeps(VideoOutConfig& cfg, int index, std::span<const uint32_t> flips, bool passed) {
	if (m_direct == nullptr || index < 0 || index >= VIDEO_OUT_BUFFER_NUM_MAX) {
		return false;
	}
	const bool        lends  = Lends();
	const bool        direct = lends || !DirectBlockedByHost(m_presenter); // a flip that is decided now could go to the display
	Common::LockGuard cfg_lock(cfg.mutex);
	Common::LockGuard lock(m_mutex);
	const auto        brings = [&](const Request& r) {
        if (r.cfg != &cfg || r.index != index) {
            return false;
        }
        if (!r.direct && (!direct || r.state != RequestState::Reserved || !TakesDirectLocked(cfg, r))) {
            return false; // Kyty's presenter shows a copy
        }
        // An EOP flip has the buffer from its release on. On the GPU the releases ahead of the wait come first.
        return r.source != FlipRequestSource::GpuEop || r.eop_order != 0 ||
               std::find(flips.begin(), flips.end(), EopFlipContext(r.id)) != flips.end();
	};
	const bool unseen = m_cpu_flips && !passed && direct && !m_direct_off && cfg.direct[index].pixmap != 0;
	const bool keeps  = cfg.holds[index].presents != 0 || unseen || std::any_of(m_requests.begin(), m_requests.end(), brings) ||
	                   std::any_of(m_cpu_requests.begin(), m_cpu_requests.end(), brings);
	m_native_waiting  = m_native_waiting || keeps;
	if (passed) {
		m_lend.AtWait(index, keeps && lends, DirectNow());
	}
	return keeps;
}

bool FlipQueue::TryDirect(uint64_t request_id, bool complete_follows) {
	if (m_direct == nullptr || DirectBlockedByHost(m_presenter)) {
		return false;
	}
	VideoOutConfig* cfg = nullptr;
	{
		Common::LockGuard lock(m_mutex);
		if (m_direct_off || m_direct_failed) {
			return false;
		}
		for (const auto* queue: {&m_requests, &m_cpu_requests}) {
			for (const auto& r: *queue) {
				if (r.id == request_id) {
					cfg = r.cfg;
				}
			}
		}
		if (cfg == nullptr) {
			return false; // cancelled: the Vulkan path retires it
		}
	}
	Common::LockGuard cfg_lock(cfg->mutex);
	Common::LockGuard lock(m_mutex);
	std::list<Request>* queue = &m_requests;
	auto it = std::find_if(m_requests.begin(), m_requests.end(), [request_id](const auto& r) { return r.id == request_id; });
	if (it == m_requests.end()) {
		queue = &m_cpu_requests;
		it    = std::find_if(m_cpu_requests.begin(), m_cpu_requests.end(),
		                     [request_id](const auto& r) { return r.id == request_id; });
		if (it == m_cpu_requests.end()) {
			return false;
		}
	}
	if (it->state != RequestState::Reserved || it->cfg != cfg || !TakesDirectLocked(*cfg, *it)) {
		return false;
	}
	const uint32_t pixmap = cfg->direct[it->index].pixmap;
	if (it->frame != nullptr) {
		m_presenter.Discard(*it->frame); // copied ahead (PrepareAhead), when it was not to be a direct flip yet
	}
	if (queue == &m_cpu_requests) {
		// In request order, as Prepare moves it.
		const auto position = std::find_if(m_requests.begin(), m_requests.end(),
		                                   [request_id](const auto& o) { return o.id > request_id; });
		it = m_requests.insert(position, *it);
		m_cpu_requests.erase(std::find_if(m_cpu_requests.begin(), m_cpu_requests.end(),
		                                  [request_id](const auto& o) { return o.id == request_id; }));
	}
	it->state      = RequestState::Ready;
	it->ready_time = DirectNow();
	it->direct     = true;
	it->frame      = nullptr;
	it->pixmap     = pixmap;
	VrrChangedLocked();
	if (complete_follows) {
		m_direct_noop_completes.insert(request_id);
	}
	if (LogFlips()) {
		std::fprintf(stderr, "flip [%.2f] %" PRIu64 ": buffer %d goes to the display directly (mode %d)\n", FlipLogMs(),
		             request_id, it->index, it->flip_mode);
	}
	PumpDirectLocked(*cfg, DirectNow());
	return true;
}

bool FlipQueue::PumpDirectLocked(VideoOutConfig& cfg, double now) {
	bool sent = false;
	for (auto it = m_requests.begin(); it != m_requests.end();) {
		auto& r = *it;
		if (r.cfg != &cfg || !r.direct || r.state != RequestState::Ready) {
			++it;
			continue;
		}
		// The port is closing: Cancel retires its requests.
		if (!cfg.opened || cfg.generation != r.generation || OlderUnsentOnPort(r)) {
			break;
		}
		if (cfg.direct[r.index].pixmap != r.pixmap) {
			// The buffer was unregistered or its attribute changed after this flip was requested: its
			// pixmap is gone. The flip counts as shown and skipped.
			std::fprintf(stderr, "direct present: flip %" PRIu64 " of buffer %d skipped, its pixmap is gone\n", r.id,
			             r.index);
			it = CompleteDirectLocked(it, now);
			continue;
		}
		const bool async = r.flip_mode == VIDEO_OUT_FLIP_MODE_HSYNC;
		// Under VRR the display shows a flip when it comes, so it is sent when it is due by time, as
		// Flip shows a Vulkan one (IsFlipDueLocked); until then it stays ready, and the vblank thread,
		// which wakes for it (VrrShowableAt), sends it. Where the display counts that time itself, as the PS5's
		// does, a flip goes to it at once.
		const bool vrr   = !async && Vrr::Active();
		const bool holds = m_direct->HoldsFlips();
		if (vrr && !holds && !m_direct_failed && !IsFlipDueLocked(cfg, now, VrrTimingNow())) {
			break;
		}
		r.state           = RequestState::Presenting;
		r.direct_sent     = now;
		r.direct_deadline = now;
		if (m_direct_failed) {
			// Not sent; the watchdog completes it as skipped on its next tick.
			++it;
			continue;
		}
		// FIFO by target MSC: each flip stays on screen for at least `interval` vblanks (the flip
		// rate), the next free vblank when nothing is queued; an immediate (HSYNC) flip goes at once.
		// Under VRR time keeps the flip rate (above), and the flip goes at the next free vblank.
		const uint64_t interval = vrr ? 1 : static_cast<uint64_t>(FlipRateOf(cfg)) + 1;
		const uint64_t last_msc = m_direct->LastMsc();
		uint64_t       target   = 0;
		if (!async && cfg.direct_last_target != 0) {
			target = std::max(cfg.direct_last_target + interval, last_msc + 1);
		}
		const double stands = Vrr::FlipDue(0.0, FlipRateOf(cfg), VrrTimingNow()); // the shortest time the flip before it is shown
		if (!m_direct->Present(r.pixmap, r.id, target, async, static_cast<uint64_t>(stands * 1e9), Vrr::InUseOnDisplay())) {
			std::fprintf(stderr, "direct present: sending flip %" PRIu64 " failed; flips take the Vulkan path from now on\n",
			             r.id);
			m_direct_off    = true;
			m_direct_failed = true;
			++it;
			continue;
		}
		cfg.direct_last_target = target != 0 ? target : last_msc + 1;
		if (vrr) {
			cfg.vrr_flip_time = now;
		}
		sent = true;
		// 250 ms after the vblank it is due at (counted at 30 Hz, so a 120 Hz output is not shorter); a display that
		// holds flips shows those before it first.
		r.direct_deadline = now + m_direct->Patience() +
		                    (holds ? stands * m_direct->InFlight() : static_cast<double>(target > last_msc ? target - last_msc : 1) / 30.0);
		HoldLocked(cfg, r, now);
		if (LogFlips()) {
			std::fprintf(stderr,
			             "flip [%.2f] %" PRIu64 ": buffer %d sent to the display (target msc %" PRIu64 "%s, last %" PRIu64
			             ", held by %u presents)\n",
			             FlipLogMs(), r.id, r.index, target, async ? ", async" : (vrr ? ", VRR" : ""), last_msc,
			             cfg.holds[r.index].presents);
		}
		++it;
	}
	return sent;
}

void FlipQueue::HoldLocked(VideoOutConfig& cfg, const Request& r, double now) {
	auto& hold     = cfg.holds[r.index];
	hold.presents++;
	hold.flip_id   = r.id;
	hold.source    = r.source;
	hold.eop_order = r.eop_order;
	hold.since     = now;
	m_direct_tokens[r.id] = {&cfg, r.index};
}

bool FlipQueue::PumpDirect() {
	VideoOutConfig* cfg = nullptr;
	{
		Common::LockGuard lock(m_mutex);
		const auto        ready = std::find_if(m_requests.begin(), m_requests.end(), [](const auto& r) {
            return r.direct && r.state == RequestState::Ready;
        });
		if (ready == m_requests.end()) {
			return false;
		}
		cfg = ready->cfg;
	}
	Common::LockGuard cfg_lock(cfg->mutex);
	Common::LockGuard lock(m_mutex);
	return PumpDirectLocked(*cfg, DirectNow());
}

std::list<FlipQueue::Request>::iterator FlipQueue::CompleteDirectLocked(std::list<Request>::iterator it, double now) {
	auto&     r        = *it;
	auto&     cfg      = *r.cfg;
	const int previous = cfg.flip_status.currentBuffer;
	cfg.flip_vblank    = cfg.vblank_status.count;
	cfg.flip_status.count++;
	cfg.flip_status.processTime              = LibKernel::KernelGetProcessTime();
	cfg.flip_status.processTimeCounter       = LibKernel::KernelGetProcessTimeCounter();
	cfg.flip_status.tsc                      = LibKernel::KernelReadTsc();
	cfg.flip_status.submitTsc                = r.submit_tsc;
	cfg.flip_given                           = {cfg.flip_status.processTime, cfg.flip_status.processTimeCounter, cfg.flip_status.tsc};
	cfg.flip_stamp                           = now; // (when the display said so; it has its own vblank)
	cfg.flip_status.submitProcessTimeCounter = r.submit_ptc;
	cfg.flip_status.flipArg                  = r.flip_arg;
	cfg.flip_status.currentBuffer            = r.index;
	cfg.current_flip_id                      = r.id;
	cfg.current_flip_source                  = r.source;
	cfg.current_flip_eop_order               = r.eop_order;
	cfg.last_shown_direct                    = true;
	cfg.direct_shown++;
	cfg.flip_status.flipPendingNum--;
	cfg.flip_status.gcQueueNum -= r.source == FlipRequestSource::GpuEop;
	cfg.vblank_cond.SignalAll();
	// The buffer it took off the screen: one shown by Kyty's presenter is free now; one shown directly
	// is still the display's until its IdleNotify.
	if (previous >= 0 && previous < VIDEO_OUT_BUFFER_NUM_MAX && previous != r.index) {
		if (cfg.holds[previous].presents != 0) {
			cfg.holds[previous].since = now;
		}
		MaybeClearLabelLocked(cfg, previous, r.id);
	}
	if (LogFlips()) {
		std::fprintf(stderr, "flip [%.2f] %" PRIu64 ": buffer %d displayed directly\n", FlipLogMs(), r.id, r.index);
	}
	TriggerVideoOutEvents(cfg, VideoOutEventKind::Flip, reinterpret_cast<void*>(r.flip_arg));
	auto next = m_requests.erase(it);
	SignalDoneLocked();
	m_submit_slot_cond_var.SignalAll();
	return next;
}

void FlipQueue::OnDirectComplete(uint64_t token, uint64_t msc, uint64_t ust_us, Graphics::DirectCompleteMode mode) {
	VideoOutConfig* cfg = nullptr;
	{
		Common::LockGuard lock(m_mutex);
		// Its port was closed meanwhile.
		if (const auto cancelled = std::find_if(m_cancelled_requests.begin(), m_cancelled_requests.end(),
		                                        [token](const auto& r) { return r.id == token && r.direct; });
		    cancelled != m_cancelled_requests.end()) {
			m_cancelled_requests.erase(cancelled);
			return;
		}
		const auto t = m_direct_tokens.find(token);
		if (t == m_direct_tokens.end()) {
			return;
		}
		cfg = t->second.cfg;
	}
	bool     disable = false;
	bool     main    = false;
	uint32_t width   = 0;
	uint32_t height  = 0;
	{
		Common::LockGuard cfg_lock(cfg->mutex);
		Common::LockGuard lock(m_mutex);
		const auto        it = std::find_if(m_requests.begin(), m_requests.end(), [token](const auto& r) {
            return r.id == token && r.direct && r.state == RequestState::Presenting;
        });
		if (it == m_requests.end()) {
			return; // the watchdog completed it already
		}
		const double now = DirectNow();
		if (LogFlips()) {
			std::fprintf(stderr, "flip [%.2f] %" PRIu64 ": the display completed it (mode %d, msc %" PRIu64 ", %.2f ms after sending)\n",
			             FlipLogMs(), token, static_cast<int>(mode), msc, (now - it->direct_sent) * 1e3);
		}
		CompleteDirectLocked(it, now);
		// The vblank that shows it comes now, and a later Vulkan flip is timed from it.
		if (m_direct->HoldsFlips() && Vrr::Active()) {
			cfg->vrr_flip_time = ust_us != 0 ? static_cast<double>(ust_us) * 1e-6 : now;
			m_direct_vblank    = now;
			VrrChangedLocked();
		}
		switch (mode) {
			case Graphics::DirectCompleteMode::Flip: m_copy_streak = 0; break;
			case Graphics::DirectCompleteMode::Copy:
				// Xwayland copies the pixmap into the window instead of handing it to gamescope: a blit on
				// the shared gfx pipe, more work than Kyty's own path.
				if (++m_copy_streak >= 3 && !m_direct_off) {
					m_direct_off = true;
					disable      = true;
				}
				break;
			case Graphics::DirectCompleteMode::Skip:
			case Graphics::DirectCompleteMode::Lost:
				// A lost present (the connection died, or the X server refused it) counts as shown, so
				// the title goes on; the flips after it take the Vulkan path.
				if (mode == Graphics::DirectCompleteMode::Lost) {
					m_direct_off = true;
				}
				if (++m_direct_skips <= 10 || m_direct_skips % 600 == 0) {
					std::fprintf(stderr, "direct present: flip %" PRIu64 " %s (%" PRIu64 " so far)\n", token,
					             mode == Graphics::DirectCompleteMode::Skip ? "skipped by the display" : "lost",
					             m_direct_skips);
				}
				break;
		}
		main   = cfg->bus == VIDEO_OUT_BUS_TYPE_MAIN;
		width  = m_width;
		height = m_height;
		PumpDirectLocked(*cfg, now);
	}
	if (disable) {
		m_direct->Disable("Xwayland copies the buffers instead of flipping them");
	}
	if (main) {
		Graphics::PerformanceOverlayRecordFlip(width, height);
	}
	Graphics::NativeGpu::ShadowOnDirectFlip();
	if (mode == Graphics::DirectCompleteMode::Flip) {
		m_presenter.OnDirectShown();
	}
}

void FlipQueue::OnDirectIdle(uint64_t token) {
	VideoOutConfig* cfg = nullptr;
	{
		Common::LockGuard lock(m_mutex);
		const auto        t = m_direct_tokens.find(token);
		if (t == m_direct_tokens.end()) {
			return;
		}
		cfg = t->second.cfg;
	}
	Common::LockGuard cfg_lock(cfg->mutex);
	Common::LockGuard lock(m_mutex);
	const auto        t = m_direct_tokens.find(token);
	if (t == m_direct_tokens.end()) {
		return; // the watchdog dropped the hold
	}
	const int index = t->second.index;
	m_direct_tokens.erase(t);
	auto& hold = cfg->holds[index];
	if (hold.presents != 0) {
		hold.presents--;
	}
	if (LogFlips()) {
		std::fprintf(stderr, "flip [%.2f] %" PRIu64 ": the display released buffer %d (still held by %u)\n", FlipLogMs(),
		             token, index, hold.presents);
	}
	if (hold.presents == 0) {
		hold = DisplayHold {};
		MaybeClearLabelLocked(*cfg, index, 0);
	}
	// A GPU thread parked in a wait for this buffer (WaitFlipDone) checks again.
	SignalDoneLocked();
}

void FlipQueue::OnDirectLost() {
	Common::LockGuard lock(m_mutex);
	if (!m_direct_failed) {
		std::fprintf(stderr, "direct present: the connection to the display is lost; flips take the Vulkan path\n");
	}
	m_direct_off    = true;
	m_direct_failed = true;
}

void FlipQueue::DirectWatchdog(double now) {
	if (m_direct == nullptr) {
		return;
	}
	// The ports with direct requests or display holds (only the main port has them).
	std::array<VideoOutConfig*, VideoOutDriver::Impl::VIDEO_OUT_NUM_MAX> cfgs {};
	size_t                                                              count = 0;
	auto add = [&cfgs, &count](VideoOutConfig* cfg) {
		if (std::find(cfgs.begin(), cfgs.begin() + count, cfg) == cfgs.begin() + count && count < cfgs.size()) {
			cfgs[count++] = cfg;
		}
	};
	{
		Common::LockGuard lock(m_mutex);
		// Requests of a closed port whose CompleteNotify never came.
		std::erase_if(m_cancelled_requests, [now](const auto& r) {
			return r.direct && r.state == RequestState::Presenting && now > r.direct_deadline;
		});
		for (const auto& r: m_requests) {
			if (r.direct) {
				add(r.cfg);
			}
		}
		for (const auto& [token, held]: m_direct_tokens) {
			add(held.cfg);
		}
	}
	bool disable = false;
	for (size_t i = 0; i < count; i++) {
		auto&             cfg = *cfgs[i];
		Common::LockGuard cfg_lock(cfg.mutex);
		Common::LockGuard lock(m_mutex);
		// A flip the display has not completed 250 ms after its vblank (DirectPresenter::Patience) never will be:
		// the display stopped answering. Direct presentation ends for the session and what was sent counts as
		// shown and skipped, so the title, its flip status and its waits go on.
		const bool expired = m_direct_failed || std::any_of(m_requests.begin(), m_requests.end(), [&cfg, now](const auto& r) {
			                     return r.cfg == &cfg && r.direct && r.state == RequestState::Presenting &&
			                            now > r.direct_deadline;
		                     });
		if (expired) {
			if (!m_direct_failed) {
				std::fprintf(stderr, "direct present: the display did not complete a flip %.0f ms after its vblank; flips "
				                     "take the Vulkan path from now on\n",
				             m_direct->Patience() * 1e3);
				disable = true;
			}
			m_direct_off    = true;
			m_direct_failed = true;
			for (auto it = m_requests.begin(); it != m_requests.end();) {
				if (it->cfg == &cfg && it->direct && it->state == RequestState::Presenting) {
					it = CompleteDirectLocked(it, now);
				} else {
					++it;
				}
			}
			// The rest, once the requests before them have reached the display.
			PumpDirectLocked(cfg, now);
		}
		// A buffer off the screen whose IdleNotify has not come within 1 s: the display let it go
		// without saying so, or never will. (One that is still to be shown is not off the screen: the display can
		// take longer than that when it is set up anew.)
		const auto to_come = [&](int index) {
			return std::any_of(m_requests.begin(), m_requests.end(), [&](const auto& r) {
				return r.cfg == &cfg && r.direct && r.state == RequestState::Presenting && r.index == index;
			});
		};
		for (int index = 0; index < VIDEO_OUT_BUFFER_NUM_MAX; index++) {
			// Or it cannot say so any more: work that waits for the buffer (DisplayKeeps) must not wait for that.
			auto& hold = cfg.holds[index];
			if (hold.presents == 0 ||
			    (!m_direct_failed && (index == cfg.flip_status.currentBuffer || now - hold.since <= 1.0 || to_come(index)))) {
				continue;
			}
			if (!m_direct_failed) {
				std::fprintf(stderr, "direct present: buffer %d had no IdleNotify for %.0f ms after it left the screen; "
				                     "released\n",
				             index, (now - hold.since) * 1e3);
			}
			std::erase_if(m_direct_tokens, [&cfg, index](const auto& entry) {
				return entry.second.cfg == &cfg && entry.second.index == index;
			});
			hold = DisplayHold {};
			MaybeClearLabelLocked(cfg, index, 0);
			SignalDoneLocked();
		}
	}
	if (disable) {
		m_direct->Disable("the display stopped answering");
	}
}

void FlipQueue::GetFlipStatus(VideoOutConfig& cfg, VideoOutFlipStatus& out) {
	Common::LockGuard lock(cfg.mutex);

	out = cfg.flip_status;
}

KYTY_SYSV_ABI int VideoOutSetFlipMaster(int slave_handle, int master_handle) {
	PRINT_NAME();
	return DriverState().SetFlipMaster(slave_handle, master_handle);
}

KYTY_SYSV_ABI int VideoOutClearFlipMaster(int slave_handle) {
	PRINT_NAME();
	return DriverState().ClearFlipMaster(slave_handle);
}

KYTY_SYSV_ABI void VideoOutAddBufferAttributeOption(VideoOutBufferAttribute2* attribute,
                                                   uint64_t option) {
	PRINT_NAME();
	EXIT_IF(attribute == nullptr);
	attribute->option |= option;
}

KYTY_SYSV_ABI int VideoOutOpen(int user_id, int bus_type, int index, const void* param) {
	PRINT_NAME();

	EXIT_NOT_IMPLEMENTED(user_id != 255 && user_id != 0);
	LOGF("\t param = 0x%016" PRIx64 "\n", reinterpret_cast<uint64_t>(param));

	return DriverState().Open(bus_type, index);
}

KYTY_SYSV_ABI int VideoOutClose(int handle) {
	PRINT_NAME();

	return DriverState().Close(handle) ? OK : VIDEO_OUT_ERROR_INVALID_HANDLE;
}

KYTY_SYSV_ABI void VideoOutSetBufferAttribute2(VideoOutBufferAttribute2* attribute,
                                               uint64_t pixel_format, uint32_t tiling_mode,
                                               uint32_t width, uint32_t height, uint64_t option,
                                               uint32_t dcc_control,
                                               uint64_t dcc_cb_register_clear_color) {
	PRINT_NAME();

	EXIT_NOT_IMPLEMENTED(attribute == nullptr);

	LOGF("\t pixel_format                = %016" PRIx64 "\n"
	     "\t tiling_mode                 = %" PRIu32 "\n"
	     "\t width                       = %" PRIu32 "\n"
	     "\t height                      = %" PRIu32 "\n"
	     "\t option                      = %016" PRIx64 "\n"
	     "\t dcc_control                 = %08" PRIx32 "\n"
	     "\t dcc_cb_register_clear_color = %016" PRIx64 "\n",
	     pixel_format, tiling_mode, width, height, option, dcc_control,
	     dcc_cb_register_clear_color);

	memset(attribute, 0, sizeof(VideoOutBufferAttribute2));

	attribute->tiling_mode                 = tiling_mode;
	attribute->aspect_ratio                = 0;
	attribute->width                       = width;
	attribute->height                      = height;
	attribute->pitch_in_pixel              = 0;
	attribute->option                      = option;
	attribute->pixel_format                = pixel_format;
	attribute->dcc_cb_register_clear_color = dcc_cb_register_clear_color;
	attribute->dcc_control                 = dcc_control;
}

uint32_t VideoOutVblankHz() {
	return TitleVblankHzNow();
}

int VideoOutFlipRateOverride() {
	return g_flip_rate_override.load(std::memory_order_acquire);
}

void VideoOutSetFlipRateOverride(int rate) {
	rate = rate >= 0 && rate <= Vrr::CAP_40 ? rate : -1;
	g_flip_rate_override.store(rate, std::memory_order_release);
	if (LogFlips()) {
		std::fprintf(stderr, "flip [%.2f]: rate %d (menu; the title asked for %d)\n", FlipLogMs(), rate, VideoOutTitleFlipRate());
	}
}

int VideoOutTitleFlipRate() {
	return g_title_flip_rate.load(std::memory_order_relaxed);
}

KYTY_SYSV_ABI int VideoOutSetFlipRate(int handle, int rate) {
	PRINT_NAME();

	LOGF("\trate = %d\n", rate);

	auto* ctx = DriverState().Get(handle);
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}

	// (a PS5, 11.60, answers OK to 3 as well; how many vblanks that is was not measured, so it is not taken for one)
	if (rate < 0 || rate > 2) {
		return VIDEO_OUT_ERROR_INVALID_VALUE;
	}

	Common::LockGuard lock(ctx->mutex);
	// Said at every change (the first 200 of a run), as the title's peg and unpeg are: these three show what pacing a title chose.
	if (static std::atomic<int> said {0}; ctx->title_flip_rate != rate && said.load(std::memory_order_relaxed) < 200) {
		std::fprintf(stderr, "video out: the title sets flip rate %d (a flip every %d vblanks, %u a second)%s\n", rate, rate + 1, TitleVblankHzNow(),
		             said.fetch_add(1, std::memory_order_relaxed) == 199 ? "; further changes are not logged" : "");
	}
	ctx->title_flip_rate = rate;
	g_title_flip_rate.store(rate, std::memory_order_relaxed);
	if (const int holds = FlipRateOf(*ctx); holds != rate) {
		LOGF("\trate %d from the title, %d by KYTY_FLIP_RATE\n", rate, holds);
		rate = holds;
	}
	if (LogFlips()) {
		std::fprintf(stderr, "flip [%.2f]: rate %d (a flip every %d vblanks)\n", FlipLogMs(), rate, rate + 1);
	}

	return OK;
}

KYTY_SYSV_ABI int VideoOutDeleteFlipEvent(EventQueue::KernelEqueue eq, int handle) {
	PRINT_NAME();
	return DeleteVideoOutEvent(handle, eq, VideoOutEventKind::Flip);
}

KYTY_SYSV_ABI int VideoOutAddFlipEvent(EventQueue::KernelEqueue eq, int handle, void* udata) {
	PRINT_NAME();
	return RegisterVideoOutEvent(handle, eq, VideoOutEventKind::Flip, udata);
}

KYTY_SYSV_ABI int VideoOutDeleteVblankEvent(EventQueue::KernelEqueue eq, int handle) {
	PRINT_NAME();
	return DeleteVideoOutEvent(handle, eq, VideoOutEventKind::Vblank);
}

KYTY_SYSV_ABI int VideoOutDeletePreVblankStartEvent(EventQueue::KernelEqueue eq, int handle) {
	PRINT_NAME();
	return DeleteVideoOutEvent(handle, eq, VideoOutEventKind::PreVblankStart);
}

KYTY_SYSV_ABI int VideoOutAddVblankEvent(LibKernel::EventQueue::KernelEqueue eq, int handle,
                                         void* udata) {
	PRINT_NAME();
	return RegisterVideoOutEvent(handle, eq, VideoOutEventKind::Vblank, udata);
}

KYTY_SYSV_ABI int VideoOutAddPreVblankStartEvent(LibKernel::EventQueue::KernelEqueue eq, int handle,
                                                 void* udata) {
	PRINT_NAME();
	return RegisterVideoOutEvent(handle, eq, VideoOutEventKind::PreVblankStart, udata);
}

KYTY_SYSV_ABI int VideoOutAddVrrStatusEvent(LibKernel::EventQueue::KernelEqueue eq, int handle, void* udata) {
	PRINT_NAME();
	return Vrr::TellsTitle() ? RegisterVideoOutEvent(handle, eq, VideoOutEventKind::VrrStatus, udata) : OK;
}

KYTY_SYSV_ABI int VideoOutDeleteVrrStatusEvent(LibKernel::EventQueue::KernelEqueue eq, int handle) {
	PRINT_NAME();
	return Vrr::TellsTitle() ? DeleteVideoOutEvent(handle, eq, VideoOutEventKind::VrrStatus) : OK;
}

KYTY_SYSV_ABI int VideoOutAddOutputModeEvent(LibKernel::EventQueue::KernelEqueue eq, int handle,
                                             void* udata) {
	PRINT_NAME();
	return RegisterVideoOutEvent(handle, eq, VideoOutEventKind::OutputMode, udata);
}

// Why the display buffer `info` cannot be shown directly (KYTY_DIRECT_PRESENT=1), or nullptr when it
// can; `depth` gets the X depth of its pixmap. The display engine reads it as it is, so it must be a
// layout and size the window shows 1:1: the main port, Prospero's 64 KiB render-target tiling (the AMD
// 64K_R_X modifier), 4 bytes per pixel with an X depth, no DCC, SDR, the window's size.
static const char* DirectIneligibility(Graphics::DirectPresenter& direct, Graphics::Presenter& presenter, int bus,
                                       const VideoOutBufferAttribute2& attribute, const Graphics::ImageInfo& info,
                                       uint8_t* depth) {
	*depth = 0;
	if (!Graphics::NativeGpu::DirectPresentWanted() || !direct.Usable()) {
		return "direct presentation is off";
	}
	if (bus != VIDEO_OUT_BUS_TYPE_MAIN) {
		return "not the main port";
	}
	if (info.tile_mode != Graphics::Prospero::TileMode::kRenderTarget || info.bytes_per_block != 4) {
		return "not a 4-byte render-target layout";
	}
	if (info.HasMetadata()) {
		return "compressed (DCC)";
	}
	if (Graphics::IsHdrVideoOutPixelFormat(attribute.pixel_format) || presenter.HdrSwapchainEverUsed()) {
		return "HDR";
	}
	*depth = direct.DepthFor(attribute.pixel_format);
	if (*depth == 0) {
		return "the display does not take its pixel format";
	}
	if (info.pitch % 128 != 0) {
		return "pitch not a multiple of 128";
	}
	if (!direct.WindowIs(attribute.width, attribute.height)) {
		return "size differs from the window";
	}
	return nullptr;
}

// The pixmap of a carved display buffer (0 when the X server refuses it).
static uint32_t AddDirectPixmap(Graphics::DirectPresenter& direct, const Graphics::NativeGpu::NativeDisplayBuffer& bo,
                                const Graphics::ImageInfo& info, uint8_t depth) {
	Graphics::DirectSurface surface {};
	surface.dmabuf_fd = bo.dmabuf_fd;
	surface.offset    = bo.bo_offset;
	surface.width     = info.extent.width;
	surface.height    = info.extent.height;
	surface.stride    = info.pitch * info.bytes_per_block;
	surface.depth     = depth;
	return direct.AddBuffer(surface);
}

// A display buffer being registered (sceVideoOutRegisterBuffers2), with direct presentation on: when
// the window can show it 1:1, its guest range becomes one VRAM scan-out BO at the same address
// (NativeGpu::ShadowCarveDisplayBuffer) and that BO a pixmap of the window, as the PS5's display
// engine scans the registered buffer out itself. Done now, before the title renders into it, on the
// title's thread without VideoOut locks (the copy and the X round trip take tens of milliseconds, at
// load time). One log line per buffer says which way its flips go.
static DirectSlot MakeDirectSlot(Graphics::DirectPresenter& direct, Graphics::Presenter& presenter, int bus,
                                 const BufferAttributeGroup& group, const VideoOutBuffer& buffer, int index,
                                 uint64_t label) {
	DirectSlot  slot {};
	const auto  info  = group.ImageInfo(buffer);
	uint8_t     depth = 0;
	const char* why   = DirectIneligibility(direct, presenter, bus, group.attribute, info, &depth);
	Graphics::NativeGpu::NativeDisplayBuffer bo {};
	if (why == nullptr) {
		if (Graphics::NativeGpu::ShadowCarveDisplayBuffer(info.data.address, info.data.size, &bo)) {
			slot.address = info.data.address;
			slot.size    = info.data.size;
			slot.width   = info.extent.width;
			slot.height  = info.extent.height;
			slot.pixmap  = AddDirectPixmap(direct, bo, info, depth);
			if (slot.pixmap == 0) {
				why = "the display refused it";
			}
		} else {
			why = "its memory could not become a VRAM scan-out buffer";
		}
	}
	if (why != nullptr) {
		std::fprintf(stderr, "direct present: buffer %d (0x%016" PRIx64 ", %ux%u, format 0x%016" PRIx64 ") takes the Vulkan path: %s\n",
		             index, info.data.address, info.extent.width, info.extent.height,
		             static_cast<uint64_t>(group.attribute.pixel_format), why);
		return slot;
	}
	std::fprintf(stderr,
	             "direct present: buffer %d (0x%016" PRIx64 ", %ux%u, depth %u) is shown directly, pixmap 0x%x, BO offset "
	             "0x%" PRIx64 "\n",
	             index, info.data.address, info.extent.width, info.extent.height, depth, slot.pixmap, bo.bo_offset);
	// GPU writes between the carve's copy and its remap are lost; a buffer the title already flipped
	// (its release wrote the label) may have had some.
	if (label != 0) {
		std::fprintf(stderr, "direct present: buffer %d was registered after its flip release ran\n", index);
	}
	return slot;
}

// Why a console refuses to register these buffers, or OK. Under the port's mutex. A slot in use goes before the set in use: registering a set over its own
// buffers is SLOT_OCCUPIED, one more buffer for a registered set INVALID_VALUE (PS5 12.40, obSCEne's buffer-set-extension).
static int RegisterRefusalLocked(const VideoOutConfig& cfg, int set_index, int buffer_index_start, int buffer_num) {
	for (int i = 0; i < buffer_num; i++) {
		if (cfg.buffers[static_cast<size_t>(buffer_index_start + i)].Occupied()) {
			return VIDEO_OUT_ERROR_SLOT_OCCUPIED;
		}
	}
	return cfg.groups[static_cast<size_t>(set_index)].occupied ? VIDEO_OUT_ERROR_INVALID_VALUE : OK;
}

KYTY_SYSV_ABI int VideoOutRegisterBuffers2(int handle, int set_index, int buffer_index_start,
                                           const VideoOutBuffers* buffers, int buffer_num,
                                           const VideoOutBufferAttribute2* attribute, int category,
                                           void* option) {
	PRINT_NAME();

	auto* ctx = DriverState().Get(handle);
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}

	if (buffers == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_ADDRESS;
	}

	if (attribute == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_OPTION;
	}

	if (set_index < 0 || set_index >= VIDEO_OUT_BUFFER_ATTRIBUTE_NUM_MAX ||
	    buffer_index_start < 0 || buffer_index_start >= VIDEO_OUT_BUFFER_NUM_MAX ||
	    buffer_num < 1 || buffer_num > VIDEO_OUT_BUFFER_NUM_MAX ||
	    buffer_index_start + buffer_num > VIDEO_OUT_BUFFER_NUM_MAX) {
		return VIDEO_OUT_ERROR_INVALID_VALUE;
	}

	LOGF("\t start_index    = %d\n"
	     "\t buffer_num     = %d\n"
	     "\t set_index      = %d\n"
	     "\t pixel_format   = 0x%016" PRIx64 "\n"
	     "\t tiling_mode    = %" PRIu32 "\n"
	     "\t aspect_ratio   = %" PRIu32 "\n"
	     "\t width          = %" PRIu32 "\n"
	     "\t height         = %" PRIu32 "\n"
	     "\t pitch_in_pixel = %" PRIu32 "\n"
	     "\t option         = %" PRIu64 "\n"
	     "\t category       = %d\n",
	     buffer_index_start, buffer_num, set_index, attribute->pixel_format, attribute->tiling_mode,
	     attribute->aspect_ratio, attribute->width, attribute->height, attribute->pitch_in_pixel,
	     attribute->option, category);

	if (option != nullptr) {
		return VIDEO_OUT_ERROR_INVALID_OPTION;
	}
	// The headset port takes reprojection buffers with a zeroed attribute. Each names its eye textures; the slot holds
	// the first one's address, and a flip shows them, or what the title gives for it, through a plain copy
	// (ComposeHeadsetPicture).
	const bool headset = ctx->bus == VIDEO_OUT_BUS_TYPE_HMD2_MAIN;
	if (headset != (category == VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_HMD2)) {
		return VIDEO_OUT_ERROR_INVALID_CATEGORY;
	}
	VideoOutBufferAttribute2                              headset_attribute {};
	std::array<VideoOutBuffers, VIDEO_OUT_BUFFER_NUM_MAX> headset_buffers {};
	std::array<Hmd2::ReprojectionPicture, VIDEO_OUT_BUFFER_NUM_MAX> headset_pictures {};
	if (headset) {
		for (int i = 0; i < buffer_num; i++) {
			auto&       picture = headset_pictures[static_cast<size_t>(i)];
			const auto& first   = headset_pictures[0];
			if (buffers[i].metadata != nullptr || !Hmd2::GetRegisteredPicture(buffers[i].data, picture) ||
			    picture.width != first.width || picture.height != first.height || picture.pixel_format != first.pixel_format) {
				return VIDEO_OUT_ERROR_INVALID_VALUE;
			}
			Graphics::ShaderTextureResource texture;
			std::memcpy(texture.fields, picture.textures[0].data(), sizeof(texture.fields));
			headset_buffers[i].data = reinterpret_cast<const void*>(texture.Base40());
			ReserveHeadsetPlain(buffer_index_start + i, picture);
		}
		headset_attribute.pixel_format = headset_pictures[0].pixel_format;
		headset_attribute.width        = headset_pictures[0].width;
		headset_attribute.height       = headset_pictures[0].height;
		attribute = &headset_attribute;
		buffers   = headset_buffers.data();
		category  = VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_UNCOMPRESSED;
	}
	if (category != VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_UNCOMPRESSED &&
	    category != VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_COMPRESSED) {
		return VIDEO_OUT_ERROR_INVALID_CATEGORY;
	}

	BufferAttributeGroup group {
	    .attribute = *attribute,
	    .category  = category,
	    .occupied  = true,
	};
	std::vector<VideoOutBuffer> registrations;
	registrations.reserve(static_cast<size_t>(buffer_num));
	std::array<uint64_t, VIDEO_OUT_BUFFER_NUM_MAX> sizes {};

	for (int i = 0; i < buffer_num; i++) {
		LOGF("\t buffers[%d]: data=%p metadata=%p\n", i, buffers[i].data, buffers[i].metadata);
		if (buffers[i].reserved[0] != nullptr || buffers[i].reserved[1] != nullptr) {
			LOGF("\t buffers[%d]: ignoring reserved fields {%p, %p}\n", i, buffers[i].reserved[0],
			     buffers[i].reserved[1]);
		}
		const auto data_address     = reinterpret_cast<uint64_t>(buffers[i].data);
		const auto metadata_address = reinterpret_cast<uint64_t>(buffers[i].metadata);
		registrations.push_back({
		    .group_index      = set_index,
		    .data_address     = data_address,
		    .metadata_address = metadata_address,
		});
		if (!headset) {
			AddNativeDisplayCopy(group, registrations.back(), &ctx->labels[static_cast<size_t>(buffer_index_start + i)]);
		}
		sizes[static_cast<size_t>(i)] = group.ImageInfo(registrations.back()).data.size;
	}

	// Direct presentation (KYTY_DIRECT_PRESENT=1): before the port's lock (MakeDirectSlot).
	auto*                                            direct = DriverState().GetFlipQueue().Direct();
	std::array<DirectSlot, VIDEO_OUT_BUFFER_NUM_MAX> direct_slots {};
	std::array<DirectSlot, VIDEO_OUT_BUFFER_NUM_MAX> stale_slots {};
	if (direct != nullptr && !headset) {
		int bus = 0;
		{
			Common::LockGuard lock(ctx->mutex);
			bus = ctx->bus;
		}
		for (int i = 0; i < buffer_num; i++) {
			const int index = buffer_index_start + i;
			direct_slots[static_cast<size_t>(i)] =
			    MakeDirectSlot(*direct, DriverState().GetPresenter(), bus, group, registrations[static_cast<size_t>(i)], index,
			                   std::atomic_ref<uint64_t>(ctx->labels[index]).load(std::memory_order_acquire));
		}
	}

	// KYTY_PRESENT_TILED_IMPORT: the buffers direct presentation did not carve, carved for the presenter's tiled import
	// (a 4-byte render-target layout without DCC, as the import takes). Before the port's lock, as above. The carve stays
	// when the buffer is unregistered and is reused if the range comes back (GemBacking keeps it; the VRAM budget
	// bounds the carves together).
	const bool tiled_carve = Graphics::NativeGpu::TiledImportCarveWanted();
	const bool dcc_carve   = Graphics::NativeGpu::DccCompareCarveWanted(); // KYTY_PRESENT_DCC_COMPARE (test)
	if (!headset && (tiled_carve || dcc_carve)) {
		for (int i = 0; i < buffer_num; i++) {
			if (direct_slots[static_cast<size_t>(i)].size != 0) {
				continue;
			}
			const auto& reg  = registrations[static_cast<size_t>(i)];
			const auto  info = group.ImageInfo(reg);
			// DCC is judged from the registration itself: ImageInfo no longer carries it when the buffer gets a native plain
			// copy (AddNativeDisplayCopy), and such a buffer is presented from that copy, never imported.
			const bool  dcc  = info.HasMetadata() || reg.metadata_address != 0 ||
			                  group.category == VIDEO_OUT_BUFFER_ATTRIBUTE_CATEGORY_COMPRESSED;
			const char* why  = info.tile_mode != Graphics::Prospero::TileMode::kRenderTarget || info.bytes_per_block != 4
			                       ? "not a 4-byte render-target layout"
			                   : dcc && !dcc_carve ? "compressed (DCC)"
			                   : !dcc && !tiled_carve ? "no DCC (KYTY_PRESENT_DCC_COMPARE carves DCC buffers only)"
			                   : !Graphics::NativeGpu::ShadowCarveForTiledImport(info.data.address, info.data.size)
			                       ? "carve refused"
			                       : nullptr;
			std::fprintf(stderr, "presenter: KYTY_PRESENT_TILED_IMPORT: buffer %d (%ux%u, %llu bytes) %s%s\n",
			             buffer_index_start + i, info.extent.width, info.extent.height,
			             static_cast<unsigned long long>(info.data.size), why == nullptr ? "carved into one VRAM buffer" : "not carved: ",
			             why == nullptr ? "" : why);
			if (why == nullptr) {
				direct_slots[static_cast<size_t>(i)].import_carves[0] = {info.data.address, info.data.size};
			} else if (dcc) {
				// No carve, no import: an unreadable DCC layout is drawn without DCC from the first frame.
				Graphics::NativeGpu::ShadowDisplayNoImport(reg.data_address, why);
			}
			// The registered metadata too (KYTY_PRESENT_DCC_COMPARE imports the metadata the title draws with, learned
			// later; when that is the registered one, it is then one piece).
			if (why == nullptr && dcc && dcc_carve && reg.metadata_address != 0) {
				Graphics::VideoOutPixelFormatInfo pf {};
				Graphics::TileSizeAlign          meta {};
				const bool ok = Graphics::DecodeVideoOutPixelFormat(group.attribute.pixel_format, pf) &&
				                Graphics::TileGetDccSize(info.extent.width, info.extent.height, 1, pf.bytes_per_element, 1,
				                                         info.tile_mode, meta) &&
				                Graphics::NativeGpu::ShadowCarveForTiledImport(reg.metadata_address, (meta.size + 0xfffu) & ~0xfffull); // 4 KiB pages: titles pack metadata against the next buffer (Yotei)
				std::fprintf(stderr, "presenter: KYTY_PRESENT_DCC_COMPARE: buffer %d's registered metadata 0x%llx (%llu bytes) %s\n",
				             buffer_index_start + i, static_cast<unsigned long long>(reg.metadata_address),
				             static_cast<unsigned long long>(meta.size), ok ? "carved" : "not carved");
				if (ok) {
					direct_slots[static_cast<size_t>(i)].import_carves[1] = {reg.metadata_address, (meta.size + 0xfffu) & ~0xfffull};
				}
			}
		}
	}

	const int result = [&] {
		Common::LockGuard lock(ctx->mutex);
		if (!ctx->opened) {
			return VIDEO_OUT_ERROR_INVALID_HANDLE;
		}
		if (const int refusal = RegisterRefusalLocked(*ctx, set_index, buffer_index_start, buffer_num); refusal != OK) {
			return refusal;
		}

		ctx->groups[set_index] = group;
		for (int i = 0; i < buffer_num; i++) {
			ctx->buffers[buffer_index_start + i] = registrations[static_cast<size_t>(i)];
			ctx->headset_pictures[static_cast<size_t>(buffer_index_start + i)] = headset_pictures[static_cast<size_t>(i)];
			stale_slots[static_cast<size_t>(i)]  = ctx->direct[buffer_index_start + i];
			ctx->direct[buffer_index_start + i]  = direct_slots[static_cast<size_t>(i)];
			const auto& buffer                   = registrations[static_cast<size_t>(i)];
			if (Picture::LedgerOn() && ctx->bus == VIDEO_OUT_BUS_TYPE_MAIN) {
				Picture::TheFlipLedger().AddSurface(buffer.data_address, sizes[static_cast<size_t>(i)]);
			}
			LOGF("\tbuffers[%d] = %016" PRIx64 " metadata = %016" PRIx64 " dcc = %08" PRIx32 "\n",
			     buffer_index_start + i, buffer.data_address, buffer.metadata_address,
			     attribute->dcc_control);
		}
		return OK;
	}();
	// A refused registration keeps nothing; a slot left over at a free index (none is expected) goes.
	ReleaseDirectSlots(DriverState().GetPresenter(), direct, std::span(result == OK ? stale_slots : direct_slots).first(static_cast<size_t>(buffer_num)));

	return result;
}

KYTY_SYSV_ABI int VideoOutSubmitChangeBufferAttribute2(int handle, int set_index,
                                                       const VideoOutBufferAttribute2* attribute,
                                                       void*                           option) {
	PRINT_NAME();

	auto* ctx = DriverState().Get(handle);
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}

	if (attribute == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_OPTION;
	}
	if (set_index < 0 || set_index >= VIDEO_OUT_BUFFER_ATTRIBUTE_NUM_MAX) {
		return VIDEO_OUT_ERROR_INVALID_INDEX;
	}

	if (option != nullptr) {
		return VIDEO_OUT_ERROR_INVALID_OPTION;
	}

	// Direct presentation: the set's pixmaps describe the old attribute. They go now, and flips
	// requested from here on use pixmaps made for the new one; a carved buffer stays carved, and one
	// that was not carved at registration is not carved now, after the title may have rendered into it.
	auto*                                            direct = DriverState().GetFlipQueue().Direct();
	std::array<DirectSlot, VIDEO_OUT_BUFFER_NUM_MAX> old_pixmaps {};
	std::array<DirectSlot, VIDEO_OUT_BUFFER_NUM_MAX> carved {};
	std::array<VideoOutBuffer, VIDEO_OUT_BUFFER_NUM_MAX> carved_buffers {};
	BufferAttributeGroup                             replacement {};
	int                                              bus = 0;
	{
		Common::LockGuard lock(ctx->mutex);
		const auto&       current = ctx->groups[set_index];
		if (!ctx->opened || !current.occupied) {
			return VIDEO_OUT_ERROR_INVALID_INDEX;
		}

		replacement = BufferAttributeGroup {
		    .attribute = *attribute,
		    .category  = current.category,
		    .occupied  = true,
		};
		for (int i = 0; i < VIDEO_OUT_BUFFER_NUM_MAX; i++) {
			const auto& buffer = ctx->buffers[static_cast<size_t>(i)];
			if (buffer.group_index == set_index) {
				AddNativeDisplayCopy(replacement, buffer, &ctx->labels[static_cast<size_t>(i)]);
				const uint64_t size = replacement.ImageInfo(buffer).data.size;
				if (Picture::LedgerOn() && ctx->bus == VIDEO_OUT_BUS_TYPE_MAIN) { // (the same registration: its size may have grown)
					Picture::TheFlipLedger().AddSurface(buffer.data_address, size);
					Picture::TheFlipLedger().RemoveSurface(buffer.data_address);
				}
			}
		}
		ctx->groups[set_index] = replacement;
		bus                    = ctx->bus;
		for (int i = 0; i < VIDEO_OUT_BUFFER_NUM_MAX; i++) {
			auto& slot = ctx->direct[i];
			if (ctx->buffers[i].group_index != set_index || (slot.pixmap == 0 && slot.size == 0)) {
				continue;
			}
			old_pixmaps[i].pixmap = slot.pixmap;
			slot.pixmap           = 0;
			carved[i]             = slot;
			carved_buffers[i]     = ctx->buffers[i];
		}
	}
	if (direct == nullptr) {
		return OK;
	}
	ReleaseDirectSlots(DriverState().GetPresenter(), direct, old_pixmaps);
	std::array<DirectSlot, VIDEO_OUT_BUFFER_NUM_MAX> unused {};
	for (int i = 0; i < VIDEO_OUT_BUFFER_NUM_MAX; i++) {
		if (carved[i].size == 0) {
			continue;
		}
		const auto  info  = replacement.ImageInfo(carved_buffers[i]);
		uint8_t     depth = 0;
		const char* why   = DirectIneligibility(*direct, DriverState().GetPresenter(), bus, replacement.attribute, info, &depth);
		Graphics::NativeGpu::NativeDisplayBuffer bo {};
		uint32_t                                 pixmap = 0;
		if (why == nullptr && (info.data.address != carved[i].address || info.data.size > carved[i].size)) {
			why = "the new layout is larger than its VRAM scan-out buffer";
		}
		// The range lies in its carve, so this only looks the carve up.
		if (why == nullptr && !Graphics::NativeGpu::ShadowCarveDisplayBuffer(info.data.address, info.data.size, &bo)) {
			why = "its VRAM scan-out buffer is gone";
		}
		if (why == nullptr) {
			pixmap = AddDirectPixmap(*direct, bo, info, depth);
			if (pixmap == 0) {
				why = "the display refused it";
			}
		}
		std::fprintf(stderr, "direct present: buffer %d (%ux%u) after its attribute change %s%s\n", i, info.extent.width,
		             info.extent.height, why == nullptr ? "is shown directly" : "takes the Vulkan path: ",
		             why == nullptr ? "" : why);
		if (pixmap == 0) {
			continue;
		}
		Common::LockGuard lock(ctx->mutex);
		auto&             slot = ctx->direct[i];
		if (!ctx->opened || ctx->buffers[i].group_index != set_index ||
		    ctx->buffers[i].data_address != carved_buffers[i].data_address || slot.pixmap != 0 ||
		    slot.address != carved[i].address) {
			unused[i].pixmap = pixmap; // unregistered or changed again meanwhile
			continue;
		}
		slot.pixmap = pixmap;
		slot.width  = info.extent.width;
		slot.height = info.extent.height;
	}
	ReleaseDirectSlots(DriverState().GetPresenter(), direct, unused);

	return OK;
}

KYTY_SYSV_ABI int VideoOutUnregisterBuffers(int handle, int set_index) {
	PRINT_NAME();

	auto* ctx = DriverState().Get(handle);
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}
	if (set_index < 0 || set_index >= VIDEO_OUT_BUFFER_ATTRIBUTE_NUM_MAX) {
		return VIDEO_OUT_ERROR_INVALID_INDEX;
	}

	std::array<DirectSlot, VIDEO_OUT_BUFFER_NUM_MAX> released {};
	{
		Common::LockGuard lock(ctx->mutex);
		if (!ctx->opened) {
			return VIDEO_OUT_ERROR_INVALID_HANDLE;
		}
		if (!ctx->groups[set_index].occupied) {
			return VIDEO_OUT_ERROR_INVALID_INDEX;
		}
		// A console refuses the set whose buffer is on the screen (RESOURCE_BUSY, and it stays registered: PS5 11.60, 12.02, 12.40). Kept as it was here: a title
		// that runs today and ignores that answer would then fail to register its next buffers (SLOT_OCCUPIED).
		ctx->groups[set_index] = BufferAttributeGroup {};
		for (int i = 0; i < VIDEO_OUT_BUFFER_NUM_MAX; i++) {
			if (ctx->buffers[i].group_index == set_index) {
				Graphics::NativeGpu::ShadowRemoveDisplayCopy(reinterpret_cast<uint64_t>(&ctx->labels[static_cast<size_t>(i)]));
				if (Picture::LedgerOn() && ctx->bus == VIDEO_OUT_BUS_TYPE_MAIN) {
					Picture::TheFlipLedger().RemoveSurface(ctx->buffers[i].data_address);
				}
				ctx->buffers[i] = VideoOutBuffer {};
				released[i]     = ctx->direct[i];
				ctx->direct[i]  = DirectSlot {};
			}
		}
	}
	// The display may still hold these buffers: their holds end at their IdleNotify as usual.
	ReleaseDirectSlots(DriverState().GetPresenter(), DriverState().GetFlipQueue().Direct(), released);

	return OK;
}

KYTY_SYSV_ABI int VideoOutSubmitFlip(int handle, int index, int flip_mode, int64_t flip_arg) {
	Loader::GraphicsSettings::OnFrameBoundary(); // PPSA38500 graphics settings, when opted in
	NativePassCapture::NoteFlip(1); // (KYTY_PASS_CAPTURE: frames are counted by flip requests)
	PRINT_NAME();

	auto&     driver     = DriverState();
	uint64_t  request_id = 0;
	const int result     = ReserveFlipRequest(driver, handle, index, flip_mode, flip_arg,
	                                          FlipRequestSource::Cpu, request_id);
	if (result == VIDEO_OUT_ERROR_INVALID_FLIP_MODE) {
		LOGF("\t unsupported flip_mode = %d\n", flip_mode);
	}
	if (result != OK) {
		return result;
	}
	// On the PS5 a CPU flip goes to the display at the next vblank whatever the GPU is doing.
	if (driver.GetFlipQueue().TryDirect(request_id, false)) {
		return OK;
	}
	driver.Renderer().GetGpu().SubmitFlipPreparation(request_id);

	return OK;
}

KYTY_SYSV_ABI int VideoOutSubmitEopFlip(int handle, int index, int flip_mode, int64_t flip_arg,
                                        uint32_t* ctx) {
	PRINT_NAME();
	EXIT_IF(g_video_out_driver == nullptr);
	NativePassCapture::NoteFlip(3); // (libSceAgc's SetFlip: the flip most titles use)

	const int result = g_video_out_driver->SubmitEopFlip(handle, index, flip_mode, flip_arg, ctx, false);
	if (result == VIDEO_OUT_ERROR_INVALID_FLIP_MODE) {
		LOGF("\t unsupported flip_mode = %d\n", flip_mode);
	}
	return result;
}

KYTY_SYSV_ABI int VideoOutGetBufferLabelAddress(int handle, void** address) {
	PRINT_NAME();

	if (address == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_ADDRESS;
	}
	EXIT_IF(g_video_out_driver == nullptr);
	uint64_t* labels = nullptr;
	const int result = g_video_out_driver->GetBufferLabelAddress(handle, &labels);
	if (result == OK) {
		*address = labels;
	}
	return result;
}

int VideoOutDriver::SubmitFlipFromGpu(Graphics::CommandBuffer& buffer, int handle, int index,
                                      int flip_mode, int64_t flip_arg, uint64_t& request_id) {
	Loader::GraphicsSettings::OnFrameBoundary(); // PPSA38500 graphics settings, when opted in
	NativePassCapture::NoteFlip(2);
	EXIT_IF(buffer.IsInvalid());

	const int result = ReserveFlipRequest(*m_impl, handle, index, flip_mode, flip_arg,
	                                      FlipRequestSource::GpuEop, request_id);
	if (result != OK) {
		return result;
	}
	// The R_FLIP point the GPU has passed: a direct buffer goes to the display now, and the caller's
	// deferred CompleteFlip finds nothing to complete.
	if (m_impl->GetFlipQueue().TryDirect(request_id, true)) {
		return OK;
	}
	(void)m_impl->GetFlipQueue().Prepare(request_id, buffer);

	return OK;
}

bool VideoOutDriver::PrepareFlip(uint64_t request_id, Graphics::CommandBuffer& buffer) {
	return m_impl->GetFlipQueue().Prepare(request_id, buffer);
}

bool VideoOutDriver::PrepareFlipAhead(uint32_t ctx, Graphics::CommandBuffer& buffer) {
	return m_impl->GetFlipQueue().PrepareAhead(ctx, buffer);
}

void VideoOutDriver::DrawFlipAhead() {
	m_impl->GetFlipQueue().DrawAhead();
}

bool VideoOutDriver::DisplayMayKeep(int /*handle*/, int index, std::span<const uint32_t> flips) const {
	return m_impl->GetFlipQueue().DisplayMayKeep(index, flips); // (another port's buffer of that index: DisplayKeeps says no)
}

bool VideoOutDriver::DisplayKeeps(int handle, int index, std::span<const uint32_t> flips, bool passed) {
	auto* ctx = m_impl->Get(handle);
	return ctx != nullptr && m_impl->GetFlipQueue().DisplayKeeps(*ctx, index, flips, passed);
}

bool VideoOutDriver::EopFlipAhead(uint32_t ctx) {
	if (NativeUpscaler::FrameGen() != NativeUpscaler::FrameGenMode::Off) {
		return false; // (nothing queued: the pipeline's worker does not wait for the GPU thread)
	}
	if (m_impl->GetFlipQueue().GoesDirect(ctx)) {
		return false; // (nothing to copy, and no hop to the GPU thread to find that out)
	}
	return m_impl->Renderer().GetGpu().SubmitEopFlipAhead(ctx);
}

void VideoOutDriver::CompleteFlip(uint64_t request_id) {
	m_impl->GetFlipQueue().Complete(request_id);
}

void VideoOutDriver::WaitForSubmitSlot(int handle, bool on_gpu_thread) {
	auto* cfg = m_impl->Get(handle);
	EXIT_IF(cfg == nullptr);
	m_impl->GetFlipQueue().WaitForSubmitSlot(*cfg, on_gpu_thread);
}

uint64_t VideoOutDriver::NextFlipRequestId() {
	return m_impl->GetFlipQueue().NextRequestId();
}

uint64_t VideoOutDriver::EopFlipOrder() {
	return m_impl->GetFlipQueue().EopOrder();
}

bool VideoOutDriver::IsSafeForRendering(int handle, int index, uint64_t before, uint64_t eop_mark) {
	auto* ctx = m_impl->Get(handle);
	EXIT_IF(ctx == nullptr);

	EXIT_NOT_IMPLEMENTED(!IsValidBufferIndex(index));
	return m_impl->GetFlipQueue().IsSafeForRendering(*ctx, index, before, eop_mark);
}

// The flip is reserved now, when the command buffer is written, as the PS5 does; the GPU's
// end-of-pipe interrupt with `*ctx` submits it later (EopFlip). Until then it holds its place in the
// queue, so flips submitted after it are shown after it.
int VideoOutDriver::SubmitEopFlip(int handle, int index, int flip_mode, int64_t flip_arg,
                                  uint32_t* ctx, bool wait_for_slot) {
	Loader::GraphicsSettings::OnFrameBoundary(); // PPSA38500 graphics settings, opt-in (Agc's SetFlip calls this directly)
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_ADDRESS;
	}
	// A title that records a SetFlip keeps the flip until the display shows it; past the submit depth its
	// thread waits for the display, as it would on a console whose display cannot take it, instead of
	// queueing frames the display can never catch up with at the title's flip rate.
	// KYTY_FLIP_SUBMIT_DEPTH=2 turns it on (off by default: the console's own depth is not confirmed yet).
	static const size_t s_depth = [] {
		const char* v = std::getenv("KYTY_FLIP_SUBMIT_DEPTH");
		return v != nullptr && std::strtoul(v, nullptr, 10) >= VIDEO_OUT_FLIP_QUEUE_SUBMIT_DEPTH
		           ? static_cast<size_t>(std::strtoul(v, nullptr, 10))
		           : size_t {0};
	}();
	size_t capacity = wait_for_slot && s_depth != 0 ? s_depth : VIDEO_OUT_FLIP_QUEUE_CAPACITY;
	for (;;) {
		uint64_t  request_id = 0;
		const int result     = ReserveFlipRequest(*m_impl, handle, index, flip_mode, flip_arg,
		                                          FlipRequestSource::GpuEop, request_id, capacity);
		if (result == OK) {
			EXIT_IF(request_id == 0);
			*ctx = EopFlipContext(request_id);
			if (Picture::LedgerOn()) { // (before the title has the context, so before its packet can run)
				uint64_t base = 0;
				bool     main = false;
				if (auto* port = m_impl->Get(handle); port != nullptr) {
					Common::LockGuard lock(port->mutex);
					main = port->bus == VIDEO_OUT_BUS_TYPE_MAIN;
					base = IsSpecialBufferIndex(index) ? 0 : port->buffers[static_cast<size_t>(index)].data_address;
				}
				Picture::TheFlipLedger().Reserve(*ctx, main ? request_id : 0, base);
			}
			// Native rendering: the buffer this context's flip shows (ShadowAddDisplayCopy).
			if (const auto* port = m_impl->Get(handle); port != nullptr) {
				Graphics::NativeGpu::ShadowNoteFlipContext(
				    *ctx, index >= 0 && index < VIDEO_OUT_BUFFER_NUM_MAX ? reinterpret_cast<uint64_t>(&port->labels[static_cast<size_t>(index)]) : 0);
			}
			return OK;
		}
		if (result != VIDEO_OUT_ERROR_FLIP_QUEUE_FULL || !wait_for_slot) {
			return result;
		}
		auto* port = m_impl->Get(handle);
		if (port == nullptr) {
			return result;
		}
		if (capacity == VIDEO_OUT_FLIP_QUEUE_CAPACITY) {
			// The API's own limit: wait as before (the GPU thread drains the queue).
			(void)m_impl->GetFlipQueue().WaitForSubmitSlot(*port, false, capacity);
			continue;
		}
		// The title's thread, while it writes a command buffer. A command buffer that records more flips
		// than the depth allows has nothing submitted for the display yet, so waiting could not drain it:
		// after a few frame times the flip goes ahead at the API's limit instead of hanging the title.
		if (!m_impl->GetFlipQueue().WaitForSubmitSlot(*port, false, capacity, 100000)) {
			capacity = VIDEO_OUT_FLIP_QUEUE_CAPACITY;
		}
	}
}

int VideoOutDriver::GetBufferLabelAddress(int handle, uint64_t** labels) {
	if (labels == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_ADDRESS;
	}
	auto* ctx = m_impl->Get(handle);
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}
	*labels = ctx->labels.data();
	return OK;
}

// On the PS5 the kernel takes the flip's end-of-pipe interrupt and submits the flip; the title never
// sees it. Here the flip is prepared on the GPU thread ahead of queued submissions, as the R_FLIP
// tracker point's flip is (GuestGpu::SubmitEopFlip). An interrupt that arrives while the GPU shuts
// down is dropped: the request goes back to holding nothing (no EOP order), and VideoOutShutdown discards it.
bool VideoOutDriver::EopFlip(uint32_t ctx) {
	uint64_t request_id = 0;
	if (!m_impl->GetFlipQueue().TakeEopFlip(ctx, request_id)) {
		return false;
	}
	if (Picture::LedgerOn()) {
		Picture::LedgerTake(ctx, request_id);
	}
	// As the PS5 kernel does from this interrupt: a direct buffer is queued to the display here, with
	// no GPU work and no hop to the GPU thread.
	if (m_impl->GetFlipQueue().TryDirect(request_id, false)) {
		return true;
	}
	if (!m_impl->Renderer().GetGpu().SubmitEopFlipRequest(request_id)) {
		m_impl->GetFlipQueue().DropEopOrder(request_id);
		return false;
	}
	return true;
}

bool VideoOutDriver::IsBufferLabel(uint64_t addr, int* handle, int* index) {
	int h = 0;
	int i = 0;
	if (!m_impl->FindLabel(addr, h, i)) {
		return false;
	}
	if (handle != nullptr) {
		*handle = h;
	}
	if (index != nullptr) {
		*index = i;
	}
	return true;
}

uint64_t* VideoOutGetBufferLabels(int handle, int* bus) {
	auto* ctx = DriverState().Get(handle);
	if (ctx == nullptr) {
		return nullptr;
	}

	*bus = ctx->bus;
	return ctx->labels.data();
}

KYTY_SYSV_ABI int VideoOutGetFlipStatus(int handle, VideoOutFlipStatus* status) {
	PRINT_NAME();

	if (status == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_ADDRESS;
	}

	auto* ctx = DriverState().Get(handle);
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}

	DriverState().GetFlipQueue().GetFlipStatus(*ctx, *status);
	if (LogFlips()) {
		static uint64_t last_count = ~0ull;
		static int      last_pending = -1;
		if (status->count != last_count || status->flipPendingNum != last_pending) {
			last_count   = status->count;
			last_pending = status->flipPendingNum;
			VoLog("GetFlipStatus count/pending/current", static_cast<int64_t>(status->count), status->flipPendingNum,
			      status->currentBuffer);
		}
	}

	return OK;
}

KYTY_SYSV_ABI int VideoOutIsFlipPending(int handle) {
	PRINT_NAME();

	auto* ctx = DriverState().Get(handle);
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}

	VideoOutFlipStatus status {};
	DriverState().GetFlipQueue().GetFlipStatus(*ctx, status);
	if (LogFlips()) {
		static int last = -1;
		if (status.flipPendingNum != last) {
			last = status.flipPendingNum;
			VoLog("IsFlipPending", status.flipPendingNum);
		}
	}

	if (Config::GraphicsDebugDumpEnabled()) {
		LOGF("\t flipPendingNum = %d\n", status.flipPendingNum);
	}

	return status.flipPendingNum;
}

KYTY_SYSV_ABI int VideoOutGetVblankStatus(int handle, VideoOutVblankStatus* status) {
	PRINT_NAME();

	if (status == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_ADDRESS;
	}

	auto* ctx = DriverState().Get(handle);
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}

	ctx->mutex.Lock();
	*status = ctx->vblank_status;
	ctx->mutex.Unlock();
	if (Vrr::TitleSees()) {
		status->flags |= Vrr::VBLANK_FLAG_VRR;
	}
	if (LogFlips()) {
		static uint64_t last = ~0ull;
		if (status->count != last) {
			last = status->count;
			VoLog("GetVblankStatus count", static_cast<int64_t>(status->count));
		}
	}

	return OK;
}

KYTY_SYSV_ABI int VideoOutGetEventId(const EventQueue::KernelEvent* ev) {
	PRINT_NAME();

	if (ev == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_ADDRESS;
	}

	if (ev->filter != EventQueue::KERNEL_EVFILT_VIDEO_OUT) {
		return VIDEO_OUT_ERROR_INVALID_EVENT;
	}

	switch (ev->ident) {
		case VIDEO_OUT_EVENT_FLIP:
		case VIDEO_OUT_EVENT_VBLANK:
		case VIDEO_OUT_EVENT_PRE_VBLANK_START:
		case VIDEO_OUT_EVENT_SET_MODE:
		case VIDEO_OUT_EVENT_VRR_STATUS: return static_cast<int>(ev->ident);
		default: return VIDEO_OUT_ERROR_INVALID_EVENT;
	}
}

KYTY_SYSV_ABI int VideoOutGetEventData(const EventQueue::KernelEvent* ev, int64_t* data) {
	PRINT_NAME();

	if (ev == nullptr || data == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_ADDRESS;
	}

	if (ev->filter != EventQueue::KERNEL_EVFILT_VIDEO_OUT) {
		return VIDEO_OUT_ERROR_INVALID_EVENT;
	}

	uint64_t event_data = static_cast<uint64_t>(ev->data) >> 16u;
	if (ev->ident == VIDEO_OUT_EVENT_FLIP &&
	    (static_cast<uint64_t>(ev->data) & 0x8000000000000000ULL) != 0) {
		event_data |= 0xffff000000000000ULL;
	}

	*data = static_cast<int64_t>(event_data);

	return OK;
}

KYTY_SYSV_ABI int VideoOutGetEventCount(const EventQueue::KernelEvent* ev) {
	PRINT_NAME();

	if (ev == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_ADDRESS;
	}

	if (ev->filter != EventQueue::KERNEL_EVFILT_VIDEO_OUT) {
		return VIDEO_OUT_ERROR_INVALID_EVENT;
	}

	return static_cast<int>((static_cast<uint64_t>(ev->data) >> 12u) & 0xfu);
}

KYTY_SYSV_ABI int VideoOutWaitVblank(int handle) {
	PRINT_NAME();

	auto* ctx = DriverState().Get(handle);
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}

	Common::LockGuard lock(ctx->mutex);
	const auto        count = ctx->vblank_status.count;
	ctx->waited_from        = std::max(ctx->waited_from, DirectNow()); // (the vblank it gets is not given a time before this)
	if (LogFlips()) {
		VoLog("WaitVblank enter", static_cast<int64_t>(count));
	}
	while (ctx->opened && ctx->vblank_status.count == count) {
		ctx->vblank_cond.Wait(&ctx->mutex);
	}
	if (LogFlips()) {
		VoLog("WaitVblank exit", static_cast<int64_t>(ctx->vblank_status.count));
	}

	return OK;
}

// The class of an output of this size: 1 up to 1080p, 2 from 1440p on (PS5 13.60 on a 4K panel: 720p, 1080i and 1080p are 1; 1440p, 2160p and Automatic 2;
// AnyPS5 PR 30574).
constexpr uint32_t OutputResolutionClass(uint32_t width, uint32_t height) {
	return width >= 2560 && height >= 1440 ? 2u : 1u;
}

KYTY_SYSV_ABI int VideoOutGetOutputStatus(int handle, VideoOutOutputStatus* status) {
	PRINT_NAME();

	if (status == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_ADDRESS;
	}

	auto& driver = DriverState();
	auto* ctx    = driver.Get(handle);
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}
	// (a render size chosen in play is written here, by the game's own thread, before it looks at its display mode)
	if (Loader::RenderModeTable::AtOutputStatus(reinterpret_cast<uint64_t>(__builtin_return_address(0)))) NativeUpscaler::ModeSizesChanged();

	int32_t attribute  = 0x20000000; // Without a param file, HDR stays allowed.
	int32_t attribute3 = 0;
	Loader::SystemContentParamSfoGetInt("ATTRIBUTE", &attribute);
	Loader::SystemContentParamSfoGetInt("ATTRIBUTE3", &attribute3);
	ctx->mutex.Lock();
	// Primary output reports 4K unless param.json Video-out Info enables resolution detection.
	// KYTY_VIDEO_OUT_RESOLUTION=1080 (or 4k) says it whatever the param file: a title told of a 4K output renders for
	// one, and on a slow GPU (the BC-250) that fills it even in a small window, since the picture is only scaled down.
	static const int forced = [] {
		const char* v = std::getenv("KYTY_VIDEO_OUT_RESOLUTION");
		if (v == nullptr) {
			return 0;
		}
		const std::string_view s(v);
		return s == "1080" || s == "1080p" ? 1 : s == "4k" || s == "4K" || s == "2160" ? 2 : 0;
	}();
	status->resolution =
	    forced != 0 ? static_cast<uint32_t>(forced)
	                : ((attribute3 & 4) != 0 ? OutputResolutionClass(driver.width, driver.height) : 2u);
	status->dynamicRange = (attribute & 0x20000000) != 0 && driver.IsHdrSupported() ? 2u : 1u;
	NativeUpscaler::NoteTitleHdr(status->dynamicRange == 2u);
	status->refreshRate =
	    (ctx->output_mode == VIDEO_OUT_OUTPUT_MODE_119_88HZ || PortVblankHz(*ctx) >= Vrr::HIGH_RATE_HZ
	         ? VIDEO_OUT_REFRESH_RATE_119_88HZ
	         : VIDEO_OUT_REFRESH_RATE_59_94HZ);
	status->flags       = Vrr::TitleSees() ? Vrr::OUTPUT_FLAG_VRR : 0;
	status->reserved[0] = 0;
	status->reserved[1] = 0;
	status->reserved[2] = 0;
	ctx->mutex.Unlock();

	return OK;
}

KYTY_SYSV_ABI int VideoOutGetOutputStatusWithVrr(int handle, void* status) {
	PRINT_NAME();

	VideoOutOutputStatus output {};
	const int            result = VideoOutGetOutputStatus(handle, status != nullptr ? &output : nullptr);
	if (result != OK) {
		return result;
	}
	// (from the same look: the range is there exactly when the bit is)
	const auto range = Vrr::RangeFor((output.flags & Vrr::OUTPUT_FLAG_VRR) != 0, output.refreshRate == VIDEO_OUT_REFRESH_RATE_119_88HZ);
	auto*      bytes = static_cast<uint8_t*>(status);
	std::memcpy(bytes, &output, sizeof(output));
	std::memset(bytes + sizeof(output), 0, 8);
	std::memcpy(bytes + sizeof(output), &range, sizeof(range));
	return OK;
}

KYTY_SYSV_ABI int VideoOutAllowOutputResolutionWqhdDetection(int handle) {
	if (DriverState().Get(handle) == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}
	return OK;
}

KYTY_SYSV_ABI int VideoOutVrrPegToFixedRate(int handle, uint64_t arg1, uint64_t arg2) {
	PRINT_NAME();

	static std::atomic_bool logged {false};
	if (!logged.exchange(true, std::memory_order_relaxed)) {
		LOGF("\t handle = %d\n"
		     "\t arg1   = 0x%016" PRIx64 "\n"
		     "\t arg2   = 0x%016" PRIx64 "\n",
		     handle, arg1, arg2);
	}
	// Fixed-rate vblanks until the title unpegs (Vrr::Active).
	Vrr::SetPegged(true);

	return OK;
}

KYTY_SYSV_ABI int VideoOutVrrUnpegFromFixedRate(int handle) {
	PRINT_NAME();

	static std::atomic_bool logged {false};
	if (!logged.exchange(true, std::memory_order_relaxed)) {
		LOGF("\t handle = %d\n", handle);
	}
	Vrr::SetPegged(false);

	return OK;
}

// The answer for a mode that is not to be had. A console tells modes it knows but does not offer from selectors that are none: measured for 0 to 63 on a base PS5
// (PS5_Vulkan, R92) and on 13.40 and 11.60 (AnyPS5's libSceVideoOut notes). The consoles disagree about 18, which is taken as none, as on two of three.
static int OutputModeRefusal(uint64_t mode) {
	switch (mode) {
		case 4:
		case 7:
		case 8:
		case 12:
		case 13:
		case 14:
		case 16:
		case 17:
		case 19: return VIDEO_OUT_ERROR_UNSUPPORTED_OUTPUT_MODE;
		default: return VIDEO_OUT_ERROR_UNKNOWN_OUTPUT_MODE;
	}
}

static int ValidateOutputConfig(int handle, uint64_t mode, const VideoOutOutputOptions* options,
                                void* reserved_ptr, uint64_t reserved) {
	if (DriverState().Get(handle) == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}

	if (reserved_ptr != nullptr || reserved != 0) {
		return VIDEO_OUT_ERROR_INVALID_VALUE;
	}

	if (options != nullptr) {
		// The first word is the one sceVideoOutInitializeOutputOptions writes, or 0 (what Kyty wrote before, and a record a title only cleared); a console takes any
		// value of word 3. What the other words are for is not known: nothing else is taken.
		for (size_t i = 0; i < std::size(options->internalData); i++) {
			const uint32_t v = options->internalData[i];
			if (v != 0 && i != 3 && !(i == 0 && v == VIDEO_OUT_OUTPUT_OPTIONS_INITIAL)) {
				return VIDEO_OUT_ERROR_INVALID_OPTION;
			}
		}
	}

	if (mode != VIDEO_OUT_OUTPUT_MODE_DEFAULT && mode != VIDEO_OUT_OUTPUT_MODE_119_88HZ &&
	    mode != Hmd2::OUTPUT_MODE_89_91HZ && mode != Hmd2::OUTPUT_MODE_119_88HZ) {
		return OutputModeRefusal(mode);
	}

	return OK;
}

KYTY_SYSV_ABI int VideoOutInitializeOutputOptions(VideoOutOutputOptions* options) {
	PRINT_NAME();

	if (options == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_ADDRESS;
	}

	memset(options, 0, sizeof(VideoOutOutputOptions));
	options->internalData[0] = VIDEO_OUT_OUTPUT_OPTIONS_INITIAL;

	return OK;
}

KYTY_SYSV_ABI int VideoOutIsOutputSupported(int handle, uint64_t mode,
                                            const VideoOutOutputOptions* options,
                                            void* reserved_ptr, uint64_t reserved) {
	PRINT_NAME();

	LOGF("\t mode = 0x%016" PRIx64 "\n", mode);

	int result = ValidateOutputConfig(handle, mode, options, reserved_ptr, reserved);
	if (result != OK) {
		return result;
	}

	if (mode == VIDEO_OUT_OUTPUT_MODE_119_88HZ) {
		return (OutputHzNow() >= Vrr::HIGH_RATE_HZ ? VIDEO_OUT_TRUE : VIDEO_OUT_FALSE);
	}

	return VIDEO_OUT_TRUE;
}

KYTY_SYSV_ABI int VideoOutConfigureOutput(int handle, uint64_t mode,
                                          const VideoOutOutputOptions* options, void* reserved_ptr,
                                          uint64_t reserved) {
	PRINT_NAME();

	LOGF("\t mode = 0x%016" PRIx64 "\n", mode);

	int result = VideoOutIsOutputSupported(handle, mode, options, reserved_ptr, reserved);
	if (result < 0) {
		return result;
	}
	if (result == VIDEO_OUT_FALSE) {
		return VIDEO_OUT_ERROR_UNAVAILABLE_OUTPUT_MODE;
	}

	auto* ctx = DriverState().Get(handle);
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}

	ctx->mutex.Lock();
	SetOutputModeLocked(*ctx, mode);
	TriggerVideoOutEvents(*ctx, VideoOutEventKind::OutputMode,
	                      reinterpret_cast<void*>(ctx->output_mode));
	ctx->mutex.Unlock();

	return OK;
}

KYTY_SYSV_ABI int VideoOutSetWindowModeMargins(int handle, int top, int bottom) {
	PRINT_NAME();

	[[maybe_unused]] auto* ctx = DriverState().Get(handle);
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}

	LOGF("\t top    = %d\n"
	     "\t bottom = %d\n",
	     top, bottom);

	return OK;
}

// Waits until the display is far enough along for the title to read its input. `mode` 0: until fewer than
// `value` (1 to 16) flips are pending (the count sceVideoOutIsFlipPending returns); `mode` 1: until the
// flip with flipArg `value` or a later one is on screen. Exactly at that point (one flip fewer than the
// limit, or that very flip shown), a nonzero `delay_us` also waits until `delay_us` after the shown flip,
// or until the next flip. `timeout_us`: none waits for ever, 0 does not wait.
KYTY_SYSV_ABI int VideoOutLatencyControlWaitBeforeInput(int handle, const VideoOutLatencyControlWaitParam* param,
                                                        const uint32_t* timeout_us) {
	PRINT_NAME();

	if (param == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_ADDRESS;
	}
	if (param->reserved0 != 0 || param->reserved1 != 0 || param->reserved2 != 0) {
		return VIDEO_OUT_ERROR_INVALID_VALUE;
	}
	auto* ctx = DriverState().Get(handle);
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}
	const bool by_arg = param->mode == 1;
	if (by_arg ? param->value < 0 : (param->mode != 0 || param->value < 1 || param->value > 16)) {
		return VIDEO_OUT_ERROR_INVALID_VALUE;
	}
	if (param->delay_us > 100000 || (timeout_us != nullptr && *timeout_us > 3600000000u)) {
		return VIDEO_OUT_ERROR_INVALID_VALUE;
	}

	static std::atomic<uint64_t> s_logged {~uint64_t {0}};
	const uint64_t               key = (static_cast<uint64_t>(param->mode) << 60u) ^ (static_cast<uint64_t>(param->value) << 32u) ^
	                     (static_cast<uint64_t>(param->delay_us) << 8u) ^ (timeout_us == nullptr ? 1u : (*timeout_us == 0 ? 2u : 3u));
	if (s_logged.exchange(key) != key) {
		std::fprintf(stderr, "vo: LatencyControlWaitBeforeInput mode %u value %" PRId64 " delay %u us timeout %s%u\n", param->mode,
		             param->value, param->delay_us, timeout_us == nullptr ? "none " : "", timeout_us == nullptr ? 0u : *timeout_us);
	}

	const uint64_t freq = LibKernel::KernelGetProcessTimeCounterFrequency();
	auto           us_to_ticks = [freq](uint64_t us) { return us * freq / 1000000u; };
	auto           ticks_to_us = [freq](uint64_t ticks) {
		return static_cast<uint32_t>(std::min<uint64_t>(ticks * 1000000u / freq + 1, 1000000u));
	};
	// Process time counter deadline: none, or 0 for no wait.
	const bool     forever  = timeout_us == nullptr;
	const uint64_t deadline = forever || *timeout_us == 0 ? 0 : LibKernel::KernelGetProcessTimeCounter() + us_to_ticks(*timeout_us);
	const bool     no_wait  = !forever && *timeout_us == 0;
	// Sleeps on the port's flip and vblank signal until `until` (0: no limit) or the deadline; false when the
	// deadline passed.
	auto wait_signal = [&](uint64_t until) {
		const uint64_t now = LibKernel::KernelGetProcessTimeCounter();
		if (deadline != 0 && now >= deadline) {
			return false;
		}
		uint64_t end = deadline;
		if (until != 0 && (end == 0 || until < end)) {
			end = until;
		}
		if (end == 0) {
			ctx->vblank_cond.Wait(&ctx->mutex);
		} else if (end > now) {
			ctx->vblank_cond.WaitFor(&ctx->mutex, ticks_to_us(end - now));
		}
		return true;
	};

	Common::LockGuard lock(ctx->mutex);
	if (LogFlips()) {
		VoLog("LatencyControlWaitBeforeInput enter", ctx->flip_status.flipPendingNum, ctx->flip_status.flipArg,
		      static_cast<int64_t>(ctx->flip_status.count));
	}
	for (;;) {
		if (!ctx->opened) {
			return VIDEO_OUT_ERROR_INVALID_HANDLE;
		}
		const auto&   st      = ctx->flip_status;
		const int64_t shown   = static_cast<int32_t>(st.flipArg);
		const int64_t pending = st.flipPendingNum;
		const bool    reached = by_arg ? shown >= param->value : pending < param->value;
		if (!reached) {
			if (no_wait || !wait_signal(0)) {
				return VIDEO_OUT_ERROR_TIMED_OUT;
			}
			continue;
		}
		const bool at_limit = by_arg ? shown == param->value : pending == param->value - 1;
		if (!at_limit || param->delay_us == 0 || st.count == 0) {
			break;
		}
		const uint64_t until = st.processTimeCounter + us_to_ticks(param->delay_us);
		const uint64_t now   = LibKernel::KernelGetProcessTimeCounter();
		if (until <= now) {
			break;
		}
		if (no_wait || (deadline != 0 && deadline <= now)) {
			return VIDEO_OUT_ERROR_TIMED_OUT;
		}
		// Until the delay ends or the next flip is shown, whichever comes first.
		const uint64_t count = st.count;
		while (ctx->opened && ctx->flip_status.count == count && LibKernel::KernelGetProcessTimeCounter() < until) {
			if (!wait_signal(until)) {
				return VIDEO_OUT_ERROR_TIMED_OUT;
			}
		}
		break;
	}
	if (LogFlips()) {
		VoLog("LatencyControlWaitBeforeInput exit", ctx->flip_status.flipPendingNum, ctx->flip_status.flipArg,
		      static_cast<int64_t>(ctx->flip_status.count));
	}

	return OK;
}

KYTY_SYSV_ABI int VideoOutLatencyMeasureSetStartPoint(int handle, uint32_t point) {
	PRINT_NAME();

	[[maybe_unused]] auto* ctx = DriverState().Get(handle);
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}

	LOGF("\t point = %" PRIu32 "\n", point);

	return OK;
}

// sceVideoOutSetGlobalBlendSpace (David, beta b5fb2729e). Stored only: nothing reads it yet. The beta fork's
// comment reads 0 as gamma and 1 as linear blending; not verified.
KYTY_SYSV_ABI int VideoOutSetGlobalBlendSpace(int handle, uint32_t space, uint32_t option) {
	PRINT_NAME();

	auto* ctx = DriverState().Get(handle);
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}
	if (space > 1u || option != 0u) {
		return VIDEO_OUT_ERROR_INVALID_VALUE;
	}
	Common::LockGuard lock(ctx->mutex);
	ctx->global_blend_space = space;
	return OK;
}

KYTY_SYSV_ABI int VideoOutColorSettingsSetGamma(VideoOutColorSettings* settings, float gamma) {
	PRINT_NAME();

	if (settings == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_ADDRESS;
	}

	if (gamma < 0.1f || gamma > 2.0f) {
		return VIDEO_OUT_ERROR_INVALID_VALUE;
	}

	settings->gamma = gamma;
	return OK;
}

KYTY_SYSV_ABI int VideoOutAdjustColor(int handle, const VideoOutColorSettings* settings) {
	PRINT_NAME();

	if (settings == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_ADDRESS;
	}

	auto* ctx = DriverState().Get(handle);
	if (ctx == nullptr) {
		return VIDEO_OUT_ERROR_INVALID_HANDLE;
	}
	ctx->mutex.Lock();
	ctx->gamma = settings->gamma;
	ctx->mutex.Unlock();

	return OK;
}

} // namespace Libs::VideoOut

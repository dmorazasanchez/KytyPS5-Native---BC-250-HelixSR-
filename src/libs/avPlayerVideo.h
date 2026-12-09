#ifndef LIBS_AVPLAYERVIDEO_H_
#define LIBS_AVPLAYERVIDEO_H_

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string_view>

#if defined(__GLIBC__)
#include <malloc.h>
#endif
#if defined(__linux__)
#include <dirent.h>
#include <sched.h>
#include <unistd.h>

#include <algorithm>
#include <string>
#include <thread>
#include <vector>
#endif

extern "C" {
#include <libswscale/swscale.h>
}

// AvPlayer's video output: the conversion into the guest's NV12 buffer and the switches around decoding.

namespace Libs::Audio::AvPlayer::Video {

// Writes a planar 8-bit 4:2:0 frame (yuv420p) into the guest's NV12 buffer: `rows` luma rows of `pitch` bytes, the
// interleaved U/V plane right after them (pitch * rows / 2 bytes). The bytes are those of the path it replaces, which
// converted into a new NV12 frame with sws_scale and then copied it row by row over a buffer filled with the padding
// values: `width` luma bytes for each of `height` rows, floor(height / 2) chroma rows of `width` bytes (U and V
// interleaved, so an odd width ends on a U), luma padding `luma_pad` (16, or 0 for full range), chroma padding 128.
// Only the padding is filled here, not the whole buffer first. The caller checks width <= pitch and height <= rows.
inline void Yuv420pToNv12(const uint8_t* y, int y_stride, const uint8_t* u, int u_stride, const uint8_t* v,
                          int v_stride, int width, int height, uint8_t* dst, uint32_t pitch, uint32_t rows,
                          uint8_t luma_pad) {
	const auto w = static_cast<size_t>(width);
	const auto p = static_cast<size_t>(pitch);
	for (int r = 0; r < height; r++) {
		uint8_t* row = dst + static_cast<size_t>(r) * p;
		std::memcpy(row, y + static_cast<ptrdiff_t>(r) * y_stride, w);
		std::memset(row + w, luma_pad, p - w);
	}
	std::memset(dst + static_cast<size_t>(height) * p, luma_pad, (static_cast<size_t>(rows) - height) * p);

	uint8_t*     c         = dst + p * rows;
	const size_t c_bytes   = p * rows / 2;
	const int    c_rows    = height / 2;
	const int    pairs     = width / 2;
	for (int r = 0; r < c_rows; r++) {
		uint8_t*       row = c + static_cast<size_t>(r) * p;
		const uint8_t* ur  = u + static_cast<ptrdiff_t>(r) * u_stride;
		const uint8_t* vr  = v + static_cast<ptrdiff_t>(r) * v_stride;
		for (int i = 0; i < pairs; i++) {
			row[2 * i]     = ur[i];
			row[2 * i + 1] = vr[i];
		}
		if ((width & 1) != 0) {
			row[w - 1] = ur[pairs];
		}
		std::memset(row + w, 128, p - w);
	}
	const size_t done = static_cast<size_t>(c_rows) * p;
	std::memset(c + done, 128, c_bytes - done);
}

// sws_scale picks the input range from the pixel format (full only for the yuvj formats) and gives NV12 limited range
// unless told otherwise, so a full-range video came out squeezed into 16-235 while the guest is told it is full range
// (video_full_range_flag from the stream) and its padding is full-range black: a washed-out picture. Checked with this
// FFmpeg (7.1): yuvj420p luma 0/128/255 became 16/126/235, chroma 0/255 became 16/240. This sets the input range from
// the format or the frame and the output range to what the guest is told. False when swscale refuses.
inline bool MatchOutputRange(SwsContext* sws, bool src_full, bool dst_full) {
	int* inv_table = nullptr;
	int* table     = nullptr;
	int  src_range = 0;
	int  dst_range = 0;
	int  brightness = 0, contrast = 0, saturation = 0;
	if (sws_getColorspaceDetails(sws, &inv_table, &src_range, &table, &dst_range, &brightness, &contrast, &saturation) <
	    0) {
		return false;
	}
	return sws_setColorspaceDetails(sws, inv_table, src_full ? 1 : 0, table, dst_full ? 1 : 0, brightness, contrast,
	                                saturation) >= 0;
}

// KYTY_AVPLAYER_CONVERT=sws: the old conversion, a new NV12 frame from sws_scale for every decoded frame (1.75 MB at
// 1080x1080) and a copy from it, and full-range video squeezed into limited range (MatchOutputRange). Unset or anything
// else: yuv420p frames, the usual output of the H.264, HEVC, VP8/VP9 and MPEG decoders, and yuvj420p frames of a stream
// the guest is told is full range, go straight into the guest buffer; other formats still go through sws_scale, into
// one NV12 frame that is kept for the stream (freed at stop, seek and close), in the range the guest is told. For
// limited-range video the output is the same bytes as the old path (tests/AvPlayerNv12Tests.cpp); full-range video
// keeps its full range. Measured on Saros (2026-12-09): the per-frame frame was about 430 page faults per frame with
// KYTY_MALLOC_MMAP_THRESHOLD, and memory kept by glibc after each video without it.
inline bool ConvertDirect() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_AVPLAYER_CONVERT");
		return v == nullptr || std::string_view(v) != "sws";
	}();
	return on;
}

// KYTY_AVPLAYER_TRIM=0: leave glibc's heap as it is when a video stops. Unset or anything else: after a video stops
// (its decoder, frames and buffers are freed by then) malloc_trim(0) gives the free memory in glibc's heap areas back
// to the system, and one line logs how much and how long it took. Without it the decoder's freed frame pool stays in
// the process (Saros 2026-12-09: 85-115 MiB kept per video without a fixed mmap threshold).
inline bool TrimOnStop() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_AVPLAYER_TRIM");
		return v == nullptr || std::string_view(v) != "0";
	}();
	return on;
}

// The process's resident memory in MiB (/proc/self/statm), 0 where it cannot be read.
inline size_t ResidentMiB() {
	FILE* f = std::fopen("/proc/self/statm", "r");
	if (f == nullptr) {
		return 0;
	}
	unsigned long size = 0, resident = 0;
	const int n = std::fscanf(f, "%lu %lu", &size, &resident);
	std::fclose(f);
	return n == 2 ? static_cast<size_t>(resident) * 4096 / (1024 * 1024) : 0;
}

// Once after a video stopped (see TrimOnStop). Runs on the thread that stopped the player; glibc holds each arena's
// lock while it trims that arena, so other threads' allocations can wait for that long; the logged time says how long.
inline void TrimAfterVideo() {
#if defined(__GLIBC__)
	if (!TrimOnStop()) {
		return;
	}
	const size_t before = ResidentMiB();
	const auto   t0     = std::chrono::steady_clock::now();
	malloc_trim(0);
	const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	std::printf(
	    "AvPlayer: malloc_trim after the video: resident %zu -> %zu MiB in %.1f ms (KYTY_AVPLAYER_TRIM=0 turns it off)\n",
	    before, ResidentMiB(), ms);
#endif
}

// KYTY_AVPLAYER_THREADS=<0..16>: video decoder threads (FFmpeg frame and slice threading); 1 (or 0, its old "off") is
// FFmpeg's own single thread. Unset or anything that does not parse: kDefaultThreads. The threads run at idle priority
// unless KYTY_AVPLAYER_THREAD_PRIO=normal (NewDecoderThreads). Frame threading delays output by about one frame per extra
// thread and keeps one more frame set per thread; a seek or stop also waits for the frames in flight, after the threads
// get normal priority back and outside AvPlayer's lock (FreeRetiredDecoder; logged when it takes long). No "auto":
// FFmpeg would size it from the CPUs the guest sees (about 14).
inline std::optional<int> ParseThreads(const char* text) {
	if (text == nullptr) {
		return std::nullopt;
	}
	const std::string_view s(text);
	if (s.empty() || s.size() > 2) {
		return std::nullopt;
	}
	int n = 0;
	for (char ch : s) {
		if (ch < '0' || ch > '9') {
			return std::nullopt;
		}
		n = n * 10 + (ch - '0');
	}
	if (n > 16) {
		return std::nullopt;
	}
	return n == 0 ? 1 : n;
}

// 4: Saros' opening video (H.264 4K 60 fps) needs 132 % of real time on one thread of the BC-250; four idle-priority
// threads can use what the title leaves free.
inline constexpr int kDefaultThreads = 4;

inline int DecoderThreads() {
	static const int n = ParseThreads(std::getenv("KYTY_AVPLAYER_THREADS")).value_or(kDefaultThreads);
	return n;
}

// KYTY_AVPLAYER_THREAD_PRIO=normal: FFmpeg's decoder threads keep the priority and CPUs of the guest thread that
// started the video. Unset or anything else: idle priority (SCHED_IDLE). With the kernel's own scheduler that means they
// run only on CPU time no other thread wants; under a sched_ext scheduler (scx_lavd on the BC-250) it is only the lowest
// weight, so they still get some time on a busy CPU. kernel/pthread.cpp's thread layout keeps them on the CPUs it gives
// Kyty's devices (the guest CPUs no title thread has to itself). Measured on Saros 2026-12-09 at normal
// priority: 2 threads raised frames >= 20 ms from 7-9 % to 11-22 % during 4K 24 fps videos.
inline bool ThreadsIdle() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_AVPLAYER_THREAD_PRIO");
		return v == nullptr || std::string_view(v) != "normal";
	}();
	return on;
}

// The threads FFmpeg starts while a decoder opens (avcodec_open2). Construct it right before, call MakeIdle right
// after: each thread started in between that names itself as FFmpeg's ("av:...", waiting up to kNameWaitMs for threads
// that have not named themselves yet) goes to idle priority (SCHED_IDLE) on every CPU, until the thread layout (if on)
// narrows that within a second. The opening thread keeps its priority: it holds
// AvPlayer's lock meanwhile. NormalAgain gives them normal priority back before the decoder is closed, so the wait for
// their frames in flight is not at idle priority.
class NewDecoderThreads {
public:
	static constexpr int kNameWaitMs = 50;

	NewDecoderThreads() {
#if defined(__linux__)
		before_ = Tids();
#endif
	}
	// How many threads were put at idle priority; -1 when /proc/self/task could not be read or not on Linux.
	int MakeIdle() {
#if defined(__linux__)
		if (before_.empty()) {
			return -1;
		}
		cpu_set_t all;
		CPU_ZERO(&all);
		for (int cpu = 0; cpu < CPU_SETSIZE; cpu++) {
			CPU_SET(cpu, &all);
		}
		std::vector<long> fresh;
		for (const long tid: Tids()) {
			if (!std::binary_search(before_.begin(), before_.end(), tid)) {
				fresh.push_back(tid);
			}
		}
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kNameWaitMs);
		for (;;) {
			bool unnamed = false;
			for (auto& tid: fresh) {
				if (tid == 0) {
					continue;
				}
				const std::string name = Comm(tid);
				if (name.rfind("av:", 0) == 0) {
					sched_param idle {};
					if (sched_setscheduler(static_cast<pid_t>(tid), SCHED_IDLE, &idle) == 0) {
						sched_setaffinity(static_cast<pid_t>(tid), sizeof(all), &all);
						idle_.push_back(tid);
					}
					tid = 0;
				} else if (name.empty()) {
					tid = 0; // gone
				} else {
					unnamed = true; // not FFmpeg's, or not named yet
				}
			}
			if (!unnamed || std::chrono::steady_clock::now() >= deadline) {
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return static_cast<int>(idle_.size());
#else
		return -1;
#endif
	}
	// Back to normal priority (SCHED_OTHER) for the threads MakeIdle lowered. Leaving SCHED_IDLE needs RLIMIT_NICE of at
	// least 20 (the BC-250's session has 31) or CAP_SYS_NICE. Returns how many were lowered and could not be raised.
	int NormalAgain() {
		int refused = 0;
#if defined(__linux__)
		for (const long tid: idle_) {
			sched_param normal {};
			if (sched_setscheduler(static_cast<pid_t>(tid), SCHED_OTHER, &normal) != 0 && errno != ESRCH) {
				refused++;
			}
		}
		idle_.clear();
#endif
		return refused;
	}

#if defined(__linux__)
	static std::vector<long> Tids() {
		std::vector<long> v;
		if (DIR* dir = opendir("/proc/self/task"); dir != nullptr) {
			while (const auto* entry = readdir(dir)) {
				const long tid = std::strtol(entry->d_name, nullptr, 10);
				if (tid > 0) {
					v.push_back(tid);
				}
			}
			closedir(dir);
		}
		std::sort(v.begin(), v.end());
		return v;
	}
	static std::string Comm(long tid) {
		char path[64];
		std::snprintf(path, sizeof(path), "/proc/self/task/%ld/comm", tid);
		FILE* f = std::fopen(path, "r");
		if (f == nullptr) {
			return {};
		}
		char       name[32] = {};
		const bool ok       = std::fgets(name, sizeof(name), f) != nullptr;
		std::fclose(f);
		std::string s = ok ? name : "";
		while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) {
			s.pop_back();
		}
		return s;
	}

private:
	std::vector<long> before_;
	std::vector<long> idle_; // at most the decoder's thread count
#endif
};

// KYTY_AVPLAYER_DROP=0: hand every frame to the guest, however late (AvPlayer before 2026-12-09). Unset or anything
// else: a video whose decoder falls behind the player's clock catches up as video players do (CatchUp):
// - a frame more than one frame interval late is dropped before conversion (never a segment's first, at most
//   kMaxDropRun in a row);
// - more than two intervals behind, the decoder skips frames no other frame refers to (AVDISCARD_NONREF) until a frame
//   is on time; that can end at any frame, as nothing needs the skipped ones;
// - more than kSkipToKeyMs behind, it decodes only key frames (AVDISCARD_NONKEY), and goes back to skipping
//   non-reference frames right before the next key frame's packet is sent, so it never starts decoding mid-GOP without
//   the frames the GOP refers to (with frame threading, several packets are in flight when a frame comes out). Only when
//   the stream has shown key frames at most kMaxKeyIntervalMs apart, so the wait for the next one is bounded.
// Frames before the segment's start (the lead-in from the key frame before a seek target) are not judged. Judged only
// while the player's clock runs (playing, not paused), whatever the guest's sync mode. Without it, Saros' opening video
// (decoder at 132 % of real time) fell 11.8 s behind its audio and its last 12 s were never shown.
inline bool DropLate() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_AVPLAYER_DROP");
		return v == nullptr || std::string_view(v) != "0";
	}();
	return on;
}

inline constexpr uint32_t kMaxDropRun       = 7;
inline constexpr int64_t  kSkipToKeyMs      = 500;
inline constexpr int64_t  kMaxKeyIntervalMs = 5000;

// The catch-up decision (decoder thread only; a new one per segment).
struct CatchUp {
	enum class Skip { None, NonRef, NonKey };

	Skip     skip   = Skip::None;
	bool     passed = false; // a frame of this segment has gone on to the guest
	uint32_t run    = 0;     // frames dropped in a row
	int64_t  key_ms[2] {-1, -1}; // stream times of the last two key packets sent
	uint32_t to_key = 0;         // times it went to key frames only

	struct Step {
		bool drop = false;
		Skip skip = Skip::None;
	};
	// For each decoded frame: `late_ms` on the player's clock; `timed`: the clock runs (playing, not paused).
	Step Decide(int64_t late_ms, double frame_ms, bool timed) {
		Step step;
		if (timed && frame_ms > 0) {
			const double late = static_cast<double>(late_ms);
			if (late_ms > kSkipToKeyMs && KeysClose() && skip != Skip::NonKey) {
				skip = Skip::NonKey;
				to_key++;
			} else if (late > 2 * frame_ms && skip == Skip::None) {
				skip = Skip::NonRef;
			} else if (late_ms <= 0 && skip == Skip::NonRef) {
				skip = Skip::None;
			}
			step.drop = passed && late > frame_ms && run < kMaxDropRun;
		} else if (skip == Skip::NonRef) {
			skip = Skip::None; // a NonKey wait ends only at a key packet (OnKeyPacket)
		}
		step.skip = skip;
		run       = step.drop ? run + 1 : 0;
		passed    = passed || !step.drop;
		return step;
	}
	// Right before a key frame's packet is sent (`ms`: its stream time). True when the skip mode changed.
	bool OnKeyPacket(int64_t ms) {
		if (ms != key_ms[1]) {
			key_ms[0] = key_ms[1];
			key_ms[1] = ms;
		}
		if (skip == Skip::NonKey) {
			skip = Skip::NonRef;
			return true;
		}
		return false;
	}
	bool KeysClose() const {
		return key_ms[0] >= 0 && key_ms[1] > key_ms[0] && key_ms[1] - key_ms[0] <= kMaxKeyIntervalMs;
	}
};

// KYTY_AVPLAYER_STATS=0: no per-video statistics. Unset or anything else: AvPlayer measures each video and logs one line
// when it stops (or is restarted by a seek or track change). AvPlayer never drops a frame: a frame finished after its
// time is handed to the guest as soon as it asks. Whether the decoder keeps up is the decode cost: decoding and
// conversion time per frame against the frame interval (100 % = exactly real time), which pauses, seeks and the clock do
// not affect. Lateness is judged on the player's clock, the one Video() hands frames out by; with an audio stream it
// follows the audio the guest has taken, so it also reflects how the guest pulls audio. It is counted after a warm-up
// that ends with the first frame ready on time, so start-up and the catch-up after a seek are reported apart. Cost: a
// few clock reads and one lock of the player per frame. With decoder threads the cost is the time the player waited for
// each frame, not CPU time: above 100 % the threads did not keep up. While the decoder skips frames (KYTY_AVPLAYER_DROP)
// the time for the packets it discards counts toward the frames that come out.
inline bool StatsOn() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_AVPLAYER_STATS");
		return v == nullptr || std::string_view(v) != "0";
	}();
	return on;
}

// One video's statistics; times in ms. Updated by the decoder thread and by the guest's Video() call, both under the
// player's lock; the line is written after the decoder thread has stopped.
struct VideoStats {
	double   frame_ms         = 0; // 1000 / frame rate, 0 when the stream does not say
	uint32_t decoded          = 0; // frames out of the decoder, dropped ones included
	uint32_t shown            = 0; // frames the guest took
	double   busy_ms          = 0; // time in the decoder and the conversion (send, receive, conversion)
	double   busy_max_ms      = 0; // the longest for one frame
	bool     warmed           = false;
	uint32_t warmup_frames    = 0; // frames ready late before the first one on time (start-up, catch-up after a seek)
	int64_t  warmup_late_max  = 0;
	uint32_t ready_late       = 0; // after the warm-up: frames ready after their time
	uint32_t ready_late_frame = 0; //   of them more than one frame interval after it
	int64_t  ready_late_max   = 0;
	uint32_t shown_late_frame = 0; // after the warm-up: frames the guest took more than one frame interval late
	int64_t  shown_late_max   = 0;
	uint32_t dropped          = 0; // late frames dropped before conversion (KYTY_AVPLAYER_DROP)
	uint32_t skipping         = 0; // frames decoded while the decoder skipped frames to catch up
	uint32_t to_key           = 0; // times it skipped to a key frame
	bool     sync_off         = false; // the guest turned the player's timing off (AvPlayerSetAvSyncMode 1) at some point

	// A frame is ready `late_ms` after its time (negative: early) after `frame_busy_ms` of decoding and conversion.
	// `timed`: false while paused or stopping, when the clock does not run: counted and costed, not judged.
	void OnReady(int64_t late_ms, double frame_busy_ms, bool timed) {
		decoded++;
		busy_ms += frame_busy_ms;
		busy_max_ms = frame_busy_ms > busy_max_ms ? frame_busy_ms : busy_max_ms;
		if (!timed) {
			return;
		}
		if (!warmed) {
			if (late_ms <= 0) {
				warmed = true;
			} else {
				warmup_frames++;
				warmup_late_max = late_ms > warmup_late_max ? late_ms : warmup_late_max;
			}
			return;
		}
		if (late_ms > 0) {
			ready_late++;
			if (frame_ms > 0 && static_cast<double>(late_ms) > frame_ms) {
				ready_late_frame++;
			}
			ready_late_max = late_ms > ready_late_max ? late_ms : ready_late_max;
		}
	}
	// The guest takes a frame `late_ms` after its time. `timed`: false for frames handed over without timing (a seek
	// frame while paused, sync turned off): counted, not judged; so are frames taken during the warm-up.
	void OnShown(int64_t late_ms, bool timed) {
		shown++;
		if (!timed || !warmed) {
			return;
		}
		if (frame_ms > 0 && static_cast<double>(late_ms) > frame_ms) {
			shown_late_frame++;
		}
		shown_late_max = late_ms > shown_late_max ? late_ms : shown_late_max;
	}
	// A late frame dropped before conversion after `frame_busy_ms` of decoding.
	void OnDropped(double frame_busy_ms) {
		decoded++;
		dropped++;
		busy_ms += frame_busy_ms;
		busy_max_ms = frame_busy_ms > busy_max_ms ? frame_busy_ms : busy_max_ms;
	}
	// Decoding and conversion time per frame as a share of the frame interval: above 100 % the decoder cannot keep up.
	double CostPercent() const { return decoded > 0 && frame_ms > 0 ? 100.0 * busy_ms / (decoded * frame_ms) : 0; }

	// The log line (no newline).
	int Format(char* out, size_t size, const char* codec, int width, int height) const {
		const double fps = frame_ms > 0 ? 1000.0 / frame_ms : 0;
		return std::snprintf(
		    out, size,
		    "AvPlayer video stats: %s %dx%d %.2f fps, %u decoded, %u shown; decode cost %.0f%% of real time (%.1f ms/frame, "
		    "max %.1f); warm-up %u frames late (max %lld ms)%s; after it: ready late %u (>1 frame %u, max %lld ms), "
		    "shown >1 frame late %u (max %lld ms); dropped %u, decoded while skipping %u, skipped to a key frame %u "
		    "times%s (KYTY_AVPLAYER_STATS=0 turns it off)",
		    codec != nullptr ? codec : "?", width, height, fps, decoded, shown, CostPercent(),
		    decoded > 0 ? busy_ms / decoded : 0.0, busy_max_ms, warmup_frames, static_cast<long long>(warmup_late_max),
		    warmed ? "" : " [never on time]", ready_late, ready_late_frame, static_cast<long long>(ready_late_max),
		    shown_late_frame, static_cast<long long>(shown_late_max), dropped, skipping, to_key,
		    sync_off ? " [sync off]" : "");
	}
};

} // namespace Libs::Audio::AvPlayer::Video

#endif /* LIBS_AVPLAYERVIDEO_H_ */

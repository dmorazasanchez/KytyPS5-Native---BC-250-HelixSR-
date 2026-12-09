#include "libs/avPlayerVideo.h"

#include <gtest/gtest.h>

#include <pthread.h>
#include <sys/resource.h>
#include <sched.h>
#include <unistd.h>

#include <atomic>

#include <cstdint>
#include <random>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

// The direct yuv420p -> NV12 conversion against the path it replaces in AvPlayer's PrepareVideo: sws_scale
// (SWS_FAST_BILINEAR, same size) into a new NV12 frame, then the whole guest buffer filled with the padding values and
// the frame copied in row by row (width bytes per row, floor(height / 2) chroma rows). Same bytes expected everywhere,
// padding included.

namespace {

namespace Video = Libs::Audio::AvPlayer::Video;

uint32_t AlignUp(uint32_t v, uint32_t a) {
	return (v + a - 1) / a * a;
}

struct Case {
	int      width;
	int      height;
	uint32_t pitch;
	uint32_t rows;
	uint8_t  luma_pad;
};

AVFrame* RandomYuv420p(int w, int h, uint32_t seed) {
	AVFrame* f = av_frame_alloc();
	f->format  = AV_PIX_FMT_YUV420P;
	f->width   = w;
	f->height  = h;
	EXPECT_GE(av_frame_get_buffer(f, 0), 0);
	std::mt19937 rng(seed);
	for (int plane = 0; plane < 3; plane++) {
		const int ph = plane == 0 ? h : (h + 1) / 2;
		for (int r = 0; r < ph; r++) {
			for (int x = 0; x < f->linesize[plane]; x++) {
				f->data[plane][r * f->linesize[plane] + x] = static_cast<uint8_t>(rng());
			}
		}
	}
	return f;
}

// The old PrepareVideo path, as it was before the direct conversion.
std::vector<uint8_t> OldPath(const AVFrame* src, const Case& k) {
	std::vector<uint8_t> buf(static_cast<size_t>(k.pitch) * k.rows * 3 / 2, 0xEE);
	AVFrame*             tmp = av_frame_alloc();
	tmp->format              = AV_PIX_FMT_NV12;
	tmp->width               = src->width;
	tmp->height              = src->height;
	EXPECT_GE(av_frame_get_buffer(tmp, 0), 0);
	SwsContext* sws = sws_getContext(src->width, src->height, static_cast<AVPixelFormat>(src->format), src->width,
	                                 src->height, AV_PIX_FMT_NV12, SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
	EXPECT_NE(sws, nullptr);
	EXPECT_EQ(sws_scale(sws, src->data, src->linesize, 0, src->height, tmp->data, tmp->linesize), src->height);
	uint8_t* dst = buf.data();
	uint8_t* c   = dst + static_cast<size_t>(k.pitch) * k.rows;
	std::memset(dst, k.luma_pad, static_cast<size_t>(k.pitch) * k.rows);
	std::memset(c, 128, static_cast<size_t>(k.pitch) * k.rows / 2);
	for (int y = 0; y < src->height; y++) {
		std::memcpy(dst + y * k.pitch, tmp->data[0] + y * tmp->linesize[0], src->width);
	}
	for (int y = 0; y < src->height / 2; y++) {
		std::memcpy(c + y * k.pitch, tmp->data[1] + y * tmp->linesize[1], src->width);
	}
	sws_freeContext(sws);
	av_frame_free(&tmp);
	return buf;
}

std::vector<uint8_t> NewPath(const AVFrame* src, const Case& k) {
	std::vector<uint8_t> buf(static_cast<size_t>(k.pitch) * k.rows * 3 / 2, 0xEE);
	Video::Yuv420pToNv12(src->data[0], src->linesize[0], src->data[1], src->linesize[1], src->data[2], src->linesize[2],
	                     src->width, src->height, buf.data(), k.pitch, k.rows, k.luma_pad);
	return buf;
}

void ExpectSame(const Case& k, uint32_t seed) {
	AVFrame*   src = RandomYuv420p(k.width, k.height, seed);
	const auto a   = OldPath(src, k);
	const auto b   = NewPath(src, k);
	ASSERT_EQ(a.size(), b.size());
	size_t first = a.size();
	for (size_t i = 0; i < a.size(); i++) {
		if (a[i] != b[i]) {
			first = i;
			break;
		}
	}
	EXPECT_EQ(first, a.size()) << k.width << "x" << k.height << " pitch " << k.pitch << " rows " << k.rows
	                           << ": first difference at byte " << first;
	av_frame_free(&src);
}

// AvPlayer's own geometry: width and height aligned to 16 (vdec2 keeps them as they are), pitch aligned to 256.
Case Player(int w, int h, uint8_t pad = 16) {
	return {w, h, AlignUp(AlignUp(static_cast<uint32_t>(w), 16), 256), AlignUp(static_cast<uint32_t>(h), 16), pad};
}
Case Vdec2(int w, int h, uint8_t pad = 16) {
	return {w, h, AlignUp(static_cast<uint32_t>(w), 256), static_cast<uint32_t>(h), pad};
}

} // namespace

TEST(AvPlayerNv12, CommonSizesMatchTheOldPath) {
	ExpectSame(Player(1920, 1080), 1);
	ExpectSame(Player(1080, 1080), 2);
	ExpectSame(Player(1280, 720), 3);
	ExpectSame(Player(3840, 2160), 4);
}

TEST(AvPlayerNv12, FullRangePaddingMatches) {
	ExpectSame(Player(1920, 1080, 0), 5);
	ExpectSame(Vdec2(1918, 1078, 0), 6);
}

TEST(AvPlayerNv12, OddAndSmallSizesMatch) {
	ExpectSame(Player(33, 31), 7);
	ExpectSame(Player(17, 9), 8);
	ExpectSame(Vdec2(33, 31), 9);
	ExpectSame(Vdec2(17, 9), 10);
	ExpectSame(Vdec2(3, 3), 11);
	ExpectSame(Vdec2(255, 257), 12);
	ExpectSame(Player(1919, 1079), 13);
}

TEST(AvPlayerNv12, FrameSmallerThanTheStream) {
	// A frame smaller than codecpar's size: the rest is padding.
	ExpectSame({1280, 720, 2048, 1088, 16}, 14);
	ExpectSame({641, 361, 2048, 1088, 16}, 15);
}

TEST(AvPlayerNv12, FullRangeKeepsItsValues) {
	// yuvj420p of a stream reported full range goes straight through: luma 0 and 255 stay, padding is full-range black.
	AVFrame* src = RandomYuv420p(64, 64, 16);
	src->format  = AV_PIX_FMT_YUVJ420P;
	const Case k = Player(64, 64, 0);
	const auto b = NewPath(src, k);
	for (int y = 0; y < 64; y++) {
		for (int x = 0; x < 64; x++) {
			ASSERT_EQ(b[static_cast<size_t>(y) * k.pitch + x], src->data[0][y * src->linesize[0] + x]);
		}
		ASSERT_EQ(b[static_cast<size_t>(y) * k.pitch + 64], 0);
	}
	av_frame_free(&src);
}

TEST(AvPlayerNv12, SwsKeepsFullRangeWhenTold) {
	// A full-range format sws_scale still converts (4:2:2): with MatchOutputRange(full, full) luma 0 and 255 stay.
	AVFrame* s = av_frame_alloc();
	s->format  = AV_PIX_FMT_YUVJ422P;
	s->width   = 64;
	s->height  = 64;
	ASSERT_GE(av_frame_get_buffer(s, 0), 0);
	for (int y = 0; y < 64; y++) {
		for (int x = 0; x < 64; x++) {
			s->data[0][y * s->linesize[0] + x] = x < 32 ? 0 : 255;
		}
		for (int x = 0; x < 32; x++) {
			s->data[1][y * s->linesize[1] + x] = 128;
			s->data[2][y * s->linesize[2] + x] = 128;
		}
	}
	AVFrame* d = av_frame_alloc();
	d->format  = AV_PIX_FMT_NV12;
	d->width   = 64;
	d->height  = 64;
	ASSERT_GE(av_frame_get_buffer(d, 0), 0);
	SwsContext* sws = sws_getContext(64, 64, AV_PIX_FMT_YUVJ422P, 64, 64, AV_PIX_FMT_NV12, SWS_FAST_BILINEAR, nullptr,
	                                 nullptr, nullptr);
	ASSERT_NE(sws, nullptr);
	sws_scale(sws, s->data, s->linesize, 0, 64, d->data, d->linesize);
	EXPECT_EQ(d->data[0][60], 235) << "what the old path gave: limited range";
	ASSERT_TRUE(Video::MatchOutputRange(sws, true, true));
	sws_scale(sws, s->data, s->linesize, 0, 64, d->data, d->linesize);
	EXPECT_EQ(d->data[0][5], 0);
	EXPECT_EQ(d->data[0][60], 255);
	sws_freeContext(sws);
	av_frame_free(&s);
	av_frame_free(&d);
}

TEST(AvPlayerNv12, DifferentPlaneStridesMatch) {
	// Decoders can hand over U and V planes with different strides, all wider than the picture.
	const int    w = 99, h = 51, cw = (w + 1) / 2, ch = (h + 1) / 2;
	const int    ys = 160, us = 80, vs = 144;
	std::mt19937 rng(17);
	std::vector<uint8_t> yp(static_cast<size_t>(ys) * h), up(static_cast<size_t>(us) * ch), vp(static_cast<size_t>(vs) * ch);
	for (auto* p : {&yp, &up, &vp}) {
		for (auto& b : *p) {
			b = static_cast<uint8_t>(rng());
		}
	}
	(void)cw;
	AVFrame* f     = av_frame_alloc();
	f->format      = AV_PIX_FMT_YUV420P;
	f->width       = w;
	f->height      = h;
	f->data[0]     = yp.data();
	f->data[1]     = up.data();
	f->data[2]     = vp.data();
	f->linesize[0] = ys;
	f->linesize[1] = us;
	f->linesize[2] = vs;
	const Case k   = Vdec2(w, h);
	const auto a   = OldPath(f, k);
	const auto n   = NewPath(f, k);
	EXPECT_TRUE(a == n);
	av_frame_free(&f);
}

TEST(AvPlayerThreads, Parse) {
	EXPECT_FALSE(Video::ParseThreads(nullptr));
	EXPECT_FALSE(Video::ParseThreads(""));
	EXPECT_EQ(Video::ParseThreads("0"), 1); // the old "off": one thread
	EXPECT_FALSE(Video::ParseThreads("17"));
	EXPECT_FALSE(Video::ParseThreads("100"));
	EXPECT_FALSE(Video::ParseThreads("-1"));
	EXPECT_FALSE(Video::ParseThreads("4x"));
	EXPECT_EQ(Video::ParseThreads("1"), 1);
	EXPECT_EQ(Video::ParseThreads("4"), 4);
	EXPECT_EQ(Video::ParseThreads("16"), 16);
	EXPECT_FALSE(Video::ParseThreads("auto"));
}

TEST(AvPlayerStats, WarmUpThenLateFrames) {
	Video::VideoStats st;
	st.frame_ms = 1000.0 / 24;
	st.OnReady(120, 30.0, true); // start-up: late until the first frame on time
	st.OnReady(60, 20.0, true);
	st.OnShown(120, true);       // taken during the warm-up: not judged
	st.OnReady(-5, 20.0, true);  // first on time: warm-up over
	st.OnReady(10, 35.0, true);  // late, within a frame
	st.OnReady(50, 45.0, true);  // late by more than a frame (41.7 ms)
	st.OnReady(900, 10.0, false); // while paused or stopping: costed, not judged
	EXPECT_EQ(st.decoded, 6u);
	EXPECT_TRUE(st.warmed);
	EXPECT_EQ(st.warmup_frames, 2u);
	EXPECT_EQ(st.warmup_late_max, 120);
	EXPECT_EQ(st.ready_late, 2u);
	EXPECT_EQ(st.ready_late_frame, 1u);
	EXPECT_EQ(st.ready_late_max, 50);
	EXPECT_DOUBLE_EQ(st.busy_ms, 160.0);
	EXPECT_DOUBLE_EQ(st.busy_max_ms, 45.0);
	EXPECT_NEAR(st.CostPercent(), 100.0 * 160.0 / (6 * 1000.0 / 24), 1e-9);
	st.OnShown(5, true);
	st.OnShown(60, true);
	st.OnShown(500, false);
	EXPECT_EQ(st.shown, 4u);
	EXPECT_EQ(st.shown_late_frame, 1u);
	EXPECT_EQ(st.shown_late_max, 60);
	char line[640];
	ASSERT_GT(st.Format(line, sizeof(line), "h264", 3840, 2160), 0);
	EXPECT_NE(std::string(line).find("h264 3840x2160 24.00 fps, 6 decoded, 4 shown; decode cost 64% of real time "
	                                 "(26.7 ms/frame, max 45.0); warm-up 2 frames late (max 120 ms); after it: ready "
	                                 "late 2 (>1 frame 1, max 50 ms), shown >1 frame late 1 (max 60 ms)"),
	          std::string::npos)
	    << line;
}

TEST(AvPlayerStats, NeverOnTimeAndUnknownRate) {
	Video::VideoStats st;
	st.OnReady(500, 1.0, true);
	st.OnReady(600, 1.0, true);
	st.OnShown(700, true);
	EXPECT_FALSE(st.warmed);
	EXPECT_EQ(st.warmup_frames, 2u);
	EXPECT_EQ(st.ready_late, 0u);
	EXPECT_EQ(st.shown_late_frame, 0u);
	EXPECT_EQ(st.CostPercent(), 0.0);
	char line[640];
	st.Format(line, sizeof(line), nullptr, 0, 0);
	EXPECT_NE(std::string(line).find("[never on time]"), std::string::npos) << line;
}

TEST(AvPlayerCatchUp, DropsLateFramesAndSkipsWhileBehind) {
	using Skip = Video::CatchUp::Skip;
	Video::CatchUp c;
	const double   f = 1000.0 / 60; // 16.7 ms
	// The first frame of a segment is never dropped, however late.
	auto s = c.Decide(200, f, true);
	EXPECT_FALSE(s.drop);
	EXPECT_EQ(s.skip, Skip::NonRef); // more than two intervals behind
	// Late by more than one interval: dropped, skipping continues.
	s = c.Decide(100, f, true);
	EXPECT_TRUE(s.drop);
	EXPECT_EQ(s.skip, Skip::NonRef);
	// Late within one interval: shown, still skipping until a frame is on time.
	s = c.Decide(10, f, true);
	EXPECT_FALSE(s.drop);
	EXPECT_EQ(s.skip, Skip::NonRef);
	// On time: caught up.
	s = c.Decide(-3, f, true);
	EXPECT_FALSE(s.drop);
	EXPECT_EQ(s.skip, Skip::None);
}

TEST(AvPlayerCatchUp, KeyFramesOnlyNeedsCloseKeyFramesAndEndsAtAKeyPacket) {
	using Skip = Video::CatchUp::Skip;
	Video::CatchUp c;
	const double   f = 1000.0 / 60;
	c.OnKeyPacket(0);
	c.Decide(0, f, true);
	// One key frame seen: the distance to the next is unknown, so no key-frames-only wait.
	EXPECT_EQ(c.Decide(Video::kSkipToKeyMs + 1, f, true).skip, Skip::NonRef);
	c.Decide(-1, f, true);
	EXPECT_FALSE(c.OnKeyPacket(2000));
	EXPECT_TRUE(c.KeysClose());
	auto s = c.Decide(Video::kSkipToKeyMs + 1, f, true);
	EXPECT_EQ(s.skip, Skip::NonKey);
	EXPECT_EQ(c.to_key, 1u);
	// On-time or paused frames do not end it: frames already in flight came from before the switch.
	EXPECT_EQ(c.Decide(-5, f, true).skip, Skip::NonKey);
	EXPECT_EQ(c.Decide(0, f, false).skip, Skip::NonKey);
	EXPECT_EQ(c.to_key, 1u);
	// The next key packet ends it, down to skipping non-reference frames until a frame is on time.
	EXPECT_TRUE(c.OnKeyPacket(4000));
	EXPECT_EQ(c.skip, Skip::NonRef);
	EXPECT_EQ(c.Decide(-1, f, true).skip, Skip::None);
	// Key frames far apart: no key-frames-only wait.
	Video::CatchUp far;
	far.OnKeyPacket(0);
	far.OnKeyPacket(Video::kMaxKeyIntervalMs + 1);
	EXPECT_EQ(far.Decide(5000, f, true).skip, Skip::NonRef);
}

TEST(AvPlayerCatchUp, NeverMoreThanTheRunInARow) {
	Video::CatchUp c;
	const double   f = 1000.0 / 24;
	EXPECT_FALSE(c.Decide(300, f, true).drop); // first frame
	uint32_t drops = 0;
	for (uint32_t i = 0; i < Video::kMaxDropRun; i++) {
		drops += c.Decide(300, f, true).drop ? 1 : 0;
	}
	EXPECT_EQ(drops, Video::kMaxDropRun);
	EXPECT_FALSE(c.Decide(300, f, true).drop); // one shown
	EXPECT_TRUE(c.Decide(300, f, true).drop);  // then dropping again
}

TEST(AvPlayerCatchUp, NothingWhenTheClockStopsOrRateIsUnknown) {
	using Skip = Video::CatchUp::Skip;
	Video::CatchUp c;
	c.Decide(0, 1000.0 / 24, true);
	c.Decide(5000, 1000.0 / 24, true);
	auto s = c.Decide(5000, 1000.0 / 24, false); // paused or stopping
	EXPECT_FALSE(s.drop);
	EXPECT_EQ(s.skip, Skip::None);
	EXPECT_EQ(c.skip, Skip::None);
	s = c.Decide(5000, 0, true); // no frame rate
	EXPECT_FALSE(s.drop);
	EXPECT_EQ(s.skip, Skip::None);
}

TEST(AvPlayerStats, DroppedFramesCountInTheCost) {
	Video::VideoStats s;
	s.frame_ms = 1000.0 / 60;
	s.OnReady(-1, 10.0, true);
	s.OnDropped(30.0);
	EXPECT_EQ(s.decoded, 2u);
	EXPECT_EQ(s.dropped, 1u);
	EXPECT_EQ(s.ready_late, 0u); // a dropped frame is not judged
	EXPECT_NEAR(s.CostPercent(), 100.0 * 40.0 / (2 * s.frame_ms), 0.01);
	char line[640];
	s.Format(line, sizeof(line), "h264", 3840, 2160);
	EXPECT_NE(std::string(line).find("dropped 1,"), std::string::npos) << line;
}

namespace {
struct Probe {
	const char*      name = nullptr; // nullptr: keeps the creator's name
	std::atomic<int> tid {0};
	std::atomic<bool> named {false};
	std::atomic<bool> stop {false};
};
void* ProbeMain(void* arg) {
	auto* p = static_cast<Probe*>(arg);
	if (p->name != nullptr) {
		pthread_setname_np(pthread_self(), p->name);
	}
	p->tid   = static_cast<int>(gettid());
	p->named = true;
	while (!p->stop) {
		usleep(1000);
	}
	return nullptr;
}
} // namespace

TEST(AvPlayerThreads, NewDecoderThreadsGoIdle) {
	const int before = sched_getscheduler(0);
	if ((before & ~SCHED_RESET_ON_FORK) == SCHED_IDLE) {
		GTEST_SKIP() << "the test process runs at idle priority already (started from an idle shell)";
	}
	Probe ffmpeg, renamed, unnamed;
	ffmpeg.name  = "av:h264:df0";
	renamed.name = "kyty-other";
	pthread_t th[3];
	Video::NewDecoderThreads fresh;
	ASSERT_EQ(pthread_create(&th[0], nullptr, ProbeMain, &ffmpeg), 0);
	ASSERT_EQ(pthread_create(&th[1], nullptr, ProbeMain, &renamed), 0);
	ASSERT_EQ(pthread_create(&th[2], nullptr, ProbeMain, &unnamed), 0);
	for (Probe* p: {&ffmpeg, &renamed, &unnamed}) {
		while (!p->named) {
			usleep(1000);
		}
	}
	// Only FFmpeg's name counts; a thread that keeps its creator's name is not taken for one.
	EXPECT_EQ(fresh.MakeIdle(), 1);
	EXPECT_EQ(sched_getscheduler(ffmpeg.tid) & ~SCHED_RESET_ON_FORK, SCHED_IDLE);
	EXPECT_NE(sched_getscheduler(unnamed.tid) & ~SCHED_RESET_ON_FORK, SCHED_IDLE);
	EXPECT_NE(sched_getscheduler(renamed.tid) & ~SCHED_RESET_ON_FORK, SCHED_IDLE);
	EXPECT_EQ(sched_getscheduler(0), before) << "the opening thread keeps its priority";
	rlimit nice {};
	getrlimit(RLIMIT_NICE, &nice);
	const int refused = fresh.NormalAgain();
	if (nice.rlim_cur == RLIM_INFINITY || nice.rlim_cur >= 20) {
		EXPECT_EQ(refused, 0);
		EXPECT_EQ(sched_getscheduler(ffmpeg.tid) & ~SCHED_RESET_ON_FORK, SCHED_OTHER);
	} else {
		// No RLIMIT_NICE for it (a container without CAP_SYS_NICE may refuse it even to root): reported, not hidden.
		EXPECT_EQ(refused == 0, (sched_getscheduler(ffmpeg.tid) & ~SCHED_RESET_ON_FORK) == SCHED_OTHER);
	}
	for (int i = 0; i < 3; i++) {
		(i == 0 ? ffmpeg : i == 1 ? renamed : unnamed).stop = true;
		pthread_join(th[i], nullptr);
	}
	// Threads that were there before are left alone.
	Video::NewDecoderThreads none;
	EXPECT_EQ(none.MakeIdle(), 0);
}

TEST(AvPlayerThreads, NamesFfmpegGivesLater) {
	if ((sched_getscheduler(0) & ~SCHED_RESET_ON_FORK) == SCHED_IDLE) {
		GTEST_SKIP() << "the test process runs at idle priority already";
	}
	// A worker that names itself a little after it starts, as FFmpeg's do, is still found.
	struct Late {
		std::atomic<int>  tid {0};
		std::atomic<bool> stop {false};
	} late;
	pthread_t th;
	Video::NewDecoderThreads fresh;
	ASSERT_EQ(pthread_create(
	              &th, nullptr,
	              [](void* arg) -> void* {
		              auto* l = static_cast<Late*>(arg);
		              l->tid  = static_cast<int>(gettid());
		              usleep(10000);
		              pthread_setname_np(pthread_self(), "av:hevc:df1");
		              while (!l->stop) {
			              usleep(1000);
		              }
		              return nullptr;
	              },
	              &late),
	          0);
	EXPECT_EQ(fresh.MakeIdle(), 1);
	EXPECT_EQ(sched_getscheduler(late.tid) & ~SCHED_RESET_ON_FORK, SCHED_IDLE);
	late.stop = true;
	pthread_join(th, nullptr);
}

TEST(AvPlayerThreads, DefaultsToFourIdleAndDropOn) {
	// Read once per process from the environment; the test runs without the variables set.
	EXPECT_EQ(Video::DecoderThreads(), Video::kDefaultThreads);
	EXPECT_TRUE(Video::ThreadsIdle());
	EXPECT_TRUE(Video::DropLate());
}

int main(int argc, char** argv) {
	::testing::InitGoogleTest(&argc, argv);
	return RUN_ALL_TESTS();
}

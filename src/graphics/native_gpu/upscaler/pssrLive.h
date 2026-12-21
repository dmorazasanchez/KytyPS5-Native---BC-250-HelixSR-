#pragma once

// One transaction per selective mode-5 session. The translator calls Step
// at real mfsr2 boundaries. UI requests can only change the pending choice.
#include "graphics/native_gpu/upscaler/fgQuality.h"

#include <cstdint>

namespace NativeUpscaler::PssrLive {
// The mode-5 route's output is boot-locked to 3840 x 2160 (NativeReady), so FG offers 2160 (full) or 1440 lines.
inline constexpr uint32_t kOutputHeight = 2160;
enum class FgBackend : uint8_t {
	Fsr3 = 0,
	NativeMotion = 1,
	MakoFlow = 2,
	MakoGame = 3,
	MakoDynamic = 4,
	MakoProgram = 5,
	Lsfg = 6,
	Count = 7
};
inline const char* FgBackendName(FgBackend b) {
	constexpr const char* names[] = {"FSR 3 (2x)", "Native-motion (2x)", "MAKO Flow (2x)", "MAKO Game (2x)",
	                                 "MAKO Dynamic", "MAKO Program (2x)", "LSFG (2x)"};
	const auto i = static_cast<unsigned>(b);
	return i < static_cast<unsigned>(FgBackend::Count) ? names[i] : "FSR 3 (2x)";
}
inline const char* FgBackendKey(FgBackend b) {
	constexpr const char* keys[] = {"fsr3", "native", "mako_flow", "mako_game", "mako_dyn", "mako_prog", "lsfg"};
	const auto i = static_cast<unsigned>(b);
	return i < static_cast<unsigned>(FgBackend::Count) ? keys[i] : "fsr3";
}
struct Choice {
	uint32_t height = 1080;
	bool dlss = true, fg = false;
	uint32_t fg_lines = 0; // FSR interpolation height while fg; 0 when off (Normalize)
	FgBackend fg_backend = FgBackend::Fsr3;
	bool operator==(const Choice&) const = default;
};
// FG on without a height means full output; FG off carries no height or non-default backend. Invalid heights are rejected by Request.
constexpr Choice Normalize(Choice c) {
	if (!c.fg) {
		c.fg_lines = 0;
		c.fg_backend = FgBackend::Fsr3;
	} else if (c.fg_lines == 0) {
		c.fg_lines = FgQuality::Full(kOutputHeight);
	}
	return c;
}
enum class Phase { Boot, Idle, DrainFg, DrainHelper, Resize, Start, Verify, Failed };
enum class Action { Frame, Spatial, StopFg, Retire, Resize, Start, StartFg, Commit, Rollback, Failed };
inline const char* ActionName(Action a) {
	constexpr const char* names[] = {"frame", "spatial", "stop_fg", "retire", "resize", "start", "start_fg", "commit", "rollback", "failed"};
	return names[unsigned(a)];
}
struct Input {
	double now;
	uint32_t height; // from the actual packet
	bool title_ready, fg_idle, fg_on, fg_failed;
	bool stopped, healthy, start_failed, quarantine;
	int resize_reply; // 0 pending, 1 engine acknowledged, -1 rejected, -2 unsafe timeout
	bool helper_ready;
	uint64_t last_id, pairs;
	bool fg_mem_blocked = false;
	uint32_t fg_lines_live = 0; // the presenter's FSR displaySize height (0: no generator)
};
// Real BC-250 memory and GTT guards for live frame generation (never inflated by swap).
inline constexpr long kFgStartAvailMiB = 900;
inline constexpr long kFgPauseAvailMiB = 512;
// After the allocation, MemAvailable must stay this far above the pause floor, or FG would start only to pause.
inline constexpr long kFgStartHysteresisMiB = 128;
inline constexpr long kFgStartGttMarginMiB = 1024;
inline constexpr long kFgPauseGttMarginMiB = 768;
inline constexpr double kFgStartMaxPsi = 5.0;
inline constexpr double kFgPauseMaxPsi = 15.0;

inline bool FgStartSafe(long avail_mib, long gtt_mib, long gtt_limit_mib, double stall_avg10, long need_mib) {
	if (avail_mib < kFgStartAvailMiB) return false;
	if (gtt_mib < 0 || gtt_limit_mib <= 0 || need_mib < 0) return false;
	if (avail_mib - need_mib < kFgPauseAvailMiB + kFgStartHysteresisMiB) return false;
	if (gtt_mib > gtt_limit_mib - kFgStartGttMarginMiB - need_mib) return false;
	if (!(stall_avg10 >= 0 && stall_avg10 < kFgStartMaxPsi)) return false;
	return true;
}
inline bool FgKeepSafe(long avail_mib, long gtt_mib, long gtt_limit_mib) {
	if (avail_mib < kFgPauseAvailMiB || gtt_mib < 0 || gtt_limit_mib <= 0) return false;
	if (gtt_mib > gtt_limit_mib - kFgPauseGttMarginMiB) return false;
	return true;
}
struct Transaction {
	Choice committed, target;
	Phase phase = Phase::Boot;
	bool rollback = false, change_helper = false;
	double deadline = 0;
	uint64_t after = 0, pairs_at = 0, previous = 0;
	unsigned verified = 0;
	const char* reason = "";

	bool Pending() const { return phase != Phase::Idle && phase != Phase::Failed && phase != Phase::Boot; }
	bool Request(Choice next) {
		next = Normalize(next);
		if (phase != Phase::Idle || next == committed ||
		    !(next.height == 1080 || next.height == 1296 || next.height == 1440) ||
		    (next.fg && !FgQuality::Valid(kOutputHeight, next.fg_lines))) return false;
		change_helper = next.height != committed.height || next.dlss != committed.dlss;
		target = next;
		reason = "";
		rollback = false;
		phase = Phase::DrainFg;
		deadline = 0;
		return true;
	}
	// The output tracker and the title consumer have both completed this exact ID.
	void Observe(uint64_t id, Choice frame, bool valid) {
		if ((phase != Phase::Boot && phase != Phase::Verify) || id <= after || id <= previous) return;
		if (id != previous + 1) verified = 0;
		previous = id;
		verified = valid && frame == target ? verified + 1 : 0;
	}
	Action Fail(const char* why, bool unsafe = false) {
		reason = why;
		if (unsafe || rollback || phase == Phase::Boot || phase == Phase::Idle) {
			phase = Phase::Failed;
			return Action::Failed;
		}
		target = committed;
		rollback = true;
		phase = Phase::DrainFg;
		deadline = 0;
		return Action::Rollback;
	}
	void Verify(const Input& in) {
		phase = Phase::Verify;
		verified = 0;
		after = in.last_id;
		pairs_at = in.pairs;
		deadline = in.now + 12;
	}
	Action Step(const Input& in) {
		if (phase == Phase::Failed) return Action::Frame;
		if (in.quarantine) return Fail("GPU retirement unconfirmed. Resources retained.", true);
		switch (phase) {
		case Phase::Boot:
		case Phase::Verify:
			if (in.start_failed || !in.healthy) return Fail("Helix helper failed.");
			// A healthy boot with verified temporal frames can recover from a missing FG pair.
			// Drain the launch allocation and prove the same backend and render size again with FG off.
			if (phase == Phase::Boot && target.fg && verified >= 3 && in.helper_ready && in.title_ready &&
			    in.height == target.height && (in.fg_failed || in.fg_mem_blocked || (deadline && in.now > deadline))) {
				target = {target.height, target.dlss, false};
				phase = Phase::DrainFg;
				deadline = 0;
				reason = "Launch frame generation could not be verified and was switched off.";
				return Action::StopFg;
			}
			if (in.fg_mem_blocked && target.fg) return Fail("Insufficient memory or GTT headroom for frame generation.");
			if (in.fg_failed && target.fg) return Fail("Frame generation initialization failed.");
			if (deadline && in.now > deadline) return Fail("Timed out verifying temporal output or presents.");
			if (target.fg && (!in.fg_on || in.fg_lines_live != target.fg_lines)) {
				pairs_at = in.pairs;
				return Action::Frame;
			}
			if (verified < 3 || (target.fg && in.pairs < pairs_at + 3)) return Action::Frame;
			if (!in.title_ready || in.height != target.height || !in.helper_ready) return Action::Frame;
			committed = target;
			phase = Phase::Idle;
			return Action::Commit;
		case Phase::Idle:
			if (!in.healthy || in.start_failed) return Fail("Helix stopped. Spatial output active.");
			if (committed.fg && !in.fg_on && in.fg_failed) {
				committed = target = {committed.height, committed.dlss, false};
				reason = "Frame generation stopped after a resource failure.";
				return Action::Commit;
			}
			return Action::Frame;
		case Phase::DrainFg:
			if (!deadline) deadline = in.now + 10;
			if (in.now > deadline) return Fail("Frame generation did not drain safely.", true);
			if (in.fg_on) return Action::StopFg;
			if (!in.fg_idle) return Action::Frame;
			if (!change_helper) {
				Verify(in);
				return target.fg ? Action::StartFg : Action::Frame;
			}
			phase = Phase::DrainHelper;
			deadline = in.now + 12;
			return Action::Retire;
		case Phase::DrainHelper:
			if (in.now > deadline) return Fail("Old helper still owns GPU work.", true);
			if (!in.stopped) return Action::Spatial;
			if (in.height != target.height) {
				if (!in.title_ready) return Fail("Renderer or pool not ready.");
				phase = Phase::Resize;
				deadline = in.now + 25;
				return Action::Resize;
			}
			break;
		case Phase::Resize:
			if (in.resize_reply == -2 || (in.now > deadline && !in.resize_reply))
				return Fail("Title reset not acknowledged. No second reset issued.", true);
			if (in.resize_reply < 0) return Fail("Title refused the requested resolution.");
			if (!in.resize_reply || in.height != target.height || !in.title_ready)
				return in.now > deadline ? Fail("New title descriptors did not match.") : Action::Spatial;
			break;
		case Phase::Start:
			if (in.start_failed || !in.healthy) return Fail("Selected helper failed to start.");
			if (in.now > deadline) return Fail("No new-size temporal output.");
			if (!in.helper_ready || in.height != target.height) return Action::Frame;
			Verify(in);
			return target.fg ? Action::StartFg : Action::Frame;
		case Phase::Failed: break;
		}
		phase = Phase::Start;
		deadline = in.now + 35;
		return Action::Start;
	}
};
struct View {
	Choice choice;
	bool enabled, ready;
	const char* message;
};
View Status();
bool Request(Choice next);
void Presented(uint64_t id, bool generated);
} // namespace NativeUpscaler::PssrLive

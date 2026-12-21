#include "graphics/native_gpu/upscaler/pssrLive.h"
#include "loader/gtaPssr.h"
#include <cstdio>
#include <cstdlib>

using namespace NativeUpscaler::PssrLive;
namespace {
int checks = 0;
void Check(bool ok, const char* message) {
	++checks;
	if (!ok) {
		std::fprintf(stderr, "FAILED %s\n", message);
		std::exit(1);
	}
}
void Prove(Transaction& t, Input& i, Choice c) {
	for (int k = 0; k < 3; ++k) t.Observe(++i.last_id, c, true);
}
}

int main() {
	using namespace Loader::GtaPssr;
	auto load = ScaleLoad();
	uint64_t address = 0;
	std::memcpy(&address, load.data() + 2, 8);
	Check(address == uintptr_t(&scale_bits) && kSize + load.size() + load.back() == 0x62e6c07, "mode 5 load and original arithmetic");
	Renderer r {0, 0x30, 5, 2560, 1440, 3840, 2160, 3840, 2160, 0x2d80};
	Check(!r.Ready() && r.Ready(true), "quality only in live session");
	r.pages++;
	Check(!r.Ready(true), "no larger pool");
	Check(!SupportedSize(2944, 1656) && !SupportedSize(1920, 1296), "unsupported title dimensions");
	Transaction t;
	// FG is chosen with its output-relative height; {1080, true, true} alone means full output (Normalize).
	const Choice boot {}, fg {1080, true, true, kOutputHeight}, fsr {1080, false, false}, balanced {1296, true, false};
	Input i {1, 1080, true, true, false, false, false, true, false, false, 0, true, 0, 0};
	Check(!t.Request(fg), "no request before boot proof");
	Prove(t, i, boot);
	Check(t.Step(i) == Action::Commit && !t.Request({1656, true, false}), "boot and reject high preset");
	Check(t.Request({1080, true, true}) && t.target == fg && !t.Request(fsr) && t.Step(i) == Action::StartFg, "serialize FG");
	i.fg_on = true;
	i.fg_idle = false;
	i.fg_lines_live = kOutputHeight;
	Prove(t, i, fg);
	Check(t.Step(i) == Action::Frame && t.committed == boot, "no commit until matched presents");
	i.pairs = 3;
	Check(t.Step(i) == Action::Commit && t.committed == fg, "confirmed FG");
	Check(t.Request(boot) && t.Step(i) == Action::StopFg, "stop FG");
	i.fg_on = false;
	Check(t.Step(i) == Action::Frame && t.phase == Phase::DrainFg, "hold until GPU idle");
	i.fg_idle = true;
	i.fg_lines_live = 0;
	t.Step(i);
	Prove(t, i, boot);
	Check(t.Step(i) == Action::Commit && t.Request(fsr), "off then request FSR");
	Check(t.Step(i) == Action::Retire && t.Step(i) == Action::Spatial, "no overlapping helpers");
	i.stopped = true;
	Check(t.Step(i) == Action::Start, "start only after teardown");
	i.start_failed = true;
	Check(t.Step(i) == Action::Rollback && t.target == boot, "start failure rolls back");
	Check(t.Step(i) == Action::Retire && t.Step(i) == Action::Start, "rollback through drain");
	i.start_failed = i.stopped = false;
	t.Step(i);
	Prove(t, i, boot);
	Check(t.Step(i) == Action::Commit && t.rollback && t.committed == boot, "reconfirm old network");
	Check(t.Request(balanced) && t.Step(i) == Action::Retire, "begin title resize");
	i.stopped = true;
	Check(t.Step(i) == Action::Resize, "title reset");
	i.resize_reply = 1;
	Check(t.Step(i) == Action::Spatial, "engine ack alone insufficient");
	i.height = balanced.height;
	Check(t.Step(i) == Action::Start, "new packet");
	i.stopped = false;
	t.Step(i);
	Prove(t, i, boot);
	Check(t.Step(i) == Action::Frame && t.committed == boot, "reject old output");
	t.Observe(++i.last_id, balanced, false);
	t.Observe(i.last_id, balanced, true);
	Check(!t.verified, "duplicate cannot repair failed proof");
	Prove(t, i, balanced);
	Check(t.Step(i) == Action::Commit, "commit only verified dimensions");
	// BC-250 FG memory/GTT start and keep guards.
	Check(FgStartSafe(1600, 11400, 14336, 0.2, 284), "BC-250 healthy headroom allows FG start");
	Check(!FgStartSafe(899, 11400, 14336, 0.2, 284), "low MemAvailable blocks FG start");
	Check(!FgStartSafe(1600, 13050, 14336, 0.2, 284), "high GTT near ceiling blocks FG start");
	Check(!FgStartSafe(1600, 11400, 14336, 5.5, 284), "high PSI blocks FG start");
	Check(!FgStartSafe(-1, 11400, 14336, 0.0, 284) && !FgStartSafe(1600, -1, 14336, 0.0, 284), "missing telemetry blocks FG start");
	Check(FgKeepSafe(600, 13400, 14336), "steady FG safe inside hysteresis band");
	Check(!FgKeepSafe(500, 13400, 14336), "low MemAvailable pauses steady FG");
	Check(!FgKeepSafe(1200, 13600, 14336), "GTT above keep ceiling pauses steady FG");
	// 1296 -> 1440 reset takes >10s on BC-250; verify extended 25s resize deadline holds without timing out.
	const Choice quality {1440, true, false};
	Check(t.Request(quality) && t.Step(i) == Action::Retire, "begin 1440 resize");
	i.stopped = true;
	Check(t.Step(i) == Action::Resize, "enter resize");
	i.now += 15.0;
	i.resize_reply = 0;
	Check(t.Step(i) == Action::Spatial && t.phase == Phase::Resize, "15s reset still within 25s deadline");
	i.resize_reply = 1;
	i.height = quality.height;
	Check(t.Step(i) == Action::Start, "1440 resize completes after 15s");
	i.stopped = false;
	t.Step(i);
	Prove(t, i, quality);
	Check(t.Step(i) == Action::Commit && t.committed == quality, "commit 1440");
	// Memory guard refusal during StartFg triggers immediate rollback instead of waiting for deadline.
	const Choice quality_fg {1440, true, true};
	Check(t.Request(quality_fg) && t.Step(i) == Action::StartFg, "request FG on 1440");
	i.fg_mem_blocked = true;
	Check(t.Step(i) == Action::Rollback && t.target == quality, "memory-blocked FG rolls back immediately");
	i.fg_mem_blocked = false;
	t.Step(i);
	Prove(t, i, quality);
	Check(t.Step(i) == Action::Commit && t.rollback && t.committed == quality, "restored after FG memory refusal");
	// Output-relative FG quality: full output by default, 1440 selectable, committed only at exactly that height.
	Check(Normalize({1080, true, true, 0}).fg_lines == 2160 && Normalize({1080, true, false, 1440}).fg_lines == 0,
	      "FG on means full output unless a height is chosen; off carries none");
	Check(!t.Request({1440, true, true, 720}) && !t.Request({1440, true, true, 1080}) && !t.Request({1440, true, true, 1296}),
	      "no 720p or other heights for the 4K output");
	const Choice q_full {1440, true, true, 2160}, q_1440 {1440, true, true, 1440};
	Check(t.Request({1440, true, true, 0}) && t.target == q_full && t.Step(i) == Action::StartFg, "FG on defaults to full output");
	i.fg_on = true;
	i.fg_idle = false;
	i.fg_lines_live = 1440; // an interpolator at another height must never prove this choice
	i.pairs += 10;
	Prove(t, i, q_full);
	Check(t.Step(i) == Action::Frame && t.committed == quality, "no silent downgrade: pairs from 1440 do not commit 2160");
	i.fg_lines_live = 2160;
	Check(t.Step(i) == Action::Frame, "old pairs do not prove a new generator");
	i.pairs += 3;
	Check(t.Step(i) == Action::Commit && t.committed == q_full, "commit full output");
	// 2160 -> 1440 while FG runs: drain, then restart at 1440 with the same helper and title size.
	Check(t.Request(q_1440) && t.Step(i) == Action::StopFg, "a quality change drains FG first");
	i.fg_on = false;
	Check(t.Step(i) == Action::Frame && t.phase == Phase::DrainFg, "wait until its buffers are released");
	i.fg_idle = true;
	i.fg_lines_live = 0;
	Check(t.Step(i) == Action::StartFg && t.phase == Phase::Verify, "restart at 1440 without retiring the helper");
	i.fg_on = true;
	i.fg_idle = false;
	i.fg_lines_live = 1440;
	i.pairs += 3;
	Prove(t, i, q_1440);
	Check(t.Step(i) == Action::Commit && t.committed == q_1440 && !t.rollback, "commit 1440");
	// 1440 -> 2160 refused by the memory guard after the drain: restore 1440, never another height.
	Check(t.Request(q_full) && t.Step(i) == Action::StopFg, "an upgrade drains too");
	i.fg_on = false;
	i.fg_idle = true;
	i.fg_lines_live = 0;
	Check(t.Step(i) == Action::StartFg, "try full output");
	i.fg_mem_blocked = true;
	Check(t.Step(i) == Action::Rollback && t.target == q_1440, "a memory refusal restores the committed height");
	i.fg_mem_blocked = false;
	Check(t.Step(i) == Action::StartFg && t.target == q_1440, "restart 1440");
	i.fg_on = true;
	i.fg_idle = false;
	i.fg_lines_live = 1440;
	i.pairs += 3;
	Prove(t, i, q_1440);
	Check(t.Step(i) == Action::Commit && t.rollback && t.committed == q_1440, "1440 restored and reported");
	Transaction launch;
	launch.target = q_1440;
	launch.deadline = i.now - 1;
	auto startup = i;
	Prove(launch, startup, q_1440);
	Check(launch.Step(startup) == Action::StopFg && launch.target == quality, "boot pair timeout drains to Off");
	startup.fg_on = false;
	startup.fg_idle = true;
	Check(launch.Step(startup) == Action::Frame && !launch.verified, "new proof required after boot timeout");
	Prove(launch, startup, quality);
	Check(launch.Step(startup) == Action::Commit && !launch.committed.fg, "verified boot remains usable with FG off");
	// The FG height does not follow the render size or the upscaler.
	Transaction u = t;
	Check(u.Request({1440, false, true, 1440}) && u.target.fg_lines == 1440 && u.change_helper, "DLSS -> FSR 4 keeps the FG height");
	auto j = i;
	Check(u.Step(j) == Action::StopFg, "backend change drains FG before helper");
	j.fg_on = false;
	j.fg_idle = true;
	j.fg_lines_live = 0;
	Check(u.Step(j) == Action::Retire, "retire previous backend");
	{
		auto stalled = u;
		auto delayed = j;
		delayed.stopped = false;
		delayed.now += 10.1;
		Check(stalled.Step(delayed) == Action::Spatial, "no restart after ten seconds without proof");
		delayed.now += 2;
		Check(stalled.Step(delayed) == Action::Failed && !stalled.Request(q_full), "timeout fails closed");
	}
	j.stopped = true;
	Check(u.Step(j) == Action::Start, "new backend starts after retirement");
	j.stopped = false;
	Check(u.Step(j) == Action::StartFg && u.target.fg_lines == 1440, "restart same quality");
	j.fg_on = true;
	j.fg_idle = false;
	j.fg_lines_live = 1440;
	j.pairs += 3;
	Prove(u, j, q_1440);
	Check(u.Step(j) == Action::Frame && u.committed.dlss, "old backend cannot prove new choice");
	Prove(u, j, u.target);
	Check(u.Step(j) == Action::Commit && !u.committed.dlss && u.committed.fg_lines == 1440, "commit FSR 4 and FG");
	j.fg_on = false;
	j.fg_failed = true;
	Check(u.Step(j) == Action::Commit && !u.committed.fg && u.committed.fg_lines == 0, "lost presenter clears confirmed FG");
	Check(t.Request({1296, true, true, 1440}) && t.target.fg_lines == 1440 && t.change_helper, "a render change keeps the FG height");
	t.Request(boot);
	t.Step(i);
	i.quarantine = true;
	Check(t.Step(i) == Action::Failed && !t.Request(fg), "lost GPU retirement never triggers eviction");
	// Live FG backend switching: MakoFlow 1440p -> Fsr3 1440p -> Lsfg 1440p -> Off, draining in between.
	{
		Transaction sw;
		const Choice mako_1440 {1080, true, true, 1440, FgBackend::MakoFlow};
		const Choice fsr3_1440 {1080, true, true, 1440, FgBackend::Fsr3};
		const Choice lsfg_1440 {1080, true, true, 1440, FgBackend::Lsfg};
		const Choice off_1080 {1080, true, false};
		Input s {1, 1080, true, true, false, false, false, true, false, false, 0, true, 0, 0};
		Prove(sw, s, boot);
		Check(sw.Step(s) == Action::Commit, "sw boot commit");
		Check(sw.Request(mako_1440) && sw.Step(s) == Action::StartFg && sw.target.fg_backend == FgBackend::MakoFlow,
		      "start MakoFlow 1440p");
		s.fg_on = true; s.fg_idle = false; s.fg_lines_live = 1440; s.pairs += 3;
		Prove(sw, s, mako_1440);
		Check(sw.Step(s) == Action::Commit && sw.committed == mako_1440, "commit MakoFlow 1440p");
		// Switch MakoFlow -> Fsr3 at same 1440p: must stop & drain first, not skip DrainFg.
		Check(sw.Request(fsr3_1440) && !sw.change_helper && sw.Step(s) == Action::StopFg, "MakoFlow -> Fsr3 stops FG");
		s.fg_on = false;
		Check(sw.Step(s) == Action::Frame && sw.phase == Phase::DrainFg, "waits for fg_idle before starting Fsr3");
		s.fg_idle = true; s.fg_lines_live = 0;
		Check(sw.Step(s) == Action::StartFg && sw.target.fg_backend == FgBackend::Fsr3, "starts Fsr3 after drain");
		s.fg_on = true; s.fg_idle = false; s.fg_lines_live = 1440; s.pairs += 3;
		Prove(sw, s, mako_1440);
		Check(sw.Step(s) == Action::Frame && sw.committed == mako_1440, "old backend proof rejected");
		Prove(sw, s, fsr3_1440);
		Check(sw.Step(s) == Action::Commit && sw.committed == fsr3_1440, "commit Fsr3 1440p");
		// Switch Fsr3 -> Lsfg, simulate fg_failed -> rolls back to Fsr3.
		Check(sw.Request(lsfg_1440) && sw.Step(s) == Action::StopFg, "Fsr3 -> Lsfg stops FG");
		s.fg_on = false; s.fg_idle = true; s.fg_lines_live = 0;
		Check(sw.Step(s) == Action::StartFg && sw.target.fg_backend == FgBackend::Lsfg, "starts Lsfg");
		s.fg_failed = true;
		Check(sw.Step(s) == Action::Rollback && sw.target == fsr3_1440, "Lsfg failure rolls back to Fsr3");
		s.fg_failed = false;
		Check(sw.Step(s) == Action::StartFg && sw.target.fg_backend == FgBackend::Fsr3, "restarts Fsr3 on rollback");
		s.fg_on = true; s.fg_idle = false; s.fg_lines_live = 1440; s.pairs += 3;
		Prove(sw, s, fsr3_1440);
		Check(sw.Step(s) == Action::Commit && sw.rollback && sw.committed == fsr3_1440, "restored Fsr3 after rollback");
		// Turn off.
		Check(sw.Request(off_1080) && sw.Step(s) == Action::StopFg, "Fsr3 -> Off stops FG");
		s.fg_on = false; s.fg_idle = true; s.fg_lines_live = 0;
		sw.Step(s);
		Prove(sw, s, off_1080);
		Check(sw.Step(s) == Action::Commit && sw.committed == off_1080, "commit Off");
	}
	std::printf("NativePssrLiveTests: %d checks passed\n", checks);
}

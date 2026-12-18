#include "common/debugCounters.h"
#include "common/hostStats.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/presentation/performanceOverlay.h"
#include "graphics/presentation/vrr.h"
#include "kernel/memory.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

// Minimal standalone stubs for symbols referenced only by DrawPerformanceOverlay().
namespace Libs::Graphics {
uint32_t GraphicContext::GetHeapUsage(std::span<HeapUsage, VK_MAX_MEMORY_HEAPS>) const { return 0; }
} // namespace Libs::Graphics
namespace Libs::LibKernel::Memory {
DebugStats GetDebugStats() { return {}; }
} // namespace Libs::LibKernel::Memory
namespace Libs::VideoOut::Vrr {
bool Active() { return false; }
} // namespace Libs::VideoOut::Vrr

namespace {

void Require(bool cond, const char* msg) {
	if (!cond) {
		std::fprintf(stderr, "PerformanceOverlayTests FAILED: %s\n", msg);
		std::abort();
	}
}

} // namespace

int main() {
	using namespace Libs::Graphics;

	// 1. Deterministic p50 / p95 / p99 frametime percentile calculation
	std::vector<float> samples;
	for (int i = 1; i <= 100; ++i) {
		samples.push_back(static_cast<float>(i));
	}
	const auto pct = ComputeFramePercentiles(samples.data(), samples.size());
	Require(std::abs(pct.p50_ms - 50.5) <= 1.0, "p50 near 50 ms");
	Require(std::abs(pct.p95_ms - 95.0) <= 1.0, "p95 near 95 ms");
	Require(std::abs(pct.p99_ms - 99.0) <= 1.0, "p99 near 99 ms");
	Require(std::abs(pct.max_ms - 100.0) <= 0.1, "max == 100 ms");

	// Empty input safety
	const auto empty = ComputeFramePercentiles(nullptr, 0);
	Require(empty.p50_ms == 0.0 && empty.p99_ms == 0.0, "empty samples return zero");

	// 2. Measured Helix & FrameGen GPU timings (truthful nullopt before recording)
	const auto before = PerformanceOverlayMeasuredGpuTimings();
	Require(!before.helix_hlx_ms.has_value() && !before.fg_total_ms.has_value(),
	        "no invented Helix/FG GPU timings before measurements arrive");

	PerformanceOverlayRecordHelixGpuMs(2.45f, 3.10f);
	PerformanceOverlayRecordFrameGenGpuMs(4.20f, 1.15f, 2.35f);
	const auto after = PerformanceOverlayMeasuredGpuTimings();
	Require(after.helix_hlx_ms && std::abs(*after.helix_hlx_ms - 2.45) < 0.01, "Helix GPU ms stored");
	Require(after.helix_total_ms && std::abs(*after.helix_total_ms - 3.10) < 0.01, "Helix total ms stored");
	Require(after.fg_total_ms && std::abs(*after.fg_total_ms - 4.20) < 0.01, "FG total ms stored");
	Require(after.fg_oflow_ms && std::abs(*after.fg_oflow_ms - 1.15) < 0.01, "FG oflow ms stored");
	Require(after.fg_interp_ms && std::abs(*after.fg_interp_ms - 2.35) < 0.01, "FG interp ms stored");

	// 3. Hot-path overhead comparison: Overlay OFF vs Overlay ON
	constexpr int kIters = 100'000;
	SetPerformanceOverlayTelemetryEnabled(false);
	SetPerformanceOverlayMode(0);
	Require(!PerformanceOverlayEnabled(), "overlay starts disabled");

	const auto t0 = std::chrono::steady_clock::now();
	for (int i = 0; i < kIters; ++i) {
		PerformanceOverlayRecordFlip(3840, 2160);
		PerformanceOverlayRecordDisplayPresent(false);
		PerformanceOverlayRecordDisplayPresent(true);
	}
	const auto t1 = std::chrono::steady_clock::now();

	SetPerformanceOverlayMode(3); // Detailed mode ON
	Require(PerformanceOverlayEnabled(), "overlay enabled in mode 3");
	const auto t2 = std::chrono::steady_clock::now();
	for (int i = 0; i < kIters; ++i) {
		PerformanceOverlayRecordFlip(3840, 2160);
		PerformanceOverlayRecordDisplayPresent(false);
		PerformanceOverlayRecordDisplayPresent(true);
	}
	const auto t3 = std::chrono::steady_clock::now();
	SetPerformanceOverlayMode(0);

	const double off_ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / kIters;
	const double on_ns  = std::chrono::duration<double, std::nano>(t3 - t2).count() / kIters;
	std::printf("PerformanceOverlay overhead (1 flip + 2 presents): OFF=%.1f ns/frame, ON=%.1f ns/frame\n",
	            off_ns, on_ns);
	Require(off_ns < 50.0, "overlay OFF hot-path stays near-zero overhead (<50 ns/frame)");

	// 4. Truthful BC-250 HostStats & read-only Governor gate (NEVER mutates real clocks!)
	Common::HostStatsSampler sampler;
	const auto               hs = sampler.Sample();
	Require(hs.logical_cores > 0, "logical cores detected");
	if (hs.gpu_clock_mhz) {
		Require(*hs.gpu_clock_mhz >= 100.0 && *hs.gpu_clock_mhz <= 3000.0,
		        "reported GPU clock is within physically plausible range");
	}
	if (hs.gpu_power_w) {
		Require(*hs.gpu_power_w >= 0.0 && *hs.gpu_power_w <= 300.0,
		        "reported GPU power is within physically plausible range");
	}
	unsetenv("KYTYPS5_GOVERNOR_CONTROL");
	std::string msg;
	Require(!Common::SetBc250GovernorPerfMode(true, &msg), "governor write refused when unlocked env unset");
	Require(!Common::RestoreBc250GovernorInitial(&msg), "governor restore refused when unlocked env unset");
	const auto gv = Common::QueryBc250GovernorState();
	Require(!gv.can_control, "governor reports read-only by default");

	std::printf("PerformanceOverlayTests: all cases passed (cpu_mhz=%s, gpu_clk=%s, apu_c=%s, gpu_w=%s, gov=%s)\n",
	            hs.cpu_clock_avg_mhz ? std::to_string(static_cast<int>(*hs.cpu_clock_avg_mhz)).c_str() : "N/A",
	            hs.gpu_clock_mhz ? std::to_string(static_cast<int>(*hs.gpu_clock_mhz)).c_str()
	                             : (hs.gpu_clock_unreliable ? "N/A(SMU)" : "N/A"),
	            hs.cpu_temp_c ? std::to_string(static_cast<int>(*hs.cpu_temp_c)).c_str() : "N/A",
	            hs.gpu_power_w ? std::to_string(static_cast<int>(*hs.gpu_power_w)).c_str() : "N/A",
	            gv.source.c_str());
	return 0;
}

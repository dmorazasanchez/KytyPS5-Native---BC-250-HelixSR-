#include "graphics/presentation/performanceOverlay.h"

#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/hostStats.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/presentation/vrr.h"
#include "imgui.h"
#include "kernel/memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <thread>

namespace Libs::Graphics {

namespace {

using Clock   = std::chrono::steady_clock;
using Counter = Common::DebugCounters::Counter;
using Peak    = Common::DebugCounters::Peak;

constexpr auto   REFRESH_INTERVAL  = std::chrono::seconds(1);
constexpr size_t FRAME_HISTORY     = 120;
constexpr float  FRAME_GRAPH_MS    = 50.0f;
constexpr float  FRAME_TIME_GOOD   = 17.5f;
constexpr float  FRAME_TIME_MEDIUM = 34.0f;
constexpr size_t COUNTER_COUNT     = static_cast<size_t>(Counter::Count);
constexpr auto   HITCH_WINDOW      = std::chrono::seconds(10);
// At least 50 ms per hitch means at most 200 can finish in a ten-second window.
constexpr size_t HITCH_HISTORY     = 256;

using CounterTotals = std::array<uint64_t, COUNTER_COUNT>;

CounterTotals ReadCounters() {
	CounterTotals totals {};
	for (size_t i = 0; i < totals.size(); i++) {
		totals[i] = Common::DebugCounters::Get(static_cast<Counter>(i));
	}
	return totals;
}

struct Hitch {
	Clock::time_point time {};
	float             ms = 0.0f;
	CounterTotals     deltas {};
};

// Tables as wide as their columns; the default fills the window, which an auto-resizing
// window then never shrinks.
constexpr ImGuiTableFlags TABLE_FLAGS =
    ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoHostExtendX;

constexpr ImU32 GOOD    = IM_COL32(96, 220, 120, 255);
constexpr ImU32 MEDIUM  = IM_COL32(230, 195, 60, 255);
constexpr ImU32 BAD     = IM_COL32(235, 80, 70, 255);
constexpr ImU32 NEUTRAL = IM_COL32(160, 160, 160, 255);

struct FrameWindow {
	std::array<float, FRAME_HISTORY> intervals_ms {};
	size_t                           next         = 0;
	size_t                           count        = 0;
	uint32_t                         flips        = 0;
	float                            max_ms       = 0.0f;
	uint32_t                         guest_width  = 0;
	uint32_t                         guest_height = 0;
	Clock::time_point                last_flip    = {};
	Clock::time_point                window_start = {};
	CounterTotals                    flip_totals {};
	float                            average_ms = 0.0f;
	std::array<Hitch, HITCH_HISTORY> hitches {};
	size_t                           next_hitch = 0;

	void Record(Clock::time_point now, const CounterTotals& totals) {
		if (window_start == Clock::time_point {}) {
			window_start = now;
		}
		if (last_flip != Clock::time_point {}) {
			const float ms     = std::chrono::duration<float, std::milli>(now - last_flip).count();
			intervals_ms[next] = ms;
			next               = (next + 1) % FRAME_HISTORY;
			count              = std::min(count + 1, FRAME_HISTORY);
			max_ms             = std::max(max_ms, ms);
			if (average_ms > 0.0f && ms > 50.0f && ms >= 2.0f * average_ms) {
				auto& hitch = hitches[next_hitch];
				hitch.time  = now;
				hitch.ms    = ms;
				// Timers publish on completion; concurrent/nested work can overlap frames.
				for (size_t i = 0; i < totals.size(); i++) {
					hitch.deltas[i] = totals[i] - flip_totals[i];
				}
				next_hitch = (next_hitch + 1) % HITCH_HISTORY;
			}
			average_ms = average_ms > 0.0f ? average_ms * 0.95f + ms * 0.05f : ms;
		}
		flip_totals = totals;
		last_flip   = now;
		flips++;
	}

	size_t RecentHitches(Clock::time_point now) const {
		return std::count_if(hitches.begin(), hitches.end(), [now](const Hitch& hitch) {
			return hitch.ms > 0.0f && hitch.time <= now && now - hitch.time < HITCH_WINDOW;
		});
	}
};

struct DisplayWindow {
	std::array<float, FRAME_HISTORY> intervals_ms {};
	size_t                           next         = 0;
	size_t                           count        = 0;
	uint32_t                         presents     = 0;
	uint32_t                         generated    = 0;
	Clock::time_point                last_present = {};
	Clock::time_point                window_start = {};

	void Record(Clock::time_point now, bool is_generated) {
		if (window_start == Clock::time_point {}) {
			window_start = now;
		}
		if (last_present != Clock::time_point {}) {
			const float ms     = std::chrono::duration<float, std::milli>(now - last_present).count();
			intervals_ms[next] = ms;
			next               = (next + 1) % FRAME_HISTORY;
			count              = std::min(count + 1, FRAME_HISTORY);
		}
		last_present = now;
		presents++;
		if (is_generated) {
			generated++;
		}
	}
};

// Shown values, recomputed once per refresh interval.
struct Snapshot {
	double                              fps          = 0.0; // Rendered (guest) FPS
	double                              frame_ms     = 0.0;
	double                              max_frame_ms = 0.0;
	double                              p50_ms       = 0.0;
	double                              p95_ms       = 0.0;
	double                              p99_ms       = 0.0;
	double                              low_fps      = 0.0; // From the 99th percentile.
	double                              displayed_fps      = 0.0; // Swapchain presented FPS (real + FG)
	double                              displayed_frame_ms = 0.0;
	double                              displayed_p95_ms   = 0.0;
	double                              displayed_p99_ms   = 0.0;
	uint32_t                            displayed_count    = 0;
	uint32_t                            generated_count    = 0;
	double                              fg_share_pct       = 0.0;
	MeasuredGpuTimings                  gpu_timings;
	double                              stalled_s    = 0.0;
	uint32_t                            guest_width  = 0;
	uint32_t                            guest_height = 0;
	std::array<double, COUNTER_COUNT>   rates {};
	std::array<uint64_t, COUNTER_COUNT> totals {};
	CounterTotals                       deltas {};
	uint32_t                            frame_count = 0;
	size_t                              recent_hitches = 0;
	Hitch                               last_hitch;
	std::string                         hitch_activity;
	uint64_t                            shader_compile_peak_ns  = 0;
	uint64_t                            pipeline_create_peak_ns = 0;
	Common::HostStats                   host;
	std::optional<uint64_t>             device_memory;
	uint64_t                            device_budget = 0;
	std::array<GraphicContext::HeapUsage, VK_MAX_MEMORY_HEAPS> heaps {};
	uint32_t                                                   heap_count = 0;
	std::array<float, FRAME_HISTORY>                           history {};
	size_t                                                     history_count = 0;
	Clock::time_point                                          sample_time {};
	LibKernel::Memory::DebugStats                              guest_memory;
};

std::mutex            g_frame_mutex;
FrameWindow           g_frames;
DisplayWindow         g_display;
std::atomic<uint64_t> g_generation {0};
std::atomic<bool>     g_details {false};
// What the panel shows: 0 FPS and graph only, 1 compact, 2 detailed, 3 the machine (cores, temperatures, GPU).
std::atomic<int>      g_view {1};
std::atomic<uint64_t> g_revision {0};
std::atomic<bool>     g_telemetry_enabled {[] {
	const char* v = std::getenv("KYTY_TELEMETRY_LOG");
	return v != nullptr && v[0] != '\0';
}()};
std::atomic<uint32_t> g_helix_hlx_us {0};
std::atomic<uint32_t> g_helix_total_us {0};
std::atomic<int64_t>  g_helix_ts_ns {0};
std::atomic<uint32_t> g_fg_total_us {0};
std::atomic<uint32_t> g_fg_oflow_us {0};
std::atomic<uint32_t> g_fg_interp_us {0};
std::atomic<int64_t>  g_fg_ts_ns {0};
std::mutex            g_telemetry_mutex;
std::ofstream         g_telemetry_file;
Clock::time_point     g_telemetry_t0 {};

[[gnu::format(printf, 1, 2)]] std::string Fmt(const char* format, ...);
double                                    Rate(const Snapshot& shown, Counter counter);

int64_t SteadyNowNs() noexcept {
	return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
}

void WriteTelemetryRow(const Snapshot& s) {
	if (!g_telemetry_enabled.load(std::memory_order_relaxed)) {
		return;
	}
	std::scoped_lock lock(g_telemetry_mutex);
	if (!g_telemetry_file.is_open()) {
		const char* env_path = std::getenv("KYTY_TELEMETRY_LOG");
		std::filesystem::path out_path;
		if (env_path != nullptr && env_path[0] != '\0') {
			out_path = env_path;
		} else {
			const char* state_root = std::getenv("KYTYPS5_STATE_ROOT");
			const char* home       = std::getenv("HOME");
			std::filesystem::path base = state_root && state_root[0]
			                                 ? std::filesystem::path(state_root) / "logs"
			                                 : (home && home[0]
			                                        ? std::filesystem::path(home) / ".local/state/KytyPS5-Beta/logs"
			                                        : std::filesystem::path("/tmp"));
			std::error_code ec;
			std::filesystem::create_directories(base, ec);
			out_path = base / ("telemetry-session-" + std::to_string(SteadyNowNs() / 1000000000LL) + ".csv");
		}
		std::error_code ec;
		if (out_path.has_parent_path()) std::filesystem::create_directories(out_path.parent_path(), ec);
		g_telemetry_file.open(out_path, std::ios::out | std::ios::trunc);
		if (!g_telemetry_file.is_open()) return;
		g_telemetry_t0 = Clock::now();
		g_telemetry_file << "t_s,rendered_fps,displayed_fps,fg_pct,p50_ms,p95_ms,p99_ms,worst_ms,"
		                    "cpu_mhz,gpu_mhz,apu_c,gpu_w,vram_mib,gtt_mib,ram_used_mib,mem_stall_pct,"
		                    "gpu_wait_ms_s,va_wait_ms_s,archive_io_ms_s,hlx_gpu_ms,fg_gpu_ms\n";
	}
	const double t_s = std::chrono::duration<double>(Clock::now() - g_telemetry_t0).count();
	const auto   opt = [](std::optional<double> v) -> std::string {
		return v ? Fmt("%.2f", *v) : std::string();
	};
	const auto mib = [](std::optional<uint64_t> b) -> std::string {
		return b ? Fmt("%.1f", static_cast<double>(*b) / (1024.0 * 1024.0)) : std::string();
	};
	g_telemetry_file << Fmt("%.2f,%.2f,%.2f,%.1f,%.2f,%.2f,%.2f,%.2f,",
	                        t_s, s.fps, s.displayed_fps, s.fg_share_pct,
	                        s.p50_ms, s.p95_ms, s.p99_ms, s.max_frame_ms)
	                 << opt(s.host.cpu_clock_avg_mhz) << ","
	                 << opt(s.host.gpu_clock_mhz) << ","
	                 << opt(s.host.cpu_temp_c) << ","
	                 << opt(s.host.gpu_power_w) << ","
	                 << mib(s.host.vram_used) << ","
	                 << mib(s.host.gtt_used) << ","
	                 << mib(s.host.system_memory_used) << ","
	                 << opt(s.host.memory_stall_percent) << ","
	                 << Fmt("%.2f,%.2f,%.2f,",
	                        Rate(s, Counter::GpuWaitNs) / 1e6,
	                        Rate(s, Counter::VaWaitNs) / 1e6,
	                        Rate(s, Counter::ArchiveIoNs) / 1e6)
	                 << opt(s.gpu_timings.helix_hlx_ms) << ","
	                 << opt(s.gpu_timings.fg_total_ms) << "\n";
	g_telemetry_file.flush();
}

std::mutex                  g_host_mutex;
Common::HostStats           g_host_stats;
uint64_t                    g_host_generation = 0;
std::condition_variable_any g_sampler_wait;
std::jthread                g_sampler;

// The sampler reads the GPU's busy counters (the GRBM status register) only while a view that shows them is up.
bool GpuLoadWanted() {
	return g_view.load(std::memory_order_acquire) == 3;
}

void SetView(int view) {
	{
		std::scoped_lock lock(g_host_mutex);
		g_view.store(view, std::memory_order_release);
		g_details.store(view == 2, std::memory_order_release);
	}
	g_sampler_wait.notify_all();
}

void SetOverlayEnabled(bool enabled) {
	{
		std::scoped_lock lock(g_host_mutex);
		if (enabled) {
			std::scoped_lock frame_lock(g_frame_mutex);
			g_frames  = {};
			g_display = {};
			g_generation.fetch_add(1, std::memory_order_release);
		}
		Common::DebugCounters::SetEnabled(enabled);
	}
	g_sampler_wait.notify_all();
}

bool GuestStalled(Clock::time_point now) {
	std::scoped_lock lock(g_frame_mutex);
	return now - g_frames.last_flip >= REFRESH_INTERVAL;
}

// Host statistics can block for milliseconds (IOKit, thread enumeration), so sample them off
// the present path. While the guest stops flipping (loading screens), ask for one repaint per
// interval.
void SamplerThread(const std::stop_token& stop) {
	std::optional<Common::HostStatsSampler> sampler;
	uint64_t                                sampled_generation = 0;
	std::unique_lock                        lock(g_host_mutex);
	while (!stop.stop_requested()) {
		if (!Common::DebugCounters::Enabled()) {
			if (sampler) {
				lock.unlock();
				sampler->SetGpuLoadWanted(false);
				lock.lock();
			}
			g_sampler_wait.wait(lock, stop, [] { return Common::DebugCounters::Enabled(); });
		}
		if (stop.stop_requested()) {
			break;
		}
		const auto generation      = g_generation.load(std::memory_order_acquire);
		const bool gpu_load_wanted = GpuLoadWanted();
		lock.unlock();
		if (!sampler || generation != sampled_generation) {
			sampler.emplace();
			sampled_generation = generation;
		}
		sampler->SetGpuLoadWanted(gpu_load_wanted);
		auto stats = sampler->Sample();
		lock.lock();
		g_host_stats      = std::move(stats);
		g_host_generation = generation;
		if (Common::DebugCounters::Enabled() && GuestStalled(Clock::now())) {
			g_revision.fetch_add(1, std::memory_order_acq_rel);
		}
		g_sampler_wait.wait_for(lock, stop, REFRESH_INTERVAL, [generation, gpu_load_wanted] {
			return !Common::DebugCounters::Enabled() ||
			       generation != g_generation.load(std::memory_order_acquire) ||
			       gpu_load_wanted != GpuLoadWanted();
		});
	}
	if (sampler) {
		lock.unlock();
		sampler->SetGpuLoadWanted(false);
		lock.lock();
	}
}

void EnsureSampler() {
	static std::once_flag once;
	std::call_once(once, [] { g_sampler = std::jthread(SamplerThread); });
}

ImU32 FrameTimeColor(double ms) {
	if (ms <= FRAME_TIME_GOOD) {
		return GOOD;
	}
	return ms <= FRAME_TIME_MEDIUM ? MEDIUM : BAD;
}

// Green below `warn`, yellow below `bad`, red above.
ImU32 LevelColor(double value, double warn, double bad) {
	if (value < warn) {
		return GOOD;
	}
	return value < bad ? MEDIUM : BAD;
}

ImVec4 Color(ImU32 color) {
	return ImGui::ColorConvertU32ToFloat4(color);
}

std::string Bytes(uint64_t bytes) {
	constexpr double GIB = 1024.0 * 1024.0 * 1024.0;
	constexpr double MIB = 1024.0 * 1024.0;
	char             buffer[32];
	if (static_cast<double>(bytes) >= GIB) {
		std::snprintf(buffer, sizeof(buffer), "%.2f GB", static_cast<double>(bytes) / GIB);
	} else {
		std::snprintf(buffer, sizeof(buffer), "%.0f MB", static_cast<double>(bytes) / MIB);
	}
	return buffer;
}

std::string Bytes(std::optional<uint64_t> bytes) {
	return bytes ? Bytes(*bytes) : "n/a";
}

std::string Throughput(double bytes_per_second) {
	char buffer[32];
	std::snprintf(buffer, sizeof(buffer), "%.1f MB/s", bytes_per_second / (1024.0 * 1024.0));
	return buffer;
}

std::string Percent(std::optional<double> value) {
	if (!value) {
		return "n/a";
	}
	char buffer[16];
	std::snprintf(buffer, sizeof(buffer), "%.0f%%", *value);
	return buffer;
}

void Row(const char* label, const std::string& value, std::optional<ImU32> color = std::nullopt) {
	ImGui::TableNextRow();
	ImGui::TableNextColumn();
	ImGui::TextDisabled("%s", label);
	ImGui::TableNextColumn();
	if (color) {
		ImGui::TextColored(Color(*color), "%s", value.c_str());
	} else {
		ImGui::TextUnformatted(value.c_str());
	}
}

[[gnu::format(printf, 1, 2)]] std::string Fmt(const char* format, ...) {
	char    buffer[128];
	va_list args;
	va_start(args, format);
	std::vsnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);
	return buffer;
}

bool BeginSection(const char* title) {
	ImGui::SeparatorText(title);
	return ImGui::BeginTable(title, 2, TABLE_FLAGS);
}

void DrawFrameGraph(const std::array<float, FRAME_HISTORY>& history, size_t count, float width,
                    float height) {
	const ImVec2 origin = ImGui::GetCursorScreenPos();
	auto*        draw   = ImGui::GetWindowDrawList();
	draw->AddRectFilled(origin, {origin.x + width, origin.y + height}, IM_COL32(0, 0, 0, 90));
	const auto y_of = [&](float ms) {
		return origin.y + height - std::min(ms, FRAME_GRAPH_MS) / FRAME_GRAPH_MS * height;
	};
	for (const float reference: {1000.0f / 60.0f, 1000.0f / 30.0f}) {
		draw->AddLine({origin.x, y_of(reference)}, {origin.x + width, y_of(reference)},
		              IM_COL32(255, 255, 255, 45));
	}
	const float bar = width / static_cast<float>(FRAME_HISTORY);
	for (size_t i = 0; i < count; i++) {
		const float ms = history[i];
		const float x  = origin.x + width - static_cast<float>(count - i) * bar;
		draw->AddRectFilled({x, y_of(ms)}, {x + std::max(bar - 1.0f, 1.0f), origin.y + height},
		                    FrameTimeColor(ms));
	}
	ImGui::Dummy({width, height});
}

const char* PressureName(Common::MemoryPressure pressure) {
	switch (pressure) {
		case Common::MemoryPressure::Normal: return "Normal";
		case Common::MemoryPressure::Warning: return "Warning";
		case Common::MemoryPressure::Critical: return "Critical";
		case Common::MemoryPressure::Unknown: break;
	}
	return "n/a";
}

ImU32 PressureColor(Common::MemoryPressure pressure) {
	switch (pressure) {
		case Common::MemoryPressure::Normal: return GOOD;
		case Common::MemoryPressure::Warning: return MEDIUM;
		case Common::MemoryPressure::Critical: return BAD;
		case Common::MemoryPressure::Unknown: break;
	}
	return NEUTRAL;
}

const char* ThermalName(Common::ThermalPressure thermal) {
	switch (thermal) {
		case Common::ThermalPressure::Nominal: return "Nominal";
		case Common::ThermalPressure::Moderate: return "Moderate";
		case Common::ThermalPressure::Heavy: return "Heavy (throttling)";
		case Common::ThermalPressure::Critical: return "Critical (throttling)";
		case Common::ThermalPressure::Unknown: break;
	}
	return "n/a";
}

ImU32 ThermalColor(Common::ThermalPressure thermal) {
	switch (thermal) {
		case Common::ThermalPressure::Nominal: return GOOD;
		case Common::ThermalPressure::Moderate: return MEDIUM;
		case Common::ThermalPressure::Heavy:
		case Common::ThermalPressure::Critical: return BAD;
		case Common::ThermalPressure::Unknown: break;
	}
	return NEUTRAL;
}

const char* PresentModeName(Config::PresentMode mode) {
	switch (mode) {
		case Config::PresentMode::Fifo: return "FIFO";
		case Config::PresentMode::Mailbox: return "Mailbox";
		case Config::PresentMode::Immediate: return "Immediate";
	}
	return "?";
}

double Rate(const Snapshot& shown, Counter counter) {
	return shown.rates[static_cast<size_t>(counter)];
}

uint64_t Total(const Snapshot& shown, Counter counter) {
	return shown.totals[static_cast<size_t>(counter)];
}

void TransferRow(const Snapshot& shown, const char* label, Counter upload, Counter download) {
	Row(label,
	    Throughput(Rate(shown, upload)) + " up / " + Throughput(Rate(shown, download)) + " down");
}

void GpuActivityRows(const Snapshot& shown) {
	const auto draws = Rate(shown, Counter::Draws);
	Row("Draw calls", Fmt("%.0f/frame  %.0f/s", draws / std::max(shown.fps, 1.0), draws));
	// Includes present pacing waits, so a high value alone is not a stall.
	Row("CPU waiting on GPU",
	    Fmt("%.0f ms/s  (%.0f waits/s)", Rate(shown, Counter::GpuWaitNs) / 1e6,
	        Rate(shown, Counter::GpuWaits)));
	const auto va_ms = Rate(shown, Counter::VaWaitNs) / 1e6;
	const auto va_n  = Rate(shown, Counter::VaWaits);
	if (va_n > 0.0 || va_ms > 0.0) {
		Row("VA map waits", Fmt("%.1f ms/s  (%.0f/s)", va_ms, va_n), LevelColor(va_ms, 5.0, 25.0));
	}
	if (shown.gpu_timings.helix_hlx_ms) {
		Row("Helix GPU (measured)",
		    shown.gpu_timings.helix_total_ms
		        ? Fmt("%.2f ms (total %.2f ms)", *shown.gpu_timings.helix_hlx_ms, *shown.gpu_timings.helix_total_ms)
		        : Fmt("%.2f ms", *shown.gpu_timings.helix_hlx_ms));
	}
	if (shown.gpu_timings.fg_total_ms) {
		Row("FrameGen GPU (measured)",
		    Fmt("%.2f ms (OF %.2f / FI %.2f)", *shown.gpu_timings.fg_total_ms,
		        shown.gpu_timings.fg_oflow_ms.value_or(0.0), shown.gpu_timings.fg_interp_ms.value_or(0.0)));
	}
	Row("DCC/CMASK readbacks",
	    Fmt("%.0f ms/s  (%.0f/s)", Rate(shown, Counter::ColorMetadataReadbackNs) / 1e6,
	        Rate(shown, Counter::ColorMetadataReadbacks)));
	Row("DCC/CMASK GPU checks", Fmt("%.0f/s", Rate(shown, Counter::ColorMetadataChecks)));
}

void CompilationRows(const Snapshot& shown) {
	const auto row = [&](const char* label, Counter count_counter, Counter duration_counter,
	                     uint64_t peak_ns) {
		const auto count = Total(shown, count_counter);
		Row(label,
		    Fmt("%llu  (avg %.1f ms, peak %.1f ms)", static_cast<unsigned long long>(count),
		        count != 0 ? static_cast<double>(Total(shown, duration_counter)) / 1e6 /
		                         static_cast<double>(count)
		                   : 0.0,
		        static_cast<double>(peak_ns) / 1e6),
		    Rate(shown, count_counter) > 0.0 ? MEDIUM : GOOD);
	};
	row("Shader recompiler", Counter::ShadersCompiled, Counter::ShaderCompileNs,
	    shown.shader_compile_peak_ns);
	row("Pipeline compile", Counter::PipelinesCreated, Counter::PipelineCreateNs,
	    shown.pipeline_create_peak_ns);
}

void FrameTimingRows(const Snapshot& shown) {
	const auto ms = [&](Counter counter) {
		return static_cast<double>(shown.deltas[static_cast<size_t>(counter)]) / 1e6;
	};
	const auto row = [&](const char* label, double first, double second) {
		Row(label, shown.frame_count > 0
		               ? Fmt("%.1f / %.1f", first / shown.frame_count, second / shown.frame_count)
					   : std::string("n/a"));
	};
	row("Guest GPU / compile", ms(Counter::GpuThreadBusyNs),
	    ms(Counter::ShaderCompileNs) + ms(Counter::PipelineCreateNs));
	row("GPU wait / present", ms(Counter::GpuWaitNs), ms(Counter::PresentNs));
	row("Acquire / overlay", ms(Counter::PresentAcquireNs), ms(Counter::OverlayNs));
}

std::string HitchActivity(const Hitch& hitch) {
	const auto delta = [&](Counter counter) {
		return static_cast<double>(hitch.deltas[static_cast<size_t>(counter)]);
	};
	const auto ms = [&](Counter counter) { return delta(counter) / 1e6; };
	struct Activity {
		const char* name;
		double      ms;
	};
	std::array activity {
	    Activity {"compile", ms(Counter::ShaderCompileNs) + ms(Counter::PipelineCreateNs)},
	    Activity {"GPU wait", ms(Counter::GpuWaitNs)},
	    Activity {"readback", ms(Counter::ColorMetadataReadbackNs)},
	    Activity {"acquire", ms(Counter::PresentAcquireNs)},
	    Activity {"overlay", ms(Counter::OverlayNs)},
	    Activity {"other present",
		          std::max(0.0, ms(Counter::PresentNs) - ms(Counter::PresentAcquireNs) -
		                            ms(Counter::OverlayNs))}};
	std::partial_sort(activity.begin(), activity.begin() + 2, activity.end(),
	                  [](const Activity& a, const Activity& b) { return a.ms > b.ms; });
	std::string text;
	size_t      count = 0;
	const auto  add   = [&](bool include, const std::string& hint) {
		if (include && count < 2) {
			text += (count++ == 0 ? "" : ", ") + hint;
		}
	};
	for (const auto& item: std::span(activity).first<2>()) {
		add(item.ms >= std::max(1.0, hitch.ms * 0.1), Fmt("%s %.0f ms", item.name, item.ms));
	}
	const double uploads =
	    (delta(Counter::TextureUploadBytes) + delta(Counter::BufferUploadBytes)) /
	    (1024.0 * 1024.0);
	const double reads = delta(Counter::GuestFileReadBytes) / (1024.0 * 1024.0);
	add(delta(Counter::SwapchainRecreations) > 0, "swapchain rebuild");
	add(uploads >= 8.0, Fmt("uploads %.0f MB", uploads));
	add(reads >= 1.0, Fmt("file reads %.0f MB", reads));
	if (text.empty()) {
		add(ms(Counter::GpuThreadBusyNs) >= std::max(1.0, hitch.ms * 0.1),
		    Fmt("guest GPU %.0f ms", ms(Counter::GpuThreadBusyNs)));
	}
	return text.empty() ? "no clear activity" : text;
}

void Refresh(Snapshot& shown, const GraphicContext& graphics, Clock::time_point now,
             uint64_t generation) {
	const double seconds = shown.sample_time == Clock::time_point {}
	                           ? 0.0
	                           : std::chrono::duration<double>(now - shown.sample_time).count();
	for (size_t i = 0; i < COUNTER_COUNT; i++) {
		const auto value = Common::DebugCounters::Get(static_cast<Counter>(i));
		shown.deltas[i] = seconds > 0.0 ? value - shown.totals[i] : 0;
		shown.rates[i] =
		    seconds > 0.0 ? static_cast<double>(shown.deltas[i]) / seconds : 0.0;
		shown.totals[i] = value;
	}
	if (seconds <= 0.0) {
		shown.frame_count = 0;
	}
	shown.shader_compile_peak_ns  = Common::DebugCounters::Get(Peak::ShaderCompileNs);
	shown.pipeline_create_peak_ns = Common::DebugCounters::Get(Peak::PipelineCreateNs);
	shown.sample_time             = now;
	{
		std::scoped_lock lock(g_host_mutex);
		if (g_host_generation == generation) {
			shown.host = g_host_stats;
		}
	}
	shown.heap_count = graphics.GetHeapUsage(shown.heaps);
	shown.device_memory =
	    graphics.CanReportMemoryUsage() ? std::optional<uint64_t>(0) : std::nullopt;
	shown.device_budget = 0;
	const bool discrete =
	    graphics.GetPhysicalDeviceProperties().deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
	for (uint32_t i = 0; i < shown.heap_count; i++) {
		const auto& heap = shown.heaps[i];
		if (shown.device_memory && (!discrete || heap.device_local)) {
			*shown.device_memory += heap.usage;
			shown.device_budget += heap.budget;
		}
	}
	if (g_details.load(std::memory_order_acquire)) {
		shown.guest_memory = LibKernel::Memory::GetDebugStats();
	}
}

void DrawCompact(const Snapshot& shown) {
	if (!ImGui::BeginTable("##performance", 2, TABLE_FLAGS)) {
		return;
	}
	const auto& host = shown.host;
	if (shown.p50_ms > 0.0) {
		Row("Frametime p50/p95/p99",
		    Fmt("%.1f / %.1f / %.1f ms", shown.p50_ms, shown.p95_ms, shown.p99_ms),
		    FrameTimeColor(shown.p99_ms));
	}
	if (shown.max_frame_ms > 0.0) {
		Row("Worst frame", Fmt("%.1f ms", shown.max_frame_ms), FrameTimeColor(shown.max_frame_ms));
	}
	Row("CPU", host.process_cpu_percent
	               ? (host.cpu_clock_avg_mhz
	                      ? Fmt("%.0f%%  %.0f MHz (lim %.0f)", *host.process_cpu_percent, *host.cpu_clock_avg_mhz,
	                            host.cpu_limit_max_mhz.value_or(0.0))
	                      : Fmt("%.0f%%  of %u threads", *host.process_cpu_percent, host.logical_cores))
	               : std::string("n/a"));
	Row("GPU", host.gpu_clock_mhz
	               ? Fmt("%s  %.0f MHz", Percent(host.gpu_percent).c_str(), *host.gpu_clock_mhz)
	               : (host.gpu_clock_unreliable
	                      ? Percent(host.gpu_percent) + "  (clk n/a SMU)"
	                      : Percent(host.gpu_percent)));
	GpuActivityRows(shown);
	CompilationRows(shown);
	if (host.vram_used && host.vram_total) {
		Row("VRAM / GTT",
		    Bytes(*host.vram_used) + "/" + Bytes(*host.vram_total) + "  GTT " +
		        Bytes(host.gtt_used) + "/" + Bytes(host.gtt_total));
	} else if (shown.device_memory) {
		Row("GPU memory", Bytes(*shown.device_memory) + " / " + Bytes(shown.device_budget));
	}
	TransferRow(shown, "Texture transfers", Counter::TextureUploadBytes,
	            Counter::TextureDownloadBytes);
	TransferRow(shown, "Buffer transfers", Counter::BufferUploadBytes,
	            Counter::BufferDownloadBytes);
	Row("Emulator RAM", Bytes(host.process_memory));
	if (host.system_memory_used && host.system_memory_total) {
		Row("System RAM",
		    Bytes(*host.system_memory_used) + " / " + Bytes(*host.system_memory_total));
	}
	ImGui::EndTable();
}

void DrawFramesAndCpu(const Snapshot& shown, vk::Extent2D extent) {
	const auto& host = shown.host;
	if (BeginSection("Frames")) {
		Row("Rendered / Displayed",
		    shown.displayed_fps > 0.0
		        ? (shown.generated_count > 0
		               ? Fmt("%.1f / %.1f FPS (%.0f%% FG)", shown.fps, shown.displayed_fps, shown.fg_share_pct)
		               : Fmt("%.1f / %.1f FPS", shown.fps, shown.displayed_fps))
		        : Fmt("%.1f / n/a FPS", shown.fps));
		if (shown.p50_ms > 0.0) {
			Row("p50 / p95 / p99",
			    Fmt("%.1f / %.1f / %.1f ms", shown.p50_ms, shown.p95_ms, shown.p99_ms),
			    FrameTimeColor(shown.p99_ms));
		}
		if (shown.low_fps > 0.0) {
			Row("1% low", Fmt("%.1f FPS", shown.low_fps), FrameTimeColor(1000.0 / shown.low_fps));
		}
		Row("Worst frame", Fmt("%.1f ms", shown.max_frame_ms), FrameTimeColor(shown.max_frame_ms));
		Row("Hitches (10 s)", Fmt("%zu", shown.recent_hitches),
		    shown.recent_hitches > 0 ? MEDIUM : GOOD);
		if (shown.last_hitch.ms > 0.0f) {
			Row("Last hitch", Fmt("%.0f ms, %.0f s ago", shown.last_hitch.ms,
			                     std::chrono::duration<double>(shown.sample_time -
			                                                   shown.last_hitch.time).count()));
			Row("  Activity", shown.hitch_activity);
		}
		Row("Guest output", shown.guest_width != 0
		                        ? Fmt("%ux%u", shown.guest_width, shown.guest_height)
		                        : std::string("n/a"));
		Row("Window", Fmt("%ux%u  %s  %u Hz%s", extent.width, extent.height,
		                  PresentModeName(Config::GetPresentMode()), Config::GetVblankFrequency(),
		                  VideoOut::Vrr::Active() ? " VRR" : ""));
		Row("Flips", Fmt("%.0f/s requested", Rate(shown, Counter::FlipsRequested)));
		const auto rejected = Rate(shown, Counter::FlipsRejected);
		Row("Flip queue full", Fmt("%.0f/s", rejected), rejected > 0.0 ? BAD : GOOD);
		const auto late = Rate(shown, Counter::LateVblanks);
		Row("Late vblanks", Fmt("%.0f/s", late), LevelColor(late, 1.0, 10.0));
		Row("Swapchain rebuilds",
		    Fmt("%llu  (dropped %llu)",
		        static_cast<unsigned long long>(Total(shown, Counter::SwapchainRecreations)),
		        static_cast<unsigned long long>(Total(shown, Counter::DroppedPresents))));
		ImGui::EndTable();
	}
	if (BeginSection("CPU")) {
		Row("Emulator",
		    host.process_cpu_percent
		        ? Fmt("%.0f%% of %u threads  (%.1f cores)", *host.process_cpu_percent,
		              host.logical_cores, *host.process_cpu_percent * host.logical_cores / 100.0)
		        : std::string("n/a"));
		Row("Machine", Percent(host.system_cpu_percent),
		    host.system_cpu_percent ? std::optional(LevelColor(*host.system_cpu_percent, 70, 90))
		                            : std::nullopt);
		if (host.thread_count) {
			Row("Host threads", Fmt("%u", *host.thread_count));
		}
		for (const auto& thread: host.busiest_threads) {
			Row(Fmt("  %.24s", thread.name.c_str()).c_str(),
			    shown.frame_count > 0 && shown.fps > 0.0
			        ? Fmt("%.0f%%  ~%.1f ms/frame", thread.cpu_percent,
			              thread.cpu_percent * 10.0 / shown.fps)
			        : Fmt("%.0f%%  n/a ms/frame", thread.cpu_percent),
			    LevelColor(thread.cpu_percent, 70, 95));
		}
		if (host.context_switches_per_s) {
			Row("Context switches", Fmt("%.0f/s", *host.context_switches_per_s));
		}
		if (host.page_faults_per_s) {
			Row("Page faults", Fmt("%.0f/s  (%.0f from disk)", *host.page_faults_per_s,
			                       host.page_ins_per_s.value_or(0.0)));
		}
		Row("Thermal", ThermalName(host.thermal_pressure), ThermalColor(host.thermal_pressure));
		const auto emulated = Rate(shown, Counter::EmulatedInstructions);
		Row("Emulated instrs", Fmt("%.0f/s", emulated), LevelColor(emulated, 1000, 100000));
		const auto unresolved = Rate(shown, Counter::UnresolvedImportCalls);
		Row("Missing HLE calls",
		    Fmt("%.0f/s  (%llu total)", unresolved,
		        static_cast<unsigned long long>(Total(shown, Counter::UnresolvedImportCalls))),
		    unresolved > 0.0 ? MEDIUM : GOOD);
		ImGui::EndTable();
	}
}

std::string GpuName(const Common::HostStats& host, const GraphicContext& graphics) {
	if (host.gpu_model.empty()) {
		return graphics.GetPhysicalDeviceProperties().deviceName.data();
	}
	return host.gpu_cores ? Fmt("%s (%u cores)", host.gpu_model.c_str(), *host.gpu_cores)
	                      : host.gpu_model;
}

void DrawGpu(const Snapshot& shown, const GraphicContext& graphics) {
	const auto& host = shown.host;
	if (BeginSection("GPU")) {
		Row("Device", GpuName(host, graphics));
		Row("Utilization", Percent(host.gpu_percent),
		    host.gpu_percent ? std::optional(LevelColor(*host.gpu_percent, 80, 95)) : std::nullopt);
		if (host.gpu_renderer_percent || host.gpu_tiler_percent) {
			Row("Renderer / tiler",
			    Percent(host.gpu_renderer_percent) + " / " + Percent(host.gpu_tiler_percent));
		}
		if (host.gpu_memory_in_use) {
			Row("Driver memory", Bytes(*host.gpu_memory_in_use) + " in use / " +
			                         Bytes(host.gpu_memory_allocated) + " allocated");
		}
		if (host.gpu_recoveries) {
			Row("GPU resets", Fmt("%llu", static_cast<unsigned long long>(*host.gpu_recoveries)),
			    *host.gpu_recoveries > 0 ? BAD : GOOD);
		}
		const double fps = std::max(shown.fps, 1.0);
		GpuActivityRows(shown);
		Row("Instances", Fmt("%.0f/frame", Rate(shown, Counter::DrawInstances) / fps));
		Row("Indirect draws", Fmt("%.0f/s", Rate(shown, Counter::IndirectDraws)));
		Row("Dispatches", Fmt("%.0f/frame  %.0f/s", Rate(shown, Counter::Dispatches) / fps,
		                      Rate(shown, Counter::Dispatches)));
		Row("Queue submits", Fmt("%.0f/s", Rate(shown, Counter::QueueSubmits)));
		const auto faults = Rate(shown, Counter::GpuFaults);
		Row("Write-tracking faults", Fmt("%.0f/s", faults), LevelColor(faults, 20000, 100000));
		CompilationRows(shown);
		ImGui::EndTable();
	}
	if (BeginSection("Frame activity (ms/frame)")) {
		FrameTimingRows(shown);
		ImGui::EndTable();
	}
	ImGui::TextDisabled("Host time; scopes overlap");
	if (BeginSection("GPU memory")) {
		if (shown.device_memory) {
			const double share = shown.device_budget != 0
			                         ? static_cast<double>(*shown.device_memory) /
			                               static_cast<double>(shown.device_budget) * 100.0
			                         : 0.0;
			Row("Vulkan budget", Bytes(*shown.device_memory) + " / " + Bytes(shown.device_budget),
			    LevelColor(share, 80, 95));
		}
		for (size_t heap = 0; heap < shown.heap_count; heap++) {
			const auto& usage = shown.heaps[heap];
			Row(Fmt("  Heap %zu%s", heap, usage.device_local ? " (device)" : "").c_str(),
			    Bytes(usage.usage) + " / " + Bytes(usage.budget) +
			        Fmt("  %u allocs", usage.allocations));
		}
		TransferRow(shown, "Texture transfers", Counter::TextureUploadBytes,
		            Counter::TextureDownloadBytes);
		Row("Texture evictions", Fmt("%.0f/s", Rate(shown, Counter::TextureEvictions)));
		TransferRow(shown, "Buffer transfers", Counter::BufferUploadBytes,
		            Counter::BufferDownloadBytes);
		Row("Buffer evictions", Fmt("%.0f/s", Rate(shown, Counter::BufferEvictions)));
		ImGui::EndTable();
	}
}

void DrawMemoryAndIo(const Snapshot& shown) {
	const auto& host  = shown.host;
	const auto& guest = shown.guest_memory;
	if (BeginSection("PS5 memory")) {
		const auto direct_used = guest.direct_allocated + guest.pooled_allocated;
		Row("Direct", Bytes(direct_used) + " / " + Bytes(guest.direct_total),
		    LevelColor(guest.direct_total != 0 ? static_cast<double>(direct_used) /
		                                             static_cast<double>(guest.direct_total) * 100.0
		                                       : 0.0,
		               85, 97));
		Row("  Mapped", Bytes(guest.direct_mapped));
		Row("  Pool",
		    Bytes(guest.pooled_allocated) + " (" + Bytes(guest.pool_committed) + " committed)");
		Row("Flexible", Bytes(guest.flexible_used) + " / " + Bytes(guest.flexible_total));
		Row("Extended", Bytes(guest.automatic_allocated));
		// Past its total a side sees no page-table entries available.
		const uint64_t cpu_pct = guest.cpu_page_entries_total != 0
		                             ? guest.cpu_page_entries * 100 / guest.cpu_page_entries_total
		                             : 0;
		const uint64_t gpu_pct = guest.gpu_page_entries_total != 0
		                             ? guest.gpu_page_entries * 100 / guest.gpu_page_entries_total
		                             : 0;
		const auto     percent = std::max(cpu_pct, gpu_pct);
		Row("Page table (2 MB)",
		    Fmt("CPU %llu / %llu  GPU %llu / %llu",
		        static_cast<unsigned long long>(guest.cpu_page_entries),
		        static_cast<unsigned long long>(guest.cpu_page_entries_total),
		        static_cast<unsigned long long>(guest.gpu_page_entries),
		        static_cast<unsigned long long>(guest.gpu_page_entries_total)),
		    LevelColor(static_cast<double>(percent), 90, 100));
		ImGui::EndTable();
	}
	if (BeginSection("Emulator process")) {
		Row("Footprint", Bytes(host.process_memory));
		Row("Resident", Bytes(host.process_resident));
		if (host.process_compressed) {
			Row("Compressed / swapped", Bytes(*host.process_compressed),
			    *host.process_compressed > (1ull << 30u) ? MEDIUM : GOOD);
		}
		Row("File-backed", Bytes(host.process_file_backed));
		Row("Address space", Bytes(host.process_virtual));
		ImGui::EndTable();
	}
	if (BeginSection("System memory")) {
		if (host.system_memory_used && host.system_memory_total) {
			Row("Used", Bytes(*host.system_memory_used) + " / " + Bytes(*host.system_memory_total));
		}
		if (host.system_wired) {
			Row("Wired", Bytes(*host.system_wired));
		}
		if (host.system_compressed) {
			Row("Compressed", Bytes(*host.system_compressed));
		}
		Row("Cached files", Bytes(host.system_cached));
		Row("Free", Bytes(host.system_free));
		if (host.swap_used) {
			Row("Swap", Bytes(*host.swap_used) + " / " + Bytes(host.swap_total),
			    *host.swap_used > (4ull << 30u) ? MEDIUM : GOOD);
		}
		Row("Pressure", PressureName(host.memory_pressure), PressureColor(host.memory_pressure));
		ImGui::EndTable();
	}
	if (BeginSection("I/O & audio")) {
		Row("Disk read / write", Throughput(host.disk_read_per_s.value_or(0.0)) + " / " +
		                             Throughput(host.disk_write_per_s.value_or(0.0)));
		Row("Guest file read / write", Throughput(Rate(shown, Counter::GuestFileReadBytes)) +
		                                   " / " +
		                                   Throughput(Rate(shown, Counter::GuestFileWriteBytes)));
		const auto ar_ms = Rate(shown, Counter::ArchiveIoNs) / 1e6;
		const auto ar_n  = Rate(shown, Counter::ArchiveIoReads);
		if (ar_n > 0.0) {
			Row("Archive I/O", Fmt("%.1f ms/s  (%.0f reads/s)", ar_ms, ar_n), LevelColor(ar_ms, 10.0, 50.0));
		}
		const auto underruns = Rate(shown, Counter::AudioUnderruns);
		Row("Audio underruns",
		    Fmt("%.0f/s  (%llu total)", underruns,
		        static_cast<unsigned long long>(Total(shown, Counter::AudioUnderruns))),
		    underruns > 0.0 ? BAD : GOOD);
		ImGui::EndTable();
	}
}

// Whether the machine itself is at its limit: every core, the temperatures, the GPU and the memory.
void DrawSystem(const Snapshot& shown) {
	const auto& host = shown.host;
	if (BeginSection("CPU")) {
		Row("Machine", Percent(host.system_cpu_percent),
		    host.system_cpu_percent ? std::optional(LevelColor(*host.system_cpu_percent, 70, 90)) : std::nullopt);
		for (size_t i = 0; i < host.core_percent.size(); i++) {
			Row(Fmt("  core %zu", i).c_str(), Fmt("%.0f%%", host.core_percent[i]),
			    LevelColor(host.core_percent[i], 70, 95));
		}
		if (host.core_percent.empty()) {
			Row("Cores", "n/a");
		}
		Row("Clock (actual/limit)",
		    host.cpu_clock_avg_mhz
		        ? Fmt("%.0f MHz  (lim %.0f-%.0f)", *host.cpu_clock_avg_mhz,
		              host.cpu_limit_min_mhz.value_or(0.0), host.cpu_limit_max_mhz.value_or(0.0))
		        : std::string("n/a"));
		Row("Temperature", host.cpu_temp_c ? Fmt("%.1f C", *host.cpu_temp_c) : std::string("n/a"),
		    host.cpu_temp_c ? std::optional(LevelColor(*host.cpu_temp_c, 75, 90)) : std::nullopt);
		if (host.cpu_power_w) {
			Row("CPU Power / Volt",
			    Fmt("%.1f W  %.0f mV", *host.cpu_power_w, host.cpu_voltage_mv.value_or(0.0)));
		}
		ImGui::EndTable();
	}
	if (BeginSection("GPU")) {
		Row("Load", Percent(host.gpu_percent),
		    host.gpu_percent ? std::optional(LevelColor(*host.gpu_percent, 80, 95)) : std::nullopt);
		Row("Clock", host.gpu_clock_mhz
		                 ? Fmt("%.0f MHz", *host.gpu_clock_mhz)
		                 : (host.gpu_clock_unreliable ? std::string("n/a (SMU fix-freq off)") : std::string("n/a")));
		Row("Temperature", host.gpu_temp_c ? Fmt("%.1f C", *host.gpu_temp_c) : std::string("n/a"),
		    host.gpu_temp_c ? std::optional(LevelColor(*host.gpu_temp_c, 80, 95)) : std::nullopt);
		Row("Power / Volt",
		    host.gpu_power_w
		        ? (host.gpu_voltage_mv ? Fmt("%.1f W  %.0f mV", *host.gpu_power_w, *host.gpu_voltage_mv)
		                               : Fmt("%.1f W", *host.gpu_power_w))
		        : std::string("n/a"));
		if (host.fan_rpm) {
			Row("Fan", Fmt("%u RPM (%s)", *host.fan_rpm, host.fan_name.c_str()));
		}
		Row("Throttling", host.throttling_note.empty() ? std::string("n/a") : host.throttling_note,
		    host.throttling_active ? std::optional(BAD) : std::optional(GOOD));
		ImGui::EndTable();
	}
	if (BeginSection("Memory")) {
		if (host.system_memory_used && host.system_memory_total) {
			Row("RAM", Bytes(*host.system_memory_used) + " / " + Bytes(*host.system_memory_total));
		}
		if (host.vram_used && host.vram_total) {
			Row("VRAM / GTT", Bytes(*host.vram_used) + "/" + Bytes(*host.vram_total) + "  |  " +
			                      Bytes(host.gtt_used) + "/" + Bytes(host.gtt_total));
		}
		if (host.swap_used && host.swap_total && *host.swap_total != 0) {
			Row("Swap", Bytes(*host.swap_used) + " / " + Bytes(*host.swap_total));
		}
		if (!host.zswap_enabled.empty()) {
			Row("zswap", Fmt("enabled=%s shrinker=%s", host.zswap_enabled.c_str(), host.zswap_shrinker.c_str()));
		}
		Row("Waiting on memory", host.memory_stall_percent ? Fmt("%.1f%%", *host.memory_stall_percent) : std::string("n/a"),
		    host.memory_stall_percent ? std::optional(LevelColor(*host.memory_stall_percent, 2, 10)) : std::nullopt);
		ImGui::EndTable();
	}
}

} // namespace

FramePercentiles ComputeFramePercentiles(const float* samples_ms, size_t count) noexcept {
	FramePercentiles out {};
	if (samples_ms == nullptr || count == 0) {
		return out;
	}
	const size_t n = std::min(count, FRAME_HISTORY);
	std::array<float, FRAME_HISTORY> sorted {};
	for (size_t i = 0; i < n; i++) {
		sorted[i] = samples_ms[i];
	}
	std::sort(sorted.begin(), sorted.begin() + static_cast<ptrdiff_t>(n));
	const auto pick = [&](double q) -> double {
		const size_t idx = std::min(n - 1, static_cast<size_t>(q * static_cast<double>(n - 1) + 0.5));
		return static_cast<double>(sorted[idx]);
	};
	out.p50_ms = pick(0.50);
	out.p95_ms = pick(0.95);
	out.p99_ms = pick(0.99);
	out.max_ms = static_cast<double>(sorted[n - 1]);
	return out;
}

void PerformanceOverlayRecordFlip(uint32_t guest_width, uint32_t guest_height) noexcept {
	if (!Common::DebugCounters::Enabled() && !g_telemetry_enabled.load(std::memory_order_relaxed)) {
		return;
	}
	std::scoped_lock lock(g_frame_mutex);
	g_frames.Record(Clock::now(), ReadCounters());
	g_frames.guest_width  = guest_width;
	g_frames.guest_height = guest_height;
}

void PerformanceOverlayRecordDisplayPresent(bool generated) noexcept {
	if (!Common::DebugCounters::Enabled() && !g_telemetry_enabled.load(std::memory_order_relaxed)) {
		return;
	}
	std::scoped_lock lock(g_frame_mutex);
	g_display.Record(Clock::now(), generated);
}

void PerformanceOverlayRecordHelixGpuMs(float hlx_ms, float total_ms) noexcept {
	if (hlx_ms <= 0.0f && total_ms <= 0.0f) return;
	g_helix_hlx_us.store(static_cast<uint32_t>(std::max(0.0f, hlx_ms * 1000.0f)), std::memory_order_relaxed);
	g_helix_total_us.store(static_cast<uint32_t>(std::max(0.0f, total_ms * 1000.0f)), std::memory_order_relaxed);
	g_helix_ts_ns.store(SteadyNowNs(), std::memory_order_relaxed);
}

void PerformanceOverlayRecordFrameGenGpuMs(float total_ms, float oflow_ms, float interp_ms) noexcept {
	if (total_ms <= 0.0f) return;
	g_fg_total_us.store(static_cast<uint32_t>(std::max(0.0f, total_ms * 1000.0f)), std::memory_order_relaxed);
	g_fg_oflow_us.store(static_cast<uint32_t>(std::max(0.0f, oflow_ms * 1000.0f)), std::memory_order_relaxed);
	g_fg_interp_us.store(static_cast<uint32_t>(std::max(0.0f, interp_ms * 1000.0f)), std::memory_order_relaxed);
	g_fg_ts_ns.store(SteadyNowNs(), std::memory_order_relaxed);
}

MeasuredGpuTimings PerformanceOverlayMeasuredGpuTimings() noexcept {
	MeasuredGpuTimings t;
	const int64_t      now = SteadyNowNs();
	constexpr int64_t  kFreshNs = 3'000'000'000LL; // 3 s freshness window
	const int64_t      hts = g_helix_ts_ns.load(std::memory_order_relaxed);
	if (hts > 0 && now - hts <= kFreshNs) {
		if (const auto u = g_helix_hlx_us.load(std::memory_order_relaxed); u > 0) t.helix_hlx_ms = u / 1000.0;
		if (const auto u = g_helix_total_us.load(std::memory_order_relaxed); u > 0) t.helix_total_ms = u / 1000.0;
	}
	const int64_t fts = g_fg_ts_ns.load(std::memory_order_relaxed);
	if (fts > 0 && now - fts <= kFreshNs) {
		if (const auto u = g_fg_total_us.load(std::memory_order_relaxed); u > 0) t.fg_total_ms = u / 1000.0;
		t.fg_oflow_ms  = g_fg_oflow_us.load(std::memory_order_relaxed) / 1000.0;
		t.fg_interp_ms = g_fg_interp_us.load(std::memory_order_relaxed) / 1000.0;
	}
	return t;
}

bool PerformanceOverlayTelemetryActive() noexcept {
	return g_telemetry_enabled.load(std::memory_order_relaxed);
}

void SetPerformanceOverlayTelemetryEnabled(bool enabled) noexcept {
	g_telemetry_enabled.store(enabled, std::memory_order_release);
	if (!enabled) {
		std::scoped_lock lock(g_telemetry_mutex);
		if (g_telemetry_file.is_open()) g_telemetry_file.close();
	}
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}

bool PerformanceOverlayEnabled() noexcept {
	return Common::DebugCounters::Enabled();
}

void TogglePerformanceOverlay() noexcept {
	SetOverlayEnabled(!Common::DebugCounters::Enabled());
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}

void TogglePerformanceOverlayDetails() noexcept {
	if (Common::DebugCounters::Enabled()) {
		SetView(g_view.load(std::memory_order_acquire) == 2 ? 1 : 2);
	} else {
		SetView(2);
		SetOverlayEnabled(true);
	}
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}

int PerformanceOverlayMode() noexcept {
	if (!Common::DebugCounters::Enabled()) {
		return 0;
	}
	return g_view.load(std::memory_order_acquire) + 1;
}

void SetPerformanceOverlayMode(int mode) noexcept {
	if (mode > 0) {
		SetView(std::clamp(mode - 1, 0, 3));
	}
	if ((mode != 0) != Common::DebugCounters::Enabled()) {
		SetOverlayEnabled(mode != 0);
	}
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}

uint64_t PerformanceOverlayRevision() noexcept {
	return g_revision.load(std::memory_order_acquire);
}

namespace {

void UpdateSnapshotIfDue(Snapshot& shown, uint64_t& shown_generation, bool& shown_details,
                         const GraphicContext& graphics, Clock::time_point now, bool details) {
	const auto generation = g_generation.load(std::memory_order_acquire);
	if (generation != shown_generation) {
		shown            = {};
		shown_generation = generation;
	}
	if (shown.sample_time != Clock::time_point {} && now - shown.sample_time < REFRESH_INTERVAL &&
	    details == shown_details) {
		return;
	}
	{
		std::scoped_lock lock(g_frame_mutex);
		auto&            frames = g_frames;
		shown.history_count     = frames.count;
		for (size_t i = 0; i < frames.count; i++) {
			shown.history[i] =
			    frames.intervals_ms[(frames.next + FRAME_HISTORY - frames.count + i) %
			                        FRAME_HISTORY];
		}
		if (frames.window_start == Clock::time_point {}) {
			frames.window_start = now;
		}
		const double seconds = std::chrono::duration<double>(now - frames.window_start).count();
		shown.fps            = seconds > 0.0 ? frames.flips / seconds : 0.0;
		shown.frame_ms       = frames.flips > 0 ? seconds * 1000.0 / frames.flips : 0.0;
		shown.max_frame_ms   = frames.max_ms;
		shown.frame_count    = frames.flips;
		shown.recent_hitches = frames.RecentHitches(now);
		shown.last_hitch = frames.hitches[(frames.next_hitch + HITCH_HISTORY - 1) % HITCH_HISTORY];
		shown.stalled_s   = frames.last_flip == Clock::time_point {}
		                        ? 0.0
		                        : std::chrono::duration<double>(now - frames.last_flip).count();
		shown.guest_width = frames.guest_width;
		shown.guest_height  = frames.guest_height;
		frames.flips        = 0;
		frames.max_ms       = 0.0f;
		frames.window_start = now;

		auto& disp = g_display;
		if (disp.window_start == Clock::time_point {}) {
			disp.window_start = now;
		}
		const double dsec       = std::chrono::duration<double>(now - disp.window_start).count();
		shown.displayed_fps     = dsec > 0.0 ? disp.presents / dsec : 0.0;
		shown.displayed_frame_ms = disp.presents > 0 ? dsec * 1000.0 / disp.presents : 0.0;
		shown.displayed_count   = disp.presents;
		shown.generated_count   = disp.generated;
		shown.fg_share_pct      = disp.presents > 0 ? disp.generated * 100.0 / disp.presents : 0.0;
		if (disp.count > 0) {
			std::array<float, FRAME_HISTORY> dhist {};
			for (size_t i = 0; i < disp.count; i++) {
				dhist[i] = disp.intervals_ms[(disp.next + FRAME_HISTORY - disp.count + i) % FRAME_HISTORY];
			}
			const auto dp = ComputeFramePercentiles(dhist.data(), disp.count);
			shown.displayed_p95_ms = dp.p95_ms;
			shown.displayed_p99_ms = dp.p99_ms;
		}
		disp.presents     = 0;
		disp.generated    = 0;
		disp.window_start = now;
	}
	shown.gpu_timings    = PerformanceOverlayMeasuredGpuTimings();
	shown.hitch_activity = HitchActivity(shown.last_hitch);
	shown_details = details;
	if (shown.history_count > 0) {
		const auto p = ComputeFramePercentiles(shown.history.data(), shown.history_count);
		shown.p50_ms = p.p50_ms;
		shown.p95_ms = p.p95_ms;
		shown.p99_ms = p.p99_ms;
		shown.low_fps = p.p99_ms > 0.0 ? 1000.0 / p.p99_ms : 0.0;
	}
	Refresh(shown, graphics, now, generation);
	WriteTelemetryRow(shown);
}

Snapshot g_shared_shown;
uint64_t g_shared_shown_gen     = 0;
bool     g_shared_shown_details = false;

} // namespace

void PerformanceOverlayTickTelemetry(const GraphicContext& graphics) {
	if (!g_telemetry_enabled.load(std::memory_order_relaxed) || PerformanceOverlayEnabled()) {
		return;
	}
	EnsureSampler();
	UpdateSnapshotIfDue(g_shared_shown, g_shared_shown_gen, g_shared_shown_details,
	                    graphics, Clock::now(), g_details.load(std::memory_order_acquire));
}

float DrawPerformanceOverlay(const GraphicContext& graphics, vk::Extent2D extent) {
	if (!PerformanceOverlayEnabled()) {
		PerformanceOverlayTickTelemetry(graphics);
		return 0.0f;
	}
	EnsureSampler();

	const bool details = g_details.load(std::memory_order_acquire);
	const int  view    = g_view.load(std::memory_order_acquire);
	UpdateSnapshotIfDue(g_shared_shown, g_shared_shown_gen, g_shared_shown_details,
	                    graphics, Clock::now(), details);
	const Snapshot& shown = g_shared_shown;

	const float scale = std::clamp(std::min(static_cast<float>(extent.width) / 1920.0f,
	                                        static_cast<float>(extent.height) / 1080.0f),
	                               0.75f, 1.5f);
	ImGui::SetNextWindowPos({static_cast<float>(extent.width) - 12.0f * scale, 12.0f * scale},
	                        ImGuiCond_Always, {1.0f, 0.0f});
	ImGui::SetNextWindowBgAlpha(details ? 0.82f : 0.72f);
	constexpr ImGuiWindowFlags FLAGS =
	    ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
	    ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
	    ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoBringToFrontOnFocus |
	    ImGuiWindowFlags_AlwaysAutoResize;
	ImGui::PushFont(nullptr, (details ? 13.0f : 15.0f) * scale);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 8.0f * scale);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {10.0f * scale, 8.0f * scale});
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {8.0f * scale, 2.0f * scale});
	ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {4.0f * scale, 1.0f * scale});
	if (ImGui::Begin("##kyty_performance_overlay", nullptr, FLAGS)) {
		if (shown.fps > 0.0) {
			if (shown.generated_count > 0 && shown.displayed_fps > 0.0) {
				ImGui::TextColored(Color(FrameTimeColor(shown.frame_ms)),
				                   "Ren %.1f / Disp %.1f FPS  (%.1f ms, %.0f%% FG)",
				                   shown.fps, shown.displayed_fps, shown.frame_ms, shown.fg_share_pct);
			} else {
				ImGui::TextColored(Color(FrameTimeColor(shown.frame_ms)), "%.1f FPS   %.1f ms",
				                   shown.fps, shown.frame_ms);
			}
		} else if (shown.stalled_s >= 1.0) {
			ImGui::TextColored(Color(BAD), "No frames for %.0f s", shown.stalled_s);
		} else {
			ImGui::TextDisabled("Waiting for frames");
		}
		DrawFrameGraph(shown.history, shown.history_count, (details ? 330.0f : 260.0f) * scale,
		               46.0f * scale);
		if (view == 0) {
			// FPS and the graph only.
		} else if (details) {
			// Three columns keep the detailed panel within a 720p window.
			if (ImGui::BeginTable("##details", 3, TABLE_FLAGS)) {
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				DrawFramesAndCpu(shown, extent);
				ImGui::TableNextColumn();
				DrawGpu(shown, graphics);
				ImGui::TableNextColumn();
				DrawMemoryAndIo(shown);
				ImGui::EndTable();
			}
		} else if (view == 3) {
			DrawSystem(shown);
		} else {
			DrawCompact(shown);
		}
		if (view != 0) {
#if defined(__APPLE__)
			ImGui::TextDisabled(details ? "Cmd+Shift+P compact   Cmd+P hide"
			                            : "Cmd+Shift+P details   Cmd+P hide");
#else
			ImGui::TextDisabled(details ? "Shift+F2 compact   F2 hide" : "Shift+F2 details   F2 hide");
#endif
		}
	}
	const float bottom = ImGui::GetWindowPos().y + ImGui::GetWindowSize().y;
	ImGui::End();
	ImGui::PopStyleVar(4);
	ImGui::PopFont();
	return bottom;
}

} // namespace Libs::Graphics

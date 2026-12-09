#ifndef KYTY_COMMON_HOST_STATS_H_
#define KYTY_COMMON_HOST_STATS_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Common {

enum class MemoryPressure { Unknown, Normal, Warning, Critical };
enum class ThermalPressure { Unknown, Nominal, Moderate, Heavy, Critical };

struct ThreadUsage {
	std::string name;
	double      cpu_percent = 0.0; // Of one core.
};

// Host-wide and process-wide resource usage. Missing values are std::nullopt; rates are per
// second since the previous sample.
struct HostStats {
	uint32_t logical_cores = 0;

	// Processing.
	std::optional<double>    process_cpu_percent; // Share of all logical cores, 0-100.
	std::vector<double>      core_percent;        // Each logical core, 0-100 (Linux).
	std::optional<double>    cpu_temp_c;          // Linux.
	std::optional<double>    system_cpu_percent;  // Whole machine, 0-100.
	std::optional<uint32_t>  thread_count;
	std::vector<ThreadUsage> busiest_threads; // Busiest first.
	std::optional<double>    context_switches_per_s;
	std::optional<double>    page_faults_per_s;
	std::optional<double>    page_ins_per_s; // Faults that read from disk.
	ThermalPressure          thermal_pressure = ThermalPressure::Unknown;

	// Emulator process memory.
	std::optional<uint64_t> process_memory; // Physical footprint / resident set.
	std::optional<uint64_t> process_resident;
	std::optional<uint64_t> process_compressed; // Compressed or swapped out.
	std::optional<uint64_t> process_file_backed;
	std::optional<uint64_t> process_virtual; // Reserved address space.

	// System memory.
	std::optional<uint64_t> system_memory_used;
	std::optional<uint64_t> system_memory_total;
	std::optional<uint64_t> system_wired;
	std::optional<uint64_t> system_compressed;
	std::optional<uint64_t> system_cached; // File cache, reclaimable.
	std::optional<uint64_t> system_free;
	std::optional<uint64_t> swap_used;
	std::optional<uint64_t> swap_total;
	MemoryPressure          memory_pressure = MemoryPressure::Unknown;
	std::optional<double>   memory_stall_percent; // Share of the last 10 s a task waited on memory (Linux).

	// Disk I/O of the emulator process.
	std::optional<double> disk_read_per_s;
	std::optional<double> disk_write_per_s;

	// GPU, whole device (macOS IOAccelerator).
	std::string             gpu_model;
	std::optional<uint32_t> gpu_cores;
	std::optional<double>   gpu_percent;
	std::optional<double>   gpu_renderer_percent;
	std::optional<double>   gpu_tiler_percent;
	std::optional<uint64_t> gpu_memory_in_use; // System memory the GPU driver has in use.
	std::optional<uint64_t> gpu_memory_allocated;
	std::optional<uint64_t> gpu_recoveries; // GPU resets since boot.
	std::optional<double>   gpu_temp_c;     // amdgpu / bc250_vrm on Linux (sanitized).
	std::optional<double>   gpu_clock_mhz;  // Only set when reliable (rejects Cyan Skillfish raw SMU glitches).
	std::optional<double>   gpu_power_w;
	// Extended BC-250 truthful hardware telemetry (missing/unreliable sensors remain std::nullopt).
	std::optional<double>   cpu_clock_avg_mhz;
	std::optional<double>   cpu_clock_min_mhz;
	std::optional<double>   cpu_clock_max_mhz;
	std::optional<double>   cpu_limit_min_mhz;
	std::optional<double>   cpu_limit_max_mhz;
	std::optional<double>   cpu_bios_limit_mhz;
	std::string             cpu_governor;
	std::optional<uint64_t> cpu_throttle_events;
	bool                    gpu_clock_unreliable = false;
	std::optional<uint32_t> gpu_od_min_mhz;
	std::optional<uint32_t> gpu_od_max_mhz;
	std::optional<double>   gpu_voltage_mv;
	std::optional<double>   cpu_voltage_mv;
	std::optional<double>   cpu_power_w;
	std::optional<double>   gpu_vrm_temp_c;
	std::optional<double>   cpu_vrm_temp_c;
	std::string             fan_name;
	std::optional<uint32_t> fan_rpm;
	std::optional<uint64_t> vram_used;
	std::optional<uint64_t> vram_total;
	std::optional<uint64_t> gtt_used;
	std::optional<uint64_t> gtt_total;
	std::string             zswap_enabled;
	std::string             zswap_shrinker;
	bool                    throttling_active = false;
	std::string             throttling_note;
};

struct Bc250GovernorState {
	bool                    available        = false;
	bool                    can_control      = false;
	std::string             source           = "Unavailable";
	std::optional<bool>     perf_mode;
	std::optional<uint32_t> allowed_min_mhz;
	std::optional<uint32_t> allowed_max_mhz;
	std::optional<uint32_t> initial_min_mhz;
	std::optional<uint32_t> initial_max_mhz;
	std::optional<uint32_t> current_min_mhz;
	std::optional<uint32_t> current_max_mhz;
	std::optional<uint32_t> temp_throttling_c;
	std::optional<uint32_t> temp_recovery_c;
	std::string             note;
};

// Read-only D-Bus query (falls back to config.toml if daemon is unreachable).
[[nodiscard]] Bc250GovernorState QueryBc250GovernorState();
// Bounded controls: refused unless KYTYPS5_GOVERNOR_CONTROL=1 and within Allowed bounds.
[[nodiscard]] bool SetBc250GovernorPerfMode(bool enabled, std::string* message = nullptr);
[[nodiscard]] bool RestoreBc250GovernorInitial(std::string* message = nullptr);

// May block for a few milliseconds (thread enumeration, OS registry reads), so call it off the
// render thread. The first sample has no rates.
class HostStatsSampler final {
public:
	HostStatsSampler();
	~HostStatsSampler();
	HostStatsSampler(const HostStatsSampler&)            = delete;
	HostStatsSampler& operator=(const HostStatsSampler&) = delete;

	[[nodiscard]] HostStats Sample();

	// The GPU's busy share (Linux, AMD) is sampled by a thread of its own only while it is wanted.
	void SetGpuLoadWanted(bool wanted);

private:
	struct Impl;
	std::unique_ptr<Impl> m_impl;
};

} // namespace Common

#endif /* KYTY_COMMON_HOST_STATS_H_ */

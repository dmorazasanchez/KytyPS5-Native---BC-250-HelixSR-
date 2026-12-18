#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_PERFORMANCEOVERLAY_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_PERFORMANCEOVERLAY_H_

#include "graphics/host_gpu/vulkanCommon.h"

#include <cstddef>
#include <cstdint>
#include <optional>

namespace Libs::Graphics {

struct GraphicContext;

struct FramePercentiles {
	double p50_ms = 0.0;
	double p95_ms = 0.0;
	double p99_ms = 0.0;
	double max_ms = 0.0;
};

struct MeasuredGpuTimings {
	std::optional<double> helix_hlx_ms;
	std::optional<double> helix_total_ms;
	std::optional<double> fg_total_ms;
	std::optional<double> fg_oflow_ms;
	std::optional<double> fg_interp_ms;
};

// Pure helper for deterministic p50/p95/p99 calculation (also unit-tested).
[[nodiscard]] FramePercentiles ComputeFramePercentiles(const float* samples_ms, size_t count) noexcept;

// Called for each main-bus guest flip (rendered cadence), with the guest's video-out size.
void PerformanceOverlayRecordFlip(uint32_t guest_width, uint32_t guest_height) noexcept;
// Called for each swapchain display present (real or frame-generated) to distinguish Rendered vs Displayed FPS.
void PerformanceOverlayRecordDisplayPresent(bool generated) noexcept;
// Measured GPU timestamps published from existing HelixSR helper Done wire reply & opt-in FrameGen query pool.
void PerformanceOverlayRecordHelixGpuMs(float hlx_ms, float total_ms) noexcept;
void PerformanceOverlayRecordFrameGenGpuMs(float total_ms, float oflow_ms, float interp_ms) noexcept;
[[nodiscard]] MeasuredGpuTimings PerformanceOverlayMeasuredGpuTimings() noexcept;

[[nodiscard]] bool PerformanceOverlayEnabled() noexcept;
void               TogglePerformanceOverlay() noexcept;
// Switches between the compact and the detailed panel, showing the panel if it was hidden.
void TogglePerformanceOverlayDetails() noexcept;

// Opt-in low-overhead 1 Hz CSV telemetry recording (off by default unless KYTY_TELEMETRY_LOG is set or toggled).
[[nodiscard]] bool PerformanceOverlayTelemetryActive() noexcept;
void               SetPerformanceOverlayTelemetryEnabled(bool enabled) noexcept;

// 0 hidden, 1 FPS and the graph, 2 compact, 3 detailed, 4 the machine: cores, temperatures, GPU
// (the game menu's monitoring switch).
[[nodiscard]] int PerformanceOverlayMode() noexcept;
void              SetPerformanceOverlayMode(int mode) noexcept;

// Changes when the panel needs a repaint without a guest flip (toggled, or the guest stalled).
[[nodiscard]] uint64_t PerformanceOverlayRevision() noexcept;

// Advances opt-in 1 Hz CSV telemetry without drawing any ImGui overlay when visual overlay is off.
void PerformanceOverlayTickTelemetry(const GraphicContext& graphics);

// Must run between ImGui::NewFrame() and ImGui::Render(), on the present thread while the
// graphics subsystem is alive. Draws in the top-right corner and returns the panel's bottom
// edge, or 0 when hidden.
float DrawPerformanceOverlay(const GraphicContext& graphics, vk::Extent2D extent);

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_PERFORMANCEOVERLAY_H_

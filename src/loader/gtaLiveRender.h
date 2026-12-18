#pragma once
// Live render resolution for GTA VI (PPSA38500 01.002.001), session-only and opt-in (KYTY_GTA_LIVE_RENDER=1).
// The loader's flip hook (gtaRenderScaleProbe.h) owns the guest side: the exact preset scale and the title's own
// render-thread reset, which re-creates every render-size target. The native upscaler orchestrates around it
// (a running Helix helper is drained and retired first, then restarted at the new size) and confirms the result
// against the GPU TAA descriptors. Only atomics here: both sides include it.
#include <atomic>
#include <cstdint>

namespace GtaLiveRender {
inline constexpr char kSelfSha256[] = "f32c890c6adfd788ef3ec01035498dc3a3f4c6d4a93098e321091de68c078772";
enum class Engine : int {
    Unavailable = 0, // not installed or a verified site did not match
    Idle,            // ready for a request
    Resetting,       // scale set and the title's reset flag raised; waiting for its render thread
    Rejected,        // the last request was refused before touching the title (see reject)
    TimedOut,        // the title has not confirmed the reset; live changes are disabled
};
struct Shared {
    std::atomic<int>      engine {0};      // Engine
    std::atomic<uint32_t> max_h {0};       // largest height the title's render-target pool holds (see Install)
    std::atomic<uint32_t> request_h {0};   // written by the orchestrator, taken by the executor (0: none)
    std::atomic<uint32_t> engine_w {0}, engine_h {0}; // the title's cached render size (startup, then each reset)
    std::atomic<uint32_t> output_size {0}; // (w << 16) | h from the engine's final output size
    std::atomic<uint64_t> replies {0};     // published after the result and size for each completed request
    std::atomic<int>      reject {0};      // RejectReason of the last refused request
};
enum class RejectReason : int { None = 0, NotPreset, PoolCapacity, NotReady, ResetPending, CallbacksMissing, OutputChanged };
inline const char* RejectText(int r) {
    switch (static_cast<RejectReason>(r)) {
    case RejectReason::NotPreset: return "not one of the live presets";
    case RejectReason::PoolCapacity: return "exceeds the title's render-target pool";
    case RejectReason::NotReady: return "the title's renderer is not ready";
    case RejectReason::ResetPending: return "the title already has a reset pending";
    case RejectReason::CallbacksMissing: return "the title's resize callbacks are not registered";
    case RejectReason::OutputChanged: return "the title's output is no longer 4K";
    default: return "";
    }
}
inline Shared g;
} // namespace GtaLiveRender

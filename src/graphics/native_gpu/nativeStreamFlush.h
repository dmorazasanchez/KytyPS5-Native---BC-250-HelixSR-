#ifndef EMULATOR_SRC_GRAPHICS_NATIVE_GPU_NATIVESTREAMFLUSH_H_
#define EMULATOR_SRC_GRAPHICS_NATIVE_GPU_NATIVESTREAMFLUSH_H_

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Libs::Graphics::NativeGpu {

inline constexpr uint32_t kStreamTramps = 60;

// Both normal publication and watchdog termination must wait for the PFP
// to leave the previous occupant of this trampoline.
constexpr bool StreamTrampolineFree(uint32_t n, uint32_t done) {
	return n <= kStreamTramps || static_cast<int32_t>(done - (n - kStreamTramps)) >= 0;
}

inline void AppendStreamDone(std::vector<uint32_t>& ib, uint64_t address, uint32_t n) {
	// WRITE_DATA, memory, PFP. This retires trampoline bytes, never resources or fences.
	ib.insert(ib.end(), {0xc0033700u, (5u << 8u) | (1u << 30u), static_cast<uint32_t>(address),
	                     static_cast<uint32_t>(address >> 32u), n});
}

// Separate scratch word immediately before WAIT_REG_MEM, same PFP write
// encoding as the trampoline marker. This one cannot release anything.
inline void AppendStreamDryMarker(std::vector<uint32_t>& ib, bool enabled, uint64_t address, uint32_t n) {
	if (enabled) AppendStreamDone(ib, address, n);
}

// A bare terminator has only CONTEXT_CONTROL and padding. No continuation
// writes done for it. The next head on this same gfx ring has necessarily
// left it behind. Mark that fact *before* waiting for n, or after 60 such
// closes the CPU can't publish n and the PFP can't reach the next marker.
inline void AppendStreamHeadProgress(std::vector<uint32_t>& ib, uint64_t address, uint32_t n, bool after_terminator) {
	if (after_terminator) AppendStreamDone(ib, address, n - 1u);
}

// Only restart a live, non-final DCB whose CP state can be restored by
// SubmitBufferLocked. A gated boundary must end its own submission.
constexpr bool CanRehead(bool enabled, bool load, bool closing, bool held, bool stopping, bool empty) {
	return enabled && load && !closing && !held && !stopping && !empty;
}

// Only the IB bytes of a chained continuation. The PFP writes done at
// the START of a chunk. Equality still owns the slot. Never infer progress
// across counter wrap, a different CS, or beyond the last published chunk.
constexpr bool StreamIbConsumed(uint64_t owner, uint64_t head, uint32_t chunk, uint32_t done, uint32_t pending) {
	return owner != 0 && owner == head && chunk != 0 && chunk < done && done < pending;
}

struct StreamVmSnapshot {
	uint64_t changes, issued, handles, deferred;
	bool operator==(const StreamVmSnapshot&) const = default;
};

// A pending CS dependency, a changed residency list or a racing mapping
// publication is never satisfied by a TLB invalidate. Require gfx VMID
// evidence and kernel credit in addition to the successful ioctl.
constexpr bool StreamFlushCovered(StreamVmSnapshot before, StreamVmSnapshot after, int rc, uint64_t flags) {
	return before == after && rc == 0 && (flags & 0xffffu) && (flags & (1ull << 62));
}

enum class StreamContAction {
	Skip,
	EmitClosingChunk,
	BreakInFence,
	BreakVa,
	BreakAge,
	BreakHandles,
	NormalChunk,
};

struct StreamContInputs {
	bool batch_empty     = false;
	bool closing         = false;
	bool aged            = false;
	bool in_fence        = false;
	bool va_stale        = false;
	bool handles_changed = false;
};

// Decide how Shadow::StreamFlushLocked handles a StreamState::Cont flush.
// When batch is empty and the stream is closing or aged, emit an explicit closing
// chunk (AppendStreamDone + CP shadowing off) instead of a va=0 trampoline close,
// so kStreamDoneOffset advances to kStreamFlagOffset and the watchdog sees stream_parked.
inline StreamContAction DecideStreamContFlush(const StreamContInputs& in) {
	if (in.batch_empty) {
		if (!in.closing && !in.aged) {
			return StreamContAction::Skip;
		}
		return StreamContAction::EmitClosingChunk;
	}
	if (in.in_fence) {
		return StreamContAction::BreakInFence;
	}
	if (in.va_stale) {
		return StreamContAction::BreakVa;
	}
	if (in.aged && !in.closing) {
		return StreamContAction::BreakAge;
	}
	if (in.handles_changed) {
		return StreamContAction::BreakHandles;
	}
	return StreamContAction::NormalChunk;
}

// Why a stream ended with a bare terminator (no chunk, so no done marker of its own). Diagnostic only: the
// trampoline-wait report and the stop summary say which breaks made up a run of bare closes.
enum class StreamClose : uint8_t { Other, InFence, Va, Age, Handles, NoSlot, WaitIdle, EndOpen, BlockingWait, Count };

inline constexpr const char* kStreamCloseNames[] = {"other",   "in-fence",  "va",       "age",          "handles",
                                                    "no-slot", "wait-idle", "end-open", "blocking-wait"};
static_assert(sizeof(kStreamCloseNames) / sizeof(kStreamCloseNames[0]) == static_cast<size_t>(StreamClose::Count));

constexpr StreamClose StreamCloseOf(StreamContAction action) {
	switch (action) {
		case StreamContAction::BreakInFence: return StreamClose::InFence;
		case StreamContAction::BreakVa: return StreamClose::Va;
		case StreamContAction::BreakAge: return StreamClose::Age;
		case StreamContAction::BreakHandles: return StreamClose::Handles;
		default: return StreamClose::Other;
	}
}

} // namespace Libs::Graphics::NativeGpu

#endif // EMULATOR_SRC_GRAPHICS_NATIVE_GPU_NATIVESTREAMFLUSH_H_

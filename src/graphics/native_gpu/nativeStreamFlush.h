#ifndef EMULATOR_SRC_GRAPHICS_NATIVE_GPU_NATIVESTREAMFLUSH_H_
#define EMULATOR_SRC_GRAPHICS_NATIVE_GPU_NATIVESTREAMFLUSH_H_

#include <cstdint>
#include <vector>

namespace Libs::Graphics::NativeGpu {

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
// chunk (AppendStreamDoneLocked + CP shadowing off) instead of a va=0 trampoline close,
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

// The first packet of chunk `n` in a stream (WRITE_DATA from the PFP): the CP notes that it has left trampoline `n` behind.
inline void AppendStreamDone(std::vector<uint32_t>& ib, uint64_t address, uint32_t n) {
	ib.push_back(0xc0033700u);              // PKT3 WRITE_DATA, 4 dwords of body
	ib.push_back((5u << 8u) | (1u << 30u)); // memory, PFP
	ib.push_back(static_cast<uint32_t>(address));
	ib.push_back(static_cast<uint32_t>(address >> 32u));
	ib.push_back(n);
}

// A bare close (every chain break: DecideStreamContFlush's Break actions, no free slot) has no chunk to note that its
// trampoline is left behind. The next head runs on the same gfx ring, so by then it is: the head notes it *before* it
// waits for `n`. Without that, after 60 bare closes in a row the worker waited for the CP to free trampoline n - 60 and
// the CP for the worker to publish n (Dec 17 2026, a gfx ring reset during play).
inline void AppendStreamHeadProgress(std::vector<uint32_t>& ib, uint64_t address, uint32_t n, bool after_bare_close) {
	if (after_bare_close) AppendStreamDone(ib, address, n - 1u);
}

// Whether trampoline `n` of `tramps` may be written again: the CP is past the chunk that last used it.
constexpr bool StreamTrampolineFree(uint32_t n, uint32_t done, uint32_t tramps) {
	return n <= tramps || static_cast<int32_t>(done - (n - tramps)) >= 0;
}

} // namespace Libs::Graphics::NativeGpu

#endif // EMULATOR_SRC_GRAPHICS_NATIVE_GPU_NATIVESTREAMFLUSH_H_

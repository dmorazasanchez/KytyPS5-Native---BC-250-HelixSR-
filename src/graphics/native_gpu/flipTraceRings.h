#ifndef EMULATOR_SRC_GRAPHICS_NATIVE_GPU_FLIPTRACERINGS_H_
#define EMULATOR_SRC_GRAPHICS_NATIVE_GPU_FLIPTRACERINGS_H_

#include <cstddef>
#include <cstdint>
#include <vector>

// KYTY_NATIVE_GPU_FLIP_TRACE=gpu bookkeeping (nativeShadow.cpp FlipTrace), kept apart so it can be tested. Trace only:
// nothing here touches the GPU or the command stream.
namespace Libs::Graphics::NativeGpu::FlipTraceRings {

// The last writer of each label address, direct-mapped (Etisare 87276072): 2^kBits slots, allocated on the first
// Note. A new address overwrites whatever shared its slot; Find compares the stored address, so a missing or
// overwritten entry reads as "no writer seen", as one dropped by a clear would. Bounded, no allocation per label and
// no bulk free: the unordered_map this replaces was cleared at 262,144 entries, and freeing them node by node stalled
// the submitting thread 20-40 ms every few seconds (upstream's Saros measurement), a long frame in every trace.
template <typename Writer, uint32_t kBits = 18>
class LabelWriterTable {
public:
	static constexpr size_t kSlots = size_t {1} << kBits;

	void Note(uint64_t addr, const Writer& w) {
		if (m_slots.empty()) {
			m_slots.resize(kSlots);
		}
		Slot& s = m_slots[Index(addr)];
		s.addr  = addr;
		s.used  = true;
		s.w     = w;
	}
	[[nodiscard]] const Writer* Find(uint64_t addr) const {
		if (m_slots.empty()) {
			return nullptr;
		}
		const Slot& s = m_slots[Index(addr)];
		return s.used && s.addr == addr ? &s.w : nullptr;
	}
	[[nodiscard]] bool Allocated() const { return !m_slots.empty(); }
	[[nodiscard]] static size_t Index(uint64_t addr) {
		return static_cast<size_t>(((addr >> 2u) * 0x9E3779B97F4A7C15ull) >> (64u - kBits));
	}

private:
	struct Slot {
		uint64_t addr = 0;
		Writer   w {};
		bool     used = false;
	};
	std::vector<Slot> m_slots;
};

// GPU clock pair rings (Etisare 9852f531). A reader at index `from` of a ring of `pairs` entries whose writer is at
// `next`: entries already overwritten before they were read are skipped.
[[nodiscard]] constexpr uint64_t FirstReadable(uint64_t from, uint64_t next, uint64_t pairs) {
	return next - from > pairs ? next - pairs : from;
}
// An unfinished pair (end clock not written yet) is waited for while it is within half the ring of the newest index.
// The old margin of 64 read a translator running a frame ahead (Saros: 78-96 gfx buffers a frame in flight) as done,
// zeroed its clocks and lost whole stretches of buffers.
[[nodiscard]] constexpr bool StillInFlight(bool unfinished, uint64_t from, uint64_t next, uint64_t pairs) {
	return unfinished && next - from < pairs / 2;
}

} // namespace Libs::Graphics::NativeGpu::FlipTraceRings

#endif // EMULATOR_SRC_GRAPHICS_NATIVE_GPU_FLIPTRACERINGS_H_

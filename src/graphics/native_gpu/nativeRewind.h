#pragma once

#include <atomic>
#include <cstdint>

namespace Libs::Graphics::NativeGpu {

// KYTY_NATIVE_GPU_REWIND_WAKE=1 (opt-in): AGC's REWIND setter wakes the graphics worker held at that packet
// (Superkeka 77c6e3d54/8bdeda063). One graphics worker owns the registration. A match is only a hint, including
// when the guest clears a packet again or reuses its address before notification.
class RewindWake {
public:
	// The fence orders the registration before the worker's acquire load of the valid bit (Valid), pairing with
	// Patch's seq_cst read-modify-write and load: either the worker sees the bit or the setter sees the packet.
	void Arm(const uint32_t* packet) {
		m_packet.store(packet, std::memory_order_seq_cst);
		std::atomic_thread_fence(std::memory_order_seq_cst);
	}
	void Clear() { m_packet.store(nullptr, std::memory_order_release); }

	static bool Valid(const uint32_t* packet) {
		return (std::atomic_ref<const uint32_t>(packet[1]).load(std::memory_order_acquire) & kValid) != 0;
	}

	// Preserve the AGC low-bit convention and the other 31 control bits.
	// Ordering both publication and registration prevents a simultaneous arm
	// and set from each missing the other before the worker's pre-sleep check.
	bool Patch(uint32_t* packet, uint8_t state) {
		std::atomic_ref<uint32_t> control(packet[1]);
		if ((state & 1u) == 0) {
			control.fetch_and(~kValid, std::memory_order_release);
			return false;
		}
		control.fetch_or(kValid, std::memory_order_seq_cst);
		return m_packet.load(std::memory_order_seq_cst) == packet;
	}

private:
	static constexpr uint32_t kValid = 0x80000000u;
	std::atomic<const uint32_t*> m_packet {nullptr};
};

} // namespace Libs::Graphics::NativeGpu

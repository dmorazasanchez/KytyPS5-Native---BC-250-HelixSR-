#pragma once

#include "graphics/native_gpu/upscaler/pssrLive.h"
#include <cstdint>

namespace NativeUpscaler {
struct PssrProof {
	uint64_t id;
	PssrLive::Choice choice;
	bool camera, rgb;
	int guides;
	bool sampled;
};

// The live output EOP owns guide completion. A PREP may borrow only
// the send, never a guide or the right to publish it to the presenter.
struct PssrFgOffer {
	static constexpr PssrLive::Choice target {1080, true, true, 1440};
	int set = -1;
	uint64_t generation = 0;

	static PssrFgOffer Match(uint64_t id, int set, uint64_t reader, const PssrProof& proof,
	                         uint64_t guide_id, uint64_t generation) {
		if (!id || id != reader || id != proof.id || id != guide_id || set < 0 || set != proof.guides ||
		    !proof.camera || proof.sampled || proof.choice != target || !generation) return {};
		return {set, generation};
	}

	bool Current(const PssrLive::Transaction& tx, uint64_t current, int state, uint32_t lines, uint32_t presenter) const {
		return generation && generation == current && state == 1 && lines == target.fg_lines &&
		       presenter == lines && tx.phase == PssrLive::Phase::Idle && tx.committed == target;
	}
};

// Owned by the work queue mutex. A PREP only lends its next send to the
// tracker while the worker is idle. Any intervening work revokes the loan.
class PssrGo {
public:
	void Arm(uint64_t id, int fd, PssrFgOffer fg = {}) {
		m_fg = fg;
		m_id = id;
		m_fd = fd;
	}
	void Clear() { m_id = 0; m_fg = {}; }
	PssrFgOffer Fg() const { return m_fg; }

	template<class Send>
	bool Complete(uint64_t id, bool reached, int fd, bool eligible, Send send) {
		const bool match = reached && eligible && id != 0 && id == m_id && fd >= 0 && fd == m_fd;
		Clear();
		return match && send(fd);
	}

private:
	PssrFgOffer m_fg;
	uint64_t m_id = 0;
	int      m_fd = -1;
};
} // namespace NativeUpscaler

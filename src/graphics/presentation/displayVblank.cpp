#include "graphics/presentation/displayVblank.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#if defined(__linux__)
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace Libs::VideoOut::DisplayVblank {

Settings SettingsFrom(const char* follow, const char* lead_ms) {
	Settings   s;
	const auto set = [](const char* v) { return v != nullptr && v[0] != '\0'; };
	if (set(lead_ms)) {
		s.lead = std::clamp(std::atof(lead_ms), 0.0, 100.0) * 1e-3;
	}
	s.follow = s.lead > 0 && !(set(follow) && follow[0] == '0');
	return s;
}

Settings Chosen() {
	static const Settings settings = SettingsFrom(std::getenv("KYTY_VBLANK_FOLLOW"), std::getenv("KYTY_VBLANK_LEAD_MS"));
	return settings;
}

#if defined(__linux__)

namespace {

// Five seconds, with one reading a vblank: when a controller has said nothing for so long another one may drive the display now; and as long from one search
// to the next while there is none, for the display may only be off.
constexpr int kReadings = 300;

bool Sequence(int card, uint32_t crtc, drm_crtc_get_sequence* seq) {
	*seq         = {};
	seq->crtc_id = crtc;
	return ::ioctl(card, DRM_IOCTL_CRTC_GET_SEQUENCE, seq) == 0 && seq->active != 0 && seq->sequence_ns != 0;
}

// The display controller that drives the screen: the first active CRTC of a DRM card. Its vblank counter
// and the time of its last vblank are readable without being the DRM master.
bool Find(int* fd, uint32_t* id, int* number) {
	for (int card = 0; card < 4; card++) {
		const int c = ::open(("/dev/dri/card" + std::to_string(card)).c_str(), O_RDWR | O_CLOEXEC);
		if (c < 0) {
			continue;
		}
		// (Whoever opens a card that has no master, as while the session is switched, is made its master; the compositor could not come back then.)
		(void)::ioctl(c, DRM_IOCTL_DROP_MASTER, 0);
		uint32_t          crtcs[16] = {};
		drm_mode_card_res res {};
		res.crtc_id_ptr = reinterpret_cast<uintptr_t>(crtcs);
		res.count_crtcs = 16;
		if (::ioctl(c, DRM_IOCTL_MODE_GETRESOURCES, &res) == 0) {
			for (uint32_t i = 0; i < res.count_crtcs && i < 16; i++) {
				if (drm_crtc_get_sequence seq {}; Sequence(c, crtcs[i], &seq)) {
					*fd     = c;
					*id     = crtcs[i];
					*number = card;
					return true;
				}
			}
		}
		::close(c);
	}
	return false;
}

// Used by the vblank thread only.
struct Crtc {
	int      fd       = -1;
	uint32_t id       = 0;
	int      rests    = 0; // readings until the next search
	uint64_t base_seq = 0; // the reading the period is measured from
	uint64_t base_ns  = 0;
	double   period   = 0;

	void Search() {
		if (rests > 0) {
			rests--;
			return;
		}
		rests    = kReadings;
		int card = 0;
		if (Find(&fd, &id, &card) && Chosen().follow) {
			std::fprintf(stderr, "video out: the vblank timer follows the display (card%d, CRTC %u), %.1f ms ahead of its vblank\n", card, id,
			             Chosen().lead * 1e3);
		}
	}
};

// What the connected display says of itself.
uint32_t LowestVrrHzOfDisplay() {
	std::error_code error;
	for (const auto& connector: std::filesystem::directory_iterator("/sys/class/drm", error)) {
		std::string enabled;
		std::ifstream(connector.path() / "enabled") >> enabled;
		std::ifstream file(connector.path() / "edid", std::ios::binary);
		if (enabled != "enabled" || !file) {
			continue;
		}
		const std::vector<char> data {std::istreambuf_iterator<char>(file), {}};
		if (const uint32_t hz = LowestVrrHz({reinterpret_cast<const uint8_t*>(data.data()), data.size()}); hz != 0) {
			return hz;
		}
	}
	return 0;
}

} // namespace

bool Read(Reading* out) {
	static Crtc crtc;
	static int  lost = 0; // readings in a row
	if (crtc.fd < 0) {
		crtc.Search();
		if (crtc.fd < 0) {
			return false;
		}
	}
	drm_crtc_get_sequence seq {};
	if (Sequence(crtc.fd, crtc.id, &seq)) {
		lost = 0;
	} else {
		if (++lost == kReadings) {
			::close(crtc.fd);
			crtc = {};
			lost = 0;
		}
		crtc.base_seq = 0; // the display is off or its mode is changing: measure again once it is back
		crtc.period   = 0;
		return false;
	}
	// The period over up to ten seconds of vblanks; a jump of the counter or the clock starts it over.
	const uint64_t vblanks = seq.sequence - crtc.base_seq;
	if (crtc.base_seq == 0 || seq.sequence < crtc.base_seq || static_cast<uint64_t>(seq.sequence_ns) <= crtc.base_ns) {
		crtc.base_seq = seq.sequence;
		crtc.base_ns  = static_cast<uint64_t>(seq.sequence_ns);
	} else if (vblanks >= 4) {
		const double period = static_cast<double>(static_cast<uint64_t>(seq.sequence_ns) - crtc.base_ns) * 1e-9 / static_cast<double>(vblanks);
		if (period < 1.0 / 500.0 || period > 1.0 / 20.0) {
			crtc.base_seq = 0;
			crtc.period   = 0;
			return false;
		}
		crtc.period = period;
		if (vblanks >= 600) {
			crtc.base_seq = seq.sequence;
			crtc.base_ns  = static_cast<uint64_t>(seq.sequence_ns);
		}
	}
	if (crtc.period <= 0) {
		return false;
	}
	out->vblank = static_cast<double>(seq.sequence_ns) * 1e-9;
	out->period = crtc.period;
	return true;
}

Controller::~Controller() {
	if (m_fd >= 0) {
		::close(m_fd);
	}
}

bool Controller::Last(Vblank* out) {
	if (m_rests > 0) {
		m_rests--;
	} else {
		// The mode, now and then: another one may be set meanwhile.
		int card = 0;
		m_rests  = kReadings;
		if (m_fd < 0 && Find(&m_fd, &m_crtc, &card)) {
			const uint32_t lowest = LowestVrrHzOfDisplay();
			m_longest             = 1'000'000'000 / static_cast<int64_t>(lowest != 0 ? lowest : 48);
		}
		drm_mode_crtc mode {};
		mode.crtc_id = m_crtc;
		if (m_fd >= 0 && ::ioctl(m_fd, DRM_IOCTL_MODE_GETCRTC, &mode) == 0 && mode.mode_valid != 0 && mode.mode.clock != 0) {
			m_period = static_cast<int64_t>(mode.mode.htotal) * mode.mode.vtotal * 1'000'000 / mode.mode.clock;
		}
	}
	drm_crtc_get_sequence seq {};
	if (m_fd < 0 || !Sequence(m_fd, m_crtc, &seq)) {
		if (m_fd >= 0 && ++m_lost == kReadings) {
			::close(m_fd);
			m_fd   = -1;
			m_lost = 0;
		}
		return false;
	}
	m_lost = 0;
	*out   = {seq.sequence, seq.sequence_ns};
	return true;
}

#else

bool Read(Reading*) {
	return false;
}

Controller::~Controller() = default;
bool Controller::Last(Vblank*) {
	return false;
}

#endif

// An EDID is blocks of 128 bytes: the base one, then extensions. A CTA one (2) has data blocks from its fourth byte on, up to the offset in its third; each
// begins with a byte of its kind (the upper 3 bits, 3: a vendor's, whose first three bytes are the vendor) and its length.
uint32_t LowestVrrHz(std::span<const uint8_t> edid) {
	uint32_t lowest = 0;
	for (size_t block = 128; block + 128 <= edid.size(); block += 128) {
		const auto b = edid.subspan(block, 128);
		if (b[0] != 2) {
			continue;
		}
		const size_t end = std::min<size_t>(b[2], 127);
		for (size_t at = 4; at < end;) {
			const size_t length = b[at] & 31u;
			const auto   d      = b.subspan(at + 1, std::min(length, end - at - 1));
			const auto   vendor = d.size() >= 3 && (b[at] >> 5u) == 3 ? d[0] | d[1] << 8u | d[2] << 16u : 0;
			if (vendor == 0xc45dd8 && d.size() > 8) { // HDMI Forum
				lowest = std::max<uint32_t>(lowest, d[8] & 63u);
			} else if (vendor == 0x00001a && d.size() > 5) { // AMD
				lowest = std::max<uint32_t>(lowest, d[5]);
			}
			at += 1 + length;
		}
	}
	// A monitor without either: the range in the base block's descriptors.
	for (size_t at = 54; lowest == 0 && edid.size() >= 128 && at < 126; at += 18) {
		if (edid[at] == 0 && edid[at + 1] == 0 && edid[at + 3] == 0xfd) {
			lowest = edid[at + 5] + ((edid[at + 4] & 3u) == 3 ? 255u : 0u);
		}
	}
	return lowest;
}

} // namespace Libs::VideoOut::DisplayVblank

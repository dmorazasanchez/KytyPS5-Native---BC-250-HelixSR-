// Frame generation's pictures at the display. When as many come as it has refreshes, some that once were ahead (it was set up anew, or missed a refresh) stay
// ahead for good, and all that follow are seen that much later. One that is passed over ends it.
#pragma once
#include <algorithm>
#include <cstdint>

namespace Libs::Graphics {

class StandingLine {
public:
	// A picture appeared `waited` after it was there and done. With nothing ahead of it that is a refresh at most, and hardly anything at a display that
	// `follows` the pictures. Nanoseconds.
	void Appeared(int64_t waited, int64_t refresh, bool follows) {
		if (waited > (follows ? refresh * 3 / 4 : refresh + kBeside)) {
			m_waited++;
		} else {
			m_waited   = 0;
			m_patience = kPatience;
		}
	}
	// Whether one is to be passed over, asked when another comes. Where that does not help, because more come than there are refreshes for or because it is not a
	// line that they wait for, it is twice as long to the next time.
	[[nodiscard]] bool TooLong() {
		if (m_waited < m_patience) {
			return false;
		}
		m_waited   = 0;
		m_patience = std::min(2 * m_patience, kMost);
		return true;
	}

private:
	static constexpr int64_t kBeside   = 500'000;
	static constexpr int     kPatience = 15; // pictures: a quarter of a second at 60
	static constexpr int     kMost     = kPatience << 10;

	int m_waited   = 0; // pictures in a row that did for longer
	int m_patience = kPatience;
};

} // namespace Libs::Graphics

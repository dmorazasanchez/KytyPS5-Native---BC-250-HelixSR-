#include "common/amprWake.h"
#include <cassert>
#include <thread>

int main() {
	Common::AmprWake wake;
	Common::AmprSignal apr;
	wake.Attach(false, apr);
	assert(!wake.PokeOther(false, true));
	assert(!wake.PokeOther(true, false));
	assert(wake.PokeOther(true, true) && apr.events == 1);
	std::atomic<bool> stop {false};
	std::atomic<unsigned> sent {0};
	auto poke = [&] {
		while (!stop.load()) {
			if (wake.PokeOther(false, true)) ++sent;
			wake.PokeOther(true, true);
		}
	};
	std::jthread a(poke), b(poke);
	for (int i = 0; i < 1000; ++i) {
		Common::AmprSignal amm;
		wake.Attach(true, amm);
		if (!i) while (!sent.load()) std::this_thread::yield();
		assert(wake.PokeOther(false, true));
		wake.Detach(true);
		const auto n = amm.events.load();
		assert(n && !wake.PokeOther(false, true) && n == amm.events);
	}
	wake.Detach(false);
	stop = true;
}

#ifndef GRAPHICS_NATIVE_GPU_HOSTCALLTIMES_H_
#define GRAPHICS_NATIVE_GPU_HOSTCALLTIMES_H_

#include <cstdint>
#include <ctime>
#include <cstdlib>

namespace Libs::Graphics::NativeGpu {

// KYTY_AMM_STATS=1: what the calling thread spent in GemBacking's host calls (seconds, calls), read by the AMM stats.
struct HostCallTimes {
	enum Kind { GemVa, VaWait, OtherIoctl, Mmap, Mremap, Munmap, Count };
	double   s[Count] {};
	uint64_t n[Count] {};
};
inline thread_local HostCallTimes t_host_calls;

inline double HostCallNow() {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
}

struct HostCallTimer {
	HostCallTimes::Kind kind;
	static bool Enabled() {
        static const bool on = [] {
            const char* v = std::getenv("KYTY_AMM_STATS");
            return v != nullptr && v[0] == '1';
        }();
        return on;
    }
    double t0 = Enabled() ? HostCallNow() : 0.0;
	~HostCallTimer() {
        if (!Enabled()) return;
		t_host_calls.s[kind] += HostCallNow() - t0;
		t_host_calls.n[kind]++;
	}
};

} // namespace Libs::Graphics::NativeGpu

#endif // GRAPHICS_NATIVE_GPU_HOSTCALLTIMES_H_

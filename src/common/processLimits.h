#ifndef COMMON_PROCESSLIMITS_H_
#define COMMON_PROCESSLIMITS_H_

#include "common/common.h"

#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
#include <cstdio>
#include <sys/resource.h>
#endif

namespace Common::Process {

// CPU-time limits this process may have been started with (by a launcher that caps what it starts, `prlimit`, a
// systemd unit's LimitCPU= / LimitRTTIME=). The kernel sends SIGXCPU at the soft limit, which ends the process with
// "CPU time limit exceeded (core dumped)", and SIGKILL at the hard one. An emulator that keeps several CPUs busy uses
// up an RLIMIT_CPU of minutes in seconds, and a real-time thread that keeps its CPU busy hits RLIMIT_RTTIME.
//
// LiftCpuLimits(), once, at startup and before any thread goes real-time: raises both to unlimited, or, where the hard
// limit is fixed (unlimited needs CAP_SYS_RESOURCE), the soft one up to the hard one, and logs one line for each limit
// that stays. True when RLIMIT_RTTIME is unlimited, so real-time scheduling cannot get the process killed; callers
// leave real-time priorities off otherwise.
inline bool LiftCpuLimits() {
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX && !defined(__APPLE__)
	static const bool rt_ok = [] {
		// The limit left in place, RLIM_INFINITY when there is none.
		auto lift = [](int resource) {
			rlimit now {};
			if (getrlimit(resource, &now) != 0 || now.rlim_cur == RLIM_INFINITY) {
				return static_cast<rlim_t>(RLIM_INFINITY);
			}
			rlimit want {RLIM_INFINITY, RLIM_INFINITY};
			if (setrlimit(resource, &want) == 0) {
				return static_cast<rlim_t>(RLIM_INFINITY);
			}
			want = {now.rlim_max, now.rlim_max};
			return setrlimit(resource, &want) == 0 ? now.rlim_max : now.rlim_cur;
		};
		const rlim_t cpu = lift(RLIMIT_CPU);
		if (cpu != RLIM_INFINITY) {
			std::fprintf(stderr,
			             "process limits: started with a CPU-time limit of %llu s (RLIMIT_CPU) that cannot be lifted; the "
			             "system stops the emulator once it has used that much CPU time. Start it from Steam, its desktop "
			             "entry or a terminal instead\n",
			             static_cast<unsigned long long>(cpu));
		}
		const rlim_t rt = lift(RLIMIT_RTTIME);
		if (rt != RLIM_INFINITY) {
			std::fprintf(stderr,
			             "process limits: started with a real-time CPU limit of %llu us (RLIMIT_RTTIME) that cannot be "
			             "lifted; real-time priorities stay off\n",
			             static_cast<unsigned long long>(rt));
		}
		return rt == RLIM_INFINITY;
	}();
	return rt_ok;
#else
	return true;
#endif
}

} // namespace Common::Process

#endif /* COMMON_PROCESSLIMITS_H_ */

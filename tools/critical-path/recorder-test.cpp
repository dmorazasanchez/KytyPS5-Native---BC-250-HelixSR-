#include "diagnostics/criticalPath.h"

#include <sys/syscall.h>

namespace CP = Kyty::CriticalPath;

int main(int argc, char** argv) {
	if (argc != 2) {
		return 2;
	}
	const bool enabled = std::strcmp(argv[1], "on") == 0;
	const bool bench = std::strcmp(argv[1], "bench") == 0;
	if (!bench && (CP::Get() != nullptr) != enabled) {
		return 3;
	}
	CP::RegisterThread(42, syscall(SYS_gettid), "synthetic");
	if (!bench) {
		{
			CP::WaitScope outer(CP::Wait::Condvar);
			{
				CP::WaitScope inner(CP::Wait::Mutex);
				std::this_thread::sleep_for(std::chrono::milliseconds(8));
			}
			CP::NotePoll(CP::Wait::Semaphore);
		}
		{
			CP::WaitScope futex(CP::Wait::Futex);
			futex.NoBlock();
		}
		CP::NotePoll(CP::Wait::Semaphore);
		CP::ExitThread();
		return 0;
	}

	constexpr uint64_t count = 500000;
	const auto initial = CP::Now();
	for (uint64_t i = 0; i < count; ++i) {
		asm volatile("" : "+r"(i) : : "memory");
	}
	const auto plain = CP::Now() - initial;
	const auto start = CP::Now();
	for (uint64_t i = 0; i < count; ++i) {
		CP::WaitScope wait(CP::Wait::Futex);
		asm volatile("" : "+r"(i) : : "memory");
	}
	const auto measured = CP::Now() - start;
	std::printf("enabled=%d plain_ns_per_iteration=%.2f scope_ns_per_iteration=%.2f\n",
	            CP::Get() != nullptr, double(plain) / count, double(measured) / count);
	if (auto* recorder = CP::Get()) {
		constexpr uint64_t records = 100000;
		const auto record_start = CP::Now();
		for (uint64_t i = 0; i < records; ++i) {
			recorder->Put(CP::Event::Flip, CP::Now());
		}
		std::printf("clock_and_append_ns_per_record=%.2f\n", double(CP::Now() - record_start) / records);
	}
	CP::ExitThread();
}

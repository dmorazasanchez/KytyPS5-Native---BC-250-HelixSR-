// Host-owned native continuation lifetime: >1,024 queued tails survive without dangling spans.
#include "graphics/guest_gpu/graphicsRun.h"

#include <cstdio>
#include <cstdlib>

namespace Libs::Graphics {
struct GuestGpuSubmissionLifetimeTest {
	static void Run() {
		std::deque<GuestGpu::Submission> pending;
		for (uint32_t i = 0; i < 2048; ++i) {
			std::vector<uint32_t> source {i, i ^ 0x12345678u};
			GuestGpu::Submission  s;
			s.SetCommands(source, true);
			if (s.commands.data() == source.data()) {
				std::abort();
			}
			pending.push_back(std::move(s));
		}
		auto held = std::move(pending.front());
		pending.pop_front();
		pending.push_back(std::move(held));
		for (uint32_t i = 0; i < 2048; ++i) {
			auto s = std::move(pending.front());
			pending.pop_front();
			const auto expected = (i + 1) % 2048;
			if (!s.owned_commands || s.commands.size() != 2 || s.commands[0] != expected ||
			    s.commands[1] != (expected ^ 0x12345678u)) {
				std::abort();
			}
		}
		uint32_t             guest[] = {7, 8};
		GuestGpu::Submission borrowed;
		borrowed.SetCommands(guest, false);
		if (borrowed.owned_commands || borrowed.commands.data() != guest) {
			std::abort();
		}
	}
};
} // namespace Libs::Graphics

int main() {
	Libs::Graphics::GuestGpuSubmissionLifetimeTest::Run();
	std::puts("GuestGpuSubmissionLifetimeTests: passed");
}

#include "graphics/native_gpu/upscaler/hlxLifetime.h"
// Host-owned native continuation lifetime: >1,024 queued tails survive without dangling spans.
#include "graphics/guest_gpu/graphicsRun.h"

#include <cstdio>
#include <cstdlib>

namespace Libs::Graphics {
struct GuestGpuSubmissionLifetimeTest {
	static void Run() {
		// A held continuation carries its exact final-reader token through
		// movement in the queue. A later slot or a canceled tail cannot free it.
		NativeUpscaler::HlxLifetime::Uses<64> uses;
		if (!uses.Open()) std::abort();
		const auto held_token = uses.Reserve(1, false, -1, 0);
		std::deque<GuestGpu::Submission> pending;
		for (uint32_t i = 0; i < 2048; ++i) {
			std::vector<uint32_t> source {i, i ^ 0x12345678u};
			if (i == 0) source[1] = static_cast<uint32_t>(held_token);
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
			if (uses.Available(65, false)) std::abort();
			auto s = std::move(pending.front());
			pending.pop_front();
			const auto expected = (i + 1) % 2048;
			if (!s.owned_commands || s.commands.size() != 2 || s.commands[0] != expected ||
			    s.commands[1] != (expected ? expected ^ 0x12345678u : held_token)) {
				std::abort();
			}
		}
		if (uses.Complete(held_token, false).token || uses.Open()) std::abort();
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

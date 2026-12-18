// KYTY_NATIVE_GPU_FLIP_TRACE=gpu bookkeeping (graphics/native_gpu/flipTraceRings.h): the bounded label-writer table and
// the GPU clock ring reader's in-flight window. Trace only; nothing here reaches the GPU.
#include "graphics/native_gpu/flipTraceRings.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <unordered_map>
#include <vector>

namespace {

namespace R = Libs::Graphics::NativeGpu::FlipTraceRings;

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "NativeGpuFlipTraceTests: failed: %s\n", message);
		std::abort();
	}
}

struct Writer {
	double t   = 0;
	bool   acb = false;
};

void TestLabelWriterTable() {
	R::LabelWriterTable<Writer> table;
	Check(!table.Allocated() && table.Find(0x1000) == nullptr, "empty until the first label, nothing allocated");
	table.Note(0x1000, {1.0, true});
	Check(table.Allocated(), "allocated on the first label");
	const auto* w = table.Find(0x1000);
	Check(w != nullptr && w->t == 1.0 && w->acb, "the writer of a label");
	table.Note(0x1000, {2.0, false});
	w = table.Find(0x1000);
	Check(w != nullptr && w->t == 2.0 && !w->acb, "the last writer wins");
	Check(table.Find(0x1008) == nullptr, "an address never written: no writer seen");
	// A collision overwrites; the evicted address reads as "no writer seen", never as the other address's writer.
	uint64_t other = 0x1004;
	while (R::LabelWriterTable<Writer>::Index(other) != R::LabelWriterTable<Writer>::Index(0x1000)) {
		other += 4;
	}
	table.Note(other, {3.0, true});
	Check(table.Find(0x1000) == nullptr, "an overwritten slot reads as no writer, not the other's");
	Check(table.Find(other) != nullptr && table.Find(other)->t == 3.0, "the newer address keeps the slot");
	Check(R::LabelWriterTable<Writer>::kSlots == 262144, "2^18 slots, as upstream");

	// Against the map it replaces: over a stream of label writes (titles reuse a working set, plus a long tail), every
	// hit equals the map's answer; misses only where the map knew the address (collisions) or had just been cleared.
	R::LabelWriterTable<Writer>              bounded;
	std::unordered_map<uint64_t, Writer>     exact;
	uint64_t                                 state = 1, hits = 0, wrong = 0, lookups = 0;
	for (uint64_t i = 0; i < 2000000; i++) {
		state             = state * 6364136223846793005ull + 1442695040888963407ull;
		const bool  reuse = (state >> 60u) < 12;
		const uint64_t a  = 0x7f0000000000ull + (reuse ? ((state >> 20u) % 4096u) * 8u : ((state >> 16u) % 4000000u) * 8u);
		const Writer   wr {static_cast<double>(i), (state & 1u) != 0};
		bounded.Note(a, wr);
		exact[a] = wr;
		if (i % 7 == 0) {
			lookups++;
			const uint64_t q  = 0x7f0000000000ull + ((state >> 24u) % 4096u) * 8u;
			const auto*    bw = bounded.Find(q);
			const auto     ew = exact.find(q);
			if (bw != nullptr) {
				hits++;
				wrong += ew == exact.end() || ew->second.t != bw->t || ew->second.acb != bw->acb ? 1 : 0;
			}
		}
	}
	Check(wrong == 0, "a writer found is always that address's last writer");
	Check(hits * 10 > lookups * 9, "the working set stays found (>90%) despite the tail");
	std::printf("label writers: %llu lookups, %llu found, %llu wrong\n", static_cast<unsigned long long>(lookups),
	            static_cast<unsigned long long>(hits), static_cast<unsigned long long>(wrong));

	// The point of the change: no per-node free. 262,144 notes into the table never allocate after the first.
	R::LabelWriterTable<Writer> timed;
	const auto                  t0 = std::chrono::steady_clock::now();
	for (uint64_t i = 0; i < 4u * 262144u; i++) {
		timed.Note(i * 8u, {1.0, false});
	}
	const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	std::printf("label writers: 1,048,576 notes in %.2f ms (one 6 MB allocation)\n", ms);
}

// A reader of a 2048-pair ring whose newest index is `next`, at `from`.
void TestRing() {
	constexpr uint64_t kPairs = 2048;
	Check(R::FirstReadable(10, 100, kPairs) == 10, "nothing overwritten: read from where it stopped");
	Check(R::FirstReadable(0, kPairs, kPairs) == 0, "a full ring is still readable");
	Check(R::FirstReadable(0, kPairs + 1, kPairs) == 1, "one overwritten: skip it");
	Check(R::FirstReadable(5, 100000, kPairs) == 100000 - kPairs, "many overwritten: the last ring's worth");
	// A translator a frame ahead: 96 gfx buffers in flight. The old margin (64) gave up on the oldest 32 and zeroed them.
	Check(R::StillInFlight(true, 1000, 1096, kPairs), "96 buffers in flight are waited for");
	Check(!(true && 1096 - 1000 < 64), "the old margin read them as done");
	Check(R::StillInFlight(true, 1000, 1000 + kPairs / 2 - 1, kPairs), "waited for up to half the ring");
	Check(!R::StillInFlight(true, 1000, 1000 + kPairs / 2, kPairs), "a pair half a ring old is given up (refused buffer)");
	Check(!R::StillInFlight(false, 1000, 1001, kPairs), "a finished pair is read");

	// A reader that runs every flip over a writer 96 buffers a flip, the last 90 still on the GPU at each read; each
	// finishes one flip later. Old margin: pairs lost; new: none.
	for (const bool fixed: {false, true}) {
		uint64_t from = 0, next = 0, read = 0, lost = 0;
		for (int flip = 0; flip < 1000; flip++) {
			next += 96;
			const uint64_t done_below = next - 90; // pairs below this index have their end clock
			for (; from < next; from++) {
				const bool unfinished = from >= done_below;
				const bool wait       = fixed ? R::StillInFlight(unfinished, from, next, kPairs)
				                              : unfinished && next - from < 64;
				if (wait) {
					break;
				}
				(unfinished ? lost : read)++;
			}
		}
		std::printf("ring reader (%s margin): %llu read, %llu lost\n", fixed ? "half-ring" : "64",
		            static_cast<unsigned long long>(read), static_cast<unsigned long long>(lost));
		Check(fixed ? lost == 0 : lost > 0, fixed ? "half-ring margin loses no pairs" : "the 64 margin lost pairs");
	}
}

} // namespace

int main() {
	TestLabelWriterTable();
	TestRing();
	std::printf("NativeGpuFlipTraceTests: ok\n");
	return 0;
}

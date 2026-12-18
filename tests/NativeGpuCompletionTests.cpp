#include "graphics/native_gpu/upscaler/hlxLifetime.h"
#include "graphics/native_gpu/nativeCompletion.h"

#include <cstdio>
#include <cstdlib>

using namespace Libs::Graphics::NativeGpu;

static void Check(bool b, const char* msg) {
	if (!b) {
		std::fprintf(stderr, "NativeGpuCompletionTests: FAILED: %s\n", msg);
		std::abort();
	}
}

static void TestImportDrain() {
	using namespace NativeUpscaler::HlxLifetime;
	Uses<64> uses;
	Check(!uses.Reserve(1, false, -1, 0), "unpublished imports");
	Check(uses.Open(), "publish first generation");
	const auto early = uses.Reserve(1, true, 3, 0);
	const auto draw = uses.Reserve(1, false, 3, .01);
	const auto unpack = uses.Reserve(2, false, -1, .02);
	Check(early && draw && unpack && uses.Count() == 3, "independent early, raster and compute uses");
	Check(!uses.Reserve(65, true, -1, .03) && !uses.Reserve(65, false, -1, .03), "slot wrap blocked");
	Check(uses.Complete(unpack, true).frame == 2, "independent queue may finish first");
	Check(!uses.Complete(unpack, true).token && !uses.Complete(0, true).token, "no duplicate or empty completion");
	Check(!uses.Complete(draw, false).token && uses.Count() == 2, "cancel is not GPU proof");
	std::vector<Import> images {{7, true, 4096}};
	unsigned unmapped = 0, freed = 0;
	auto reap = [&](bool peer) {
		return ReleaseImports(images, !uses.Count() && peer, [&](uint64_t) { ++unmapped; return true; },
		                      [&](uint64_t) { ++freed; return true; });
	};
	for (double t: {1.1, 2.1, 10.1, 100.0}) {
		Check(uses.Oldest(t) == t && !uses.Open() && !reap(true), "no age or restart limit permits same-VA reuse");
	}
	Check(uses.Complete(draw, true).guides == 3 && !reap(true), "final sample does not complete orphaned early writer");
	Check(uses.Complete(early, true).early && !reap(false), "missing peer proof");
	Check(!unmapped && !freed && reap(true) && unmapped == 1 && freed == 1 && images.empty(), "one release after both proofs");
	Check(uses.Open() && uses.Generation() == 2, "reconnect");
	const auto next = uses.Reserve((1ull << 32) + 1, false, 5, 101);
	Check(next && !uses.Complete(draw, true).token && uses.Count() == 1, "late callback after 32-bit wrap");
	Check(uses.Complete(next, true).guides == 5 && !uses.Count(), "exact new owner");
	images = {{1, true, 8}, {2, true, 8}, {3, false, 8}};
	Check(!ReleaseImports(images, true, [](uint64_t h) { return h == 2; }, [](uint64_t h) {
		Check(h != 1, "never free after unmap failure");
		return h == 3;
	}), "partial startup, failed unmap and failed free");
	Check(images.size() == 2 && images[0].mapped && !images[1].mapped, "retain uncertain handles and exact map state");
}

int main() {
	TestImportDrain();
	Check(ClassifyNativeCompletion(true, false, false) == NativeCompletion::Pending, "pending");
	Check(ClassifyNativeCompletion(true, true, false) == NativeCompletion::Ready, "ready");
	Check(ClassifyNativeCompletion(true, true, true) == NativeCompletion::Cancelled, "cancelled after reached");
	Check(ClassifyNativeCompletion(true, false, true) == NativeCompletion::Cancelled, "cancelled pending");
	Check(ClassifyNativeCompletion(false, false, true) == NativeCompletion::Ready, "non-native fallback ready");
	int joins = 2;
	Check(!ConsumeNativeJoin(joins), "first of two joins does not complete");
	Check(ConsumeNativeJoin(joins), "second of two joins completes");
	Check(!ConsumeNativeJoin(joins), "duplicate join notification ignored");
	Check(joins == 0, "joins reached zero");
	int one = 1;
	Check(ConsumeNativeJoin(one), "single join completes");
	Check(!ConsumeNativeJoin(one), "duplicate single join ignored");
	std::puts("NativeGpuCompletionTests: passed");
}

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

int main() {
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

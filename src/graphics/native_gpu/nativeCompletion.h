#ifndef EMULATOR_SRC_GRAPHICS_NATIVE_GPU_NATIVECOMPLETION_H_
#define EMULATOR_SRC_GRAPHICS_NATIVE_GPU_NATIVECOMPLETION_H_

namespace Libs::Graphics::NativeGpu {

// A signalled ring fence is not a substitute for the guest's marker. On a
// rejected suffix or missing marker, no host effect may be synthesized.
enum class NativeCompletion { Pending, Ready, Cancelled };

inline NativeCompletion ClassifyNativeCompletion(bool native, bool reached, bool cancelled) {
	if (!native) {
		return NativeCompletion::Ready;
	}
	if (cancelled) {
		return NativeCompletion::Cancelled;
	}
	return reached ? NativeCompletion::Ready : NativeCompletion::Pending;
}

// All joins are consumed on the single tracker thread. The terminal join
// owns the continuation once; later duplicate notifications do nothing.
inline bool ConsumeNativeJoin(int& remaining) {
	return remaining > 0 && --remaining == 0;
}

} // namespace Libs::Graphics::NativeGpu

#endif

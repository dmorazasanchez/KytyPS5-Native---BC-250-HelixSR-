// KYTY_NATIVE_GPU_TS_LOG switched off, for test and bench targets that link nativePm4.cpp without the emulator's
// memory code (nativeTimestampLog.cpp reads guest memory through LibKernel::Memory's GEM backing).
#include "graphics/native_gpu/nativeTimestampLog.h"

namespace NativeTimestampLog {

bool Active() {
	return false;
}
uint64_t NewBuffer() {
	return 0;
}
void SetCurrent(uint64_t /*buffer*/) {}
void Note(uint64_t /*addr*/, bool /*compute_ring*/) {}
void BufferDone(uint64_t /*buffer*/) {}
void NoteFlip() {}

} // namespace NativeTimestampLog

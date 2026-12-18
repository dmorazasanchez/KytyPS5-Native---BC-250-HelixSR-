#include "graphics/native_gpu/nativeStreamFlush.h"
#include <cassert>
#include <initializer_list>
using namespace Libs::Graphics::NativeGpu;

int main() {
	std::vector<uint32_t> ib;
	AppendStreamDryMarker(ib, false, 0x123400000838ull, 37);
	assert(ib.empty());
	AppendStreamDryMarker(ib, true, 0x123400000838ull, 37);
	assert((ib == std::vector<uint32_t>{0xc0033700, 0x40000500, 0x838, 0x1234, 37}));
	constexpr StreamVmSnapshot vm {1, 2, 3, 4};
	constexpr uint64_t credited = (1ull << 62) | 2;
	assert(StreamFlushCovered(vm, vm, 0, credited));
	for (int error: {-95, -16, -110, -22}) assert(!StreamFlushCovered(vm, vm, error, credited));
	assert(!StreamFlushCovered(vm, vm, 0, 2));
	assert(!StreamFlushCovered(vm, vm, 0, 1ull << 62));
	assert(!StreamFlushCovered(vm, {2, 2, 3, 4}, 0, credited));
	assert(!StreamFlushCovered(vm, {1, 3, 3, 4}, 0, credited));
	assert(!StreamFlushCovered(vm, {1, 2, 4, 4}, 0, credited));
	assert(!StreamFlushCovered(vm, {1, 2, 3, 5}, 0, credited));
	assert(StreamIbConsumed(23, 23, 5, 6, 7));
	assert(!StreamIbConsumed(23, 24, 5, 6, 7));
	assert(!StreamIbConsumed(0, 0, 5, 6, 7));
	assert(!StreamIbConsumed(23, 23, 0, 6, 7));
	assert(!StreamIbConsumed(23, 23, 5, 5, 7));
	assert(!StreamIbConsumed(23, 23, 5, 7, 7));
	assert(!StreamIbConsumed(23, 23, UINT32_MAX, 1, 2));
	for (unsigned i = 0; i < 64; ++i)
		assert(CanRehead(i & 1, i & 2, i & 4, i & 8, i & 16, i & 32) == (i == 3));
}

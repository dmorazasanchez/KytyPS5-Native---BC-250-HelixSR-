#pragma once
#include <cstdint>
namespace Libs::Graphics {
// Single submission in flight. Only advanced after a successful fence wait.
struct MasterSemaphore {
    uint64_t completed = 0;
    uint64_t KnownGpuTick() const { return completed; }
    void Refresh() {}
};
} // namespace Libs::Graphics

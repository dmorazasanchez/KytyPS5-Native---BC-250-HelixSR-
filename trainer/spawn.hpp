#pragma once
#include "actions.hpp"

namespace KK {
// Accessed only by the holder of the script dispatch lease.
struct SpawnOps {
    void (*request)(uint16_t *, uint32_t *, void *, int, int, int, int, void *);
    bool (*loaded)(uint16_t *);
    bool (*ready)(uint16_t *);
    void (*release)(uint16_t *);
    void (*spawn)(uint64_t);
    bool (*replace)(uint64_t, uint32_t, uint32_t);
};
struct VehicleStream {
    uint64_t key{}, player{};
    long long deadline{};
    uint32_t model{}, previous{};
    uint16_t ticket{};
    alignas(16) uint8_t extra[16]{};
    bool submitted{};
};
bool WheelEnabled(const Game &g);
int Stream(const Game &g, int id);
void CancelStream(const Game &g);
} // namespace KK

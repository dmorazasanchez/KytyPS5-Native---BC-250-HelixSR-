#pragma once
#include "../src/loader/keroseneActions.h"

namespace KK {
using Reader = int (*)(void *, uint64_t, void *, size_t);
using CheatFn = void (*)(uint64_t);
struct SpawnOps;
struct VehicleStream;
struct Game {
    uint64_t base;
    Reader read;
    CheatFn cheat;
    PatchFn scuba;
    unsigned blocked = 0;
    PhoneFn phone = nullptr;
    VehicleStream *job = nullptr;
    const SpawnOps *ops = nullptr;
    long long millis = 0;
};
int Execute(int id, const Game &game);
int State(int id);
void Invalidate();
bool CheckHandler(const Game &game, int slot);
} // namespace KK

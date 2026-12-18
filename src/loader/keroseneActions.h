#pragma once
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace KK {
// Single source of truth for the PS menu and the separately built Linux plugin.
// Retired action numbers stay reserved. Do not accept an older plugin's exports.
inline constexpr unsigned Abi = 0x0170006;
inline constexpr int streaming = 9, playing = 10;
enum Action : int {
    Inspect = 1,
    Heal,
    GodOn,
    ClearWanted = 5,
    Morning = 10,
    Noon,
    Sunset,
    Midnight,
    Freeze,
    AdvanceHour = 16,
    Clear = 20,
    Rain = 23,
    Thunder = 25,
    WeatherAuto = 28,
    Ammo = 30,
    NoReloadOn,
    Repair = 40,
    EngineRepair,
    BodyRepair,
    Invisible = 52,
    NeverWanted = 59,
    VehicleGodOn = 80,
    Refuel = 82,
    FuelOn,
    TyresOn = 85,
    FuelStatus = 93,
    InfiniteAmmoOn = 100,
    RefillClip = 102,
    HealRepair = 110,
    WantedUp,
    WantedDown,
    CycleWeather,
    Stamina,
    Scuba,
    Nitrous,
    ReadWanted,
    ReadTime,
    ReadWeather,
    RefreshWeapons,
    RefreshExtras,
    GiveWeapons,
    QuickSanchez,
    Limit,
    SpawnBase = 10000
};
enum Block : unsigned {
    HealthPatch = 1,
    AmmoPatch = 2,
    FuelPatch = 4,
    RepairPatch = 8,
    ClockPatch = 16,
    StaminaPatch = 32,
    OxygenPatch = 64,
    NitrousPatch = 128,
    Collision = 256,
    SpawnPatch = 512,
    MissingWheel = 1024
};
struct VehicleModel {
    const char *group, *name;
    uint64_t key;
};
inline constexpr VehicleModel models[] = {
#include "trainerModels.inc"
};
inline constexpr int modelCount = sizeof(models) / sizeof(*models);
static_assert(modelCount == 254);
inline constexpr bool ModelAction(int id) { return id >= SpawnBase && id < SpawnBase + modelCount; }
inline constexpr bool Spawning(int id) { return ModelAction(id) || id == QuickSanchez; }
inline constexpr int NextModel(int index, int dir, bool group) {
    const std::string_view current = models[index].group;
    do {
        index = (index + dir + modelCount) % modelCount;
    } while (group && current == models[index].group);
    return index;
}
struct Guard {
    uint32_t rva, size;
    uint64_t digest, linuxTlsDigest = 0;
};
#include "trainerChecks.inc"
inline constexpr uint64_t Fingerprint(const uint8_t *bytes, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; ++i)
        h = (h ^ bytes[i]) * 1099511628211ULL;
    return h;
}
struct Row {
    int id;
    const char *label;
    unsigned conflicts = 0;
};
inline constexpr Row player[] = {
    {Inspect, "Health"},
    {Heal, "Restore health", HealthPatch},
    {HealRepair, "Heal + repair (game cheat)", HealthPatch | RepairPatch | FuelPatch},
    {GodOn, "Damage protection", HealthPatch},
    {Stamina, "No stamina drain", StaminaPatch}};
inline constexpr Row weapons[] = {
    {RefreshWeapons, "Refresh ammo flags"},       {GiveWeapons, "Give all weapons", MissingWheel | AmmoPatch},
    {InfiniteAmmoOn, "Infinite ammo", AmmoPatch}, {NoReloadOn, "No reload", AmmoPatch},
    {Ammo, "Max held weapon reserve", AmmoPatch}, {RefillClip, "Refill magazine", AmmoPatch}};
inline constexpr Row vehicles[] = {{FuelStatus, "Current car fuel"},
                                   {SpawnBase, "Spawn vehicle", SpawnPatch},
                                   {QuickSanchez, "Quick spawn Sanchez", SpawnPatch},
                                   {FuelOn, "Infinite fuel (this car)", FuelPatch},
                                   {Refuel, "Fill tanks", FuelPatch},
                                   {VehicleGodOn, "Block damage (this car)", RepairPatch},
                                   {TyresOn, "Protect tyres", RepairPatch},
                                   {Repair, "Repair vehicle", RepairPatch},
                                   {EngineRepair, "Repair engine", RepairPatch},
                                   {BodyRepair, "Repair body", RepairPatch},
                                   {Nitrous, "Fill installed nitrous", NitrousPatch}};
inline constexpr Row wanted[] = {{ReadWanted, "Wanted level"},
                                 {ClearWanted, "Clear wanted level"},
                                 {NeverWanted, "Zero wanted cap"},
                                 {WantedUp, "Raise one (game cheat)"},
                                 {WantedDown, "Lower one (game cheat)"}};
inline constexpr Row timeRows[] = {{ReadTime, "Game time"},
                                   {Freeze, "Freeze clock", ClockPatch},
                                   {Morning, "Morning 07:00", ClockPatch},
                                   {Noon, "Noon 12:00", ClockPatch},
                                   {Sunset, "Sunset 19:00", ClockPatch},
                                   {Midnight, "Midnight 00:00", ClockPatch},
                                   {AdvanceHour, "Advance one hour", ClockPatch}};
inline constexpr Row weather[] = {{ReadWeather, "Weather index"},
                                  {CycleWeather, "Cycle weather (game cheat)"},
                                  {Clear, "Clear"},
                                  {Rain, "Rain"},
                                  {Thunder, "Thunderstorm"},
                                  {WeatherAuto, "Release weather override"}};
inline constexpr Row extras[] = {{RefreshExtras, "Refresh flags"},
                                 {Invisible, "Invisible player"},
                                 {Scuba, "Scuba O2 (global patch)", OxygenPatch}};
struct Category {
    const char *name;
    const Row *rows;
    int count;
};
template <int N> constexpr Category category(const char *name, const Row (&rows)[N]) {
    return {name, rows, N};
}
inline constexpr Category cats[] = {category("Player", player),
                                    category("Weapons & ammo", weapons),
                                    category("Vehicles & fuel", vehicles),
                                    category("Wanted level", wanted),
                                    category("Time", timeRows),
                                    category("Weather", weather),
                                    category("Extras", extras)};
inline constexpr int category_count = sizeof(cats) / sizeof(cats[0]);
inline constexpr const Row *Find(int id) {
    if (ModelAction(id))
        id = SpawnBase;
    for (auto &c : cats)
        for (int i = 0; i < c.count; ++i)
            if (c.rows[i].id == id)
                return &c.rows[i];
    return nullptr;
}
inline constexpr bool Valid(int id) { return Find(id) != nullptr; }
inline constexpr bool Toggle(int id) {
    return id == NeverWanted || id == GodOn || id == Stamina || id == InfiniteAmmoOn || id == NoReloadOn ||
           id == FuelOn || id == VehicleGodOn || id == TyresOn || id == Freeze || id == Invisible ||
           id == Scuba;
}
inline const char *Result(int r) {
    switch (r) {
    case 1:
        return "Readback matched";
    case 2:
        return "Submitted, effect unverified";
    case 3:
        return "Health full - repair unverified";
    case 4:
        return "Weather indices matched, visuals unverified";
    case 5:
        return "Code sent, check wheel and trunk";
    case 6:
        return "New vehicle handle observed";
    case 7:
        return "Spawn requested, handle unconfirmed";
    case -8:
        return "Requires EizoVoid Wheel + Trunk v0.8";
    case -9:
        return "Phone input cancelled";
    case -10:
        return "Vehicle stream timed out";
    case -11:
        return "Model unavailable or excluded";
    case -1:
        return "No live offline script context";
    case -2:
        return "Readback failed - check state";
    case -3:
        return "Native unavailable";
    case -4:
        return "Unavailable in this context";
    case -5:
        return "Fingerprint or patch conflict";
    case -6:
        return "Busy - request skipped";
    case -7:
        return "Expired - resume play and retry";
    default:
        return "Ready";
    }
}
using OriginalReadFn = int (*)(void *, uint64_t, void *, size_t);
using OfflineFn = bool (*)();
using PhoneFn = int (*)(bool);
using PatchFn = bool (*)(bool);
} // namespace KK

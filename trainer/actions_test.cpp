// CPU-only test. Real ELF guard bytes and relocated table shape, synthetic
// data and dispatch. No guest native or game handler is ever executed.
#include "bridge.h"
#include "actions.hpp"
#include "spawn.hpp"
#include <cassert>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <vector>
#include <set>

using namespace KK;
namespace {
constexpr uint64_t base = 0x900000000ULL;
std::vector<uint8_t> data(0xe800000);
template <class T> void put(uint64_t a, T v) {
    assert(a + sizeof v <= data.size());
    memcpy(data.data() + a, &v, sizeof v);
}
int reader(void *, uint64_t a, void *out, size_t n) {
    if (a < base || a - base > data.size() || n > data.size() - (a - base))
        return -1;
    memcpy(out, data.data() + a - base, n);
    return 0;
}
int cap = 5, hp = 23, hour = 23, minute = 41, stars = 3, carried = 1, rounds = 5, cheats = 0, calls = 0,
    mutations = 0;
bool playerDamage = true, carDamage = true, burst = true, visible = true, infinite = false, clip = false;
bool inCar = true, dead = false, refuse = false, hasNitrous = true, held = true, valid = true;
float engine = .3f, body = .2f, drain = .65f, minimum = 0, level = 9;
constexpr unsigned component = 0xb400000, tanks = 0xb410000;
void writeTanks() {
    for (int i = 0; i < 2; ++i) {
        put(tanks + 20 * i, 25.f);
        put(tanks + 20 * i + 4, level / 2);
        put(tanks + 20 * i + 8, minimum);
    }
}
void cheat(uint64_t addr) {
    ++cheats;
    switch (addr - base) {
    case 0x53775c0:
        hp = 150;
        break;
    case 0x5377ac0:
        ++stars;
        break;
    case 0x5377d50:
        --stars;
        break;
    case 0x53780c0:
        put(0xd796d10, 1u);
        break;
    default:
        assert(false);
    }
}
bool patch(bool on) {
    assert(data[0x248edb4] == (on ? 0x75 : 0xeb));
    data[0x248edb4] = on ? 0xeb : 0x75;
    return true;
}
constexpr uint64_t slot = 0xa753e4c;
constexpr uint32_t previous = 0x440003;
int requests = 0, releases = 0, creates = 0;
bool loaded = false, ready = false, immediate = true, issue = true, swap = true;
uint64_t expectedKey{};
const SpawnOps operations{
    [](uint16_t *ticket, uint32_t *model, void *context, int a, int b, int c, int d, void *extra) {
        assert(!*ticket && *model == 1234 && uint64_t(context) == base + 0xcc64b30 && a == 0 && b == 9 &&
               c == 1 && d == 0);
        for (int i = 0; i < 16; ++i)
            assert(!static_cast<uint8_t *>(extra)[i]);
        ++requests;
        *ticket = issue ? 0x8007 : 0x8000;
    },
    [](uint16_t *ticket) {
        assert(*ticket == 0x8007);
        return loaded;
    },
    [](uint16_t *ticket) {
        assert(loaded && *ticket == 0x8007);
        return ready;
    },
    [](uint16_t *ticket) {
        assert(*ticket == 0x8007);
        ++releases;
        *ticket = 0;
    },
    [](uint64_t hash) {
        assert(hash == expectedKey);
        uint32_t h = 0;
        assert(!reader(nullptr, base + slot, &h, sizeof h) && h == 0x1ffff);
        ++creates;
        if (immediate)
            put(slot, 0x440005u);
    },
    [](uint64_t addr, uint32_t old, uint32_t next) {
        assert(addr == base + slot && old == previous && next == 0x1ffff);
        if (swap)
            put(slot, next);
        return swap;
    }};
void testModels(Game &g) {
    constexpr uint64_t table = 0xe561800, bucket = table + 8;
    VehicleStream job{};
    g.job = &job;
    g.ops = &operations;
    put(table + 4, 1u);
    put(bucket + 4, 1u);
    put(bucket + 8, base + 0xb500000);
    put(bucket + 24, base + 0xb510000);
    put(0xb510000, 1234u);
    expectedKey = 0x10d323d555ac74dbULL;
    put(0xb500000, expectedKey);
    put(slot, previous);
    auto quick = [&]() { return Execute(QuickSanchez, g); };
    assert(quick() == streaming && requests == 1 && !creates);
    loaded = true;
    assert(quick() == streaming && requests == 1 && !creates);
    ready = true;
    immediate = false;
    assert(quick() == streaming && creates == 1 && releases == 1);
    assert(quick() == streaming && creates == 1 && releases == 1);
    put(slot, 0x440005u);
    assert(quick() == 6 && !job.key && creates == 1 && releases == 1);
    put(slot, previous);
    assert(quick() == streaming);
    g.millis += 1000;
    assert(quick() == 7 && creates == 2 && !job.key);
    put(slot, previous);
    ready = false;
    assert(quick() == streaming);
    g.millis += 6000;
    assert(quick() == -10 && !job.key && releases == 3 && creates == 2);
    assert(quick() == streaming);
    dead = true;
    assert(quick() == -4 && releases == 4 && !job.key);
    dead = false;
    ready = true;
    issue = false;
    assert(quick() == -11 && releases == 4);
    issue = true;
    put(bucket + 36, 1u);
    put(bucket + 40, base + 0xb520000);
    put(0xb520000, 0x400000u + 1234);
    assert(quick() == -11 && !job.key);
    put(bucket + 36, 0u);
    put(bucket + 4, 0u);
    assert(quick() == -11);
    put(bucket + 0x50, uint16_t(1));
    put(bucket + 0x48, base + 0xb530000);
    put(0xb530000, expectedKey);
    put(0xb530008, 1234u);
    swap = false;
    assert(quick() == -5 && releases == 5 && creates == 2);
    swap = true;
    immediate = true;
    assert(quick() == 6 && releases == 6);
    put(bucket + 4, 1u);
    std::set<uint64_t> keys;
    for (int i = 0; i < modelCount; ++i) {
        expectedKey = models[i].key;
        assert(keys.insert(expectedKey).second);
        put(0xb500000, expectedKey);
        put(slot, previous);
        assert(Execute(SpawnBase + i, g) == 6 && !job.key);
        assert(NextModel(NextModel(i, 1, false), -1, false) == i);
        assert(std::string_view(models[NextModel(i, 1, true)].group) != models[i].group);
    }
    assert(creates == 3 + modelCount && releases == 6 + modelCount && requests == 7 + modelCount);
    assert(!Valid(SpawnBase - 1) && !Valid(SpawnBase + modelCount));
    for (auto guard : streamCode) {
        data[guard.rva] ^= 1;
        assert(quick() == -5);
        data[guard.rva] ^= 1;
    }
    // Linux guest loader rewrites each FS:[0] access to GS:[0].
    for (auto guard : streamCode)
        if (guard.linuxTlsDigest) {
            auto *p = data.data() + guard.rva;
            for (size_t i = 0; i + 9 <= guard.size; ++i)
                if (p[i] == 0x64 && (p[i + 1] == 0x48 || p[i + 1] == 0x4c) && p[i + 2] == 0x8b &&
                    (p[i + 3] & 0xc7) == 4 && p[i + 4] == 0x25 &&
                    !(p[i + 5] | p[i + 6] | p[i + 7] | p[i + 8]))
                    p[i] = 0x65;
            assert(Fingerprint(p, guard.size) == guard.linuxTlsDigest);
        }
    expectedKey = 0x10d323d555ac74dbULL;
    put(0xb500000, expectedKey);
    put(slot, previous);
    assert(quick() == 6);
    g.blocked = SpawnPatch;
    assert(quick() == -5 && Execute(SpawnBase, g) == -5);
    g.blocked = 0;
    g.job = nullptr;
    g.ops = nullptr;
    std::cout << "PASS: 254 model keys, stream lifecycle, guarded spawn, delayed handle, exclusions, timeout "
                 "and release\n";
}
int dispatch(void *, uint64_t a, const uint64_t *v, uint32_t n, uint64_t *r, uint32_t rc) {
    ++calls;
    assert(rc == 3);
    bool car = v[0] == 3 && v[1] == 4;
    auto checkPed = [&] { assert(v[0] == 1 && v[1] == 2); };
    auto fl = [&](float f) { r[0] = std::bit_cast<uint32_t>(f); };
    auto change = [&](bool &x) {
        assert(n == 3 && v[2] < 2);
        ++mutations;
        if (!refuse)
            x = v[2];
    };
    switch (a - base) {
    case 0x6c7c1d0:
        assert(n == 0);
        r[0] = 1;
        r[1] = 2;
        break;
    case 0x6b5d230:
        assert(n == 2);
        r[0] = valid;
        break;
    case 0x6b5b5b0:
        checkPed();
        r[0] = dead;
        break;
    case 0x6b5d3f0:
        checkPed();
        r[0] = hp;
        break;
    case 0x6b62670:
        checkPed();
        assert(n == 3);
        r[0] = 150;
        break;
    case 0x6b5e690:
        checkPed();
        assert(n == 7 && v[2] == 150 && !v[3] && !v[4] && !v[5] && !v[6]);
        hp = v[2];
        break;
    case 0x6b64fb0:
        r[0] = car ? carDamage : playerDamage;
        break;
    case 0x6b65820:
        change(car ? carDamage : playerDamage);
        break;
    case 0x6c60230:
        fl(drain);
        break;
    case 0x6c61400:
        drain = std::bit_cast<float>(uint32_t(v[2]));
        break;
    case 0x6b5e3a0:
        r[0] = visible;
        break;
    case 0x6b60110:
        change(visible);
        break;
    case 0x6b14800:
        r[0] = hour;
        break;
    case 0x6b14e10:
        r[0] = minute;
        break;
    case 0x6b144d0:
        assert(n == 4 && !v[2] && !v[3]);
        if (!refuse) {
            hour = v[0];
            minute = v[1];
        }
        break;
    case 0x6b14210:
        assert(n == 2 && !v[1]);
        put(0xc354ba0, uint8_t(v[0]));
        break;
    case 0x6bb9b40:
        r[0] = stars;
        break;
    case 0x6bbbb20:
        r[0] = cap;
        break;
    case 0x6bbbea0:
        assert(n == 1);
        cap = v[0];
        break;
    case 0x6bbad60:
        stars = 0;
        break;
    case 0x6bc52e0: {
        assert(n == 7 && v[1] == 1 && v[2] == 1 && !v[3] && !v[4] && !v[5] && v[6] == 1);
        uint32_t i = v[0] == 0xcf3a0f21 ? 0 : v[0] == 0x2f55e2be ? 1 : 2;
        put(0xd796d10, i);
        if (!refuse)
            put(0xd796d14, i);
        break;
    }
    case 0x6bcc050:
        assert(!n);
        break;
    case 0x6d7c2e0:
        r[0] = infinite;
        break;
    case 0x6d7cbc0:
        change(infinite);
        break;
    case 0x6d825b0:
        r[0] = clip;
        break;
    case 0x6d83800:
        change(clip);
        break;
    case 0x6d7eb00:
        r[0] = !refuse;
        break;
    case 0x6d7f860:
        r[0] = held ? 42 : 0;
        break;
    case 0x6d7d7e0:
        assert(n == 5 && !v[3] && !v[4]);
        *reinterpret_cast<uint32_t *>(v[2]) = 42;
        break;
    case 0x6d77aa0:
        assert(n == 1);
        r[0] = v[0] == 42;
        break;
    case 0x6d7e830:
        checkPed();
        assert(v[2] == 42);
        r[0] = carried;
        break;
    case 0x6d86020:
        r[0] = 77;
        break;
    case 0x6d77200:
        assert(n == 4 && v[3] == 42);
        *reinterpret_cast<int *>(v[2]) = 80;
        r[0] = 1;
        break;
    case 0x6d79f50:
        assert(v[2] == 77);
        r[0] = rounds;
        break;
    case 0x6d7a720:
        assert(n == 5 && v[2] == 77 && v[3] == 80 && !v[4]);
        if (!refuse)
            rounds = v[3];
        break;
    case 0x6aecea0:
        checkPed();
        assert(n == 5);
        r[0] = inCar;
        break;
    case 0x6aeeb50:
        checkPed();
        assert(n == 3);
        r[0] = 3;
        r[1] = 4;
        break;
    case 0x6da2730:
        assert(n == 4 && car);
        *reinterpret_cast<float *>(v[2]) = 50;
        *reinterpret_cast<float *>(v[3]) = level;
        break;
    case 0x6d9e080:
        assert(n == 3 && car);
        ++mutations;
        if (!refuse) {
            minimum = std::bit_cast<float>(uint32_t(v[2]));
            if (minimum)
                level = 50;
            writeTanks();
        }
        break;
    case 0x6d9a840:
        assert(car && v[2] == 0x3f800000);
        level = 50;
        writeTanks();
        break;
    case 0x6da8ca0:
        assert(car);
        r[0] = burst;
        break;
    case 0x6daa5b0:
        assert(car);
        change(burst);
        break;
    case 0x6da5580:
        assert(car);
        fl(engine);
        break;
    case 0x6d9f5f0:
        assert(car);
        fl(body);
        break;
    case 0x6d95430:
        assert(car && n == 2);
        if (!refuse)
            engine = body = 1;
        break;
    case 0x6da6780:
        assert(car && v[2] == 0x3f800000);
        engine = 1;
        break;
    case 0x6da1450:
        assert(car && v[2] == 0x3f800000);
        body = 1;
        break;
    case 0x6d99b20:
        assert(car);
        r[0] = hasNitrous;
        break;
    case 0x6d95000:
        assert(car && v[2] == 0x3f800000);
        put(component + 0xa4, 45.f);
        break;
    default:
        std::cerr << "Unexpected native " << std::hex << a - base << "\n";
        assert(false);
    }
    return 0;
}
} // namespace
int main(int argc, char **argv) {
    assert(argc == 2);
    std::ifstream in(argv[1], std::ios::binary);
    in.seekg(0x4000);
    in.read(reinterpret_cast<char *>(data.data()), 0x8f692dc);
    assert(in);
    assert(kk_bind(base, 0x8f692dc, reader, nullptr) == 6827);
    put(0x9ece1d0 + 16, base + 0x53775c0);
    put(0x9ece1d0 + 24, base + 0x5377ac0);
    put(0x9ece1d0 + 32, base + 0x5377d50);
    put(0x9ece1d0 + 48, base + 0x53780c0);
    put(0xdcdbcb0, base + 0xb100000);
    put(0xb100020, base + 0xb200000);
    put(0xdcebce0, base + 0xb300000);
    put(0xb30009c, 0x40000u);
    put(0xdcdbc74, 32u);
    put(0xdcdbc80, base + 0xb310000);
    put(0xdcdbc90, base + 0xb320000);
    put(0xb320120, base + component);
    put(0xb320128, uint64_t(0x200));
    put(component + 0xc4, 2u);
    put(component + 0xc8, base + tanks);
    put(component + 0xa8, 45.f);
    writeTanks();
    put(0xd796a00, 3u);
    put(0xd796a38, base + 0xb450000);
    put(0xd796aa0, 4u);
    put(0xb450000, 0xcf3a0f21u);
    put(0xb450038, 0x2f55e2beu);
    put(0xb450070, 0xfa4d667fu);
    Game game{base, reader, cheat, patch};
    std::set<int> tested;
    auto exec = [&](int id) {
        tested.insert(id);
        return Execute(id, game);
    };
    Invalidate();
    assert(State(GodOn) == -1 && exec(Heal) == -3);
    assert(!kk_enter_tick(dispatch, nullptr));
    assert(exec(GiveWeapons) == -8);
    assert(exec(SpawnBase) == -4 && exec(QuickSanchez) == -4);
    testModels(game);
    assert(exec(Inspect) == 1 && State(Inspect) == 23);
    assert(exec(Heal) == 1 && hp == 150);
    hp = 1;
    assert(exec(HealRepair) == 3 && hp == 150);
    assert(exec(GodOn) == 1 && !playerDamage && State(GodOn) == 1);
    assert(exec(GodOn) == 1 && playerDamage);
    assert(exec(Stamina) == 1 && drain == 0 && exec(Stamina) == 1 && drain == .65f);
    assert(exec(RefreshExtras) == 1 && exec(Invisible) == 1 && !visible && exec(Invisible) == 1 && visible);
    assert(exec(Scuba) == 1 && State(Scuba) == 1 && exec(Scuba) == 1 && State(Scuba) == 0);
    data[0x248edb5] ^= 1;
    assert(exec(Scuba) == -5);
    data[0x248edb5] ^= 1;
    assert(exec(ReadTime) == 1 && exec(AdvanceHour) == 1 && hour == 0 && minute == 41);
    assert(exec(Noon) == 1 && hour == 12 && minute == 0 && exec(Sunset) == 1 && hour == 19);
    assert(exec(Midnight) == 1 && !hour && exec(Morning) == 1 && hour == 7);
    assert(exec(Freeze) == 1 && State(Freeze) == 1 && exec(Freeze) == 1 && State(Freeze) == 0);
    assert(exec(NeverWanted) == 1 && !stars && !cap && exec(WantedUp) == -4);
    assert(exec(NeverWanted) == 1 && cap == 5);
    cap = 0;
    assert(exec(NeverWanted) == -4);
    cap = 5;
    stars = 3;
    assert(exec(ReadWanted) == 1 && exec(WantedUp) == 1 && stars == 4 && exec(WantedDown) == 1 && stars == 3);
    assert(exec(ClearWanted) == 1 && stars == 0 && exec(WantedDown) == -4);
    assert(exec(ReadWeather) == 1 && exec(CycleWeather) == 4 && State(ReadWeather) == 1);
    put(0xd796aa0, 0u);
    assert(exec(CycleWeather) == -4);
    put(0xd796aa0, 4u);
    assert(exec(Clear) == 4 && exec(Rain) == 4 && exec(Thunder) == 4 && exec(WeatherAuto) == 2);
    put(0xb450038, 0u);
    assert(exec(Rain) == -4);
    put(0xd796a54, 1u);
    put(0xd796a58, base + 0xb451000);
    put(0xb451000, 0x2f55e2beu);
    put(0xb451004, 101u);
    put(0xb450038, 101u);
    assert(exec(Rain) == 4);
    assert(exec(RefreshWeapons) == 1 && exec(InfiniteAmmoOn) == 1 && infinite && exec(InfiniteAmmoOn) == 1 &&
           !infinite);
    assert(exec(NoReloadOn) == 1 && clip && exec(NoReloadOn) == 1 && !clip);
    assert(exec(Ammo) == 1 && rounds == 80 && exec(RefillClip) == 2);
    held = false;
    rounds = 20;
    assert(exec(Ammo) == 1 && rounds == 80);
    carried = false;
    assert(exec(Ammo) == -4);
    carried = true;
    assert(exec(FuelStatus) == 1 && State(FuelStatus) == 18 && State(FuelOn) == 0);
    assert(exec(FuelOn) == 1 && minimum == 1 && level == 50 && State(FuelOn) == 1);
    assert(exec(FuelOn) == 1 && minimum == 0 && State(FuelOn) == 0);
    level = 1;
    writeTanks();
    assert(exec(Refuel) == 1 && level == 50);
    assert(exec(VehicleGodOn) == 1 && !carDamage && playerDamage && burst);
    assert(exec(VehicleGodOn) == 1 && carDamage && exec(TyresOn) == 1 && !burst && exec(TyresOn) == 1 &&
           burst);
    assert(exec(EngineRepair) == 1 && engine == 1 && body == .2f && exec(BodyRepair) == 1 && body == 1);
    engine = .3f;
    assert(exec(Repair) == 1 && engine == 1);
    assert(exec(Nitrous) == 1);
    hasNitrous = false;
    assert(exec(Nitrous) == -4);
    int writes = mutations;
    put(tanks + 28, .3f);
    assert(exec(FuelOn) == -4 && mutations == writes);
    writeTanks();
    inCar = false;
    assert(exec(VehicleGodOn) == -4 && exec(FuelOn) == -4 && mutations == writes);
    inCar = true;
    refuse = true;
    rounds = 3;
    engine = .995f;
    assert(exec(Ammo) == -2 && exec(Repair) == -2 && exec(FuelOn) == -2 && exec(Noon) == -2 &&
           exec(Clear) == -2);
    assert(exec(GodOn) == -2 && exec(VehicleGodOn) == -2 && exec(InfiniteAmmoOn) == -2);
    refuse = false;
    dead = true;
    assert(exec(Heal) == -4);
    dead = false;
    valid = false;
    assert(exec(Heal) == -4);
    valid = true;
    int before = cheats;
    data[0x53775f0] ^= 1;
    assert(exec(HealRepair) == -5);
    data[0x9ece1d0 + 24] ^= 1;
    assert(exec(WantedUp) == -5 && cheats == before);
    int n = calls;
    game.blocked = FuelPatch | HealthPatch | OxygenPatch;
    assert(exec(FuelOn) == -5 && exec(Heal) == -5 && exec(Scuba) == -5);
    for (int id : {0, 4, 999, 2000, 3000, 1164})
        assert(Execute(id, game) == -4);
    assert(n == calls);
    std::set<int> ids;
    for (auto &c : cats)
        for (int i = 0; i < c.count; ++i)
            assert(ids.insert(c.rows[i].id).second);
    assert(ids == tested);
    kk_leave_tick();
    kk_unbind();
    std::cout << "PASS: " << tested.size()
              << " unique menu actions exercised, flags, readback failures, handler corruption and patch "
                 "conflicts\n";
}

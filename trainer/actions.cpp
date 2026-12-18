// Story mode only. All calls run inside the single guest-thread dispatch lease.
#include "actions.hpp"
#include "spawn.hpp"
#include "bridge.h"
#include "sdk/nativecaller.h"
#include <array>
#include <atomic>
#include <cmath>
#include <stdexcept>

namespace KK {
namespace {
constexpr int matched = 1, accepted = 2, mismatch = -2, unavailable = -4, conflict = -5;
std::array<std::atomic<int>, Limit> state{};
template <class R, class... A> R call(uint64_t id, A... args) {
    if (!nativeExists(id))
        throw std::runtime_error("unbound");
    if constexpr (std::is_void_v<R>) {
        vh::invoke<void>(id, args...);
        if (kk_last_status())
            throw std::runtime_error("dispatch");
    } else {
        R value = vh::invoke<R>(id, args...);
        if (kk_last_status())
            throw std::runtime_error("dispatch");
        return value;
    }
}
template <class T> bool read(const Game &g, uint64_t addr, T &value) {
    return addr >= 0x10000 && addr <= 0x7fffffffffffULL - sizeof(T) &&
           g.read(nullptr, addr, &value, sizeof value) == 0;
}
template <class T> bool at(const Game &g, uint64_t offset, T &value) {
    return read(g, g.base + offset, value);
}
struct Handler {
    int slot;
    uint32_t rva, size, digest;
};
// Whole handler bodies, including the wanted thunks and their destinations.
constexpr Handler handlers[] = {{2, 0x53775c0, 0x500, 0x427014f6},
                                {3, 0x5377ac0, 0x290, 0xabcf3a22},
                                {4, 0x5377d50, 0x370, 0x874245b5},
                                {6, 0x53780c0, 0x1e0, 0xca0c9198}};
bool invokeCheat(const Game &g, int slot) {
    uint64_t ped = 0, object = 0;
    if (!g.cheat || !CheckHandler(g, slot) || !at(g, 0xdcdbcb0, ped) || !read(g, ped + 0x20, object) ||
        !object)
        return false;
    for (auto h : handlers)
        if (h.slot == slot) {
            g.cheat(g.base + h.rva);
            return true;
        }
    return false;
}
bool exists(Entity entity) { return entity.a && call<int>(0xD1F0E9882BD42914ULL, entity) == 1; }
bool fraction(float x) { return std::isfinite(x) && x >= 0 && x <= 1.01f; }
bool full(float x) { return fraction(x) && x >= .99f; }

struct Flag {
    int id;
    uint64_t get, set;
    bool invert;
};
// A damage flag is reversible. Never invoke ped-health functions on a vehicle,
// change unrelated flags or run an ongoing repair job.
constexpr Flag damage{GodOn, 0x0D0FFA028A20618CULL, 0x46F179E0F2F92ADDULL, true};
constexpr Flag carDamage{VehicleGodOn, damage.get, damage.set, true};
constexpr Flag tyres{TyresOn, 0x04A118052839F2CCULL, 0xCAEF901A142F5B16ULL, true};
constexpr Flag visibility{Invisible, 0x805BFB3500369134ULL, 0x37B27ED0E86B4B03ULL, true};
constexpr Flag reserve{InfiniteAmmoOn, 0xBA8D5AFA8221D032ULL, 0xB97496400434A90CULL, false};
constexpr Flag clip{NoReloadOn, 0xA4B340BDB0255DE6ULL, 0x494358BE0455E1F9ULL, false};
int flag(Entity e, Flag f, bool toggle) {
    auto query = [&]() {
        int v = call<int>(f.get, e);
        int actual = (v == 0 || v == 1) ? v ^ int(f.invert) : -1;
        state[f.id] = actual;
        return actual;
    };
    int before = query();
    if (before < 0)
        return unavailable;
    if (!toggle)
        return matched;
    state[f.id] = -1;
    call<void>(f.set, e, (1 - before) ^ int(f.invert));
    return query() == 1 - before ? matched : mismatch;
}

int stamina(Ped p, bool toggle) {
    // Save an existing mission multiplier; never guess one on restore.
    static Ped owner{};
    static float saved = 0;
    auto query = [&]() {
        float x = call<float>(0xA65F76A47DA0922AULL, p);
        state[Stamina] = std::isfinite(x) && x >= 0 ? int(x == 0) : -1;
        return x;
    };
    float before = query();
    if (state[Stamina] < 0)
        return unavailable;
    if (!toggle)
        return matched;
    if (owner.valid() && owner != p) {
        if (exists(owner))
            return unavailable;
        owner = {};
    }
    if (!before && !owner.valid())
        return unavailable;
    if (before > 0) {
        owner = p;
        saved = before;
    }
    float target = before > 0 ? 0 : saved;
    state[Stamina] = -1;
    call<void>(0x7A276DB410A5C2DDULL, p, target);
    if (query() != target)
        return mismatch;
    if (target > 0)
        owner = {};
    return matched;
}

int health(const Game &g, Ped p, int id) {
    auto hp = [&]() { return call<int>(0x158C3F087DC97878ULL, p); };
    int before = hp(), maximum = call<int>(0x92E8F3C3EA28A89FULL, p, 0);
    if (before <= 0 || before > 100000 || maximum <= 0 || maximum > 100000)
        return unavailable;
    if (id == Inspect) {
        state[Inspect] = before;
        flag(p, damage, false);
        stamina(p, false);
        return matched;
    }
    if (id == HealRepair) {
        // The cheat also follows the last vehicle pointer even on foot.
        // Refuse stale/unreadable references before handing off to the game.
        uint64_t vehicle = 0;
        uint32_t handle = 0;
        if (!at(g, 0xdcebce0, vehicle) ||
            (vehicle && (!read(g, vehicle + 0x9c, handle) || (handle & 0x3e0000) != 0x40000)))
            return unavailable;
        if (!invokeCheat(g, 2))
            return conflict;
    } else
        call<void>(0x742054EA53D89812ULL, p, maximum, Entity{}, 0, 0);
    int after = hp();
    if (after > 0 && after <= 100000)
        state[Inspect] = after;
    if (after != maximum)
        return mismatch;
    return id == HealRepair ? 3 : matched; // no independent proof of armour or repair
}

int ammo(Ped p) {
    auto carried = [&](uint32_t h) {
        return h && call<int>(0xA30CCB4C6C838EE9ULL, h) && call<int>(0x2BD74AAD0D65E791ULL, p, h);
    };
    auto weapon = call<uint32_t>(0xA8FED2547BDA3A0FULL, p);
    if (!carried(weapon)) {
        // GET_CURRENT_PED_WEAPON writes its result at *args[2] (0x6d7da26).
        // Validate that hash independently, even when the status cell is zero.
        alignas(16) uint32_t current[4]{};
        call<void>(0x465FE2ABC5781BB4ULL, p, current, 0, 0);
        if (!carried(current[0]))
            return unavailable;
        weapon = current[0];
    }
    auto type = call<uint32_t>(0xCD94608B80152C74ULL, p, weapon);
    alignas(16) int capacity[4]{};
    if (!type || !call<int>(0x85DF36CC23E9EDD3ULL, p, capacity, weapon) || capacity[0] <= 0 ||
        capacity[0] > 100000)
        return unavailable;
    auto count = [&]() { return call<int>(0xAA86B93EC62DDFCEULL, p, type); };
    int before = count();
    if (before < 0 || before > capacity[0])
        return unavailable;
    if (before != capacity[0])
        call<void>(0xEE189281A02E1E0FULL, p, type, capacity[0], 0u);
    return count() == capacity[0] ? matched : mismatch;
}

int wantedLevel(Ped p, int id, const Game &g) {
    auto query = [&]() {
        int w = call<int>(0xF6740262543ACD06ULL, p);
        return state[ReadWanted] = (w >= 0 && w <= 6 ? w : -1);
    };
    int before = query();
    if (before < 0)
        return unavailable;
    static int savedCap = -1;
    auto readCap = []() { return call<int>(0x1D4867B52FB3052EULL); };
    const int cap = readCap();
    if (cap < 0 || cap > 6)
        return unavailable;
    if (cap > 0)
        savedCap = -1; // a story change supersedes our old snapshot
    state[NeverWanted] = int(cap == 0);
    if (id == ReadWanted)
        return matched;
    if (id == NeverWanted) {
        if (!cap && savedCap < 1)
            return unavailable; // never undo a game-imposed cap
        if (cap)
            savedCap = cap;
        const int desired = cap ? 0 : savedCap;
        call<void>(0x11DC91E6D75B42D3ULL, desired);
        if (readCap() != desired)
            return mismatch;
        state[NeverWanted] = int(desired == 0);
        if (desired) {
            savedCap = -1;
            return matched;
        }
        call<void>(0x6D738559B1B46693ULL, p);
        return query() == 0 ? matched : mismatch;
    }
    int target = 0;
    if (id == ClearWanted)
        call<void>(0x6D738559B1B46693ULL, p);
    else {
        target = before + (id == WantedUp ? 1 : -1);
        if (target < 0 || target > cap)
            return unavailable;
        if (!invokeCheat(g, id == WantedUp ? 3 : 4))
            return conflict;
    }
    return query() == target ? matched : mismatch;
}

int clockAction(const Game &g, int id) {
    auto query = [&]() {
        int h = call<int>(0x3D4E6E6637D30DF7ULL), m = call<int>(0x47DC2440B1E9DDCEULL);
        return state[ReadTime] = (h >= 0 && h < 24 && m >= 0 && m < 60 ? h * 60 + m : -1);
    };
    auto pause = [&]() {
        uint8_t paused = 0;
        return state[Freeze] = (at(g, 0xc354ba0, paused) && paused < 2 ? int(paused) : -1);
    };
    int before = query();
    if (before < 0)
        return unavailable;
    int frozen = pause();
    if (id == ReadTime)
        return matched;
    if (id == Freeze) {
        if (frozen < 0)
            return unavailable;
        call<void>(0x6D40C881B2E5A6F3ULL, 1 - frozen, 0);
        return pause() == 1 - frozen ? matched : mismatch;
    }
    int target = id == AdvanceHour ? (before + 60) % 1440
                                   : 60 * (id == Morning  ? 7
                                           : id == Noon   ? 12
                                           : id == Sunset ? 19
                                                          : 0);
    call<void>(0x04D21127C5AD3A60ULL, target / 60, target % 60, 0, 0);
    return query() == target ? matched : mismatch;
}

struct Weather {
    uint32_t current, next;
};
int weatherAction(const Game &g, int id) {
    uint32_t count = 0, length = 0, cursor = 0;
    Weather before{}, after{};
    auto query = [&](Weather &w) {
        if (!at(g, 0xd796d10, w) || w.current >= count || w.next >= count)
            return false;
        state[ReadWeather] = w.current;
        return true;
    };
    if (!at(g, 0xd796a00, count) || !count || count > 512 || !query(before))
        return unavailable;
    if (id == ReadWeather)
        return matched;
    if (id == WeatherAuto) {
        call<void>(0xECE1B51627A201A3ULL);
        return accepted;
    }
    if (id != CycleWeather) {
        // am_clear, am_rain, am_thunder_storm. Mirror the forward alias walk
        // and 56-byte row comparison in SET_WEATHER_TYPE before any mutation.
        uint32_t wanted = id == Clear ? 0xcf3a0f21 : id == Rain ? 0x2f55e2be : 0xfa4d667f;
        uint32_t resolved = wanted, aliases = 0;
        uint64_t table = 0, pairs = 0;
        if (!at(g, 0xd796a38, table) || !table || !at(g, 0xd796a54, aliases) || aliases > 512 ||
            (aliases && (!at(g, 0xd796a58, pairs) || !pairs)))
            return unavailable;
        for (unsigned i = 0; i < aliases; i++) {
            uint32_t pair[2]{};
            if (!read(g, pairs + 8ull * i, pair))
                return unavailable;
            if (pair[0] == resolved)
                resolved = pair[1];
        }
        for (unsigned i = 0; i < count; ++i) {
            uint32_t hash = 0;
            if (!read(g, table + 56ull * i, hash))
                return unavailable;
            if (hash != resolved)
                continue;
            call<void>(0x01F6A4A5A6E8B0E5ULL, wanted, 1, 1, 0, 0.f, 0, 1);
            return query(after) && after.current == i && after.next == i ? 4 : mismatch;
        }
        return unavailable;
    }
    // The game divides by both counts and indexes the inline sequence.
    if (!at(g, 0xd796aa0, length) || !length || length > 0x310 - 0xa4 || !at(g, 0xd796d7c, cursor) ||
        cursor >= length)
        return unavailable;
    if (!invokeCheat(g, 6))
        return conflict;
    if (!query(after))
        return mismatch;
    return before.current != after.current || before.next != after.next ? 4 : mismatch;
}

// Read-only equivalent of the powertrain lookup at 0x28bdb0. Never write via
// component pointers. Validate against native totals on the current car.
uint64_t powertrain(const Game &g) {
    uint64_t car = 0, indices = 0, components = 0, base = 0, stride = 0;
    uint32_t h = 0, width = 0;
    uint16_t index = 0;
    if (!at(g, 0xdcebce0, car) || !read(g, car + 0x9c, h) || (h & 0x3e0000) != 0x40000 ||
        !at(g, 0xdcdbc74, width) || width <= 18 || width > 4096 || !at(g, 0xdcdbc80, indices) || !indices ||
        !read(g, indices + 2ull * ((h & 0x1ffff) * width + 18), index) || index == 0xffff ||
        !at(g, 0xdcdbc90, components) || !components || !read(g, components + 0x120, base) || !base ||
        !read(g, components + 0x128, stride) || stride < 0xd0 || stride > 0x100000)
        return 0;
    return base + index * stride;
}
struct Fuel {
    float capacity = 0, level = 0, minimum = -1;
    uint64_t tanks = 0;
    uint32_t count = 0;
};
bool fuel(const Game &g, Vehicle car, Fuel &f) {
    alignas(16) float capacity[4]{}, level[4]{};
    call<void>(0x9D3825FF88C2ACF0ULL, car, capacity, level);
    f.capacity = *capacity;
    f.level = *level;
    if (!std::isfinite(f.capacity) || f.capacity <= 0 || !fraction(f.level / f.capacity))
        return false;
    state[FuelStatus] = int(std::lround(100 * f.level / f.capacity));
    uint64_t component = powertrain(g);
    if (!component || !read(g, component + 0xc4, f.count) || !f.count || f.count > 8 ||
        !read(g, component + 0xc8, f.tanks) || !f.tanks)
        return true;
    float total = 0, current = 0, minimum = 0;
    for (unsigned i = 0; i < f.count; ++i) {
        float tank[3]{};
        if (!read(g, f.tanks + 20ull * i, tank) || !fraction(tank[2]) || (i && minimum != tank[2]))
            return true;
        total += tank[0];
        current += tank[1];
        minimum = tank[2];
    }
    if (total == f.capacity && current == f.level && (minimum == 0 || minimum == 1)) {
        f.minimum = minimum;
        state[FuelOn] = int(minimum);
    }
    return true;
}
int vehicleAction(const Game &g, Ped p, int id) {
    if (!call<int>(0xE2DA35F466854298ULL, p, 0, 0, 0))
        return unavailable;
    Vehicle v = call<Vehicle>(0xE5D157829F6B52FEULL, p, 0);
    if (!exists(v) || v == p)
        return unavailable;
    if (id == VehicleGodOn)
        return flag(v, carDamage, true);
    if (id == TyresOn)
        return flag(v, tyres, true);
    if (id == Nitrous) {
        uint64_t component = powertrain(g);
        float capacity = 0, level = 0;
        if (!component || !call<int>(0xCAC43A3DF62352DDULL, v) || !read(g, component + 0xa8, capacity) ||
            !std::isfinite(capacity) || capacity <= 0)
            return unavailable;
        call<void>(0xF8608BD96BB7A1E7ULL, v, 1.f);
        return component == powertrain(g) && read(g, component + 0xa4, level) && level == capacity ? matched
                                                                                                   : mismatch;
    }
    if (id == FuelStatus || id == FuelOn || id == Refuel) {
        if (id == FuelStatus) {
            flag(v, carDamage, false);
            flag(v, tyres, false);
        }
        Fuel before, after;
        if (!fuel(g, v, before))
            return unavailable;
        if (id == FuelStatus)
            return matched;
        if (id == FuelOn) {
            if (before.minimum < 0)
                return unavailable;
            call<void>(0x6B5AE56CDDA2D72AULL, v, 1.f - before.minimum);
        } else
            call<void>(0x27AF2B2CB362AC7BULL, v, 1.f);
        state[FuelOn] = state[FuelStatus] = -1;
        if (!fuel(g, v, after) || before.capacity != after.capacity)
            return mismatch;
        if (id == FuelOn && (before.tanks != after.tanks || before.count != after.count ||
                             after.minimum != 1.f - before.minimum))
            return mismatch;
        return (id == FuelOn && before.minimum == 1) || full(after.level / after.capacity) ? matched
                                                                                           : mismatch;
    }
    auto engine = [&]() { return call<float>(0xBC4DDF7E6F240053ULL, v); };
    auto body = [&]() { return call<float>(0x81CC3E91BDEEC47AULL, v); };
    if (!fraction(engine()) || !fraction(body()))
        return unavailable;
    if (id == Repair)
        call<void>(0x562E51A9867EED7DULL, v);
    if (id == EngineRepair)
        call<void>(0x74B9AB107423A466ULL, v, 1.f);
    if (id == BodyRepair)
        call<void>(0x0D73985FAA33551BULL, v, 1.f);
    // Do not label an unchanged 99%-healthy engine as a successful repair.
    return (id == BodyRepair || engine() == 1.f) && (id == EngineRepair || body() == 1.f) ? matched
                                                                                          : mismatch;
}
int oxygen(const Game &g, bool toggle) {
    // Single opcode at the conditional skip, never a multi-byte live patch.
    static bool owned = false;
    auto query = [&]() {
        uint8_t bytes[9]{};
        if (!at(g, 0x248edb1, bytes) || bytes[0] != 0xf6 || bytes[1] != 0xc1 || bytes[2] != 1 ||
            bytes[4] != 4 || bytes[5] != 0xc5 || bytes[6] != 0xf8 || bytes[7] != 0x28 || bytes[8] != 0xc8 ||
            bytes[3] != (owned ? 0xeb : 0x75))
            return false;
        state[Scuba] = owned;
        return true;
    };
    if (!query())
        return conflict;
    if (!toggle)
        return matched;
    if (!g.scuba || !g.scuba(!owned))
        return conflict;
    owned = !owned;
    state[Scuba] = -1;
    return query() ? matched : mismatch;
}
} // namespace

bool CheckHandler(const Game &g, int slot) {
    for (auto h : handlers)
        if (h.slot == slot) {
            uint64_t ptr = 0;
            uint8_t bytes[0x500];
            if (!at(g, 0x9ece1d0 + 8 * slot, ptr) || ptr != g.base + h.rva ||
                g.read(nullptr, ptr, bytes, h.size))
                return false;
            uint32_t hash = 2166136261u;
            for (unsigned i = 0; i < h.size; ++i)
                hash = (hash ^ bytes[i]) * 16777619u;
            return hash == h.digest;
        }
    return false;
}
int State(int id) { return id < Limit && Valid(id) ? state[id].load() : -1; }
void Invalidate() {
    for (auto &x : state)
        x = -1;
}
static int perform(int id, const Game &g) {
    auto row = Find(id);
    if (!row || !g.base || !g.read)
        return unavailable;
    if (id == GiveWeapons && (g.blocked & MissingWheel))
        return -8;
    if (g.blocked & (Collision | row->conflicts))
        return conflict;
    try {
        Ped p = call<Ped>(0x6471F11FF69D8A77ULL);
        if (!exists(p) || call<int>(0x18AFB44582A4E077ULL, p))
            return unavailable;
        if (Spawning(id))
            return Stream(g, id);
        switch (id) {
        case GiveWeapons:
            if (!g.phone || !WheelEnabled(g))
                return -8;
            return g.phone(true);
        case Inspect:
        case Heal:
        case HealRepair:
            return health(g, p, id);
        case GodOn:
            return flag(p, damage, true);
        case Stamina:
            return stamina(p, true);
        case Invisible:
            return flag(p, visibility, true);
        case Scuba:
            return oxygen(g, true);
        case RefreshExtras:
            flag(p, visibility, false);
            return (g.blocked & OxygenPatch) ? matched : oxygen(g, false);
        case RefreshWeapons:
            if (flag(p, reserve, false) != matched)
                return unavailable;
            return flag(p, clip, false);
        case InfiniteAmmoOn:
            return flag(p, reserve, true);
        case NoReloadOn:
            return flag(p, clip, true);
        case Ammo:
            return ammo(p);
        case RefillClip:
            return call<int>(0x543FAA0BF5D54848ULL, p) ? accepted : unavailable;
        case ClearWanted:
        case NeverWanted:
        case WantedUp:
        case WantedDown:
        case ReadWanted:
            return wantedLevel(p, id, g);
        case ReadTime:
        case Morning:
        case Noon:
        case Sunset:
        case Midnight:
        case Freeze:
        case AdvanceHour:
            return clockAction(g, id);
        case ReadWeather:
        case CycleWeather:
        case Clear:
        case Rain:
        case Thunder:
        case WeatherAuto:
            return weatherAction(g, id);
        case VehicleGodOn:
        case TyresOn:
        case FuelStatus:
        case Refuel:
        case FuelOn:
        case Repair:
        case BodyRepair:
        case EngineRepair:
        case Nitrous:
            return vehicleAction(g, p, id);
        }
    } catch (const std::exception &) {
        return -3;
    }
    return unavailable;
}
int Execute(int id, const Game &g) {
    const auto result = perform(id, g);
    if (result != streaming)
        CancelStream(g);
    return result;
}
} // namespace KK

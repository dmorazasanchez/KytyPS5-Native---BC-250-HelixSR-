// Independent port using the game's own streaming and cheat vehicle routines.
// No VM task construction, additional hooks, or writes through entity pointers.
#include "spawn.hpp"
#include <algorithm>
#include <array>
#include <atomic>

namespace KK {
namespace {
constexpr uint64_t registry = 0xe561800, lastVehicle = 0xa753e4c;
constexpr uint32_t none = 0x1ffff;
template <class T> bool load(const Game &g, uint64_t addr, T &out) {
    return addr >= 65536 && addr < 0x800000000000ULL - sizeof out && !g.read(nullptr, addr, &out, sizeof out);
}
bool valid(const Game &g, Guard item) {
    std::array<uint8_t, 0x1a80> bytes;
    if (item.size > bytes.size() || g.read(nullptr, g.base + item.rva, bytes.data(), item.size))
        return false;
    const auto digest = Fingerprint(bytes.data(), item.size);
    return digest == item.digest || (item.linuxTlsDigest && digest == item.linuxTlsDigest);
}

bool resolve(const Game &g, uint64_t key, uint32_t &value) {
    uint32_t count = 0, size = 0, excluded = 0;
    uint64_t keys = 0, values = 0, denied = 0;
    if (!load(g, g.base + registry + 4, count) || !count || count > 0x10000)
        return false;
    const auto bucket = g.base + registry + 8 + (key % count) * 88;
    if (!load(g, bucket + 4, size) || size > 65536 || !load(g, bucket + 8, keys) ||
        !load(g, bucket + 24, values))
        return false;
    // Search in small contiguous chunks to avoid a syscall per model.
    auto find = [&]() {
        std::array<uint64_t, 128> part;
        for (unsigned first = 0; first < size; first += part.size()) {
            size_t n = std::min<size_t>(size - first, part.size());
            if (!keys || !values || g.read(nullptr, keys + first * 8, part.data(), n * 8))
                return false;
            for (size_t j = 0; j < n; ++j)
                if (part[j] == key)
                    return load(g, values + 4 * (first + j), value);
        }
        uint16_t length = 0;
        uint64_t records = 0;
        if (!load(g, bucket + 0x50, length) || !load(g, bucket + 0x48, records) || !records)
            return false;
        // Secondary sorted index of 16-byte records.
        unsigned lo = 0, hi = length;
        while (lo < hi) {
            unsigned mid = lo + (hi - lo) / 2;
            uint64_t k = 0;
            if (!load(g, records + 16 * mid, k))
                return false;
            if (key == k)
                return load(g, records + 16 * mid + 8, value);
            if (key < k)
                hi = mid;
            else
                lo = mid + 1;
        }
        return false;
    };
    if (!find() || !load(g, bucket + 36, excluded) || excluded > 65536)
        return false;
    if (!excluded)
        return true;
    if (!load(g, bucket + 40, denied) || !denied)
        return false;
    std::array<uint32_t, 256> entries;
    for (unsigned first = 0; first < excluded; first += entries.size()) {
        size_t n = std::min<size_t>(excluded - first, entries.size());
        if (g.read(nullptr, denied + first * 4, entries.data(), n * 4))
            return false;
        for (size_t j = 0; j < n; ++j)
            if (!((entries[j] ^ value) & 0x3fffff))
                return false;
    }
    return true;
}

SpawnOps functions(const Game &g) {
    if (g.ops)
        return *g.ops;
    return {reinterpret_cast<decltype(SpawnOps::request)>(g.base + 0x1908520),
            reinterpret_cast<decltype(SpawnOps::loaded)>(g.base + 0x693730),
            reinterpret_cast<decltype(SpawnOps::ready)>(g.base + 0x685df0),
            reinterpret_cast<decltype(SpawnOps::release)>(g.base + 0x6b9da0),
            reinterpret_cast<decltype(SpawnOps::spawn)>(g.base + 0x5378380),
            [](uint64_t addr, uint32_t expected, uint32_t desired) {
                return std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t *>(addr))
                    .compare_exchange_strong(expected, desired);
            }};
}
} // namespace
bool WheelEnabled(const Game &g) {
    for (auto item : wheelPatch)
        if (!valid(g, item))
            return false;
    return true;
}
void CancelStream(const Game &g) {
    if (!g.job || !g.job->key)
        return;
    if (g.job->ticket & 0x3fff) {
        if (!valid(g, streamCode[5]))
            return;
        functions(g).release(&g.job->ticket);
    }
    *g.job = {};
}
int Stream(const Game &g, int id) {
    if (!g.job || !Spawning(id))
        return -4;
    auto &j = *g.job;
    const auto key = id == QuickSanchez ? 0x10d323d555ac74dbULL : models[id - SpawnBase].key;
    const auto ops = functions(g);
    uint64_t ped = 0, object = 0;
    if (!load(g, g.base + 0xdcdbcb0, ped) || !ped || !load(g, ped + 0x20, object) || !object)
        return -4;
    if (!j.key) {
        for (auto guard : streamCode)
            if (!valid(g, guard))
                return -5;
        if (!resolve(g, key, j.model))
            return -11;
        j.key = key;
        j.player = ped;
        j.deadline = g.millis + 6000;
        ops.request(&j.ticket, &j.model, reinterpret_cast<void *>(g.base + 0xcc64b30), 0, 9, 1, 0, j.extra);
        if (!(j.ticket & 0x3fff))
            return -11;
    }
    if (key != j.key || ped != j.player)
        return -4;
    auto readHandle = [&]() {
        uint32_t h = 0;
        if (!load(g, g.base + lastVehicle, h))
            return -2;
        if ((h & 0x3e0000) == 0x40000 && (h & none) != none && h != j.previous)
            return 6;
        return g.millis < j.deadline ? streaming : 7;
    };
    if (j.submitted)
        return readHandle();
    if (g.millis >= j.deadline)
        return -10;
    if (!(j.ticket & 0x3fff))
        return -11;
    if (!ops.loaded(&j.ticket) || !ops.ready(&j.ticket))
        return streaming;
    uint32_t current = 0;
    for (auto guard : streamCode)
        if (!valid(g, guard))
            return -5;
    if (!resolve(g, key, current) || current != j.model)
        return -11;
    if (!load(g, g.base + lastVehicle, j.previous) || !ops.replace(g.base + lastVehicle, j.previous, none))
        return -5;
    // The game otherwise deletes its previous cheat vehicle before creating this one.
    j.submitted = true;
    ops.spawn(key);
    ops.release(&j.ticket);
    j.ticket = 0;
    // Completion may run after the spawner returns. Never repeat the spawn.
    j.deadline = g.millis + 1000;
    return readHandle();
}
} // namespace KK

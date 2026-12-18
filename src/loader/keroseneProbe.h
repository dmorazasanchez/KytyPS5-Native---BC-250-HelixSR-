#pragma once
#include "keroseneActions.h"
#include <atomic>
#include <cstdio>
#include <filesystem>
#include <string_view>
#if defined(__linux__) && defined(__x86_64__)
#include <dlfcn.h>
#endif

namespace Loader::KeroseneProbe {
using StatusFn = int (*)();
using ActionFn = int (*)(int);
using TcbFn = void *(*)();
inline std::atomic<StatusFn> status_fn{nullptr};
inline ActionFn action_fn = nullptr, state_fn = nullptr;
inline StatusFn result_fn = nullptr;
inline std::atomic<int> rejected{0};
inline int Status() {
    auto f = status_fn.load(std::memory_order_acquire);
    return f ? f() : 0;
}
inline int Submit(int id) {
    int rc = status_fn.load() ? action_fn(id) : -1;
    rejected.store(rc);
    return rc;
}
inline int Result() {
    if (int rc = rejected.load())
        return rc;
    return status_fn.load() ? result_fn() : 0;
}
inline int State(int id) { return status_fn.load() ? state_fn(id) : -1; }

// Include live toggle candidates even when they are currently off. A
// restart-only selection does not own bytes until actually applied.
inline unsigned Conflict(uint64_t rva, size_t size, std::string_view name) {
    auto overlaps = [&](uint64_t start, size_t length) {
        return size && (rva <= start ? start - rva < size : rva - start < length);
    };
    if (overlaps(0x124f2d0, 17) || overlaps(0x9ece1d0, 128) || overlaps(0x53775c0, 0xce0) ||
        overlaps(0x6aad960, 8) ||
        (overlaps(0x8f67390, 6) && name.find("Time:") == std::string_view::npos &&
         !name.starts_with("Vehicle Auto-Repair")))
        return KK::Collision;
    for (const auto &guard : KK::streamCode)
        if (overlaps(guard.rva, guard.size))
            return KK::SpawnPatch;
    if (overlaps(0xa753e4c, 4))
        return KK::SpawnPatch;
    if (overlaps(0x248edb1, 9) || overlaps(0x248edcd, 9) || name.starts_with("Infinite Oxygen"))
        return KK::OxygenPatch;
    if (overlaps(0x368f590, 5) || name.starts_with("Infinite Health"))
        return KK::HealthPatch;
    if (overlaps(0x2427c08, 0x923e) || name.starts_with("Infinite Ammo"))
        return KK::AmmoPatch;
    if (overlaps(0x2e5dccd, 5) || name.starts_with("Infinite Stamina"))
        return KK::StaminaPatch;
    if (overlaps(0x220052f, 7) || overlaps(0x2201a21, 7) || name.starts_with("Infinite Fuel"))
        return KK::FuelPatch;
    if (overlaps(0x2200a6d, 7) || name.starts_with("Infinite Nitrous"))
        return KK::NitrousPatch;
    if (overlaps(0x121a540, 8) || overlaps(0x2200790, 7) || name.starts_with("Vehicle Auto-Repair") ||
        name.starts_with("No Engine Damage"))
        return KK::RepairPatch;
    if (overlaps(0x6aadf47, 6) || name.starts_with("Time:") || name.starts_with("Freeze Time"))
        return KK::ClockPatch;
    return 0;
}
// x86 single-byte branch replacement, serialized with the script lease.
// The caller validates the surrounding instructions and patch ownership.
template <class Flush> bool ToggleScuba(uint8_t &byte, bool on, Flush flush) {
    std::atomic_ref<uint8_t> opcode(byte);
    uint8_t expected = on ? 0x75 : 0xeb;
    uint8_t desired = on ? 0xeb : 0x75;
    if (!opcode.compare_exchange_strong(expected, desired))
        return false;
    if (flush())
        return true;
    if (opcode.compare_exchange_strong(desired, expected))
        (void)flush();
    return false;
}
inline int Install(const std::filesystem::path &path, uint64_t base, uint64_t text_size, TcbFn tcb,
                   KK::OfflineFn offline, KK::PatchFn patch, unsigned blocked, KK::PhoneFn phone,
                   KK::OriginalReadFn original, void* original_ctx) {
#if defined(__linux__) && defined(__x86_64__)
    if (!path.is_absolute() || path.filename() != "libkerosene_probe.so" || Status() != 0 || !offline ||
        !offline() || !original || (blocked & KK::Collision))
        return -10;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec) || ec)
        return -11;
    void *lib = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        std::printf("Offline trainer: dlopen refused: %s\n", dlerror());
        return -12;
    }
    using InstallFn = int (*)(uint64_t, uint64_t, TcbFn, KK::OfflineFn, KK::PatchFn, unsigned, KK::PhoneFn, KK::OriginalReadFn, void*);
    auto install = reinterpret_cast<InstallFn>(dlsym(lib, "kk_probe_install"));
    auto status = reinterpret_cast<StatusFn>(dlsym(lib, "kk_probe_status"));
    auto abi = reinterpret_cast<unsigned (*)()>(dlsym(lib, "kk_action_abi"));
    auto action = reinterpret_cast<ActionFn>(dlsym(lib, "kk_action_request"));
    auto result = reinterpret_cast<StatusFn>(dlsym(lib, "kk_action_result"));
    auto state = reinterpret_cast<ActionFn>(dlsym(lib, "kk_action_state"));
    if (!install || !status || !abi || !action || !result || !state || abi() != KK::Abi) {
        dlclose(lib);
        return -13;
    }
    const int rc = install(base, text_size, tcb, offline, patch, blocked, phone, original, original_ctx);
    if (rc == 0) {
        // Publish only after all exports have been validated. Keep the
        // module resident for the lifetime of the guest trampoline.
        action_fn = action;
        result_fn = result;
        state_fn = state;
        status_fn.store(status, std::memory_order_release);
    } else if (rc != -99)
        dlclose(lib);
    return rc;
#else
    (void)path;
    (void)base;
    (void)text_size;
    (void)tcb;
    (void)offline;
    (void)patch;
    (void)blocked;
    (void)phone;
    (void)original;
    (void)original_ctx;
    return -14;
#endif
}
} // namespace Loader::KeroseneProbe

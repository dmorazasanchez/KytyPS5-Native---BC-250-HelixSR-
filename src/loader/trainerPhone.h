#pragma once
#include "keroseneActions.h"
#include <atomic>
#include <chrono>
#include <mutex>

// Temporary player-one sample overlay. Never changes the host controller's
// stored state. There is no worker thread or replay file.
namespace Loader::TrainerPhone {
class Sequence {
    std::mutex lock;
    int step = -1;
    KK::OfflineFn offline = nullptr;
    long long due = 0, expires = 0;
    int result = 0;
    int stop(int value) {
        active.store(false, std::memory_order_release);
        return result = value;
    }
    bool check(long long now) {
        if (!active.load())
            return false;
        if (now >= expires || !offline()) {
            stop(-9);
            return false;
        }
        return true;
    }

  public:
    std::atomic<bool> active{false};
    int command(bool start, KK::OfflineFn gate, long long now) {
        std::lock_guard guard(lock);
        if (!start) {
            check(now);
            return result;
        }
        if (!gate || !gate() || active.load())
            return -9;
        step = -1;
        offline = gate;
        due = now;
        expires = now + 4000;
        active.store(true, std::memory_order_release);
        return result = KK::playing;
    }
    uint32_t buttons(long long now, bool connected, uint32_t real) {
        std::lock_guard guard(lock);
        if (!check(now))
            return 0;
        if (!connected || real) {
            stop(-9);
            return 0;
        }
        // Hold both shoulders through the last Up release. Each press and
        // release must be observed in a separate read, even at low frame rates.
        constexpr uint32_t up = 0x10, right = 0x20, left = 0x80, shoulders = 0xc00;
        constexpr uint32_t code[] = {right, up, left, up, right, up, left, up, up};
        if (step < 0 && now < due)
            return 0;
        if (now >= due) {
            ++step;
            due = now + (step == 0 ? 180 : 95);
        }
        if (step >= 19) {
            stop(5);
            return 0;
        }
        return shoulders | ((step & 1) ? code[step / 2] : 0u);
    }
};
inline Sequence sequence;
inline long long Millis() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
} // namespace Loader::TrainerPhone

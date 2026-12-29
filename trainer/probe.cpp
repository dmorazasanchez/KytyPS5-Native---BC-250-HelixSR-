// One startup trampoline. No task engine, secondary hooks, timers or polling.
#include "bridge.h"
#include "identity.h"
#include "actions.hpp"
#include "spawn.hpp"
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>
#include <cerrno>
#include <fcntl.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>

namespace {
constexpr uint64_t script_rva = 0x124f2d0, frame_rva = 0xe799614;
constexpr size_t prologue_size = 17;
using ScriptCall = int64_t (*)(void *, void *, uint32_t, const uint64_t *, uint64_t *, uint32_t);
using GuestTcb = void *(*)();
ScriptCall original = nullptr;
GuestTcb tcb_get = nullptr;
uint64_t image = 0;
// A read-only descriptor opened before guest startup. GEM/TTM PFNMAP pages
// cannot be read with process_vm_readv, but support the mapping's vm_access.
// No writes via proc mem; the original guarded startup hook is unchanged.
struct ReaderFile {
    int fd = -1;
    ~ReaderFile() {
        if (fd >= 0)
            close(fd);
    }
} memory;

int rd(void *, uint64_t a, void *out, size_t n) {
    if (a < 0x10000 || !out || !n || n > 0x10000 || a > 0x7fffffffffffULL - n)
        return -1;
    iovec l{out, n}, r{reinterpret_cast<void *>(a), n};
    errno = 0;
    const auto got = process_vm_readv(getpid(), &l, 1, &r, 1, 0);
    if (got == ssize_t(n)) {
        return 0;
    }

    errno = 0;
    if (memory.fd >= 0 && pread(memory.fd, out, n, static_cast<off_t>(a)) == ssize_t(n)) {
        return 0;
    }

    memset(out, 0, n);
    return -1;
}
bool wr(uint64_t a, const void *p, size_t n) {
    iovec l{const_cast<void *>(p), n}, r{reinterpret_cast<void *>(a), n};
    if (process_vm_writev(getpid(), &l, 1, &r, 1, 0) == ssize_t(n))
        return true;
    std::printf("Offline trainer: startup write refused errno=%d\n", errno);
    return false;
}
template <class T> bool get(uint64_t a, T &v) { return rd(nullptr, a, &v, sizeof(v)) == 0; }
void absjmp(uint8_t *out, uint64_t dest) {
    out[0] = 0xff;
    out[1] = 0x25;
    memset(out + 2, 0, 4);
    memcpy(out + 6, &dest, 8);
}
// The guest ABI has a context header of three fields. Use aligned cells,
// no debugger call, and only the verified script thread. State/TLS must
// match the real invocation; never spoof a thread or make a raw task call.
struct NativeContext {
    uint64_t *args;
    uint64_t *ret;
    uint32_t argc;
    uint32_t pad;
};
static_assert(offsetof(NativeContext, argc) == 16);
int dispatch(void *, uint64_t addr, const uint64_t *args, uint32_t argc, uint64_t *ret, uint32_t retc) {
    if (addr < image || addr >= image + 0x8f692dc || argc > 32 || retc > 16)
        return -1;
    alignas(16) uint64_t in[32]{}, out[16]{};
    memcpy(in, args, argc * 8);
    NativeContext c{in, out, argc, 0};
    reinterpret_cast<void (*)(NativeContext *)>(addr)(&c);
    memcpy(ret, out, retc * 8);
    return 0;
}

KK::OfflineFn offline = nullptr;
KK::Game game{};
KK::VehicleStream vehicle{};
std::atomic<long long> next_poll{0};
uint32_t last_frame = 0;
enum Phase { Ready = 1, Queued = 6, Running = 7, Publishing = 8 };
std::atomic<int> status{0}, last_action_result{0}, action_id{0};
std::atomic<long long> expiry{0};
long long now() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
void finish(int result) {
    last_action_result.store(result);
    status.store(Ready, std::memory_order_release);
}
void game_cheat(uint64_t target) { reinterpret_cast<void (*)()>(target)(); }
extern "C" int64_t hook(void *t, void *f, uint32_t n, const uint64_t *a, uint64_t *r, uint32_t rc) {
    int expected = status.load(std::memory_order_acquire);
    const bool waiting = expected == KK::streaming;
    if (expected != Queued && !(waiting && now() >= next_poll.load()))
        return original(t, f, n, a, r, rc);
    if (!status.compare_exchange_strong(expected, Running))
        return original(t, f, n, a, r, rc);
    // Claim before calling through, including during recursive guest calls.
    const auto ptr = reinterpret_cast<uint64_t>(t);
    uint64_t entry = 0, instance = 0, cur = 0;
    uint8_t before = 0, after = 0;
    uint32_t frame = 0;
    const bool valid = ptr && get(ptr + 8, entry) && entry && get(ptr + 0x10, before) && before == 1;
    auto result = original(t, f, n, a, r, rc);
    const auto tcb = reinterpret_cast<uint64_t>(tcb_get());
    int id = action_id.load(), out = -1;
    if (waiting && (!vehicle.key || !KK::Spawning(id)))
        out = -4;
    else if (!waiting && now() >= expiry.load())
        out = -7;
    else if (offline() && valid && get(ptr + 8, instance) && entry == instance && get(ptr + 0x10, after) &&
             after == 2 && tcb >= 0x180 && get(tcb - 0x180, cur) && cur == ptr &&
             get(image + frame_rva, frame) && frame && kk_enter_tick(dispatch, nullptr) == 0) {
        game.millis = now();
        if (!waiting && vehicle.key)
            KK::CancelStream(game);
        if (waiting && frame == last_frame && game.millis < vehicle.deadline)
            out = KK::streaming;
        else if (!waiting && vehicle.key)
            out = -5;
        else
            out = KK::Execute(id, game);
        last_frame = frame;
        kk_leave_tick();
    }
    if (out == KK::streaming || (waiting && out == -1 && offline() && now() < vehicle.deadline)) {
        next_poll.store(now() + 16);
        status.store(KK::streaming, std::memory_order_release);
        return result;
    }
    if (out == KK::playing) {
        status.store(KK::playing, std::memory_order_release);
        return result;
    }
    // A lost offline/TLS gate cannot release a ticket on this thread. Discard
    // the operation and release only on the next verified script lease.
    if (out < 0)
        KK::Invalidate();
    std::printf("Offline trainer action %d result %d frame %u\n", id, out, frame);
    finish(out);
    return result;
}
} // namespace
extern "C" unsigned kk_action_abi() { return KK::Abi; }
extern "C" int kk_probe_status() {
    int s = status.load();
    if (s == KK::playing && status.compare_exchange_strong(s, Publishing)) {
        int result = game.phone(false);
        if (result == KK::playing)
            status.store(KK::playing);
        else
            finish(result);
        return status.load();
    }
    if (s == Queued && now() >= expiry.load() && status.compare_exchange_strong(s, Publishing)) {
        // Recheck after acquiring the lease in case a new request was published.
        if (now() >= expiry.load()) {
            KK::Invalidate();
            finish(-7);
        } else
            status.store(Queued);
    }
    return status.load();
}
extern "C" int kk_action_result() { return last_action_result.load(); }
extern "C" int kk_action_state(int id) {
    if (id == 0)
        return action_id.load();
    auto row = KK::Find(id);
    if (id == KK::GiveWeapons && (game.blocked & KK::MissingWheel))
        return -8;
    if (!row || (row->conflicts & game.blocked))
        return -2;
    return status.load() == Ready ? KK::State(id) : -1;
}
extern "C" int kk_action_request(int id) {
    auto row = KK::Find(id);
    if (!row || !offline || !offline())
        return -1;
    if (id == KK::GiveWeapons && (game.blocked & KK::MissingWheel))
        return -8;
    if (row->conflicts & game.blocked)
        return -5;
    int expected = Ready;
    if (!status.compare_exchange_strong(expected, Publishing))
        return -6;
    for (auto &c : KK::cats)
        if (c.rows[0].id == id)
            KK::Invalidate();
    last_action_result.store(0);
    action_id.store(id);
    expiry.store(now() + 3000);
    status.store(Queued, std::memory_order_release);
    return 0;
}
extern "C" int kk_probe_install(uint64_t b, uint64_t text_size, GuestTcb guest_tcb, KK::OfflineFn gate,
                                KK::PatchFn patch_fn, unsigned blocked, KK::PhoneFn phone,
                                kk_read_fn read_original, void* original_ctx) {
    // Called once, before the game entrypoint. Reject anything not matching
    // the exact image and prologue; no live patching or fallback hook.
    if (!gate || !gate() || (blocked & KK::Collision) || status.load() != 0 || !b || !guest_tcb ||
        text_size != 0x8f692dc || !read_original)
        return -1;
    if (memory.fd < 0)
        memory.fd = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
    if (memory.fd < 0) {
        std::printf("Kerosene probe: read-only self-memory unavailable errno=%d\n", errno);
        return -7;
    }
    uint8_t old[prologue_size]{}, original_prologue[prologue_size]{};
    if (read_original(original_ctx, b + script_rva, original_prologue, sizeof original_prologue) ||
        KK::Fingerprint(original_prologue, sizeof original_prologue) != expected_prologue ||
        rd(nullptr, b + script_rva, old, sizeof old) || memcmp(old, original_prologue, sizeof old))
        return -2;
    const int bindings = kk_bind_local(b, text_size, rd, nullptr, read_original, original_ctx);
    std::printf("Kerosene probe: runtime identity checks %d / 6827\n", bindings);
    if (bindings != 6827) {
        kk_unbind();
        return -3;
    }
    void *mem = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        kk_unbind();
        return -4;
    }
    auto *p = static_cast<uint8_t *>(mem);
    memcpy(p, old, sizeof old);
    absjmp(p + sizeof old, b + script_rva + sizeof old);
    if (mprotect(mem, 4096, PROT_READ | PROT_EXEC) != 0) {
        munmap(mem, 4096);
        kk_unbind();
        return -5;
    }
    original = reinterpret_cast<ScriptCall>(mem);
    image = b;
    tcb_get = guest_tcb;
    uint8_t patch[sizeof old];
    memset(patch, 0x90, sizeof patch);
    absjmp(patch, reinterpret_cast<uint64_t>(&hook));
    // process_vm_writev refuses a non-writable page. Never change protections
    // of guest pages or use a ptrace override. Verify and roll back partial writes.
    const bool wrote = wr(b + script_rva, patch, sizeof patch);
    uint8_t verify[sizeof old]{};
    if (!wrote || rd(nullptr, b + script_rva, verify, sizeof verify) || memcmp(patch, verify, sizeof patch)) {
        uint8_t cur[sizeof old]{};
        const bool same = !rd(nullptr, b + script_rva, cur, sizeof cur) && !memcmp(cur, old, sizeof old);
        if (!same && (!wr(b + script_rva, old, sizeof old) || rd(nullptr, b + script_rva, cur, sizeof cur) ||
                      memcmp(cur, old, sizeof old)))
            return -99;
        munmap(mem, 4096);
        original = nullptr;
        kk_unbind();
        return -6;
    }
    __builtin___clear_cache(reinterpret_cast<char *>(b + script_rva),
                            reinterpret_cast<char *>(b + script_rva + sizeof patch));
    offline = gate;
    game = {b, rd, game_cheat, patch_fn, blocked, phone, &vehicle};
    if (!phone || !KK::WheelEnabled(game))
        game.blocked |= KK::MissingWheel;
    KK::Invalidate();
    status.store(Ready, std::memory_order_release);
    std::printf("Kerosene probe: offline trainer installed; inactive until PS-menu request\n");
    std::fflush(stdout);
    return 0;
}

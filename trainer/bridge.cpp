#include "bridge.h"
#include "local_guards.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <limits>
#include <shared_mutex>
namespace {
using LocalGuards::Row;
constexpr size_t count = 6827;
std::vector<Row> rows;
std::array<uint8_t, count> bound{};
std::shared_mutex binding;
uint64_t base = 0;
size_t nbound = 0;
struct Frame {
    kk_dispatch_fn dispatch = nullptr;
    void *context = nullptr;
    uint64_t id = 0;
    uint32_t argc = 0;
    int status = -1;
    bool overflow = false;
    alignas(16) uint64_t args[32]{}, ret[16]{};
};
thread_local Frame frame;
size_t lookup(uint64_t id) {
    if (rows.size() != count) return count;
    auto it =
        std::lower_bound(std::begin(rows), std::end(rows), id, [](const Row &r, uint64_t k) { return r.id < k; });
    return it != std::end(rows) && it->id == id ? size_t(it - rows.begin()) : count;
}
bool requires_task(uint64_t id) {
    // Raw async creation and item grants are deliberately blocked until the
    // PS5 VM task type, owning program and strong pin lifecycle are proven.
    return id == 0xf6b90b9a3b4f8493ULL || id == 0xe964952958def7b3ULL || id == 0x84fac91ed5fe7b56ULL;
}
} // namespace
extern "C" int kk_bind(uint64_t b, uint64_t size, kk_read_fn read, void *ctx) {
    return kk_bind_local(b, size, read, ctx, read, ctx);
}
extern "C" int kk_bind_local(uint64_t b, uint64_t size, kk_read_fn read, void *ctx,
                             kk_read_fn original, void *original_ctx) {
    std::unique_lock lock(binding);
    bound.fill(0);
    rows.clear();
    base = 0;
    nbound = 0;
    if (!b || !read || !original || size > std::numeric_limits<uint64_t>::max() - b)
        return -1;
    if (!LocalGuards::Generate(b, size, original, original_ctx, rows))
        return 0;
    for (size_t i = 0; i < count; ++i) {
        const Row &r = rows[i];
        uint8_t g[20], c[10];
        if (r.rva >= size || uint64_t(r.guard) + r.len > size || uint64_t(r.cold) + 10 > size ||
            read(ctx, b + r.guard, g, r.len) || read(ctx, b + r.cold, c, 10) || memcmp(g, r.guard_bytes, r.len) ||
            memcmp(c, r.cold_bytes, 10))
            continue;
        bound[i] = 1;
        ++nbound;
    }
    base = b;
    return int(nbound);
}
extern "C" void kk_unbind() {
    std::unique_lock lock(binding);
    bound.fill(0);
    rows.clear();
    base = 0;
    nbound = 0;
}
extern "C" size_t kk_bound_count() {
    std::shared_lock lock(binding);
    return nbound;
}
extern "C" int kk_enter_tick(kk_dispatch_fn fn, void *ctx) {
    if (!fn || frame.dispatch)
        return -1;
    frame = Frame{};
    frame.dispatch = fn;
    frame.context = ctx;
    return 0;
}
extern "C" void kk_leave_tick() { frame = Frame{}; }
extern "C" int kk_last_status() { return frame.status; }
extern "C" int nativeExists(uint64_t id) {
    std::shared_lock lock(binding);
    auto i = lookup(id);
    return i < count && bound[i] && !requires_task(id);
}
extern "C" void nativeInit(uint64_t id) {
    frame.id = id;
    frame.argc = 0;
    frame.overflow = false;
    frame.status = -1;
    std::fill(std::begin(frame.args), std::end(frame.args), 0);
    std::fill(std::begin(frame.ret), std::end(frame.ret), 0);
}
extern "C" void nativePush64(uint64_t v) {
    if (frame.argc >= 32) {
        frame.overflow = true;
        return;
    }
    frame.args[frame.argc++] = v;
}
extern "C" uint64_t *nativeCall() {
    std::fill(std::begin(frame.ret), std::end(frame.ret), 0);
    if (!frame.dispatch || frame.overflow) {
        frame.status = -2;
        return frame.ret;
    }
    if (requires_task(frame.id)) {
        frame.status = -3;
        return frame.ret;
    }
    std::shared_lock lock(binding);
    auto i = lookup(frame.id);
    if (i == count || !bound[i]) {
        frame.status = -4;
        return frame.ret;
    }
    // The caller must supply a real guest script-thread dispatcher. No
    // direct calls from a UI/render thread; no silent debugger fallback.
    frame.status = frame.dispatch(frame.context, base + rows[i].rva, frame.args, frame.argc, frame.ret, 3);
    if (frame.status)
        std::fill(std::begin(frame.ret), std::end(frame.ret), 0);
    return frame.ret;
}

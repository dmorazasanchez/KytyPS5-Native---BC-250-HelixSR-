#pragma once
#include <cstddef>
#include <cstdint>
// Kerosene's typed native ABI, adapted for PS5 guest code running in Kyty.
// No Windows or ViceHook runtime dependency.
extern "C" {
using kk_read_fn = int (*)(void *, uint64_t, void *, size_t);
using kk_dispatch_fn = int (*)(void *, uint64_t, const uint64_t *, uint32_t, uint64_t *, uint32_t);
int kk_bind(uint64_t image_base, uint64_t text_size, kk_read_fn reader, void *reader_ctx);
int kk_bind_local(uint64_t image_base, uint64_t text_size, kk_read_fn reader, void *reader_ctx,
                  kk_read_fn original, void *original_ctx);
void kk_unbind();
size_t kk_bound_count();
int kk_enter_tick(kk_dispatch_fn dispatch, void *context);
void kk_leave_tick();
int kk_last_status();
void nativeInit(uint64_t id);
void nativePush64(uint64_t value);
uint64_t *nativeCall();
int nativeExists(uint64_t id);
}

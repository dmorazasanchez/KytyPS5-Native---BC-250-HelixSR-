#pragma once
// Local compatibility bridge for the exact upstream BasicMenu v1.1 release.
// The PRX owns gameplay, input and menu state. Kyty owns presentation.
// No guest framebuffer writes and no host input changes.
#include "common/abi.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace Loader::BasicMenuOverlay {
struct Item {
    char text[64];
    char value[32];
    uint8_t disabled, keep_case;
};
struct Snapshot {
    uint8_t open;
    char title[48], footer[16];
    uint8_t pad[3];
    int32_t count, selected, first;
    Item items[16];
    uint32_t lengths[16*3], title_length, footer_length;
};
static_assert(sizeof(Item)==98);
static_assert(offsetof(Snapshot,count)==0x44);
static_assert(offsetof(Snapshot,items)==0x50);
static_assert(sizeof(Snapshot)==0x738);
inline std::atomic<uint64_t> address{0};
inline std::atomic<bool> active{false};
inline std::atomic<uint64_t> revision{0};
inline std::mutex mutex;
inline Snapshot published{};
inline void KYTY_SYSV_ABI Publish() {
    // Invoked instead of Overlay::Poll, on the same thread that has just
    // published the original menu state. No unsynchronized guest reader.
    auto ptr=address.load(std::memory_order_acquire);
    if (!ptr) return;
    Snapshot next{};
    std::memcpy(&next,reinterpret_cast<const void*>(ptr),sizeof(next));
    if (next.open!=1 || next.count<0 || next.count>16 ||
        next.first<0 || next.selected<0 || next.selected>100000 ||
        next.first>next.selected) next={};
    next.title[47]=0;
    next.footer[15]=0;
    for (auto& i:next.items) { i.text[63]=0; i.value[31]=0; }
    // Closed polling is cheap; a menu refresh only changes revision if needed.
    if (!next.open && !active.load(std::memory_order_relaxed)) return;
    std::scoped_lock lock(mutex);
    if (std::memcmp(&next,&published,sizeof(next))!=0) {
        if (next.open && next.count>0 && std::strncmp(next.items[0].text,"Locked:",7)==0 &&
            std::strncmp(published.items[0].text,next.items[0].text,64)!=0) {
            std::printf("BasicMenu: %s\n",next.items[0].text);
            std::fflush(stdout);
        }
        published=next;
        active.store(next.open!=0,std::memory_order_release);
        revision.fetch_add(1,std::memory_order_acq_rel);
    }
}
inline Snapshot Read() {
    std::scoped_lock lock(mutex);
    return published;
}
} // namespace Loader::BasicMenuOverlay

#include "graphics/picture/framegen/kfd/engine.h"
#include "graphics/native_gpu/nativeKfd.h"
#include "graphics/native_gpu/nativeShadow.h"
#include "graphics/picture/gpu/image.h"
#include "kernel/memory.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <drm/amdgpu_drm.h>
#include <drm/drm.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/kfd_ioctl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>

namespace Picture::FrameGen::Kfd {
using Libs::Graphics::NativeGpu::ShadowFlushKfdMappings;

struct SurfaceCache::State {
#ifndef KYTY_FG_RECORD_TEST
    static constexpr uint64_t kImportBaseVa = 0x6e0400000000ull;
    static constexpr uint64_t kImportStride = 0x10000000ull;
    static constexpr size_t   kMaxSlots     = 16;

    struct Entry {
        uint64_t key        = 0;
        uint64_t kfd_handle = 0;
        int      dmabuf_fd  = -1;
        size_t   slot       = 0;
        Surface  surface {};
    };

    std::vector<Entry>    entries;
    std::vector<uint64_t> lent_vas;
    uint32_t              used_slots   = 0;
    uint32_t              logged       = 0;
    uint32_t              lent_logged  = 0;
    int                   probe_drm_fd = -1;

    int ProbeDrmFd(int gem_drm_fd) {
        if (probe_drm_fd >= 0) return probe_drm_fd;
        if (gem_drm_fd < 0) return -1;
        char link_path[64];
        std::snprintf(link_path, sizeof(link_path), "/proc/self/fd/%d", gem_drm_fd);
        char dev_path[256];
        const ssize_t n = ::readlink(link_path, dev_path, sizeof(dev_path) - 1);
        if (n <= 0) return -1;
        dev_path[n] = '\0';
        probe_drm_fd = ::open(dev_path, O_RDWR | O_CLOEXEC);
        return probe_drm_fd;
    }

    static void WaitDmaBuf(int fd, bool wait_writer, bool wait_rw) {
        if (fd < 0 || (!wait_writer && !wait_rw)) return;
        dma_buf_export_sync_file ask {};
        ask.flags = wait_rw ? DMA_BUF_SYNC_RW : DMA_BUF_SYNC_READ;
        ask.fd    = -1;
        if (::ioctl(fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &ask) == 0 && ask.fd >= 0) {
            pollfd pfd {.fd = ask.fd, .events = POLLIN, .revents = 0};
            ::poll(&pfd, 1, 1000);
            ::close(ask.fd);
        }
    }

    static bool ReadRadvDescriptor(int drm, int fd, uint64_t va, uint32_t width, uint32_t height,
                                   std::array<uint32_t, 8>* out, uint32_t* out_tile) {
        if (drm < 0 || fd < 0) return false;
        drm_prime_handle prime {};
        prime.fd = fd;
        if (::ioctl(drm, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) != 0) return false;
        drm_amdgpu_gem_metadata md {};
        md.handle = prime.handle;
        md.op     = AMDGPU_GEM_METADATA_OP_GET_METADATA;
        const int r = ::ioctl(drm, DRM_IOCTL_AMDGPU_GEM_METADATA, &md);
        drm_gem_close close_arg {};
        close_arg.handle = prime.handle;
        ::ioctl(drm, DRM_IOCTL_GEM_CLOSE, &close_arg);
        if (r != 0 || md.data.data_size_bytes < 40) return false;
        const uint32_t* w = md.data.data;
        if ((w[0] != 1 && w[0] != 2) || (w[1] & 0xffffu) != 0x13feu) return false;
        Gpu::Texture t {};
        std::memcpy(t.fields, &w[2], sizeof(t.fields));
        if (static_cast<uint32_t>(t.Format()) != 56u || t.Width5() + 1u != width || t.Height5() + 1u != height ||
            t.Type() != Libs::Graphics::Prospero::ImageType::kColor2D || t.MetaCompress() || t.LastLevel() != 0) {
            return false;
        }
        t.fields[0] = static_cast<uint32_t>(va >> 8u);
        t.fields[1] = (t.fields[1] & ~0xffu) | static_cast<uint32_t>((va >> 40u) & 0xffu);
        std::memcpy(out->data(), t.fields, sizeof(t.fields));
        *out_tile = static_cast<uint32_t>(t.TileMode());
        return true;
    }

    void FreeEntry(Entry& e) {
        if (e.dmabuf_fd >= 0) {
            ::close(e.dmabuf_fd);
            e.dmabuf_fd = -1;
        }
        if (e.kfd_handle != 0) {
            if (auto* gem = Libs::LibKernel::Memory::GetGemBacking(); gem != nullptr && gem->KfdFd() >= 0) {
                uint32_t gpu = gem->KfdGpuId();
                kfd_ioctl_unmap_memory_from_gpu_args unmap {};
                unmap.handle               = e.kfd_handle;
                unmap.device_ids_array_ptr = reinterpret_cast<uintptr_t>(&gpu);
                unmap.n_devices            = 1;
                ::ioctl(gem->KfdFd(), AMDKFD_IOC_UNMAP_MEMORY_FROM_GPU, &unmap);
                kfd_ioctl_free_memory_of_gpu_args free_arg {};
                free_arg.handle = e.kfd_handle;
                ::ioctl(gem->KfdFd(), AMDKFD_IOC_FREE_MEMORY_OF_GPU, &free_arg);
            }
            e.kfd_handle = 0;
        }
        used_slots &= ~(1u << e.slot);
    }

    void Clear() {
        for (auto& e: entries) FreeEntry(e);
        entries.clear();
        lent_vas.clear();
        used_slots = 0;
    }

    ~State() {
        Clear();
        if (probe_drm_fd >= 0) {
            ::close(probe_drm_fd);
            probe_drm_fd = -1;
        }
    }
#endif
};

SurfaceCache::SurfaceCache(): state(std::make_unique<State>()) {}
SurfaceCache::~SurfaceCache() = default;

void SurfaceCache::Clear() {
#ifndef KYTY_FG_RECORD_TEST
    state->Clear();
#endif
}

std::optional<Surface> SurfaceCache::Find(uint64_t key, uint32_t width, uint32_t height, bool wait_writer, bool wait_rw) {
#ifdef KYTY_FG_RECORD_TEST
    (void)key; (void)width; (void)height; (void)wait_writer; (void)wait_rw;
    return std::nullopt;
#else
    for (auto it = state->entries.begin(); it != state->entries.end(); ++it) {
        if (it->key == key && it->surface.width == width && it->surface.height == height) {
            State::WaitDmaBuf(it->dmabuf_fd, wait_writer, wait_rw);
            auto entry = *it;
            if (it + 1 != state->entries.end()) {
                state->entries.erase(it);
                state->entries.push_back(entry);
            }
            return entry.surface;
        }
    }
    return std::nullopt;
#endif
}

std::optional<Surface> SurfaceCache::Add(uint64_t key, int dmabuf_fd, uint64_t offset, uint32_t width, uint32_t height,
                                         bool wait_writer, bool wait_rw) {
#ifdef KYTY_FG_RECORD_TEST
    (void)key; (void)dmabuf_fd; (void)offset; (void)width; (void)height; (void)wait_writer; (void)wait_rw;
    return std::nullopt;
#else
    if (dmabuf_fd < 0 || width == 0 || height == 0) return std::nullopt;
    auto* gem = Libs::LibKernel::Memory::GetGemBacking();
    if (gem == nullptr || gem->KfdFd() < 0) return std::nullopt;
    for (auto it = state->entries.begin(); it != state->entries.end(); ++it) {
        if (it->key == key) {
            state->FreeEntry(*it);
            state->entries.erase(it);
            break;
        }
    }
    if (state->entries.size() >= State::kMaxSlots) {
        state->FreeEntry(state->entries.front());
        state->entries.erase(state->entries.begin());
    }
    size_t slot = 0;
    while (slot < State::kMaxSlots && ((state->used_slots >> slot) & 1u) != 0) slot++;
    if (slot >= State::kMaxSlots) return std::nullopt;

    const uint64_t slot_va = State::kImportBaseVa + slot * State::kImportStride;
    uint32_t       gpu     = gem->KfdGpuId();
    const int      kfd     = gem->KfdFd();

    kfd_ioctl_import_dmabuf_args imp {};
    imp.va_addr   = slot_va;
    imp.gpu_id    = gpu;
    imp.dmabuf_fd = static_cast<uint32_t>(dmabuf_fd);
    if (::ioctl(kfd, AMDKFD_IOC_IMPORT_DMABUF, &imp) != 0) {
        std::fprintf(stderr, "[KFD FG] AMDKFD_IOC_IMPORT_DMABUF failed (va=0x%llx, errno=%d)\n",
                     static_cast<unsigned long long>(slot_va), errno);
        return std::nullopt;
    }
    kfd_ioctl_map_memory_to_gpu_args mp {};
    mp.handle               = imp.handle;
    mp.device_ids_array_ptr = reinterpret_cast<uintptr_t>(&gpu);
    mp.n_devices            = 1;
    if (::ioctl(kfd, AMDKFD_IOC_MAP_MEMORY_TO_GPU, &mp) != 0) {
        std::fprintf(stderr, "[KFD FG] AMDKFD_IOC_MAP_MEMORY_TO_GPU failed (va=0x%llx, errno=%d)\n",
                     static_cast<unsigned long long>(slot_va), errno);
        kfd_ioctl_free_memory_of_gpu_args free_arg {};
        free_arg.handle = imp.handle;
        ::ioctl(kfd, AMDKFD_IOC_FREE_MEMORY_OF_GPU, &free_arg);
        return std::nullopt;
    }
    (void)ShadowFlushKfdMappings();

    const uint64_t surf_va = slot_va + offset;
    Surface        surface {};
    surface.va     = surf_va;
    surface.width  = width;
    surface.height = height;
    surface.tiled  = true;

    uint32_t md_tile = 27;
    if (State::ReadRadvDescriptor(state->ProbeDrmFd(gem->DrmFd()), dmabuf_fd, surf_va, width, height, &surface.descriptor, &md_tile)) {
        surface.has_descriptor = true;
    }

    const int dup_fd = ::fcntl(dmabuf_fd, F_DUPFD_CLOEXEC, 0);
    State::WaitDmaBuf(dup_fd >= 0 ? dup_fd : dmabuf_fd, wait_writer, wait_rw);

    State::Entry entry {};
    entry.key        = key;
    entry.kfd_handle = imp.handle;
    entry.dmabuf_fd  = dup_fd;
    entry.slot       = slot;
    entry.surface    = surface;
    state->used_slots |= (1u << slot);
    state->entries.push_back(entry);

    if (++state->logged <= 10) {
        std::fprintf(stderr, "[KFD FG] imported scan-out surface slot=%zu va=0x%llx (+0x%llx) %ux%u %s (tile=%u)\n",
                     slot, static_cast<unsigned long long>(slot_va), static_cast<unsigned long long>(offset),
                     width, height, surface.has_descriptor ? "radv-meta" : "tiled-27", md_tile);
    }
    return surface;
#endif
}

std::optional<Surface> SurfaceCache::UseLent(uint64_t va, uint32_t width, uint32_t height, bool bgra) {
#ifdef KYTY_FG_RECORD_TEST
    (void)va; (void)width; (void)height; (void)bgra;
    return std::nullopt;
#else
    if (va == 0 || width == 0 || height == 0) return std::nullopt;
    if (std::find(state->lent_vas.begin(), state->lent_vas.end(), va) == state->lent_vas.end()) {
        (void)ShadowFlushKfdMappings();
        if (state->lent_vas.size() >= State::kMaxSlots) state->lent_vas.erase(state->lent_vas.begin());
        state->lent_vas.push_back(va);
        if (++state->lent_logged <= 10) {
            std::fprintf(stderr, "[KFD FG] using lent scan-out surface va=0x%llx %ux%u tiled-27%s\n",
                         static_cast<unsigned long long>(va), width, height, bgra ? " bgra" : "");
        }
    }
    Surface surface {};
    surface.va     = va;
    surface.width  = width;
    surface.height = height;
    surface.tiled  = true;
    surface.bgra   = bgra;
    return surface;
#endif
}
} // namespace Picture::FrameGen::Kfd

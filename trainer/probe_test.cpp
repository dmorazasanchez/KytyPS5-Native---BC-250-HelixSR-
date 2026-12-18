#include <elf.h>
#include <sys/mman.h>
#include <fcntl.h>
#include <unistd.h>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include "actions.hpp"
extern "C" int kk_probe_install(uint64_t, uint64_t, void *(*)(), KK::OfflineFn, KK::PatchFn, unsigned,
                                KK::PhoneFn, KK::OriginalReadFn, void*);
struct Original {int fd; uint64_t base, offset, size;};
static int read_original(void* ctx, uint64_t addr, void* out, size_t n) {
    auto& x=*static_cast<Original*>(ctx);
    if (addr < x.base || addr-x.base>x.size || n>x.size-(addr-x.base)) return -1;
    return pread(x.fd,out,n,x.offset+addr-x.base)==ssize_t(n)?0:-1;
}
static bool offline() { return true; }
extern "C" int kk_action_request(int);
extern "C" int kk_action_result();
extern "C" int kk_probe_status();
static void *fake_tcb() { return nullptr; }
int main(int argc, char **argv) {
    assert(argc == 2);
    int fd = open(argv[1], O_RDONLY);
    assert(fd >= 0);
    Elf64_Ehdr h;
    assert(pread(fd, &h, sizeof h, 0) == sizeof h);
    Elf64_Phdr ph{};
    for (unsigned i = 0; i < h.e_phnum; i++) {
        assert(pread(fd, &ph, sizeof ph, h.e_phoff + i * sizeof ph) == sizeof ph);
        if (ph.p_type == PT_LOAD && (ph.p_flags & PF_X) && ph.p_vaddr == 0)
            break;
    }
    assert(ph.p_filesz == 0x8f692dc);
    auto *p = static_cast<uint8_t *>(
        mmap(nullptr, ph.p_filesz, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE, fd, ph.p_offset));
    assert(p != MAP_FAILED);
    Original original{fd,uint64_t(p),ph.p_offset,ph.p_filesz};
    auto *entry = p + 0x124f2d0;
    // Refuse wrong bytes first. Use a private, disposable CPU-only unit fixture.
    entry[0] ^= 1;
    assert(kk_probe_install(uint64_t(p), ph.p_filesz, fake_tcb, offline, nullptr, 0, nullptr, read_original, &original) == -2);
    entry[0] ^= 1;
    // Replace only the body AFTER the exact 17-byte prologue in our private
    // fixture with a six-register sum and the matching epilogue. Never run game code.
    const uint8_t body[] = {0x48, 0x89, 0xf8, 0x48, 0x01, 0xf0, 0x48, 0x01, 0xd0, 0x48, 0x01,
                            0xc8, 0x4c, 0x01, 0xc0, 0x4c, 0x01, 0xc8, 0x48, 0x83, 0xc4, 0x18,
                            0x5b, 0x41, 0x5c, 0x41, 0x5d, 0x41, 0x5e, 0x41, 0x5f, 0x5d, 0xc3};
    memcpy(entry + 17, body, sizeof body);
    using F = int64_t (*)(uint64_t, uint64_t, uint32_t, uint64_t, uint64_t, uint32_t);
    auto f = reinterpret_cast<F>(entry);
    assert(f(1, 2, 3, 4, 5, 6) == 21);
    assert(kk_probe_install(uint64_t(p), ph.p_filesz, fake_tcb, offline, nullptr, 0, nullptr, read_original, &original) == 0);
    assert(kk_probe_status() == 1);
    assert(f(1, 2, 3, 4, 5, 6) == 21);
    for (int i = 0; i < 10000; ++i)
        assert(f(1, 2, 3, 4, 5, 6) == 21);
    assert(!kk_action_request(KK::Heal));
    assert(kk_probe_status() == 6);
    assert(f(0, 2, 3, 4, 5, 6) == 20);
    assert(kk_probe_status() == 1 && kk_action_result() == -1); // no script thread
    assert(f(1, 2, 3, 4, 5, 6) == 21);
    close(fd);
    munmap(p, ph.p_filesz);
    puts("PASS: exact-image preflight, wrong prologue refusal, six-register SysV detour/trampoline, inactive "
         "hot "
         "path, invalid-thread refusal");
}

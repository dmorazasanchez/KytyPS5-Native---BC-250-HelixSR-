#include "bridge.h"
#include "sdk/nativecaller.h"
#include <elf.h>
#include <cassert>
#include <fstream>
#include <vector>
#include <cstring>
#include <thread>
#include <iostream>
constexpr uint64_t B = 0x900000000ULL;
struct Image {
    std::vector<uint8_t> v;
    size_t off = 0, size = 0;
    uint64_t corrupt = 0;
};
int reader(void *p, uint64_t a, void *out, size_t n) {
    auto &i = *static_cast<Image *>(p);
    if (a < B || a - B > i.size || n > i.size - (a - B))
        return -1;
    memcpy(out, i.v.data() + i.off + a - B, n);
    if (i.corrupt >= a && i.corrupt - a < n)
        static_cast<uint8_t *>(out)[i.corrupt - a] ^= 1;
    return 0;
}
int original_reader(void *p, uint64_t a, void *out, size_t n) {
    auto &i = *static_cast<Image *>(p);
    if (a < B || a - B > i.size || n > i.size - (a - B)) return -1;
    memcpy(out, i.v.data() + i.off + a - B, n);
    return 0;
}
struct Record {
    uint64_t addr = 0, args[32]{};
    uint32_t n = 0, calls = 0;
};
int dispatch(void *p, uint64_t a, const uint64_t *args, uint32_t n, uint64_t *r, uint32_t rc) {
    auto &x = *static_cast<Record *>(p);
    x.addr = a;
    x.n = n;
    ++x.calls;
    memcpy(x.args, args, n * 8);
    assert(rc == 3);
    r[0] = 0x12345678;
    r[1] = 0xabcdef;
    r[2] = 0;
    return 0;
}
int main(int argc, char **argv) {
    assert(argc == 2);
    Image im;
    std::ifstream f(argv[1], std::ios::binary);
    im.v.assign(std::istreambuf_iterator<char>(f), {});
    assert(im.v.size() > sizeof(Elf64_Ehdr));
    Elf64_Ehdr h;
    memcpy(&h, im.v.data(), sizeof h);
    for (unsigned i = 0; i < h.e_phnum; i++) {
        Elf64_Phdr p;
        memcpy(&p, im.v.data() + h.e_phoff + i * sizeof p, sizeof p);
        if (p.p_type == PT_LOAD && (p.p_flags & PF_X) && p.p_vaddr == 0) {
            im.off = p.p_offset;
            im.size = p.p_filesz;
            break;
        }
    }
    assert(im.size && im.off + im.size <= im.v.size());
    im.corrupt = B + 0x6c7c24c;
    assert(kk_bind_local(B, im.size, reader, &im, original_reader, &im) == 6826 && !nativeExists(0x6471F11FF69D8A77ULL));
    // A corrupted original must fail local discovery, not become trusted.
    assert(kk_bind(B, im.size, reader, &im) == 0);
    im.corrupt = 0;
    assert(kk_bind(B, im.size, reader, &im) == 6827);
    assert(kk_bound_count() == 6827);
    assert(!nativeExists(0xf6b90b9a3b4f8493ULL));
    assert(!nativeExists(0xdeadbeefULL));
    assert(nativeExists(0x04d21127c5ad3a60ULL));
    nativeInit(0x04d21127c5ad3a60ULL);
    assert(nativeCall()[0] == 0 && kk_last_status() == -2);
    Record rec;
    assert(!kk_enter_tick(dispatch, &rec));
    assert(kk_enter_tick(dispatch, &rec) == -1);
    vh::invoke<void>(0x04d21127c5ad3a60ULL, 7, 42, 0, FALSE);
    assert(rec.addr == B + 0x6b144d0 && rec.n == 4 && rec.args[0] == 7 && rec.args[1] == 42 && rec.args[2] == 0 &&
           rec.args[3] == 0);
    Ped ped = vh::invoke<Ped>(0x6471F11FF69D8A77ULL);
    assert(ped.a == 0x12345678 && ped.b == 0xabcdef && rec.n == 0);
    assert(rec.addr == B + 0x6c7c1d0);
    unsigned before = rec.calls;
    nativeInit(0xf6b90b9a3b4f8493ULL);
    assert(!nativeCall()[0] && kk_last_status() == -3 && rec.calls == before);
    nativeInit(0x04d21127c5ad3a60ULL);
    for (int i = 0; i < 33; i++)
        nativePush64(i);
    assert(!nativeCall()[0] && kk_last_status() == -2 && rec.calls == before);
    std::thread other([&] {
        nativeInit(0x04d21127c5ad3a60ULL);
        assert(!nativeCall()[0] && kk_last_status() == -2);
    });
    other.join();
    kk_leave_tick();
    assert(kk_last_status() == -1);
    kk_unbind();
    assert(!kk_bound_count() && !nativeExists(0x04d21127c5ad3a60ULL));
    // Invalid/read-truncated mappings must refuse instead of reading outside the image.
    assert(kk_bind(B, 16, reader, &im) == 0);
    kk_unbind();
    std::cout << "PASS: 6827 live-image identity checks (offline ELF), typed clock arguments, two-cell ped, tick "
                 "ownership, missing IDs, task refusal, overflow, cross-thread gate, unbind and truncation\n";
}

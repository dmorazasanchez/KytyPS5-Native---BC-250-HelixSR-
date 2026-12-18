#include "loader/keroseneProbe.h"
#include "loader/trainerPhone.h"
#include <cassert>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

namespace trainer = Loader::KeroseneProbe;
namespace {
struct Original {int fd; uint64_t base, size;};
int read_original(void* ctx, uint64_t addr, void* out, size_t n) {
    auto& x=*static_cast<Original*>(ctx);
    if(addr<x.base || addr-x.base>x.size || n>x.size-(addr-x.base)) return -1;
    return pread(x.fd,out,n,0x4000+addr-x.base)==ssize_t(n)?0:-1;
}
bool offline = true;
long long instant = 0;
Loader::TrainerPhone::Sequence sequence;
bool gate() { return offline; }
int phone(bool start) { return sequence.command(start, gate, instant); }
void checkPhone() {
    constexpr unsigned dir[] = {32, 16, 128, 16, 32, 16, 128, 16, 16};
    auto sample = [&]() { return sequence.buttons(instant, true, 0); };
    assert(sample() == 0xc00 && phone(false) == 10);
    instant += 179;
    assert(sample() == 0xc00);
    ++instant;
    for (auto v : dir) {
        assert(sample() == (0xc00 | v) && sample() == (0xc00 | v));
        instant += 95;
        assert(sample() == 0xc00);
        instant += 95;
    }
    assert(sample() == 0 && phone(false) == 5 && !sequence.active);
    assert(phone(true) == 10 && sequence.buttons(instant, true, 0x10) == 0 && phone(false) == -9);
    assert(phone(true) == 10 && sequence.buttons(instant, false, 0) == 0 && phone(false) == -9);
    assert(phone(true) == 10);
    instant += 4000;
    assert(!sample() && phone(false) == -9);
    assert(phone(true) == 10);
    offline = false;
    assert(!sample() && phone(false) == -9 && phone(true) == -9);
    offline = true;
}
struct Thread {
    uint64_t unused = 0, instance = 123;
    uint8_t phase = 1;
} guest;
uint64_t tls[49]{};
void *tcb() { return tls + 48; }
struct Context {
    uint64_t *args;
    uint64_t *out;
    uint32_t count;
    uint32_t pad;
};
int calls = 0;
void player(Context *c) {
    assert(c->count == 0);
    c->out[0] = 1;
    c->out[1] = 2;
    ++calls;
}
void exists(Context *c) {
    assert(c->count == 2 && c->args[0] == 1 && c->args[1] == 2);
    c->out[0] = 1;
}
void alive(Context *c) { c->out[0] = 0; }
void wanted(Context *c) { c->out[0] = 4; }
void cap(Context *c) { c->out[0] = 5; }
} // namespace
int main(int argc, char **argv) {
    assert(argc == 2);
    constexpr size_t text = 0x8f692dc, extent = 0xe7c54e8;
    auto *mem = static_cast<uint8_t *>(
        mmap(nullptr, extent, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(mem != MAP_FAILED);
    int fd = open(argv[1], O_RDONLY);
    assert(fd >= 0);
    assert(pread(fd, mem, text, 0x4000) == ssize_t(text));
    Original original{fd,uint64_t(mem),text};
    // Overlay the 34 active writes and 19 external XML spans on a private
    // data fixture. The executed code is exclusively host test stubs.
    for (int i = 0; i < 53; ++i) {
        uint32_t rva = 0, length = 0;
        assert(fread(&rva, 4, 1, stdin) == 1 && fread(&length, 4, 1, stdin) == 1);
        assert(length && length <= 4096 && rva < 0x8f6c000 - length);
        assert(fread(mem + rva, 1, length, stdin) == length);
    }
    assert(fgetc(stdin) == EOF);
    // Only a private synthetic return body and host stubs are executed.
    auto *entry = mem + 0x124f2d0;
    uint8_t body[] = {0xc6, 0x47, 0x10, 0x02, 0xb8, 0x2a, 0,    0,    0,    0x48, 0x83, 0xc4,
                      0x18, 0x5b, 0x41, 0x5c, 0x41, 0x5d, 0x41, 0x5e, 0x41, 0x5f, 0x5d, 0xc3};
    memcpy(entry + 17, body, sizeof body);
    assert(!mprotect(entry - 0x2d0, 4096, PROT_READ | PROT_WRITE | PROT_EXEC));
    auto stub = [&](size_t address, void (*fn)(Context *)) {
        assert(!mprotect(mem + (address & ~4095ull), 4096, PROT_READ | PROT_WRITE | PROT_EXEC));
        uint8_t jmp[] = {0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xe0};
        memcpy(jmp + 2, &fn, 8);
        memcpy(mem + address, jmp, sizeof jmp);
    };
    auto path = std::filesystem::absolute("build/libkerosene_probe.so");
    auto install = [&](unsigned blocked) {
        return trainer::Install(path, uint64_t(mem), text, tcb, gate, nullptr, blocked, phone, read_original, &original);
    };
    assert(trainer::Conflict(0x5378380, 1, "") == KK::SpawnPatch);
    assert(trainer::Conflict(0x693830, 1, "") == KK::SpawnPatch);
    assert(trainer::Conflict(0x124f2cf, 2, "") == KK::Collision);
    assert(trainer::Conflict(0x124f2cf, 1, "") == 0);
    assert(trainer::Conflict(0x248edb4, 1, "") == KK::OxygenPatch);
    assert(trainer::Conflict(0x220052f, 7, "") == KK::FuelPatch);
    assert(trainer::Conflict(0x2427c9a, 5, "") == KK::AmmoPatch);
    assert(trainer::Conflict(0x8f67390, 6, "Time: Noon") == KK::ClockPatch);
    assert(trainer::Conflict(0x8f67390, 6, "Vehicle Auto-Repair") == KK::RepairPatch);
    uint8_t op = 0x75;
    assert(!trainer::ToggleScuba(op, true, [] { return false; }) && op == 0x75);
    assert(trainer::ToggleScuba(op, true, [] { return true; }) && op == 0xeb);
    assert(!trainer::ToggleScuba(op, true, [] { return true; }));
    assert(trainer::ToggleScuba(op, false, [] { return true; }) && op == 0x75);
    offline = false;
    assert(install(0) == -10);
    offline = true;
    assert(install(KK::Collision) == -10);
    assert(install(KK::FuelPatch) == 0 && install(0) == -10);
    close(fd);
    assert(trainer::State(KK::FuelOn) == -2 && trainer::Submit(KK::FuelOn) == -5);
    assert(trainer::Submit(2000) == -1 && trainer::Submit(3000) == -1);
    stub(0x6c7c1d0, player);
    stub(0x6b5d230, exists);
    stub(0x6b5b5b0, alive);
    stub(0x6bb9b40, wanted);
    stub(0x6bbbb20, cap);
    tls[0] = reinterpret_cast<uint64_t>(&guest);
    mem[0xe799614] = 1;
    auto invoke = [&]() {
        guest.phase = 1;
        auto run =
            reinterpret_cast<long (*)(Thread *, void *, uint32_t, const uint64_t *, uint64_t *, uint32_t)>(
                entry);
        assert(run(&guest, nullptr, 0, nullptr, nullptr, 0) == 42 && guest.phase == 2);
    };
    assert(!trainer::Submit(KK::ReadWanted));
    invoke();
    assert(trainer::Result() == 1 && trainer::State(KK::ReadWanted) == 4 && calls == 1);
    for (int i = 0; i < 10000; ++i)
        invoke();
    assert(calls == 1);
    assert(!trainer::Submit(KK::ReadWanted) && trainer::Submit(KK::Heal) == -6);
    assert(trainer::State(0) == KK::ReadWanted);
    invoke();
    assert(calls == 2);
    assert(!trainer::Submit(KK::ReadWanted));
    offline = false;
    invoke();
    assert(calls == 2 && trainer::Result() == -1 && trainer::Submit(KK::Heal) == -1);
    offline = true;
    tls[0] = 0;
    assert(!trainer::Submit(KK::ReadWanted));
    invoke();
    assert(calls == 2 && trainer::Result() == -1);
    assert(!trainer::Submit(KK::ReadWanted));
    std::this_thread::sleep_for(std::chrono::milliseconds(3050));
    assert(trainer::Status() == 1 && trainer::Result() == -7);
    invoke();
    assert(calls == 2);
    tls[0] = reinterpret_cast<uint64_t>(&guest);
    for (auto item : KK::wheelPatch) {
        mem[item.rva] ^= 1;
        assert(!trainer::Submit(KK::GiveWeapons));
        invoke();
        assert(trainer::Result() == -8 && !sequence.active);
        mem[item.rva] ^= 1;
    }
    assert(!trainer::Submit(KK::GiveWeapons));
    invoke();
    assert(trainer::Status() == 10 && sequence.active && trainer::Submit(KK::Heal) == -6);
    // Clear the busy UI notice via a new successful submission once complete.
    checkPhone();
    assert(trainer::Status() == 1);
    assert(!trainer::Submit(KK::GiveWeapons));
    invoke();
    assert(trainer::Status() == 10);
    instant += 4100;
    assert(trainer::Status() == 1 && trainer::Result() == -9);
    puts("PASS: real active + 19 patch writes, each corrupt span refused, nine phone presses and releases, "
         "cancellation");
    munmap(mem, extent);
    puts("PASS: dynamic core ABI, conflict masks, one hook, synthetic guest return, idle path, busy, "
         "offline/TLS "
         "and stale request refusal");
}

#include "kernel/memoryBudget.h"
#include <cassert>
#include <cstdio>
#include <limits>
using namespace Libs::LibKernel::Memory;
int main() {
    constexpr uint64_t M = 1024ull*1024;
    auto plan = [](uint64_t override_mib, uint64_t cut) { return PlanGuestMemory(12800*M,64*M,0,448*M,override_mib,cut); };
    auto a=plan(0,0); assert(a.valid && a.direct==12288*M && a.guest_memory==12736*M);
    a=plan(0,1024); assert(a.valid && a.direct==11264*M && a.guest_memory==11712*M);
    a=plan(0,3072); assert(a.direct==9216*M && a.guest_memory==9664*M);
    a=plan(12800,512); assert(a.direct==12288*M && a.guest_memory==12736*M);
    a=plan(0,std::numeric_limits<uint64_t>::max()); assert(a.direct==6144*M && a.guest_memory==6592*M);
    assert(!PlanGuestMemory(512*M,64*M,0,448*M,0,1024).valid);
    assert(ParseDirectMemoryMiB("2048")==2048 && ParseDirectMemoryMiB("-1")==0 && ParseDirectMemoryMiB("99999999999999999999")==0);
    puts("Memory budget shrink: baseline, shrink, override, floor, overflow and invalid-budget checks passed");
}

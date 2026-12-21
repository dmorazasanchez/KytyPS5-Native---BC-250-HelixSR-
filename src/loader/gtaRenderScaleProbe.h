#pragma once
// Exact-build GTA VI live resize executor (every build in gtaBuild.h) and opt-in scale diagnostics (original build only).
#include "loader/gtaBuild.h"

#include <array>
#include <cstddef>
#include <new>
#include <initializer_list>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace Loader::GtaRenderScaleProbe {
using Code = std::array<uint8_t, 256>;
struct alignas(64) GetterTrace {
    uint64_t calls=0, caller=0, object=0;
    uint32_t input_w=0,input_h=0,output_w=0,output_h=0;
};
struct alignas(64) LifecycleTrace {
    uint64_t calls=0,caller=0,object=0,arg1=0;
    uint32_t arg2=0,arg3=0,arg4=0,arg5=0;
};
struct alignas(64) Data {
    alignas(8) uint64_t calls = 0;
    uint32_t scale_bits = 0;
    uint64_t setter_caller=0,setter_object=0;
    GetterTrace getters[2]{};
    uint32_t clamp_max=0,clamp_min=0;
    LifecycleTrace lifecycle[3]{};

};
static_assert(offsetof(Data, scale_bits) == 8);
// `counted`: the diagnostic variant (calls, caller, object). The product executor only needs the scale load: its
// stub is the original setter with the constant read from `scale_bits` (no locked add, no stores to the data line).
inline Code MakeStub(bool immediate, int32_t data_delta, bool counted = true) {
    Code c{};
    c.fill(0xcc);
    size_t n = 0;
    auto byte = [&](uint8_t v) { c[n++] = v; };
    auto rel = [&](int32_t offset) {
        const auto d = static_cast<int32_t>(data_delta + offset - static_cast<int32_t>(n + 4));
        std::memcpy(c.data()+n, &d, 4); n+=4;
    };
    if (counted) {
        // Preserve RFLAGS; the original function does not modify flags.
        byte(0x9c); // pushfq
        byte(0xf0); byte(0x48); byte(0xff); byte(0x05); rel(0); // lock inc qword [rip+calls]
        byte(0x9d); // popfq
        byte(0x50); // preserve RAX (broadcast variant leaves it unchanged)
        for (auto v: {0x48,0x8b,0x44,0x24,0x08,0x48,0x89,0x05}) byte(v);
        rel(offsetof(Data,setter_caller));
        for (auto v: {0x48,0x89,0x3d}) byte(v);
        rel(offsetof(Data,setter_object));
        byte(0x58);
    }
    if (immediate) {
        // Preserve the exact existing immediate-patch register contract (EAX).
        byte(0x8b); byte(0x05); rel(8); // mov eax,[rip+scale_bits]
        for (auto v: {0x89,0x87,0x90,0,0,0,0x89,0x87,0x94,0,0,0}) byte(v);
    } else {
        // Original vbroadcastss xmm0, [rip+scale] and vmovlps [rdi+0x90],xmm0.
        for (auto v: {0xc4,0xe2,0x79,0x18,0x05}) byte(v);
        rel(8);
        for (auto v: {0xc5,0xf8,0x13,0x87,0x90,0,0,0}) byte(v);
    }
    byte(0xc3);
    return c;
}
// Exact original getter bodies, byte-verified before any hook is installed.
inline constexpr std::array<uint8_t,74> kGetter0={
 0xc5,0xfa,0x10,0x87,0x90,0,0,0,0xc5,0xfa,0x10,0x0d,0xec,0xf4,0x98,0x03,
 0xc4,0xe2,0x79,0x18,0x15,0x3b,0x10,0x99,0x03,0xc5,0xf2,0x5d,0xc8,
 0xc5,0xfa,0xc2,0x05,0x2e,0x10,0x99,0x03,0x01,0xc5,0xe2,0x2a,0xd9,
 0xc4,0xe3,0x71,0x4a,0xc2,0x00,0xc5,0xfa,0x59,0xcb,0xc4,0xc1,0x5a,0x2a,0xd0,
 0xc5,0xfa,0x59,0xc2,0xc5,0xfa,0x2c,0xc1,0x89,0x06,0xc5,0xfa,0x2c,0xc0,0x89,0x02,0xc3};
inline constexpr std::array<uint8_t,38> kGetter1={
 0xc5,0xfa,0x10,0x8f,0x94,0,0,0,0xc5,0xfa,0x2a,0xc1,0xc5,0xf2,0x59,0xc0,
 0xc5,0xfa,0x2c,0xc0,0xc4,0xc1,0x6a,0x2a,0xc0,0xc5,0xf2,0x59,0xc0,0x89,0x06,
 0xc5,0xfa,0x2c,0xc0,0x89,0x02,0xc3};
inline Code MakeGetterStub(unsigned which,int32_t data_delta) {
    Code c{}; c.fill(0xcc);size_t n=0;
    const auto at=static_cast<int32_t>(offsetof(Data,getters)+which*sizeof(GetterTrace));
    auto byte=[&](uint8_t v){c[n++]=v;};
    auto emit=[&](std::initializer_list<uint8_t> v){for(auto x:v)byte(x);};
    auto rel=[&](int32_t o){const int32_t d=data_delta+o-static_cast<int32_t>(n+4);std::memcpy(c.data()+n,&d,4);n+=4;};
    emit({0x48,0x8b,0x04,0x24,0x48,0x89,0x05});rel(at+offsetof(GetterTrace,caller));
    emit({0x48,0x89,0x3d});rel(at+offsetof(GetterTrace,object));
    emit({0x89,0x0d});rel(at+offsetof(GetterTrace,input_w));
    emit({0x44,0x89,0x05});rel(at+offsetof(GetterTrace,input_h));
    const auto begin=n;
    if(which==0) {
        for(size_t i=0;i<kGetter0.size()-1;++i) byte(kGetter0[i]);
        auto fix=[&](size_t o,size_t trailing,int32_t target){
            const int32_t d=data_delta+target-static_cast<int32_t>(begin+o+4+trailing);
            std::memcpy(c.data()+begin+o,&d,4);
        };
        fix(12,0,offsetof(Data,clamp_max));
        fix(21,0,offsetof(Data,clamp_min));
        fix(33,1,offsetof(Data,clamp_min));
    } else {
        for(size_t i=0;i<kGetter1.size()-1;++i) byte(kGetter1[i]);
    }
    emit({0x8b,0x06,0x89,0x05});rel(at+offsetof(GetterTrace,output_w));
    emit({0x8b,0x02,0x89,0x05});rel(at+offsetof(GetterTrace,output_h));
    emit({0x9c,0xf0,0x48,0xff,0x05});rel(at+offsetof(GetterTrace,calls));
    emit({0x9d,0xc3});
    return c;
}
// Whole instruction prologues verified in the exact title version.
// 0: global updater, 1: resource wrapper, 2: resource constructor.
inline constexpr std::array<uint64_t,3> kLifecycleRva={0x64fe0a0,0x62eced0,0x62e9890};
inline constexpr std::array<size_t,3> kLifecycleLen={15,19,17};
inline constexpr std::array<std::array<uint8_t,19>,3> kLifecycleBytes={{
    {0x55,0x48,0x89,0xe5,0x53,0x50,0x8a,0x05,0xdc,0xfe,0xa6,0x05,0x48,0x89,0xfb},
    {0x55,0x48,0x89,0xe5,0x53,0x48,0x81,0xec,0x88,0,0,0,0x48,0x8b,0x1d,0xc5,0xd0,0x0f,0x04},
    {0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,0x48,0x83,0xec,0x68}
}};
inline Code MakeLifecycleStub(unsigned which,int32_t data_delta,uint64_t base) {
    Code c{}; c.fill(0xcc);size_t n=0;
    const auto at=static_cast<int32_t>(offsetof(Data,lifecycle)+which*sizeof(LifecycleTrace));
    auto emit=[&](std::initializer_list<uint8_t> v){for(auto x:v)c[n++]=x;};
    auto rel=[&](int32_t o){const int32_t d=data_delta+o-static_cast<int32_t>(n+4);std::memcpy(c.data()+n,&d,4);n+=4;};
    auto abs=[&](uint64_t v){std::memcpy(c.data()+n,&v,8);n+=8;};
    // No calls, no TLS access, preserve incoming registers and flags.
    emit({0x50,0x48,0x8b,0x44,0x24,0x08,0x48,0x89,0x05});rel(at+offsetof(LifecycleTrace,caller));
    emit({0x58,0x48,0x89,0x3d});rel(at+offsetof(LifecycleTrace,object));
    emit({0x48,0x89,0x35});rel(at+offsetof(LifecycleTrace,arg1));
    emit({0x89,0x15});rel(at+offsetof(LifecycleTrace,arg2));
    emit({0x89,0x0d});rel(at+offsetof(LifecycleTrace,arg3));
    emit({0x44,0x89,0x05});rel(at+offsetof(LifecycleTrace,arg4));
    emit({0x44,0x89,0x0d});rel(at+offsetof(LifecycleTrace,arg5));
    emit({0x9c,0xf0,0x48,0xff,0x05});rel(at+offsetof(LifecycleTrace,calls));
    emit({0x9d});
    // Replay the original prologue; replace RIP-relative loads with equivalent
    // absolute loads, without changing guest registers or stack layout.
    const size_t prefix=which==0?6:which==1?12:kLifecycleLen[2];
    for(size_t i=0;i<prefix;++i)c[n++]=kLifecycleBytes[which][i];
    if(which==0) {
        emit({0x41,0x53,0x49,0xbb});abs(base+0xbf6df88);
        emit({0x41,0x8a,0x03,0x41,0x5b,0x48,0x89,0xfb});
    } else if(which==1) {
        emit({0x48,0xbb});abs(base+0xa3e9fa8);
        emit({0x48,0x8b,0x1b});
    }
    emit({0xff,0x25,0,0,0,0});abs(base+kLifecycleRva[which]+kLifecycleLen[which]);
    return c;
}
// The engine's own graphics reset (every site byte-verified before use; the addresses below are 01.002.001's, the
// running executor reads its build's from gtaBuild.h, e.g. 01.003.001: RequestReset 0x84a42e0, flag 0xe2da3c0).
// 0x852f9a0 RequestReset() is `mov byte [0xe3bdd40],1; ret`. The render thread (0x8bd10e0) polls the flag
// and 0x852fa50 runs the registered reset callbacks there, then clears it. Among them, 0x64fe220 recomputes
// the cached render dimensions through the scale getters, and 0x64b0940 re-creates the scaler (Shutdown +
// Init, whose constructor reads those dimensions) and its dependants. The title raises this itself when
// its HDR state changes (0x3f712e4, 0x851c7da), so no guest routine is called from a host thread.
inline constexpr uint64_t kResetFlag=GtaBuild::kPpsa38500.reset_flag,kResetBusy=GtaBuild::kPpsa38500.reset_busy,
    kResetList=GtaBuild::kPpsa38500.reset_list,kResetCount=GtaBuild::kPpsa38500.reset_count,
    kRendererReady=GtaBuild::kPpsa38500.renderer_ready,kFinalOutputSize=GtaBuild::kPpsa38500.final_output;
// PPSA38500 01.002.001. At the render thread's last check before it releases the
// next frame, convert one pending request into the engine's own reset flag.
// A deferred frame leaves the request queued. Publish the flag before clearing
// pending so a polling flip can never see an idle gap between those stores.
inline constexpr uint64_t kFrameCheck = GtaBuild::kPpsa38500.frame_check;
inline constexpr size_t kPending = 4096;
inline bool MatchFrameCheck(const uint8_t* site, const GtaBuild::Build& b = GtaBuild::kPpsa38500) {
    constexpr uint8_t head[]={0x41,0xf6,0xc6,1,0x75,0x1d,0x80,0x3d};
    constexpr uint8_t tail[]={0,0x75,0x14};
    int32_t d;
    std::memcpy(&d,site+8,4);
    return !std::memcmp(site,head,8) && !std::memcmp(site+12,tail,3) &&
           d==static_cast<int32_t>(b.reset_flag-b.frame_check-13);
}
inline Code FrameCheckCode(uint64_t flag,uint64_t release,uint64_t defer) {
    Code c{};
    size_t n=0;
    auto put=[&](std::initializer_list<uint8_t> b){for(auto x:b)c[n++]=x;};
    auto addr=[&](uint64_t a){std::memcpy(c.data()+n,&a,8);n+=8;};
    auto jump=[&](uint64_t a){put({0xff,0x25,0,0,0,0});addr(a);};
    auto pending=[&]{
        int32_t d=static_cast<int32_t>(kPending-n-5);
        std::memcpy(c.data()+n,&d,4);n+=4;put({0});
    };
    put({0x41,0xf6,0xc6,1,0x75,0}); // test r14b,1 / jne defer
    put({0x51,0x48,0xb9});addr(flag); // push rcx / mov rcx,flag
    put({0x80,0x3d});pending(); // cmp pending,0
    put({0x74,10}); // je check
    put({0xc6,1,1}); // mov byte [rcx],1
    put({0xc6,5});pending(); // mov pending,0
    put({0x80,0x39,0,0x59,0x75,14}); // check: cmp byte [rcx],0 / pop rcx / jne defer
    jump(release);
    c[5]=static_cast<uint8_t>(n-6);
    jump(defer);
    return c;
}
// RequestReset (mov byte [flag],1; ret), consumer cmp byte [flag],1, consumer clear, natural HDR trigger, callback loop
// (lea rdi,[entry+8]; call [rdi+0x18]): GtaBuild::Build::reset_sites.
using ResetSite = GtaBuild::CodeSite;
inline constexpr std::array<ResetSite,5> kResetSites=GtaBuild::kPpsa38500.reset_sites;
// The two callbacks the resize relies on, as registered by 0x41e2dc0 (fn pointer at entry+8, 32-byte entries).
inline constexpr std::array<uint64_t,2> kResetCallbacks=GtaBuild::kPpsa38500.reset_callbacks;
// The title's render-target pool. 0x3e0fb40 allocates a fixed 0x2d80 x 64 KiB (728 MiB, base PS5) or 0x3550 x 64 KiB
// (852 MiB, PS5 Pro) at boot, whatever the render size; 0x8530c20 (after every reset) asserts (int 0x41) when the
// peak of the render graph's transient targets exceeds it. Measured 2026-12-10: 2944x1656 needs 0x35fc0000
// (~864 MiB) and stops the title; 2560x1440, the title's own base PS5 size, fits.
inline constexpr uint64_t kPoolPages=GtaBuild::kPpsa38500.pool;
// mov eax,0x3550; mov ebx,0x2d80 and mov rax,[pool] (then shl 16; cmp; int 0x41): GtaBuild::Build::pool_sites.
inline constexpr std::array<ResetSite,2> kPoolSites=GtaBuild::kPpsa38500.pool_sites;
// The largest live height the pool holds: the title's own base PS5 render size, for either known pool.
inline uint32_t MaxHeightForPool(uint64_t pages) {
    return pages==0x2d80 || pages==0x3550 ? 1440u : 0u;
}
// Only the live transaction can suspend and drain fixed FG before a title reset.
inline bool LiveResetAllowed(bool product, const char* fg, const char* live_fg, const char* up) {
    if (!fg || !up) return false;
    if (!std::strcmp(fg, "off")) return true;
    const bool route_fg = !std::strcmp(fg, "fsr3") || !std::strcmp(fg, "mako") || !std::strcmp(fg, "mako_dynamic") || !std::strcmp(fg, "lsfg");
    return product && live_fg && !std::strcmp(live_fg, "1") && route_fg &&
           (!std::strcmp(up, "hlx_fsr4") || !std::strcmp(up, "hlx_dlss_e"));
}
// Five non-native presets at 3840x2160 output: the exact float32 the validated startup patches use.
struct LivePreset { uint32_t w,h,bits; };
inline constexpr std::array<LivePreset,5> kLivePresets={{
    {1280,720,0x3eaaaaab},{1920,1080,0x3f000000},{2304,1296,0x3f19999a},{2560,1440,0x3f2aaaab},{2944,1656,0x3f444444}}};
inline const LivePreset* PresetForHeight(uint32_t h) {
    for(const auto& p:kLivePresets) if(p.h==h) return &p;
    return nullptr;
}
// The getter's own arithmetic (vcvttss2si of scale*3840, scale*2160).
inline bool PresetBitsExact(const LivePreset& p) {
    float s=0; std::memcpy(&s,&p.bits,4);
    return static_cast<uint32_t>(s*3840.0f)==p.w && static_cast<uint32_t>(s*2160.0f)==p.h;
}
// The registered reset callback list at `base` (0x41e2dc0's layout), read-only: both resize callbacks
// present, each with the title's invoker thunk (0x113c110 in 01.002.001).
inline bool ResetCallbacksRegisteredAt(uint64_t base, const GtaBuild::Build& b = GtaBuild::kPpsa38500) {
    const auto* at=reinterpret_cast<const uint8_t*>(base);
    const uint32_t count=__atomic_load_n(reinterpret_cast<const uint32_t*>(at+b.reset_count),__ATOMIC_ACQUIRE);
    if(count==0 || count>0x40) return false;
    bool found[std::tuple_size_v<decltype(b.reset_callbacks)>]{};
    for(uint32_t i=0;i<count;++i) {
        uint64_t fn=0,invoker=0;
        std::memcpy(&fn,at+b.reset_list+8+32ull*i,8);
        std::memcpy(&invoker,at+b.reset_list+8+32ull*i+0x18,8);
        if(invoker!=base+b.reset_invoker) continue;
        for(size_t k=0;k<b.reset_callbacks.size();++k) if(fn==base+b.reset_callbacks[k]) found[k]=true;
    }
    for(bool f:found) if(!f) return false;
    return true;
}
} // namespace Loader::GtaRenderScaleProbe

#if defined(KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER) && defined(__linux__) && defined(__x86_64__)
#include "common/virtualMemory.h"
#include "graphics/native_gpu/nativeUpscaler.h"
#include "loader/gtaLiveRender.h"
#include "loader/gtaPssr.h"
#include "loader/elf.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

namespace Loader::GtaRenderScaleProbe {
inline std::atomic<Data*> g_data{nullptr};
inline std::atomic<uint64_t> g_flips{0};
inline bool g_downshift = false;
inline bool g_getters=false;
inline bool g_lifecycle=false;
inline bool g_verbose=false; // KYTY_GTA_LIVE_SCALE_PROBE=1: periodic diagnostic lines
inline uint64_t g_base=0;
inline const GtaBuild::Build* g_build=nullptr; // set by Install before any hook or executor runs
inline std::array<const uint32_t*,6> g_dimensions{};
inline uint32_t g_initial_bits = 0;
inline uint64_t g_changed_at = 0;
inline bool g_restored = false;
// The engine-reset resize executor. Requests come from GtaLiveRender::g.request_h (KYTY_GTA_LIVE_RENDER=1: the
// native upscaler's orchestration, the PS menu) or, for the Game TAA diagnostic KYTY_GTA_LIVE_SCALE_TEST=reset,
// straight from a private control file.
struct ResetTest {
    bool enabled=false;
    bool product=false;           // KYTY_GTA_LIVE_RENDER=1
    std::string control;          // diagnostic: a file holding the requested height, consumed when read
    std::string live_control;     // product test: "render H" / "upscaler game|fsr4|dlss", through the menu's API
    uint32_t previous_bits=0, target_w=0, target_h=0;
    uint64_t requested_at=0;      // flip of the request; 0: none outstanding
    double requested_ms=0;
    uint64_t updater_calls=0, constructor_calls=0;
    unsigned requests=0;
};
inline ResetTest g_reset;
// Product executor idle path (no diagnostics, no control file): a flip with no request and no reset in flight returns
// before the hook's lock. Availability (renderer ready, pool, output size) is polled every g_poll_period hook calls:
// 30 until the engine is first published, then 300 (the request itself re-checks everything before resetting).
inline bool g_idle_fast = false;
inline std::atomic<bool> g_reset_outstanding{false};
inline std::atomic<uint32_t> g_poll_period{30};
inline std::atomic<uint64_t> g_calls{0};
inline double MonoMs() { timespec t{}; clock_gettime(CLOCK_MONOTONIC,&t); return double(t.tv_sec)*1000.0+double(t.tv_nsec)/1e6; }
inline long MemAvailableMiB() {
    FILE* f=std::fopen("/proc/meminfo","r"); if(!f) return -1;
    char line[128]; long kib=-1;
    while(std::fgets(line,sizeof(line),f)) if(std::sscanf(line,"MemAvailable: %ld kB",&kib)==1) break;
    std::fclose(f); return kib<0?-1:kib/1024;
}
inline uint8_t* Guest8(uint64_t rva) { return reinterpret_cast<uint8_t*>(g_base+rva); }
inline bool ResetCallbacksRegistered() { return ResetCallbacksRegisteredAt(g_base,*g_build); }
inline void SetProbeScale(Data* data, uint32_t bits, uint64_t flip) {
    __atomic_store_n(&data->scale_bits,bits,__ATOMIC_RELEASE);
    timespec t{}; clock_gettime(CLOCK_MONOTONIC,&t);
    std::fprintf(stderr,"[gta-scale-probe] change flip=%llu calls=%llu scale_bits=%08x mono_ms=%.2f\n",
        static_cast<unsigned long long>(flip),
        static_cast<unsigned long long>(__atomic_load_n(&data->calls,__ATOMIC_RELAXED)),
        bits,double(t.tv_sec)*1000.0+double(t.tv_nsec)/1000000.0);
}

inline uint8_t* g_frame_pending=nullptr;
inline bool InstallFrameCheck(uint64_t base) {
    const auto frame_check=g_build->frame_check;
    auto* site=reinterpret_cast<uint8_t*>(base+frame_check);
    if(!MatchFrameCheck(site,*g_build) || sysconf(_SC_PAGESIZE)!=kPending) return false;
    auto* mem=static_cast<uint8_t*>(mmap(nullptr,2*kPending,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
    if(mem==MAP_FAILED) return false;
    const auto code=FrameCheckCode(base+g_build->reset_flag,base+frame_check+15,base+frame_check+35);
    std::memcpy(mem,code.data(),code.size());
    if(mprotect(mem,kPending,PROT_READ|PROT_EXEC)!=0) {
        munmap(mem,2*kPending);
        return false;
    }
    // Installation runs before guest entry, alongside the exact-build preset hooks.
    uint8_t saved[15], jump[15]={0xff,0x25};
    std::memcpy(saved,site,sizeof(saved));
    std::memcpy(jump+6,&mem,8);
    jump[14]=0xcc;
    std::memcpy(site,jump,sizeof(jump));
    if(!Common::VirtualMemory::FlushInstructionCache(base+frame_check,sizeof(jump))) {
        std::memcpy(site,saved,sizeof(saved));
        (void)Common::VirtualMemory::FlushInstructionCache(base+frame_check,sizeof(saved));
        munmap(mem,2*kPending);
        return false;
    }
    g_frame_pending=mem+kPending;
    std::fprintf(stderr,"[%s] live render reset synchronized at frame check\n",g_build->title);
    return true;
}
inline void Install(Program* p) {
    const char* enable = std::getenv("KYTY_GTA_LIVE_SCALE_PROBE");
    const char* live = std::getenv("KYTY_GTA_LIVE_RENDER");
    const bool product = GtaPssr::Live() || (live && !std::strcmp(live,"1"));
    if ((!product && (!enable || std::strcmp(enable,"1"))) || !p || !p->elf || p->elf->IsShared()) return;
    g_verbose = enable && !std::strcmp(enable,"1");
    std::string title, version;
    const char* profile = std::getenv("KYTY_UPSCALER_PROFILE");
    if (!profile || !SystemContentParamSfoGetString("TITLE_ID",&title) ||
        !SystemContentParamSfoGetString("APP_VER",&version)) return;
    const auto* build = GtaBuild::Find(title, version);
    if (!build || !GtaBuild::IsProfile(*build, profile)) return;
    // A PSSR session was installed on one exact executable: never pair its executor with another.
    if (GtaPssr::Live() && GtaPssr::g_build != build) return;
    g_build = build;
    constexpr uint64_t rva=0x62eadc0;
    constexpr size_t length=18;
    const auto* eh=p->elf->GetEhdr();
    const auto* ph=p->elf->GetPhdr();
    auto in_segment=[&](uint64_t off,size_t bytes,unsigned flag) {
        for (Elf64_Half i=0;i<eh->e_phnum;++i) {
            if (ph[i].p_type==PT_LOAD && (ph[i].p_flags&flag)==flag &&
                off>=ph[i].p_vaddr && off-ph[i].p_vaddr<=ph[i].p_filesz &&
                bytes<=ph[i].p_filesz-(off-ph[i].p_vaddr)) return true;
        }
        return false;
    };
    auto valid_sites = [&] {
        auto writable=[&](uint64_t off,size_t n) {
            for (Elf64_Half i=0;i<eh->e_phnum;++i)
                if(ph[i].p_type==PT_LOAD && (ph[i].p_flags&(PF_R|PF_W))==(PF_R|PF_W) &&
                   off>=ph[i].p_vaddr && off-ph[i].p_vaddr<=ph[i].p_memsz && n<=ph[i].p_memsz-(off-ph[i].p_vaddr)) return true;
            return false;
        };
        const auto& b=*build;
        bool ok=
            writable(b.reset_flag,2) && writable(b.reset_list,8+32*0x40) && writable(b.renderer_ready,1) &&
            writable(b.pool,8) && writable(b.render,8) && writable(b.final_output,8);
        for(const auto& s:b.reset_sites)
            ok=ok && in_segment(s.rva,s.length,PF_X) && !std::memcmp(reinterpret_cast<const void*>(p->base_vaddr+s.rva),s.bytes.data(),s.length);
        for(const auto& s:b.pool_sites)
            ok=ok && in_segment(s.rva,s.length,PF_X) && !std::memcmp(reinterpret_cast<const void*>(p->base_vaddr+s.rva),s.bytes.data(),s.length);
        return ok;
    };
    auto sync_ready = [&] {
        const auto* v=std::getenv("KYTY_LIVE_RENDER_SCALE_SYNC");
        if(v && !std::strcmp(v,"0")) return true;
        if(in_segment(build->frame_check,36,PF_X) && InstallFrameCheck(p->base_vaddr)) return true;
        std::fprintf(stderr,"[%s] frame check unavailable, live resize disabled\n",build->title);
        return false;
    };
    if (GtaPssr::Live()) {
        // Only share the checked renderer reset executor. Never hook a TAA setter or getter here.
        if (!valid_sites() || !sync_ready()) return;
        static Data native;
        native.scale_bits = GtaPssr::scale_bits;
        g_base = p->base_vaddr;
        g_reset.enabled = g_reset.product = g_idle_fast = true;
        g_data.store(&native, std::memory_order_release);
        std::fprintf(stderr, "[pssr-base] mode 5 resize executor ready (%s %s)\n", build->title, build->version);
        return;
    }
    // The setter hook, the TAA live render and the diagnostics below were made on the original executable only.
    if (!build->original) {
        std::fprintf(stderr, "[gta-scale-probe] %s %s: only the PSSR route's resize executor is available\n", build->title,
                     build->version);
        return;
    }
    if (!in_segment(rva,length,PF_X)) return;
    auto* entry=reinterpret_cast<uint8_t*>(p->base_vaddr+rva);
    std::array<uint8_t,length> old{};
    std::memcpy(old.data(),entry,length);
    constexpr std::array<uint8_t,13> suffix={0x89,0x87,0x90,0,0,0,0x89,0x87,0x94,0,0,0,0xc3};
    constexpr std::array<uint8_t,5> broadcast={0xc4,0xe2,0x79,0x18,0x05};
    constexpr std::array<uint8_t,9> store={0xc5,0xf8,0x13,0x87,0x90,0,0,0,0xc3};
    uint32_t bits=0;
    const bool immediate=old[0]==0xb8 && !std::memcmp(old.data()+5,suffix.data(),suffix.size());
    if (immediate) {
        std::memcpy(&bits,old.data()+1,4);
    } else if (!std::memcmp(old.data(),broadcast.data(),broadcast.size()) &&
               !std::memcmp(old.data()+9,store.data(),store.size())) {
        int32_t disp=0; std::memcpy(&disp,old.data()+5,4);
        // Only the three already verified classic preset constant addresses.
        if (disp!=0x03990c23 && disp!=0x037bf44b && disp!=0x037cde63) return;
        const uint64_t off=static_cast<uint64_t>(static_cast<int64_t>(rva)+9+disp);
        if (!in_segment(off,4,PF_R)) return;
        std::memcpy(&bits,reinterpret_cast<const void*>(p->base_vaddr+off),4);
    } else {
        std::fprintf(stderr,"[gta-scale-probe] unexpected setter bytes; not installed\n");
        return;
    }
    float scale=0; std::memcpy(&scale,&bits,4);
    if (!std::isfinite(scale) || scale<0.2f || scale>1.0f) return;
    const long page=sysconf(_SC_PAGESIZE);
    if (page<4096 || page>65536 || sizeof(Data)>static_cast<size_t>(page)) return;
    auto* mem=static_cast<uint8_t*>(mmap(nullptr,2*page,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
    if (mem==MAP_FAILED) return;
    auto* data=new (mem+page) Data{};
    data->scale_bits=bits;
    const char* trace=std::getenv("KYTY_GTA_LIVE_SCALE_GETTERS");
    g_getters=trace && !std::strcmp(trace,"1");
    constexpr uint64_t getters_rva[]={0x62eade0,0x62eae30};
    if(g_getters) {
        if (!in_segment(getters_rva[0],kGetter0.size(),PF_X) ||
            !in_segment(getters_rva[1],kGetter1.size(),PF_X) ||
            !in_segment(0x9c7a2dc,4,PF_R) || !in_segment(0x9c7be34,4,PF_R) ||
            std::memcmp(reinterpret_cast<const void*>(p->base_vaddr+getters_rva[0]),kGetter0.data(),kGetter0.size()) ||
            std::memcmp(reinterpret_cast<const void*>(p->base_vaddr+getters_rva[1]),kGetter1.data(),kGetter1.size())) {
            std::fprintf(stderr,"[gta-scale-probe] getter bytes mismatch; not installed\n");
            munmap(mem,2*page);return;
        }
        std::memcpy(&data->clamp_max,reinterpret_cast<const void*>(p->base_vaddr+0x9c7a2dc),4);
        std::memcpy(&data->clamp_min,reinterpret_cast<const void*>(p->base_vaddr+0x9c7be34),4);
        for(unsigned i=0;i<2;++i) {
            const size_t off=(i+1)*256;
            const auto code=MakeGetterStub(i,static_cast<int32_t>(page-off));
            std::memcpy(mem+off,code.data(),code.size());
        }
    }
    const char* life=std::getenv("KYTY_GTA_LIVE_SCALE_LIFECYCLE");
    g_lifecycle=life && !std::strcmp(life,"1");
    if(g_lifecycle) {
        for(unsigned i=0;i<3;++i) {
            if(!in_segment(kLifecycleRva[i],kLifecycleLen[i],PF_X) ||
                std::memcmp(reinterpret_cast<const void*>(p->base_vaddr+kLifecycleRva[i]),kLifecycleBytes[i].data(),kLifecycleLen[i])) {
                std::fprintf(stderr,"[gta-life-probe] prologue mismatch %u; not installed\n",i);
                munmap(mem,2*page);return;
            }
            const auto off=(i+3)*256;
            const auto code=MakeLifecycleStub(i,static_cast<int32_t>(page-off),p->base_vaddr);
            std::memcpy(mem+off,code.data(),code.size());
        }
    }
    // The product executor (KYTY_GTA_LIVE_RENDER=1 without the probe's diagnostics) needs no setter telemetry.
    const auto stub=MakeStub(immediate,static_cast<int32_t>(page),!product || g_verbose);
    std::memcpy(mem,stub.data(),stub.size());
    if (mprotect(mem,page,PROT_READ|PROT_EXEC)!=0) { munmap(mem,2*page); return; }
    // Only installed before guest entry; no running code is rewritten.
    std::array<uint8_t,length> jump{};
    jump.fill(0x90);
    jump[0]=0xff; jump[1]=0x25; // absolute indirect jmp [rip+0]
    std::memset(jump.data()+2,0,4);
    const auto dest=reinterpret_cast<uint64_t>(mem);
    std::memcpy(jump.data()+6,&dest,8);
    std::memcpy(entry,jump.data(),jump.size());
    if (!Common::VirtualMemory::FlushInstructionCache(reinterpret_cast<uint64_t>(entry),jump.size())) {
        std::memcpy(entry,old.data(),old.size());
        (void)Common::VirtualMemory::FlushInstructionCache(reinterpret_cast<uint64_t>(entry),old.size());
        munmap(mem,2*page); return;
    }
    if(g_getters) {
        // Both whole leaf bodies were verified; execute unchanged semantics in RX stubs.
        for(unsigned i=0;i<2;++i) {
            auto* at=reinterpret_cast<uint8_t*>(p->base_vaddr+getters_rva[i]);
            const auto dest=reinterpret_cast<uint64_t>(mem+(i+1)*256);
            std::memcpy(jump.data()+6,&dest,8);
            std::memcpy(at,jump.data(),jump.size());
            if (!Common::VirtualMemory::FlushInstructionCache(reinterpret_cast<uint64_t>(at),jump.size())) {
                // All hooks are installed prior to guest execution. Restore both on failure.
                std::memcpy(reinterpret_cast<void*>(p->base_vaddr+getters_rva[0]),kGetter0.data(),kGetter0.size());
                std::memcpy(reinterpret_cast<void*>(p->base_vaddr+getters_rva[1]),kGetter1.data(),kGetter1.size());
                std::memcpy(entry,old.data(),old.size());
                (void)Common::VirtualMemory::FlushInstructionCache(reinterpret_cast<uint64_t>(entry),old.size());
                for(auto r:getters_rva) (void)Common::VirtualMemory::FlushInstructionCache(p->base_vaddr+r,jump.size());
                munmap(mem,2*page);return;
            }
        }
        // BSS dimensions are only observed, never written.
        const uint64_t dims[]={g_build->render,g_build->render+4,g_build->post,g_build->post+4,g_build->final_output,g_build->final_output+4};
        for(unsigned n=0;n<6;++n) for(Elf64_Half i=0;i<eh->e_phnum;++i) {
            const auto off=dims[n];
            if(ph[i].p_type==PT_LOAD && (ph[i].p_flags&PF_R) &&
                off>=ph[i].p_vaddr && off-ph[i].p_vaddr<=ph[i].p_memsz &&
                4<=ph[i].p_memsz-(off-ph[i].p_vaddr))
                g_dimensions[n]=reinterpret_cast<const uint32_t*>(p->base_vaddr+off);
        }
        g_base=p->base_vaddr;
        std::fprintf(stderr,"[gta-scale-probe] getter trace enabled\n");
    }
    if(g_lifecycle) {
        for(unsigned i=0;i<3;++i) {
            auto* at=reinterpret_cast<uint8_t*>(p->base_vaddr+kLifecycleRva[i]);
            std::array<uint8_t,19> patch{};patch.fill(0x90);
            patch[0]=0xff;patch[1]=0x25;std::memset(patch.data()+2,0,4);
            const auto dest=reinterpret_cast<uint64_t>(mem+(i+3)*256);
            std::memcpy(patch.data()+6,&dest,8);
            std::memcpy(at,patch.data(),kLifecycleLen[i]);
            if(!Common::VirtualMemory::FlushInstructionCache(reinterpret_cast<uint64_t>(at),kLifecycleLen[i])) {
                for(unsigned j=0;j<=i;++j) {
                    const auto a=p->base_vaddr+kLifecycleRva[j];
                    std::memcpy(reinterpret_cast<void*>(a),kLifecycleBytes[j].data(),kLifecycleLen[j]);
                    (void)Common::VirtualMemory::FlushInstructionCache(a,kLifecycleLen[j]);
                }
                if(g_getters) {
                    std::memcpy(reinterpret_cast<void*>(p->base_vaddr+getters_rva[0]),kGetter0.data(),kGetter0.size());
                    std::memcpy(reinterpret_cast<void*>(p->base_vaddr+getters_rva[1]),kGetter1.data(),kGetter1.size());
                    for(auto r:getters_rva) (void)Common::VirtualMemory::FlushInstructionCache(p->base_vaddr+r,jump.size());
                }
                std::memcpy(entry,old.data(),old.size());
                (void)Common::VirtualMemory::FlushInstructionCache(reinterpret_cast<uint64_t>(entry),old.size());
                munmap(mem,2*page);return;
            }
        }
        g_base=p->base_vaddr;
        std::fprintf(stderr,"[gta-life-probe] installed three observation-only hooks\n");
    }
    g_flips.store(0,std::memory_order_relaxed);
    g_initial_bits=bits;
    const auto* change=std::getenv("KYTY_GTA_LIVE_SCALE_TEST");
    const auto* up=std::getenv("KYTY_UPSCALER");
    const auto* fg=std::getenv("KYTY_FRAMEGEN");
    g_downshift=!product && change && !std::strcmp(change,"downshift") &&
        bits==0x3f000000 && up && !std::strcmp(up,"game") &&
        fg && !std::strcmp(fg,"off");
    g_changed_at=0; g_restored=false;
    std::fprintf(stderr,"[gta-scale-probe] downshift_test=%d\n",int(g_downshift));
    g_reset=ResetTest{};
    GtaLiveRender::g.engine.store(static_cast<int>(GtaLiveRender::Engine::Unavailable),std::memory_order_release);
    const bool test_reset=change && !std::strcmp(change,"reset");
    if(test_reset || product) {
        const LivePreset* start=nullptr;
        for(const auto& q:kLivePresets) if(q.bits==bits && PresetBitsExact(q)) start=&q;
        const char* control=std::getenv("KYTY_GTA_LIVE_SCALE_CONTROL");
        const char* live_control=std::getenv("KYTY_GTA_LIVE_CONTROL");
        bool ok=start && LiveResetAllowed(product, fg, std::getenv("KYTY_FRAMEGEN_LIVE"), up) &&
            (product || (control && *control=='/' && !std::strcmp(up,"game"))) && valid_sites() && sync_ready();
        if(ok) {
            g_reset.enabled=true;
            g_reset.product=product;
            if(!product) g_reset.control=control;
            if(product && live_control && *live_control=='/') g_reset.live_control=live_control;
            g_base=p->base_vaddr;
        }
        std::fprintf(stderr,"[gta-reset-probe] enabled=%d product=%d startup=%ux%u control=%s live_control=%s\n",int(g_reset.enabled),
            int(product),start?start->w:0,start?start->h:0,control&&!product?control:"(none)",
            g_reset.live_control.empty()?"(none)":g_reset.live_control.c_str());
    }
    g_reset_outstanding.store(false,std::memory_order_relaxed);
    g_poll_period.store(30,std::memory_order_relaxed);
    g_calls.store(0,std::memory_order_relaxed);
    g_idle_fast=product && !g_verbose && !g_downshift && g_reset.live_control.empty();
    g_data.store(data,std::memory_order_release);
    std::fprintf(stderr,"[gta-scale-probe] installed, scale=%.9g bits=%08x variant=%s idle_fast=%d\n",scale,bits,
                 immediate?"immediate":"broadcast",int(g_idle_fast));
}
inline void LogResetState(const char* what,Data* data,uint64_t flip) {
    auto load32=[](uint64_t rva){return __atomic_load_n(reinterpret_cast<const uint32_t*>(Guest8(rva)),__ATOMIC_RELAXED);};
    const auto& up=data->lifecycle[0];
    const auto& ctor=data->lifecycle[2];
    std::fprintf(stderr,"[gta-reset-probe] %s flip=%llu mono_ms=%.2f flag=%u busy=%u scale_bits=%08x dims=%ux%u %ux%u %ux%u "
        "updater_calls=%llu ctor_calls=%llu ctor_args=%u,%u,%u,%u mem_avail_mib=%ld\n",
        what,(unsigned long long)flip,MonoMs(),unsigned(__atomic_load_n(Guest8(g_build->reset_flag),__ATOMIC_RELAXED)),
        unsigned(__atomic_load_n(Guest8(g_build->reset_busy),__ATOMIC_RELAXED)),__atomic_load_n(&data->scale_bits,__ATOMIC_RELAXED),
        load32(g_build->render),load32(g_build->render+4),load32(g_build->post),load32(g_build->post+4),
        load32(g_build->final_output),load32(g_build->final_output+4),
        (unsigned long long)__atomic_load_n(&up.calls,__ATOMIC_RELAXED),(unsigned long long)__atomic_load_n(&ctor.calls,__ATOMIC_RELAXED),
        __atomic_load_n(&ctor.arg2,__ATOMIC_RELAXED),__atomic_load_n(&ctor.arg3,__ATOMIC_RELAXED),
        __atomic_load_n(&ctor.arg4,__ATOMIC_RELAXED),__atomic_load_n(&ctor.arg5,__ATOMIC_RELAXED),MemAvailableMiB());
}
// Returns the requested height from the private control file (consumed), or 0.
inline uint32_t TakeControlRequest() {
    char buf[32]{};
    FILE* f=std::fopen(g_reset.control.c_str(),"re");
    if(!f) return 0;
    const size_t n=std::fread(buf,1,sizeof(buf)-1,f);
    std::fclose(f);
    (void)unlink(g_reset.control.c_str());
    buf[n]=0;
    unsigned h=0;
    return std::sscanf(buf,"%u",&h)==1 ? h : 0;
}
// Product test only (KYTY_GTA_LIVE_CONTROL): one line "render H" or "upscaler game|fsr4|dlss", consumed when read and
// passed to the same API the PS menu uses.
inline void TakeLiveControl() {
    char buf[48]{};
    FILE* f=std::fopen(g_reset.live_control.c_str(),"re");
    if(!f) return;
    const size_t n=std::fread(buf,1,sizeof(buf)-1,f);
    std::fclose(f);
    (void)unlink(g_reset.live_control.c_str());
    buf[n]=0;
    char what[16]{},arg[16]{};
    if(std::sscanf(buf,"%15s %15s",what,arg)!=2) return;
    bool ok=false;
    if(!std::strcmp(what,"render")) {
        char* end=nullptr;
        const auto h=std::strtoul(arg,&end,10);
        if(end!=arg && *end=='\0' && h<=UINT32_MAX)
            ok=NativeUpscaler::RequestLiveRender(static_cast<uint32_t>(h));
    }
    else if(!std::strcmp(what,"upscaler")) {
        using NativeUpscaler::UpscalerKind;
        if(!std::strcmp(arg,"dlss")) ok=NativeUpscaler::RequestLiveUpscaler(UpscalerKind::HlxDlss);
        if(!std::strcmp(arg,"fsr4")) ok=NativeUpscaler::RequestLiveUpscaler(UpscalerKind::Hlx);
        if(!std::strcmp(arg,"game")) ok=NativeUpscaler::RequestLiveUpscaler(UpscalerKind::Game);
    }
    std::fprintf(stderr,"[gta-live-control] %s %s accepted=%d\n",what,arg,int(ok));
}
inline void Publish(GtaLiveRender::Engine e) {
    GtaLiveRender::g.engine.store(static_cast<int>(e),std::memory_order_release);
}
inline void PublishReply(GtaLiveRender::Engine e) {
    Publish(e);
    GtaLiveRender::g.replies.fetch_add(1,std::memory_order_release);
}
inline uint32_t ReadFinalOutputSize() {
    const uint32_t w=__atomic_load_n(reinterpret_cast<const uint32_t*>(Guest8(g_build->final_output)),__ATOMIC_ACQUIRE);
    const uint32_t h=__atomic_load_n(reinterpret_cast<const uint32_t*>(Guest8(g_build->final_output+4)),__ATOMIC_ACQUIRE);
    return w<=UINT16_MAX && h<=UINT16_MAX ? (w<<16u)|h : 0;
}
inline void PublishEngineSize() {
    const uint32_t w=__atomic_load_n(reinterpret_cast<const uint32_t*>(Guest8(g_build->render)),__ATOMIC_ACQUIRE);
    const uint32_t h=__atomic_load_n(reinterpret_cast<const uint32_t*>(Guest8(g_build->render+4)),__ATOMIC_ACQUIRE);
    GtaLiveRender::g.engine_w.store(w,std::memory_order_release);
    GtaLiveRender::g.engine_h.store(h,std::memory_order_release);
    if(g_reset.product) GtaLiveRender::g.output_size.store(ReadFinalOutputSize(),std::memory_order_release);
}
inline void ResetTestFlip(Data* data,uint64_t flip,bool poll) {
    auto& r=g_reset;
    using GtaLiveRender::Engine;
    using GtaLiveRender::RejectReason;
    auto& shared=GtaLiveRender::g;
    if(r.requested_at) {
        const bool cleared=(!g_frame_pending || !__atomic_load_n(g_frame_pending,__ATOMIC_ACQUIRE)) &&
                           __atomic_load_n(Guest8(g_build->reset_flag),__ATOMIC_ACQUIRE)==0 &&
                           __atomic_load_n(Guest8(g_build->reset_busy),__ATOMIC_ACQUIRE)==0;
        if(cleared) {
            std::fprintf(stderr,"[gta-reset-probe] processed request=%u target=%ux%u after_flips=%llu after_ms=%.2f updater_delta=%llu ctor_delta=%llu\n",
                r.requests,r.target_w,r.target_h,(unsigned long long)(flip-r.requested_at),MonoMs()-r.requested_ms,
                (unsigned long long)(__atomic_load_n(&data->lifecycle[0].calls,__ATOMIC_RELAXED)-r.updater_calls),
                (unsigned long long)(__atomic_load_n(&data->lifecycle[2].calls,__ATOMIC_RELAXED)-r.constructor_calls));
            LogResetState("after",data,flip);
            r.requested_at=0;
            g_reset_outstanding.store(false,std::memory_order_release);
            PublishEngineSize();
            PublishReply(Engine::Idle);
        } else if(flip-r.requested_at>=600) {
            // The renderer may still be consuming this request. Leave the scale and flag together.
            std::fprintf(stderr,"[gta-reset-probe] timeout request=%u; live changes disabled\n",r.requests);
            LogResetState("timeout",data,flip);
            r.requested_at=0;
            g_reset_outstanding.store(false,std::memory_order_release);
            PublishReply(Engine::TimedOut);
        }
        return;
    }
    if(shared.engine.load(std::memory_order_acquire)==static_cast<int>(Engine::TimedOut)) return;
    const bool ready=__atomic_load_n(Guest8(g_build->renderer_ready),__ATOMIC_ACQUIRE)==1;
    if(ready && poll) {
        PublishEngineSize();
        // The bound is the title's own pool, read live (it is allocated once at boot).
        uint64_t pages=0;std::memcpy(&pages,Guest8(g_build->pool),8);
        shared.max_h.store(MaxHeightForPool(pages),std::memory_order_release);
        if(shared.engine.load(std::memory_order_acquire)==static_cast<int>(Engine::Unavailable)) Publish(Engine::Idle);
        if(g_idle_fast) g_poll_period.store(300,std::memory_order_relaxed);
        if(!r.live_control.empty()) TakeLiveControl();
    }
    // Read before the exchange: an idle flip makes no locked write to the shared request word.
    uint32_t h=shared.request_h.load(std::memory_order_acquire)!=0 ? shared.request_h.exchange(0,std::memory_order_acq_rel) : 0u;
    if(!h && !r.product && poll) h=TakeControlRequest();
    if(!h) return;
    const LivePreset* p=PresetForHeight(h);
    uint64_t pages=0;std::memcpy(&pages,Guest8(g_build->pool),8);
    const auto max_h=MaxHeightForPool(pages);
    RejectReason why=!p||!PresetBitsExact(*p)?RejectReason::NotPreset:
        h>max_h || (GtaPssr::Live() && (pages!=0x2d80 || !GtaPssr::SupportedSize(p->w,h)))?RejectReason::PoolCapacity:
        !ready?RejectReason::NotReady:
        r.product && ReadFinalOutputSize()!=((3840u<<16u)|2160u)?RejectReason::OutputChanged:
        __atomic_load_n(Guest8(g_build->reset_flag),__ATOMIC_ACQUIRE)!=0||__atomic_load_n(Guest8(g_build->reset_busy),__ATOMIC_ACQUIRE)!=0?RejectReason::ResetPending:
        !ResetCallbacksRegistered()?RejectReason::CallbacksMissing:RejectReason::None;
    if(why!=RejectReason::None) {
        std::fprintf(stderr,"[gta-reset-probe] rejected height=%u flip=%llu: %s (pool %llu x 64 KiB, max height %u)\n",h,(unsigned long long)flip,
            GtaLiveRender::RejectText(static_cast<int>(why)),(unsigned long long)pages,max_h);
        shared.reject.store(static_cast<int>(why),std::memory_order_release);
        PublishReply(Engine::Rejected);
        return;
    }
    shared.reject.store(0,std::memory_order_release);
    Publish(Engine::Resetting);
    r.requests++;
    r.previous_bits=__atomic_load_n(&data->scale_bits,__ATOMIC_ACQUIRE);
    r.target_w=p->w; r.target_h=p->h;
    r.updater_calls=__atomic_load_n(&data->lifecycle[0].calls,__ATOMIC_RELAXED);
    r.constructor_calls=__atomic_load_n(&data->lifecycle[2].calls,__ATOMIC_RELAXED);
    LogResetState("before",data,flip);
    if (GtaPssr::Live()) __atomic_store_n(&GtaPssr::scale_bits,p->bits,__ATOMIC_RELEASE);
    SetProbeScale(data,p->bits,flip);
    r.requested_at=flip; r.requested_ms=MonoMs();
    g_reset_outstanding.store(true,std::memory_order_release);
    // Publish after scale and target. Only explicit legacy mode writes the reset flag here.
    __atomic_store_n(g_frame_pending ? g_frame_pending : Guest8(g_build->reset_flag),uint8_t{1},__ATOMIC_RELEASE);
    std::fprintf(stderr,"[gta-reset-probe] requested=%u target=%ux%u bits=%08x previous=%08x flip=%llu\n",
        r.requests,p->w,p->h,p->bits,r.previous_bits,(unsigned long long)flip);
}
inline void OnFlip() {
    auto* data=g_data.load(std::memory_order_acquire);
    if (!data) return;
    // Plain load/store: a lost increment between racing callers only shifts the next availability poll.
    const uint64_t call=g_calls.load(std::memory_order_relaxed)+1;
    g_calls.store(call,std::memory_order_relaxed);
    const bool poll=call%g_poll_period.load(std::memory_order_relaxed)==0;
    if (g_idle_fast && !poll && !g_reset_outstanding.load(std::memory_order_acquire) &&
        GtaLiveRender::g.request_h.load(std::memory_order_acquire)==0) return;
    // CPU, EOP submission and GPU completion paths can all call this hook.
    static std::mutex flip_mutex;
    const std::unique_lock lock(flip_mutex,std::try_to_lock);
    if (!lock.owns_lock()) return;
    const auto flip=g_flips.fetch_add(1,std::memory_order_relaxed)+1;
    if (g_reset.enabled) ResetTestFlip(data,flip,g_idle_fast ? poll : flip%30==0);
    // Single isolated 1080p -> 720p -> 1080p test. No menu or Helix resource changes.
    // Wait until gameplay and a sustained setter cadence have been observed.
    if (g_downshift && flip%120==0) {
        const auto calls=__atomic_load_n(&data->calls,__ATOMIC_RELAXED);
        if (!g_changed_at && flip>=1800 && calls>=1500) {
            g_changed_at=flip;
            SetProbeScale(data,0x3eaaaaab,flip);
        } else if (g_changed_at && !g_restored && flip>=g_changed_at+600) {
            g_restored=true;
            SetProbeScale(data,g_initial_bits,flip);
        }
    }
    if (g_verbose && (flip==1 || flip%120==0)) {
        const auto calls=__atomic_load_n(&data->calls,__ATOMIC_RELAXED);
        std::fprintf(stderr,"[gta-scale-probe] flip=%llu setter_calls=%llu\n",
            static_cast<unsigned long long>(flip),static_cast<unsigned long long>(calls));
        if(g_reset.enabled && flip%600==0) LogResetState("tick",data,flip);
        if(g_lifecycle) {
            auto load=[](const auto* p){return __atomic_load_n(p,__ATOMIC_RELAXED);};
            for(unsigned i=0;i<3;++i) {
                const auto& t=data->lifecycle[i];
                const uint64_t caller=load(&t.caller);
                std::fprintf(stderr,"[gta-life-probe] flip=%llu fn=%u calls=%llu caller=%llx object=%llx arg1=%llx args=%u,%u,%u,%u\n",
                    (unsigned long long)flip,i,(unsigned long long)load(&t.calls),
                    (unsigned long long)(caller>=g_base?caller-g_base:0),
                    (unsigned long long)load(&t.object),(unsigned long long)load(&t.arg1),
                    load(&t.arg2),load(&t.arg3),load(&t.arg4),load(&t.arg5));
            }
        }
        if(g_getters) {
            auto load=[](const auto* p){return __atomic_load_n(p,__ATOMIC_RELAXED);};
            auto rva=[&](uint64_t a){return static_cast<unsigned long long>(a>=g_base?a-g_base:0);};
            for(unsigned i=0;i<2;++i) {
                const auto& t=data->getters[i];
                std::fprintf(stderr,"[gta-getter-probe] flip=%llu getter=%u calls=%llu caller=%llx object=%llx in=%ux%u out=%ux%u setter_caller=%llx setter_object=%llx\n",
                    (unsigned long long)flip,i,(unsigned long long)load(&t.calls),rva(load(&t.caller)),
                    (unsigned long long)load(&t.object),load(&t.input_w),load(&t.input_h),load(&t.output_w),load(&t.output_h),
                    rva(load(&data->setter_caller)),(unsigned long long)load(&data->setter_object));
            }
            uint32_t d[6]{};for(unsigned i=0;i<6;++i) if(g_dimensions[i]) d[i]=load(g_dimensions[i]);
            std::fprintf(stderr,"[gta-global-probe] flip=%llu dims=%ux%u %ux%u %ux%u\n",(unsigned long long)flip,d[0],d[1],d[2],d[3],d[4],d[5]);
        }
    }
}
} // namespace Loader::GtaRenderScaleProbe
#endif

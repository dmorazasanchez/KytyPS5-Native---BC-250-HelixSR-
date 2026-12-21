#include "loader/gtaRenderScaleProbe.h"
#include <sys/mman.h>
#include <unistd.h>
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <bit>
using namespace Loader::GtaRenderScaleProbe;
int main() {
    assert(LiveResetAllowed(true, "off", nullptr, "game"));
    for (const char* up: {"hlx_fsr4", "hlx_dlss_e"}) {
        assert(LiveResetAllowed(true, "fsr3", "1", up));
        assert(!LiveResetAllowed(false, "fsr3", "1", up));
        assert(!LiveResetAllowed(true, "fsr3", nullptr, up));
        assert(!LiveResetAllowed(true, "fsr3_dynamic", "1", up));
    }
    assert(!LiveResetAllowed(true, "fsr3", "1", "game"));
    const auto page=sysconf(_SC_PAGESIZE);
    auto* mem=static_cast<uint8_t*>(mmap(nullptr,2*page,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
    assert(mem!=MAP_FAILED);
    // Synthetic continuations return 0 for release, 1 for deferred.
    std::array<uint8_t,15> site{0x41,0xf6,0xc6,1,0x75,0x1d,0x80,0x3d,0,0,0,0,0,0x75,0x14};
    int32_t d=kResetFlag-kFrameCheck-13;
    std::memcpy(site.data()+8,&d,4);
    assert(MatchFrameCheck(site.data()));
    for(auto& byte:site) {
        byte^=1;
        assert(!MatchFrameCheck(site.data()));
        byte^=1;
    }
    assert(page==kPending);
    auto* flag=mem+page+1;
    auto* pending=mem+page;
    const auto base=reinterpret_cast<uint64_t>(mem);
    const auto stub=FrameCheckCode(reinterpret_cast<uint64_t>(flag),base+512,base+528);
    std::memcpy(mem,stub.data(),stub.size());
    // Save r14, set r14d from the argument, jump to the stub. Restore r14 at both exits.
    const uint8_t enter[]={0x41,0x56,0x41,0x89,0xfe,0xe9,0xf6,0xfe,0xff,0xff};
    const uint8_t leave[]={0x41,0x5e,0xb8,0,0,0,0,0xc3};
    std::memcpy(mem+256,enter,sizeof(enter));
    std::memcpy(mem+512,leave,sizeof(leave));
    std::memcpy(mem+528,leave,sizeof(leave));
    mem[531]=1;
    assert(mprotect(mem,page,PROT_READ|PROT_EXEC)==0);
    auto frame=reinterpret_cast<int(*)(int)>(mem+256);
    for(int busy:{0,1}) for(int reset:{0,1}) for(int request:{0,1}) {
        *pending=request; *flag=reset;
        assert(frame(busy)==(busy||reset||request));
        assert(*pending==(busy&&request));
        assert(*flag==(reset||(!busy&&request)));
    }
    *flag=0; *pending=1;
    for(int i=0;i<10000;i++) {
        assert(frame(1)==1 && *pending==1 && *flag==0);
        assert(frame(0)==1 && *pending==0 && *flag==1);
        *flag=0;
        assert(frame(0)==0);
        *pending=1;
    }
    std::puts("PASS frame check, 15 rejected mutations, 8 states, 10000 deferred requests");
    auto* data=new (mem+page) Data{};
    for(bool immediate:{false,true}) {
        assert(mprotect(mem,page,PROT_READ|PROT_WRITE)==0);
        const auto code=MakeStub(immediate,static_cast<int32_t>(page));
        std::memcpy(mem,code.data(),code.size());
        assert(mprotect(mem,page,PROT_READ|PROT_EXEC)==0);
        auto fn=reinterpret_cast<void(*)(void*)>(mem);
        data->calls=0;
        for(float scale:{1.0f,23.0f/30,2.0f/3,0.6f,0.5f,1.0f/3}) {
            data->scale_bits=std::bit_cast<uint32_t>(scale);
            std::array<uint8_t,256> dst; dst.fill(0xa5);
            fn(dst.data());
            for(size_t i=0;i<dst.size();++i) if(i<0x90 || i>=0x98) assert(dst[i]==0xa5);
            uint32_t first=0,second=0;
            std::memcpy(&first,dst.data()+0x90,4);
            std::memcpy(&second,dst.data()+0x94,4);
            assert(first==data->scale_bits && second==data->scale_bits);
        }
        assert(data->calls==6);
        std::printf("PASS: %s, six scales, exact writes and call count\n",immediate?"immediate":"broadcast");
        // Product stub: identical writes, no telemetry stores at all.
        assert(mprotect(mem,page,PROT_READ|PROT_WRITE)==0);
        const auto plain=MakeStub(immediate,static_cast<int32_t>(page),false);
        std::memcpy(mem,plain.data(),plain.size());
        assert(mprotect(mem,page,PROT_READ|PROT_EXEC)==0);
        data->calls=0;data->setter_caller=0;data->setter_object=0;
        for(float scale:{1.0f,23.0f/30,2.0f/3,0.6f,0.5f,1.0f/3}) {
            data->scale_bits=std::bit_cast<uint32_t>(scale);
            std::array<uint8_t,256> dst; dst.fill(0xa5);
            fn(dst.data());
            for(size_t i=0;i<dst.size();++i) if(i<0x90 || i>=0x98) assert(dst[i]==0xa5);
            uint32_t first=0,second=0;
            std::memcpy(&first,dst.data()+0x90,4);
            std::memcpy(&second,dst.data()+0x94,4);
            assert(first==data->scale_bits && second==data->scale_bits);
        }
        assert(data->calls==0 && data->setter_caller==0 && data->setter_object==0);
        std::printf("PASS: %s product stub, exact writes, no telemetry stores\n",immediate?"immediate":"broadcast");
    }
    for(unsigned which=0;which<2;++which) {
        assert(mprotect(mem,page,PROT_READ|PROT_WRITE)==0);
        const auto code=MakeGetterStub(which,static_cast<int32_t>(page));
        std::memcpy(mem,code.data(),code.size());
        assert(mprotect(mem,page,PROT_READ|PROT_EXEC)==0);
        auto fn=reinterpret_cast<uint32_t(*)(void*,uint32_t*,uint32_t*,uint32_t,uint32_t)>(mem);
        data->clamp_max=std::bit_cast<uint32_t>(1.0f);
        data->clamp_min=std::bit_cast<uint32_t>(0.2f);
        for(float scale:{1.0f,23.0f/30,2.0f/3,0.6f,0.5f,1.0f/3,0.1f,1.5f}) {
            std::array<uint8_t,256> dst{};std::memcpy(dst.data()+0x90+which*4,&scale,4);
            uint32_t w=0,h=0;
            const auto v=which?scale:scale<0.2f?0.2f:scale>1.0f?1.0f:scale;
            const auto ret=fn(dst.data(),&w,&h,3840,2160);
            assert(w==uint32_t(3840*v) && h==uint32_t(2160*v) && ret==h);
            auto& t=data->getters[which];
            assert(t.object==reinterpret_cast<uint64_t>(dst.data()) && t.caller!=0);
            assert(t.input_w==3840 && t.input_h==2160 && t.output_w==w && t.output_h==h);
        }
        assert(data->getters[which].calls==8);
        std::printf("PASS: getter %u, six scales and clamp edges, exact results and telemetry\n",which);
    }
    // Sparse mock guest mapping: only the five relevant pages are committed.
    constexpr size_t mock_size=0xc000000;
    auto* guest=static_cast<uint8_t*>(mmap(nullptr,mock_size,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
    assert(guest!=MAP_FAILED);
    auto writable=[&](uint64_t off){assert(mprotect(guest+(off&~(uint64_t(page)-1)),page,PROT_READ|PROT_WRITE)==0);};
    writable(0xbf6df88);guest[0xbf6df88]=0x72;
    writable(0xa3e9fa8);const uint64_t marker=0x12345678abcdefff;
    std::memcpy(guest+0xa3e9fa8,&marker,8);
    const std::array<std::array<uint8_t,24>,3> tails={{
        {0x0f,0xb6,0xc0,0x48,0x83,0xc4,0x08,0x5b,0x5d,0xc3},
        {0x48,0x89,0xd8,0x48,0x81,0xc4,0x88,0,0,0,0x5b,0x5d,0xc3},
        {0x89,0xd0,0x01,0xc8,0x44,0x01,0xc0,0x44,0x01,0xc8,0x48,0x83,0xc4,0x68,0x5b,0x41,0x5c,0x41,0x5d,0x41,0x5e,0x41,0x5f,0x5d}
    }};
    for(unsigned which=0;which<3;++which) {
        const auto dest=kLifecycleRva[which]+kLifecycleLen[which];
        writable(dest);
        std::memcpy(guest+dest,tails[which].data(),tails[which].size());
        if(which==2)guest[dest+24]=0xc3;
        assert(mprotect(guest+(dest&~(uint64_t(page)-1)),page,PROT_READ|PROT_EXEC)==0);
        assert(mprotect(mem,page,PROT_READ|PROT_WRITE)==0);
        auto code=MakeLifecycleStub(which,static_cast<int32_t>(page),reinterpret_cast<uint64_t>(guest));
        std::memcpy(mem,code.data(),code.size());
        assert(mprotect(mem,page,PROT_READ|PROT_EXEC)==0);
        auto fn=reinterpret_cast<uint64_t(*)(uint64_t,uint64_t,uint32_t,uint32_t,uint32_t,uint32_t)>(mem);
        assert(fn(0x123,0x456,1920,1080,1280,720)==(which==0?0x72:which==1?marker:5000));
        auto& t=data->lifecycle[which];
        assert(t.calls==1 && t.caller && t.object==0x123 && t.arg1==0x456);
        assert(t.arg2==1920 && t.arg3==1080 && t.arg4==1280 && t.arg5==720);
        std::printf("PASS: lifecycle %u, original prologue semantics and all argument registers\n",which);
    }
    munmap(guest,mock_size);
    // Five non-native presets: exact getter arithmetic, ordered, and lookup by height only.
    uint32_t last_h=0;
    for(const auto& p:kLivePresets) {
        assert(PresetBitsExact(p) && p.h>last_h && p.w*9==p.h*16 && PresetForHeight(p.h)==&p);
        last_h=p.h;
    }
    assert(!PresetForHeight(2160) && !PresetForHeight(0) && !PresetForHeight(1081));
    std::printf("PASS: five live presets exact (720..1656), native and unknown heights rejected\n");
    assert(MaxHeightForPool(0x2d80)==1440 && MaxHeightForPool(0x3550)==1440);
    assert(MaxHeightForPool(0)==0 && MaxHeightForPool(0x3600)==0 && MaxHeightForPool(0x2d81)==0);
    for(const auto& p:kLivePresets) assert((p.h<=MaxHeightForPool(0x2d80))==(p.h!=1656));
    std::printf("PASS: live cap 1440 for both known pools, unknown pool disables live resize, 1656 never allowed\n");
    // Reset callback registry at the title's layout, in a sparse mock of its data segment.
    constexpr size_t reset_size=0xe400000;
    auto* rg=static_cast<uint8_t*>(mmap(nullptr,reset_size,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
    assert(rg!=MAP_FAILED);
    const auto lo=kResetList&~(uint64_t(page)-1);
    assert(mprotect(rg+lo,(kResetList+8+32*0x40-lo+page-1)&~(uint64_t(page)-1),PROT_READ|PROT_WRITE)==0);
    const auto b=reinterpret_cast<uint64_t>(rg);
    auto put=[&](uint32_t i,uint64_t fn,uint64_t inv){
        std::memcpy(rg+kResetList+8+32ull*i,&fn,8);std::memcpy(rg+kResetList+8+32ull*i+0x18,&inv,8);};
    auto count=[&](uint32_t n){std::memcpy(rg+kResetCount,&n,4);};
    count(0); assert(!ResetCallbacksRegisteredAt(b));
    put(0,b+0x6f72080,b+0x113c110); put(1,b+0x64fe220,b+0x113c110); put(2,b+0x44a2e60,b+0x113c110);
    count(3); assert(!ResetCallbacksRegisteredAt(b));            // rebuild callback missing
    put(3,b+0x64b0940,b+0x113c111); count(4); assert(!ResetCallbacksRegisteredAt(b)); // wrong invoker
    put(3,b+0x64b0940,b+0x113c110); assert(ResetCallbacksRegisteredAt(b));
    count(0x41); assert(!ResetCallbacksRegisteredAt(b));         // corrupt count
    std::printf("PASS: reset callback registry requires both resize callbacks with the title's invoker\n");
    munmap(rg,reset_size);
    // Every build: frame check, its callback registry, and each site's displacement reaching the build's own global.
    namespace GB=Loader::GtaBuild;
    for(const auto* g:GB::kBuilds) {
        std::array<uint8_t,15> fc{0x41,0xf6,0xc6,1,0x75,0x1d,0x80,0x3d,0,0,0,0,0,0x75,0x14};
        int32_t fd=static_cast<int32_t>(g->reset_flag-g->frame_check-13);
        std::memcpy(fc.data()+8,&fd,4);
        assert(MatchFrameCheck(fc.data(),*g));
        for(const auto* other:GB::kBuilds) if(other!=g) assert(!MatchFrameCheck(fc.data(),*other));
        assert(GB::RipReaches(g->reset_sites[0],2,7,g->reset_flag)); // RequestReset: mov byte [flag],1
        assert(GB::RipReaches(g->reset_sites[1],2,7,g->reset_flag)); // consumer: cmp byte [flag],1
        assert(GB::RipReaches(g->reset_sites[2],2,6,g->reset_flag)); // consumer: mov [flag],al
        assert(GB::RipReaches(g->reset_sites[3],2,7,g->reset_flag)); // HDR trigger
        assert(GB::RipReaches(g->pool_sites[1],3,7,g->pool));         // mov rax,[pool]
        assert(g->reset_busy==g->reset_flag+1 && g->reset_count==g->reset_list+4 && g->intact[0]==g->size);
        std::array<uint32_t,22> sorted=g->checks; std::sort(sorted.begin(),sorted.end());
        assert(std::adjacent_find(sorted.begin(),sorted.end())==sorted.end());
        const size_t span=(g->reset_list+8+32*0x40+page)&~(uint64_t(page)-1);
        auto* m=static_cast<uint8_t*>(mmap(nullptr,span,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
        assert(m!=MAP_FAILED);
        const auto l=g->reset_list&~(uint64_t(page)-1);
        assert(mprotect(m+l,span-l,PROT_READ|PROT_WRITE)==0);
        const auto mb=reinterpret_cast<uint64_t>(m);
        auto add=[&](uint32_t i,uint64_t fn,uint64_t inv){
            std::memcpy(m+g->reset_list+8+32ull*i,&fn,8);std::memcpy(m+g->reset_list+8+32ull*i+0x18,&inv,8);};
        uint32_t n=2;
        add(0,mb+g->reset_callbacks[0],mb+g->reset_invoker); add(1,mb+g->reset_callbacks[1],mb+g->reset_invoker);
        std::memcpy(m+g->reset_count,&n,4);
        assert(ResetCallbacksRegisteredAt(mb,*g));
        add(1,mb+g->reset_callbacks[1],mb+g->reset_invoker+1); assert(!ResetCallbacksRegisteredAt(mb,*g));
        munmap(m,span);
    }
    assert(GB::Find("PPSA38500","01.002.001")==&GB::kPpsa38500 && GB::Find("PPSA01547","01.003.001")==&GB::kPpsa01547);
    assert(!GB::Find("PPSA38500","01.003.001") && !GB::Find("PPSA01547","01.002.001") && !GB::Find("PPSA29660","01.003.001"));
    assert(GB::FindBySha256(GB::kPpsa01547.self_sha256)==&GB::kPpsa01547 && !GB::FindBySha256(""));
    assert(GB::IsProfile(GB::kPpsa01547,"/x/upscaler-profiles/PPSA01547-01.003.001-c6ffaa504ac5.tested.json"));
    assert(GB::IsProfile(GB::kPpsa01547,"PPSA01547-01.003.001-c6ffaa504ac5.json"));
    assert(GB::IsProfile(GB::kPpsa38500,"/p/PPSA38500-01.002.001-f32c890c6adf.tested.json"));
    assert(!GB::IsProfile(GB::kPpsa01547,"/p/PPSA38500-01.002.001-f32c890c6adf.tested.json"));
    assert(!GB::IsProfile(GB::kPpsa01547,"/p/xPPSA01547-01.003.001-c6ffaa504ac5.json"));
    assert(!GB::IsProfile(GB::kPpsa01547,"/p/PPSA01547-01.003.001-c6ffaa504ac5.calibration.json"));
    assert(GB::kPpsa38500.original && !GB::kPpsa01547.original);
    // The scene projection CS: the original's hash is the value ObservePssrPass had hard-coded; 01.003.001 recompiled it.
    assert(GB::kPpsa38500.scene_projection_cs==0x9de67a7435960e6aull &&
           GB::kPpsa01547.scene_projection_cs==0x9b8df8d0cdd6d0eaull);
    std::printf("PASS: %zu GTA VI builds: frame check, site displacements, callback registry, lookup by title/SHA/profile\n",
                GB::kBuilds.size());
    munmap(mem,2*page);
}

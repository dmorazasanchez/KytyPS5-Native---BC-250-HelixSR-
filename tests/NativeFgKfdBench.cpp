// Hardware smoke test for the BC-250 KFD queue. No window, Vulkan device or title.
#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "common/subsystems.h"
#include "common/threads.h"
#include "graphics/native_gpu/gemBacking.h"
#include "graphics/picture/framegen/kfd/engine.h"
#include "kernel/memory.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/mman.h>
namespace Picture::FrameGen::Kfd {
bool StepRequested() { return std::getenv("KYTY_FG_STEP") != nullptr; }
} // namespace Picture::FrameGen::Kfd
namespace Mem=Libs::LibKernel::Memory;
using namespace Picture::FrameGen;
int main(int argc,char** argv){
    setenv("KYTY_NATIVE_GPU_GEM","1",1);
    setenv("KYTY_NATIVE_GPU_KFD_MEMORY","1",1);
    setenv("KYTY_NATIVE_GPU_KFD_QUEUES","0",1);
	static Common::Subsystems subsystems;
	Common::InitializeThreads();
	subsystems.Initialize<Config::Lifecycle>();
	Config::ConfigOptions opts;
	opts.printf_direction = Config::LogDirection::Console;
	Config::Load(opts);
	subsystems.Initialize<Log::Lifecycle>();
	subsystems.Initialize<Mem::Lifecycle>();
    auto* gem=Mem::GetGemBacking();
    if(!gem)return 2;
    uint32_t w=argc>1?2560:640,h=argc>1?1440:384;
    uint32_t handle=0;uint64_t va=0,id=0;int fd=-1;
    const auto plane=w*h*4;
    if(!gem->CreateKfdBuffer(plane*4,false,&handle,&fd,&va,&id))return 3;
    auto* data=static_cast<uint32_t*>(mmap(nullptr,plane*4,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0));
    if(data==MAP_FAILED)return 4;
    GuideFrame f{};
    f.depth={plane*2,w/2,h/2,w/2};f.motion={plane*3,w/2,h/2,w/2};
    f.frame_ms=33.33f;f.fov_y=1;f.near_plane=1000;f.far_plane=0.1f;
    f.mv_scale[0]=f.mv_scale[1]=1;
    std::memset(data,0,plane*4);
    std::fill_n(data+w*h*2,w*h/4,0x3f000000u);
    {
        Kfd::Engine engine;
        if(!engine.Start(w,h,w/2,h/2,1,{0.5f,0.10f,0.30f}))return 5;
        // 1. Static check
        for(unsigned n=0;n<6;n++){
            for(unsigned y=0;y<h;y++)for(unsigned x=0;x<w;x++)
                data[y*w+x]=0xff204080u+((x/32+y/32)%2)*0x202020u;
            auto start=std::chrono::steady_clock::now();
            if(!engine.Run({va,w,h,false},{va+plane,w,h,false},f,va,n==0,false))return 6;
            double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
            unsigned errors=0;
            for(unsigned i=0;i<w*h;i++)errors+=((data[i]^data[w*h+i])&0xffffff)!=0;
            std::fprintf(stderr,"static %u %.3f ms, %08x, mismatches %u/%u\n",n,ms,data[w*h],errors,w*h);
            if(n>=2&&errors>w*h/100)return 7;
        }
        // 2. Motion interpolation check: bright vertical bar moving +32 px/frame
        // Depth (inverted): bar closer (0.8 = 0x3f4ccccd) than background (0.2 = 0x3e4ccccd).
        // Motion vectors (R16G16_FLOAT, mv_scale=1 in guide pixels): -16.0f (FP16 0xcc00) on bar, 0 on background.
        const unsigned dx=32, bar_w=128;
        const uint32_t mv_bar=0x0000cc00u; // (-16.0f, 0.0f) in R16G16_FLOAT
        for(unsigned n=0;n<8;n++){
            const unsigned bx=320+n*dx;
            for(unsigned y=0;y<h;y++)for(unsigned x=0;x<w;x++){
                bool in_bar=(x>=bx&&x<bx+bar_w);
                data[y*w+x]=in_bar?0xffe0e0e0u:(0xff182838u+((x/64+y/64)%2)*0x080808u);
            }
            for(unsigned y=0;y<h/2;y++)for(unsigned x=0;x<w/2;x++){
                bool in_bar=(x*2>=bx&&x*2<bx+bar_w);
                data[w*h*2+y*(w/2)+x]=in_bar?0x3f4ccccdu:0x3e4ccccdu;
                data[w*h*3+y*(w/2)+x]=in_bar?mv_bar:0u;
            }
            auto start=std::chrono::steady_clock::now();
            if(!engine.Run({va,w,h,false},{va+plane,w,h,false},f,va,n==0,false))return 8;
            double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
            // Measure centroid of bright pixels (R>180) on middle row of generated output
            double sum_x=0; unsigned count=0;
            const unsigned row=h/2;
            for(unsigned x=0;x<w;x++){
                uint32_t px=data[w*h+row*w+x];
                if((px&0xffu)>180){sum_x+=x;count++;}
            }
            double cx=count?sum_x/count:-1.0;
            double expected_mid=(bx-dx/2.0)+(bar_w-1)/2.0;
            std::fprintf(stderr,"motion %u %.3f ms, bar_curr=[%u..%u) gen_cx=%.1f expected_mid=%.1f (count=%u)\n",
                         n,ms,bx,bx+bar_w,cx,expected_mid,count);
            if(n>=3&&(count<bar_w/2||cx<expected_mid-8.0||cx>expected_mid+8.0))return 9;
        }
    }
    // 3. 10-bit HDR PQ check (A2B10G10R10_UNORM, format 50) verifying sub-8-bit 10-bit precision + motion midpoint
    {
        Kfd::Engine engine;
        if(!engine.Start(w,h,w/2,h/2,1,{0.5f,0.10f,0.30f},true,true))return 10;
        auto pack10=[](uint32_t r,uint32_t g,uint32_t b){return (3u<<30)|(b<<20)|(g<<10)|r;};
        // Odd 10-bit values (513, 257, 769) cannot be represented in 8-bit UNORM; verifies full 10-bit path.
        const uint32_t c_even=pack10(513,257,769), c_odd=pack10(641,385,897);
        for(unsigned n=0;n<4;n++){
            for(unsigned y=0;y<h;y++)for(unsigned x=0;x<w;x++)
                data[y*w+x]=((x/32+y/32)%2)?c_odd:c_even;
            for(unsigned i=0;i<(w/2)*(h/2);i++){data[w*h*2+i]=0x3f000000u;data[w*h*3+i]=0;}
            auto start=std::chrono::steady_clock::now();
            if(!engine.Run({va,w,h,false},{va+plane,w,h,false},f,va,n==0,false))return 11;
            double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
            unsigned errors=0;
            for(unsigned i=0;i<w*h;i++)errors+=((data[i]^data[w*h+i])&0x3fffffffu)!=0;
            std::fprintf(stderr,"hdr10-static %u %.3f ms, in=%08x out=%08x, mismatches %u/%u\n",n,ms,data[0],data[w*h],errors,w*h);
            if(n>=2&&errors>w*h/100)return 12;
        }
        const unsigned dx=32, bar_w=128;
        const uint32_t mv_bar=0x0000cc00u;
        const uint32_t c_bar=pack10(900,900,900), c_bg=pack10(120,180,240);
        for(unsigned n=0;n<6;n++){
            const unsigned bx=320+n*dx;
            for(unsigned y=0;y<h;y++)for(unsigned x=0;x<w;x++)
                data[y*w+x]=(x>=bx&&x<bx+bar_w)?c_bar:c_bg;
            for(unsigned y=0;y<h/2;y++)for(unsigned x=0;x<w/2;x++){
                bool in_bar=(x*2>=bx&&x*2<bx+bar_w);
                data[w*h*2+y*(w/2)+x]=in_bar?0x3f4ccccdu:0x3e4ccccdu;
                data[w*h*3+y*(w/2)+x]=in_bar?mv_bar:0u;
            }
            auto start=std::chrono::steady_clock::now();
            if(!engine.Run({va,w,h,false},{va+plane,w,h,false},f,va,n==0,false))return 13;
            double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
            double sum_x=0; unsigned count=0;
            const unsigned row=h/2;
            for(unsigned x=0;x<w;x++){
                uint32_t r10=data[w*h+row*w+x]&0x3ffu;
                if(r10>700){sum_x+=x;count++;}
            }
            double cx=count?sum_x/count:-1.0;
            double expected_mid=(bx-dx/2.0)+(bar_w-1)/2.0;
            std::fprintf(stderr,"hdr10-motion %u %.3f ms, bar_curr=[%u..%u) gen_cx=%.1f expected_mid=%.1f (count=%u)\n",
                         n,ms,bx,bx+bar_w,cx,expected_mid,count);
            if(n>=3&&(count<bar_w/2||cx<expected_mid-8.0||cx>expected_mid+8.0))return 14;
        }
    }
    munmap(data,plane*4);gem->FreeKfdBuffer(handle,fd,id);
    return 0;
}

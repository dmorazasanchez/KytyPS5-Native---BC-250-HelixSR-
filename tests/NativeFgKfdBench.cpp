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
#include <cstring>
#include <sys/mman.h>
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
        for(unsigned n=0;n<12;n++){
            for(unsigned y=0;y<h;y++)for(unsigned x=0;x<w;x++)
                data[y*w+x]=0xff204080u+((x/32+y/32)%2)*0x202020u;
            auto start=std::chrono::steady_clock::now();
            if(!engine.Run({va,w,h,false},{va+plane,w,h,false},f,va,n==0,false))return 6;
            double ms=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
            unsigned errors=0;
            for(unsigned i=0;i<w*h;i++)errors+=((data[i]^data[w*h+i])&0xffffff)!=0;
            std::fprintf(stderr,"frame %u %.3f ms, %08x, mismatches %u/%u\n",n,ms,data[w*h],errors,w*h);
            if(n>=3&&errors>w*h/100)return 7;
        }
    }
    munmap(data,plane*4);gem->FreeKfdBuffer(handle,fd,id);
    return 0;
}

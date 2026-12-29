#include "graphics/picture/framegen/kfd/engine.h"
#include <cstdio>
using namespace Picture::FrameGen;
int main(){
    for(bool hdr:{false,true}){
        for(unsigned flags:{0,1,3}){
            Kfd::Engine engine;
            if(!engine.Start(2560,1440,1282,720,flags,{0.5f,0.10f,0.30f},hdr,hdr))return 5;
            GuideFrame f{};
            f.depth={0,960,540,1344};f.motion={4194304,960,540,1344};
            f.frame_ms=33.33f;f.fov_y=1;f.near_plane=1000;f.far_plane=0.1f;
            f.mv_scale[0]=f.mv_scale[1]=1;
            f.hudless={8388608,3840,2160,3840};
            for(unsigned n=0;n<4;n++){
                f.hudless_ok=n>=2;
                if(!engine.Run({0x1000000000,3840,2160,true},{0x2000000000,3840,2160,true},f,0x600020000000,n%2==0,false))return 6;
            }
            // Dynamic phase (Advance + multiple Interpolate calls)
            f.hudless_ok=true;
            if(!engine.Advance({},{0x1000000000,3840,2160,true},f,0x600020000000,false,false))return 7;
            if(!engine.Advance({0x1000000000,3840,2160,true},{0x1004000000,3840,2160,true},f,0x600020000000,true,false))return 8;
            if(!engine.Interpolate(0.33f,false,false))return 9;
            if(!engine.Interpolate(0.67f,false,false))return 10;
        }
    }
    return 0;
}

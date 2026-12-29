#pragma once
#include "graphics/picture/framegen/guideFrame.h"
#include <array>
#include <memory>

namespace Picture::FrameGen::Kfd {
struct Surface {
    uint64_t va;
    uint32_t width,height;
    bool tiled;
};
class Engine {
public:
    Engine();
    ~Engine();
    bool Start(uint32_t w,uint32_t h,uint32_t gw,uint32_t gh,uint32_t flags,std::array<float,3> local);
    bool Run(Surface input,Surface output,const GuideFrame& guides,uint64_t base,bool reset,bool linear);
private:
    struct State;
    std::unique_ptr<State> state;
};
}

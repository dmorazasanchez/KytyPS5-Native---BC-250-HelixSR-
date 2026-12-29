#include "graphics/picture/framegen/kfd/engine.h"
#include "graphics/native_gpu/nativeKfd.h"
#include "graphics/native_gpu/nativeShadow.h"
#include "graphics/picture/gpu/image.h"
#include "kernel/memory.h"
#include <FidelityFX/host/ffx_frameinterpolation.h>
#include <FidelityFX/host/ffx_opticalflow.h>
#include <algorithm>
#include <bit>
#include <cerrno>
#include <cstring>
#include <cwchar>
#include <drm/amdgpu_drm.h>
#include <drm/drm.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/kfd_ioctl.h>
#include <map>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>

namespace Picture::FrameGen::Kfd {
namespace {
using namespace Libs::Graphics::NativeGpu;
enum class Kind { cbv,srv_texture,uav_texture,srv_buffer,uav_buffer,sampler };
struct Binding {Kind kind;const wchar_t* name;uint32_t offset,count;};
struct Program {
    const char* name;
    std::span<const uint32_t> binary;
    std::span<const Binding> bindings;
    uint32_t bytes,r1,r2,x,y,z;
};
#include "graphics/native_gpu/fgPrograms.inc"

constexpr uint32_t Align(uint32_t x,uint32_t a=256){return (x+a-1)&~(a-1);}
struct Plane {
    uint64_t va=0;
    uint32_t w=0,h=0,format=0,bytes=0;
    bool tiled=false;
    bool has_descriptor=false;
    std::array<uint32_t,8> descriptor{};
    bool bgra=false;
    void Texture(uint32_t* dst) const {
        if(has_descriptor){std::memcpy(dst,descriptor.data(),32);return;}
        auto t=Gpu::LinearTexture(va,w,h,format);
        if(bgra){
            constexpr uint32_t kSelectZyxw=6u|(5u<<3u)|(4u<<6u)|(7u<<9u);
            t.fields[3]=(t.fields[3]&~0xfffu)|kSelectZyxw;
        }
        if(tiled)t.fields[3]|=27u<<20;
        std::memcpy(dst,t.fields,32);
    }
};
struct Image {
    FfxResourceDescription desc{};
    std::array<Plane,13> levels{};
};
void Buffer(uint32_t* p,uint64_t va,uint32_t bytes){
    p[0]=uint32_t(va);p[1]=uint32_t(va>>32);p[2]=bytes;
    p[3]=Gpu::kSelectXyzw|(22u<<12)|(1u<<24)|(3u<<28);
}
void Sampler(uint32_t* p){p[0]=2|(2<<3)|(2<<6);p[1]=0;p[2]=(1<<20)|(1<<22);p[3]=0;}
constexpr uint32_t Packet(uint32_t op,uint32_t n){return 0xc0000002u|((n-1)<<16)|(op<<8);}
struct Allocation {
    GemBacking* gem=nullptr;
    uint32_t handle=0;
    int fd=-1;
    uint64_t va=0,id=0;
    uint8_t* cpu=nullptr;
    uint32_t bytes=0;
    bool Make(GemBacking* g,uint32_t size,bool uncached=false){
        gem=g; bytes=Align(size,65536);
        if(!g->CreateKfdBuffer(bytes,uncached,&handle,&fd,&va,&id))return false;
        auto* p=mmap(nullptr,bytes,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
        if(p==MAP_FAILED)return false;
        cpu=static_cast<uint8_t*>(p);return true;
    }
    ~Allocation(){
        if(cpu)munmap(cpu,bytes);
        if(fd>=0)gem->FreeKfdBuffer(handle,fd,id);
    }
};
constexpr FfxErrorCode Bad=static_cast<FfxErrorCode>(FFX_ERROR_BACKEND_API_ERROR);
constexpr uint32_t DataStart=256*1024;
constexpr uint32_t CounterOffset=DataStart-256;
constexpr uint32_t TableBytes=2048;
constexpr uint32_t ArenaSize=1024*1024;
struct Backend {
    Allocation arena,storage,input_buf,output_buf;
    std::unique_ptr<KfdQueue> queue;
    std::map<const Program*,uint64_t> programs;
    std::array<Image,128> images{};
    uint32_t used=0,in_bytes=0,out_bytes=0,code=0,cursor=0,ctx=0;
    int next=1,in_idx=0,out_idx=0;
    bool failed=false;
    std::vector<uint32_t> ib;
    FfxInterface Interface();
    static Backend& Get(FfxInterface* b){return *static_cast<Backend*>(b->scratchBuffer);}
    FfxResource Resource(int i){
        FfxResource r{};
        if(i){r.resource=&images[i];r.description=images[i].desc;r.state=FFX_RESOURCE_STATE_UNORDERED_ACCESS;}
        return r;
    }
    int Add(FfxResourceDescription d){
        if(next>=int(images.size())||!d.width||!d.height||d.width>8192||d.height>8192)return 0;
        uint32_t fmt=0,bpp=4;
        switch(d.format){
        case FFX_SURFACE_FORMAT_UNKNOWN: if(d.type!=FFX_RESOURCE_TYPE_BUFFER)return 0; bpp=1;break;
        case FFX_SURFACE_FORMAT_R8_UNORM:fmt=1;bpp=1;break;
        case FFX_SURFACE_FORMAT_R8_UINT:fmt=5;bpp=1;break;
        case FFX_SURFACE_FORMAT_R8G8_UNORM:fmt=14;bpp=2;break;
        case FFX_SURFACE_FORMAT_R32_UINT:fmt=20;break;
        case FFX_SURFACE_FORMAT_R32_FLOAT:fmt=22;break;
        case FFX_SURFACE_FORMAT_R16G16_SINT:fmt=28;break;
        case FFX_SURFACE_FORMAT_R16G16_FLOAT:fmt=29;break;
        case FFX_SURFACE_FORMAT_R10G10B10A2_UNORM:fmt=50;break;
        case FFX_SURFACE_FORMAT_R8G8B8A8_UNORM:fmt=56;break;
        case FFX_SURFACE_FORMAT_R16G16B16A16_FLOAT:fmt=71;bpp=8;break;
        default:std::fprintf(stderr,"[KFD FG] unsupported format %u\n",unsigned(d.format));return 0;
        }
        auto& im=images[next];
        if(!d.mipCount)d.mipCount=std::bit_width(std::max(d.width,d.height));
        if(d.mipCount>13)return 0;
        im.desc=d;
        for(uint32_t i=0;i<d.mipCount;i++){
            uint32_t w=std::max(1u,d.width>>i),h=std::max(1u,d.height>>i);
            const uint32_t bytes=d.type==FFX_RESOURCE_TYPE_BUFFER?Align(w):Align(w*bpp)*h;
            if(used+bytes>512u*1024*1024)return 0;
            im.levels[i]={used,w,h,fmt,bytes};
            used+=bytes;
        }
        return next++;
    }
    int AddExternalImage(uint32_t w,uint32_t h,FfxSurfaceFormat ffx_fmt,uint32_t hw_fmt,int* slot_idx,uint32_t* slot_bytes){
        if(next>=int(images.size())||!w||!h||w>8192||h>8192)return 0;
        auto& im=images[next];
        im.desc={FFX_RESOURCE_TYPE_TEXTURE2D,ffx_fmt,w,h,1,1};
        const uint32_t bytes=Align(w*4)*h;
        im.levels[0]={0,w,h,hw_fmt,bytes};
        *slot_bytes=bytes;
        *slot_idx=next;
        return next++;
    }
    bool Start(){
#ifdef KYTY_FG_RECORD_TEST
        arena.bytes=ArenaSize;arena.va=0x600000400000ull;storage.va=0x600000600000ull;
        input_buf.bytes=Align(in_bytes,65536);input_buf.va=0x600030000000ull;
        output_buf.bytes=Align(out_bytes,65536);output_buf.va=0x600040000000ull;
        arena.cpu=static_cast<uint8_t*>(mmap(nullptr,ArenaSize,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
        for(int idx=1;idx<next;idx++)for(auto& p:images[idx].levels)if(p.bytes){
            if(idx==in_idx)p.va=input_buf.va;
            else if(idx==out_idx)p.va=output_buf.va;
            else p.va=images[idx].desc.type==FFX_RESOURCE_TYPE_BUFFER?arena.va+CounterOffset:storage.va+p.va;
        }
        return arena.cpu!=MAP_FAILED;
#else
        auto* gem=Libs::LibKernel::Memory::GetGemBacking();
        if(!gem||gem->KfdFd()<0||!arena.Make(gem,ArenaSize,true)||!storage.Make(gem,used,false)||
           (in_bytes&&!input_buf.Make(gem,in_bytes,false))||
           (out_bytes&&!output_buf.Make(gem,out_bytes,false)))return false;
        if((arena.va>>32)!=((arena.va+ArenaSize-1)>>32)||arena.va>>47)return false;
        std::memset(storage.cpu,0,storage.bytes);
        if(input_buf.cpu)std::memset(input_buf.cpu,0,input_buf.bytes);
        if(output_buf.cpu)std::memset(output_buf.cpu,0,output_buf.bytes);
        for(int idx=1;idx<next;idx++)for(auto& p:images[idx].levels)if(p.bytes){
            if(idx==in_idx)p.va=input_buf.va;
            else if(idx==out_idx)p.va=output_buf.va;
            else p.va=images[idx].desc.type==FFX_RESOURCE_TYPE_BUFFER?arena.va+CounterOffset:storage.va+p.va;
        }
        std::memset(arena.cpu,0,arena.bytes);
        queue.reset(KfdQueue::Create(gem->KfdFd(),gem->KfdGpuId(),gem->DrmFd(),0x6e0300000000ull,0,KfdQueue::kRingBytes,ShadowFlushKfdMappings));
        return bool(queue);
#endif
    }
    uint32_t* Reserve(uint32_t bytes){
        auto at=cursor;
        if(bytes> ArenaSize-cursor){failed=true;return nullptr;}
        cursor+=Align(bytes,64);
        return reinterpret_cast<uint32_t*>(arena.cpu+at);
    }
    uint64_t Address(const void* p)const{return arena.va+(static_cast<const uint8_t*>(p)-arena.cpu);}
    void Barrier(){
        ib.insert(ib.end(),{Packet(0x46,1),0x407,Packet(0x58,7),0,0xffffffff,0xffffff,0,0,10,0xc3b1});
    }
    bool Dispatch(const Program& p,uint32_t* table,uint32_t x,uint32_t y,uint32_t z){
        if(!x||!y||!z||x>65535||y>65535||z>65535)return false;
        unsigned slot=0;
        for(auto& binding:p.bindings){
            if(binding.kind==Kind::cbv){
                auto* v=table+binding.offset/4;
                auto base=(uint64_t(v[1])<<32)|v[0];
                if(v[2]>256||slot>=2)return false;
                if(base<arena.va+DataStart||base+v[2]>arena.va+cursor){std::fprintf(stderr,"error %s cb %llx +%u\n",p.name,(long long)base,v[2]);return false;}
                std::memcpy(table+384+64*slot++,arena.cpu+(base-arena.va),v[2]);
            }
        }
        auto& addr=programs[&p];
        if(!addr){
            if(code+p.binary.size_bytes()+256>CounterOffset)return false;
            auto* dst=reinterpret_cast<uint32_t*>(arena.cpu+code);
            std::memcpy(dst,p.binary.data(),p.binary.size_bytes());

            addr=(arena.va+code)>>8;
            code+=Align(uint32_t(p.binary.size_bytes())+128);
        }
        auto set=[&](uint32_t reg,std::initializer_list<uint32_t> data){
            ib.insert(ib.end(),{Packet(0x76,uint32_t(data.size())+1),reg});ib.insert(ib.end(),data);
        };
        set(0x20c,{uint32_t(addr),uint32_t(addr>>32)});
        set(0x212,{p.r1,p.r2});set(0x228,{0});
        set(0x204,{0,0,0,p.x,p.y,p.z});
        set(0x240,{uint32_t(Address(table)),uint32_t(Address(table)>>32),uint32_t(arena.va+CounterOffset),0});
        ib.insert(ib.end(),{Packet(0x15,4),x,y,z,0x45});
        Barrier();
#ifdef KYTY_FG_KFD_BENCH
        if(std::getenv("KYTY_FG_STEP")){
            std::fprintf(stderr,"[step] %s table=%llx code=%llx %u %u %u\n",p.name,(long long)Address(table),(long long)(addr<<8),x,y,z);
            if(!Submit())return false;
            ib.clear();
        }
#endif
        return true;
    }
    bool Scale(const Plane& src,const Plane& dst){
        auto* t=Reserve(TableBytes);if(!t||!src.va||!dst.va)return false;
        Sampler(t);src.Texture(t+8);dst.Texture(t+24);
        return Dispatch(scale,t,(dst.w+7)/8,(dst.h+7)/8,1);
    }
    bool Clear(const Plane& dst,float value){
        auto* t=Reserve(TableBytes);if(!t||!dst.bytes)return false;
        Buffer(t,dst.va,dst.bytes);Buffer(t+4,Address(t+8),16);t[8]=dst.bytes/4;t[9]=std::bit_cast<uint32_t>(value);
        return Dispatch(clear,t,(t[8]+63)/64,1,1);
    }
    bool Record(const FfxGpuJobDescription& j){
        switch(j.jobType){
        case FFX_GPU_JOB_CLEAR_FLOAT:return Clear(images[j.clearJobDescriptor.target.internalIndex].levels[0],j.clearJobDescriptor.color[0]);
        case FFX_GPU_JOB_COPY:return Scale(images[j.copyJobDescriptor.src.internalIndex].levels[0],images[j.copyJobDescriptor.dst.internalIndex].levels[0]);
        case FFX_GPU_JOB_BARRIER: return true;
        case FFX_GPU_JOB_COMPUTE:break;
        default:return false;
        }
        auto& job=j.computeJobDescriptor;
        auto* p=static_cast<const Program*>(job.pipeline.pipeline);
        if(!p)return false;
        auto* t=Reserve(TableBytes);if(!t)return false;
        std::memset(t,0,TableBytes);
        uint32_t c=0,s=0,u=0,sb=0,ub=0;
        for(auto& b:p->bindings){
            auto* ptr=t+b.offset/4;
            int index=0;uint32_t mip=0;
            switch(b.kind){
            case Kind::sampler:Sampler(ptr);continue;
            case Kind::cbv:{
                auto& cb=job.cbs[c++];if(!cb.data||!cb.num32BitEntries)return false;
                Buffer(ptr,Address(cb.data),cb.num32BitEntries*4);continue;
            }
            case Kind::srv_texture:index=job.srvTextures[s++].resource.internalIndex;break;
            case Kind::uav_texture:index=job.uavTextures[u].resource.internalIndex;mip=job.uavTextures[u++].mip;break;
            case Kind::srv_buffer:index=job.srvBuffers[sb++].resource.internalIndex;break;
            case Kind::uav_buffer:index=job.uavBuffers[ub++].resource.internalIndex;break;
            }
            if(index<=0||index>=next){std::fprintf(stderr,"[KFD FG] %s missing %ls\n",p->name,b.name);return false;}
            auto& im=images[index];
            if(im.desc.type==FFX_RESOURCE_TYPE_BUFFER){Buffer(ptr,im.levels[0].va,im.desc.width);continue;}
            for(uint32_t l=0;l<b.count;l++){
                if(mip+l<im.desc.mipCount)im.levels[mip+l].Texture(ptr+l*16);
            }
        }
        return Dispatch(*p,t,job.dimensions[0],job.dimensions[1],job.dimensions[2]);
    }
    bool Submit(){
        if(failed)return false;
        if(ib.empty())return true;
        while(ib.size()%8)ib.push_back(0xffff1000);
        auto* data=Reserve(uint32_t(ib.size()*4));if(!data)return false;
        std::memcpy(data,ib.data(),ib.size()*4);
#ifdef KYTY_FG_RECORD_TEST
        std::fprintf(stderr,"[record] %zu programs, %zu words, arena %u bytes\n",programs.size(),ib.size(),cursor);
        return true;
#else
        uint64_t seq=0;
        if(!queue->Submit(Address(data),uint32_t(ib.size()),0.5,&seq))return false;
        if(queue->Wait(seq,1.0))return true;
        char status[256]{};
        queue->Describe(status,sizeof(status));
        std::fprintf(stderr,"[KFD FG] timed out: %s\n",status);
        queue->Stop();
        failed=true;
        return false;
#endif
    }
};
FfxInterface Backend::Interface(){
    FfxInterface b{};
    b.device=this;b.scratchBuffer=this;b.scratchBufferSize=sizeof(*this);
    b.fpGetSDKVersion=[](FfxInterface*)->FfxVersionNumber{return FFX_SDK_MAKE_VERSION(1,1,4);};
    b.fpCreateBackendContext=[](FfxInterface* i,FfxEffect,FfxEffectBindlessConfig*,uint32_t* id)->FfxErrorCode{*id=++Get(i).ctx;return FFX_OK;};
    b.fpGetDeviceCapabilities=[](FfxInterface*,FfxDeviceCapabilities* caps)->FfxErrorCode{
        *caps={};caps->waveLaneCountMin=caps->waveLaneCountMax=64;caps->maximumSupportedShaderModel=FFX_SHADER_MODEL_6_6;return FFX_OK;};
    b.fpDestroyBackendContext=[](FfxInterface*,uint32_t)->FfxErrorCode{return FFX_OK;};
    b.fpCreateResource=[](FfxInterface* i,const FfxCreateResourceDescription* d,uint32_t,FfxResourceInternal* out)->FfxErrorCode{
        // All initialized textures used by these two effects are zero-filled.
        auto& init=d->initData;
        if(init.type==FFX_RESOURCE_INIT_DATA_TYPE_BUFFER){
            auto* p=static_cast<uint8_t*>(init.buffer);
            if(std::any_of(p,p+init.size,[](uint8_t v){return v!=0;}))return Bad;
        }else if(init.type==FFX_RESOURCE_INIT_DATA_TYPE_VALUE && init.value)return Bad;
        out->internalIndex=Get(i).Add(d->resourceDescription);
        return out->internalIndex?0:Bad;};
    b.fpDestroyResource=[](FfxInterface*,FfxResourceInternal,uint32_t)->FfxErrorCode{return FFX_OK;};
    b.fpGetResource=[](FfxInterface* i,FfxResourceInternal r){return Get(i).Resource(r.internalIndex);};
    b.fpGetResourceDescription=[](FfxInterface* i,FfxResourceInternal r){return Get(i).images[r.internalIndex].desc;};
    b.fpRegisterResource=[](FfxInterface* i,const FfxResource* r,uint32_t,FfxResourceInternal* out)->FfxErrorCode{
        out->internalIndex=0;
        if(!r||!r->resource)return FFX_OK;
        auto& be=Get(i);
        for(int n=1;n<be.next;n++)if(&be.images[n]==r->resource){out->internalIndex=n;return FFX_OK;}
        be.failed=true;return Bad;};
    b.fpUnregisterResources=[](FfxInterface*,FfxCommandList,uint32_t)->FfxErrorCode{return FFX_OK;};
    b.fpStageConstantBufferDataFunc=[](FfxInterface* i,void* data,uint32_t size,FfxConstantBuffer* cb)->FfxErrorCode{
        cb->data=Get(i).Reserve(size);if(!cb->data)return Bad;
        std::memcpy(cb->data,data,size);cb->num32BitEntries=size/4;return FFX_OK;};
    b.fpCreatePipeline=[](FfxInterface*,FfxEffect effect,FfxPass pass,uint32_t opts,const FfxPipelineDescription*,uint32_t,FfxPipelineState* out)->FfxErrorCode{
        const Program* p=nullptr;
        if(effect==FFX_EFFECT_OPTICALFLOW&&pass<std::size(of))p=of[pass];
        if(effect==FFX_EFFECT_FRAMEINTERPOLATION&&pass<std::size(fi1)&&(opts&3)==1)p=(opts&4?fi5:fi1)[pass];
        if(!p)return Bad;
        *out={};out->pipeline=const_cast<Program*>(p);
        for(auto& d:p->bindings){
            FfxResourceBinding* binding=nullptr;
            switch(d.kind){
            case Kind::sampler:continue;
            case Kind::cbv:binding=&out->constantBufferBindings[out->constCount++];break;
            case Kind::srv_texture:binding=&out->srvTextureBindings[out->srvTextureCount++];break;
            case Kind::uav_texture:binding=&out->uavTextureBindings[out->uavTextureCount++];break;
            case Kind::srv_buffer:binding=&out->srvBufferBindings[out->srvBufferCount++];break;
            case Kind::uav_buffer:binding=&out->uavBufferBindings[out->uavBufferCount++];break;
            }
            std::wcsncpy(binding->name,d.name,FFX_RESOURCE_NAME_SIZE-1);
        }
        return FFX_OK;};
    b.fpDestroyPipeline=[](FfxInterface*,FfxPipelineState*,uint32_t)->FfxErrorCode{return FFX_OK;};
    b.fpScheduleGpuJob=[](FfxInterface* i,const FfxGpuJobDescription* job)->FfxErrorCode{
        auto& be=Get(i);if(!be.failed&&!be.Record(*job))be.failed=true;return be.failed?Bad:0;};
    b.fpExecuteGpuJobs=[](FfxInterface* i,FfxCommandList,uint32_t)->FfxErrorCode{return Get(i).failed?Bad:0;};
    return b;
}
} // namespace
#define KYTY_FFX(call) do {auto rc=(call);if(rc!=FFX_OK){std::fprintf(stderr,"[KFD FG] %s failed (%x)\n",#call,unsigned(rc));return false;}}while(false)
struct Engine::State {
    Backend be;
    FfxInterface backend=be.Interface();
    FfxOpticalflowContext optical_flow{};
    FfxFrameInterpolationContext interpolation{};
    FfxResourceInternal flow_vectors{},scene_change{},dilated_depth{},dilated_motion{},previous_depth{};
    uint32_t shared=0;
    bool has_shared=false,has_flow=false,has_interpolation=false;
    int real=0,scene=0,small=0,result=0,depthId=0,motionId=0;
    std::array<float,3> local{};
    uint64_t id=0;
    uint32_t w=0,h=0,gw=0,gh=0;
    bool ten_bit=false,pq=false;
    FfxSurfaceFormat color_fmt=FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
    uint32_t hw_fmt=56;
    bool prev_had_hudless=false;
    GuideFrame last_guides{};
    static FfxBackbufferTransferFunction Transfer(bool is_pq,bool linear){
        if(is_pq)return FFX_BACKBUFFER_TRANSFER_FUNCTION_PQ;
        return linear?FFX_BACKBUFFER_TRANSFER_FUNCTION_SCRGB:FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    }
    static float PeakLuminance(bool is_pq,bool linear){
        if(is_pq)return 1000.0f;
        return linear?80.0f:1.0f;
    }
    ~State(){
        if(has_interpolation)ffxFrameInterpolationContextDestroy(&interpolation);
        if(has_flow)ffxOpticalflowContextDestroy(&optical_flow);
        if(has_shared)backend.fpDestroyBackendContext(&backend,shared);
    }
    bool Start(uint32_t flags){
        color_fmt=ten_bit?FFX_SURFACE_FORMAT_R10G10B10A2_UNORM:FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;
        hw_fmt=ten_bit?50u:56u;
        FfxOpticalflowContextDescription flow{};
        flow.backendInterface=backend;flow.resolution={w/2,h/2};
        KYTY_FFX(ffxOpticalflowContextCreate(&optical_flow,&flow));has_flow=true;
        FfxFrameInterpolationContextDescription d{};
        d.flags=((flags&1)?FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INVERTED:0u)|
                ((flags&2)?FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INFINITE:0u)|
                (pq?FFX_FRAMEINTERPOLATION_ENABLE_HDR_COLOR_INPUT:0u);
        d.maxRenderSize={gw,gh};d.displaySize={w,h};
        d.previousInterpolationSourceFormat=d.backBufferFormat=color_fmt;
        d.backendInterface=backend;
        KYTY_FFX(ffxFrameInterpolationContextCreate(&interpolation,&d));has_interpolation=true;
	auto& b = backend;
	KYTY_FFX(b.fpCreateBackendContext(&b, FFX_EFFECT_SHAREDRESOURCES, nullptr, &shared));
	has_shared = true;
	FfxOpticalflowSharedResourceDescriptions flow_resources {};
	KYTY_FFX(ffxOpticalflowGetSharedResourceDescriptions(&optical_flow, &flow_resources));
	KYTY_FFX(b.fpCreateResource(&b, &flow_resources.opticalFlowVector, shared, &flow_vectors));
	KYTY_FFX(b.fpCreateResource(&b, &flow_resources.opticalFlowSCD, shared, &scene_change));
	FfxFrameInterpolationSharedResourceDescriptions resources {};
	KYTY_FFX(ffxFrameInterpolationGetSharedResourceDescriptions(&interpolation, &resources));
	KYTY_FFX(b.fpCreateResource(&b, &resources.dilatedDepth, shared, &dilated_depth));
	KYTY_FFX(b.fpCreateResource(&b, &resources.dilatedMotionVectors, shared, &dilated_motion));
	KYTY_FFX(b.fpCreateResource(&b, &resources.reconstructedPrevNearestDepth, shared, &previous_depth));
        auto color=[&](uint32_t x,uint32_t y){return be.Add({FFX_RESOURCE_TYPE_TEXTURE2D,color_fmt,x,y,1,1});};
        real=be.AddExternalImage(w,h,color_fmt,hw_fmt,&be.in_idx,&be.in_bytes);scene=color(w,h);small=color(w/2,h/2);
        result=be.AddExternalImage(w,h,color_fmt,hw_fmt,&be.out_idx,&be.out_bytes);
        depthId=be.next++;motionId=be.next++;
        if(!real||!scene||!small||!result||!be.Start())return false;
        std::fprintf(stderr,"[KFD FG] native FSR 3.1.4 ready %ux%u (%s%s), flow %ux%u, %.1f MiB\n",
                     w,h,ten_bit?"10-bit":"8-bit",pq?" PQ":"",w/2,h/2,double(be.used+be.in_bytes+be.out_bytes)/1048576);
        return true;
    }
    bool RecordPrepareAndFlow(const GuideFrame& f,bool reset,bool linear){
        auto& b=backend;
        auto command=static_cast<FfxCommandList>(&be);
	FfxFrameInterpolationPrepareDescription prepare {};
	prepare.commandList             = command;
	prepare.renderSize              = {f.depth.width, f.depth.height};
	prepare.jitterOffset            = {f.jitter[0], f.jitter[1]};
	prepare.motionVectorScale       = {f.mv_scale[0], f.mv_scale[1]}; // the game's own, as its upscaler takes them
	prepare.frameTimeDelta          = f.frame_ms;
	prepare.cameraNear              = f.near_plane;
	prepare.cameraFar               = f.far_plane;
	prepare.viewSpaceToMetersFactor = 1.0f;
	prepare.cameraFovAngleVertical  = f.fov_y;
	prepare.depth                   = be.Resource(depthId);
	prepare.motionVectors           = be.Resource(motionId);
	prepare.frameID                 = id;
	prepare.dilatedDepth            = b.fpGetResource(&b, dilated_depth);
	prepare.dilatedMotionVectors    = b.fpGetResource(&b, dilated_motion);
	prepare.reconstructedPrevDepth  = b.fpGetResource(&b, previous_depth);
	KYTY_FFX(ffxFrameInterpolationPrepare(&interpolation, &prepare));
        const auto transfer=Transfer(pq,linear);
        const float peak=PeakLuminance(pq,linear);
	FfxOpticalflowDispatchDescription flow {};
	flow.commandList                = command;
	flow.color                      = be.Resource(small);
	flow.opticalFlowVector          = b.fpGetResource(&b, flow_vectors);
	flow.opticalFlowSCD             = b.fpGetResource(&b, scene_change);
	flow.reset                      = reset;
	flow.backbufferTransferFunction = transfer;
	flow.minMaxLuminance            = {0.0f, peak};
	KYTY_FFX(ffxOpticalflowContextDispatch(&optical_flow, &flow));
        return true;
    }
    bool RecordInterpolate(const GuideFrame& f,bool reset,bool linear,float phase,uint32_t kyty_flags){
        auto& b=backend;
        auto command=static_cast<FfxCommandList>(&be);
        const auto transfer=Transfer(pq,linear);
        const float peak=PeakLuminance(pq,linear);
	const auto                               fv = b.fpGetResource(&b, flow_vectors);
	FfxFrameInterpolationDispatchDescription d {};
	d.commandList                     = command;
	d.displaySize                     = {w, h};
	d.renderSize                      = {f.depth.width, f.depth.height};
	d.currentBackBuffer               = be.Resource(real);
	d.currentBackBuffer_HUDLess       = f.hudless_ok?be.Resource(scene):FfxResource{}; // FSR interpolates this, and takes the HUD from the real frame where they differ
	d.output                          = be.Resource(result);
	d.interpolationRect               = {0, 0, static_cast<int32_t>(w), static_cast<int32_t>(h)};
	d.opticalFlowVector               = fv;
	d.opticalFlowSceneChangeDetection = b.fpGetResource(&b, scene_change);
	d.opticalFlowBufferSize           = {fv.description.width, fv.description.height};
	d.opticalFlowScale                = {1.0f / static_cast<float>((w/2)), 1.0f / static_cast<float>((h/2))};
	d.opticalFlowBlockSize            = 8;
	d.cameraNear                      = f.near_plane;
	d.cameraFar                       = f.far_plane;
	d.cameraFovAngleVertical          = f.fov_y;
	d.viewSpaceToMetersFactor         = 1.0f;
	d.frameTimeDelta                  = f.frame_ms;
	d.reset                           = reset;
	d.backBufferTransferFunction      = transfer;
	d.minMaxLuminance[0]              = 0.0f;
	d.minMaxLuminance[1]              = peak;
	d.frameID                         = id;
	d.dilatedDepth                    = b.fpGetResource(&b, dilated_depth);
	d.dilatedMotionVectors            = b.fpGetResource(&b, dilated_motion);
	d.reconstructedPrevDepth          = b.fpGetResource(&b, previous_depth);
	d.kytyPhase                       = phase;
	d.kytyFlags                       = kyty_flags;
	for (size_t i = 0; i < local.size(); i++) d.kytyLocal[i] = local[i];
	KYTY_FFX(ffxFrameInterpolationDispatch(&interpolation, &d));
	return true;
    }
    bool Record(const GuideFrame& f,bool reset,bool linear){
        return RecordPrepareAndFlow(f,reset,linear)&&RecordInterpolate(f,reset,linear,0.0f,0u);
    }
};
Engine::Engine():state(std::make_unique<State>()){}
Engine::~Engine()=default;
bool Engine::Available(){
#ifdef KYTY_FG_RECORD_TEST
    return false;
#else
    auto* gem=Libs::LibKernel::Memory::GetGemBacking();
    return gem!=nullptr&&gem->KfdFd()>=0;
#endif
}
bool Engine::Start(uint32_t w,uint32_t h,uint32_t gw,uint32_t gh,uint32_t flags,std::array<float,3> local,bool ten_bit,bool pq){
    auto& s=*state;
    s.w=w;s.h=h;s.gw=gw;s.gh=gh;s.local=local;s.ten_bit=ten_bit;s.pq=pq;
    return w>=256&&h>=256&&w<=3840&&h<=2160&&gw&&gh&&gw<=3840&&gh<=2160&&s.Start(flags);
}
bool Engine::Run(Surface input,Surface output,const GuideFrame& f,uint64_t base,bool reset,bool linear){
    auto& s=*state;
    auto& b=s.be;
    if(!b.arena.cpu||!base||(!input.va&&!b.in_idx)||!f.depth.width||!f.depth.height||f.depth.width>s.gw||f.depth.height>s.gh)return false;
    b.cursor=DataStart;b.ib.clear();b.Barrier();
    auto guide=[&](int i,GuidePlane p,FfxSurfaceFormat fmt,uint32_t hw){
        auto& im=b.images[i];
        im.desc={FFX_RESOURCE_TYPE_TEXTURE2D,fmt,p.width,p.height,1,1};
        im.levels[0]={base+p.offset,p.pitch,p.height,hw};
    };
    guide(s.depthId,f.depth,FFX_SURFACE_FORMAT_R32_FLOAT,22);
    guide(s.motionId,f.motion,FFX_SURFACE_FORMAT_R16G16_FLOAT,29);
    auto plane=[&](const Surface& a){
        return Plane{a.va,a.width,a.height,s.hw_fmt,0,a.tiled,a.has_descriptor,a.descriptor,a.bgra};
    };
    auto target=[&](int i){return b.images[i].levels[0];};
    const bool use_hudless=f.hudless_ok&&f.hudless.width>0&&f.hudless.height>0&&f.hudless.pitch==f.hudless.width&&(f.hudless.width%64u)==0;
    GuideFrame gf=f;
    gf.hudless_ok=use_hudless;
    if(input.va&&!b.Scale(plane(input),target(s.real)))return false;
    if(use_hudless&&!b.Scale({base+f.hudless.offset,f.hudless.width,f.hudless.height,s.hw_fmt},target(s.scene)))return false;
    if(!b.Scale(target(use_hudless?s.scene:s.real),target(s.small)))return false;
    s.id++;
    const bool do_reset=reset||s.id==1;
    if(!s.Record(gf,do_reset,linear))return false;
    if(output.va&&!b.Scale(target(s.result),plane(output)))return false;
    return b.Submit();
}

bool Engine::Advance(Surface prev,Surface curr,const GuideFrame& f,uint64_t base,bool follows,bool linear){
    auto& s=*state;
    auto& b=s.be;
    if(!b.arena.cpu||!base||!curr.va||!f.depth.width||!f.depth.height||f.depth.width>s.gw||f.depth.height>s.gh)return false;
    b.cursor=DataStart;b.ib.clear();b.Barrier();
    auto guide=[&](int i,GuidePlane p,FfxSurfaceFormat fmt,uint32_t hw){
        auto& im=b.images[i];
        im.desc={FFX_RESOURCE_TYPE_TEXTURE2D,fmt,p.width,p.height,1,1};
        im.levels[0]={base+p.offset,p.pitch,p.height,hw};
    };
    guide(s.depthId,f.depth,FFX_SURFACE_FORMAT_R32_FLOAT,22);
    guide(s.motionId,f.motion,FFX_SURFACE_FORMAT_R16G16_FLOAT,29);
    auto plane=[&](const Surface& a){
        return Plane{a.va,a.width,a.height,s.hw_fmt,0,a.tiled,a.has_descriptor,a.descriptor,a.bgra};
    };
    auto target=[&](int i){return b.images[i].levels[0];};
    auto command=static_cast<FfxCommandList>(&b);
    if(follows){
        if(s.prev_had_hudless){
            const FfxResource pr=b.Resource(s.scene);
            KYTY_FFX(ffxFrameInterpolationKytyStorePrevious(&s.interpolation,command,&pr));
        }else if(prev.va){
            if(!b.Scale(plane(prev),target(s.real)))return false;
            const FfxResource pr=b.Resource(s.real);
            KYTY_FFX(ffxFrameInterpolationKytyStorePrevious(&s.interpolation,command,&pr));
        }else{
            follows=false;
        }
    }
    const bool use_hudless=f.hudless_ok&&f.hudless.width>0&&f.hudless.height>0&&f.hudless.pitch==f.hudless.width&&(f.hudless.width%64u)==0;
    GuideFrame gf=f;
    gf.hudless_ok=use_hudless;
    if(!b.Scale(plane(curr),target(s.real)))return false;
    if(use_hudless&&!b.Scale({base+f.hudless.offset,f.hudless.width,f.hudless.height,s.hw_fmt},target(s.scene)))return false;
    if(!b.Scale(target(use_hudless?s.scene:s.real),target(s.small)))return false;
    s.id++;
    s.last_guides=gf;
    s.prev_had_hudless=use_hudless;
    if(!s.RecordPrepareAndFlow(gf,!follows,linear))return false;
    return b.Submit();
}

bool Engine::Interpolate(float phase,bool reset,bool linear){
    auto& s=*state;
    auto& b=s.be;
    if(!b.arena.cpu||!s.last_guides.depth.width||!s.last_guides.depth.height)return false;
    b.cursor=DataStart;b.ib.clear();b.Barrier();
    const float clamped=std::clamp(phase,0.01f,0.99f);
    if(!s.RecordInterpolate(s.last_guides,reset,linear,clamped,KYTY_FI_DISPATCH_NO_STORE))return false;
    return b.Submit();
}

ResultDmabuf Engine::ExportInput() const {
#ifdef KYTY_FG_RECORD_TEST
    return {};
#else
    auto& s = *state;
    if (s.be.input_buf.fd < 0 || s.w == 0 || s.h == 0) return {};
    const int dup_fd = ::fcntl(s.be.input_buf.fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) return {};
    return ResultDmabuf {dup_fd, 0, s.be.input_buf.bytes, s.w, s.h, Align(s.w * 4)};
#endif
}

ResultDmabuf Engine::ExportResult() const {
#ifdef KYTY_FG_RECORD_TEST
    return {};
#else
    auto& s = *state;
    if (s.be.output_buf.fd < 0 || s.w == 0 || s.h == 0) return {};
    const int dup_fd = ::fcntl(s.be.output_buf.fd, F_DUPFD_CLOEXEC, 0);
    if (dup_fd < 0) return {};
    return ResultDmabuf {dup_fd, 0, s.be.output_buf.bytes, s.w, s.h, Align(s.w * 4)};
#endif
}

struct SurfaceCache::State {
#ifndef KYTY_FG_RECORD_TEST
    static constexpr uint64_t kImportBaseVa = 0x6e0400000000ull;
    static constexpr uint64_t kImportStride = 0x10000000ull;
    static constexpr size_t   kMaxSlots     = 16;

    struct Entry {
        uint64_t key        = 0;
        uint64_t kfd_handle = 0;
        int      dmabuf_fd  = -1;
        size_t   slot       = 0;
        Surface  surface {};
    };

    std::vector<Entry>    entries;
    std::vector<uint64_t> lent_vas;
    uint32_t              used_slots   = 0;
    uint32_t              logged       = 0;
    uint32_t              lent_logged  = 0;
    int                   probe_drm_fd = -1;

    int ProbeDrmFd(int gem_drm_fd) {
        if (probe_drm_fd >= 0) return probe_drm_fd;
        if (gem_drm_fd < 0) return -1;
        char link_path[64];
        std::snprintf(link_path, sizeof(link_path), "/proc/self/fd/%d", gem_drm_fd);
        char dev_path[256];
        const ssize_t n = ::readlink(link_path, dev_path, sizeof(dev_path) - 1);
        if (n <= 0) return -1;
        dev_path[n] = '\0';
        probe_drm_fd = ::open(dev_path, O_RDWR | O_CLOEXEC);
        return probe_drm_fd;
    }

    static void WaitDmaBuf(int fd, bool wait_writer, bool wait_rw) {
        if (fd < 0 || (!wait_writer && !wait_rw)) return;
        dma_buf_export_sync_file ask {};
        ask.flags = wait_rw ? DMA_BUF_SYNC_RW : DMA_BUF_SYNC_READ;
        ask.fd    = -1;
        if (::ioctl(fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &ask) == 0 && ask.fd >= 0) {
            pollfd pfd {.fd = ask.fd, .events = POLLIN, .revents = 0};
            ::poll(&pfd, 1, 1000);
            ::close(ask.fd);
        }
    }

    static bool ReadRadvDescriptor(int drm, int fd, uint64_t va, uint32_t width, uint32_t height,
                                   std::array<uint32_t, 8>* out, uint32_t* out_tile) {
        if (drm < 0 || fd < 0) return false;
        drm_prime_handle prime {};
        prime.fd = fd;
        if (::ioctl(drm, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) != 0) return false;
        drm_amdgpu_gem_metadata md {};
        md.handle = prime.handle;
        md.op     = AMDGPU_GEM_METADATA_OP_GET_METADATA;
        const int r = ::ioctl(drm, DRM_IOCTL_AMDGPU_GEM_METADATA, &md);
        drm_gem_close close_arg {};
        close_arg.handle = prime.handle;
        ::ioctl(drm, DRM_IOCTL_GEM_CLOSE, &close_arg);
        if (r != 0 || md.data.data_size_bytes < 40) return false;
        const uint32_t* w = md.data.data;
        if ((w[0] != 1 && w[0] != 2) || (w[1] & 0xffffu) != 0x13feu) return false;
        Gpu::Texture t {};
        std::memcpy(t.fields, &w[2], sizeof(t.fields));
        if (static_cast<uint32_t>(t.Format()) != 56u || t.Width5() + 1u != width || t.Height5() + 1u != height ||
            t.Type() != Libs::Graphics::Prospero::ImageType::kColor2D || t.MetaCompress() || t.LastLevel() != 0) {
            return false;
        }
        t.fields[0] = static_cast<uint32_t>(va >> 8u);
        t.fields[1] = (t.fields[1] & ~0xffu) | static_cast<uint32_t>((va >> 40u) & 0xffu);
        std::memcpy(out->data(), t.fields, sizeof(t.fields));
        *out_tile = static_cast<uint32_t>(t.TileMode());
        return true;
    }

    void FreeEntry(Entry& e) {
        if (e.dmabuf_fd >= 0) {
            ::close(e.dmabuf_fd);
            e.dmabuf_fd = -1;
        }
        if (e.kfd_handle != 0) {
            if (auto* gem = Libs::LibKernel::Memory::GetGemBacking(); gem != nullptr && gem->KfdFd() >= 0) {
                uint32_t gpu = gem->KfdGpuId();
                kfd_ioctl_unmap_memory_from_gpu_args unmap {};
                unmap.handle               = e.kfd_handle;
                unmap.device_ids_array_ptr = reinterpret_cast<uintptr_t>(&gpu);
                unmap.n_devices            = 1;
                ::ioctl(gem->KfdFd(), AMDKFD_IOC_UNMAP_MEMORY_FROM_GPU, &unmap);
                kfd_ioctl_free_memory_of_gpu_args free_arg {};
                free_arg.handle = e.kfd_handle;
                ::ioctl(gem->KfdFd(), AMDKFD_IOC_FREE_MEMORY_OF_GPU, &free_arg);
            }
            e.kfd_handle = 0;
        }
        used_slots &= ~(1u << e.slot);
    }

    void Clear() {
        for (auto& e: entries) FreeEntry(e);
        entries.clear();
        lent_vas.clear();
        used_slots = 0;
    }

    ~State() {
        Clear();
        if (probe_drm_fd >= 0) {
            ::close(probe_drm_fd);
            probe_drm_fd = -1;
        }
    }
#endif
};

SurfaceCache::SurfaceCache(): state(std::make_unique<State>()) {}
SurfaceCache::~SurfaceCache() = default;

void SurfaceCache::Clear() {
#ifndef KYTY_FG_RECORD_TEST
    state->Clear();
#endif
}

std::optional<Surface> SurfaceCache::Find(uint64_t key, uint32_t width, uint32_t height, bool wait_writer, bool wait_rw) {
#ifdef KYTY_FG_RECORD_TEST
    (void)key; (void)width; (void)height; (void)wait_writer; (void)wait_rw;
    return std::nullopt;
#else
    for (auto it = state->entries.begin(); it != state->entries.end(); ++it) {
        if (it->key == key && it->surface.width == width && it->surface.height == height) {
            State::WaitDmaBuf(it->dmabuf_fd, wait_writer, wait_rw);
            auto entry = *it;
            if (it + 1 != state->entries.end()) {
                state->entries.erase(it);
                state->entries.push_back(entry);
            }
            return entry.surface;
        }
    }
    return std::nullopt;
#endif
}

std::optional<Surface> SurfaceCache::Add(uint64_t key, int dmabuf_fd, uint64_t offset, uint32_t width, uint32_t height,
                                         bool wait_writer, bool wait_rw) {
#ifdef KYTY_FG_RECORD_TEST
    (void)key; (void)dmabuf_fd; (void)offset; (void)width; (void)height; (void)wait_writer; (void)wait_rw;
    return std::nullopt;
#else
    if (dmabuf_fd < 0 || width == 0 || height == 0) return std::nullopt;
    auto* gem = Libs::LibKernel::Memory::GetGemBacking();
    if (gem == nullptr || gem->KfdFd() < 0) return std::nullopt;
    for (auto it = state->entries.begin(); it != state->entries.end(); ++it) {
        if (it->key == key) {
            state->FreeEntry(*it);
            state->entries.erase(it);
            break;
        }
    }
    if (state->entries.size() >= State::kMaxSlots) {
        state->FreeEntry(state->entries.front());
        state->entries.erase(state->entries.begin());
    }
    size_t slot = 0;
    while (slot < State::kMaxSlots && ((state->used_slots >> slot) & 1u) != 0) slot++;
    if (slot >= State::kMaxSlots) return std::nullopt;

    const uint64_t slot_va = State::kImportBaseVa + slot * State::kImportStride;
    uint32_t       gpu     = gem->KfdGpuId();
    const int      kfd     = gem->KfdFd();

    kfd_ioctl_import_dmabuf_args imp {};
    imp.va_addr   = slot_va;
    imp.gpu_id    = gpu;
    imp.dmabuf_fd = static_cast<uint32_t>(dmabuf_fd);
    if (::ioctl(kfd, AMDKFD_IOC_IMPORT_DMABUF, &imp) != 0) {
        std::fprintf(stderr, "[KFD FG] AMDKFD_IOC_IMPORT_DMABUF failed (va=0x%llx, errno=%d)\n",
                     static_cast<unsigned long long>(slot_va), errno);
        return std::nullopt;
    }
    kfd_ioctl_map_memory_to_gpu_args mp {};
    mp.handle               = imp.handle;
    mp.device_ids_array_ptr = reinterpret_cast<uintptr_t>(&gpu);
    mp.n_devices            = 1;
    if (::ioctl(kfd, AMDKFD_IOC_MAP_MEMORY_TO_GPU, &mp) != 0) {
        std::fprintf(stderr, "[KFD FG] AMDKFD_IOC_MAP_MEMORY_TO_GPU failed (va=0x%llx, errno=%d)\n",
                     static_cast<unsigned long long>(slot_va), errno);
        kfd_ioctl_free_memory_of_gpu_args free_arg {};
        free_arg.handle = imp.handle;
        ::ioctl(kfd, AMDKFD_IOC_FREE_MEMORY_OF_GPU, &free_arg);
        return std::nullopt;
    }
    (void)ShadowFlushKfdMappings();

    const uint64_t surf_va = slot_va + offset;
    Surface        surface {};
    surface.va     = surf_va;
    surface.width  = width;
    surface.height = height;
    surface.tiled  = true;

    uint32_t md_tile = 27;
    if (State::ReadRadvDescriptor(state->ProbeDrmFd(gem->DrmFd()), dmabuf_fd, surf_va, width, height, &surface.descriptor, &md_tile)) {
        surface.has_descriptor = true;
    }

    const int dup_fd = ::fcntl(dmabuf_fd, F_DUPFD_CLOEXEC, 0);
    State::WaitDmaBuf(dup_fd >= 0 ? dup_fd : dmabuf_fd, wait_writer, wait_rw);

    State::Entry entry {};
    entry.key        = key;
    entry.kfd_handle = imp.handle;
    entry.dmabuf_fd  = dup_fd;
    entry.slot       = slot;
    entry.surface    = surface;
    state->used_slots |= (1u << slot);
    state->entries.push_back(entry);

    if (++state->logged <= 10) {
        std::fprintf(stderr, "[KFD FG] imported scan-out surface slot=%zu va=0x%llx (+0x%llx) %ux%u %s (tile=%u)\n",
                     slot, static_cast<unsigned long long>(slot_va), static_cast<unsigned long long>(offset),
                     width, height, surface.has_descriptor ? "radv-meta" : "tiled-27", md_tile);
    }
    return surface;
#endif
}

std::optional<Surface> SurfaceCache::UseLent(uint64_t va, uint32_t width, uint32_t height, bool bgra) {
#ifdef KYTY_FG_RECORD_TEST
    (void)va; (void)width; (void)height; (void)bgra;
    return std::nullopt;
#else
    if (va == 0 || width == 0 || height == 0) return std::nullopt;
    if (std::find(state->lent_vas.begin(), state->lent_vas.end(), va) == state->lent_vas.end()) {
        (void)ShadowFlushKfdMappings();
        if (state->lent_vas.size() >= State::kMaxSlots) state->lent_vas.erase(state->lent_vas.begin());
        state->lent_vas.push_back(va);
        if (++state->lent_logged <= 10) {
            std::fprintf(stderr, "[KFD FG] using lent scan-out surface va=0x%llx %ux%u tiled-27%s\n",
                         static_cast<unsigned long long>(va), width, height, bgra ? " bgra" : "");
        }
    }
    Surface surface {};
    surface.va     = va;
    surface.width  = width;
    surface.height = height;
    surface.tiled  = true;
    surface.bgra   = bgra;
    return surface;
#endif
}
} // namespace Picture::FrameGen::Kfd

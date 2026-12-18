// Standalone GPU parity test (see docs/multi-buffer-detile-20261216.md).
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <vulkan/vulkan.h>
#include "gpu_tiler_shaders/gpu_tiler_render_target_fragments_spv.h"
#include "gpu_tiler_shaders/gpu_tiler_render_target_spv.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static void check(VkResult r) {
    if(r != VK_SUCCESS) { std::fprintf(stderr,"Vulkan error %d\n",r); std::exit(1); }
}
struct Buffer { VkBuffer b{}; VkDeviceMemory m{}; uint32_t* map{}; uint64_t bytes{}; };
struct Pipeline { VkDescriptorSetLayout desc{}; VkPipelineLayout layout{}; VkPipeline pipe{}; };
struct Params {
    uint32_t ends[8]{}, bases[8]{};
    uint32_t width,height,pitch,columns,src,dst;
};
static_assert(sizeof(Params)==88);
struct alignas(16) Mip {
    uint32_t src,dst,width,height,pitch,slice,tiled_slice,columns,tail_x,tail_y,texels;
};
static_assert(sizeof(Mip)==48);
struct Legacy { uint32_t num_texels,color,pad[2]; Mip mips[16]; };
static uint32_t pattern(uint32_t n) { return n*2654435761u ^ 0x7f01c3b9u; }

int main() {
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO}; ai.apiVersion=VK_API_VERSION_1_3;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO}; ici.pApplicationInfo=&ai;
    VkInstance inst{}; check(vkCreateInstance(&ici,nullptr,&inst));
    uint32_t n=0; check(vkEnumeratePhysicalDevices(inst,&n,nullptr));
    std::vector<VkPhysicalDevice> phys(n); check(vkEnumeratePhysicalDevices(inst,&n,phys.data()));
    VkPhysicalDevice gpu{};
    for(auto p:phys) { VkPhysicalDeviceProperties prop{}; vkGetPhysicalDeviceProperties(p,&prop);
        if(prop.vendorID==0x1002 && prop.deviceType!=VK_PHYSICAL_DEVICE_TYPE_CPU) {gpu=p; break;} }
    if(!gpu) { std::fprintf(stderr,"No AMD hardware Vulkan device\n"); return 1; }
    VkPhysicalDeviceProperties prop{}; vkGetPhysicalDeviceProperties(gpu,&prop);
    std::printf("GPU: %s\n",prop.deviceName);
    VkPhysicalDevicePushDescriptorPropertiesKHR push{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,&push};
    vkGetPhysicalDeviceProperties2(gpu,&p2);
    assert(push.maxPushDescriptors>=9);
    VkPhysicalDeviceMemoryProperties mp{}; vkGetPhysicalDeviceMemoryProperties(gpu,&mp);
    uint32_t qn=0; vkGetPhysicalDeviceQueueFamilyProperties(gpu,&qn,nullptr);
    std::vector<VkQueueFamilyProperties> qp(qn); vkGetPhysicalDeviceQueueFamilyProperties(gpu,&qn,qp.data());
    uint32_t qi=0; while(qi<qn && !(qp[qi].queueFlags&VK_QUEUE_COMPUTE_BIT)) ++qi; assert(qi<qn);
    float priority=1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex=qi;qci.queueCount=1;qci.pQueuePriorities=&priority;
    VkPhysicalDeviceVulkan11Features f11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    f11.storageBuffer16BitAccess=VK_TRUE;
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.storageBuffer8BitAccess=VK_TRUE; f11.pNext=&f12;
    VkPhysicalDeviceFeatures f{}; f.shaderInt16=VK_TRUE;
    const char* ext=VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,&f11};
    dci.queueCreateInfoCount=1;dci.pQueueCreateInfos=&qci;dci.enabledExtensionCount=1;dci.ppEnabledExtensionNames=&ext;dci.pEnabledFeatures=&f;
    VkDevice dev{};check(vkCreateDevice(gpu,&dci,nullptr,&dev));
    VkQueue q{};vkGetDeviceQueue(dev,qi,0,&q);
    auto push_desc=(PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(dev,"vkCmdPushDescriptorSetKHR");assert(push_desc);
    auto create=[&](uint64_t bytes,VkBufferUsageFlags usage) {
        Buffer b{};b.bytes=bytes;
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};bi.size=bytes;bi.usage=usage;
        check(vkCreateBuffer(dev,&bi,nullptr,&b.b));VkMemoryRequirements mr{};vkGetBufferMemoryRequirements(dev,b.b,&mr);
        uint32_t mt=0; for(;mt<mp.memoryTypeCount;++mt) if((mr.memoryTypeBits&(1u<<mt)) &&
          (mp.memoryTypes[mt].propertyFlags&(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))==
          (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) break;
        assert(mt<mp.memoryTypeCount);
        VkMemoryAllocateInfo mi{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};mi.allocationSize=mr.size;mi.memoryTypeIndex=mt;
        check(vkAllocateMemory(dev,&mi,nullptr,&b.m));check(vkBindBufferMemory(dev,b.b,b.m,0));
        void* ptr{};check(vkMapMemory(dev,b.m,0,bytes,0,&ptr));b.map=(uint32_t*)ptr;return b;
    };
    auto destroy=[&](Buffer b){vkUnmapMemory(dev,b.m);vkDestroyBuffer(dev,b.b,nullptr);vkFreeMemory(dev,b.m,nullptr);};
    auto pipeline=[&](bool multi) {
        Pipeline p{};
        VkDescriptorSetLayoutBinding bindings[3]={{0,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,multi?8u:1u,VK_SHADER_STAGE_COMPUTE_BIT,nullptr},
          {1,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr},
          {2,VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr}};
        VkDescriptorSetLayoutCreateInfo di{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};di.flags=VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;di.bindingCount=multi?2:3;di.pBindings=bindings;
        check(vkCreateDescriptorSetLayout(dev,&di,nullptr,&p.desc));
        VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(Params)};
        VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};li.setLayoutCount=1;li.pSetLayouts=&p.desc;li.pushConstantRangeCount=multi?1:0;li.pPushConstantRanges=&range;
        check(vkCreatePipelineLayout(dev,&li,nullptr,&p.layout));
        VkShaderModuleCreateInfo si{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        si.codeSize=multi?sizeof(GPU_TILER_RENDER_TARGET_FRAGMENTS_SPV):sizeof(GPU_TILER_RENDER_TARGET_SPV);
        si.pCode=multi?GPU_TILER_RENDER_TARGET_FRAGMENTS_SPV:GPU_TILER_RENDER_TARGET_SPV;
        VkShaderModule sm{};check(vkCreateShaderModule(dev,&si,nullptr,&sm));
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};ci.stage={VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,nullptr,0,VK_SHADER_STAGE_COMPUTE_BIT,sm,"main",nullptr};ci.layout=p.layout;
        check(vkCreateComputePipelines(dev,VK_NULL_HANDLE,1,&ci,nullptr,&p.pipe));vkDestroyShaderModule(dev,sm,nullptr);return p;
    };
    auto multi=pipeline(true),legacy=pipeline(false);
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};pi.queueFamilyIndex=qi;pi.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkCommandPool pool{};check(vkCreateCommandPool(dev,&pi,nullptr,&pool));
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};cai.commandPool=pool;cai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;cai.commandBufferCount=1;
    VkCommandBuffer cb{};check(vkAllocateCommandBuffers(dev,&cai,&cb));
    auto write=[](uint32_t binding,uint32_t count,VkDescriptorType type,const VkDescriptorBufferInfo* info){
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};w.dstBinding=binding;w.descriptorCount=count;w.descriptorType=type;w.pBufferInfo=info;return w;
    };
    auto run=[&](uint32_t width,uint32_t height,uint32_t pitch,uint32_t columns,uint32_t parts,uint32_t src_word,uint32_t dst_word) {
        uint32_t total=src_word+columns*((height+127)/128)*16384+37;
        uint32_t output=dst_word+pitch*height+43;
        auto src=create(total*4ull,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        auto ref=create(output*4ull,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        auto dst=create(output*4ull,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        auto ub=create(sizeof(Legacy),VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
        for(uint32_t i=0;i<total;++i)src.map[i]=pattern(i);
        std::fill_n(ref.map,output,0xcdcdcdcdu);std::fill_n(dst.map,output,0xcdcdcdcdu);
        Legacy lp{};lp.num_texels=width*height;lp.mips[0]={src_word*4,dst_word*4,width,height,pitch*4,pitch*height*4,total*4,columns,0,0,width*height};
        std::memcpy(ub.map,&lp,sizeof(lp));
        Params p{};p.width=width;p.height=height;p.pitch=pitch;p.columns=columns;p.src=src_word;p.dst=dst_word;
        std::array<VkDescriptorBufferInfo,8> in{};std::vector<Buffer> split;
        uint32_t covered=0;
        for(uint32_t i=0;i<parts;++i) {
            uint32_t end=(i==parts-1)?total:(uint32_t)((uint64_t)total*(i+1)/parts)+i+1;
            uint32_t words=end-covered;
            uint32_t prefix=3+i*7;
            auto b=create((prefix+words+11)*4ull,VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            std::fill_n(b.map,prefix+words+11,0xdeadbeefu);
            std::copy_n(src.map+covered,words,b.map+prefix);
            uint64_t alignment=std::max<uint64_t>(4,prop.limits.minStorageBufferOffsetAlignment);
            uint64_t aligned=prefix*4ull/alignment*alignment;
            in[i]={b.b,aligned,prefix*4ull-aligned+words*4ull};
            p.ends[i]=end;p.bases[i]=(uint32_t)((prefix*4ull-aligned)/4);covered=end;split.push_back(b);
        }
        for(uint32_t i=parts;i<8;++i) {in[i]=in[0];p.ends[i]=total;}
        VkDescriptorBufferInfo sr{src.b,0,src.bytes},rr{ref.b,0,ref.bytes},ur{ub.b,0,ub.bytes},dr{dst.b,0,dst.bytes};
        VkWriteDescriptorSet lw[]={write(0,1,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,&sr),write(1,1,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,&rr),write(2,1,VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,&ur)};
        VkWriteDescriptorSet mw[]={write(0,8,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,in.data()),write(1,1,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,&dr)};
        check(vkResetCommandBuffer(cb,0));VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};check(vkBeginCommandBuffer(cb,&begin));
        vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,legacy.pipe);push_desc(cb,VK_PIPELINE_BIND_POINT_COMPUTE,legacy.layout,0,3,lw);
        uint32_t groups=(width*height+63)/64,gy=(groups+65534)/65535,gx=(groups+gy-1)/gy;
        vkCmdDispatch(cb,gx,gy,1);
        vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,multi.pipe);push_desc(cb,VK_PIPELINE_BIND_POINT_COMPUTE,multi.layout,0,2,mw);
        vkCmdPushConstants(cb,multi.layout,VK_SHADER_STAGE_COMPUTE_BIT,0,sizeof(p),&p);vkCmdDispatch(cb,(width+7)/8,(height+7)/8,1);
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER,nullptr,VK_ACCESS_SHADER_WRITE_BIT,VK_ACCESS_HOST_READ_BIT};
        vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&mb,0,nullptr,0,nullptr);
        check(vkEndCommandBuffer(cb));VkSubmitInfo sub{VK_STRUCTURE_TYPE_SUBMIT_INFO};sub.commandBufferCount=1;sub.pCommandBuffers=&cb;check(vkQueueSubmit(q,1,&sub,VK_NULL_HANDLE));check(vkQueueWaitIdle(q));
        for(uint32_t i=0;i<output;++i) if(ref.map[i]!=dst.map[i]) {
            std::fprintf(stderr,"Mismatch %ux%u %u fragments word %u legacy=%08x multi=%08x\n",width,height,parts,i,ref.map[i],dst.map[i]);std::exit(1);
        }
        // Padding/sentinel must remain unchanged, and the shader must actually write pixels.
        assert(dst.map[0]==0xcdcdcdcdu || !dst_word);assert(dst.map[dst_word]!=0xcdcdcdcdu);
        assert(dst.map[output-1]==0xcdcdcdcdu);
        std::printf("PASS %ux%u pitch=%u pieces=%u: %u words bit-identical (including padding)\n",width,height,pitch,parts,output);
        for(auto b:split)destroy(b);destroy(src);destroy(ref);destroy(dst);destroy(ub);
    };
    run(259,135,272,4,2,7,5);run(1920,1080,1920,15,3,17,0);
    run(3840,2160,3840,30,3,0,0);run(3840,2160,3904,31,8,11,7);
    for(auto p:{multi,legacy}){vkDestroyPipeline(dev,p.pipe,nullptr);vkDestroyPipelineLayout(dev,p.layout,nullptr);vkDestroyDescriptorSetLayout(dev,p.desc,nullptr);}
    vkDestroyCommandPool(dev,pool,nullptr);vkDestroyDevice(dev,nullptr);vkDestroyInstance(inst,nullptr);
}

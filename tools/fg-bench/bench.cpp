// Fixed 2x, headless. Link the production Generator with synthetic native inputs.
// No window, guest, driver controls, external upscaler or inter-process waits.
#include "graphics/presentation/window/frameGen.h"
#include "graphics/host_gpu/renderer/masterSemaphore.h"
#include <bit>
#include <cmath>
#include "graphics/native_gpu/upscaler/fgQuality.h"
#include "graphics/presentation/window/fgNativeMotion.spv.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <vector>
#include <unistd.h>
VULKAN_HPP_DEFAULT_DISPATCH_LOADER_DYNAMIC_STORAGE
using namespace Libs::Graphics;
namespace {
constexpr uint32_t W = 1920, H = 1080, N = 6;
constexpr VkDeviceSize plane = (W * H * 4 + 65535) & ~65535;
uint32_t fw = W, fh = H;
VkDeviceSize bytes, colorBytes;
VkExtent3D full{W,H,1};
bool cuts, stress, missingPush, faults, paired, street, lag, recordFail, shownOnly;
bool shadow, shadowhard;
// replay=FILE (replay.py): two real frames in turn instead of the drawn scenes. dump=FILE: the picture made between them.
const char *replay, *dump;
float replayJitter[4];
std::vector<uint8_t> replayData;
std::vector<uint32_t> trial; // spv=FILE: this native-motion shader instead of the built-in one
bool held[N]{};
constexpr VkImageSubresourceLayers layer = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
constexpr auto dma = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
GraphicContext ctx;
VkDevice dev;
VkDeviceMemory guides;
uint32_t slot;
VkQueryPool pool;
bool detail, sdk_history, plain, hdr;
vk::Format format = vk::Format::eR8G8B8A8Unorm;
struct Job {
    char name[100];
};
Job jobs[160];
uint32_t count, barriers, images;
float total, flow, interp;

void check(bool ok, const char *what) {
    if (!ok) {
        fprintf(stderr, "failed: %s\n", what);
        std::exit(1);
    }
}
#define VK(call) check((call) == VK_SUCCESS, #call)
uint32_t type(VkMemoryRequirements req, VkMemoryPropertyFlags flags) {
    auto &props = ctx.physical_device_memory_properties;
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) &&
            (VkMemoryPropertyFlags(props.memoryTypes[i].propertyFlags) & flags) == flags)
            return i;
    check(false, "memory type");
    return 0;
}
VkDeviceMemory alloc(VkMemoryRequirements req, VkMemoryPropertyFlags flags, const void *next = nullptr) {
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, next, req.size, type(req, flags)};
    VkDeviceMemory mem;
    VK(vkAllocateMemory(dev, &ai, nullptr, &mem));
    return mem;
}
void VKAPI_CALL barrier(VkCommandBuffer cmd, VkPipelineStageFlags src, VkPipelineStageFlags dst,
                        VkDependencyFlags flags, uint32_t m, const VkMemoryBarrier *mb, uint32_t b,
                        const VkBufferMemoryBarrier *bb, uint32_t i, const VkImageMemoryBarrier *ib) {
    ++barriers;
    images += i;
    vkCmdPipelineBarrier(cmd, src, dst, flags, m, mb, b, bb, i, ib);
}
VkResult VKAPI_CALL module(VkDevice device, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *ac, VkShaderModule *out) {
    VkShaderModuleCreateInfo swapped = *ci;
    if (!trial.empty() && ci->codeSize == sizeof(kFgNativeMotionSpv) && !memcmp(ci->pCode, kFgNativeMotionSpv, ci->codeSize)) {
        swapped.pCode = trial.data();
        swapped.codeSize = trial.size() * 4;
    }
    return vkCreateShaderModule(device, &swapped, ac, out);
}
PFN_vkVoidFunction VKAPI_CALL proc(VkDevice device, const char *name) {
    if (!strcmp(name, "vkCmdPipelineBarrier"))
        return reinterpret_cast<PFN_vkVoidFunction>(barrier);
    return vkGetDeviceProcAddr(device, name);
}
void mark(VkCommandBuffer cmd, const char *name) {
    check(count < std::size(jobs), "query capacity");
    snprintf(jobs[count].name, sizeof(Job), "%s", name);
    vkCmdWriteTimestamp(cmd, count ? VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, pool,
                        count);
    ++count;
}
} // namespace
extern "C" void kyty_ffx_job_hook(VkCommandBuffer cmd, const wchar_t *name, int kind, const uint32_t *dim) {
    if (!detail)
        return;
    char buf[100];
    if (dim)
        snprintf(buf, sizeof(buf), "%ls_%ux%u", name, dim[0], dim[1]);
    else
        snprintf(buf, sizeof(buf), "%ls_%d", name ? name : L"end", kind);
    mark(cmd, buf);
}
namespace Libs::Graphics {
void PerformanceOverlayRecordFrameGenGpuMs(float t, float f, float i) {
    total = t;
    flow = f;
    interp = i;
}
bool GraphicContext::CreateImage(const vk::ImageCreateInfo &ci, VulkanImage &im) {
    VkImage image;
    VK(vkCreateImage(dev, reinterpret_cast<const VkImageCreateInfo *>(&ci), nullptr, &image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(dev, image, &req);
    im = {image, alloc(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), ci.usage};
    VK(vkBindImageMemory(dev, image, im.memory, 0));
    return true;
}
void GraphicContext::DeleteImage(VulkanImage &im) {
    vkDestroyImage(dev, im.image, nullptr);
    vkFreeMemory(dev, im.memory, nullptr);
    im = {};
}
} // namespace Libs::Graphics
namespace NativeUpscaler {
bool FgHasHudless() {
    return true;
}
bool FgRequiresHudless() {
    return !sdk_history && !shownOnly;
}
uint32_t FgDepthFlags() {
    return 3;
}
FrameGenMode FrameGen() {
    return FrameGenMode::Fsr3;
}
bool FrameGenActive() {
    return true;
}
bool FgMemoryTick() {
    return true;
}
void FgPresenterInUse(bool) {}
void FgNotePresenterMemory(uint32_t w, uint32_t h, uint64_t size) {
    check(w == fw && h == fh, "interpolation extent");
    fprintf(stderr, "presenter bytes=%llu\n", (unsigned long long)size);
}
void FgPresenterFailed() { check(false, "presenter failure"); }
uint32_t FgPresenterWorkingHeight() {
    return fh;
}
int FgBufferFd(const FgFrame &, uint64_t *size) {
    VkMemoryGetFdInfoKHR get{VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, nullptr, guides, dma};
    int fd;
    VK(VULKAN_HPP_DEFAULT_DISPATCHER.vkGetMemoryFdKHR(dev, &get, &fd));
    *size = bytes;
    return fd;
}
void FgRelease(int set) {
    check(set>=0 && set<int(N) && held[set], "release");
    held[set] = false;
}
bool FgTake(uint64_t after, FgFrame *f, uint64_t want) {
    check(!held[slot] && want > after, "pairing");
    held[slot] = true;
    f->seq = want;
    f->buffer_generation = 1;
    f->set = slot;
    f->capacity_w = f->render_w = W;
    f->capacity_h = f->render_h = H;
    f->output_w = full.width;
    f->output_h = full.height;
    f->depth = {2 * slot * plane, W, H, W};
    f->motion = {(2 * slot + 1) * plane, W, H, W};
    f->hudless = {2 * N * plane + slot * colorBytes, fw, fh, fw};
    f->hudless_ok = !shownOnly;
    if (faults) {
        if (want == 3) f->motion.offset = bytes - 4;
        if (want == 5) f->hudless_ok = false;
        if (want == 7) f->seq--;
        if (want == 10) f->buffer_generation++;
        if (want == 13) f->reset = true;
        if (want == 15) f->render_h--;
    }
    f->jitter[0] = (int(slot % 3) - 1) * 0.25f;
    f->jitter[1] = slot % 2 ? 0.25f : -0.25f;
    if (faults && want == 17) f->jitter[0] = NAN;
    f->mv_scale[0] = street ? -float(W) : 1;
    f->mv_scale[1] = street ? float(H) : 1;
    if (replay) memcpy(f->jitter, replayJitter + 2 * (slot % 2), 2 * sizeof(float));
    f->near_plane = .1f;
    f->far_plane = 10000;
    f->fov_y = 1;
    f->frame_ms = 1000.f / 30;
    return true;
}
} // namespace NativeUpscaler
namespace {
VulkanImage image(uint32_t w, uint32_t h) {
    vk::ImageCreateInfo ci{};
    ci.imageType = vk::ImageType::e2D;
    ci.extent = vk::Extent3D{w, h, 1};
    ci.format = format;
    ci.samples = vk::SampleCountFlagBits::e1;
    ci.arrayLayers = ci.mipLevels = 1;
    ci.usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage |
               vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc;
    VulkanImage im;
    ctx.CreateImage(ci, im);
    return im;
}
struct Buffer {
    VkBuffer buffer;
    VkDeviceMemory mem;
    uint32_t *data;
    Buffer(VkDeviceSize size, bool exportable) {
        VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, nullptr, dma};
        VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, exportable ? &ext : nullptr, 0, size,
                              VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VK(vkCreateBuffer(dev, &ci, nullptr, &buffer));
        VkMemoryRequirements req;
        vkGetBufferMemoryRequirements(dev, buffer, &req);
        VkExportMemoryAllocateInfo ex{VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, nullptr, dma};
        mem = alloc(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                    exportable ? &ex : nullptr);
        VK(vkBindBufferMemory(dev, buffer, mem, 0));
        void *p;
        VK(vkMapMemory(dev, mem, 0, size, 0, &p));
        data = static_cast<uint32_t *>(p);
    }
    ~Buffer() {
        vkUnmapMemory(dev, mem);
        vkDestroyBuffer(dev, buffer, nullptr);
        vkFreeMemory(dev, mem, nullptr);
    }
};
// RGBA8 test colour to A2B10G10R10 (treated as PQ by the HDR path): replicate the top bits.
uint32_t encode(uint32_t c) {
    if (!hdr)
        return c;
    uint32_t out = 3u << 30;
    for (unsigned k = 0; k < 3; k++) {
        uint32_t v = (c >> (8 * k)) & 255;
        out |= ((v << 2) | (v >> 6)) << (10 * k);
    }
    return out;
}
// Analytic layers at arbitrary times, in 1080p reference coordinates.
// A tracked subject with deliberately wrong camera vectors, a picket
// moving independently of the pan, textured background and thin HUD.
struct Sample {
    uint32_t color;
    float z, dx;
    int region;
    float dy = 0;
};
Sample scene(float x, float y, float t, int speed) {
    float u = x + t * speed;
    int phase = speed ? 6 * speed : 72;
    int a = int(u) % phase, b = int(y);
    auto rgb = [](int r, int g, int b) {
        return 0xff000000u | (r & 255) | ((g & 255) << 8) | ((b & 255) << 16);
    };
    if (shadow) {
        // A camera-followed shadow over independently translating ground.
        // Ground guides deliberately contain camera motion under the shadow.
        float sx=(x-950)/240, sy=(y-730)/145;
        float r2=sx*sx+sy*sy;
        float shade=0.38f+0.62f*std::clamp((r2-0.70f)/(shadowhard ? 0.045f : 0.42f),0.0f,1.0f);
        int grain=((a/3+b/5)%17 + (a/7+b/11)%13);
        int value=105+grain+(a/12%2)*18;
        return {rgb(int(shade*(value+12)),int(shade*value),int(shade*(value-8))),
                .015f,float(speed),r2<.70f ? 1 : r2<1.6f ? 2 : 0};
    }
    if (street) {
        // Piecewise camera path with subpixel motion, vertical bob and parallax.
        // The odd samples lie at half time, including the last-to-first pair.
        constexpr float pathX[]{0,.5f,1,1.375f,1.75f,1.875f,2,1.5f,1,.625f,.25f,.125f};
        constexpr float pathY[]{0,1.25f,2.5f,1.5f,.5f,-1,-2.5f,-3,-3.5f,-2.75f,-2,-1};
        int k = int(2*t), prev = (k+10)%12;
        float px = speed*pathX[k], py = pathY[k];
        float vx = px-speed*pathX[prev], vy = py-pathY[prev];
        auto noise = [](int a, int b) {
            uint32_t v = uint32_t(a)*0x37591u ^ uint32_t(b)*0x5479u;
            return int((v^(v>>6))&15);
        };
        // A camera-followed subject with unreliable motion on the silhouette.
        float head = (x-956)/51, chin = (y-560)/69;
        float shoulder = (x-956)/140, chest = (y-951)/338;
        if (head*head+chin*chin < 1 || shoulder*shoulder+chest*chest < 1) {
            int light = noise(int(x/2),int(y/2)) + int((x-816)/6);
            return {rgb(38+light,26+light,y<608 ? 22+light : 58+light),.2f,vx,1,vy};
        }
        // A bicycle fence with a different projected speed and thin rails.
        float fx = x+2.25f*px, fy = y+2.25f*py;
        int post = int(fx)%96;
        if (fy>681 && fy<921 && (post<7 || int(fy-680)%128<6))
            return {rgb(38+post/3,52+post/3,49+post/3),.06f,2.25f*vx,2,2.25f*vy};
        int tx = int(x+px), ty = int(y+py);
        int grain = noise(tx/3,ty/3);
        int region = fy>670 && fy<936 && (post<27 || post>74 || int(fy-663)%128<38) ? 2 : 0;
        if (ty>793) {
            int road = 56+grain+(ty-793)/8;
            if (std::abs(tx-746+int(1.7f*(ty-793)))<9 && ty%103<62) road=195;
            return {rgb(road+10,road+6,road),.013f,vx,region,vy};
        }
        int building = tx/235;
        if (ty<150+building*37%230)
            return {rgb(82+ty/4,134+ty/6,184+ty/9),.0001f,vx,region,vy};
        int window = (tx%59>12 && ty%88>22) ? ((tx/59+ty/88)%5==0 ? 190 : 46) : 113;
        return {rgb(window+grain+building*3,window+grain,window+15),.005f,vx,region,vy};
    }
    float cx = (x - 930) / 108, cy = (y - 786) / 324;
    if (cx * cx + cy * cy < 1)
        return {rgb(60 + int(x) % 80, 31 + b % 100, int(x+y) % 90), .14f, float(speed), 1};
    int edge = int(x + 8*t) % 48;
    if (y > 460 && y < 880 && edge < 12)
        return {rgb(172, 113 + b % 80, 54 + edge), .04f, 8, 2};
    return {rgb(25+(3*a+b/4)%190, 32+(a/9*11+b/2)%198, 12+(7*a+b/5)%225),
            .001f + .000007f*b, float(speed), edge < 20 && y > 460 && y < 880 ? 2 : 0};
}
bool hud(float x, float y) {
    return x > 75 && x < 475 && y > 75 && y < 116 && (int(x) % 11 < 3 || y < 80);
}
uint32_t pixel(float x, float y, float time, int speed, bool ui) {
    if (ui && hud(x,y)) return 0xffffffff;
    if (cuts && time >= 3) return 0xfffefefe;
    return encode(scene(x,y,time,speed).color);
}
void fill(uint32_t s, uint32_t *data, uint32_t *composite, int speed) {
    auto *depth = data + 2 * s * plane / 4;
    auto *mv = depth + plane / 4;
    auto *color = data + (2 * N * plane + s * colorBytes) / 4;
    if (replay) {
        const size_t guide = W * H * 4, scene = size_t(fw) * fh * 4, real = size_t(full.width) * full.height * 4;
        const uint8_t *in = replayData.data() + sizeof(replayJitter) + (s % 2) * (2 * guide + scene + real);
        memcpy(depth, in, guide);
        memcpy(mv, in + guide, guide);
        memcpy(color, in + 2 * guide, scene);
        memcpy(composite, in + 2 * guide + scene, real);
        return;
    }
    for (uint32_t y = 0; y < H; y++)
        for (uint32_t x = 0; x < W; x++) {
            auto p = scene(x+.5f-(int(s%3)-1)*.25f, y+.5f-(s%2 ? .25f : -.25f), s, speed);
            depth[y*W+x] = std::bit_cast<uint32_t>(p.z);
            mv[y*W+x] = std::bit_cast<uint16_t>(_Float16(street ? -p.dx/W : p.dx)) |
                        (uint32_t(std::bit_cast<uint16_t>(_Float16(p.dy/H)))<<16);
        }
    for (uint32_t y = 0; y < fh; y++)
        for (uint32_t x = 0; x < fw; x++)
            color[y*fw+x] = pixel((x+.5f)*W/fw,(y+.5f)*H/fh,s,speed,false);
    for (uint32_t y = 0; y < full.height; y++)
        for (uint32_t x = 0; x < full.width; x++)
            composite[y*full.width+x] = pixel((x+.5f)*W/full.width,(y+.5f)*H/full.height,s,speed,true);
}
void score(const uint32_t* data, int speed) {
    double sum[4]{}, squared = 0, real = 0;
    unsigned count[4]{}, changed = 0;
    double hudFiltered = 0;
    const bool cut = cuts && (slot == 0 || slot == 3);
    for (unsigned y = 0; y < fh; ++y) for (unsigned x = 0; x < fw; ++x) {
        float u = (x+.5f)*W/fw, v = (y+.5f)*H/fh;
        float t = cut ? float(slot) : slot ? slot-.5f : 5.5f;
        auto ref = pixel(u,v,t,speed,true);
        auto now = pixel(u,v,slot,speed,true);
        auto got = data[y*fw+x];
        int region = hud(u,v) ? 3 : scene(u,v,t,speed).region;
        changed += got != now;
        if (region==3) {
            // Expected composite at the working pixel centre (clamp is
            // unnecessary inside the HUD). Quantisation can cost one LSB.
            float sx = (x+.5f)*full.width/fw-.5f, sy = (y+.5f)*full.height/fh-.5f;
            float dx = sx-int(sx), dy = sy-int(sy);
            for (int c=0; c<24; c+=8) {
                float filtered = 0;
                for (int i=0;i<2;++i) for (int j=0;j<2;++j) {
                    auto p = pixel((int(sx)+i+.5f)*W/full.width,(int(sy)+j+.5f)*H/full.height,slot,speed,true);
                    filtered += ((p>>c)&255)*(i?dx:1-dx)*(j?dy:1-dy);
                }
                hudFiltered += std::abs(int((got>>c)&255) - std::round(filtered));
            }
        }
        for (int c=0; c<24; c+=8) {
            int target = (ref >> c)&255;
            int e = int((got >> c)&255)-target;
            squared += e*e;
            real += std::abs(int((now >> c)&255)-target);
            sum[region] += std::abs(e);
            ++count[region];
        }
    }
    const double n = 3.0*fw*fh;
    fprintf(stderr,"truth slot=%u cut=%d mae=%.5f hold=%.5f psnr=%.3f bg=%.4f subject=%.4f edges=%.4f hud=%.4f filtered=%.4f changed=%u\n",
            slot, cut, (sum[0]+sum[1]+sum[2]+sum[3])/n,real/n,10*std::log10(255*255*n/squared),
            sum[0]/count[0],sum[1]/count[1],sum[2]/count[2],sum[3]/count[3],hudFiltered/count[3],changed);
    if (cut && fw == full.width && std::getenv("KYTY_FRAMEGEN_BACKEND")) check(!changed,"scene cut");
}
void transit(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                           nullptr,
                           VK_ACCESS_MEMORY_WRITE_BIT,
                           VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                           from,
                           to,
                           VK_QUEUE_FAMILY_IGNORED,
                           VK_QUEUE_FAMILY_IGNORED,
                           image,
                           {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &b);
}
using Clock = std::chrono::steady_clock;
double ms(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}
void run(int frames, int speed, float period, bool verify) {
    VkCommandPool commands;
    VkCommandPoolCreateInfo pc{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, 0, 0};
    VK(vkCreateCommandPool(dev, &pc, nullptr, &commands));
    VkCommandBuffer cmd;
    VkCommandBufferAllocateInfo ac{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, commands,
                                   VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VK(vkAllocateCommandBuffers(dev, &ac, &cmd));
    VkFence fence;
    VkFenceCreateInfo fc{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK(vkCreateFence(dev, &fc, nullptr, &fence));
    VkQueryPoolCreateInfo qc{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP,
                             std::size(jobs)};
    VK(vkCreateQueryPool(dev, &qc, nullptr, &pool));
    auto begin = [&] {
        VK(vkResetCommandPool(dev, commands, 0));
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                    VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK(vkBeginCommandBuffer(cmd, &bi));
    };
    double submit_ms;
    auto finish = [&] {
        VK(vkEndCommandBuffer(cmd));
        VK(vkResetFences(dev, 1, &fence));
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd};
        auto start = Clock::now();
        VK(vkQueueSubmit(ctx.queue, 1, &si, fence));
        submit_ms = ms(start, Clock::now());
        VK(vkWaitForFences(dev, 1, &fence, VK_TRUE, 2000000000));
    };
    Buffer inputs(bytes, true), staging(full.width * full.height * 4, false);
    guides = inputs.mem;
    VulkanImage real[N], out = image(fw, fh);
    for (unsigned s = 0; s < N; s++) {
        real[s] = image(full.width, full.height);
        fill(s, inputs.data, staging.data, speed);
        begin();
        transit(cmd, real[s].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy copy{0, 0, 0, layer, {}, full};
        vkCmdCopyBufferToImage(cmd, staging.buffer, real[s].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        transit(cmd, real[s].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        finish();
    }
    {
        std::filesystem::path freq;
        for (const auto &hw : std::filesystem::directory_iterator("/sys/class/drm/card1/device/hwmon"))
            if (std::filesystem::exists(hw.path() / "freq1_input"))
                freq = hw.path() / "freq1_input";
        FrameGen::Generator first(ctx), second(ctx);
        first.SetHdr(hdr);
        MasterSemaphore timeline;
        // Two independent histories. Submit the same pair on each backend
        // in alternating order so both see the same governor state.
        const int stride = paired ? 2 : 1;
        for (int job = 0; job < frames*stride; ++job) {
            const int n = job / stride;
            bool native = paired && ((job ^ n) & 1);
            if (paired) setenv("KYTY_FRAMEGEN_BACKEND", native ? "native-motion" : "fsr3", 1);
            auto& fg = native ? second : first;
            slot = n % N;
            auto &src = real[slot];
            FrameGen::Target a{src.image, format, {full.width, full.height}, src.usage, uint64_t(n + 1)};
            FrameGen::Target b{out.image, a.format, {fw, fh}, out.usage};
            begin();
            count = barriers = images = 0;
            vkCmdResetQueryPool(cmd, pool, 0, std::size(jobs));
            auto start = Clock::now();
            mark(cmd, "inputs");
            if (stress && n == 4) fg.Reset();
            if (stress && (n == 7 || n == 10)) fg.SetHdr(n == 7);
            bool rejected = faults && (n==2 || n==4 || n==6 || n==16);
            check(fg.Begin(cmd, a) == !rejected, "Begin");
            if (rejected) {
                check(!held[slot] && fg.Quiescent(), "rejected hold");
                finish();
                continue;
            }
            check(!fg.Quiescent(), "pending hold");
            transit(cmd, src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            transit(cmd, out.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
            if (recordFail && n == 4) b.usage &= ~vk::ImageUsageFlagBits::eStorage;
            const bool shown = fg.Record(cmd, a, b);
            check(shown == (n != 0 && !(recordFail && (n == 4 || n == 5)) && !(stress && (n == 4 || n == 7 || n == 10)) &&
                  !(faults && (n==3 || n==5 || n==7 || n==9 || n==10 || n==12 || n==14 || n==15 || n==17))), "Record/reset");
            const bool dumping = shown && std::getenv("KYTY_FRAMEGEN_NATIVE_CAPTURE") && fg.DumpRecord(cmd,a,b);
            mark(cmd, "stop");
            double record = ms(start, Clock::now());
            transit(cmd, src.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            if (verify && n >= frames - int(N)) {
                transit(cmd, out.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                VkBufferImageCopy copy{0, 0, 0, layer, {}, {fw, fh, 1}};
                vkCmdCopyImageToBuffer(cmd, out.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging.buffer, 1,
                                       &copy);
            }
            finish();
            auto end = Clock::now();
            fg.Submitted(job + 1);
            if(dumping) fg.DumpWrite();
            fg.Retire(timeline);
            check(held[slot] && !fg.Quiescent(), "early retirement");
            timeline.completed = lag ? (job<3 ? 0 : job-2) : job+1;
            total = 0;
            fg.Retire(timeline);
            check(held[slot]==lag, "completed hold");
            if (lag && job>=3) check(!held[(slot+N-3)%N], "delayed retirement");
            check(plain || total > 0, "timing");
            uint64_t ticks[std::size(jobs)];
            VK(vkGetQueryPoolResults(dev, pool, 0, count, sizeof(ticks), ticks, sizeof(uint64_t),
                                     VK_QUERY_RESULT_64_BIT));
            if (job == stride) {
                if (paired) printf("native,");
                printf("frame,mhz,gpu,fg,of,fi,record,submit,wall,barriers,images");
                if (detail)
                    for (unsigned j = 0; j < count - 1; j++)
                        printf(",%u_%s", j, jobs[j].name);
                puts("");
            }
            if (n) {
                long long hz = 0;
                std::ifstream(freq) >> hz;
                if (paired) printf("%d,", int(native));
                printf("%d,%lld,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%.6f,%u,%u", n, hz / 1000000,
                       (ticks[count - 1] - ticks[0]) * period * 1e-6, total, flow, interp, record, submit_ms,
                       ms(start, end), barriers, images);
                if (detail)
                    for (unsigned j = 0; j < count - 1; j++)
                        printf(",%.6f", (ticks[j + 1] - ticks[j]) * period * 1e-6);
                puts("");
            }
            if (verify && n >= frames - int(N)) {
                uint64_t h = 14695981039346656037ull;
                for (unsigned i = 0; i < fw * fh; i++)
                    h = (h ^ staging.data[i]) * 1099511628211ull;
                if (dump && slot % 2) std::ofstream(dump, std::ios::binary).write(reinterpret_cast<const char *>(staging.data), size_t(fw) * fh * 4);
                if (!hdr && !replay) score(staging.data, speed);
                fprintf(stderr, "hash %d %016llx\n", n, (unsigned long long)h);
            }
        }
        if (lag) {
            check(!first.Quiescent(), "inflight tail");
            timeline.completed = frames;
            first.Retire(timeline);
            for (bool busy : held) check(!busy, "drained slots");
        }
        check(first.Quiescent() && second.Quiescent(), "retirement");
        first.ReleaseQuiescent();
        second.ReleaseQuiescent();
    }
    for (auto &im : real)
        ctx.DeleteImage(im);
    ctx.DeleteImage(out);
    vkDestroyQueryPool(dev, pool, nullptr);
    vkDestroyFence(dev, fence, nullptr);
    vkDestroyCommandPool(dev, commands, nullptr);
}
} // namespace
int main(int argc, char **argv) {
    bool probe = argc == 2 && !strcmp(argv[1], "probe");
    int frames = !probe && argc > 1 ? atoi(argv[1]) : 180;
    int speed = argc > 2 ? atoi(argv[2]) : 12;
    bool verify = false;
    bool chosen = false;
    for (int i = 3; i < argc; i++) {
        const char *f = argv[i];
        bool known = true;
        if (!strcmp(f, "jobs")) detail = true;
        else if (!strcmp(f, "sdk")) sdk_history = true;
        else if (!strcmp(f, "plain")) plain = true;
        else if (!strcmp(f, "verify")) verify = true;
        else if (!strcmp(f, "hdr")) hdr = true;
        else if (!strcmp(f, "cuts")) cuts = verify = true;
        else if (!strcmp(f, "street")) street = true;
        else if (!strcmp(f, "shadow")) shadow = true;
        else if (!strcmp(f, "shadowhard")) shadow = shadowhard = true;
        else if (!strcmp(f, "lag")) lag = true;
        else if (!strcmp(f, "paired")) paired = true;
        else if (!strcmp(f, "shown")) shownOnly = true; // no HUD-less image (Marvel's Wolverine)
        else if (!strcmp(f, "faults")) faults = true;
        else if (!strcmp(f, "stress")) stress = true;
        else if (!strcmp(f, "recordfail")) recordFail = true;
        else if (!strcmp(f, "nopush")) missingPush = true;
        else if (!strncmp(f, "out=",4)) full.height = atoi(f+4);
        else if (!strncmp(f, "replay=",7)) replay = f+7;
        else if (!strncmp(f, "spv=",4)) {
            std::ifstream in(f+4, std::ios::binary);
            std::vector<char> code((std::istreambuf_iterator<char>(in)), {});
            check(!code.empty() && code.size() % 4 == 0, "spv file");
            trial.resize(code.size() / 4);
            memcpy(trial.data(), code.data(), code.size());
        }
        else if (!strncmp(f, "dump=",5)) { dump = f+5; verify = true; }
        else if (!strncmp(f, "fg=",3)) { fh = atoi(f+3); chosen = true; }
        else known = false;
        check(known, "usage: fg_bench [probe | frames [pan [jobs|verify|sdk|plain|hdr ...]]]");
    }
    if (recordFail) {
        check(!paired && !faults && !stress && !hdr && !missingPush && !verify && !lag, "recordfail runs alone");
        setenv("KYTY_FRAMEGEN_BACKEND", "native-motion", 1);
    }
    check(!(lag && (paired || faults || stress || verify || !plain)), "lag requires plain single arm");
    check(!(paired && (detail || verify || hdr || stress || faults || sdk_history || missingPush)), "paired SDR timing only");
    if (!chosen) fh = full.height;
    check(!(verify && (stress || faults)), "verify separately from lifecycle checks");
    check(NativeUpscaler::FgQuality::Valid(full.height, fh), "unsupported output/FG");
    fw = fh*16/9;
    full.width = full.height*16/9;
    colorBytes = (fw*fh*4+65535)&~65535;
    if (replay) {
        std::ifstream in(replay, std::ios::binary);
        replayData.assign(std::istreambuf_iterator<char>(in), {});
        check(replayData.size() == sizeof(replayJitter) + 2 * (size_t(W) * H * 8 + size_t(fw) * fh * 4 + size_t(full.width) * full.height * 4),
              "replay file: wrong size for these out= and fg=");
        memcpy(replayJitter, replayData.data(), sizeof(replayJitter));
    }
    bytes = N*(2*plane+colorBytes);
    if (hdr || stress)
        format = vk::Format::eA2B10G10R10UnormPack32;
    check(!(detail && plain), "jobs needs timing (not plain)");
    check(frames >= 18 && frames <= 6000 && (speed == 0 || speed == 4 || speed == 12 || speed == 24),
          "frames [18..6000], pan [0,4,12,24]");
    for (auto key : {"KYTY_FRAMEGEN_CAMERA_NEAR", "KYTY_FRAMEGEN_CAMERA_FAR", "KYTY_FRAMEGEN_CAMERA_FOV_DEG",
                     "KYTY_FRAMEGEN_DEPTH_INFINITE", "KYTY_FRAMEGEN_DUMP", "KYTY_FRAMEGEN_DEBUG_VIEW"})
        unsetenv(key);
    setenv("KYTY_FRAMEGEN_TIMING", plain ? "0" : "1", 1);
    setenv("KYTY_FRAMEGEN_LOCAL", "0.5,0.10,0.30", 0);
    for (auto key :
         {"KYTY_FRAMEGEN_EDGE", "KYTY_FRAMEGEN_STEADY", "KYTY_FRAMEGEN_PG", "KYTY_FRAMEGEN_RGBA8_HUD_GUARD"})
        setenv(key, "1", 1);
    setenv("KYTY_FRAMEGEN_MV_CHECK", "0", 1);
    setenv("KYTY_FRAMEGEN_OPTICAL_FLOW_DIVISOR", "2", 1);
    VkApplicationInfo app{
        VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "fg_bench", 1, nullptr, 0, VK_API_VERSION_1_3};
    const char *surface = VK_KHR_SURFACE_EXTENSION_NAME;
    VkInstanceCreateInfo ci{
        VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, probe ? 1u : 0u, &surface};
    VkInstance inst;
    VK(vkCreateInstance(&ci, nullptr, &inst));
    auto &d = VULKAN_HPP_DEFAULT_DISPATCHER;
    d.init(vkGetInstanceProcAddr);
    d.init(vk::Instance(inst));
    VkPhysicalDevice gpu;
    uint32_t num = 1;
    VK(vkEnumeratePhysicalDevices(inst, &num, &gpu));
    ctx.physical_device = gpu;
    ctx.physical_device_memory_properties = ctx.physical_device.getMemoryProperties();
    auto props = ctx.physical_device.getProperties();
    ctx.physical_device_properties = props;
    VkPhysicalDevicePushDescriptorPropertiesKHR push{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &push};
    vkGetPhysicalDeviceProperties2(gpu, &p2);
    ctx.max_push_descriptors = missingPush ? 0 : push.maxPushDescriptors;
    auto q = ctx.physical_device.getQueueFamilyProperties()[0];
    check(strstr(props.deviceName, "BC-250") && q.timestampValidBits == 64 &&
              (q.queueFlags & vk::QueueFlagBits::eGraphics),
          "BC-250 graphics queue");
    VkPhysicalDeviceAntiLagFeaturesAMD anti{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ANTI_LAG_FEATURES_AMD};
    VkPhysicalDevicePresentWaitFeaturesKHR wait{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR, &anti};
    VkPhysicalDevicePresentIdFeaturesKHR id{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, &wait};
    VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &id};
    VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v12};
    vkGetPhysicalDeviceFeatures2(gpu, &features);
    fprintf(stderr, "%s ticks %.1f ns antiLag=%u presentId=%u presentWait=%u\n", props.deviceName.data(),
            props.limits.timestampPeriod, anti.antiLag, id.presentId, wait.presentWait);
    const char *extensions[] = {"VK_EXT_external_memory_dma_buf",
                                "VK_KHR_external_memory_fd",
                                "VK_KHR_push_descriptor",
                                "VK_KHR_swapchain",
                                "VK_KHR_present_id",
                                "VK_KHR_present_wait",
                                "VK_AMD_anti_lag"};
    float priority = 1;
    VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, 0, 1, &priority};
    if (!probe)
        v13.pNext = nullptr;
    VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,         &features, 0, 1, &queue, 0, nullptr,
                          probe ? uint32_t(std::size(extensions)) : 3u, extensions};
    VK(vkCreateDevice(gpu, &dc, nullptr, &dev));
    ctx.device = dev;
    d.init(ctx.device);
    if (probe) {
        fprintf(stderr, "device procs antiLag=%d presentWait=%d\n",
                !!vkGetDeviceProcAddr(dev, "vkAntiLagUpdateAMD"),
                !!vkGetDeviceProcAddr(dev, "vkWaitForPresentKHR"));
        if (anti.antiLag && d.vkAntiLagUpdateAMD) {
            VkAntiLagDataAMD off{VK_STRUCTURE_TYPE_ANTI_LAG_DATA_AMD, nullptr, VK_ANTI_LAG_MODE_OFF_AMD};
            d.vkAntiLagUpdateAMD(dev, &off);
            fprintf(stderr, "OFF call returned\n");
        }
    } else {
        d.vkGetDeviceProcAddr = proc;
        d.vkCreateShaderModule = module;
        ctx.queue = ctx.device.getQueue(0, 0);
        run(frames, speed, props.limits.timestampPeriod, verify);
    }
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(inst, nullptr);
}

#include "common/quietPlay.h"
#include "diagnostics/criticalPath.h"
#include "graphics/presentation/window/frameGen.h"

#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/presentation/performanceOverlay.h"

#if defined(KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER) && defined(__linux__)
#include "graphics/host_gpu/renderer/masterSemaphore.h"
#include "graphics/presentation/window/frameGenHistory.h"
#include "graphics/native_gpu/upscaler/fgQuality.h"
#include "graphics/native_gpu/nativeUpscaler.h"
#include "graphics/presentation/window/fgMvCheck.spv.h"
#include "graphics/presentation/window/fgNativeMotion.spv.h"

#include <FidelityFX/host/backends/vk/ffx_vk.h>
#include <FidelityFX/host/ffx_frameinterpolation.h>
#include <FidelityFX/host/ffx_opticalflow.h>

#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// The FidelityFX Vulkan backend's few global Vulkan calls (3rdparty/fidelityfx/src/ffx_linux_compat.h), routed
// to the emulator's dispatcher: the emulator loads Vulkan at run time.
extern "C" {
void kyty_ffx_vkGetPhysicalDeviceFeatures(VkPhysicalDevice device, VkPhysicalDeviceFeatures* features) {
	VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceFeatures(device, features);
}
void kyty_ffx_vkGetPhysicalDeviceFeatures2(VkPhysicalDevice device, VkPhysicalDeviceFeatures2* features) {
	VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceFeatures2(device, features);
}
void kyty_ffx_vkGetPhysicalDeviceProperties(VkPhysicalDevice device, VkPhysicalDeviceProperties* properties) {
	VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceProperties(device, properties);
}
void kyty_ffx_vkGetPhysicalDeviceProperties2(VkPhysicalDevice device, VkPhysicalDeviceProperties2* properties) {
	VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceProperties2(device, properties);
}
void kyty_ffx_vkGetPhysicalDeviceMemoryProperties(VkPhysicalDevice device, VkPhysicalDeviceMemoryProperties* properties) {
	VULKAN_HPP_DEFAULT_DISPATCHER.vkGetPhysicalDeviceMemoryProperties(device, properties);
}
VkResult kyty_ffx_vkEnumerateDeviceExtensionProperties(VkPhysicalDevice device, const char* layer, uint32_t* count,
                                                       VkExtensionProperties* properties) {
	return VULKAN_HPP_DEFAULT_DISPATCHER.vkEnumerateDeviceExtensionProperties(device, layer, count, properties);
}
PFN_vkVoidFunction kyty_ffx_vkGetDeviceProcAddr(VkDevice device, const char* name) {
	return VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr(device, name);
}
}

namespace Libs::Graphics::FrameGen {

namespace {

void Report(const char* format, ...) {
	if (Common::QuietPlay()) return;
	std::va_list args;
	va_start(args, format);
	std::fputs("[frame generation] ", stderr);
	std::vfprintf(stderr, format, args);
	va_end(args);
}

// Opt-in while measuring HUD restoration against GTA VI captures.
bool UseRgba8HudNoiseGuard(vk::Format format) {
    static const bool enabled = [] {
        const char* value = std::getenv("KYTY_FRAMEGEN_RGBA8_HUD_GUARD");
        return value != nullptr && std::strcmp(value, "1") == 0;
    }();
    return enabled && format == vk::Format::eR8G8B8A8Unorm;
}

bool Supported(vk::Format f) {
	return f == vk::Format::eA2B10G10R10UnormPack32 || f == vk::Format::eR8G8B8A8Unorm || f == vk::Format::eB8G8R8A8Unorm;
}

// PQ frames: FSR works on linear light scaled to this peak (it converts PQ to linear, interpolates and back with
// the same factor, so the value sets only the range its luminance-based steps see). A typical HDR TV's peak.
constexpr float kHdrPeakNits = 1000.0f;

const auto g_fg_process_start = std::chrono::steady_clock::now(); // (KYTY_FRAMEGEN_DUMP_AT times count from here)

struct AlignedFree {
	void operator()(uint8_t* p) const { std::free(p); }
};

// A Kyty-owned image FidelityFX reads, with its layout tracked here.
struct OwnedImage {
	VulkanImage      image;
	vk::ImageLayout  layout = vk::ImageLayout::eUndefined;
	VkImageCreateInfo info {};
};

vk::ImageMemoryBarrier2 MakeImageBarrier(vk::Image image, vk::ImageLayout from, vk::ImageLayout to, vk::PipelineStageFlags2 src_stage,
                                         vk::AccessFlags2 src_access, vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access) {
	vk::ImageMemoryBarrier2 b {};
	b.srcStageMask        = src_stage;
	b.srcAccessMask       = src_access;
	b.dstStageMask        = dst_stage;
	b.dstAccessMask       = dst_access;
	b.oldLayout           = from;
	b.newLayout           = to;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image               = image;
	b.subresourceRange    = vk::ImageSubresourceRange {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	return b;
}

void Barrier(vk::CommandBuffer command, vk::Image image, vk::ImageLayout from, vk::ImageLayout to, vk::PipelineStageFlags2 src_stage,
             vk::AccessFlags2 src_access, vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access) {
	const auto b = MakeImageBarrier(image, from, to, src_stage, src_access, dst_stage, dst_access);
	vk::DependencyInfo d {};
	d.imageMemoryBarrierCount = 1;
	d.pImageMemoryBarriers    = &b;
	command.pipelineBarrier2(d);
}

void BatchBarriers(vk::CommandBuffer command, const vk::ImageMemoryBarrier2* imgs, uint32_t img_count,
                   const vk::BufferMemoryBarrier2* bufs = nullptr, uint32_t buf_count = 0) {
	if (img_count == 0 && buf_count == 0) return;
	vk::DependencyInfo d {};
	d.bufferMemoryBarrierCount = buf_count;
	d.pBufferMemoryBarriers    = bufs;
	d.imageMemoryBarrierCount  = img_count;
	d.pImageMemoryBarriers     = imgs;
	command.pipelineBarrier2(d);
}

FfxResource ToResource(vk::Image image, const VkImageCreateInfo& info, const wchar_t* name, bool written, bool static_view = false) {
	auto description =
	    ffxGetImageResourceDescriptionVK(static_cast<VkImage>(image), info, written ? FFX_RESOURCE_USAGE_UAV : FFX_RESOURCE_USAGE_READ_ONLY);
	if (static_view) description.flags = static_cast<FfxResourceFlags>(description.flags | KYTY_FFX_RESOURCE_FLAG_STATIC_VIEW);
	return ffxGetResourceVK(static_cast<VkImage>(image), description, name,
	                        written ? FFX_RESOURCE_STATE_UNORDERED_ACCESS : FFX_RESOURCE_STATE_COMPUTE_READ);
}
VkImageCreateInfo InfoOf(vk::Format format, vk::Extent2D extent, vk::ImageUsageFlags usage) {
	VkImageCreateInfo info {};
	info.sType       = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	info.imageType   = VK_IMAGE_TYPE_2D;
	info.format      = static_cast<VkFormat>(format);
	info.extent      = {extent.width, extent.height, 1};
	info.mipLevels   = 1;
	info.arrayLayers = 1;
	info.samples     = VK_SAMPLE_COUNT_1_BIT;
	info.tiling      = VK_IMAGE_TILING_OPTIMAL;
	info.usage       = static_cast<VkImageUsageFlags>(usage);
	return info;
}

} // namespace

bool Enabled() {
	return NativeUpscaler::FrameGen() != NativeUpscaler::FrameGenMode::Off;
}

bool Dynamic() {
	const auto m = NativeUpscaler::FrameGen();
	return m == NativeUpscaler::FrameGenMode::Fsr3Dynamic || m == NativeUpscaler::FrameGenMode::MakoDynamic;
}

bool Mako() {
	return NativeUpscaler::IsMako(NativeUpscaler::FrameGen());
}

bool Lsfg() {
	return NativeUpscaler::IsLsfg(NativeUpscaler::FrameGen());
}

namespace {
std::atomic<bool>& NativeMotionCell() {
	static std::atomic<bool> cell {[] {
		const char* value = std::getenv("KYTY_FRAMEGEN_BACKEND");
		return value != nullptr && std::strcmp(value, "native-motion") == 0;
	}()};
	return cell;
}
} // namespace

void SetNativeMotion(bool on) {
	NativeMotionCell().store(on, std::memory_order_relaxed);
}

bool NativeMotion() {
	return NativeMotionCell().load(std::memory_order_relaxed);
}

bool Active() {
	static std::chrono::steady_clock::time_point checked {};
	if (!Enabled()) {
		return false;
	}
	// Every 250 ms (presenter thread): free RAM, which is the GPU's too on this machine.
	const auto now = std::chrono::steady_clock::now();
	if (now - checked >= std::chrono::milliseconds(250)) {
		checked = now;
		return NativeUpscaler::FgMemoryTick();
	}
	return NativeUpscaler::FrameGenActive();
}

struct Generator::Impl {
	explicit Impl(GraphicContext& graphics): g(graphics) {}
	~Impl() { Destroy(true); }
	bool quiescent_release = false;

	GraphicContext& g;

	// FidelityFX: a backend over three effect contexts (optical flow, frame interpolation, shared resources).
	VkDeviceContext                          device_context {};
	std::unique_ptr<uint8_t, AlignedFree>    scratch;
	FfxInterface                             backend {};
	struct SdkContexts {
		alignas(64) FfxOpticalflowContext optical_flow {};
		alignas(64) FfxFrameInterpolationContext interpolation {};
	};
	std::unique_ptr<SdkContexts> sdk;
	uint32_t                                 shared = 0;
	FfxResourceInternal                      flow_vectors {}, scene_change {}, dilated_depth {}, dilated_motion {}, previous_depth {};
	bool                                     created = false, failed = false;
	bool                                     flow_created = false, interpolation_created = false, shared_created = false;
	vk::Extent2D                             display {}, max_render {};
	vk::Format                               format = vk::Format::eUndefined;
	bool                                     linear_source = false;
	bool                                     hdr_wanted    = false; // SetHdr selects the next input's encoding.
	bool                                     hdr           = false; // Encoding of the current contexts.

	FfxBackbufferTransferFunction TransferFunction() const {
		if (hdr) return FFX_BACKBUFFER_TRANSFER_FUNCTION_PQ;
		return linear_source ? FFX_BACKBUFFER_TRANSFER_FUNCTION_SCRGB : FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
	}

	float MaxLuminance() const {
		if (hdr) return kHdrPeakNits;
		// FidelityFX divides scRGB by (max - min) / 80. A 0..80 range preserves normalized linear SDR.
		return linear_source ? 80.0f : 1.0f;
	}

	// Both pipelines share one descriptor set. Only the borrowed presenter
	// views change every frame. History belongs to the generator.
	vk::Pipeline native_pipeline {}, native_cut_pipeline {};
	vk::PipelineLayout native_layout {};
	vk::DescriptorSetLayout native_set_layout {};
	vk::Sampler native_sampler {}, native_nearest {};
	bool native_disabled = false, native_prepared = false;
	float previous_jitter[2] {};
	OwnedImage native_depth[2], native_cut;
	std::array<vk::ImageView, 5> native_views {};
	using NativeViews = std::array<vk::ImageView, 2>;
	NativeViews native_pending {};
	std::deque<std::pair<uint64_t, NativeViews>> native_inflight;
	static bool NativeWanted() {
		return NativeMotion();
	}
	template<size_t N> void NativeFreeViews(std::array<vk::ImageView, N>& views) {
		for (auto& view: views) {
			if (view) g.device.destroyImageView(view);
			view = nullptr;
		}
	}
	void NativeDestroy() {
		native_prepared = false;
		NativeFreeViews(native_pending);
		for (auto& entry: native_inflight) NativeFreeViews(entry.second);
		native_inflight.clear();
		NativeFreeViews(native_views);
		for (auto& image: native_depth) DestroyImage(image);
		DestroyImage(native_cut);
		if (native_pipeline) g.device.destroyPipeline(native_pipeline);
		if (native_cut_pipeline) g.device.destroyPipeline(native_cut_pipeline);
		if (native_layout) g.device.destroyPipelineLayout(native_layout);
		if (native_set_layout) g.device.destroyDescriptorSetLayout(native_set_layout);
		if (native_sampler) g.device.destroySampler(native_sampler);
		if (native_nearest) g.device.destroySampler(native_nearest);
		native_pipeline = nullptr;
		native_cut_pipeline = nullptr;
		native_layout = nullptr;
		native_set_layout = nullptr;
		native_sampler = nullptr;
		native_nearest = nullptr;
	}
	struct NativeParams {
		int32_t out[2], guide[2];
		float scale[2], hud_threshold;
		int32_t linear;
		float jitter[2], previous[2];
		int32_t pitch, inverted;
		float light;
	};
	static_assert(sizeof(NativeParams) == 60);
	static vk::DescriptorType NativeType(uint32_t n) {
		if (n == 3) return vk::DescriptorType::eStorageBuffer;
		return n >= 6 ? vk::DescriptorType::eStorageImage : vk::DescriptorType::eCombinedImageSampler;
	}
	bool NativePipeline(const uint32_t* code, size_t size, vk::Pipeline& pipeline) {
		vk::ShaderModuleCreateInfo sm {};
		sm.codeSize = size;
		sm.pCode = code;
		const auto module = g.device.createShaderModule(sm);
		if (module.result != vk::Result::eSuccess) return false;
		vk::ComputePipelineCreateInfo ci {};
		ci.stage.stage = vk::ShaderStageFlagBits::eCompute;
		ci.stage.module = module.value;
		ci.stage.pName = "main";
		ci.layout = native_layout;
		const auto result = g.device.createComputePipelines(nullptr, 1, &ci, nullptr, &pipeline);
		g.device.destroyShaderModule(module.value);
		return result == vk::Result::eSuccess;
	}
	bool NativeCreate(vk::Extent2D extent, vk::Extent2D render, vk::Format color) {
		if (g.max_push_descriptors < 8) return false;
		std::array<vk::DescriptorSetLayoutBinding, 8> bindings {};
		for (uint32_t n = 0; n < bindings.size(); ++n) {
			bindings[n] = vk::DescriptorSetLayoutBinding {n, NativeType(n), 1, vk::ShaderStageFlagBits::eCompute};
		}
		vk::DescriptorSetLayoutCreateInfo sl {};
		sl.flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
		sl.bindingCount = bindings.size();
		sl.pBindings = bindings.data();
		const auto set = g.device.createDescriptorSetLayout(sl);
		if (set.result != vk::Result::eSuccess) return false;
		native_set_layout = set.value;
		const vk::PushConstantRange range {vk::ShaderStageFlagBits::eCompute, 0, sizeof(NativeParams)};
		vk::PipelineLayoutCreateInfo pl {};
		pl.setLayoutCount = 1;
		pl.pSetLayouts = &native_set_layout;
		pl.pushConstantRangeCount = 1;
		pl.pPushConstantRanges = &range;
		const auto layout = g.device.createPipelineLayout(pl);
		if (layout.result != vk::Result::eSuccess) return false;
		native_layout = layout.value;
		vk::SamplerCreateInfo si {};
		si.magFilter = si.minFilter = vk::Filter::eLinear;
		si.addressModeU = si.addressModeV = si.addressModeW = vk::SamplerAddressMode::eClampToEdge;
		const auto sampler = g.device.createSampler(si);
		if (sampler.result != vk::Result::eSuccess) return false;
		native_sampler = sampler.value;
		si.magFilter = si.minFilter = vk::Filter::eNearest;
		const auto nearest = g.device.createSampler(si);
		if (nearest.result != vk::Result::eSuccess) return false;
		native_nearest = nearest.value;
		if (!NativePipeline(kFgNativeCutSpv, sizeof(kFgNativeCutSpv), native_cut_pipeline) ||
		    !NativePipeline(kFgNativeMotionSpv, sizeof(kFgNativeMotionSpv), native_pipeline)) return false;
		const auto read = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
		for (unsigned i = 0; i < 2; ++i) {
			if (!MakeImage(hudless_images[i], color, extent, read) ||
			    !MakeImage(native_depth[i], vk::Format::eR32Sfloat, render, read)) return false;
			native_views[i] = MakeView(hudless_images[i].image.image, color);
			native_views[i+2] = MakeView(native_depth[i].image.image, vk::Format::eR32Sfloat);
			if (!native_views[i] || !native_views[i+2]) return false;
		}
		if (!MakeImage(native_cut, vk::Format::eR32Uint, {1, 1}, vk::ImageUsageFlagBits::eStorage)) return false;
		native_views[4] = MakeView(native_cut.image.image, vk::Format::eR32Uint);
		return bool(native_views[4]);
	}
	bool NativePrepare(vk::CommandBuffer command, const Target& real, vk::Extent2D render) {
		using S = vk::PipelineStageFlagBits2;
		using A = vk::AccessFlagBits2;
		using L = vk::ImageLayout;
		// Without a HUD-less image (Marvel's Wolverine) the shown picture itself is the scene, at the working size: the
		// shader keeps what does not move on the screen.
		const bool         shown = !frame.hudless_ok;
		const vk::Extent2D extent = shown ? OutputExtent(real.extent) : vk::Extent2D {frame.hudless.width, frame.hudless.height};
		if (!native_pipeline || display != extent || format != real.format || render != max_render) {
			Destroy(false);
			sdk.reset();
			scratch.reset();
			backend = {};
			DestroyImage(working_current);
			DestroyImage(working_output);
			if (!NativeCreate(extent, render, real.format)) {
				Destroy(false);
				return false;
			}
			created = external_history = true;
			display = extent;
			format = real.format;
			hdr = false;
			max_render = render;
			reset = true;
			const auto bytes = MeasuredBytes();
			NativeUpscaler::FgNotePresenterMemory(display.width, display.height, bytes);
			std::fprintf(stderr, "[frame generation] native-motion SDR 2x %ux%u, %llu MiB, direct DMA-BUF motion\n",
			             display.width, display.height, static_cast<unsigned long long>(bytes >> 20));
		}
		if (linear_source != real.linear) reset = true;
		linear_source = real.linear;
		hudless_previous_valid = hudless_valid;
		hudless_index ^= 1u;
		auto& z = native_depth[hudless_index];
		// Native writers are complete at EOP. Keep this exact set held until
		// the consumer's timeline tick, including the shader read of motion.
		vk::BufferMemoryBarrier2 bb {};
		bb.srcStageMask = S::eTransfer | S::eComputeShader;
		bb.srcAccessMask = A::eMemoryWrite;
		bb.dstStageMask = S::eTransfer | S::eComputeShader;
		bb.dstAccessMask = A::eTransferRead | A::eShaderRead;
		bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bb.buffer = buffer;
		bb.size = VK_WHOLE_SIZE;
		std::array<vk::ImageMemoryBarrier2, 3> pre {};
		std::array<vk::ImageMemoryBarrier2, 2> post {};
		unsigned i = 0;
		for (auto* image: {&Hudless(), &z}) {
			pre[i] = MakeImageBarrier(image->image.image, L::eUndefined, L::eTransferDstOptimal,
			                          S::eComputeShader | S::eTransfer, A::eShaderRead | A::eTransferWrite, S::eTransfer, A::eTransferWrite);
			post[i++] = MakeImageBarrier(image->image.image, L::eTransferDstOptimal, L::eShaderReadOnlyOptimal,
			                             S::eTransfer, A::eTransferWrite, S::eComputeShader, A::eShaderRead);
		}
		pre[2] = MakeImageBarrier(native_cut.image.image, L::eUndefined, L::eGeneral, S::eComputeShader, A::eShaderRead | A::eShaderWrite,
		                          S::eComputeShader, A::eShaderWrite);
		BatchBarriers(command, pre.data(), pre.size(), &bb, 1);
		if (shown) Blit(command, real.image, real.extent, Hudless().image.image, extent); // (NeedsRealTransferSrc)
		else CopyGuide(command, Hudless(), frame.hudless);
		CopyGuide(command, z, frame.depth);
		BatchBarriers(command, post.data(), post.size());
		TsMark(command, 1);
		TsMark(command, 2);
		hudless_valid = native_prepared = true;
		return true;
	}
	bool NativeRecord(vk::CommandBuffer command, const Target& real, const Target& output) {
		using S = vk::PipelineStageFlagBits2;
		using A = vk::AccessFlagBits2;
		using L = vk::ImageLayout;
		if (native_pending[0] || output.extent != display || real.guides != frame.seq || real.format != format ||
		    !(real.usage & vk::ImageUsageFlagBits::eSampled)) return false;
		native_pending = {MakeView(real.image, format), MakeView(output.image, format)};
		if (!native_pending[0] || !native_pending[1]) {
			NativeFreeViews(native_pending);
			return false;
		}
		const auto k = hudless_index;
		const std::array<vk::ImageView, 8> views {native_views[k], native_views[k^1u], native_pending[0], {},
		                                        native_views[2+k], native_views[2+(k^1u)], native_views[4], native_pending[1]};
		const vk::DescriptorBufferInfo motion_info {buffer, frame.motion.offset, History::Bytes(frame.motion)};
		std::array<vk::DescriptorImageInfo, 8> info {};
		std::array<vk::WriteDescriptorSet, 8> writes {};
		for (uint32_t n = 0; n < info.size(); ++n) {
			info[n] = vk::DescriptorImageInfo {n >= 6 ? vk::Sampler {} : (n >= 4 ? native_nearest : native_sampler), views[n],
			                                   n >= 6 ? L::eGeneral : L::eShaderReadOnlyOptimal};
			writes[n].dstBinding = n;
			writes[n].descriptorCount = 1;
			writes[n].descriptorType = NativeType(n);
			if (n == 3) writes[n].pBufferInfo = &motion_info;
			else writes[n].pImageInfo = &info[n];
		}
		static const float light = [] { // KYTY_FRAMEGEN_NATIVE_LIGHT=0..1: shadows that stand still on the screen (0: off)
			const char* e = std::getenv("KYTY_FRAMEGEN_NATIVE_LIGHT");
			return e != nullptr && *e != '\0' ? std::clamp(float(std::atof(e)), 0.0f, 1.0f) : 1.0f;
		}();
		const NativeParams pc {{int32_t(display.width), int32_t(display.height)},
		                       {int32_t(frame.depth.width), int32_t(frame.depth.height)},
		                       {frame.mv_scale[0] / frame.depth.width, frame.mv_scale[1] / frame.depth.height},
		                       !frame.hudless_ok ? 8.0f : (real.extent == display ? 0.5f : 2.0f) /
		                           (format == vk::Format::eA2B10G10R10UnormPack32 ? 1023.0f : 255.0f),
		                       int32_t(real.linear), {frame.jitter[0], frame.jitter[1]}, {previous_jitter[0], previous_jitter[1]},
		                       int32_t(frame.motion.pitch), int32_t(NativeUpscaler::FgDepthFlags() & 1u), light};
		command.bindPipeline(vk::PipelineBindPoint::eCompute, native_cut_pipeline);
		command.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, native_layout, 0, writes.size(), writes.data());
		command.pushConstants(native_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), &pc);
		command.dispatch(1, 1, 1);
		Barrier(command, native_cut.image.image, L::eGeneral, L::eGeneral, S::eComputeShader, A::eShaderWrite, S::eComputeShader, A::eShaderRead);
		command.bindPipeline(vk::PipelineBindPoint::eCompute, native_pipeline);
		command.dispatch((display.width + 7)/8, (display.height + 7)/8, 1);
		return true;
	}

	// The guide buffer (imported DMA-BUF) and Kyty's own images FidelityFX reads.
	vk::Buffer       buffer       = nullptr;
	vk::DeviceMemory memory       = nullptr;
	uint64_t         buffer_gen   = 0, buffer_size = 0;
	OwnedImage       depth, motion;
	vk::Extent2D     flow_extent {};
	bool             direct_working_real = false;
	// The frame without its UI (NativeUpscaler FgFrame::hudless; titles whose profile names their UI composite): FSR's
	// currentBackBuffer_HUDLess, optical flow's and the vector check's source. Display format A2B10G10R10 only.
	OwnedImage       hudless_images[2], hudless_full;
	unsigned         hudless_index = 0;
	OwnedImage& Hudless() { return hudless_images[hudless_index]; }
	OwnedImage& PreviousHudless() { return hudless_images[hudless_index ^ 1u]; }
	OwnedImage       working_current, working_previous, working_output;
	bool             external_history = false;
	bool             hudless_previous_valid = false;
	bool             hudless_valid = false;

	// Motion-vector check (fgMvCheck.comp; KYTY_FRAMEGEN_MV_CHECK=0 turns it off): the real frames at guide size
	// (ping-pong by frame), the verdicts, the pipeline and a descriptor set per parity.
	OwnedImage              mvc_small[2], mvc_mask, mvc_corr;
	vk::ImageView           mvc_small_view[2] {}, mvc_mask_view {}, mvc_motion_view {}, mvc_depth_view {}, mvc_corr_view {};
	vk::Sampler             mvc_sampler {};
	vk::ShaderModule        mvc_module {};
	vk::DescriptorSetLayout mvc_set_layout {};
	vk::PipelineLayout      mvc_layout {};
	vk::Pipeline            mvc_pipeline {};
	vk::DescriptorPool      mvc_pool {};
	vk::DescriptorSet       mvc_set[2] {};
	uint64_t                mvc_seq[2] {};
	int                     mvc_parity = 0;
	bool                    mvc_ready  = false;
	struct MvcPush {
		float    mv_scale[2];
		int32_t  size[2];
		float    min_px, ratio, floor_err, k_zero, frac, depth_tol;
		int32_t  prev_valid, pass;
		float    refine_floor, refine_ratio, refine_cost;
		int32_t  refine_range;
		float    con_min, k_mv, refine_k, refine_max;
		int32_t  depth_boundary, no_zero;
	};
	static_assert(sizeof(MvcPush) <= 128);

	NativeUpscaler::FgFrame             frame {};
	uint64_t                            last_seq = 0, frame_id = 0;

	// Fallbacks to the current frame (FfxFrameInterpolationDispatchDescription::kytyLocal).
	static void SetLocal(FfxFrameInterpolationDispatchDescription& d) {
		static const bool edge = [] { // KYTY_FRAMEGEN_EDGE=0: off
			const char* e = std::getenv("KYTY_FRAMEGEN_EDGE");
			return e != nullptr && e[0] != '0';
		}();
		// KYTY_FRAMEGEN_LOCAL=strength,lo,hi (default 1,0.10,0.30; strength 0 = off; relative luma)
		static const auto local = [] {
			std::array<float, 3> r {0.0f, 0.10f, 0.30f};
			if (const char* e = std::getenv("KYTY_FRAMEGEN_LOCAL"); e != nullptr && *e != '\0') {
				float s = 0, lo = r[1], hi = r[2];
				std::sscanf(e, "%f,%f,%f", &s, &lo, &hi);
				r[0] = std::clamp(s, 0.0f, 1.0f);
				if (lo >= 0.0f && hi > lo) {
					r[1] = lo;
					r[2] = hi;
				}
			}
			return r;
		}();
		for (size_t i = 0; i < local.size(); i++) d.kytyLocal[i] = local[i];
		if (edge) d.kytyLocal[0] += 2.0f;
		static const auto on = [](const char* name) { // enabled per title; =0: off
			const char* e = std::getenv(name);
			return e != nullptr && e[0] != '0';
		};
		static const bool occluder = on("KYTY_FRAMEGEN_PG"); // the edge of a still occluder over fast ground
		if (occluder) d.kytyLocal[0] += 4.0f;
		static const bool steady = on("KYTY_FRAMEGEN_STEADY"); // the steadier local mask
		if (steady) d.kytyLocal[0] += 8.0f;
	}
	bool                                reset = true;
	// Dynamic mode: the pair's id (FSR's frameID for every frame generated between the same two) and whether the
	// next generation primes the history.
	uint64_t                            pair_id = 0;
	bool                                fi_reset_pending = true;
	int                                 pending_set = -1;
	uint64_t last_submit_tick = 0; // all FG submissions, even frames without a guide
	std::deque<std::pair<uint64_t, int>> held; // (tick, set) the presenter's submissions still read

	// Optional GPU timestamp breakdown (KYTY_FRAMEGEN_TIMING=1): 4 ring slots x 8 timestamps, read back
	// asynchronously in Retire() once the submission's tick completes (never stalls).
	static constexpr uint32_t kTimingSlots = 4;
	static constexpr uint32_t kTimingQs    = 8;
	vk::QueryPool             ts_pool {};
	double                    ts_ns_per_tick = 0.0;
	uint32_t                  ts_cursor      = 0;
	int                       ts_active      = -1; // slot recorded in the current Begin..Record CB
	std::deque<std::pair<uint64_t, uint32_t>> ts_inflight;
	uint64_t                  ts_boundary[kTimingSlots] {};
	double                    ts_sum[7] {};
	uint32_t                  ts_samples = 0;

	static bool TimingWanted() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_FRAMEGEN_TIMING");
			return v != nullptr && v[0] == '1';
		}();
		return on;
	}
	void EnsureTimingPool() {
		if (!TimingWanted() || ts_pool) return;
		const auto props = g.physical_device.getProperties();
		if (props.limits.timestampPeriod <= 0.0f) return;
		ts_ns_per_tick = static_cast<double>(props.limits.timestampPeriod);
		vk::QueryPoolCreateInfo ci {};
		ci.queryType  = vk::QueryType::eTimestamp;
		ci.queryCount = kTimingSlots * kTimingQs;
		if (const auto r = g.device.createQueryPool(ci); r.result == vk::Result::eSuccess) {
			ts_pool = r.value;
		}
	}
	void TsBegin(vk::CommandBuffer command) {
		ts_active = -1;
		if (!TimingWanted()) return;
		EnsureTimingPool();
		if (!ts_pool || ts_inflight.size() >= kTimingSlots) return;
		const uint32_t slot = ts_cursor++ % kTimingSlots;
		for (const auto& p: ts_inflight) {
			if (p.second == slot) return;
		}
		ts_active = static_cast<int>(slot);
		command.resetQueryPool(ts_pool, slot * kTimingQs, kTimingQs);
		command.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, ts_pool, slot * kTimingQs + 0u);
	}
	void TsMark(vk::CommandBuffer command, uint32_t idx) {
		if (ts_active < 0 || !ts_pool || idx >= kTimingQs) return;
		command.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, ts_pool,
		                       static_cast<uint32_t>(ts_active) * kTimingQs + idx);
	}
	void TsRetire(uint64_t completed) {
		if (!ts_pool) return;
		while (!ts_inflight.empty() && ts_inflight.front().first <= completed) {
			const uint32_t slot = ts_inflight.front().second;
			ts_inflight.pop_front();
			uint64_t q[kTimingQs] {};
			const auto rc = g.device.getQueryPoolResults(
			    ts_pool, slot * kTimingQs, kTimingQs, sizeof(q), q, sizeof(uint64_t), vk::QueryResultFlagBits::e64);
			if (rc == vk::Result::eSuccess && q[7] >= q[0]) {
				const double s = ts_ns_per_tick * 1e-6; // ms per tick
				const double total_ms  = (q[7] - q[0]) * s;
				if (auto* trace = Kyty::CriticalPath::Get()) {
					// Raw Vulkan timestamps are a separate clock. Only convert their difference.
					trace->Put(Kyty::CriticalPath::Event::FgGpu, ts_boundary[slot], q[0], q[7],
					           static_cast<uint64_t>(total_ms * 1e6 + 0.5), Kyty::CriticalPath::Now());
				}
				const double oflow_ms  = (q[5] - q[4]) * s;
				const double interp_ms = (q[6] - q[5]) * s;
				PerformanceOverlayRecordFrameGenGpuMs(static_cast<float>(total_ms),
				                                      static_cast<float>(oflow_ms),
				                                      static_cast<float>(interp_ms));
				ts_sum[0] += total_ms;          // total
				ts_sum[1] += (q[1] - q[0]) * s; // copy + downsample
				ts_sum[2] += (q[2] - q[1]) * s; // mvcheck
				ts_sum[3] += (q[4] - q[3]) * s; // prepare
				ts_sum[4] += oflow_ms;          // optical flow
				ts_sum[5] += interp_ms;         // interpolation
				ts_sum[6] += (q[7] - q[6]) * s; // upscale blit
				if (++ts_samples % 120 == 0) {
					std::fprintf(stderr,
					             "[frame generation] gpu_ms (%uf): total=%.2f (copy+ds=%.2f mvcheck=%.2f prep=%.2f oflow=%.2f interp=%.2f up=%.2f)\n",
					             ts_samples, ts_sum[0] / 120.0, ts_sum[1] / 120.0, ts_sum[2] / 120.0, ts_sum[3] / 120.0,
					             ts_sum[4] / 120.0, ts_sum[5] / 120.0, ts_sum[6] / 120.0);
					for (double& x: ts_sum) x = 0.0;
				}
			}
		}
	}

	void WaitIdle() {
		Common::LockGuard lock(g.queue_mutex);
		(void)g.queue.waitIdle();
	}

	void DestroyContexts() {
		// Allocation can fail between any two SDK calls. Release each completed
		// step, even when the full generator never reached the ready state.
		if (shared_created) {
			auto& b = backend;
			for (auto* r: {&flow_vectors, &scene_change, &dilated_depth, &dilated_motion, &previous_depth}) {
				if (r->internalIndex) b.fpDestroyResource(&b, *r, shared);
				*r = {};
			}
			b.fpDestroyBackendContext(&b, shared);
		}
		if (interpolation_created) ffxFrameInterpolationContextDestroy(&sdk->interpolation);
		if (flow_created) ffxOpticalflowContextDestroy(&sdk->optical_flow);
		created = shared_created = interpolation_created = flow_created = false;
	}
	void DestroyImage(OwnedImage& i) {
		if (i.image.image != nullptr) g.DeleteImage(i.image);
		i.layout = vk::ImageLayout::eUndefined;
	}
	void Destroy(bool all) {
		if (!quiescent_release && last_submit_tick != 0 && (created || depth.image.image != nullptr || (all && (buffer || working_current.image.image != nullptr ||
		    working_previous.image.image != nullptr || working_output.image.image != nullptr)))) {
			WaitIdle();
		}
		NativeDestroy();
		DestroyContexts();
		MvCheckDestroy();
		DestroyImage(Hudless());
		DestroyImage(PreviousHudless());
		DestroyImage(hudless_full);
		hudless_previous_valid = false;
		hudless_valid = false;
		DestroyImage(depth);
		DestroyImage(motion);
		flow_extent = {};
		direct_working_real = false;
		DestroyImage(dump.raw_motion);
		dump.raw_seq = 0;
		if (all) {
			DestroyImage(working_current);
			DestroyImage(working_previous);
			DestroyImage(working_output);
			if (buffer) g.device.destroyBuffer(buffer);
			if (memory) g.device.freeMemory(memory);
			buffer = nullptr;
			memory = nullptr;
			for (auto& h: held) NativeUpscaler::FgRelease(h.second);
			held.clear();
			if (pending_set >= 0) NativeUpscaler::FgRelease(pending_set);
			pending_set = -1;
			if (ts_pool) {
				g.device.destroyQueryPool(ts_pool);
				ts_pool = nullptr;
			}
			ts_inflight.clear();
			ts_active = -1;
			DumpFree();
		}
	}

	// The native side's guide buffer as a transfer source (same import as BufferCache's native sources).
	bool EnsureBuffer(const NativeUpscaler::FgFrame& frame) {
		// FgTake holds this allocation until the submission that reads it retires.
		if (buffer && frame.buffer_generation == buffer_gen) return true;
		uint64_t size = 0;
		const int fd = NativeUpscaler::FgBufferFd(frame, &size);
		if (fd < 0) return false;
		if (!g.dma_buf_import_enabled) {
			::close(fd);
			Report("the Vulkan device cannot import DMA-BUFs; off\n");
			failed = true;
			return false;
		}
		if (buffer) {
			if (last_submit_tick) WaitIdle();
			g.device.destroyBuffer(buffer);
			g.device.freeMemory(memory);
			buffer = nullptr;
			memory = nullptr;
		}
		vk::ExternalMemoryBufferCreateInfo external {};
		external.handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;
		vk::BufferCreateInfo info {};
		info.pNext         = &external;
		info.size          = size;
		info.usage         = vk::BufferUsageFlagBits::eTransferSrc;
		if (NativeWanted() && !native_disabled) info.usage |= vk::BufferUsageFlagBits::eStorageBuffer;
		info.sharingMode   = vk::SharingMode::eExclusive;
		const auto created_buffer = g.device.createBuffer(info);
		if (created_buffer.result != vk::Result::eSuccess) {
			::close(fd);
			return false;
		}
		const auto requirements = g.device.getBufferMemoryRequirements(created_buffer.value);
		const auto properties   = g.device.getMemoryFdPropertiesKHR(vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT, fd);
		const uint32_t types =
		    properties.result == vk::Result::eSuccess ? properties.value.memoryTypeBits & requirements.memoryTypeBits : 0u;
		if (types == 0 || requirements.size > size) {
			::close(fd);
			g.device.destroyBuffer(created_buffer.value);
			if (NativeWanted() && !native_disabled) return false;
			Report("guide buffer: no importable memory type or insufficient size; off\n");
			failed = true;
			return false;
		}
		vk::ImportMemoryFdInfoKHR import {};
		import.handleType = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;
		import.fd         = fd; // the import owns it from here
		vk::MemoryAllocateInfo allocate {};
		allocate.pNext           = &import;
		allocate.allocationSize  = requirements.size;
		allocate.memoryTypeIndex = static_cast<uint32_t>(std::countr_zero(types));
		const auto allocated     = g.device.allocateMemory(allocate);
		if (allocated.result != vk::Result::eSuccess) {
			::close(fd);
			g.device.destroyBuffer(created_buffer.value);
			return false;
		}
		if (g.device.bindBufferMemory(created_buffer.value, allocated.value, 0) != vk::Result::eSuccess) {
			g.device.freeMemory(allocated.value);
			g.device.destroyBuffer(created_buffer.value);
			return false;
		}
		buffer     = created_buffer.value;
		memory     = allocated.value;
		buffer_gen = frame.buffer_generation;
		buffer_size = size;
		Report("guide buffer imported: %llu MiB\n", static_cast<unsigned long long>(size >> 20u));
		return true;
	}

	bool MakeImage(OwnedImage& i, vk::Format f, vk::Extent2D e, vk::ImageUsageFlags usage) {
		vk::ImageCreateInfo create {};
		create.sType         = vk::StructureType::eImageCreateInfo;
		create.imageType     = vk::ImageType::e2D;
		create.extent        = vk::Extent3D {e.width, e.height, 1};
		create.mipLevels     = 1;
		create.arrayLayers   = 1;
		create.format        = f;
		create.tiling        = vk::ImageTiling::eOptimal;
		create.initialLayout = vk::ImageLayout::eUndefined;
		create.usage         = usage;
		create.sharingMode   = vk::SharingMode::eExclusive;
		create.samples       = vk::SampleCountFlagBits::e1;
		if (!g.CreateImage(create, i.image)) return false;
		i.layout = vk::ImageLayout::eUndefined;
		i.info   = InfoOf(f, e, usage);
		return true;
	}

	static void CameraParams(const NativeUpscaler::FgFrame& f, float* near_out, float* far_out, float* fov_out) {
		static const float near_ov = [] {
			const char* v = std::getenv("KYTY_FRAMEGEN_CAMERA_NEAR");
			return v != nullptr && v[0] != '\0' ? std::strtof(v, nullptr) : 0.0f;
		}();
		static const float far_ov = [] {
			const char* v = std::getenv("KYTY_FRAMEGEN_CAMERA_FAR");
			return v != nullptr && v[0] != '\0' ? std::strtof(v, nullptr) : 0.0f;
		}();
		static const float fov_ov = [] {
			const char* v = std::getenv("KYTY_FRAMEGEN_CAMERA_FOV_DEG");
			return v != nullptr && v[0] != '\0' ? std::strtof(v, nullptr) * (3.14159265f / 180.0f) : 0.0f;
		}();
		*near_out = near_ov > 0.0f ? near_ov : f.near_plane;
		*far_out  = far_ov > 0.0f ? far_ov : f.far_plane;
		*fov_out  = fov_ov > 0.0f ? fov_ov : f.fov_y;
	}
	static bool MvCheckWanted() {
		static const bool on = [] {
			const char* v = std::getenv("KYTY_FRAMEGEN_MV_CHECK");
			return v == nullptr || v[0] != '0';
		}();
		return on;
	}
	vk::ImageView MakeView(vk::Image image, vk::Format f) {
		vk::ImageViewCreateInfo info {};
		info.image            = image;
		info.viewType         = vk::ImageViewType::e2D;
		info.format           = f;
		info.subresourceRange = vk::ImageSubresourceRange {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
		const auto r          = g.device.createImageView(info);
		return r.result == vk::Result::eSuccess ? r.value : vk::ImageView {};
	}
	void MvCheckDestroy() {
		auto& d = g.device;
		for (auto* v: {&mvc_small_view[0], &mvc_small_view[1], &mvc_mask_view, &mvc_motion_view, &mvc_depth_view, &mvc_corr_view}) {
			if (*v) d.destroyImageView(*v);
			*v = nullptr;
		}
		if (mvc_pool) d.destroyDescriptorPool(mvc_pool);
		if (mvc_pipeline) d.destroyPipeline(mvc_pipeline);
		if (mvc_layout) d.destroyPipelineLayout(mvc_layout);
		if (mvc_set_layout) d.destroyDescriptorSetLayout(mvc_set_layout);
		if (mvc_module) d.destroyShaderModule(mvc_module);
		if (mvc_sampler) d.destroySampler(mvc_sampler);
		mvc_pool       = nullptr;
		mvc_set[0]     = nullptr;
		mvc_set[1]     = nullptr;
		mvc_pipeline   = nullptr;
		mvc_layout     = nullptr;
		mvc_set_layout = nullptr;
		mvc_module     = nullptr;
		mvc_sampler    = nullptr;
		DestroyImage(mvc_small[0]);
		DestroyImage(mvc_small[1]);
		DestroyImage(mvc_mask);
		DestroyImage(mvc_corr);
		mvc_seq[0] = mvc_seq[1] = 0;
		mvc_ready             = false;
	}
	// After depth and motion exist (motion with storage usage), for real frames of `real_format`.
	bool MvCheckCreate(vk::Format real_format, vk::Extent2D cap) {
		const auto small_usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
		if (!MakeImage(mvc_small[0], real_format, cap, small_usage) || !MakeImage(mvc_small[1], real_format, cap, small_usage) ||
		    !MakeImage(mvc_mask, vk::Format::eR8Unorm, cap, vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled) ||
		    !MakeImage(mvc_corr, vk::Format::eR16G16Sfloat, cap, vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled)) {
			return false;
		}
		mvc_small_view[0] = MakeView(mvc_small[0].image.image, real_format);
		mvc_small_view[1] = MakeView(mvc_small[1].image.image, real_format);
		mvc_mask_view     = MakeView(mvc_mask.image.image, vk::Format::eR8Unorm);
		mvc_motion_view   = MakeView(motion.image.image, vk::Format::eR16G16Sfloat);
		mvc_depth_view    = MakeView(depth.image.image, vk::Format::eR32Sfloat);
		mvc_corr_view     = MakeView(mvc_corr.image.image, vk::Format::eR16G16Sfloat);
		if (!mvc_small_view[0] || !mvc_small_view[1] || !mvc_mask_view || !mvc_motion_view || !mvc_depth_view || !mvc_corr_view) {
			return false;
		}
		vk::SamplerCreateInfo si {};
		si.magFilter    = vk::Filter::eNearest;
		si.minFilter    = vk::Filter::eNearest;
		si.addressModeU = vk::SamplerAddressMode::eClampToEdge;
		si.addressModeV = vk::SamplerAddressMode::eClampToEdge;
		si.addressModeW = vk::SamplerAddressMode::eClampToEdge;
		const auto sampler = g.device.createSampler(si);
		if (sampler.result != vk::Result::eSuccess) return false;
		mvc_sampler = sampler.value;
		vk::ShaderModuleCreateInfo mi {};
		mi.codeSize       = sizeof(kFgMvCheckSpv);
		mi.pCode          = kFgMvCheckSpv;
		const auto module = g.device.createShaderModule(mi);
		if (module.result != vk::Result::eSuccess) return false;
		mvc_module = module.value;
		// 0-4 and 7 sampled (current, previous, motion, mask, depth, offsets); 5, 6 and 8 written (motion, mask, offsets).
		std::array<vk::DescriptorSetLayoutBinding, 9> bindings {};
		for (uint32_t i = 0; i < bindings.size(); i++) {
			bindings[i].binding         = i;
			bindings[i].descriptorType  = (i < 5 || i == 7) ? vk::DescriptorType::eCombinedImageSampler : vk::DescriptorType::eStorageImage;
			bindings[i].descriptorCount = 1;
			bindings[i].stageFlags      = vk::ShaderStageFlagBits::eCompute;
		}
		vk::DescriptorSetLayoutCreateInfo li {};
		li.bindingCount = static_cast<uint32_t>(bindings.size());
		li.pBindings    = bindings.data();
		const auto set_layout = g.device.createDescriptorSetLayout(li);
		if (set_layout.result != vk::Result::eSuccess) return false;
		mvc_set_layout = set_layout.value;
		vk::PushConstantRange pr {};
		pr.stageFlags = vk::ShaderStageFlagBits::eCompute;
		pr.size       = sizeof(MvcPush);
		vk::PipelineLayoutCreateInfo pli {};
		pli.setLayoutCount         = 1;
		pli.pSetLayouts            = &mvc_set_layout;
		pli.pushConstantRangeCount = 1;
		pli.pPushConstantRanges    = &pr;
		const auto layout = g.device.createPipelineLayout(pli);
		if (layout.result != vk::Result::eSuccess) return false;
		mvc_layout = layout.value;
		vk::ComputePipelineCreateInfo ci {};
		ci.stage.stage  = vk::ShaderStageFlagBits::eCompute;
		ci.stage.module = mvc_module;
		ci.stage.pName  = "main";
		ci.layout       = mvc_layout;
		if (g.device.createComputePipelines(nullptr, 1, &ci, nullptr, &mvc_pipeline) != vk::Result::eSuccess) return false;
		const std::array<vk::DescriptorPoolSize, 2> sizes {vk::DescriptorPoolSize {vk::DescriptorType::eCombinedImageSampler, 12},
		                                                   vk::DescriptorPoolSize {vk::DescriptorType::eStorageImage, 6}};
		vk::DescriptorPoolCreateInfo pi {};
		pi.maxSets       = 2;
		pi.poolSizeCount = static_cast<uint32_t>(sizes.size());
		pi.pPoolSizes    = sizes.data();
		const auto pool  = g.device.createDescriptorPool(pi);
		if (pool.result != vk::Result::eSuccess) return false;
		mvc_pool = pool.value;
		const std::array<vk::DescriptorSetLayout, 2> layouts {mvc_set_layout, mvc_set_layout};
		vk::DescriptorSetAllocateInfo ai {};
		ai.descriptorPool     = mvc_pool;
		ai.descriptorSetCount = 2;
		ai.pSetLayouts        = layouts.data();
		if (g.device.allocateDescriptorSets(&ai, mvc_set) != vk::Result::eSuccess) return false;
		for (int k = 0; k < 2; k++) {
			const std::array<vk::DescriptorImageInfo, 9> images {
			    vk::DescriptorImageInfo {mvc_sampler, mvc_small_view[k], vk::ImageLayout::eShaderReadOnlyOptimal},
			    vk::DescriptorImageInfo {mvc_sampler, mvc_small_view[1 - k], vk::ImageLayout::eShaderReadOnlyOptimal},
			    vk::DescriptorImageInfo {mvc_sampler, mvc_motion_view, vk::ImageLayout::eGeneral},
			    vk::DescriptorImageInfo {mvc_sampler, mvc_mask_view, vk::ImageLayout::eGeneral},
			    vk::DescriptorImageInfo {mvc_sampler, mvc_depth_view, vk::ImageLayout::eShaderReadOnlyOptimal},
			    vk::DescriptorImageInfo {nullptr, mvc_motion_view, vk::ImageLayout::eGeneral},
			    vk::DescriptorImageInfo {nullptr, mvc_mask_view, vk::ImageLayout::eGeneral},
			    vk::DescriptorImageInfo {mvc_sampler, mvc_corr_view, vk::ImageLayout::eGeneral},
			    vk::DescriptorImageInfo {nullptr, mvc_corr_view, vk::ImageLayout::eGeneral}};
			std::array<vk::WriteDescriptorSet, 9> writes {};
			for (uint32_t i = 0; i < writes.size(); i++) {
				writes[i].dstSet          = mvc_set[k];
				writes[i].dstBinding      = i;
				writes[i].descriptorCount = 1;
				writes[i].descriptorType  = bindings[i].descriptorType;
				writes[i].pImageInfo      = &images[i];
			}
			g.device.updateDescriptorSets(static_cast<uint32_t>(writes.size()), writes.data(), 0, nullptr);
		}
		mvc_ready = true;
		return true;
	}
	bool MvCheckPrevValid(const NativeUpscaler::FgFrame& f) const {
		const int k = mvc_parity;
		return mvc_ready && !f.reset && !reset && mvc_seq[1 - k] != 0 && mvc_seq[1 - k] + 1 == f.seq;
	}
	// Runs after CopyInputs/Begin already blitted `source` -> `mvc_small[mvc_parity]` and transitioned
	// `mvc_small`, `motion`, `mvc_mask`, `mvc_corr` in the shared post-transfer barrier batch.
	void MvCheckDispatch(vk::CommandBuffer command, const NativeUpscaler::FgFrame& f, bool prev_valid) {
		if (!mvc_ready) return;
		using S = vk::PipelineStageFlagBits2;
		using A = vk::AccessFlagBits2;
		using L = vk::ImageLayout;
		const int k = mvc_parity;
		if (prev_valid) {
			command.bindPipeline(vk::PipelineBindPoint::eCompute, mvc_pipeline);
			command.bindDescriptorSets(vk::PipelineBindPoint::eCompute, mvc_layout, 0, 1, &mvc_set[k], 0, nullptr);
			MvcPush pc {};
			pc.mv_scale[0] = f.mv_scale[0];
			pc.mv_scale[1] = f.mv_scale[1];
			pc.size[0]     = static_cast<int32_t>(f.depth.width);
			pc.size[1]     = static_cast<int32_t>(f.depth.height);
			// Tuned offline on Demon's Souls frame-generation dumps (fg_dump_view.py; fast pans with motion blur, a followed
			// character, slow walking): HUD and the followed character zeroed, ~0.2% of the background touched in fast pans.
			pc.min_px       = 1.5f; // guide pixels
			pc.ratio        = 0.2f;
			pc.floor_err    = 0.02f;
			pc.k_zero       = 0.3f;
			pc.frac         = 0.5f;
			pc.depth_tol    = 0.15f;
			pc.prev_valid   = 1;
			pc.refine_floor = 0.01f;
			pc.refine_ratio = 0.35f;
			pc.refine_cost  = 0.001f;
			pc.refine_range = 6;
			pc.con_min      = 0.01f;
			pc.k_mv         = 0.8f;
			pc.refine_k     = 1.2f;
			pc.refine_max   = 24.0f;
			static const int32_t depth_boundary = [] {
				const char* v = std::getenv("KYTY_FRAMEGEN_MV_DEPTH_BOUNDARY");
				return v != nullptr && v[0] == '1' ? 1 : 0;
			}();
			static const int32_t no_zero = [] {
				const char* v = std::getenv("KYTY_FRAMEGEN_MV_NO_ZERO");
				return v != nullptr && v[0] == '1' ? 1 : 0;
			}();
			pc.depth_boundary = depth_boundary;
			pc.no_zero        = no_zero;
			const uint32_t gx = (f.depth.width + 7u) / 8u, gy = (f.depth.height + 7u) / 8u;
			pc.pass = 0;
			command.pushConstants(mvc_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), &pc);
			command.dispatch(gx, gy, 1);
			const std::array<vk::ImageMemoryBarrier2, 2> mid {
			    MakeImageBarrier(mvc_mask.image.image, L::eGeneral, L::eGeneral, S::eComputeShader, A::eShaderWrite, S::eComputeShader,
			                     A::eShaderRead),
			    MakeImageBarrier(mvc_corr.image.image, L::eGeneral, L::eGeneral, S::eComputeShader, A::eShaderWrite, S::eComputeShader,
			                     A::eShaderRead)};
			BatchBarriers(command, mid.data(), static_cast<uint32_t>(mid.size()));
			pc.pass = 1;
			command.pushConstants(mvc_layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(pc), &pc);
			command.dispatch(gx, gy, 1);
			Barrier(command, motion.image.image, L::eGeneral, L::eShaderReadOnlyOptimal, S::eComputeShader,
			        A::eShaderWrite | A::eShaderRead, S::eComputeShader, A::eShaderRead);
		}
		mvc_seq[k] = f.seq;
		mvc_parity = 1 - k;
	}

#define KYTY_FG_CHECK(call)                                                                                  \
	do {                                                                                                     \
		if (const FfxErrorCode kyty_fg_error = (call); kyty_fg_error != FFX_OK) {                            \
			Report("%s failed (0x%x); off\n", #call, static_cast<unsigned>(kyty_fg_error));                 \
			failed = true;                                                                                   \
			return false;                                                                                    \
		}                                                                                                    \
	} while (false)

	// FidelityFX contexts and Kyty's images for this display size, format and render size.
	bool EnsureResources(const Target& real, vk::Extent2D render, bool fixed_history = false) {
		if (linear_source != real.linear) {
			linear_source = real.linear;
			reset = true;
			fi_reset_pending = true;
		}
		if (created && !native_pipeline && (!external_history || fixed_history) && display == real.extent && format == real.format && hdr == hdr_wanted &&
		    render.width <= max_render.width && render.height <= max_render.height) {
			return true;
		}
		const vk::Extent2D cap = render;
		Destroy(false);
		auto read = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst;
		if (DumpWanted()) read |= vk::ImageUsageFlagBits::eTransferSrc;
		static const uint32_t flow_divisor = [] {
			const char* v = std::getenv("KYTY_FRAMEGEN_OPTICAL_FLOW_DIVISOR");
			return v != nullptr && std::strcmp(v, "4") == 0 ? 4u : 2u;
		}();
		const auto grid = NativeUpscaler::FgQuality::OpticalFlow(real.extent.width, real.extent.height, flow_divisor);
		if (!MakeImage(depth, vk::Format::eR32Sfloat, cap, read) ||
		    !MakeImage(motion, vk::Format::eR16G16Sfloat, cap, read | vk::ImageUsageFlagBits::eStorage)) {
			Report("image allocation failed; off\n");
			failed = true;
			return false;
		}
		if (!sdk) sdk.reset(new (std::nothrow) SdkContexts);
		if (!sdk) {
			failed = true;
			return false;
		}
		flow_extent = {grid.width, grid.height};
		if (!scratch) {
			device_context.vkDevice         = static_cast<VkDevice>(g.device);
			device_context.vkPhysicalDevice = static_cast<VkPhysicalDevice>(g.physical_device);
			device_context.vkDeviceProcAddr = VULKAN_HPP_DEFAULT_DISPATCHER.vkGetDeviceProcAddr;
			const size_t size = (ffxGetScratchMemorySizeVK(device_context.vkPhysicalDevice, 3) + 63u) & ~size_t {63};
			scratch.reset(static_cast<uint8_t*>(std::aligned_alloc(64, size)));
			if (!scratch) {
				failed = true;
				return false;
			}
			std::memset(scratch.get(), 0, size);
			KYTY_FG_CHECK(ffxGetInterfaceVK(&backend, ffxGetDeviceVK(&device_context), scratch.get(), size, 3));
		}
		auto&                            b = backend;
		FfxOpticalflowContextDescription flow {};
		flow.backendInterface = b;
		flow.resolution       = {flow_extent.width, flow_extent.height};
		KYTY_FG_CHECK(ffxOpticalflowContextCreate(&sdk->optical_flow, &flow));
		flow_created = true;
		FfxFrameInterpolationContextDescription description {};
		// The title's depth convention, from its profile (Yotei: inverted, finite; Demon's Souls: inverted, infinite).
		// Optional override KYTY_FRAMEGEN_DEPTH_INFINITE=0|1 for controlled disocclusion A/B testing.
		const uint32_t depth_flags = NativeUpscaler::FgDepthFlags();
		static const int depth_inf_override = [] {
			const char* v = std::getenv("KYTY_FRAMEGEN_DEPTH_INFINITE");
			return v == nullptr || v[0] == '\0' ? -1 : (v[0] == '1' ? 1 : 0);
		}();
		const bool depth_infinite = depth_inf_override >= 0 ? (depth_inf_override == 1) : ((depth_flags & 2u) != 0);
		description.flags = ((depth_flags & 1u) != 0 ? FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INVERTED : 0u) |
		                    (depth_infinite ? FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INFINITE : 0u) |
		                    (hdr_wanted ? FFX_FRAMEINTERPOLATION_ENABLE_HDR_COLOR_INPUT : 0u);
		// In fixed 2x mode the previous HUD-less image is already the
		// SDK's exact history. Alternate the two slots instead of copying
		// the current one into a third-party history texture every frame.
		if (NativeUpscaler::FgHasHudless() && (real.format == vk::Format::eA2B10G10R10UnormPack32 || real.format == vk::Format::eR8G8B8A8Unorm) &&
		    !MakeImage(Hudless(), real.format, real.extent,
		               vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eSampled)) {
			Report("HUD-less image unavailable\n");
			DestroyImage(Hudless());
		}
		if ((Dynamic() || fixed_history) && Hudless().image.image != nullptr && !MakeImage(PreviousHudless(), real.format, real.extent,
		    vk::ImageUsageFlagBits::eTransferDst | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eSampled)) DestroyImage(PreviousHudless());
		external_history = fixed_history && Hudless().image.image != nullptr && PreviousHudless().image.image != nullptr;
		if (fixed_history && !external_history) {
			Report("required HUD-less history unavailable; off\n");
			failed = true;
			return false;
		}
		if (external_history) description.flags |= KYTY_FI_EXTERNAL_HISTORY;
		if (TimingWanted()) std::fprintf(stderr, "[frame generation] history=%s\n", external_history ? "native" : "SDK");
		description.maxRenderSize                     = {cap.width, cap.height};
		description.displaySize                       = {real.extent.width, real.extent.height};
		description.backBufferFormat                  = ffxGetSurfaceFormatVK(static_cast<VkFormat>(real.format));
		description.previousInterpolationSourceFormat = description.backBufferFormat;
		description.backendInterface                  = b;
		KYTY_FG_CHECK(ffxFrameInterpolationContextCreate(&sdk->interpolation, &description));
		interpolation_created = true;
		KYTY_FG_CHECK(b.fpCreateBackendContext(&b, FFX_EFFECT_SHAREDRESOURCES, nullptr, &shared));
		shared_created = true;
		FfxOpticalflowSharedResourceDescriptions flow_resources {};
		KYTY_FG_CHECK(ffxOpticalflowGetSharedResourceDescriptions(&sdk->optical_flow, &flow_resources));
		const auto& vectors = flow_resources.opticalFlowVector.resourceDescription;
		if (vectors.width != grid.vectors_w || vectors.height != grid.vectors_h) {
			Report("unexpected optical flow vector dimensions\n");
			failed = true;
			return false;
		}
		KYTY_FG_CHECK(b.fpCreateResource(&b, &flow_resources.opticalFlowVector, shared, &flow_vectors));
		KYTY_FG_CHECK(b.fpCreateResource(&b, &flow_resources.opticalFlowSCD, shared, &scene_change));
		FfxFrameInterpolationSharedResourceDescriptions resources {};
		KYTY_FG_CHECK(ffxFrameInterpolationGetSharedResourceDescriptions(&sdk->interpolation, &resources));
		KYTY_FG_CHECK(b.fpCreateResource(&b, &resources.dilatedDepth, shared, &dilated_depth));
		KYTY_FG_CHECK(b.fpCreateResource(&b, &resources.dilatedMotionVectors, shared, &dilated_motion));
		KYTY_FG_CHECK(b.fpCreateResource(&b, &resources.reconstructedPrevNearestDepth, shared, &previous_depth));
		if (MvCheckWanted() && !MvCheckCreate(real.format, cap)) {
			Report("motion-vector check unavailable (its resources could not be created)\n");
			MvCheckDestroy();
		}
		created    = true;
		display    = real.extent;
		format     = real.format;
		hdr        = hdr_wanted;
		max_render = cap;
		reset      = true;
		const uint64_t bytes = MeasuredBytes();
		Report("FSR 3.1 frame interpolation %ux%u, depth and motion up to %ux%u, optical flow %ux%u, history %s, %llu MiB allocated "
		       "(FidelityFX SDK 1.1.4)\n",
		       display.width, display.height, cap.width, cap.height, flow_extent.width, flow_extent.height,
		       external_history ? "alternating HUD-less" : "SDK copy", static_cast<unsigned long long>(bytes >> 20u));
		// The live session proves the interpolation height against this (no silent downgrade) and logs the real bytes.
		NativeUpscaler::FgNotePresenterMemory(display.width, display.height, bytes);
		return true;
	}

	// What this generator really holds: FidelityFX's own accounting of its three effect contexts (the driver's
	// requirement of each resource it allocated) and the driver's requirement of each of Kyty's images.
	uint64_t MeasuredBytes() {
		uint64_t total = 0;
		FfxEffectMemoryUsage usage {};
		if (interpolation_created && ffxFrameInterpolationContextGetGpuMemoryUsage(&sdk->interpolation, &usage) == FFX_OK) {
			total += usage.totalUsageInBytes;
		}
		usage = {};
		if (flow_created && ffxOpticalflowContextGetGpuMemoryUsage(&sdk->optical_flow, &usage) == FFX_OK) total += usage.totalUsageInBytes;
		usage = {};
		if (shared_created && backend.fpGetEffectGpuMemoryUsage != nullptr &&
		    backend.fpGetEffectGpuMemoryUsage(&backend, shared, &usage) == FFX_OK) {
			total += usage.totalUsageInBytes;
		}
		for (const OwnedImage* i: {&native_depth[0], &native_depth[1], &native_cut, &depth, &motion, &hudless_images[0], &hudless_images[1], &hudless_full, &working_current,
		                           &working_previous, &working_output, &mvc_small[0], &mvc_small[1], &mvc_mask, &mvc_corr}) {
			if (i->image.image != nullptr) total += g.device.getImageMemoryRequirements(i->image.image).size;
		}
		return total;
	}

	bool Begin(vk::CommandBuffer command, const Target& source_frame, bool working) {
		native_prepared = false;
		if (pending_set >= 0 || failed || !Supported(source_frame.format) || source_frame.extent.width < 64 || source_frame.extent.height < 64) {
			reset = true;
			return false;
		}

		NativeUpscaler::FgFrame f {};
		if (!NativeUpscaler::FgTake(last_seq, &f, source_frame.guides)) {
			reset = true; // a flip without this frame's guides: the history no longer follows the frames
			return false;
		}
		if (!History::Continuous(frame, f) || frame.mv_scale[0] != f.mv_scale[0] || frame.mv_scale[1] != f.mv_scale[1]) reset = true;
		previous_jitter[0] = frame.jitter[0];
		previous_jitter[1] = frame.jitter[1];
		last_seq = f.seq;
		frame    = f;
		// The interpolator and its images are sized once, for the largest plane in this guide allocation.
		const vk::Extent2D render {std::max(f.capacity_w, f.depth.width), std::max(f.capacity_h, f.depth.height)};
		Target real = source_frame;
		// A flip without usable guides does not need a working-resolution copy of its color.
		// Fixed 2x with strict HUD-less pairs (the live GTA routes), at a working height or at full output: the previous
		// HUD-less image is exactly FSR's history, so two images alternate and the SDK's per-frame history copy (and its
		// display-sized texture) is not made.
		const bool strict = NativeUpscaler::FgRequiresHudless();
		const auto lines = WorkingHeight();
		if (strict && NativeWanted() && !NativeUpscaler::FgQuality::Full(lines)) {
			std::fprintf(stderr, "[frame generation] unsupported native-motion height %u, real frame only\n", lines);
			NativeUpscaler::FgRelease(f.set);
			failed = true;
			return false;
		}
		if (strict && (!NativeUpscaler::FgQuality::MatchesSource(source_frame.extent.width, source_frame.extent.height, lines) ||
		               !f.hudless_ok || f.hudless.height != lines || f.hudless.width != lines * 16u / 9u ||
		               render.width > f.hudless.width || render.height > f.hudless.height)) {
			NativeUpscaler::FgRelease(f.set);
			reset = true;
			return false;
		}
		if (f.depth.width != f.motion.width || f.depth.height != f.motion.height || !History::Valid(f) ||
		    (NativeWanted() && (std::abs(f.jitter[0]) > 2.0f || std::abs(f.jitter[1]) > 2.0f))) {
			NativeUpscaler::FgRelease(f.set);
			reset = true;
			return false;
		}
		bool imported = EnsureBuffer(f);
		if (!imported && NativeWanted() && !native_disabled && !failed) {
			native_disabled = true;
			std::fprintf(stderr, "[frame generation] native-motion DMA import failed, retrying transfer-only FSR3\n");
			imported = EnsureBuffer(f);
		}
		if (!imported && strict) failed = true;
		if (!imported || !History::Fits(f.depth, buffer_size) || !History::Fits(f.motion, buffer_size) ||
		    (f.hudless_ok && !History::Fits(f.hudless, buffer_size)) || (strict && f.seq != source_frame.guides)) {
			NativeUpscaler::FgRelease(f.set);
			reset = true;
			return false;
		}
		if (NativeWanted() && !native_disabled) {
			const auto& limits = g.physical_device_properties.limits;
			const char* reason = nullptr;
			if (hdr_wanted) reason = "HDR/PQ unvalidated";
			else if (Dynamic()) reason = "requires fixed 2x pairs";
			else if (strict && !f.hudless_ok) reason = "requires the HUD-less image";
			else if (DumpWanted()) reason = "SDK diagnostic dump";
			else if (real.format != vk::Format::eR8G8B8A8Unorm && real.format != vk::Format::eA2B10G10R10UnormPack32)
				reason = "unsupported SDR format";
			else if (History::Bytes(f.motion) > limits.maxStorageBufferRange ||
			         f.motion.offset % limits.minStorageBufferOffsetAlignment != 0) reason = "motion range/alignment";
			else if (NativePrepare(command, real, render)) {
				pending_set = f.set;
				return true;
			} else {
				native_disabled = true;
				reason = "pipeline or resource creation failed";
			}
			if (!created || native_pipeline || hdr != hdr_wanted)
				std::fprintf(stderr, "[frame generation] native-motion unavailable (%s), using FSR3\n", reason);
		}
		// In strict HUD-less working mode (e.g. 4K real -> 1440p FG), HUD-less is already natively at working
		// resolution and only INPAINTING reads the real composite (via bilinear UV in LoadPresentBackbuffer).
		// Skip allocating and blitting working_current completely.
		const bool direct_work = working && strict && !Dynamic() && !DumpWanted();
		if (direct_work) {
			real.extent = {static_cast<uint32_t>(static_cast<uint64_t>(source_frame.extent.width) * lines / source_frame.extent.height), lines};
		}
		if ((working && !direct_work && !WorkingTarget(source_frame, working_current, &real)) || real.extent.width < 64 ||
		    !EnsureResources(real, render, strict)) {
			if (strict) failed = true;
			NativeUpscaler::FgRelease(f.set);
			reset = true;
			return false;
		}
		direct_working_real = direct_work;
		pending_set = f.set;
		if (working || external_history) {
			// (Full output and direct strict working: the same copies without a real->working_current blit.)
			CopyInputs(command, real, f, (working && !direct_work) ? &source_frame : nullptr);
			return true;
		}

		// The native GPU wrote the guides through its own mappings; its EOP passed before this flip.
		using S = vk::PipelineStageFlagBits2;
		using A = vk::AccessFlagBits2;
		using L = vk::ImageLayout;
		hudless_valid = f.hudless_ok && Hudless().image.image != nullptr && f.hudless.width == real.extent.width &&
		                f.hudless.height == real.extent.height;
		const bool mvc_run = MvCheckPrevValid(f);
		vk::BufferMemoryBarrier2 bb {};
		bb.srcStageMask        = S::eTransfer | S::eComputeShader;
		bb.srcAccessMask       = A::eMemoryWrite;
		bb.dstStageMask        = S::eTransfer;
		bb.dstAccessMask       = A::eTransferRead;
		bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bb.buffer              = buffer;
		bb.offset              = 0;
		bb.size                = VK_WHOLE_SIZE;
		std::array<vk::ImageMemoryBarrier2, 4> pre {};
		uint32_t pre_n = 0;
		for (auto* i: {&depth, &motion}) {
			pre[pre_n++] = MakeImageBarrier(i->image.image, L::eUndefined, L::eTransferDstOptimal, S::eComputeShader | S::eTransfer,
			                                A::eShaderRead | A::eTransferRead, S::eTransfer, A::eTransferWrite);
		}
		if (hudless_valid) {
			pre[pre_n++] = MakeImageBarrier(Hudless().image.image, L::eUndefined, L::eTransferDstOptimal, S::eComputeShader | S::eTransfer,
			                                A::eShaderRead | A::eTransferRead, S::eTransfer, A::eTransferWrite);
		}
		if (mvc_ready) {
			pre[pre_n++] = MakeImageBarrier(mvc_small[mvc_parity].image.image, L::eUndefined, L::eTransferDstOptimal, S::eComputeShader,
			                                A::eShaderRead, S::eTransfer, A::eTransferWrite);
		}
		BatchBarriers(command, pre.data(), pre_n, &bb, 1);
		CopyGuide(command, depth, f.depth);
		CopyGuide(command, motion, f.motion);
		DumpRawMotion(command, f);
		if (hudless_valid) {
			CopyGuide(command, Hudless(), f.hudless);
			if (mvc_ready) {
				Barrier(command, Hudless().image.image, L::eTransferDstOptimal, L::eTransferSrcOptimal, S::eTransfer, A::eTransferWrite,
				        S::eTransfer, A::eTransferRead);
			}
		}
		if (mvc_ready) {
			const Target source = hudless_valid ? Target {Hudless().image.image, real.format, real.extent, real.usage, real.guides, real.linear} : real;
			Blit(command, source.image, real.extent, mvc_small[mvc_parity].image.image, {f.depth.width, f.depth.height});
		}
		std::array<vk::ImageMemoryBarrier2, 6> post {};
		uint32_t post_n = 0;
		post[post_n++] = MakeImageBarrier(depth.image.image, L::eTransferDstOptimal, L::eShaderReadOnlyOptimal, S::eTransfer,
		                                  A::eTransferWrite, S::eComputeShader, A::eShaderRead);
		depth.layout = L::eShaderReadOnlyOptimal;
		post[post_n++] = MakeImageBarrier(motion.image.image, L::eTransferDstOptimal,
		                                  mvc_run ? L::eGeneral : L::eShaderReadOnlyOptimal, S::eTransfer, A::eTransferWrite,
		                                  S::eComputeShader, mvc_run ? (A::eShaderRead | A::eShaderWrite) : A::eShaderRead);
		motion.layout = L::eShaderReadOnlyOptimal;
		if (hudless_valid) {
			post[post_n++] = MakeImageBarrier(Hudless().image.image, mvc_ready ? L::eTransferSrcOptimal : L::eTransferDstOptimal,
			                                  L::eShaderReadOnlyOptimal, S::eTransfer,
			                                  mvc_ready ? A::eTransferRead : A::eTransferWrite, S::eComputeShader, A::eShaderRead);
			Hudless().layout = L::eShaderReadOnlyOptimal;
		}
		if (mvc_ready) {
			post[post_n++] = MakeImageBarrier(mvc_small[mvc_parity].image.image, L::eTransferDstOptimal, L::eShaderReadOnlyOptimal,
			                                  S::eTransfer, A::eTransferWrite, S::eComputeShader, A::eShaderRead);
			if (mvc_run) {
				post[post_n++] = MakeImageBarrier(mvc_mask.image.image, L::eUndefined, L::eGeneral, S::eComputeShader, A::eShaderRead,
				                                  S::eComputeShader, A::eShaderWrite);
				post[post_n++] = MakeImageBarrier(mvc_corr.image.image, L::eUndefined, L::eGeneral, S::eComputeShader, A::eShaderRead,
				                                  S::eComputeShader, A::eShaderWrite);
			}
		}
		BatchBarriers(command, post.data(), post_n);
		TsMark(command, 1);
		MvCheckDispatch(command, f, mvc_run);
		TsMark(command, 2);
		return true;
	}

	// The native side's value (the same KYTY_FRAMEGEN_WORKING_HEIGHT parse; live FG: the render height FG allocated at),
	// so the generated-frame size always matches the HUD-less slots the native side wrote.
	static uint32_t WorkingHeight() { return NativeUpscaler::FgPresenterWorkingHeight(); }
	bool UsesWorking(const Target& real) const { return WorkingHeight() != 0 && real.extent.height > WorkingHeight(); }
	vk::Extent2D OutputExtent(vk::Extent2D real) const {
		const uint32_t wh = WorkingHeight();
		if (wh == 0 || real.height <= wh || dump.on) return real;
		return {static_cast<uint32_t>(static_cast<uint64_t>(real.width) * wh / real.height), wh};
	}
	bool WorkingImage(OwnedImage& i, vk::Format f, vk::Extent2D e, bool storage = false) {
		if (i.image.image != nullptr && i.info.extent.width == e.width && i.info.extent.height == e.height && i.info.format == static_cast<VkFormat>(f)) return true;
		if (i.image.image != nullptr) { WaitIdle(); DestroyImage(i); }
		return MakeImage(i, f, e, vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
			vk::ImageUsageFlagBits::eSampled | (storage ? vk::ImageUsageFlagBits::eStorage : vk::ImageUsageFlags {}));
	}
	void Blit(vk::CommandBuffer command, vk::Image src, vk::Extent2D se, vk::Image dst, vk::Extent2D de) {
		vk::ImageBlit b {};
		b.srcSubresource = b.dstSubresource = vk::ImageSubresourceLayers {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
		b.srcOffsets[1] = vk::Offset3D {static_cast<int32_t>(se.width), static_cast<int32_t>(se.height), 1};
		b.dstOffsets[1] = vk::Offset3D {static_cast<int32_t>(de.width), static_cast<int32_t>(de.height), 1};
		command.blitImage(src, vk::ImageLayout::eTransferSrcOptimal, dst, vk::ImageLayout::eTransferDstOptimal, b, vk::Filter::eLinear);
	}
	bool WorkingTarget(const Target& src, OwnedImage& dst, Target* result) {
		const vk::Extent2D e {static_cast<uint32_t>(static_cast<uint64_t>(src.extent.width) * WorkingHeight() / src.extent.height), WorkingHeight()};
		if (!WorkingImage(dst, src.format, e)) return false;
		*result = {dst.image.image, src.format, e, dst.image.usage, src.guides, src.linear};
		return true;
	}

	bool Downsample(vk::CommandBuffer command, const Target& src, OwnedImage& dst, vk::ImageLayout source_layout,
	                vk::ImageLayout result_layout, Target* result) {
		if (!WorkingTarget(src, dst, result)) return false;
		using S = vk::PipelineStageFlagBits2; using A = vk::AccessFlagBits2; using L = vk::ImageLayout;
		std::array<vk::ImageMemoryBarrier2, 2> pre {};
		uint32_t pre_n = 0;
		if (source_layout != L::eTransferSrcOptimal) {
			pre[pre_n++] = MakeImageBarrier(src.image, source_layout, L::eTransferSrcOptimal, S::eComputeShader | S::eTransfer,
			                                A::eShaderRead | A::eTransferRead | A::eMemoryWrite, S::eTransfer, A::eTransferRead);
		}
		pre[pre_n++] = MakeImageBarrier(dst.image.image, L::eUndefined, L::eTransferDstOptimal, S::eComputeShader | S::eTransfer,
		                                A::eShaderRead | A::eTransferRead, S::eTransfer, A::eTransferWrite);
		BatchBarriers(command, pre.data(), pre_n);
		Blit(command, src.image, src.extent, dst.image.image, result->extent);
		std::array<vk::ImageMemoryBarrier2, 2> post {};
		uint32_t post_n = 0;
		post[post_n++] = MakeImageBarrier(dst.image.image, L::eTransferDstOptimal, result_layout, S::eTransfer, A::eTransferWrite,
		                                  result_layout == L::eTransferSrcOptimal ? S::eTransfer : S::eComputeShader,
		                                  result_layout == L::eTransferSrcOptimal ? A::eTransferRead : A::eShaderRead);
		dst.layout = result_layout;
		if (source_layout != L::eTransferSrcOptimal) {
			post[post_n++] = MakeImageBarrier(src.image, L::eTransferSrcOptimal, source_layout, S::eTransfer, A::eTransferRead,
			                                  S::eComputeShader, A::eShaderRead);
		}
		BatchBarriers(command, post.data(), post_n);
		return true;
	}

	// The guides into Kyty's images and the half-size copy of `real` (TRANSFER_SRC_OPTIMAL) for optical flow.
	bool WorkingRecord(vk::CommandBuffer command, const Target& real, const Target& output, bool fixed, float phase = 0.5f) {
	auto& i = *this;
	if (fixed && i.direct_working_real && output.extent == i.display) {
		// Direct strict HUD-less working mode: `real` is already eShaderReadOnlyOptimal at full resolution
		// and LoadPresentBackbuffer samples it via hardware bilinear UV; zero working_current copy.
		const bool ok = i.Record(command, real, output);
		TsMark(command, 7);
		return ok;
	}
	const vk::Extent2D e {i.working_current.info.extent.width, i.working_current.info.extent.height};
	using S = vk::PipelineStageFlagBits2; using A = vk::AccessFlagBits2; using L = vk::ImageLayout;
	// Direct working-resolution output: caller already allocated `output` at working extent (in eGeneral).
	// Skips `working_output` allocation and the redundant intermediate 1440p->4K blit; Swapchain blits directly.
	if (output.extent.width == e.width && output.extent.height == e.height) {
		if (i.working_current.layout != L::eShaderReadOnlyOptimal) {
			Barrier(command, i.working_current.image.image, i.working_current.layout, L::eShaderReadOnlyOptimal,
			        S::eTransfer | S::eComputeShader, A::eTransferRead | A::eTransferWrite | A::eShaderRead,
			        S::eComputeShader, A::eShaderRead);
			i.working_current.layout = L::eShaderReadOnlyOptimal;
		}
		const Target cur {i.working_current.image.image, real.format, e, i.working_current.image.usage, real.guides, real.linear};
		const bool ok = fixed ? i.Record(command, cur, output) : i.Generate(command, cur, output, phase);
		TsMark(command, 7);
		return ok;
	}
	if (!i.WorkingImage(i.working_output, output.format, e, true)) return false;
	const std::array<vk::ImageMemoryBarrier2, 2> pre {
	    MakeImageBarrier(i.working_current.image.image, i.working_current.layout, L::eShaderReadOnlyOptimal,
	                     S::eTransfer | S::eComputeShader, A::eTransferRead | A::eTransferWrite | A::eShaderRead,
	                     S::eComputeShader, A::eShaderRead),
	    MakeImageBarrier(i.working_output.image.image, L::eUndefined, L::eGeneral,
	                     S::eTransfer | S::eComputeShader, A::eTransferRead | A::eShaderWrite,
	                     S::eComputeShader, A::eShaderWrite)};
	BatchBarriers(command, pre.data(), 2);
	i.working_current.layout = L::eShaderReadOnlyOptimal;
	const Target cur {i.working_current.image.image, real.format, e, i.working_current.image.usage, real.guides, real.linear};
	const Target out {i.working_output.image.image, output.format, e, i.working_output.image.usage};
	i.working_output.layout = L::eGeneral;
	if (!(fixed ? i.Record(command, cur, out) : i.Generate(command, cur, out, phase))) return false;
	const std::array<vk::ImageMemoryBarrier2, 2> pre_up {
	    MakeImageBarrier(i.working_output.image.image, L::eGeneral, L::eTransferSrcOptimal, S::eComputeShader, A::eShaderWrite,
	                     S::eTransfer, A::eTransferRead),
	    MakeImageBarrier(output.image, L::eUndefined, L::eTransferDstOptimal, S::eComputeShader | S::eFragmentShader,
	                     A::eShaderRead | A::eShaderWrite, S::eTransfer, A::eTransferWrite)};
	BatchBarriers(command, pre_up.data(), 2);
	i.working_output.layout = L::eTransferSrcOptimal;
	i.Blit(command, i.working_output.image.image, e, output.image, output.extent);
	Barrier(command, output.image, L::eTransferDstOptimal, L::eGeneral, S::eTransfer, A::eTransferWrite,
	        S::eComputeShader | S::eFragmentShader, A::eShaderRead);
	TsMark(command, 7);
	return true;
	}

	void CopyInputs(vk::CommandBuffer command, const Target& real, const NativeUpscaler::FgFrame& f,
	                const Target* downsample = nullptr) {
		using S = vk::PipelineStageFlagBits2; using A = vk::AccessFlagBits2; using L = vk::ImageLayout;
		hudless_previous_valid = hudless_valid;
		if (hudless_images[1].image.image != nullptr) hudless_index ^= 1u;
		hudless_valid = false;
		const bool want_hl   = f.hudless_ok && Hudless().image.image != nullptr;
		const bool direct_hl = want_hl && f.hudless.width == real.extent.width && f.hudless.height == real.extent.height;
		const bool scaled_hl = want_hl && !direct_hl && WorkingImage(hudless_full, real.format, {f.hudless.width, f.hudless.height});
		const bool mvc_run   = MvCheckPrevValid(f);
		vk::BufferMemoryBarrier2 bb {};
		bb.srcStageMask        = S::eTransfer | S::eComputeShader;
		bb.srcAccessMask       = A::eMemoryWrite;
		bb.dstStageMask        = S::eTransfer;
		bb.dstAccessMask       = A::eTransferRead;
		bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bb.buffer              = buffer;
		bb.offset              = 0;
		bb.size                = VK_WHOLE_SIZE;
		std::array<vk::ImageMemoryBarrier2, 6> pre {};
		uint32_t pre_n = 0;
		for (auto* i: {&depth, &motion}) {
			pre[pre_n++] = MakeImageBarrier(i->image.image, L::eUndefined, L::eTransferDstOptimal, S::eComputeShader | S::eTransfer,
			                                A::eShaderRead | A::eTransferRead, S::eTransfer, A::eTransferWrite);
		}
		if (direct_hl) {
			pre[pre_n++] = MakeImageBarrier(Hudless().image.image, L::eUndefined, L::eTransferDstOptimal, S::eComputeShader | S::eTransfer,
			                                A::eShaderRead | A::eTransferRead, S::eTransfer, A::eTransferWrite);
		} else if (scaled_hl) {
			pre[pre_n++] = MakeImageBarrier(hudless_full.image.image, L::eUndefined, L::eTransferDstOptimal, S::eTransfer,
			                                A::eTransferRead, S::eTransfer, A::eTransferWrite);
			pre[pre_n++] = MakeImageBarrier(Hudless().image.image, L::eUndefined, L::eTransferDstOptimal, S::eComputeShader | S::eTransfer,
			                                A::eShaderRead | A::eTransferRead, S::eTransfer, A::eTransferWrite);
		}
		if (mvc_ready) {
			pre[pre_n++] = MakeImageBarrier(mvc_small[mvc_parity].image.image, L::eUndefined, L::eTransferDstOptimal, S::eComputeShader,
			                                A::eShaderRead, S::eTransfer, A::eTransferWrite);
		}
		// Fixed FG can batch the working color with the guides. With a
		// HUD-less source, only interpolation samples the working color.
		if (downsample) {
			pre[pre_n++] = MakeImageBarrier(real.image, L::eUndefined, L::eTransferDstOptimal, S::eComputeShader | S::eTransfer,
			                                A::eShaderRead | A::eTransferRead, S::eTransfer, A::eTransferWrite);
		}
		BatchBarriers(command, pre.data(), pre_n, &bb, 1);
		if (downsample) Blit(command, downsample->image, downsample->extent, real.image, real.extent);
		CopyGuide(command, depth, f.depth);
		CopyGuide(command, motion, f.motion);
		DumpRawMotion(command, f);
		if (direct_hl) {
			// Same extent as working target (including native-downsampled fg_hudless.s): copy straight into Hudless().
			CopyGuide(command, Hudless(), f.hudless);
			if (mvc_ready) {
				Barrier(command, Hudless().image.image, L::eTransferDstOptimal, L::eTransferSrcOptimal, S::eTransfer, A::eTransferWrite,
				        S::eTransfer, A::eTransferRead);
				Hudless().layout = L::eTransferSrcOptimal;
			} else {
				Hudless().layout = L::eTransferDstOptimal;
			}
			hudless_valid = true;
		} else if (scaled_hl) {
			CopyGuide(command, hudless_full, f.hudless);
			Barrier(command, hudless_full.image.image, L::eTransferDstOptimal, L::eTransferSrcOptimal, S::eTransfer, A::eTransferWrite,
			        S::eTransfer, A::eTransferRead);
			Blit(command, hudless_full.image.image, {f.hudless.width, f.hudless.height}, Hudless().image.image, real.extent);
			if (mvc_ready) {
				const std::array<vk::ImageMemoryBarrier2, 2> post_hl {
				    MakeImageBarrier(hudless_full.image.image, L::eTransferSrcOptimal, L::eShaderReadOnlyOptimal, S::eTransfer, A::eTransferRead,
				                     S::eTransfer, A::eTransferRead),
				    MakeImageBarrier(Hudless().image.image, L::eTransferDstOptimal, L::eTransferSrcOptimal, S::eTransfer, A::eTransferWrite,
				                     S::eTransfer, A::eTransferRead)};
				BatchBarriers(command, post_hl.data(), 2);
				Hudless().layout = L::eTransferSrcOptimal;
			} else {
				Hudless().layout = L::eTransferDstOptimal;
			}
			hudless_full.layout = L::eShaderReadOnlyOptimal;
			hudless_valid       = true;
		}
		if (downsample && !hudless_valid && mvc_ready) {
			Barrier(command, real.image, L::eTransferDstOptimal, L::eTransferSrcOptimal, S::eTransfer, A::eTransferWrite,
			        S::eTransfer, A::eTransferRead);
		}
		if (mvc_ready) {
			const Target source = hudless_valid ? Target {Hudless().image.image, real.format, real.extent, Hudless().image.usage, real.guides, real.linear} : real;
			Blit(command, source.image, real.extent, mvc_small[mvc_parity].image.image, {f.depth.width, f.depth.height});
		}
		std::array<vk::ImageMemoryBarrier2, 7> post {};
		uint32_t post_n = 0;
		post[post_n++] = MakeImageBarrier(depth.image.image, L::eTransferDstOptimal, L::eShaderReadOnlyOptimal, S::eTransfer,
		                                  A::eTransferWrite, S::eComputeShader, A::eShaderRead);
		depth.layout = L::eShaderReadOnlyOptimal;
		post[post_n++] = MakeImageBarrier(motion.image.image, L::eTransferDstOptimal,
		                                  mvc_run ? L::eGeneral : L::eShaderReadOnlyOptimal, S::eTransfer, A::eTransferWrite,
		                                  S::eComputeShader, mvc_run ? (A::eShaderRead | A::eShaderWrite) : A::eShaderRead);
		motion.layout = L::eShaderReadOnlyOptimal;
		if (hudless_valid) {
			post[post_n++] = MakeImageBarrier(Hudless().image.image, Hudless().layout, L::eShaderReadOnlyOptimal, S::eTransfer,
			                                  Hudless().layout == L::eTransferSrcOptimal ? A::eTransferRead : A::eTransferWrite,
			                                  S::eComputeShader, A::eShaderRead);
			Hudless().layout = L::eShaderReadOnlyOptimal;
		}
		if (mvc_ready) {
			post[post_n++] = MakeImageBarrier(mvc_small[mvc_parity].image.image, L::eTransferDstOptimal, L::eShaderReadOnlyOptimal,
			                                  S::eTransfer, A::eTransferWrite, S::eComputeShader, A::eShaderRead);
			if (mvc_run) {
				post[post_n++] = MakeImageBarrier(mvc_mask.image.image, L::eUndefined, L::eGeneral, S::eComputeShader, A::eShaderRead,
				                                  S::eComputeShader, A::eShaderWrite);
				post[post_n++] = MakeImageBarrier(mvc_corr.image.image, L::eUndefined, L::eGeneral, S::eComputeShader, A::eShaderRead,
				                                  S::eComputeShader, A::eShaderWrite);
			}
		}
		if (downsample) {
			const bool real_as_src = !hudless_valid && mvc_ready;
			post[post_n++] = MakeImageBarrier(real.image, real_as_src ? L::eTransferSrcOptimal : L::eTransferDstOptimal,
			                                  L::eShaderReadOnlyOptimal, S::eTransfer,
			                                  real_as_src ? A::eTransferRead : A::eTransferWrite,
			                                  S::eComputeShader, A::eShaderRead);
			working_current.layout = L::eShaderReadOnlyOptimal;
		}
		BatchBarriers(command, post.data(), post_n);
		TsMark(command, 1);
		MvCheckDispatch(command, f, mvc_run);
		TsMark(command, 2);
	}

#define KYTY_FG_CHECK2(call)                                                                                 \
	do {                                                                                                     \
		if (const FfxErrorCode kyty_fg_error = (call); kyty_fg_error != FFX_OK) {                            \
			Report("%s failed (0x%x); off\n", #call, static_cast<unsigned>(kyty_fg_error));                 \
			failed = true;                                                                                   \
			return false;                                                                                    \
		}                                                                                                    \
	} while (false)

	bool Advance(vk::CommandBuffer command, const Target* prev, const Target& real, const NativeUpscaler::FgFrame& f, bool pair_reset) {
		native_prepared = false;
		if (native_pipeline) { reset = true; pair_reset = true; }
		const vk::Extent2D render {std::max(f.capacity_w, f.depth.width), std::max(f.capacity_h, f.depth.height)};
		if (failed || !Supported(real.format) || real.extent.width < 64 || real.extent.height < 64 || !EnsureBuffer(f) ||
		    !EnsureResources(real, render) || f.depth.width != f.motion.width || f.depth.height != f.motion.height ||
		    !std::isfinite(f.fov_y) || f.fov_y <= 0.0f || f.frame_ms <= 0.0f) {
			NativeUpscaler::FgRelease(f.set);
			fi_reset_pending = true;
			return false;
		}
		pending_set = f.set;
		frame       = f;
		CopyInputs(command, real, f);
		auto&      b    = backend;
		const auto list = ffxGetCommandListVK(static_cast<VkCommandBuffer>(command));
		const bool cont = prev != nullptr && !pair_reset && !reset;
		if (cont) {
			const auto pr = hudless_previous_valid ? ToResource(PreviousHudless().image.image, PreviousHudless().info, L"KytyFgPreviousHudless", false)
			    : ToResource(prev->image, InfoOf(prev->format, prev->extent, prev->usage), L"KytyFgPrevious", false);
			KYTY_FG_CHECK2(ffxFrameInterpolationKytyStorePrevious(&sdk->interpolation, list, &pr));
		}
		pair_id = ++frame_id;
		FfxFrameInterpolationPrepareDescription prepare {};
		prepare.commandList             = list;
		prepare.renderSize              = {f.depth.width, f.depth.height};
		prepare.jitterOffset            = {f.jitter[0], f.jitter[1]};
		prepare.motionVectorScale       = {f.mv_scale[0], f.mv_scale[1]};
		prepare.frameTimeDelta          = f.frame_ms;
		CameraParams(f, &prepare.cameraNear, &prepare.cameraFar, &prepare.cameraFovAngleVertical);
		prepare.viewSpaceToMetersFactor = 1.0f;
		prepare.depth                   = ToResource(depth.image.image, depth.info, L"KytyFgDepth", false);
		prepare.motionVectors           = ToResource(motion.image.image, motion.info, L"KytyFgMotion", false);
		prepare.frameID                 = pair_id;
		prepare.dilatedDepth            = b.fpGetResource(&b, dilated_depth);
		prepare.dilatedMotionVectors    = b.fpGetResource(&b, dilated_motion);
		prepare.reconstructedPrevDepth  = b.fpGetResource(&b, previous_depth);
		KYTY_FG_CHECK2(ffxFrameInterpolationPrepare(&sdk->interpolation, &prepare));
		FfxOpticalflowDispatchDescription flow {};
		flow.commandList                = list;
		flow.color                      = hudless_valid ? ToResource(Hudless().image.image, Hudless().info, L"KytyFgHudless", false, true)
		                                                : ToResource(real.image, InfoOf(real.format, real.extent, real.usage), L"KytyFgColor", false);
		flow.opticalFlowVector          = b.fpGetResource(&b, flow_vectors);
		flow.opticalFlowSCD             = b.fpGetResource(&b, scene_change);
		flow.reset                      = !cont;
		flow.backbufferTransferFunction = TransferFunction();
		flow.minMaxLuminance            = {0.0f, MaxLuminance()};
		KYTY_FG_CHECK2(ffxOpticalflowContextDispatch(&sdk->optical_flow, &flow));
		if (!cont) fi_reset_pending = true;
		reset = false;
		return true;
	}

	bool Generate(vk::CommandBuffer command, const Target& real, const Target& output, float phase) {
		if (failed || !created) return false;
		auto&      b    = backend;
		const auto list = ffxGetCommandListVK(static_cast<VkCommandBuffer>(command));
		const auto fv = b.fpGetResource(&b, flow_vectors);
		const auto& f = frame;
		FfxFrameInterpolationDispatchDescription d {};
		const bool debug_view = dump.left != 0 && dump.debug_burst;
		if (debug_view) d.flags |= FFX_FRAMEINTERPOLATION_DISPATCH_DRAW_DEBUG_VIEW;
		if (UseRgba8HudNoiseGuard(real.format)) d.flags |= (1u << 20u);
		d.commandList                     = list;
		d.displaySize                     = {display.width, display.height};
		d.renderSize                      = {f.depth.width, f.depth.height};
		d.currentBackBuffer               = ToResource(real.image, InfoOf(real.format, real.extent, real.usage), L"KytyFgColor", false);
		if (hudless_valid) d.currentBackBuffer_HUDLess = ToResource(Hudless().image.image, Hudless().info, L"KytyFgHudless", false);
		d.output                          = ToResource(output.image, InfoOf(output.format, output.extent, output.usage), L"KytyFgOutput", true);
		d.interpolationRect               = {0, 0, static_cast<int32_t>(display.width), static_cast<int32_t>(display.height)};
		d.opticalFlowVector               = fv;
		d.opticalFlowSceneChangeDetection = b.fpGetResource(&b, scene_change);
		d.opticalFlowBufferSize           = {fv.description.width, fv.description.height};
		d.opticalFlowScale                = {1.0f / static_cast<float>(flow_extent.width), 1.0f / static_cast<float>(flow_extent.height)};
		d.opticalFlowBlockSize            = 8;
		CameraParams(f, &d.cameraNear, &d.cameraFar, &d.cameraFovAngleVertical);
		d.viewSpaceToMetersFactor         = 1.0f;
		d.frameTimeDelta                  = f.frame_ms;
		d.reset                           = fi_reset_pending;
		d.backBufferTransferFunction      = TransferFunction();
		d.minMaxLuminance[0]              = 0.0f;
		d.minMaxLuminance[1]              = MaxLuminance();
		d.frameID                         = pair_id;
		d.dilatedDepth                    = b.fpGetResource(&b, dilated_depth);
		d.dilatedMotionVectors            = b.fpGetResource(&b, dilated_motion);
		d.reconstructedPrevDepth          = b.fpGetResource(&b, previous_depth);
		d.kytyPhase                       = std::clamp(phase, 0.01f, 0.99f);
		d.kytyFlags                       = KYTY_FI_DISPATCH_NO_STORE;
		SetLocal(d);
		KYTY_FG_CHECK2(ffxFrameInterpolationDispatch(&sdk->interpolation, &d));
		if (dump.left != 0) {
			dump.dispatch_id = d.frameID;
			dump.phase = d.kytyPhase;
			dump.debug_view = debug_view && !d.reset;
		}
		const bool shown = !fi_reset_pending;
		fi_reset_pending = false;
		return shown;
	}
#undef KYTY_FG_CHECK2

	bool Record(vk::CommandBuffer command, const Target& real, const Target& output) {
		if (failed || !created || output.extent != display || (!native_prepared && !hudless_valid && real.extent != display) ||
		    (NativeUpscaler::FgRequiresHudless() && !hudless_valid)) { reset = true; return false; }
		// Native preparation omitted the flow blit. Never run the SDK on that frame.
		if (native_prepared) {
			TsMark(command, 3); TsMark(command, 4); TsMark(command, 5);
			if (reset || !hudless_previous_valid) {
				reset = false; ++frame_id; TsMark(command, 6); return false;
			}
			if (output.format == real.format && (output.usage & vk::ImageUsageFlagBits::eStorage) &&
			    NativeRecord(command, real, output)) {
				dump.dispatch_id = frame_id; dump.phase = 0.5f; dump.debug_view = false;
				++frame_id; TsMark(command, 6); return true;
			}
			// The next frame restores the flow inputs and primes SDK history.
			native_disabled = true; native_prepared = false; reset = true;
			std::fprintf(stderr, "[frame generation] native-motion dispatch unavailable; next frame falls back to FSR3\n");
			TsMark(command, 6);
			return false;
		}
		auto&      b     = backend;
		const auto list  = ffxGetCommandListVK(static_cast<VkCommandBuffer>(command));
		const auto color = ToResource(real.image, InfoOf(real.format, real.extent, real.usage), L"KytyFgColor", false);
		const auto out   = ToResource(output.image, InfoOf(output.format, output.extent, output.usage), L"KytyFgOutput", true);
		const auto fv = b.fpGetResource(&b, flow_vectors), fs = b.fpGetResource(&b, scene_change);
		const auto dd = b.fpGetResource(&b, dilated_depth), dm = b.fpGetResource(&b, dilated_motion),
		           pd = b.fpGetResource(&b, previous_depth);
		const auto& f = frame;

		FfxFrameInterpolationPrepareDescription prepare {};
		prepare.commandList             = list;
		prepare.renderSize              = {f.depth.width, f.depth.height};
		prepare.jitterOffset            = {f.jitter[0], f.jitter[1]};
		prepare.motionVectorScale       = {f.mv_scale[0], f.mv_scale[1]}; // the title's own, as its FSR3 upscaler takes them
		prepare.frameTimeDelta          = f.frame_ms;
		CameraParams(f, &prepare.cameraNear, &prepare.cameraFar, &prepare.cameraFovAngleVertical);
		prepare.viewSpaceToMetersFactor = 1.0f;
		prepare.depth                   = ToResource(depth.image.image, depth.info, L"KytyFgDepth", false, true);
		prepare.motionVectors           = ToResource(motion.image.image, motion.info, L"KytyFgMotion", false, true);
		prepare.frameID                 = frame_id;
		prepare.dilatedDepth            = dd;
		prepare.dilatedMotionVectors    = dm;
		prepare.reconstructedPrevDepth  = pd;
		TsMark(command, 3);
		KYTY_FG_CHECK(ffxFrameInterpolationPrepare(&sdk->interpolation, &prepare));
		TsMark(command, 4);

		const auto hudless_res = hudless_valid ? ToResource(Hudless().image.image, Hudless().info, L"KytyFgHudless", false, true) : FfxResource {};
		FfxOpticalflowDispatchDescription flow {};
		flow.commandList                = list;
		flow.color                      = hudless_valid ? hudless_res : color;
		flow.opticalFlowVector          = fv;
		flow.opticalFlowSCD             = fs;
		flow.reset                      = reset;
		flow.backbufferTransferFunction = TransferFunction();
		flow.minMaxLuminance            = {0.0f, MaxLuminance()};
		KYTY_FG_CHECK(ffxOpticalflowContextDispatch(&sdk->optical_flow, &flow));
		TsMark(command, 5);

		FfxFrameInterpolationDispatchDescription d {};
		const bool debug_view = dump.left != 0 && dump.debug_burst;
		if (debug_view) d.flags |= FFX_FRAMEINTERPOLATION_DISPATCH_DRAW_DEBUG_VIEW;
		if (UseRgba8HudNoiseGuard(real.format)) d.flags |= (1u << 20u);
		d.commandList                     = list;
		d.displaySize                     = {display.width, display.height};
		d.renderSize                      = {f.depth.width, f.depth.height};
		d.currentBackBuffer               = color;
		if (hudless_valid) { // FSR interpolates this and takes the UI from the real frame where they differ
			d.currentBackBuffer_HUDLess = hudless_res;
		}
		d.output                          = out;
		d.interpolationRect               = {0, 0, static_cast<int32_t>(display.width), static_cast<int32_t>(display.height)};
		d.opticalFlowVector               = fv;
		d.opticalFlowSceneChangeDetection = fs;
		d.opticalFlowBufferSize           = {fv.description.width, fv.description.height};
		d.opticalFlowScale                = {1.0f / static_cast<float>(flow_extent.width),
		                                     1.0f / static_cast<float>(flow_extent.height)};
		d.opticalFlowBlockSize            = 8;
		CameraParams(f, &d.cameraNear, &d.cameraFar, &d.cameraFovAngleVertical);
		d.viewSpaceToMetersFactor         = 1.0f;
		d.frameTimeDelta                  = f.frame_ms;
		d.reset                           = reset;
		d.backBufferTransferFunction      = TransferFunction();
		d.minMaxLuminance[0]              = 0.0f;
		d.minMaxLuminance[1]              = MaxLuminance();
		d.frameID                         = frame_id;
		d.dilatedDepth                    = dd;
		d.dilatedMotionVectors            = dm;
		d.reconstructedPrevDepth          = pd;
		FfxResource previous {};
		if (external_history) {
			// A gap or reset must never sample an uninitialized or stale slot.
			if (reset || !hudless_previous_valid) {
				d.kytyPreviousSource = &d.currentBackBuffer_HUDLess;
			} else {
				previous = ToResource(PreviousHudless().image.image, PreviousHudless().info, L"KytyFgPreviousHudless", false, true);
				d.kytyPreviousSource = &previous;
			}
		}
		SetLocal(d);
		if (output.reconstruct) d.flags |= (1u << 21u);
		KYTY_FG_CHECK(ffxFrameInterpolationDispatch(&sdk->interpolation, &d));
		TsMark(command, 6);
		static unsigned logged = 0;
		if (logged++ < 4 || frame_id % 1800 == 0) {
			Report("frame %llu (boundary %llu): render %ux%u, guides %ux%u (1/%u), near %.6g far %.6g fov %.6g, %.3g ms, mv scale %.6g,%.6g%s\n",
			       static_cast<unsigned long long>(frame_id), static_cast<unsigned long long>(f.seq), f.render_w, f.render_h, f.depth.width,
			       f.depth.height, f.factor,
			       f.near_plane, f.far_plane, f.fov_y, f.frame_ms, f.mv_scale[0], f.mv_scale[1], reset ? " (history reset)" : "");
		}
		if (dump.left != 0) {
			dump.dispatch_id = d.frameID;
			dump.phase = 0.5f;
			dump.debug_view = debug_view && !d.reset;
		}
		frame_id++;
		const bool shown = !reset;
		reset            = false;
		return shown;
	}
#undef KYTY_FG_CHECK

	// ---- Diagnostic dump: KYTY_FRAMEGEN_DUMP=dir, KYTY_FRAMEGEN_DUMP_AT=seconds[,seconds...] (since start, default 90),
	// KYTY_FRAMEGEN_DUMP_FRAMES=n (consecutive, default 3). Each frame: the real frame, the generated one shown before
	// it, and the guides interpolation read, as raw files and a JSON line (tools: fg_dump_view.py).
	struct DumpState {
		bool                    init = false, on = false, pending = false;
		std::string             dir, trigger;
		std::vector<double>     at;
		size_t                  next = 0;
		int                     frames = 3, left = 0, n = 0;
		vk::Buffer              buf  = nullptr;
		vk::DeviceMemory        mem  = nullptr;
		uint64_t                size = 0;
		uint64_t                off[6] {}, bytes[6] {};
		OwnedImage              raw_motion;
		uint64_t                raw_seq = 0, dispatch_id = 0;
		float                   phase = 0.5f;
		bool                    hudless = false, debug_view = false, debug_burst = false;
		double                  next_poll = 0;
		uint32_t                w = 0, h = 0, gw = 0, gh = 0, hl_w = 0, hl_h = 0;
		vk::Format              fmt = vk::Format::eUndefined;
		uint64_t                want = 0;
		NativeUpscaler::FgFrame f {};
		double                  t = 0;
	} dump;

	static double SinceStart() { // (since the emulator started: g_fg_process_start is set at load)
		return std::chrono::duration<double>(std::chrono::steady_clock::now() - g_fg_process_start).count();
	}
	void DumpFree() {
		if (dump.buf) g.device.destroyBuffer(dump.buf);
		if (dump.mem) g.device.freeMemory(dump.mem);
		dump.buf  = nullptr;
		dump.mem  = nullptr;
		dump.size = 0;
	}
	bool DumpAlloc(uint64_t size) {
		vk::BufferCreateInfo info {};
		info.size        = size;
		info.usage       = vk::BufferUsageFlagBits::eTransferDst;
		info.sharingMode = vk::SharingMode::eExclusive;
		const auto created_buffer = g.device.createBuffer(info);
		if (created_buffer.result != vk::Result::eSuccess) return false;
		const auto  req   = g.device.getBufferMemoryRequirements(created_buffer.value);
		const auto& props = g.physical_device_memory_properties;
		int         type  = -1;
		for (const auto want: {vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent |
		                           vk::MemoryPropertyFlagBits::eHostCached,
		                       vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent}) {
			for (uint32_t i = 0; i < props.memoryTypeCount && type < 0; i++) {
				if ((req.memoryTypeBits & (1u << i)) != 0 && (props.memoryTypes[i].propertyFlags & want) == want) type = static_cast<int>(i);
			}
			if (type >= 0) break;
		}
		if (type < 0) {
			g.device.destroyBuffer(created_buffer.value);
			return false;
		}
		vk::MemoryAllocateInfo allocate {};
		allocate.allocationSize  = req.size;
		allocate.memoryTypeIndex = static_cast<uint32_t>(type);
		const auto allocated     = g.device.allocateMemory(allocate);
		if (allocated.result != vk::Result::eSuccess) {
			g.device.destroyBuffer(created_buffer.value);
			return false;
		}
		if (g.device.bindBufferMemory(created_buffer.value, allocated.value, 0) != vk::Result::eSuccess) {
			g.device.freeMemory(allocated.value);
			g.device.destroyBuffer(created_buffer.value);
			return false;
		}
		dump.buf  = created_buffer.value;
		dump.mem  = allocated.value;
		dump.size = size;
		return true;
	}
	static bool DumpWanted() {
		static const bool wanted = [] {
			const char* dir = std::getenv("KYTY_FRAMEGEN_DUMP");
			return dir != nullptr && *dir != '\0';
		}();
		return wanted;
	}
	static bool DumpDebugWanted() {
		static const bool wanted = [] {
			const char* value = std::getenv("KYTY_FRAMEGEN_DEBUG_VIEW");
			return value != nullptr && std::strcmp(value, "1") == 0;
		}();
		return wanted;
	}
	bool DumpWindow() {
		if (!DumpWanted()) return false;
		auto& d = dump;
		if (!d.init) {
			d.init = true;
			if (const char* v = std::getenv("KYTY_FRAMEGEN_DUMP"); v != nullptr && *v != '\0') {
				d.dir = v;
				d.on  = true;
			}
			if (const char* v = std::getenv("KYTY_FRAMEGEN_DUMP_AT"); v != nullptr) {
				for (const char* p = v; *p != '\0';) {
					char*        end = nullptr;
					const double s   = std::strtod(p, &end);
					if (end == p) break;
					d.at.push_back(s);
					p = *end == ',' ? end + 1 : end;
				}
			}
			if (const char* v = std::getenv("KYTY_FRAMEGEN_DUMP_FRAMES"); v != nullptr) d.frames = std::clamp(std::atoi(v), 1, 12);
			if (const char* trigger = std::getenv("KYTY_FRAMEGEN_DUMP_TRIGGER"); trigger && std::strcmp(trigger, "1") == 0) {
				d.trigger = d.dir + "/capture";
			}
			if (d.at.empty() && d.trigger.empty()) d.at.push_back(90.0);
			std::sort(d.at.begin(), d.at.end());
		}
		if (!d.on) return false;
		const double now = SinceStart();
		if (d.left != 0) return true;
		if (!d.trigger.empty() && now >= d.next_poll) {
			d.next_poll = now + 0.1;
			if (FILE* f = std::fopen(d.trigger.c_str(), "r"); f != nullptr) {
				char mode[16] {};
				const bool read = std::fscanf(f, "%15s", mode) == 1;
				std::fclose(f);
				if (std::remove(d.trigger.c_str()) == 0 && read) {
					if (std::strcmp(mode, "debug") == 0 || std::strcmp(mode, "clean") == 0) {
						d.debug_burst = std::strcmp(mode, "debug") == 0;
						d.left = d.frames;
						return true;
					}
				}
			}
		}
		while (d.next < d.at.size() && now > d.at[d.next] + 30.0) d.next++; // (a missed time: not much later)
		if (d.next >= d.at.size() || now < d.at[d.next]) return false;
		d.next++;
		d.debug_burst = DumpDebugWanted();
		d.left = d.frames;
		return true;
	}

	void CopyGuide(vk::CommandBuffer command, OwnedImage& dst, const NativeUpscaler::FgPlane& p) {
		vk::BufferImageCopy region {};
		region.bufferOffset = p.offset;
		region.bufferRowLength = p.pitch;
		region.imageSubresource = vk::ImageSubresourceLayers {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
		region.imageExtent = vk::Extent3D {p.width, p.height, 1};
		command.copyBufferToImage(buffer, dst.image.image, vk::ImageLayout::eTransferDstOptimal, 1, &region);
	}

	// Snapshot native vectors before the in-place correction, while this pair's guides are still held.
	void DumpRawMotion(vk::CommandBuffer command, const NativeUpscaler::FgFrame& f) {
		if (!DumpWindow() || !mvc_ready) return;
		auto& raw = dump.raw_motion;
		const vk::Extent2D extent {f.motion.width, f.motion.height};
		dump.raw_seq = 0;
		if (!WorkingImage(raw, vk::Format::eR16G16Sfloat, extent)) return;
		using S = vk::PipelineStageFlagBits2;
		using A = vk::AccessFlagBits2;
		using L = vk::ImageLayout;
		Barrier(command, raw.image.image, raw.layout, L::eTransferDstOptimal, S::eTransfer,
		        A::eTransferRead | A::eTransferWrite, S::eTransfer, A::eTransferWrite);
		CopyGuide(command, raw, f.motion);
		Barrier(command, raw.image.image, L::eTransferDstOptimal, L::eTransferSrcOptimal, S::eTransfer,
		        A::eTransferWrite, S::eTransfer, A::eTransferRead);
		raw.layout = L::eTransferSrcOptimal;
		dump.raw_seq = f.seq;
	}

	// After Record, `real` in SHADER_READ_ONLY_OPTIMAL and `output` in GENERAL (both left so).
	bool DumpRecord(vk::CommandBuffer command, const Target& real, const Target& output) {
		if (!DumpWanted() || dump.left == 0 || !dump.on || failed || !created || !Supported(real.format)) return false;
		const auto transfer_src = vk::ImageUsageFlagBits::eTransferSrc;
		if (!(real.usage & transfer_src) || !(output.usage & transfer_src)) return false;
		auto& d = dump;
		const auto& f = frame;
		d.w           = real.extent.width;
		d.h           = real.extent.height;
		d.gw          = f.depth.width;
		d.gh          = f.depth.height;
		d.bytes[0] = d.bytes[1] = static_cast<uint64_t>(d.w) * d.h * 4u;
		d.bytes[2] = d.bytes[3] = static_cast<uint64_t>(d.gw) * d.gh * 4u;
		const auto& dump_hudless = Hudless();
        d.hudless = hudless_valid && dump_hudless.image.image != nullptr;
        d.hl_w = d.hudless ? dump_hudless.info.extent.width : 0u;
        d.hl_h = d.hudless ? dump_hudless.info.extent.height : 0u;
        d.bytes[4] = static_cast<uint64_t>(d.hl_w) * d.hl_h * 4u;
		d.bytes[5] = mvc_ready && d.raw_seq == f.seq ? d.bytes[3] : 0u;
		uint64_t total = 0;
		for (size_t i = 0; i < std::size(d.off); i++) {
			d.off[i] = total;
			total += (d.bytes[i] + 255u) & ~255ull;
		}
		if (d.buf && d.size < total) DumpFree();
		if (!d.buf && !DumpAlloc(total)) {
			Report("dump: no host-visible buffer of %llu MiB; dump off\n", static_cast<unsigned long long>(total >> 20u));
			d.on = false;
			return false;
		}
		using S = vk::PipelineStageFlagBits2;
		using A = vk::AccessFlagBits2;
		using L = vk::ImageLayout;
		Barrier(command, real.image, L::eShaderReadOnlyOptimal, L::eTransferSrcOptimal, S::eAllCommands,
		        A::eMemoryWrite | A::eMemoryRead, S::eTransfer, A::eTransferRead);
		Barrier(command, output.image, L::eGeneral, L::eGeneral, S::eAllCommands, A::eMemoryWrite, S::eTransfer, A::eTransferRead);
		Barrier(command, depth.image.image, L::eShaderReadOnlyOptimal, L::eTransferSrcOptimal, S::eTransfer | S::eComputeShader,
		        A::eTransferWrite | A::eShaderRead, S::eTransfer, A::eTransferRead);
		Barrier(command, motion.image.image, L::eShaderReadOnlyOptimal, L::eTransferSrcOptimal, S::eTransfer | S::eComputeShader,
		        A::eTransferWrite | A::eShaderRead | A::eShaderWrite, S::eTransfer, A::eTransferRead);
		auto copy = [&](vk::Image image, L layout, uint32_t w, uint32_t h, uint64_t offset) {
			vk::BufferImageCopy region {};
			region.bufferOffset     = offset;
			region.imageSubresource = vk::ImageSubresourceLayers {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
			region.imageExtent      = vk::Extent3D {w, h, 1};
			command.copyImageToBuffer(image, layout, d.buf, 1, &region);
		};
		copy(real.image, L::eTransferSrcOptimal, d.w, d.h, d.off[0]);
		copy(output.image, L::eGeneral, d.w, d.h, d.off[1]);
		copy(depth.image.image, L::eTransferSrcOptimal, d.gw, d.gh, d.off[2]);
		copy(motion.image.image, L::eTransferSrcOptimal, d.gw, d.gh, d.off[3]);
		if (d.hudless) {
			Barrier(command, dump_hudless.image.image, L::eShaderReadOnlyOptimal, L::eTransferSrcOptimal,
			        S::eTransfer | S::eComputeShader, A::eTransferWrite | A::eShaderRead, S::eTransfer, A::eTransferRead);
			copy(dump_hudless.image.image, L::eTransferSrcOptimal, d.hl_w, d.hl_h, d.off[4]);
			Barrier(command, dump_hudless.image.image, L::eTransferSrcOptimal, L::eShaderReadOnlyOptimal, S::eTransfer, A::eTransferRead,
			        S::eComputeShader, A::eShaderRead);
		}
		if (d.bytes[5] != 0) copy(d.raw_motion.image.image, L::eTransferSrcOptimal, d.gw, d.gh, d.off[5]);
		Barrier(command, real.image, L::eTransferSrcOptimal, L::eShaderReadOnlyOptimal, S::eTransfer, A::eTransferRead,
		        S::eComputeShader | S::eFragmentShader, A::eShaderRead);
		Barrier(command, depth.image.image, L::eTransferSrcOptimal, L::eShaderReadOnlyOptimal, S::eTransfer, A::eTransferRead,
		        S::eComputeShader, A::eShaderRead);
		Barrier(command, motion.image.image, L::eTransferSrcOptimal, L::eShaderReadOnlyOptimal, S::eTransfer, A::eTransferRead,
		        S::eComputeShader, A::eShaderRead);
		vk::BufferMemoryBarrier2 bb {};
		bb.srcStageMask        = S::eTransfer;
		bb.srcAccessMask       = A::eTransferWrite;
		bb.dstStageMask        = S::eHost;
		bb.dstAccessMask       = A::eHostRead;
		bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		bb.buffer              = d.buf;
		bb.offset              = 0;
		bb.size                = VK_WHOLE_SIZE;
		vk::DependencyInfo dep {};
		dep.bufferMemoryBarrierCount = 1;
		dep.pBufferMemoryBarriers    = &bb;
		command.pipelineBarrier2(dep);
		d.pending = true;
		d.want    = real.guides;
		d.f       = f;
		d.t       = SinceStart();
		d.fmt     = real.format;
		return true;
	}
	// After the submission with DumpRecord's copies completed.
	void DumpWrite() {
		auto& d = dump;
		if (!d.pending) return;
		d.pending = false;
		void*      p  = nullptr;
		const auto rc = g.device.mapMemory(d.mem, 0, VK_WHOLE_SIZE, {}, &p);
		if (rc != vk::Result::eSuccess || p == nullptr) {
			d.on = false;
			return;
		}
		auto blob = std::make_shared<std::vector<uint8_t>>(d.off[5] + d.bytes[5]);
		std::memcpy(blob->data(), p, blob->size());
		g.device.unmapMemory(d.mem);
		const int n = d.n++;
		if (--d.left == 0) {
			DumpFree();
			DestroyImage(d.raw_motion);
			d.raw_seq = 0;
		}
		char json[1024];
		std::snprintf(json, sizeof(json),
		              "{\"n\":%d,\"t\":%.3f,\"w\":%u,\"h\":%u,\"vk_format\":%d,\"gw\":%u,\"gh\":%u,\"seq\":%llu,\"want\":%llu,"
		              "\"frame_id\":%llu,\"phase\":%.4g,\"jitter\":[%.6g,%.6g],\"mv_scale\":[%.6g,%.6g],\"render\":[%u,%u],\"factor\":%u,"
		              "\"frame_ms\":%.4g,\"near\":%.6g,\"far\":%.6g,\"fov\":%.6g,\"reset\":%d,\"off\":[%llu,%llu,%llu,%llu,%llu,%llu],"
		              "\"hudless\":%d,\"hudless_w\":%u,\"hudless_h\":%u,\"raw_mv\":%d,\"debug_view\":%d}\n",
		              n, d.t, d.w, d.h, static_cast<int>(d.fmt), d.gw, d.gh, static_cast<unsigned long long>(d.f.seq),
		              static_cast<unsigned long long>(d.want), static_cast<unsigned long long>(d.dispatch_id), d.phase, d.f.jitter[0], d.f.jitter[1],
		              d.f.mv_scale[0], d.f.mv_scale[1], d.f.render_w, d.f.render_h, d.f.factor, d.f.frame_ms, d.f.near_plane,
		              d.f.far_plane, d.f.fov_y, d.f.reset ? 1 : 0, static_cast<unsigned long long>(d.off[0]),
		              static_cast<unsigned long long>(d.off[1]), static_cast<unsigned long long>(d.off[2]),
		              static_cast<unsigned long long>(d.off[3]), static_cast<unsigned long long>(d.off[4]),
		              static_cast<unsigned long long>(d.off[5]), d.hudless ? 1 : 0, d.hl_w, d.hl_h, d.bytes[5] != 0 ? 1 : !mvc_ready ? 2 : 0,
		              d.debug_view ? 1 : 0);
		const std::string dir = d.dir, line = json;
		std::thread([blob, dir, line, n] {
			char name[64];
			std::snprintf(name, sizeof(name), "/fg-%03d.bin", n);
			if (FILE* f = std::fopen((dir + name).c_str(), "wb"); f != nullptr) {
				std::fwrite(blob->data(), 1, blob->size(), f);
				std::fclose(f);
			}
			if (FILE* f = std::fopen((dir + "/fg-dump.jsonl").c_str(), "a"); f != nullptr) {
				std::fputs(line.c_str(), f);
				std::fclose(f);
			}
		}).detach();
		Report("dump %d: frame seq %llu (flip wanted %llu) at %.1f s\n", n, static_cast<unsigned long long>(d.f.seq),
		       static_cast<unsigned long long>(d.want), d.t);
	}
};

Generator::Generator(GraphicContext& graphics): m_impl(std::make_unique<Impl>(graphics)) { NativeUpscaler::FgPresenterInUse(true); }
bool Generator::TakeGuides(NativeUpscaler::FgFrame* out, uint64_t boundary) {
	if (m_impl->failed) return false;
	NativeUpscaler::FgFrame f {};
	if (!NativeUpscaler::FgTake(m_impl->last_seq, &f, boundary)) return false;
	m_impl->last_seq = f.seq;
	*out             = f;
	return true;
}
void Generator::DropGuides(const NativeUpscaler::FgFrame& guides) {
	NativeUpscaler::FgRelease(guides.set);
}
bool Generator::Advance(vk::CommandBuffer command, const Target* prev, const Target& real, const NativeUpscaler::FgFrame& guides,
                        bool reset) {
	if (!m_impl->UsesWorking(real)) return m_impl->Advance(command, prev, real, guides, reset);
	Target current {}, previous {};
	if (!m_impl->Downsample(command, real, m_impl->working_current, vk::ImageLayout::eTransferSrcOptimal,
	    vk::ImageLayout::eTransferSrcOptimal, &current) || (prev != nullptr && !m_impl->Downsample(command, *prev,
	    m_impl->working_previous, vk::ImageLayout::eShaderReadOnlyOptimal, vk::ImageLayout::eShaderReadOnlyOptimal, &previous))) {
		NativeUpscaler::FgRelease(guides.set); return false;
	}
	return m_impl->Advance(command, prev != nullptr ? &previous : nullptr, current, guides, reset);
}
bool Generator::Generate(vk::CommandBuffer command, const Target& real, const Target& output, float phase) {
	return m_impl->UsesWorking(real) ? m_impl->WorkingRecord(command, real, output, false, phase)
	                               : m_impl->Generate(command, real, output, phase);
}
Generator::~Generator() { m_impl.reset(); NativeUpscaler::FgPresenterInUse(false); }

void Generator::SetHdr(bool pq) {
	m_impl->hdr_wanted = pq;
}
vk::Extent2D Generator::OutputExtent(vk::Extent2D real) const {
	return m_impl->OutputExtent(real);
}

bool Generator::NeedsRealTransferSrc(const Target& real) const {
	const bool working     = m_impl->UsesWorking(real);
	const bool direct_work = working && NativeUpscaler::FgRequiresHudless() && !Dynamic() && !m_impl->DumpWanted();
	const bool native_shown = Impl::NativeWanted() && !NativeUpscaler::FgRequiresHudless() && !Dynamic(); // NativePrepare's copy
	return (working && !direct_work) || native_shown || m_impl->MvCheckWanted();
}
bool Generator::Begin(vk::CommandBuffer command, const Target& real) {
	m_impl->TsBegin(command);
	const bool ok = m_impl->Begin(command, real, m_impl->UsesWorking(real));
	if (!ok) m_impl->ts_active = -1;
	if (m_impl->failed) NativeUpscaler::FgPresenterFailed();
	return ok;
}
bool Generator::Record(vk::CommandBuffer command, const Target& real, const Target& output) {
	const bool working = !m_impl->native_prepared && m_impl->UsesWorking(real);
	const bool ok = working ? m_impl->WorkingRecord(command, real, output, true) : m_impl->Record(command, real, output);
	if (!working) m_impl->TsMark(command, 7);
	if (m_impl->failed) NativeUpscaler::FgPresenterFailed();
	return ok;
}
void Generator::Submitted(uint64_t tick) {
	m_impl->last_submit_tick = tick;
	if (m_impl->native_pending[0]) {
		m_impl->native_inflight.emplace_back(tick, m_impl->native_pending);
		m_impl->native_pending = {};
	}
	if (m_impl->pending_set >= 0) {
		m_impl->held.emplace_back(tick, m_impl->pending_set);
		m_impl->pending_set = -1;
	}
	if (m_impl->ts_active >= 0) {
		m_impl->ts_boundary[m_impl->ts_active] = m_impl->frame.seq;
		m_impl->ts_inflight.emplace_back(tick, static_cast<uint32_t>(m_impl->ts_active));
		m_impl->ts_active = -1;
	}
}
void Generator::Retire(MasterSemaphore& timeline) {
	if (m_impl->last_submit_tick == 0) return;
	uint64_t completed = timeline.KnownGpuTick();
	if (completed < m_impl->last_submit_tick) {
		timeline.Refresh();
		completed = timeline.KnownGpuTick();
	}
	if (completed >= m_impl->last_submit_tick) m_impl->last_submit_tick = 0;
	auto& held = m_impl->held;
	while (!held.empty() && held.front().first <= completed) {
		NativeUpscaler::FgRelease(held.front().second);
		held.pop_front();
	}
	while (!m_impl->native_inflight.empty() && m_impl->native_inflight.front().first <= completed) {
		m_impl->NativeFreeViews(m_impl->native_inflight.front().second);
		m_impl->native_inflight.pop_front();
	}
	m_impl->TsRetire(completed);
}
void Generator::Reset() {
	m_impl->reset = true;
    m_impl->fi_reset_pending = true;
}
bool Generator::Quiescent() const {
    return m_impl->last_submit_tick == 0 && m_impl->held.empty() && m_impl->pending_set < 0 &&
           m_impl->native_inflight.empty() && !m_impl->native_pending[0];
}
void Generator::ReleaseQuiescent() {
    m_impl->quiescent_release = Quiescent();
}
bool Generator::DumpRecord(vk::CommandBuffer command, const Target& real, const Target& output) {
	return m_impl->DumpRecord(command, real, output);
}
void Generator::DumpWrite() {
	m_impl->DumpWrite();
}

} // namespace Libs::Graphics::FrameGen

#else // frame generation needs the native GPU path's guides

namespace Libs::Graphics::FrameGen {
bool Enabled() {
	return false;
}
bool Dynamic() {
	return false;
}
bool Mako() {
	return false;
}
bool Lsfg() {
	return false;
}
void SetNativeMotion(bool) {}
bool NativeMotion() {
	return false;
}
bool Active() {
	return false;
}
struct Generator::Impl {};
Generator::Generator(GraphicContext&) {}
Generator::~Generator() = default;
void Generator::SetHdr(bool) {}
vk::Extent2D Generator::OutputExtent(vk::Extent2D real) const {
	return real;
}
bool Generator::NeedsRealTransferSrc(const Target&) const {
	return false;
}
bool Generator::Begin(vk::CommandBuffer, const Target&) {
	return false;
}
bool Generator::Record(vk::CommandBuffer, const Target&, const Target&) {
	return false;
}
void Generator::Submitted(uint64_t) {}
bool Generator::TakeGuides(NativeUpscaler::FgFrame*, uint64_t) {
	return false;
}
void Generator::DropGuides(const NativeUpscaler::FgFrame&) {}
bool Generator::Advance(vk::CommandBuffer, const Target*, const Target&, const NativeUpscaler::FgFrame&, bool) {
	return false;
}
bool Generator::Generate(vk::CommandBuffer, const Target&, const Target&, float) {
	return false;
}
void Generator::Retire(MasterSemaphore&) {}
void Generator::Reset() {}
bool Generator::Quiescent() const { return true; }
void Generator::ReleaseQuiescent() {}
bool Generator::DumpRecord(vk::CommandBuffer, const Target&, const Target&) {
	return false;
}
void Generator::DumpWrite() {}
} // namespace Libs::Graphics::FrameGen

#endif

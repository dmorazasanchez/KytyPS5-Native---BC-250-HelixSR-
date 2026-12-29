// FSR 3 frame generation (picture/framegen/fsr3, with native KFD compute backend on BC-250) as the presenter drives it.
#include "graphics/presentation/window/frameGenDriver.h"

#if defined(KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER) && defined(__linux__)

#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/commandBuffer.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/native_gpu/nativeUpscaler.h"
#include "graphics/picture/control/fsr3Settings.h"
#include "graphics/picture/framegen/fsr3/generator.h"
#include "graphics/picture/framegen/fsr3/generatorRules.h"
#include "graphics/picture/framegen/kfd/engine.h"
#include "graphics/presentation/window/directPresent.h"
#include "graphics/presentation/window/frameGenGuides.h"
#include "graphics/presentation/window/presentGpuTimes.h"
#include "graphics/presentation/window/scanOutImage.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <unistd.h>
#include <utility>
#include <vector>

namespace Libs::Graphics::FrameGen {
namespace {

namespace Fsr3 = Picture::FrameGen::Fsr3;
namespace Kfd  = Picture::FrameGen::Kfd;

const std::chrono::steady_clock::time_point g_started = std::chrono::steady_clock::now(); // set as the emulator is loaded

bool KfdFrameGenWanted() {
	if (const char* v = std::getenv("KYTY_FRAMEGEN_KFD"); v != nullptr && v[0] != '\0') {
		return v[0] != '0';
	}
	return true;
}

// What outlives a generator: they come and go with the player's choice, the mode and the free memory.
struct Kept {
	const Fsr3::Settings settings    = Picture::Control::ReadFsr3Settings(); // KYTY_FRAMEGEN_*
	unsigned             frames_told = 0; // Setup::frames_told
	uint64_t             flips       = 0; // at 2x, for the log
};
Kept& TheKept() {
	static Kept kept;
	return kept;
}
Fsr3::Setup NewSetup(const DriverParts& parts) {
	const Fsr3::Front front {.guides = kGuides, .running = NativeUpscaler::FgWorks, .off = NativeUpscaler::FgBroke, .unusable = NativeUpscaler::FgUnusable};
	return {TheKept().settings, front, g_started, &TheKept().frames_told, &parts.errands, [&scheduler = parts.scheduler](uint64_t tick) { return scheduler.IsFree(tick); }};
}

Fsr3::Target Real(const Presenter::Frame& f) {
	return {f.image.image, f.image.format, ExtentOf(f), f.image.usage, f.fg_boundary, f.IsLinear()};
}
Fsr3::Target Output(const Presenter::Frame& f) {
	return {f.image.image, f.image.format, ExtentOf(f), f.image.usage};
}

class Fsr3Driver final: public Driver {
public:
	explicit Fsr3Driver(const DriverParts& parts)
	    : parts_(parts), generator_(parts.graphics, NewSetup(parts)),
	      kfd_wanted_(KfdFrameGenWanted() && TheKept().settings.dump.dir.empty()) {}
	~Fsr3Driver() override { ResetKfd(); }

	void Reset() override {
		kfd_reset_ = true;
		generator_.Reset();
	}
	void Retire() override {
		generator_.Retire([this](uint64_t tick) { return parts_.scheduler.IsFree(tick); });
	}
	Between Generate(Frame& real) override;

	bool TakeGuides(Picture::FrameGen::GuideFrame* out, uint64_t boundary) override { return generator_.TakeGuides(out, boundary); }
	bool Give(vk::CommandBuffer command, Frame& a, Frame& b, const Picture::FrameGen::GuideFrame& guides, bool follows) override;
	bool GenerateAt(vk::CommandBuffer command, Frame& b, Frame& generated, float phase) override;
	void Submitted(uint64_t tick) override;

private:
	void ResetKfd();
	bool ImportKfdImage(const Kfd::ResultDmabuf& res, vk::ImageUsageFlags usage, vk::Image* out_image, vk::DeviceMemory* out_memory);
	bool BlitKfdInput(Frame& real, uint32_t dst_w, uint32_t dst_h);
	bool BlitKfdOutput(Frame& generated, uint32_t src_w, uint32_t src_h);
	bool TryKfdGenerate(Frame& real, Between* out);

	const DriverParts parts_;
	Fsr3::Generator   generator_;
	bool              dumping_ = false; // the commands that are being recorded copy a dump

	// Native BC-250 KFD compute FSR 3.1.4 path: all 18 FSR 3.1.4 + optical-flow passes run on KFD.
	// Lent title display buffers are read directly at frame.loan_address (zero input blit); copied
	// frames blit once into a KFD GTT input buffer, and generated output blits once from a KFD GTT
	// result buffer into the presenter's frame (never attaching KFD's eviction fence to a VRAM scan-out BO).
	bool                         kfd_wanted_        = false;
	bool                         kfd_failed_        = false;
	bool                         kfd_skip_logged_   = false;
	bool                         kfd_reset_         = true;
	bool                         kfd_in_inited_     = false;
	bool                         kfd_out_inited_    = false;
	uint64_t                     kfd_last_boundary_ = 0;
	uint64_t                     kfd_guide_gen_     = 0;
	uint64_t                     kfd_frame_id_      = 0;
	uint64_t                     kfd_blit_tick_     = 0;
	uint32_t                     kfd_copied_logged_ = 0;
	uint32_t                     kfd_w_ = 0, kfd_h_ = 0, kfd_gw_ = 0, kfd_gh_ = 0, kfd_flags_ = 0;
	Fsr3::DepthConvention        kfd_depth_;
	std::unique_ptr<Kfd::Engine> kfd_engine_;
	Kfd::SurfaceCache            kfd_surfaces_;
	vk::Image                    kfd_in_image_;
	vk::DeviceMemory             kfd_in_memory_;
	vk::Image                    kfd_out_image_;
	vk::DeviceMemory             kfd_out_memory_;
};

void Fsr3Driver::ResetKfd() {
	if (kfd_blit_tick_ != 0) {
		parts_.scheduler.Wait(kfd_blit_tick_);
		kfd_blit_tick_ = 0;
	}
	if (kfd_in_image_) {
		parts_.graphics.device.destroyImage(kfd_in_image_, nullptr);
		kfd_in_image_ = nullptr;
	}
	if (kfd_in_memory_) {
		parts_.graphics.device.freeMemory(kfd_in_memory_, nullptr);
		kfd_in_memory_ = nullptr;
	}
	if (kfd_out_image_) {
		parts_.graphics.device.destroyImage(kfd_out_image_, nullptr);
		kfd_out_image_ = nullptr;
	}
	if (kfd_out_memory_) {
		parts_.graphics.device.freeMemory(kfd_out_memory_, nullptr);
		kfd_out_memory_ = nullptr;
	}
	kfd_in_inited_  = false;
	kfd_out_inited_ = false;
	kfd_engine_.reset();
	kfd_surfaces_.Clear();
}

bool Fsr3Driver::ImportKfdImage(const Kfd::ResultDmabuf& res, vk::ImageUsageFlags usage, vk::Image* out_image, vk::DeviceMemory* out_memory) {
	if (res.fd < 0 || res.width == 0 || res.height == 0 || res.stride == 0 ||
	    !parts_.graphics.dma_buf_import_enabled || !parts_.graphics.drm_modifier_import_enabled) {
		if (res.fd >= 0) ::close(res.fd);
		return false;
	}
	constexpr auto kDmaBuf = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;
	const auto     device  = parts_.graphics.device;

	vk::SubresourceLayout plane {};
	plane.offset   = res.offset;
	plane.rowPitch = res.stride;
	vk::ImageDrmFormatModifierExplicitCreateInfoEXT modifier {};
	modifier.drmFormatModifier           = 0; // DRM_FORMAT_MOD_LINEAR
	modifier.drmFormatModifierPlaneCount = 1;
	modifier.pPlaneLayouts               = &plane;
	vk::ExternalMemoryImageCreateInfo external {};
	external.handleTypes = kDmaBuf;
	external.pNext       = &modifier;
	vk::ImageCreateInfo info {};
	info.pNext         = &external;
	info.imageType     = vk::ImageType::e2D;
	info.format        = vk::Format::eR8G8B8A8Unorm;
	info.extent        = vk::Extent3D {res.width, res.height, 1};
	info.mipLevels     = 1;
	info.arrayLayers   = 1;
	info.samples       = vk::SampleCountFlagBits::e1;
	info.tiling        = vk::ImageTiling::eDrmFormatModifierEXT;
	info.usage         = usage;
	info.sharingMode   = vk::SharingMode::eExclusive;
	info.initialLayout = vk::ImageLayout::eUndefined;

	vk::Image image;
	if (device.createImage(&info, nullptr, &image) != vk::Result::eSuccess) {
		::close(res.fd);
		return false;
	}
	const auto     reqs  = device.getImageMemoryRequirements(image);
	const auto     props = device.getMemoryFdPropertiesKHR(kDmaBuf, res.fd);
	const uint32_t types = props.result == vk::Result::eSuccess ? props.value.memoryTypeBits & reqs.memoryTypeBits : 0u;
	if (types == 0 || reqs.size > res.size) {
		::close(res.fd);
		device.destroyImage(image, nullptr);
		return false;
	}
	vk::MemoryDedicatedAllocateInfo dedicated {};
	dedicated.image = image;
	vk::ImportMemoryFdInfoKHR import {};
	import.handleType = kDmaBuf;
	import.fd         = res.fd; // Vulkan takes ownership on success
	import.pNext      = &dedicated;
	vk::MemoryAllocateInfo allocate {};
	allocate.pNext           = &import;
	allocate.allocationSize  = res.size;
	allocate.memoryTypeIndex = static_cast<uint32_t>(std::countr_zero(types));

	vk::DeviceMemory memory;
	if (device.allocateMemory(&allocate, nullptr, &memory) != vk::Result::eSuccess) {
		::close(res.fd);
		device.destroyImage(image, nullptr);
		return false;
	}
	if (device.bindImageMemory(image, memory, 0) != vk::Result::eSuccess) {
		device.freeMemory(memory, nullptr);
		device.destroyImage(image, nullptr);
		return false;
	}
	*out_image  = image;
	*out_memory = memory;
	return true;
}

bool Fsr3Driver::BlitKfdInput(Frame& real, uint32_t dst_w, uint32_t dst_h) {
	if (!kfd_in_image_ || !real.image.image) return false;
	const vk::CommandBuffer cmd = parts_.scheduler.BeginCommand().Handle();
	real.Transit(cmd, vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead);

	vk::ImageMemoryBarrier2 pre_barrier {};
	pre_barrier.srcStageMask        = vk::PipelineStageFlagBits2::eAllCommands;
	pre_barrier.srcAccessMask       = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
	pre_barrier.dstStageMask        = vk::PipelineStageFlagBits2::eTransfer;
	pre_barrier.dstAccessMask       = vk::AccessFlagBits2::eTransferWrite;
	pre_barrier.oldLayout           = kfd_in_inited_ ? vk::ImageLayout::eTransferDstOptimal : vk::ImageLayout::eUndefined;
	pre_barrier.newLayout           = vk::ImageLayout::eTransferDstOptimal;
	pre_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	pre_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	pre_barrier.image               = kfd_in_image_;
	pre_barrier.subresourceRange    = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	vk::DependencyInfo dep {};
	dep.imageMemoryBarrierCount = 1;
	dep.pImageMemoryBarriers    = &pre_barrier;
	cmd.pipelineBarrier2(dep);
	kfd_in_inited_ = true;

	vk::ImageBlit region {};
	region.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
	region.dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
	region.srcOffsets[1]  = vk::Offset3D {static_cast<int32_t>(real.image.extent.width),
	                                      static_cast<int32_t>(real.image.extent.height), 1};
	region.dstOffsets[1]  = vk::Offset3D {static_cast<int32_t>(dst_w), static_cast<int32_t>(dst_h), 1};
	cmd.blitImage(real.image.image, vk::ImageLayout::eTransferSrcOptimal, kfd_in_image_,
	              vk::ImageLayout::eTransferDstOptimal, region, vk::Filter::eLinear);

	vk::ImageMemoryBarrier2 post_barrier {};
	post_barrier.srcStageMask        = vk::PipelineStageFlagBits2::eTransfer;
	post_barrier.srcAccessMask       = vk::AccessFlagBits2::eTransferWrite;
	post_barrier.dstStageMask        = vk::PipelineStageFlagBits2::eAllCommands;
	post_barrier.dstAccessMask       = vk::AccessFlagBits2::eHostRead | vk::AccessFlagBits2::eMemoryRead;
	post_barrier.oldLayout           = vk::ImageLayout::eTransferDstOptimal;
	post_barrier.newLayout           = vk::ImageLayout::eTransferDstOptimal;
	post_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	post_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	post_barrier.image               = kfd_in_image_;
	post_barrier.subresourceRange    = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	dep.pImageMemoryBarriers         = &post_barrier;
	cmd.pipelineBarrier2(dep);

	const uint64_t tick = parts_.scheduler.Submit();
	real.present_tick   = std::max(real.present_tick, tick);
	parts_.scheduler.Wait(tick);
	return true;
}

bool Fsr3Driver::BlitKfdOutput(Frame& generated, uint32_t src_w, uint32_t src_h) {
	if (!kfd_out_image_ || !generated.image.image) return false;
	const vk::CommandBuffer cmd = parts_.scheduler.BeginCommand().Handle();

	vk::ImageMemoryBarrier2 src_barrier {};
	src_barrier.srcStageMask        = vk::PipelineStageFlagBits2::eAllCommands;
	src_barrier.srcAccessMask       = vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eHostWrite;
	src_barrier.dstStageMask        = vk::PipelineStageFlagBits2::eTransfer;
	src_barrier.dstAccessMask       = vk::AccessFlagBits2::eTransferRead;
	src_barrier.oldLayout           = kfd_out_inited_ ? vk::ImageLayout::eTransferSrcOptimal : vk::ImageLayout::eUndefined;
	src_barrier.newLayout           = vk::ImageLayout::eTransferSrcOptimal;
	src_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	src_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	src_barrier.image               = kfd_out_image_;
	src_barrier.subresourceRange    = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	vk::DependencyInfo dep {};
	dep.imageMemoryBarrierCount = 1;
	dep.pImageMemoryBarriers    = &src_barrier;
	cmd.pipelineBarrier2(dep);
	kfd_out_inited_ = true;

	generated.Transit(cmd, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);

	vk::ImageBlit region {};
	region.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
	region.dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
	region.srcOffsets[1]  = vk::Offset3D {static_cast<int32_t>(src_w), static_cast<int32_t>(src_h), 1};
	region.dstOffsets[1]  = vk::Offset3D {static_cast<int32_t>(generated.image.extent.width),
	                                      static_cast<int32_t>(generated.image.extent.height), 1};
	cmd.blitImage(kfd_out_image_, vk::ImageLayout::eTransferSrcOptimal, generated.image.image,
	              vk::ImageLayout::eTransferDstOptimal, region, vk::Filter::eLinear);

	vk::ImageMemoryBarrier2 dst_barrier {};
	dst_barrier.srcStageMask        = vk::PipelineStageFlagBits2::eTransfer;
	dst_barrier.srcAccessMask       = vk::AccessFlagBits2::eTransferWrite;
	dst_barrier.dstStageMask        = vk::PipelineStageFlagBits2::eAllCommands;
	dst_barrier.dstAccessMask       = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
	dst_barrier.oldLayout           = vk::ImageLayout::eTransferDstOptimal;
	dst_barrier.newLayout           = vk::ImageLayout::eGeneral;
	dst_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	dst_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	dst_barrier.image               = generated.image.image;
	dst_barrier.subresourceRange    = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	dep.pImageMemoryBarriers        = &dst_barrier;
	cmd.pipelineBarrier2(dep);

	generated.image.state = {vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite, vk::ImageLayout::eGeneral};
	const uint64_t tick   = parts_.scheduler.Submit();
	kfd_blit_tick_        = tick;
	generated.present_tick = tick;
	return true;
}

bool Fsr3Driver::TryKfdGenerate(Frame& real, Between* out) {
	auto note_skip = [&](const char* why) {
		if (!kfd_skip_logged_) {
			kfd_skip_logged_ = true;
			std::fprintf(stderr, "[KFD FG] skipped (%s), using Vulkan FSR 3\n", why);
		}
	};
	if (!kfd_wanted_ || kfd_failed_) {
		if (!kfd_wanted_) note_skip(TheKept().settings.dump.dir.empty() ? "KYTY_FRAMEGEN_KFD=0" : "dump enabled");
		return false;
	}
	if (!Kfd::Engine::Available()) {
		note_skip("KFD fd not available");
		return false;
	}
	if (real.IsHdr() || real.image.format != vk::Format::eR8G8B8A8Unorm) {
		if (kfd_engine_ != nullptr) {
			ResetKfd();
			kfd_reset_ = true;
		}
		note_skip(real.IsHdr() ? "HDR frame" : "non-RGBA8 format");
		return false;
	}
	const Picture::Size frame_size {real.image.extent.width, real.image.extent.height};
	if (!Fsr3::LargeEnough(frame_size)) {
		if (kfd_engine_ != nullptr) {
			kfd_reset_ = true;
			*out       = {};
			return true;
		}
		return false;
	}

	Picture::FrameGen::GuideFrame f {};
	if (!kGuides.take(kfd_last_boundary_, &f, real.fg_boundary)) {
		kfd_reset_ = true;
		*out       = {};
		return true;
	}
	auto release_guides = [&] { kGuides.release(f.set); };

	if (f.seq != kfd_last_boundary_ + 1 || f.reset) kfd_reset_ = true;
	kfd_last_boundary_ = f.seq;

	if (!Fsr3::GuidesUsable(f)) {
		release_guides();
		kfd_reset_ = true;
		*out       = {};
		return true;
	}
	uint64_t       guide_gen = 0;
	const uint64_t guide_va  = NativeUpscaler::FgBufferVa(&guide_gen);
	if (guide_va == 0) {
		release_guides();
		kfd_reset_ = true;
		*out       = {};
		return true;
	}
	if (guide_gen != kfd_guide_gen_) {
		kfd_guide_gen_ = guide_gen;
		kfd_reset_     = true;
	}

	const auto&         settings = TheKept().settings;
	const Picture::Size work     = Fsr3::IsShrunk(frame_size, settings.working_height) ? Fsr3::ShrunkSize(frame_size, settings.working_height) : frame_size;
	const uint32_t      depth_flags = kfd_depth_.Settled(kGuides.depth_flags(), kfd_engine_ != nullptr);
	const uint32_t      gw          = std::max(f.capacity_w, f.depth.width);
	const uint32_t      gh          = std::max(f.capacity_h, f.depth.height);

	if (kfd_engine_ == nullptr || kfd_w_ != work.w || kfd_h_ != work.h || kfd_gw_ != gw || kfd_gh_ != gh || kfd_flags_ != depth_flags) {
		ResetKfd();
		auto engine = std::make_unique<Kfd::Engine>();
		if (!engine->Start(work.w, work.h, gw, gh, depth_flags, Fsr3::Fallbacks(settings)) ||
		    !ImportKfdImage(engine->ExportInput(), vk::ImageUsageFlagBits::eTransferDst, &kfd_in_image_, &kfd_in_memory_) ||
		    !ImportKfdImage(engine->ExportResult(), vk::ImageUsageFlagBits::eTransferSrc, &kfd_out_image_, &kfd_out_memory_)) {
			release_guides();
			ResetKfd();
			kfd_failed_ = true;
			std::fprintf(stderr, "[KFD FG] init failed (%ux%u, guides %ux%u, flags %u), falling back to Vulkan FSR 3\n",
			             work.w, work.h, gw, gh, depth_flags);
			*out = {};
			return true;
		}
		kfd_in_inited_  = false;
		kfd_out_inited_ = false;
		kfd_engine_     = std::move(engine);
		kfd_w_          = work.w;
		kfd_h_          = work.h;
		kfd_gw_         = gw;
		kfd_gh_         = gh;
		kfd_flags_      = depth_flags;
		kfd_reset_      = true;
		kfd_frame_id_   = 0;
		NativeUpscaler::FgWorks();
	}

	Kfd::Surface in_surf {};
	double       in_blit_ms = 0.0;
	const bool   lent_in    = real.lender != nullptr && real.loan_address != 0 && real.loan_size != 0;
	if (lent_in) {
		auto lent = kfd_surfaces_.UseLent(real.loan_address, frame_size.w, frame_size.h);
		if (!lent) {
			release_guides();
			ResetKfd();
			kfd_failed_ = true;
			std::fprintf(stderr, "[KFD FG] failed to bind lent input surface, falling back to Vulkan FSR 3\n");
			*out = {};
			return true;
		}
		in_surf = *lent;
	} else {
		const auto bt0 = std::chrono::steady_clock::now();
		if (!BlitKfdInput(real, work.w, work.h)) {
			release_guides();
			ResetKfd();
			kfd_failed_ = true;
			std::fprintf(stderr, "[KFD FG] failed to blit input surface, falling back to Vulkan FSR 3\n");
			*out = {};
			return true;
		}
		in_blit_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - bt0).count();
	}

	if (kfd_blit_tick_ != 0) {
		parts_.scheduler.Wait(kfd_blit_tick_);
		kfd_blit_tick_ = 0;
	}

	const auto   t0 = std::chrono::steady_clock::now();
	const bool   ok = kfd_engine_->Run(in_surf, Kfd::Surface {}, f, guide_va, kfd_reset_, real.IsLinear());
	const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	release_guides();

	if (!ok) {
		ResetKfd();
		kfd_failed_ = true;
		std::fprintf(stderr, "[KFD FG] dispatch failed, falling back to Vulkan FSR 3\n");
		*out = {};
		return true;
	}

	Frame* generated = nullptr;
	if (!kfd_reset_) {
		generated = &NewGenerated(parts_.graphics, parts_.frames, real);
		if (!CanBeOutput(*generated) || !BlitKfdOutput(*generated, work.w, work.h)) {
			parts_.frames.Release(generated);
			generated = nullptr;
		}
	}

	const bool log_copied = !lent_in && kfd_copied_logged_ < 4;
	if (TheKept().frames_told++ < 6 || log_copied || kfd_frame_id_ % 1800 == 0) {
		if (log_copied) kfd_copied_logged_++;
		std::fprintf(stderr,
		             "[KFD FG] frame %llu (boundary %llu): %ux%u -> %ux%u, guides %ux%u (1/%u), hudless=%u, %.2f ms (in=%s %.2f ms)%s\n",
		             static_cast<unsigned long long>(kfd_frame_id_), static_cast<unsigned long long>(f.seq),
		             frame_size.w, frame_size.h, work.w, work.h, f.depth.width, f.depth.height, f.factor,
		             f.hudless_ok ? 1u : 0u, ms, lent_in ? "lent" : "blit", in_blit_ms, kfd_reset_ ? " (history reset)" : "");
	}

	const bool shown = !kfd_reset_ && generated != nullptr;
	kfd_frame_id_++;
	kfd_reset_ = false;
	if (shown) {
		*out = {.picture = generated, .given = true};
		return true;
	}
	if (generated != nullptr) parts_.frames.Release(generated);
	*out = {.picture = nullptr, .given = true};
	return true;
}

Driver::Between Fsr3Driver::Generate(Frame& real) {
	if (uint64_t& flips = TheKept().flips; ++flips <= 3 || flips % 600 == 0) {
		std::fprintf(stderr, "[frame generation] input %llu: format=%u hdr=%u blank=%u usage=0x%x guides=%lld\n",
		             static_cast<unsigned long long>(flips), static_cast<unsigned>(real.image.format), real.IsHdr() ? 1u : 0u,
		             real.blank ? 1u : 0u, static_cast<unsigned>(static_cast<VkImageUsageFlags>(real.image.usage)),
		             static_cast<long long>(real.fg_boundary)); // (-1: it has none)
	}
	if (!CanBeInput(real)) {
		Reset();
		return {};
	}
	if (Between kfd_out {}; TryKfdGenerate(real, &kfd_out)) {
		return kfd_out;
	}
	generator_.SetHdr(real.IsHdr());
	const vk::CommandBuffer command = parts_.scheduler.BeginCommand().Handle();
	// (KYTY_PRESENT_GPU_TIMES) Frame generation's own GPU time: its inputs (Begin) and its interpolation (Record), the
	// diagnostic dump's copies left out. A frame Begin refuses leaves its record incomplete: counted as skipped.
	auto&          times  = PresentGpuTimes::Get();
	const uint32_t record = PresentGpuTimes::On() ? times.Begin(parts_.graphics, command, 2) : PresentGpuTimes::kNone;
	real.Transit(command, vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead);
	const auto source    = Real(real);
	Frame*     generated = nullptr;
	bool       made      = false;
	if (generator_.Begin(command, source)) {
		times.Mark(command, record, 1);
		generated = &NewGenerated(parts_.graphics, parts_.frames, real);
		real.Transit(command, vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
		generated->Transit(command, vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderWrite);
		const auto output = Output(*generated);
		made              = CanBeOutput(*generated) && generator_.Record(command, source, output);
		times.Mark(command, record, 2);
		dumping_               = made && generator_.DumpRecord(command, source, output);
		generated->image.state = {vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderWrite, vk::ImageLayout::eGeneral};
	}
	// (Submitted even when nothing was generated: the recorded transitions are the frames' tracked state.)
	const uint64_t tick = parts_.scheduler.Submit();
	Submitted(tick);
	real.present_tick = std::max(real.present_tick, tick); // read by this submission
	if (generated != nullptr) generated->present_tick = tick;
	if (made) return {.picture = generated, .given = true};
	if (generated != nullptr) parts_.frames.Release(generated);
	return {.given = true};
}

bool Fsr3Driver::Give(vk::CommandBuffer command, Frame& a, Frame& b, const Picture::FrameGen::GuideFrame& guides, bool follows) {
	b.Transit(command, vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead);
	a.Transit(command, vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
	const auto previous = Real(a);
	generator_.SetHdr(b.IsHdr());
	return generator_.Advance(command, follows ? &previous : nullptr, Real(b), guides, !follows);
}

bool Fsr3Driver::GenerateAt(vk::CommandBuffer command, Frame& b, Frame& generated, float phase) {
	b.Transit(command, vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
	const auto real = Real(b), output = Output(generated);
	const bool made = CanBeOutput(generated) && generator_.Generate(command, real, output, phase);
	dumping_        = made && generator_.DumpRecord(command, real, output);
	return made;
}

void Fsr3Driver::Submitted(uint64_t tick) {
	generator_.Submitted(tick);
	if (!std::exchange(dumping_, false)) return;
	parts_.scheduler.Wait(tick);
	generator_.DumpWrite();
}

} // namespace

std::unique_ptr<Driver> MakeFsr3Driver(const DriverParts& parts) {
	return std::make_unique<Fsr3Driver>(parts);
}

} // namespace Libs::Graphics::FrameGen

#else // picture/framegen/fsr3 is not in this build (CMakeLists.txt): frame generation needs the native GPU path's guides

namespace Libs::Graphics::FrameGen {
std::unique_ptr<Driver> MakeFsr3Driver(const DriverParts&) {
	return nullptr;
}
} // namespace Libs::Graphics::FrameGen

#endif

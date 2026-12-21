#include "graphics/native_gpu/upscaler/pssrLive.h"
#include "common/quietPlay.h"
#include "diagnostics/criticalPath.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/threads.h"
#include "gpu_blit_shaders/gpu_blit_fs_triangle_spv.h"
#include "gpu_blit_shaders/gpu_video_out_overlay_spv.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/presentSource.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/presentation/externalOverlay.h"
#include "graphics/presentation/openxrHeadset.h"
#include "graphics/presentation/performanceOverlay.h"
#include "graphics/presentation/presenter.h"
#include "graphics/presentation/vrr.h"
#include "graphics/native_gpu/nativeShadow.h"
#include "graphics/presentation/systemOverlay.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/presentation/window/directPresent.h"
#include "graphics/presentation/window/frameGen.h"
#include "graphics/presentation/window/framePoolPolicy.h"
#include "graphics/presentation/window/makoFrameGen.h"
#include "graphics/presentation/window/makoRuntime.h"
#include "graphics/presentation/window/makoVariant.h"
#include "graphics/native_gpu/imagePipeline.h"
#include "graphics/presentation/window/windowInternal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <future>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <limits>
#include <memory>
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#include <bit>
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <vulkan/vk_platform.h>

// IWYU pragma: no_include <intrin.h>

namespace Libs::Graphics {

struct Presenter::Frame {
	VulkanImage   image;
	vk::ImageView view         = nullptr;
	uint64_t      present_tick = 0;
	uint64_t      last_acquire = 0; // the pool's acquisition count when this frame was last handed out
	bool          busy         = false;
	uint32_t      source_flags = 0;
	bool          blank        = false;
	bool          fg_generated = false;
	Frame*        fg_detail    = nullptr; // fixed pair only, held busy as the pending real until main is replaced
	uint64_t      fg_parent    = 0; // trace only: newer real boundary for a generated image
	uint64_t      fg_boundary  = 0; // frame generation: the boundary whose guides are this frame's (SetFrameGuides)

	[[nodiscard]] bool IsHdr() const { return (source_flags & 4u) != 0; }
	[[nodiscard]] bool IsLinear() const { return (source_flags & 8u) != 0; }
	bool Configure(GraphicContext& graphics, vk::Extent2D extent, vk::Format format, bool optional = false);
	void Transit(vk::CommandBuffer command, vk::ImageLayout layout, vk::AccessFlags2 access);
	void CopyFrom(CommandBuffer& command, Image& source);
	void CopyFromImported(CommandBuffer& command, vk::Image source, vk::Extent2D extent, uint32_t queue_family);
	void Clear(CommandBuffer& command, const vk::ClearColorValue& color);
};

// KYTY_FRAMEPOOL_GROW=1 (from superkeka's dev, e642d23b, txjc #58): Acquire takes the free frame whose presentation
// is the oldest, and while that presentation is still on the GPU it allocates another frame (up to kGrowCap in the
// pool) instead of waiting for it. Off by default on the bc250 line until measured on its titles; off, Acquire takes
// the oldest compatible free frame and waits for its presentation, and the pool grows only when no frame is free.
// Ignored while frame generation is on: growing moved the GPU backpressure onto PresentThread::AcquireNextImage
// (5.8-16.4 ms late VRR vblanks under 2x FSR 3 FG) and its any-size fallback took 4K real-frame slots for 1440p
// generated output, so FG keeps the default pool (FramePool::GrowActive).
static bool FramePoolGrowEnabled() {
	static const bool enabled = [] {
		const char* v = std::getenv("KYTY_FRAMEPOOL_GROW");
		return v != nullptr && v[0] == '1' && v[1] == '\0';
	}();
	return enabled;
}

class FramePool final {
public:
	FramePool(WindowContext& window, CommandScheduler& scheduler)
	    : m_window(window), m_scheduler(scheduler) {}
	~FramePool() {
		m_scheduler.Wait(m_scheduler.CurrentTick() - 1);
		for (auto& frame: m_frames) {
			m_window.graphic_ctx.device.destroyImageView(frame->view, nullptr);
			if (frame->image.image != nullptr) {
				m_window.graphic_ctx.DeleteImage(frame->image);
			}
		}
	}
	KYTY_CLASS_NO_COPY(FramePool);

	void Initialize(uint32_t count, vk::Format format) {
		Common::LockGuard lock(m_mutex);
		m_format = format;
		m_frames.reserve(count);
		m_free.reserve(count);
		for (uint32_t i = 0; i < count; i++) {
			auto frame = std::make_unique<Presenter::Frame>();
			m_free.push_back(frame.get());
			m_frames.push_back(std::move(frame));
		}
	}

	void SetFormat(vk::Format format) {
		Common::LockGuard lock(m_mutex);
		m_format = format;
	}

	vk::Format GetFormat() {
		Common::LockGuard lock(m_mutex);
		return m_format;
	}

	Presenter::Frame* Acquire(vk::Extent2D extent, vk::Format format, bool ahead = false) {
		namespace Policy = FramePoolPolicy;
		const auto compatible = [&](const Presenter::Frame* f) {
			return f->image.extent.width == extent.width && f->image.extent.height == extent.height &&
			       f->image.format == format;
		};
		const auto tick_of = [](const Presenter::Frame* f) { return f->present_tick; };
		m_mutex.Lock();
		if (ahead && m_free.empty()) {
			m_mutex.Unlock();
			return nullptr;
		}
		std::vector<Presenter::Frame*>::iterator pick;
		if (!ahead && GrowActive()) {
			constexpr size_t kGrowCap = 5;
			// The oldest compatible free frame (smallest present_tick): GuestGpu reuses a frame whose presentation
			// already completed rather than stalling behind PresentThread.
			pick = Policy::PickOldest(m_free.begin(), m_free.end(), compatible, tick_of);
			if (pick == m_free.end()) {
				// No free frame of this size: an imageless one (freed idle) costs no other size its slot.
				pick = std::ranges::find_if(m_free, [](const auto* f) { return f->image.image == nullptr; });
			}
			if (pick == m_free.end() && m_frames.size() >= kGrowCap) {
				// At the cap only: reconfigure the oldest free frame of another size. Below it a fresh frame is
				// allocated instead, so alternating sizes do not thrash each other's images.
				pick = Policy::PickOldest(m_free.begin(), m_free.end(), [](const auto*) { return true; }, tick_of);
			}
			// If the picked frame's presentation is still in flight on the GPU, allocate another frame
			// (up to kGrowCap) instead of blocking GuestGpu for 16-50 ms on m_scheduler.Wait.
			if (pick != m_free.end() && !m_scheduler.IsFree((*pick)->present_tick) &&
			    m_frames.size() < kGrowCap) {
				pick = m_free.end();
			}
			if (pick == m_free.end()) {
				auto frame = std::make_unique<Presenter::Frame>();
				m_free.push_back(frame.get());
				m_frames.push_back(std::move(frame));
				pick = std::prev(m_free.end());
			}
		} else {
			// A synchronized flip may need more frames than the swapchain has images.
			// Queue capacity bounds growth; waiting here can prevent its master from recording.
			if (m_free.empty()) {
				auto frame = std::make_unique<Presenter::Frame>();
				m_free.push_back(frame.get());
				m_frames.push_back(std::move(frame));
			}
			// The oldest compatible free frame, so frames rotate evenly through completed presentations instead of
			// waiting behind a busy slot while a finished one of the same size is free.
			pick = Policy::PickOldest(
			    m_free.begin(), m_free.end(),
			    [&](const Presenter::Frame* f) { return compatible(f) && (!ahead || m_scheduler.IsFree(f->present_tick)); },
			    tick_of);
			if (ahead && pick == m_free.end()) {
				m_mutex.Unlock();
				return nullptr;
			}
			if (pick == m_free.end()) {
				pick = std::ranges::find_if(m_free, [](const auto* frame) { return frame->image.image == nullptr; });
			}
			if (pick == m_free.end() && m_frames.size() < 6) {
				auto fresh = std::make_unique<Presenter::Frame>();
				m_free.push_back(fresh.get());
				m_frames.push_back(std::move(fresh));
				pick = std::prev(m_free.end());
			}
		}
		auto* frame = pick == m_free.end() ? m_free.back() : *pick;
		if (pick != m_free.end()) {
			*pick = m_free.back();
		}
		m_free.pop_back();
		frame->busy         = true;
		frame->fg_generated = false;
		frame->fg_detail    = nullptr;
		frame->last_acquire = ++m_acquisitions;
		// Idle frames of a size or format nobody acquired for ~2 s (the startup's blank frames in the swapchain's
		// format, a mode the title left) give their image back: each is a whole frame of GPU memory, which is RAM
		// here. A size still in use is kept even when this free frame of it is idle: under 2x frame generation the
		// 4K real frames and 1440p generated ones alternate, and freeing one cost a CreateImage stall mid-play.
		// The frame just handed out counts as the requested size (Configure is about to give it that).
		std::vector<Presenter::Frame*> stale;
		for (auto* f: m_free) {
			if (f->image.image == nullptr || !Policy::IdleFor(m_acquisitions, f->last_acquire) || compatible(f) ||
			    !m_scheduler.IsFree(f->present_tick)) {
				continue;
			}
			const auto same_key = [&](const std::unique_ptr<Presenter::Frame>& o) {
				if (o.get() == frame) {
					return false; // the requested size, which f is not (compatible(f) was skipped above)
				}
				return o->image.image != nullptr && o->image.extent.width == f->image.extent.width &&
				       o->image.extent.height == f->image.extent.height && o->image.format == f->image.format;
			};
			if (!Policy::KeyRecentlyAcquired(m_frames, m_acquisitions, same_key,
			                                 [](const std::unique_ptr<Presenter::Frame>& o) { return o->last_acquire; })) {
				stale.push_back(f);
			}
		}
		for (auto* f: stale) {
			std::fprintf(stderr, "presenter: idle %ux%u frame (format %d) freed\n", f->image.extent.width, f->image.extent.height,
			             static_cast<int>(f->image.format));
			m_window.graphic_ctx.device.destroyImageView(f->view, nullptr);
			f->view = nullptr;
			m_window.graphic_ctx.DeleteImage(f->image); // (image.image null: the next Configure recreates it)
		}
		m_mutex.Unlock();

		if (!ahead) m_scheduler.Wait(frame->present_tick);
		return frame;
	}

	void Release(Presenter::Frame* frame) {
		Common::LockGuard lock(m_mutex);
		if (!frame->busy) {
			EXIT("prepared frame was released twice\n");
		}
		frame->busy = false;
		m_free.push_back(frame);
	}

	// Frees idle GPU frames in the free list so FG / resolution switches return their RAM/GTT immediately.
	// Keeps at most one free frame matching `keep_extent` (if non-zero) to avoid reallocating on the next flip.
	void TrimIdle(vk::Extent2D keep_extent = {}) {
		Common::LockGuard lock(m_mutex);
		bool              kept  = keep_extent.width == 0 || keep_extent.height == 0;
		size_t            freed = 0;
		uint64_t          bytes = 0;
		for (auto* f: m_free) {
			if (f->image.image == nullptr || !m_scheduler.IsFree(f->present_tick)) {
				continue;
			}
			if (!kept && f->image.extent.width == keep_extent.width && f->image.extent.height == keep_extent.height) {
				kept = true;
				continue;
			}
			bytes += static_cast<uint64_t>(f->image.extent.width) * f->image.extent.height * 4u;
			if (f->view != nullptr) {
				m_window.graphic_ctx.device.destroyImageView(f->view, nullptr);
				f->view = nullptr;
			}
			m_window.graphic_ctx.DeleteImage(f->image);
			++freed;
		}
		if (freed > 0) {
			std::fprintf(stderr, "presenter: trimmed %zu idle frame(s) (~%llu MiB)\n", freed,
			             static_cast<unsigned long long>(bytes >> 20u));
		}
	}

private:
	// KYTY_FRAMEPOOL_GROW=1 applies only while frame generation is off (see FramePoolGrowEnabled).
	static bool GrowActive() { return FramePoolGrowEnabled() && !FrameGen::Enabled(); }

	WindowContext&                                 m_window;
	CommandScheduler&                              m_scheduler;
	Common::Mutex                                  m_mutex;
	std::vector<std::unique_ptr<Presenter::Frame>> m_frames;
	std::vector<Presenter::Frame*>                 m_free;
	vk::Format                                     m_format = vk::Format::eUndefined;
	uint64_t                                       m_acquisitions = 0;
};

bool Presenter::Frame::Configure(GraphicContext& graphics, vk::Extent2D extent, vk::Format format, bool optional) {
	if (extent.width == 0 || extent.height == 0 || format == vk::Format::eUndefined) {
		EXIT("unsupported prepared frame, extent=%ux%u format=%d\n", extent.width, extent.height,
		     static_cast<int>(format));
	}
	auto&      dst     = image;
	const auto features = graphics.GetFormatProperties(format).optimalTilingFeatures;
	// While frame generation is on every frame can be its output (a storage image); real frames keep the
	// usage too, so the pool does not reallocate between the two.
	const bool storage    = FrameGen::Enabled() && static_cast<bool>(features & vk::FormatFeatureFlagBits::eStorageImage);
	const bool compatible = dst.image != nullptr && dst.extent.width == extent.width &&
	                        dst.extent.height == extent.height && dst.format == format &&
	                        (!storage || static_cast<bool>(dst.usage & vk::ImageUsageFlagBits::eStorage));
	if (compatible) {
		return true;
	}

	const auto required =
	    vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eSampledImageFilterLinear |
	    vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eTransferSrc |
	    vk::FormatFeatureFlagBits::eTransferDst;
	if ((features & required) != required) {
		EXIT("prepared presentation format lacks optimal blit support: format=%d features=0x%x\n",
		     static_cast<int>(format), static_cast<vk::FormatFeatureFlags::MaskType>(features));
	}

	if (dst.image != nullptr) {
		graphics.device.destroyImageView(view, nullptr);
		view = nullptr;
		graphics.DeleteImage(dst);
	}

	vk::ImageCreateInfo create {};
	create.sType         = vk::StructureType::eImageCreateInfo;
	create.imageType     = vk::ImageType::e2D;
	create.extent        = {extent.width, extent.height, 1};
	create.mipLevels     = 1;
	create.arrayLayers   = 1;
	create.format        = format;
	create.tiling        = vk::ImageTiling::eOptimal;
	create.initialLayout = vk::ImageLayout::eUndefined;
	create.usage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst |
	               vk::ImageUsageFlagBits::eSampled;
	if (storage) {
		create.usage |= vk::ImageUsageFlagBits::eStorage;
	}
	create.sharingMode = vk::SharingMode::eExclusive;
	create.samples     = vk::SampleCountFlagBits::e1;
	if (!graphics.CreateImage(create, dst)) {
		if (optional) return false;
		EXIT("failed to allocate prepared presentation image, extent=%ux%u format=%d\n",
		     extent.width, extent.height, static_cast<int>(format));
	}
	return true;
}

void Presenter::Frame::Transit(vk::CommandBuffer command, vk::ImageLayout layout,
                               vk::AccessFlags2 access) {
	const auto     stage  = (access == vk::AccessFlagBits2::eTransferRead ||
	                         access == vk::AccessFlagBits2::eTransferWrite)
	                            ? vk::PipelineStageFlagBits2::eTransfer
	                            : (access == vk::AccessFlagBits2::eShaderWrite)
	                                ? vk::PipelineStageFlagBits2::eComputeShader
	                                : (access == vk::AccessFlagBits2::eShaderRead)
	                                    ? (vk::PipelineStageFlagBits2::eComputeShader | vk::PipelineStageFlagBits2::eFragmentShader)
	                                    : vk::PipelineStageFlagBits2::eAllCommands;
	constexpr auto writes = vk::AccessFlagBits2::eTransferWrite |
	                        vk::AccessFlagBits2::eShaderWrite | vk::AccessFlagBits2::eMemoryWrite;
	if (image.state.layout == layout && image.state.access_mask == access &&
	    !static_cast<bool>(image.state.access_mask & writes)) {
		return;
	}
	vk::ImageMemoryBarrier2 barrier {};
	barrier.srcStageMask                    = image.state.pl_stage;
	barrier.srcAccessMask                   = image.state.access_mask;
	barrier.dstStageMask                    = stage;
	barrier.dstAccessMask                   = access;
	barrier.oldLayout                       = image.state.layout;
	barrier.newLayout                       = layout;
	barrier.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	barrier.image                           = image.image;
	barrier.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	barrier.subresourceRange.baseMipLevel   = 0;
	barrier.subresourceRange.levelCount     = VK_REMAINING_MIP_LEVELS;
	barrier.subresourceRange.baseArrayLayer = 0;
	barrier.subresourceRange.layerCount     = VK_REMAINING_ARRAY_LAYERS;
	vk::DependencyInfo dependency {};
	dependency.imageMemoryBarrierCount = 1;
	dependency.pImageMemoryBarriers    = &barrier;
	command.pipelineBarrier2(dependency);
	image.state = {stage, access, layout};
}

void Presenter::Frame::CopyFrom(CommandBuffer& command_buffer, Image& source) {
	command_buffer.EndRendering();
	auto command = command_buffer.Handle();
	source.Transit(vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead, {},
	               command);
	Transit(command, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
	vk::ImageCopy copy {};
	copy.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, source.backing.layers};
	copy.dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, image.layers};
	copy.extent         = {std::min(source.backing.extent.width, image.extent.width),
	                       std::min(source.backing.extent.height, image.extent.height), 1};
	EXIT_IF(copy.srcSubresource.layerCount != copy.dstSubresource.layerCount);
	if (source.backing.format == vk::Format::eA2R10G10B10UnormPack32 && image.format == vk::Format::eA2B10G10R10UnormPack32) {
		vk::ImageBlit blit {};
		blit.srcSubresource = copy.srcSubresource;
		blit.dstSubresource = copy.dstSubresource;
		blit.srcOffsets[1] = vk::Offset3D {static_cast<int32_t>(copy.extent.width), static_cast<int32_t>(copy.extent.height), 1};
		blit.dstOffsets[1] = blit.srcOffsets[1];
		command.blitImage(source.backing.image, vk::ImageLayout::eTransferSrcOptimal, image.image,
		                  vk::ImageLayout::eTransferDstOptimal, blit, vk::Filter::eNearest);
	} else {
		command.copyImage(source.backing.image, vk::ImageLayout::eTransferSrcOptimal, image.image,
		                  vk::ImageLayout::eTransferDstOptimal, copy);
	}
}

void Presenter::Frame::CopyFromImported(CommandBuffer& command_buffer, vk::Image source, vk::Extent2D extent, uint32_t queue_family) {
	command_buffer.EndRendering();
	auto command = command_buffer.Handle();
	// The title's GPU writes the buffer and its metadata outside this device: acquired from the external owner each
	// time, contents kept (GENERAL, never UNDEFINED); the texture unit decompresses on the copy's read.
	vk::ImageMemoryBarrier2 barrier {};
	barrier.srcStageMask        = vk::PipelineStageFlagBits2::eAllCommands;
	barrier.srcAccessMask       = vk::AccessFlagBits2::eMemoryWrite;
	barrier.dstStageMask        = vk::PipelineStageFlagBits2::eTransfer;
	barrier.dstAccessMask       = vk::AccessFlagBits2::eTransferRead;
	barrier.oldLayout           = vk::ImageLayout::eGeneral;
	barrier.newLayout           = vk::ImageLayout::eGeneral;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
	barrier.dstQueueFamilyIndex = queue_family;
	barrier.image               = source;
	barrier.subresourceRange    = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	vk::DependencyInfo dependency {};
	dependency.imageMemoryBarrierCount = 1;
	dependency.pImageMemoryBarriers    = &barrier;
	command.pipelineBarrier2(dependency);
	Transit(command, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
	vk::ImageCopy copy {};
	copy.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
	copy.dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
	copy.extent         = {std::min(extent.width, image.extent.width), std::min(extent.height, image.extent.height), 1};
	command.copyImage(source, vk::ImageLayout::eGeneral, image.image, vk::ImageLayout::eTransferDstOptimal, copy);
	// Return ownership before the native producer reuses either plane.
	barrier.srcStageMask = vk::PipelineStageFlagBits2::eTransfer;
	barrier.srcAccessMask = vk::AccessFlagBits2::eTransferRead;
	barrier.dstStageMask = vk::PipelineStageFlagBits2::eNone;
	barrier.dstAccessMask = {};
	barrier.srcQueueFamilyIndex = queue_family;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
	command.pipelineBarrier2(dependency);
}

void Presenter::Frame::Clear(CommandBuffer& command_buffer, const vk::ClearColorValue& color) {
	command_buffer.EndRendering();
	auto command = command_buffer.Handle();
	Transit(command, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
	const vk::ImageSubresourceRange range {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	command.clearColorImage(image.image, vk::ImageLayout::eTransferDstOptimal, &color, 1, &range);
}

class Swapchain final {
public:
	enum class Status : uint8_t { Success, Recreate, SurfaceLost };

	explicit Swapchain(WindowContext& window): m_window(window) {}
	~Swapchain();
	KYTY_CLASS_NO_COPY(Swapchain);

	void                 Create();
	void                 Recreate(bool surface_lost = false);
	// Destroys the swapchain, its images and semaphores once the last present that used them is done,
	// and keeps the surface, the overlay pipeline and the system overlay's Vulkan state for the next
	// Create(). Used while direct flips show the guest's own buffers: the swapchain is then only VRAM
	// and, under gamescope's WSI layer, an override that hides the window's own (Present) content.
	void                 Release(CommandScheduler& scheduler);
	[[nodiscard]] bool   Exists() const noexcept { return m_handle != nullptr; }
	[[nodiscard]] bool   NeedsResize() const;
	[[nodiscard]] Status AcquireNextImage(CommandScheduler& scheduler);
	[[nodiscard]] bool   PrepareSystemOverlay();
	void     RecordPresentCommands(CommandBuffer& command, Presenter::Frame* source,
	                               const Presenter::Layer& overlay, bool draw_system_overlay);
	uint64_t Submit(CommandScheduler& scheduler);
	[[nodiscard]] Status Present(const Presenter::Frame* source);

	[[nodiscard]] vk::PresentModeKHR PresentMode() const noexcept { return m_present_mode; }
	[[nodiscard]] uint32_t ImageCount() const noexcept {
		return static_cast<uint32_t>(m_images.size());
	}
	[[nodiscard]] vk::Extent2D Extent() const noexcept { return m_extent; }
	[[nodiscard]] vk::Format Format() const noexcept { return m_format; }
	[[nodiscard]] bool IsHdrSupported() const noexcept { return m_hdr_supported.load(); }
	[[nodiscard]] bool HdrActive() const noexcept { return m_hdr_active; }
	bool SetHdr(bool hdr) {
		const bool changed = m_hdr_active != (hdr && IsHdrSupported());
		m_hdr_requested = hdr;
		return changed;
	}

private:
	vk::SurfaceFormatKHR SelectFormat();
	void Destroy();
	void DestroyOverlayObjects();
	void DestroySwapchainObjects();
	void DrawLayer(vk::CommandBuffer command, const Presenter::Layer& layer,
	               const vk::Rect2D& rect);

	WindowContext&   m_window;
	vk::SwapchainKHR m_handle = nullptr;
	vk::Format       m_format = vk::Format::eUndefined;
	std::atomic_bool m_hdr_supported {false};
	bool             m_hdr_requested = false;
	bool             m_hdr_active    = false;
	vk::Extent2D     m_extent {};
	// Drawable pixel size observed when this swapchain was created.
	vk::Extent2D                   m_window_extent {};
	std::vector<vk::Image>         m_images;
	std::vector<vk::ImageView>     m_image_views;
	std::vector<vk::Semaphore>     m_image_acquired;
	std::vector<uint64_t>          m_image_acquired_ticks;
	std::vector<vk::Semaphore>     m_render_complete;
	std::unique_ptr<SystemOverlay> m_system_overlay;
	// KYTY_EXTERNAL_OVERLAY_SHM (Vice Suite's menu): prepared at each acquire, drawn when there is a picture.
	std::unique_ptr<ExternalOverlay> m_external_overlay;
	bool                             m_external_draw = false;
	vk::DescriptorSetLayout        m_overlay_descriptors = nullptr;
	vk::PipelineLayout             m_overlay_layout      = nullptr;
	vk::Pipeline                   m_detail_pipeline     = nullptr;
	vk::Pipeline                   m_overlay_pipeline    = nullptr;
	vk::Sampler                    m_overlay_sampler     = nullptr;
	uint32_t                       m_image_index         = 0;
	uint32_t                       m_frame_index         = 0;
	// Image count of a released swapchain whose overlay objects were kept (0: none kept).
	vk::PresentModeKHR             m_present_mode = vk::PresentModeKHR::eFifo;
	uint32_t                       m_kept_image_count    = 0;
};

struct Presenter::Impl {
	explicit Impl(WindowContext& owner)
	    : renderer(*owner.render_context), window(owner), swapchain(owner),
	      present_scheduler(renderer, owner.graphic_ctx), frames(owner, present_scheduler) {
		swapchain.Create();
		frames.Initialize(swapchain.ImageCount(), swapchain.Format());
		NoteSwapchain();
		direct = DirectPresenter::Create(owner.window);
		if (direct != nullptr && hdr_ever.load()) {
			direct->Disable("HDR");
		}
	}

	void RecoverSwapchain(Swapchain::Status status) {
		LOGF("Recovering Vulkan swapchain%s\n",
		     status == Swapchain::Status::SurfaceLost ? " and surface" : "");
		Common::DebugCounters::Add(Common::DebugCounters::Counter::SwapchainRecreations);
		swapchain.Recreate(status == Swapchain::Status::SurfaceLost);
		frames.SetFormat(swapchain.Format());
		NoteSwapchain();
	}

	// An HDR10 swapchain ends direct flips for the session: gamescope stops taking the X window's own
	// commits once the window has had a non-sRGB colour space, and a DRI3 pixmap carries no HDR metadata.
	void NoteSwapchain() {
		if (swapchain.HdrActive() && !hdr_ever.exchange(true) && direct != nullptr) {
			direct->Disable("HDR");
		}
	}

	Image& ResolveSurface(const ImageInfo& info) {
		TextureCache::ImageDesc desc {};
		desc.info                  = info;
		desc.view_info.format      = info.pixel_format;
		desc.view_info.type        = vk::ImageViewType::e2D;
		desc.view_info.aspect      = vk::ImageAspectFlagBits::eColor;
		desc.view_info.base_level  = 0;
		desc.view_info.level_count = 1;
		desc.view_info.base_layer  = 0;
		desc.view_info.layer_count = 1;
		desc.view_info.usage       = vk::ImageUsageFlagBits::eTransferSrc;
		desc.type                  = TextureCache::BindingType::VideoOut;

		auto&      cache      = renderer.GetTextureCache();
		const auto image_id   = cache.FindImage(desc);
		auto&      image      = cache.GetImage(image_id);
		image.usage.video_out = true;
		cache.UpdateImage(image_id);
		return image;
	}
	void Present();

	// Frame generation 2x (window/frameGen.h): a flip shows the generated frame and leaves its real frame
	// here for the next VideoOut tick (PresentPendingReal), one vblank later.
	bool TryFrameGen(Frame& real);
	bool TryMakoFrameGen(Frame& real);
	bool PresentPendingReal();
	// Dynamic frame generation (FrameGen::Dynamic): real frames are queued as they arrive, on vblank ticks; each tick
	// shows the content of `tick - (M - 1)`, M the longest recent gap between real frames in ticks: a real frame
	// when one is there, else one generated at that point between the two around it. 60 real frames a second
	// (M = 1) show as they come; 30 (M = 2) is 2x; 20 (M = 3) 3x; 45 fills every third vblank.
	struct FgReal {
		Frame*                  frame = nullptr;
		uint64_t                tick  = 0;
		bool                    guides_ok = false;
		NativeUpscaler::FgFrame guides {};
		double                  time = 0; // content time in ticks (DynSmooth: where in its tick it arrived, smoothed)
	};
	bool EnqueueDynamic(Frame& real);
	bool DynamicTick();
	MakoFrameGen::Generator* MakoGenerator();
	void FlushDynamic();
	void ShowFrame(Frame* f); // makes `f` the main layer and presents it
	void Unref(Frame* f);     // back to the pool unless queued or shown
	bool Queued(const Frame* f) const {
		for (const auto& r: fg_reals) {
			if (r.frame == f) return true;
		}
		return false;
	}
	void DropPendingReal() {
		if (fg_real != nullptr) {
			frames.Release(fg_real);
			fg_real = nullptr;
		}
	}

	RenderContext&        renderer;
	WindowContext&        window;
	Swapchain             swapchain;
	CommandScheduler      present_scheduler;
	FramePool             frames;
	Common::Mutex         present_mutex;
	std::array<Layer, 2>  layers {};
	std::atomic<uint64_t> presented_overlay_revision {0};
	// Direct flips completed as FLIP since the last Vulkan present.
	std::atomic<uint32_t> direct_streak {0};
	std::atomic_bool      hdr_ever {false};
	std::unique_ptr<FrameGen::Generator> fg;
	// KYTY_FRAMEGEN=mako / mako_dynamic (one at a time with fg): Kyty's MAKO FG runtime or MAKO FG's own program
	// (makoFrameGen.h; which one: the variant, makoVariant.h). A new variant (its epoch) makes a new one.
	std::unique_ptr<MakoFrameGen::Generator> mako;
	uint32_t                             mako_epoch     = 0;
	bool                                 mako_fail_told = false;
	// The dynamic cadence's content clock (DynSmooth): the vblank period and the last tick's time (SteadySec), the
	// last arrival's raw time, the frames' smoothed interval, the latency shown, and what each recent frame needed.
	double                               dyn_period = 0, dyn_tick_t = 0, dyn_prev_raw = 0, dyn_interval = 0, dyn_latency = 1.0;
	std::deque<double>                   dyn_need;
    // Own the asynchronous retirement; its future joins before the presenter/device is destroyed.
    std::future<void> fg_reclaim;
	Frame*                               fg_real = nullptr;
	std::deque<FgReal>                   fg_reals;            // dynamic: arrived real frames, the newest last
	std::deque<uint64_t>                 fg_gaps;             // their recent arrival gaps, in ticks
	uint64_t                             fg_tick   = 0;       // DynamicTick count
	const Frame*                         fg_pair_a = nullptr; // the pair the generator holds (last Advance)
	const Frame*                         fg_pair_b = nullptr;
	bool                                 fg_was_dynamic = false;
	// A flip frame generation could not pair (no guides yet, a history reset): shown again at the next tick
	// all the same, so the title keeps the 2x cadence (half the refresh rate) and stays paired from then on.
	bool                                 fg_repeat = false;
	// Last, so it is destroyed first: its event thread stops before anything else goes.
	std::unique_ptr<DirectPresenter> direct;
};

vk::SurfaceFormatKHR Swapchain::SelectFormat() {
	const auto& formats    = m_window.surface_capabilities.formats;
	auto&       graphics   = m_window.graphic_ctx;
	const auto  hdr_format = std::ranges::find_if(formats, [&](const auto& candidate) {
		return candidate.colorSpace == vk::ColorSpaceKHR::eHdr10St2084EXT &&
		       IsHdrSwapchainFormat(candidate.format) &&
		       static_cast<bool>(
		           graphics.GetFormatProperties(candidate.format).optimalTilingFeatures &
		           vk::FormatFeatureFlagBits::eBlitDst);
	});
	m_hdr_supported        = Config::HdrEnabled() && hdr_format != formats.end();
	m_hdr_active           = m_hdr_requested && IsHdrSupported();
	if (m_hdr_active) {
		return *hdr_format;
	}
	if (Config::HdrEnabled() && !IsHdrSupported()) {
		LOGF("HDR10 surface unavailable; using SDR output\n");
	}
	if (formats.size() == 1 && formats.front().format == vk::Format::eUndefined) {
		return {vk::Format::eR8G8B8A8Unorm, vk::ColorSpaceKHR::eSrgbNonlinear};
	}
	for (const auto& candidate: formats) {
		if (candidate.colorSpace != vk::ColorSpaceKHR::eSrgbNonlinear) {
			continue;
		}
		switch (candidate.format) {
			case vk::Format::eB8G8R8A8Unorm:
			case vk::Format::eR8G8B8A8Unorm: return candidate;
			default: break;
		}
	}
	EXIT("no supported UNORM swapchain format\n");
}

void Swapchain::Create() {
	auto& graphics = m_window.graphic_ctx;
	EXIT_IF(graphics.device == nullptr);
	EXIT_IF(m_window.surface == nullptr);
	const vk::Format kept_format = m_format;

	// Capture the size before querying surface capabilities. If the window changes
	// during creation, the next presentation will detect the newer size.
	{
		Common::LockGuard lock(m_window.mutex);
		m_window_extent = {graphics.screen_width, graphics.screen_height};
	}
	EXIT_IF(m_window_extent.width == 0);
	EXIT_IF(m_window_extent.height == 0);
	m_window.RefreshSurfaceCapabilities();
	const auto& surface = m_window.surface_capabilities;
	EXIT_NOT_IMPLEMENTED(surface.formats.empty());

	m_extent = surface.capabilities.currentExtent;
	if (m_extent.width == std::numeric_limits<uint32_t>::max()) {
		m_extent.width =
		    std::clamp(m_window_extent.width, surface.capabilities.minImageExtent.width,
		               surface.capabilities.maxImageExtent.width);
		m_extent.height =
		    std::clamp(m_window_extent.height, surface.capabilities.minImageExtent.height,
		               surface.capabilities.maxImageExtent.height);
	}
	uint32_t image_count = surface.capabilities.minImageCount + 1;
	if (surface.capabilities.maxImageCount != 0) {
		image_count = std::min(image_count, surface.capabilities.maxImageCount);
	}
	const auto transform =
	    surface.capabilities.supportedTransforms & vk::SurfaceTransformFlagBitsKHR::eIdentity
	        ? vk::SurfaceTransformFlagBitsKHR::eIdentity
	        : surface.capabilities.currentTransform;
	const auto composite =
	    surface.capabilities.supportedCompositeAlpha & vk::CompositeAlphaFlagBitsKHR::eOpaque
	        ? vk::CompositeAlphaFlagBitsKHR::eOpaque
	        : vk::CompositeAlphaFlagBitsKHR::eInherit;

	const auto format = SelectFormat();
	m_format                      = format.format;
	const auto swapchain_features = graphics.GetFormatProperties(m_format).optimalTilingFeatures;
	if (!static_cast<bool>(swapchain_features & vk::FormatFeatureFlagBits::eBlitDst)) {
		EXIT("swapchain format cannot be a blit destination: format=%d\n",
		     static_cast<int>(m_format));
	}
	// A minimized window's surface has no area; presentation creates the swapchain once it has one.
	if (m_extent.width == 0 || m_extent.height == 0) {
		return;
	}

	vk::SwapchainCreateInfoKHR create_info {};
	create_info.sType            = vk::StructureType::eSwapchainCreateInfoKHR;
	create_info.surface          = m_window.surface;
	create_info.minImageCount    = image_count;
	create_info.imageFormat      = format.format;
	create_info.imageColorSpace  = format.colorSpace;
	create_info.imageExtent      = m_extent;
	create_info.imageArrayLayers = 1;
	create_info.imageUsage =
	    vk::ImageUsageFlagBits::eColorAttachment | vk::ImageUsageFlagBits::eTransferDst;
	create_info.imageSharingMode = vk::SharingMode::eExclusive;
	create_info.preTransform     = transform;
	create_info.compositeAlpha   = composite;
	switch (Config::GetPresentMode()) {
		case Config::PresentMode::Mailbox:
			create_info.presentMode = vk::PresentModeKHR::eMailbox;
			break;
		case Config::PresentMode::Immediate:
			create_info.presentMode = vk::PresentModeKHR::eImmediate;
			break;
		case Config::PresentMode::Fifo:
		default: create_info.presentMode = vk::PresentModeKHR::eFifo; break;
	}
	const auto requested_mode = create_info.presentMode;
	if (std::find(surface.present_modes.begin(), surface.present_modes.end(),
	              create_info.presentMode) == surface.present_modes.end()) {
		LOGF("warning: requested present mode is unavailable; falling back to Fifo\n");
		create_info.presentMode = vk::PresentModeKHR::eFifo;
	}
	m_present_mode = create_info.presentMode;
	create_info.clipped = VK_TRUE;
	RequireVulkanSuccess(graphics.device.createSwapchainKHR(&create_info, nullptr, &m_handle),
	                     "vkCreateSwapchainKHR");
	EXIT_IF(m_handle == nullptr);
	if (!Common::QuietPlay() || std::getenv("KYTY_FRAMEGEN_RECONSTRUCT")) {
		std::fprintf(stderr, "Vulkan swapchain: present mode %s (requested %s)\n",
		             vk::to_string(create_info.presentMode).c_str(), vk::to_string(requested_mode).c_str());
	}
	LOGF("Vulkan presentation: %s\n", m_hdr_active ? "HDR10 (PQ)" : "SDR");

	m_images = EnumerateVulkan<vk::Image>(
	    "vkGetSwapchainImagesKHR", [&](uint32_t* count, vk::Image* images) {
		    return graphics.device.getSwapchainImagesKHR(m_handle, count, images);
	    });
	EXIT_NOT_IMPLEMENTED(m_images.empty());

	m_image_views.resize(m_images.size());
	for (size_t i = 0; i < m_images.size(); i++) {
		vk::ImageViewCreateInfo view {};
		view.sType                           = vk::StructureType::eImageViewCreateInfo;
		view.image                           = m_images[i];
		view.viewType                        = vk::ImageViewType::e2D;
		view.format                          = m_format;
		view.components                      = {};
		view.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
		view.subresourceRange.baseArrayLayer = 0;
		view.subresourceRange.baseMipLevel   = 0;
		view.subresourceRange.layerCount     = 1;
		view.subresourceRange.levelCount     = 1;
		RequireVulkanSuccess(graphics.device.createImageView(&view, nullptr, &m_image_views[i]),
		                     "vkCreateImageView");
		EXIT_IF(m_image_views[i] == nullptr);
	}

	vk::SemaphoreCreateInfo semaphore_info {};
	semaphore_info.sType = vk::StructureType::eSemaphoreCreateInfo;
	m_image_acquired.resize(m_images.size());
	m_image_acquired_ticks.assign(m_images.size(), 0);
	m_render_complete.resize(m_images.size());
	for (size_t i = 0; i < m_images.size(); i++) {
		RequireVulkanSuccess(
		    graphics.device.createSemaphore(&semaphore_info, nullptr, &m_image_acquired[i]),
		    "create swapchain image-acquired semaphore");
		RequireVulkanSuccess(
		    graphics.device.createSemaphore(&semaphore_info, nullptr, &m_render_complete[i]),
		    "create swapchain render-complete semaphore");
	}

	// After Release(), the overlay pipeline and the system overlay were built for the released
	// swapchain's format and image count; they stay only if this one has the same.
	if (m_kept_image_count != 0) {
		if (kept_format != m_format || m_kept_image_count != m_images.size()) {
			DestroyOverlayObjects();
		}
		m_kept_image_count = 0;
	}
}

Swapchain::~Swapchain() {
	Destroy();
}

void Swapchain::Destroy() {
	if (m_handle == nullptr && m_image_acquired.empty() && m_render_complete.empty() &&
	    m_image_views.empty() && m_kept_image_count == 0) {
		return;
	}
	auto& graphics = m_window.graphic_ctx;

	{
		Common::LockGuard queue_lock(graphics.queue_mutex);
		RequireVulkanSuccess(graphics.queue.waitIdle(), "wait for swapchain queue");
	}
	DestroyOverlayObjects();
	DestroySwapchainObjects();
	m_format           = vk::Format::eUndefined;
	m_kept_image_count = 0;
}

void Swapchain::Release(CommandScheduler& scheduler) {
	if (m_handle == nullptr) {
		return;
	}
	auto& graphics = m_window.graphic_ctx;
	// The last present command buffer has run once its tick is done. The presentation engine's wait on
	// the render-complete semaphores is queue work too, so the queue is drained as well before the
	// semaphores and the swapchain go; this happens once per switch to direct flips.
	scheduler.Wait(scheduler.CurrentTick() - 1);
	{
		Common::LockGuard queue_lock(graphics.queue_mutex);
		RequireVulkanSuccess(graphics.queue.waitIdle(), "wait for swapchain queue");
	}
	m_kept_image_count = ImageCount();
	DestroySwapchainObjects();
}

void Swapchain::DestroyOverlayObjects() {
	auto& graphics = m_window.graphic_ctx;
	if (m_system_overlay != nullptr) {
		m_system_overlay->ReleaseVulkan();
	}
	if (m_external_overlay != nullptr) {
		m_external_overlay->ReleaseVulkan();
	}
	graphics.device.destroyPipeline(m_detail_pipeline, nullptr);
	m_detail_pipeline = nullptr;
	graphics.device.destroyPipeline(m_overlay_pipeline, nullptr);
	graphics.device.destroyPipelineLayout(m_overlay_layout, nullptr);
	graphics.device.destroyDescriptorSetLayout(m_overlay_descriptors, nullptr);
	graphics.device.destroySampler(m_overlay_sampler, nullptr);
	m_overlay_pipeline    = nullptr;
	m_overlay_layout      = nullptr;
	m_overlay_descriptors = nullptr;
	m_overlay_sampler     = nullptr;
}

void Swapchain::DestroySwapchainObjects() {
	auto& graphics = m_window.graphic_ctx;
	for (const auto semaphore: m_image_acquired) {
		if (semaphore != nullptr) {
			graphics.device.destroySemaphore(semaphore, nullptr);
		}
	}
	for (const auto semaphore: m_render_complete) {
		if (semaphore != nullptr) {
			graphics.device.destroySemaphore(semaphore, nullptr);
		}
	}
	for (const auto view: m_image_views) {
		if (view != nullptr) {
			graphics.device.destroyImageView(view, nullptr);
		}
	}
	if (m_handle != nullptr) {
		graphics.device.destroySwapchainKHR(m_handle, nullptr);
	}

	m_handle        = nullptr;
	m_extent        = {};
	m_window_extent = {};
	m_frame_index   = 0;
	m_images.clear();
	m_image_views.clear();
	m_image_acquired.clear();
	m_image_acquired_ticks.clear();
	m_render_complete.clear();
}

void Swapchain::Recreate(bool surface_lost) {
	Destroy();
	if (surface_lost) {
#if defined(__APPLE__)
		// Surface recreation goes through SDL_Vulkan_CreateSurface, which touches the
		// window's view/layer and must run on the main thread on macOS.
		EXIT_IF(!SDL_RunOnMainThread(
		    [](void* window) { static_cast<WindowContext*>(window)->RecreateSurface(); }, &m_window,
		    true));
#else
		m_window.RecreateSurface();
#endif
	}
	Create();
}

bool Swapchain::NeedsResize() const {
	Common::LockGuard lock(m_window.mutex);
	return m_handle == nullptr || m_window_extent.width != m_window.graphic_ctx.screen_width ||
	       m_window_extent.height != m_window.graphic_ctx.screen_height;
}

Swapchain::Status Swapchain::AcquireNextImage(CommandScheduler& scheduler) {
	m_external_draw = false;
	// Repeated frames can wrap the semaphore ring without acquiring a new source frame.
	// Wait for the submission that consumed this slot before signaling it again.
	scheduler.Wait(m_image_acquired_ticks[m_frame_index]);
	const auto result = m_window.graphic_ctx.device.acquireNextImageKHR(
	    m_handle, std::numeric_limits<uint64_t>::max(), m_image_acquired[m_frame_index], nullptr,
	    &m_image_index);
	switch (result) {
		case vk::Result::eSuccess: break;
		case vk::Result::eSuboptimalKHR:
			LOGF("vkAcquireNextImageKHR returned vk::Result::eSuboptimalKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorOutOfDateKHR:
			LOGF("vkAcquireNextImageKHR returned vk::Result::eErrorOutOfDateKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorUnknown:
			LOGF("vkAcquireNextImageKHR returned vk::Result::eErrorUnknown\n");
			return Status::Recreate;
		case vk::Result::eErrorSurfaceLostKHR:
			LOGF("vkAcquireNextImageKHR returned vk::Result::eErrorSurfaceLostKHR\n");
			return Status::SurfaceLost;
		default: EXIT("vkAcquireNextImageKHR failed: %s\n", vk::to_string(result).c_str());
	}
	if (ExternalOverlay::Configured()) {
		if (m_external_overlay == nullptr) {
			m_external_overlay = std::make_unique<ExternalOverlay>(m_window.graphic_ctx);
		}
		m_external_draw = m_external_overlay->Prepare(scheduler);
	}
	return Status::Success;
}

bool Swapchain::PrepareSystemOverlay() {
	if (m_system_overlay == nullptr) {
		m_system_overlay = std::make_unique<SystemOverlay>(m_window.graphic_ctx);
	}
	return m_system_overlay->PrepareFrame(m_extent, m_format, ImageCount());
}

static vk::Rect2D FitAspect(const vk::Extent3D& source, const vk::Extent2D& target) {
	const uint64_t src_w = std::max(source.width, 1u);
	const uint64_t src_h = std::max(source.height, 1u);
	uint32_t       w     = target.width;
	uint32_t       h     = target.height;
	if (src_w * h > src_h * w) {
		h = std::max<uint32_t>(1, static_cast<uint32_t>(src_h * w / src_w));
	} else {
		w = std::max<uint32_t>(1, static_cast<uint32_t>(src_w * h / src_h));
	}
	return {{static_cast<int32_t>((target.width - w) / 2),
	         static_cast<int32_t>((target.height - h) / 2)},
	        {w, h}};
}

void Swapchain::DrawLayer(vk::CommandBuffer command, const Presenter::Layer& layer,
                          const vk::Rect2D& rect) {
	auto device = m_window.graphic_ctx.device;
	auto& frame = *layer.frame;
	auto* detail = layer.bus == 0 && m_extent == vk::Extent2D {3840, 2160} ? frame.fg_detail : nullptr;
	auto& pipeline = detail ? m_detail_pipeline : m_overlay_pipeline;
	if (m_overlay_layout == nullptr) {
		vk::SamplerCreateInfo sampler {};
		sampler.magFilter    = vk::Filter::eLinear;
		sampler.minFilter    = vk::Filter::eLinear;
		sampler.addressModeU = vk::SamplerAddressMode::eClampToEdge;
		sampler.addressModeV = vk::SamplerAddressMode::eClampToEdge;
		sampler.addressModeW = vk::SamplerAddressMode::eClampToEdge;
		RequireVulkanSuccess(device.createSampler(&sampler, nullptr, &m_overlay_sampler),
		                     "create video-out overlay sampler");
		const vk::DescriptorSetLayoutBinding binding {0, vk::DescriptorType::eCombinedImageSampler,
		                                              1, vk::ShaderStageFlagBits::eFragment};
		vk::DescriptorSetLayoutCreateInfo    descriptors {};
		descriptors.flags        = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR;
		std::array bindings {binding, binding};
		bindings[1].binding = 1;
		descriptors.bindingCount = 2;
		descriptors.pBindings    = bindings.data();
		RequireVulkanSuccess(
		    device.createDescriptorSetLayout(&descriptors, nullptr, &m_overlay_descriptors),
		    "create video-out overlay descriptor layout");
		const vk::PushConstantRange alpha {vk::ShaderStageFlagBits::eFragment, 0, sizeof(uint32_t)};
		vk::PipelineLayoutCreateInfo layout {};
		layout.setLayoutCount         = 1;
		layout.pSetLayouts            = &m_overlay_descriptors;
		layout.pushConstantRangeCount = 1;
		layout.pPushConstantRanges    = &alpha;
		RequireVulkanSuccess(device.createPipelineLayout(&layout, nullptr, &m_overlay_layout),
		                     "create video-out overlay pipeline layout");
	}
	if (!pipeline) {
		const auto vertex   = CompileSPV(GPU_BLIT_FS_TRIANGLE_SPV, device);
		const auto fragment = CompileSPV(GPU_VIDEO_OUT_OVERLAY_SPV, device);
		std::array<vk::PipelineShaderStageCreateInfo, 2> stages {};
		stages[0].stage  = vk::ShaderStageFlagBits::eVertex;
		stages[0].module = vertex;
		stages[0].pName  = "main";
		stages[1].stage  = vk::ShaderStageFlagBits::eFragment;
		stages[1].module = fragment;
		stages[1].pName  = "main";
		vk::PipelineVertexInputStateCreateInfo   vertex_input {};
		vk::PipelineInputAssemblyStateCreateInfo assembly {};
		assembly.topology = vk::PrimitiveTopology::eTriangleList;
		vk::PipelineViewportStateCreateInfo viewport {};
		viewport.viewportCount = 1;
		viewport.scissorCount  = 1;
		vk::PipelineRasterizationStateCreateInfo rasterization {};
		rasterization.lineWidth = 1.0f;
		vk::PipelineMultisampleStateCreateInfo multisample {};
		multisample.rasterizationSamples = vk::SampleCountFlagBits::e1;
		vk::PipelineColorBlendAttachmentState attachment {};
		attachment.blendEnable         = detail ? VK_FALSE : VK_TRUE;
		attachment.srcColorBlendFactor = vk::BlendFactor::eOne;
		attachment.dstColorBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha;
		attachment.srcAlphaBlendFactor = vk::BlendFactor::eOne;
		attachment.dstAlphaBlendFactor = vk::BlendFactor::eOneMinusSrcAlpha;
		attachment.colorWriteMask = vk::ColorComponentFlagBits::eR |
		                            vk::ColorComponentFlagBits::eG |
		                            vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA;
		vk::PipelineColorBlendStateCreateInfo blend {};
		blend.attachmentCount = 1;
		blend.pAttachments    = &attachment;
		const std::array dynamic_states {vk::DynamicState::eViewport, vk::DynamicState::eScissor};
		vk::PipelineDynamicStateCreateInfo dynamic {};
		dynamic.dynamicStateCount = static_cast<uint32_t>(dynamic_states.size());
		dynamic.pDynamicStates    = dynamic_states.data();
		vk::PipelineRenderingCreateInfo rendering {};
		rendering.colorAttachmentCount    = 1;
		rendering.pColorAttachmentFormats = &m_format;
		vk::GraphicsPipelineCreateInfo create {};
		create.pNext               = &rendering;
		create.stageCount          = static_cast<uint32_t>(stages.size());
		create.pStages             = stages.data();
		create.pVertexInputState   = &vertex_input;
		create.pInputAssemblyState = &assembly;
		create.pViewportState      = &viewport;
		create.pRasterizationState = &rasterization;
		create.pMultisampleState   = &multisample;
		create.pColorBlendState    = &blend;
		create.pDynamicState       = &dynamic;
		create.layout              = m_overlay_layout;
		RequireVulkanSuccess(
		    device.createGraphicsPipelines(nullptr, 1, &create, nullptr, &pipeline),
		    "create video-out overlay pipeline");
		device.destroyShaderModule(fragment, nullptr);
		device.destroyShaderModule(vertex, nullptr);
	}
	const auto viewOf = [&](Presenter::Frame& f) {
		if (!f.view) {
			vk::ImageViewCreateInfo view {};
			view.image            = f.image.image;
			view.viewType         = vk::ImageViewType::e2D;
			view.format           = f.image.format;
			view.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
			RequireVulkanSuccess(device.createImageView(&view, nullptr, &f.view), "create video-out image view");
		}
		return vk::DescriptorImageInfo {m_overlay_sampler, f.view, vk::ImageLayout::eShaderReadOnlyOptimal};
	};
	const std::array images {viewOf(frame), viewOf(detail ? *detail : frame)};
	std::array<vk::WriteDescriptorSet, 2> writes {};
	for (uint32_t k = 0; k < writes.size(); ++k) {
		writes[k].dstBinding      = k;
		writes[k].descriptorCount = 1;
		writes[k].descriptorType  = vk::DescriptorType::eCombinedImageSampler;
		writes[k].pImageInfo      = &images[k];
	}
	command.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, m_overlay_layout, 0, 2, writes.data());
	// The main bus ignores alpha.
	const uint32_t flags = (layer.premultiplied_alpha ? 1u : 0u) | (m_hdr_active ? 2u : 0u) |
	                       frame.source_flags | (layer.bus == 0 ? 16u : 0u) | (detail ? 32u : 0u);
	command.pushConstants(m_overlay_layout, vk::ShaderStageFlagBits::eFragment, 0,
	                      sizeof(flags), &flags);
	command.bindPipeline(vk::PipelineBindPoint::eGraphics, pipeline);
	vk::RenderingAttachmentInfo attachment {};
	attachment.imageView   = m_image_views[m_image_index];
	attachment.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
	attachment.loadOp      = detail && rect.extent == m_extent ? vk::AttachmentLoadOp::eDontCare : vk::AttachmentLoadOp::eLoad;
	attachment.storeOp     = vk::AttachmentStoreOp::eStore;
	vk::RenderingInfo rendering {};
	rendering.renderArea.extent    = m_extent;
	rendering.layerCount           = 1;
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachments    = &attachment;
	command.beginRendering(&rendering);
	const vk::Viewport viewport {static_cast<float>(rect.offset.x),
	                             static_cast<float>(rect.offset.y),
	                             static_cast<float>(rect.extent.width),
	                             static_cast<float>(rect.extent.height),
	                             0.0f,
	                             1.0f};
	command.setViewport(0, 1, &viewport);
	command.setScissor(0, 1, &rect);
	command.draw(3, 1, 0, 0);
	command.endRendering();
}

void Swapchain::RecordPresentCommands(CommandBuffer& command, Presenter::Frame* source,
                                      const Presenter::Layer& overlay, bool draw_system_overlay) {
	auto       vk_command      = command.Handle();
	const bool reconstruct = source && source->fg_detail && m_extent == vk::Extent2D {3840, 2160};
	const bool convert_source = reconstruct || (source && VideoOutSourceNeedsDraw(source->source_flags, m_hdr_active));
	if (reconstruct) {
		source->fg_detail->Transit(vk_command, vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
		static const bool logged = [] {
			std::fprintf(stderr, "[FG] reconstructing 2560x1440 -> 3840x2160 from paired RGBA8 and FI visibility\n");
			return true;
		}();
		(void)logged;
	}
	const bool blit_source     = source != nullptr && !convert_source;
	const bool draw_overlay    = overlay.frame != nullptr;
	const bool draw_external   = m_external_draw;
	const bool draw_attachment = convert_source || draw_overlay || draw_external || draw_system_overlay;
	if (blit_source) {
		source->Transit(vk_command, vk::ImageLayout::eTransferSrcOptimal,
		                vk::AccessFlagBits2::eTransferRead);
	}
	if (convert_source) {
		source->Transit(vk_command, vk::ImageLayout::eShaderReadOnlyOptimal,
		                vk::AccessFlagBits2::eShaderRead);
	}
	if (draw_overlay) {
		overlay.frame->Transit(vk_command, vk::ImageLayout::eShaderReadOnlyOptimal,
		                       vk::AccessFlagBits2::eShaderRead);
	}

	vk::ImageMemoryBarrier to_transfer {};
	to_transfer.sType                           = vk::StructureType::eImageMemoryBarrier;
	to_transfer.dstAccessMask                   = vk::AccessFlagBits::eTransferWrite;
	to_transfer.oldLayout                       = vk::ImageLayout::eUndefined;
	to_transfer.newLayout                       = vk::ImageLayout::eTransferDstOptimal;
	to_transfer.srcQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	to_transfer.dstQueueFamilyIndex             = VK_QUEUE_FAMILY_IGNORED;
	to_transfer.image                           = m_images[m_image_index];
	to_transfer.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	to_transfer.subresourceRange.baseMipLevel   = 0;
	to_transfer.subresourceRange.levelCount     = 1;
	to_transfer.subresourceRange.baseArrayLayer = 0;
	to_transfer.subresourceRange.layerCount     = 1;
	// Match the acquire wait stage so the layout transition cannot precede acquisition.
	vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                           vk::PipelineStageFlagBits::eTransfer, vk::DependencyFlags {}, 0,
	                           nullptr, 0, nullptr, 1, &to_transfer);

	const auto* aspect_source = source != nullptr ? source : overlay.frame;
	const auto  game_rect     = !Config::StretchEnabled() && aspect_source != nullptr
	                               ? FitAspect(aspect_source->image.extent, m_extent)
	                               : vk::Rect2D {{0, 0}, m_extent};
	if (source == nullptr || game_rect.extent != m_extent) {
		const vk::ClearColorValue black {};
		vk_command.clearColorImage(m_images[m_image_index], vk::ImageLayout::eTransferDstOptimal,
		                           &black, 1, &to_transfer.subresourceRange);
		if (blit_source) {
			vk::ImageMemoryBarrier after_clear = to_transfer;
			after_clear.srcAccessMask          = vk::AccessFlagBits::eTransferWrite;
			after_clear.oldLayout              = vk::ImageLayout::eTransferDstOptimal;
			vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
			                           vk::PipelineStageFlagBits::eTransfer,
			                           vk::DependencyFlags {}, 0, nullptr, 0, nullptr, 1,
			                           &after_clear);
		}
	}
	if (blit_source) {
		const bool exact_copy = source->image.extent.width == m_extent.width &&
		                        source->image.extent.height == m_extent.height &&
		                        game_rect.offset.x == 0 && game_rect.offset.y == 0 &&
		                        game_rect.extent == m_extent &&
		                        source->image.format == m_format;
		if (exact_copy) {
			vk::ImageCopy copy {};
			copy.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
			copy.dstSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
			copy.extent         = {m_extent.width, m_extent.height, 1};
			vk_command.copyImage(source->image.image, vk::ImageLayout::eTransferSrcOptimal,
			                     m_images[m_image_index], vk::ImageLayout::eTransferDstOptimal, 1, &copy);
		} else {
			vk::ImageBlit region {};
			region.srcSubresource.aspectMask     = vk::ImageAspectFlagBits::eColor;
			region.srcSubresource.mipLevel       = 0;
			region.srcSubresource.baseArrayLayer = 0;
			region.srcSubresource.layerCount     = 1;
			region.srcOffsets[1].x               = static_cast<int>(source->image.extent.width);
			region.srcOffsets[1].y               = static_cast<int>(source->image.extent.height);
			region.srcOffsets[1].z               = 1;
			region.dstSubresource.aspectMask     = vk::ImageAspectFlagBits::eColor;
			region.dstSubresource.mipLevel       = 0;
			region.dstSubresource.baseArrayLayer = 0;
			region.dstSubresource.layerCount     = 1;
			region.dstOffsets[0].x = game_rect.offset.x;
			region.dstOffsets[0].y = game_rect.offset.y;
			region.dstOffsets[1].x = game_rect.offset.x + static_cast<int>(game_rect.extent.width);
			region.dstOffsets[1].y = game_rect.offset.y + static_cast<int>(game_rect.extent.height);
			region.dstOffsets[1].z               = 1;
			vk_command.blitImage(source->image.image, vk::ImageLayout::eTransferSrcOptimal,
			                     m_images[m_image_index], vk::ImageLayout::eTransferDstOptimal, 1,
			                     &region, vk::Filter::eLinear);
		}
	}

	vk::ImageMemoryBarrier to_present {};
	to_present.sType               = vk::StructureType::eImageMemoryBarrier;
	to_present.srcAccessMask       = vk::AccessFlagBits::eTransferWrite;
	to_present.dstAccessMask       = draw_attachment ? vk::AccessFlagBits::eColorAttachmentRead |
	                                                       vk::AccessFlagBits::eColorAttachmentWrite
	                                                 : vk::AccessFlagBits::eMemoryRead;
	to_present.oldLayout           = vk::ImageLayout::eTransferDstOptimal;
	to_present.newLayout           = draw_attachment ? vk::ImageLayout::eColorAttachmentOptimal
	                                                 : vk::ImageLayout::ePresentSrcKHR;
	to_present.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_present.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_present.image               = m_images[m_image_index];
	to_present.subresourceRange.aspectMask     = vk::ImageAspectFlagBits::eColor;
	to_present.subresourceRange.baseMipLevel   = 0;
	to_present.subresourceRange.levelCount     = 1;
	to_present.subresourceRange.baseArrayLayer = 0;
	to_present.subresourceRange.layerCount     = 1;
	vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,
	                           draw_attachment ? vk::PipelineStageFlagBits::eColorAttachmentOutput
	                                           : vk::PipelineStageFlagBits::eAllCommands,
	                           vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr, 1,
	                           &to_present);
	if (draw_attachment) {
		// Each pass blends over the color writes of the previous one.
		to_present.srcAccessMask      = vk::AccessFlagBits::eColorAttachmentWrite;
		to_present.oldLayout          = vk::ImageLayout::eColorAttachmentOptimal;
		const auto attachment_barrier = [&] {
			vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
			                           vk::PipelineStageFlagBits::eColorAttachmentOutput,
			                           vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr, 1,
			                           &to_present);
		};
		if (convert_source) {
			DrawLayer(vk_command, {source, 0, false}, game_rect);
			if (draw_overlay || draw_external || draw_system_overlay) {
				attachment_barrier();
			}
		}
		if (draw_overlay) {
			DrawLayer(vk_command, overlay, game_rect);
			if (draw_external || draw_system_overlay) {
				attachment_barrier();
			}
		}
		if (draw_external) {
			// Over the whole screen, as the window it replaces was.
			m_external_overlay->Record(vk_command, m_image_views[m_image_index], m_extent, m_format, m_hdr_active);
			if (draw_system_overlay) {
				attachment_barrier();
			}
		}
		if (draw_system_overlay) {
			m_system_overlay->Record(vk_command, m_image_views[m_image_index]);
		}
		to_present.dstAccessMask = vk::AccessFlagBits::eMemoryRead;
		to_present.newLayout     = vk::ImageLayout::ePresentSrcKHR;
		vk_command.pipelineBarrier(vk::PipelineStageFlagBits::eColorAttachmentOutput,
		                           vk::PipelineStageFlagBits::eAllCommands,
		                           vk::DependencyFlagBits::eByRegion, 0, nullptr, 0, nullptr, 1,
		                           &to_present);
	}
}

uint64_t Swapchain::Submit(CommandScheduler& scheduler) {
	SubmitInfo submit;
	submit.AddWait(m_image_acquired[m_frame_index], 1, vk::PipelineStageFlagBits::eTransfer);
	submit.AddSignal(m_render_complete[m_image_index]);
	auto* trace = Kyty::CriticalPath::Get();
	const auto before = trace ? Kyty::CriticalPath::Now() : 0;
	const auto tick = scheduler.Submit(submit);
	if (trace) {
		trace->Put(Kyty::CriticalPath::Event::PresentSubmit, tick, before, Kyty::CriticalPath::Now(),
		           scheduler.GetMasterSemaphore().KnownGpuTick());
	}
	m_image_acquired_ticks[m_frame_index] = tick;
	if (m_external_draw && m_external_overlay != nullptr) {
		m_external_overlay->Submitted(tick);
	}
	m_external_draw = false;
	return tick;
}

Swapchain::Status Swapchain::Present(const Presenter::Frame* source) {
	const auto         ready = m_render_complete[m_image_index];
	vk::PresentInfoKHR present {};
	present.sType              = vk::StructureType::ePresentInfoKHR;
	present.swapchainCount     = 1;
	present.pSwapchains        = &m_handle;
	present.pImageIndices      = &m_image_index;
	present.pWaitSemaphores    = &ready;
	present.waitSemaphoreCount = 1;

	namespace cp = Kyty::CriticalPath;
	auto* trace = cp::Get();
	uint64_t before = 0, after = 0;
	vk::Result result;
	{
		Common::LockGuard lock(m_window.graphic_ctx.queue_mutex);
		if (trace) before = cp::Now();
		result = m_window.graphic_ctx.queue.presentKHR(&present);
		if (trace) after = cp::Now();
	}
	if (source && !source->blank && (result == vk::Result::eSuccess || result == vk::Result::eSuboptimalKHR)) {
		NativeUpscaler::PssrLive::Presented(source->fg_generated ? source->fg_parent : source->fg_boundary, source->fg_generated);
	}
	if (trace && source && !source->blank) {
		trace->Put(cp::Event::Present, source->fg_generated ? source->fg_parent : source->fg_boundary,
		           before, after, source->fg_generated, static_cast<uint32_t>(result), source->present_tick, ImageCount());
	}
	switch (result) {
		case vk::Result::eSuccess: break;
		case vk::Result::eSuboptimalKHR:
			LOGF("vkQueuePresentKHR returned vk::Result::eSuboptimalKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorOutOfDateKHR:
			LOGF("vkQueuePresentKHR returned vk::Result::eErrorOutOfDateKHR\n");
			return Status::Recreate;
		case vk::Result::eErrorSurfaceLostKHR:
			LOGF("vkQueuePresentKHR returned vk::Result::eErrorSurfaceLostKHR\n");
			return Status::SurfaceLost;
		default: EXIT("vkQueuePresentKHR failed: %s\n", vk::to_string(result).c_str());
	}
	m_frame_index = (m_frame_index + 1u) % static_cast<uint32_t>(m_images.size());
	return Status::Success;
}

// KYTY_PRESENT_TILED_IMPORT=1 (read once; off by default; needs VK_EXT_image_drm_format_modifier, enabled at device
// creation only with this switch): native primary mode, a flip's display buffer in the PS5's render-target layout
// (TileMode::kRenderTarget, 4 bytes a pixel, single dma-buf piece, no compression or colour transform) is imported as
// a Vulkan image with the matching DRM format modifier (AMD GFX10 SW_64KB_R_X, PIPE_XOR_BITS 4, no DCC: the one
// directPresent.cpp shows display buffers with) and copied into the frame in one pass: no detile into scratch and no
// copy of the scratch. Anything not eligible, or an import that fails, takes the DIRECT_DETILE / texture-cache path.
// Imports are cached per (dma-buf inode, offset, size, format): at most kMax, the least recently used one is evicted
// and destroyed once the GPU is past its last use (scheduler deferral).
static bool PresentTiledImport() {
	static const bool on = [] {
		const char* v = Libs::Graphics::NativeGpu::PresentTiledImportSetting();
		return v != nullptr && v[0] == '1' && v[1] == '\0';
	}();
	return on;
}

class TiledImports {
public:
	static constexpr uint64_t kModifier = 0x0200000000801b02ull;
	static constexpr size_t   kMax      = 8;

	// The imported image of the display buffer `info`, or null (not eligible / failed: the caller takes another path).
	vk::Image Get(GraphicContext& ctx, CommandScheduler& scheduler, const ImageInfo& info, vk::Format format) {
		if (!ctx.drm_modifier_import_enabled) return Refuse(0, "VK_EXT_image_drm_format_modifier not enabled", info);
		if (m_failed) return nullptr;
		if (info.tile_mode != Prospero::TileMode::kRenderTarget) return Refuse(1, "tile mode", info);
		if (info.bytes_per_block != 4) return Refuse(2, "bytes per block", info);
		if (info.samples > 1 || info.resources.layers != 1) return Refuse(3, "samples / layers", info);
		if (info.metadata.compression != VideoOutCompression::Uncompressed || info.HasMetadata()) {
			return Refuse(4, "compression / metadata", info);
		}
		if (info.GetColorTransform() != ColorTransform::None) return Refuse(5, "colour transform", info);
		if (format != vk::Format::eA2B10G10R10UnormPack32 && format != vk::Format::eA2R10G10B10UnormPack32 &&
		    format != vk::Format::eR8G8B8A8Unorm && format != vk::Format::eB8G8R8A8Unorm) {
			return Refuse(6, "format", info);
		}
		std::vector<NativeGpu::NativeDmabufPiece> pieces;
		if (!NativeGpu::ShadowDmabufPieces(info.data.address, info.data.size, pieces)) return Refuse(7, "no dma-buf pieces", info);
		if (pieces.size() != 1 || pieces[0].len < info.data.size) return Refuse(8, "not one dma-buf piece", info);
		const auto& piece = pieces[0];
		struct stat st {};
		if (::fstat(piece.fd, &st) != 0) return Refuse(9, "fstat", info);
		std::lock_guard lock(m_mutex);
		m_tick++;
		for (auto& e: m_entries) {
			if (e.ino == st.st_ino && e.offset == piece.bo_offset && e.width == info.extent.width &&
			    e.height == info.extent.height && e.format == format) {
				e.last_use = m_tick;
				return e.image;
			}
		}
		Entry e {st.st_ino, piece.bo_offset, info.extent.width, info.extent.height, format};
		if (!Import(ctx, piece, e)) return nullptr;
		if (m_entries.size() >= kMax) {
			auto lru = std::min_element(m_entries.begin(), m_entries.end(),
			                            [](const Entry& a, const Entry& b) { return a.last_use < b.last_use; });
			scheduler.DeferOperation([device = ctx.device, image = lru->image, memory = lru->memory]() {
				device.destroyImage(image);
				device.freeMemory(memory);
			});
			m_entries.erase(lru);
			m_evicted++;
		}
		e.last_use = m_tick;
		m_entries.push_back(e);
		m_imported++;
		std::fprintf(stderr, "presenter: KYTY_PRESENT_TILED_IMPORT: imported %ux%u display buffer (format %d, dma-buf offset "
		             "0x%llx of 0x%llx), %zu cached, %llu imported, %llu evicted\n", info.extent.width, info.extent.height,
		             static_cast<int>(format), static_cast<unsigned long long>(piece.bo_offset),
		             static_cast<unsigned long long>(piece.bo_size), m_entries.size(),
		             static_cast<unsigned long long>(m_imported), static_cast<unsigned long long>(m_evicted));
		return e.image;
	}

private:
	struct Entry {
		ino_t            ino      = 0;
		uint64_t         offset   = 0;
		uint32_t         width    = 0;
		uint32_t         height   = 0;
		vk::Format       format   = vk::Format::eUndefined;
		vk::Image        image    = nullptr;
		vk::DeviceMemory memory   = nullptr;
		uint64_t         last_use = 0;
	};

	// Each reason is logged once a session.
	vk::Image Refuse(int bit, const char* why, const ImageInfo& info) {
		if ((m_refused.fetch_or(1u << bit) & (1u << bit)) == 0) {
			std::fprintf(stderr, "presenter: KYTY_PRESENT_TILED_IMPORT: %ux%u display buffer (format %d, tile mode %d, %u bytes "
			             "a block) not imported: %s\n", info.extent.width, info.extent.height, static_cast<int>(info.pixel_format),
			             static_cast<int>(info.tile_mode), static_cast<unsigned>(info.bytes_per_block), why);
		}
		return nullptr;
	}

	bool Fail(const char* what, int code) {
		std::fprintf(stderr, "presenter: KYTY_PRESENT_TILED_IMPORT: %s failed (%d); display buffers take the detile path "
		             "for the rest of the session\n", what, code);
		m_failed = true;
		return false;
	}

	bool Import(GraphicContext& ctx, const NativeGpu::NativeDmabufPiece& piece, Entry& e) {
		const auto& device = ctx.device;
		// The pitch RADV computes for SW_64KB_R_X at 4 bytes a pixel: 128-pixel blocks (it must match exactly).
		vk::SubresourceLayout plane {};
		plane.offset   = piece.bo_offset;
		plane.rowPitch = static_cast<uint64_t>((e.width + 127u) & ~127u) * 4u;
		vk::ImageDrmFormatModifierExplicitCreateInfoEXT modifier {};
		modifier.drmFormatModifier           = kModifier;
		modifier.drmFormatModifierPlaneCount = 1;
		modifier.pPlaneLayouts               = &plane;
		vk::ExternalMemoryImageCreateInfo external {};
		external.handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;
		external.pNext       = &modifier;
		vk::ImageCreateInfo ci {};
		ci.pNext         = &external;
		ci.imageType     = vk::ImageType::e2D;
		ci.format        = e.format;
		ci.extent        = vk::Extent3D {e.width, e.height, 1};
		ci.mipLevels     = 1;
		ci.arrayLayers   = 1;
		ci.samples       = vk::SampleCountFlagBits::e1;
		ci.tiling        = vk::ImageTiling::eDrmFormatModifierEXT;
		ci.usage         = vk::ImageUsageFlagBits::eTransferSrc;
		ci.sharingMode   = vk::SharingMode::eExclusive;
		ci.initialLayout = vk::ImageLayout::eUndefined;
		const auto created = device.createImage(ci);
		if (created.result != vk::Result::eSuccess) return Fail("vkCreateImage with the modifier", static_cast<int>(created.result));
		const vk::Image image        = created.value;
		const auto      requirements = device.getImageMemoryRequirements(image);
		const auto      properties   = device.getMemoryFdPropertiesKHR(vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT, piece.fd);
		const uint32_t  types        = properties.result == vk::Result::eSuccess
		                                   ? properties.value.memoryTypeBits & requirements.memoryTypeBits
		                                   : 0u;
		if (types == 0 || requirements.size > piece.bo_size) {
			device.destroyImage(image);
			return Fail("memory types / size", static_cast<int>(types));
		}
		const int fd = ::dup(piece.fd); // the import takes ownership
		if (fd < 0) {
			device.destroyImage(image);
			return Fail("dup", errno);
		}
		vk::MemoryDedicatedAllocateInfo dedicated {};
		dedicated.image = image;
		vk::ImportMemoryFdInfoKHR import {};
		import.handleType = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;
		import.fd         = fd;
		import.pNext      = &dedicated;
		vk::MemoryAllocateInfo allocate {};
		allocate.pNext           = &import;
		allocate.allocationSize  = piece.bo_size;
		allocate.memoryTypeIndex = static_cast<uint32_t>(std::countr_zero(types));
		const auto allocated     = device.allocateMemory(allocate);
		if (allocated.result != vk::Result::eSuccess) {
			::close(fd);
			device.destroyImage(image);
			return Fail("vkAllocateMemory (dma-buf import)", static_cast<int>(allocated.result));
		}
		if (device.bindImageMemory(image, allocated.value, 0) != vk::Result::eSuccess) {
			device.freeMemory(allocated.value);
			device.destroyImage(image);
			return Fail("vkBindImageMemory", 0);
		}
		e.image  = image;
		e.memory = allocated.value;
		return true;
	}

	std::mutex         m_mutex;
	std::vector<Entry> m_entries;
	uint64_t           m_tick     = 0;
	uint64_t           m_imported = 0;
	uint64_t           m_evicted  = 0;
	bool               m_failed   = false;
	std::atomic<uint32_t> m_refused {0};
};

static TiledImports& GetTiledImports() {
	static TiledImports t;
	return t;
}

// KYTY_PRESENT_DCC_COMPARE=N (test, read once; unset or 0: off). Needs the BC-250 test RADV (Mesa patch 0008) with
// RADV_BC250_KYTY_DCC_IMPORT=1, native primary mode and the plain copy keeping DCC (KYTY_NATIVE_GPU_DISPLAY_COPY 2,
// the default). Every Nth flip that is taken from a plain copy of a buffer the title draws with DCC (once that DCC is
// learned): the title's buffer is imported with its DCC as one Vulkan image (DRM format modifier 0x020000000091bb02:
// GFX10 SW_64KB_R_X, DCC with 64-byte independent blocks, constant encode, pipe-aligned, PIPE_XOR_BITS 4; pixels
// and the learned metadata as two DISJOINT memory planes, each one dma-buf piece), and that image and the plain copy
// (the linear pixels KYTY_PRESENT_DIRECT_DETILE detiled for this flip; the plain buffer is several dma-buf pieces) are
// copied into two host buffers. Runs only on the DIRECT_DETILE path. A worker
// thread compares them byte for byte once the GPU is done and logs one line. One comparison in flight, at most
// kMaxCompares a session; imports cached (kMax, least recently used evicted after the GPU is past it). What is shown
// does not change. The first failure turns it off for the session.
// Mode 1 shows a readable import. Mode 2 exercises binding but shows the
// plain copy. Keep the copy current in both modes for same-frame fallback.
static int PresentDccImport() {
	static const int mode = [] {
		const char* v = Libs::Graphics::NativeGpu::PresentDccImportSetting();
		return v != nullptr && v[0] >= '1' && v[0] <= '2' && v[1] == '\0' ? v[0] - '0' : 0;
	}();
	return mode;
}

static uint32_t PresentDccCompareEvery() {
	static const uint32_t every = [] {
		const char* v = std::getenv("KYTY_PRESENT_DCC_COMPARE");
		if (v == nullptr) return 0u;
		const long n = std::strtol(v, nullptr, 10);
		return n > 0 && n < 100000 ? static_cast<uint32_t>(n) : 0u;
	}();
	return every;
}

struct CompareUpload { vk::Buffer buffer; uint64_t offset, size; std::vector<vk::BufferImageCopy> copies; };
class DccCompare {
public:
	// GFX10 SW_64KB_R_X, DCC with independent 64B blocks, 64B max compressed, constant encode, pipe-aligned,
	// PIPE_XOR_BITS 4 (DCC_CONTROL 0x80208: GT7, Yotei): the layout the presenter checks the driver for.
	static constexpr uint64_t kModifier    = 0x020000000091bb02ull;
	static constexpr size_t   kMax         = 8;
	static constexpr uint32_t kMaxCompares = 40;

	// The modifier that describes how the title drew the buffer, from its CB_COLORn_DCC_CONTROL, as patch 0008 builds
	// them (ac_bc250_kyty_dcc_modifier): GFX10 SW_64KB_R_X, DCC, pipe-aligned, PIPE_XOR_BITS 4, and the title's
	// INDEPENDENT_64B_BLOCKS (bit 9), INDEPENDENT_128B_BLOCKS (bit 20), MAX_COMPRESSED_BLOCK_SIZE (bits 6:5) and
	// ENABLE_CONSTANT_ENCODE_REG_WRITE (bit 19, the modifier's constant encode). GT7, Yotei 0x80208: kModifier;
	// Silksong 0x48: 0x020000000088bb02. 0: a layout no modifier describes (not DisplayDccImportable).
	static uint64_t ModifierFor(uint32_t control) {
		if (!NativeGpu::DisplayDccImportable(control)) return 0;
		return 0x020000000080bb02ull | (static_cast<uint64_t>((control >> 9u) & 1u) << 16u) |
		       (static_cast<uint64_t>((control >> 20u) & 1u) << 17u) | (static_cast<uint64_t>((control >> 5u) & 3u) << 18u) |
		       (static_cast<uint64_t>((control >> 19u) & 1u) << 20u);
	}

	// KYTY_PRESENT_DCC_IMPORT: the flip's buffer through its DCC import, or null (the plain copy is shown).
	vk::Image ForPresent(GraphicContext& ctx, CommandScheduler& scheduler, const ImageInfo& info, vk::Format format,
	                     NativeGpu::NativeDisplayDcc* out) {
		std::lock_guard lock(m_mutex);
		if (m_off) return nullptr;
		NativeGpu::NativeDisplayDcc d;
		if (!NativeGpu::ShadowDisplayDccOf(info.data.address, &d)) return Once(0, "the flip is not taken from a plain copy"), nullptr;
		if (d.dcc == 0) return Once(1, "the title's DCC is not learned yet"), nullptr;
		if (d.width != info.extent.width || d.height != info.extent.height) return Once(2, "plain copy and buffer differ in size"), nullptr;
		if (!ctx.drm_modifier_import_enabled) return Off("VK_EXT_image_drm_format_modifier not enabled", 0), nullptr;
		if (!m_checked) {
			m_checked = true;
			if (!Listed(ctx, format, kModifier)) {
				Off("the modifier is not offered for this format (not the test RADV, or RADV_BC250_KYTY_DCC_IMPORT unset)",
				    static_cast<int>(format));
				return nullptr;
			}
			std::fprintf(stderr, "presenter: KYTY_PRESENT_DCC_IMPORT=%d: %s\n", PresentDccImport(),
			             PresentDccImport() == 1 ? "DCC display buffers shown through their import, plain copies retained"
			                                     : "control: imports made, plain copies shown, copy passes kept");
		}
		const auto image = GetDcc(ctx, scheduler, d, format);
		*out             = d;
		return image;
	}

	void Maybe(GraphicContext& ctx, CommandScheduler& scheduler, CommandBuffer& buffer, const ImageInfo& info, vk::Format format,
	           const CompareUpload& upload) {
		std::lock_guard lock(m_mutex);
		if (m_off || m_started >= kMaxCompares) return;
		if (m_busy.load(std::memory_order_acquire)) {
			// A comparison not done after 600 flips: its deferred operation has not run (said once).
			if (++m_flips - m_busy_since == 600) {
				std::fprintf(stderr, "presenter: KYTY_PRESENT_DCC_COMPARE: comparison %u still waiting after 600 flips\n", m_started);
			}
			return;
		}
		if (m_flips++ % PresentDccCompareEvery() != 0) return;
		NativeGpu::NativeDisplayDcc d;
		if (!NativeGpu::ShadowDisplayDccOf(info.data.address, &d)) return Once(0, "the flip is not taken from a plain copy");
		if (d.dcc == 0) return Once(1, "the title's DCC is not learned yet");
		if (d.width != info.extent.width || d.height != info.extent.height) return Once(2, "plain copy and buffer differ in size");
		if (!ctx.drm_modifier_import_enabled) return Off("VK_EXT_image_drm_format_modifier not enabled", 0);
		if (!m_checked) {
			m_checked = true;
			if (!Listed(ctx, format, kModifier)) {
				return Off("the modifier is not offered for this format (not the test RADV, or RADV_BC250_KYTY_DCC_IMPORT unset)",
				           static_cast<int>(format));
			}
			std::fprintf(stderr, "presenter: KYTY_PRESENT_DCC_COMPARE: every %u flips, at most %u comparisons\n",
			             PresentDccCompareEvery(), kMaxCompares);
		}
		for (const auto& c: upload.copies) {
			if (c.imageSubresource.mipLevel != 0 || c.imageSubresource.baseArrayLayer != 0 || c.imageOffset.z != 0 ||
			    c.imageOffset.x < 0 || c.imageOffset.y < 0 ||
			    static_cast<uint64_t>(c.imageOffset.x) + c.imageExtent.width > d.width ||
			    static_cast<uint64_t>(c.imageOffset.y) + c.imageExtent.height > d.height) {
				return Once(3, "the detile's copies are not plain 2D regions of the buffer");
			}
		}
		const auto image = GetDcc(ctx, scheduler, d, format);
		if (!image) return;
		const uint64_t bytes = static_cast<uint64_t>(d.width) * d.height * 4u;
		Host           a;
		Host           b;
		Host           c; // raw-read control: the same pixels without DCC (empty when that import failed)
		if (!MakeHost(ctx, bytes, a) || !MakeHost(ctx, bytes, b) || (m_last_raw && !MakeHost(ctx, bytes, c))) {
			FreeHost(ctx.device, a);
			FreeHost(ctx.device, b);
			FreeHost(ctx.device, c);
			return Off("host buffers", 0);
		}
		const vk::Image raw = m_last_raw;
		buffer.EndRendering();
		auto                                   command = buffer.Handle();
		std::array<vk::ImageMemoryBarrier2, 1> barriers {};
		for (auto& barrier: barriers) {
			barrier.srcStageMask        = vk::PipelineStageFlagBits2::eAllCommands;
			barrier.srcAccessMask       = vk::AccessFlagBits2::eMemoryWrite;
			barrier.dstStageMask        = vk::PipelineStageFlagBits2::eTransfer;
			barrier.dstAccessMask       = vk::AccessFlagBits2::eTransferRead;
			barrier.oldLayout           = vk::ImageLayout::eGeneral;
			barrier.newLayout           = vk::ImageLayout::eGeneral;
			barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			barrier.subresourceRange    = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
		}
		// The title's GPU writes the buffer and its metadata outside this device: acquire both from the external
		// owner each time, keeping the contents (GENERAL, never UNDEFINED).
		barriers[0].image               = image;
		barriers[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
		barriers[0].dstQueueFamilyIndex = ctx.queue_family;
		vk::DependencyInfo dependency {};
		dependency.imageMemoryBarrierCount = static_cast<uint32_t>(barriers.size());
		dependency.pImageMemoryBarriers    = barriers.data();
		command.pipelineBarrier2(dependency);
		vk::BufferImageCopy region {};
		region.imageSubresource = vk::ImageSubresourceLayers {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
		region.imageExtent      = vk::Extent3D {d.width, d.height, 1};
		command.copyImageToBuffer(image, vk::ImageLayout::eGeneral, a.buffer, 1, &region);
		if (raw) {
			vk::ImageMemoryBarrier2 rb = barriers[0];
			rb.image               = raw;
			rb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			rb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			vk::DependencyInfo raw_dependency {};
			raw_dependency.imageMemoryBarrierCount = 1;
			raw_dependency.pImageMemoryBarriers    = &rb;
			command.pipelineBarrier2(raw_dependency);
			command.copyImageToBuffer(raw, vk::ImageLayout::eGeneral, c.buffer, 1, &region);
		}
		auto release = barriers[0];
		release.srcStageMask = vk::PipelineStageFlagBits2::eTransfer;
		release.srcAccessMask = vk::AccessFlagBits2::eTransferRead;
		release.dstStageMask = vk::PipelineStageFlagBits2::eNone;
		release.dstAccessMask = {};
		release.srcQueueFamilyIndex = ctx.queue_family;
		release.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
		dependency.imageMemoryBarrierCount = 1;
		dependency.pImageMemoryBarriers = &release;
		command.pipelineBarrier2(dependency);
		// The plain copy: DIRECT_DETILE's linear pixels in its scratch buffer (made visible to transfer reads by
		// RecordUpload's barrier), row by row into the same linear layout.
		std::vector<vk::BufferCopy> rows;
		for (const auto& c: upload.copies) {
			const uint64_t row_len = c.bufferRowLength != 0 ? c.bufferRowLength : c.imageExtent.width;
			for (uint32_t y = 0; y < c.imageExtent.height; y++) {
				vk::BufferCopy row {};
				row.srcOffset = c.bufferOffset + row_len * 4u * y;
				row.dstOffset = ((static_cast<uint64_t>(c.imageOffset.y) + y) * d.width + static_cast<uint64_t>(c.imageOffset.x)) * 4u;
				row.size      = static_cast<uint64_t>(c.imageExtent.width) * 4u;
				rows.push_back(row);
			}
		}
		command.copyBuffer(upload.buffer, b.buffer, static_cast<uint32_t>(rows.size()), rows.data());
		// The scratch buffer is reused by the next detile: this read ends before any later write to it.
		vk::BufferMemoryBarrier2 scratch {};
		scratch.srcStageMask        = vk::PipelineStageFlagBits2::eTransfer;
		scratch.srcAccessMask       = vk::AccessFlagBits2::eTransferRead;
		scratch.dstStageMask        = vk::PipelineStageFlagBits2::eAllCommands;
		scratch.dstAccessMask       = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
		scratch.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		scratch.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		scratch.buffer              = upload.buffer;
		scratch.offset              = upload.offset;
		scratch.size                = upload.size;
		vk::DependencyInfo after_scratch {};
		after_scratch.bufferMemoryBarrierCount = 1;
		after_scratch.pBufferMemoryBarriers    = &scratch;
		command.pipelineBarrier2(after_scratch);
		vk::MemoryBarrier2 host {};
		host.srcStageMask  = vk::PipelineStageFlagBits2::eTransfer;
		host.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
		host.dstStageMask  = vk::PipelineStageFlagBits2::eHost;
		host.dstAccessMask = vk::AccessFlagBits2::eHostRead;
		vk::DependencyInfo to_host {};
		to_host.memoryBarrierCount = 1;
		to_host.pMemoryBarriers    = &host;
		command.pipelineBarrier2(to_host);
		m_busy.store(true, std::memory_order_release);
		m_busy_since = m_flips;
		const uint32_t n      = ++m_started;
		auto*          busy   = &m_busy;
		const auto     device = ctx.device;
		if (n == 1) {
			std::fprintf(stderr, "presenter: KYTY_PRESENT_DCC_COMPARE: comparison 1 queued (buffer 0x%llx, modifier 0x%016llx)\n",
			             static_cast<unsigned long long>(d.source), static_cast<unsigned long long>(ModifierFor(d.control)));
		}
		scheduler.DeferOperation([device, a, b, c, d, n, bytes, busy]() {
			if (n == 1) std::fprintf(stderr, "presenter: KYTY_PRESENT_DCC_COMPARE: comparison 1: GPU done, comparing\n");
			std::thread([device, a, b, c, d, n, bytes, busy]() { Compare(device, a, b, c, d, n, bytes, busy); }).detach();
		});
	}

private:
	struct Entry {
		ino_t            pix_ino   = 0;
		uint64_t         pix_off   = 0;
		ino_t            meta_ino  = 0;
		uint64_t         meta_off  = 0;
		uint32_t         width     = 0;
		uint32_t         height    = 0;
		vk::Format       format    = vk::Format::eUndefined;
		uint64_t         modifier  = 0;
		vk::Image        image     = nullptr;
		vk::DeviceMemory memory[2] = {nullptr, nullptr}; // [1] null when both planes share one dma-buf
		vk::Image        raw       = nullptr;            // the pixels without DCC, on memory[0] (raw-read control)
		uint64_t         last_use  = 0;
	};
	struct Host {
		vk::Buffer       buffer   = nullptr;
		vk::DeviceMemory memory   = nullptr;
		bool             coherent = false;
	};

	void Once(int bit, const char* why) {
		if ((m_said & (1u << bit)) == 0) {
			m_said |= 1u << bit;
			std::fprintf(stderr, "presenter: KYTY_PRESENT_DCC_%s: not yet: %s\n", PresentDccImport() != 0 ? "IMPORT" : "COMPARE", why);
		}
	}
	void Off(const char* why, int code) {
		m_off = true;
		std::fprintf(stderr, "presenter: KYTY_PRESENT_DCC_%s: off for the session: %s (%d)\n", PresentDccImport() != 0 ? "IMPORT" : "COMPARE",
		             why, code);
	}

	static bool Listed(GraphicContext& ctx, vk::Format format, uint64_t wanted) {
		vk::DrmFormatModifierPropertiesListEXT list {};
		vk::FormatProperties2                  props {};
		props.pNext = &list;
		ctx.physical_device.getFormatProperties2(format, &props);
		std::vector<vk::DrmFormatModifierPropertiesEXT> mods(list.drmFormatModifierCount);
		list.pDrmFormatModifierProperties = mods.data();
		ctx.physical_device.getFormatProperties2(format, &props);
		const auto need = vk::FormatFeatureFlagBits::eDisjoint | vk::FormatFeatureFlagBits::eTransferSrc;
		for (const auto& m: mods) {
			if (m.drmFormatModifier == wanted) {
				return m.drmFormatModifierPlaneCount == 2 && (m.drmFormatModifierTilingFeatures & need) == need;
			}
		}
		return false;
	}

	vk::Image GetDcc(GraphicContext& ctx, CommandScheduler& scheduler, const NativeGpu::NativeDisplayDcc& d, vk::Format format) {
		if (!NativeGpu::DisplayDccTextureReadable(d.control) || (d.dcc6 & (1u << 19u)) == 0) {
			Once(12, "DCC requires readable, pipe-aligned metadata");
			return nullptr;
		}
		const uint64_t mod = ModifierFor(d.control);
		if (mod == 0) {
			if ((m_said & (1u << 10u)) == 0) {
				std::fprintf(stderr, "presenter: KYTY_PRESENT_DCC: buffer 0x%llx is drawn with a DCC layout no import modifier "
				             "describes (DCC_CONTROL 0x%08x): its plain copy is shown\n",
				             static_cast<unsigned long long>(d.source), d.control);
			}
			Once(10, "a DCC layout no modifier describes");
			return nullptr;
		}
		if (!ListedCached(ctx, format, mod)) {
			if ((m_said & (1u << 11u)) == 0) {
				std::fprintf(stderr, "presenter: KYTY_PRESENT_DCC: the driver does not offer modifier 0x%016llx (format %d) for "
				             "buffer 0x%llx (DCC_CONTROL 0x%08x): its plain copy is shown\n", static_cast<unsigned long long>(mod),
				             static_cast<int>(format), static_cast<unsigned long long>(d.source), d.control);
			}
			Once(11, "the driver does not offer the modifier for this DCC layout");
			return nullptr;
		}
		std::vector<NativeGpu::NativeDmabufPiece> px;
		std::vector<NativeGpu::NativeDmabufPiece> md;
		if (!NativeGpu::ShadowDmabufPieces(d.source, d.size, px) || px.size() != 1 || px[0].len < d.size) {
			Once(4, "the title's pixels are not one dma-buf piece");
			return nullptr;
		}
		if (d.dcc_size == 0 || !NativeGpu::ShadowDmabufPieces(d.dcc, d.dcc_size, md) || md.size() != 1 || md[0].len < d.dcc_size) {
			// Never remap learned metadata during a live frame. A producer may still
			// write the old backing. Keep the current plain copy instead.
			Once(5, "the learned metadata is not one dma-buf piece");
			return nullptr;
		}
		struct stat sp {};
		struct stat sm {};
		if (::fstat(px[0].fd, &sp) != 0 || ::fstat(md[0].fd, &sm) != 0) {
			Once(6, "fstat");
			return nullptr;
		}
		m_tick++;
		for (auto& e: m_entries) {
			if (e.pix_ino == sp.st_ino && e.pix_off == px[0].bo_offset && e.meta_ino == sm.st_ino && e.meta_off == md[0].bo_offset &&
			    e.width == d.width && e.height == d.height && e.format == format && e.modifier == mod) {
				e.last_use = m_tick;
				m_last_raw = e.raw;
				return e.image;
			}
		}
		m_last_raw = nullptr;
		Entry e {sp.st_ino, px[0].bo_offset, sm.st_ino, md[0].bo_offset, d.width, d.height, format, mod};
		if (!Import(ctx, px[0], md[0], sp.st_ino == sm.st_ino, e)) return nullptr;
		if (m_entries.size() >= kMax) {
			auto lru = std::min_element(m_entries.begin(), m_entries.end(),
			                            [](const Entry& x, const Entry& y) { return x.last_use < y.last_use; });
			scheduler.DeferOperation([device = ctx.device, old = *lru]() {
				device.destroyImage(old.image);
				if (old.raw) device.destroyImage(old.raw);
				for (const auto& m: old.memory) {
					if (m) device.freeMemory(m);
				}
			});
			m_entries.erase(lru);
		}
		e.last_use = m_tick;
		m_last_raw = e.raw;
		m_entries.push_back(e);
		std::fprintf(stderr, "presenter: KYTY_PRESENT_DCC_COMPARE: imported buffer 0x%llx with DCC 0x%llx (registered 0x%llx; T# "
		             "dwords 6/7 0x%08x 0x%08x; modifier 0x%016llx), %ux%u format %d: pixels at dma-buf offset 0x%llx of 0x%llx, "
		             "metadata at 0x%llx of 0x%llx%s, %zu cached\n", static_cast<unsigned long long>(d.source),
		             static_cast<unsigned long long>(d.dcc), static_cast<unsigned long long>(d.registered_dcc), d.dcc6, d.dcc7,
		             static_cast<unsigned long long>(mod), d.width, d.height, static_cast<int>(format),
		             static_cast<unsigned long long>(px[0].bo_offset), static_cast<unsigned long long>(px[0].bo_size),
		             static_cast<unsigned long long>(md[0].bo_offset), static_cast<unsigned long long>(md[0].bo_size),
		             sp.st_ino == sm.st_ino ? " (same dma-buf)" : "", m_entries.size());
		return e.image;
	}

	vk::DeviceMemory ImportFd(GraphicContext& ctx, const NativeGpu::NativeDmabufPiece& piece, uint32_t type_bits) {
		const auto properties = ctx.device.getMemoryFdPropertiesKHR(vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT, piece.fd);
		const uint32_t types  = properties.result == vk::Result::eSuccess ? properties.value.memoryTypeBits & type_bits : 0u;
		if (types == 0) return nullptr;
		const int fd = ::dup(piece.fd); // the import takes ownership
		if (fd < 0) return nullptr;
		vk::ImportMemoryFdInfoKHR import {};
		import.handleType = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;
		import.fd         = fd;
		vk::MemoryAllocateInfo allocate {};
		allocate.pNext           = &import; // no dedicated allocation: DISJOINT images may not have one
		allocate.allocationSize  = piece.bo_size;
		allocate.memoryTypeIndex = static_cast<uint32_t>(std::countr_zero(types));
		const auto allocated     = ctx.device.allocateMemory(allocate);
		if (allocated.result != vk::Result::eSuccess) {
			::close(fd);
			return nullptr;
		}
		return allocated.value;
	}

	bool Import(GraphicContext& ctx, const NativeGpu::NativeDmabufPiece& px, const NativeGpu::NativeDmabufPiece& md, bool same, Entry& e) {
		const auto& device = ctx.device;
		if ((px.bo_offset & 4095u) != 0 || (md.bo_offset & 4095u) != 0) {
			Once(7, "a plane offset is not 4 KiB aligned");
			return false;
		}
		std::array<vk::SubresourceLayout, 2> planes {};
		planes[0].offset   = px.bo_offset;
		planes[0].rowPitch = static_cast<uint64_t>((e.width + 127u) & ~127u) * 4u;
		planes[1].offset   = md.bo_offset;
		planes[1].rowPitch = planes[0].rowPitch;
		vk::ImageDrmFormatModifierExplicitCreateInfoEXT modifier {};
		modifier.drmFormatModifier           = e.modifier;
		modifier.drmFormatModifierPlaneCount = 2;
		modifier.pPlaneLayouts               = planes.data();
		vk::ExternalMemoryImageCreateInfo external {};
		external.handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;
		external.pNext       = &modifier;
		vk::ImageCreateInfo ci {};
		ci.pNext         = &external;
		ci.flags         = vk::ImageCreateFlagBits::eDisjoint;
		ci.imageType     = vk::ImageType::e2D;
		ci.format        = e.format;
		ci.extent        = vk::Extent3D {e.width, e.height, 1};
		ci.mipLevels     = 1;
		ci.arrayLayers   = 1;
		ci.samples       = vk::SampleCountFlagBits::e1;
		ci.tiling        = vk::ImageTiling::eDrmFormatModifierEXT;
		ci.usage         = vk::ImageUsageFlagBits::eTransferSrc;
		ci.sharingMode   = vk::SharingMode::eExclusive;
		ci.initialLayout = vk::ImageLayout::eUndefined;
		const auto created = device.createImage(ci);
		if (created.result != vk::Result::eSuccess) {
			Off("vkCreateImage with the DCC modifier", static_cast<int>(created.result));
			return false;
		}
		const vk::Image image = created.value;
		auto requirement = [&](vk::ImageAspectFlagBits aspect) {
			vk::ImagePlaneMemoryRequirementsInfo plane {};
			plane.planeAspect = aspect;
			vk::ImageMemoryRequirementsInfo2 info {};
			info.pNext = &plane;
			info.image = image;
			return device.getImageMemoryRequirements2(info).memoryRequirements;
		};
		const auto r0 = requirement(vk::ImageAspectFlagBits::eMemoryPlane0EXT);
		const auto r1 = requirement(vk::ImageAspectFlagBits::eMemoryPlane1EXT);
		if (r0.size > px.bo_size || r1.size > md.bo_size) {
			device.destroyImage(image);
			Once(8, "a plane does not fit its dma-buf");
			return false;
		}
		const vk::DeviceMemory m0 = ImportFd(ctx, px, same ? r0.memoryTypeBits & r1.memoryTypeBits : r0.memoryTypeBits);
		const vk::DeviceMemory m1 = same || !m0 ? nullptr : ImportFd(ctx, md, r1.memoryTypeBits);
		if (!m0 || (!same && !m1)) {
			if (m0) device.freeMemory(m0);
			device.destroyImage(image);
			Off("dma-buf import", 0);
			return false;
		}
		std::array<vk::BindImagePlaneMemoryInfo, 2> plane_binds {};
		plane_binds[0].planeAspect = vk::ImageAspectFlagBits::eMemoryPlane0EXT;
		plane_binds[1].planeAspect = vk::ImageAspectFlagBits::eMemoryPlane1EXT;
		std::array<vk::BindImageMemoryInfo, 2> binds {};
		for (size_t i = 0; i < 2; i++) {
			binds[i].pNext        = &plane_binds[i];
			binds[i].image        = image;
			binds[i].memory       = i == 0 || same ? m0 : m1;
			binds[i].memoryOffset = 0; // the plane layouts carry the offsets
		}
		const auto bound = device.bindImageMemory2(static_cast<uint32_t>(binds.size()), binds.data());
		if (bound != vk::Result::eSuccess) {
			device.freeMemory(m0);
			if (m1) device.freeMemory(m1);
			device.destroyImage(image);
			Off("vkBindImageMemory2 of the two planes", static_cast<int>(bound));
			return false;
		}
		e.image     = image;
		e.memory[0] = m0;
		e.memory[1] = m1;
		e.raw       = PresentDccCompareEvery() != 0 ? ImportRaw(ctx, px, m0, e) : nullptr;
		return true;
	}

	// The raw-read control: the pixel plane alone as an image with the plain render-target modifier (no DCC), bound to
	// the pixel dma-buf's memory. Null when that fails (logged once): the comparison then runs without the control.
	vk::Image ImportRaw(GraphicContext& ctx, const NativeGpu::NativeDmabufPiece& px, vk::DeviceMemory memory, const Entry& e) {
		const auto&           device = ctx.device;
		vk::SubresourceLayout plane {};
		plane.offset   = px.bo_offset;
		plane.rowPitch = static_cast<uint64_t>((e.width + 127u) & ~127u) * 4u;
		vk::ImageDrmFormatModifierExplicitCreateInfoEXT modifier {};
		modifier.drmFormatModifier           = 0x0200000000801b02ull;
		modifier.drmFormatModifierPlaneCount = 1;
		modifier.pPlaneLayouts               = &plane;
		vk::ExternalMemoryImageCreateInfo external {};
		external.handleTypes = vk::ExternalMemoryHandleTypeFlagBits::eDmaBufEXT;
		external.pNext       = &modifier;
		vk::ImageCreateInfo ci {};
		ci.pNext         = &external;
		ci.imageType     = vk::ImageType::e2D;
		ci.format        = e.format;
		ci.extent        = vk::Extent3D {e.width, e.height, 1};
		ci.mipLevels     = 1;
		ci.arrayLayers   = 1;
		ci.samples       = vk::SampleCountFlagBits::e1;
		ci.tiling        = vk::ImageTiling::eDrmFormatModifierEXT;
		ci.usage         = vk::ImageUsageFlagBits::eTransferSrc;
		ci.sharingMode   = vk::SharingMode::eExclusive;
		ci.initialLayout = vk::ImageLayout::eUndefined;
		const auto created = device.createImage(ci);
		if (created.result != vk::Result::eSuccess) {
			Once(9, "raw-read control: vkCreateImage with the plain modifier failed");
			return nullptr;
		}
		const auto requirements = device.getImageMemoryRequirements(created.value);
		if (requirements.size > px.bo_size || device.bindImageMemory(created.value, memory, 0) != vk::Result::eSuccess) {
			device.destroyImage(created.value);
			Once(10, "raw-read control: the plain image does not fit or bind");
			return nullptr;
		}
		return created.value;
	}

	static bool MakeHost(GraphicContext& ctx, uint64_t bytes, Host& h) {
		vk::BufferCreateInfo bi {};
		bi.size        = bytes;
		bi.usage       = vk::BufferUsageFlagBits::eTransferDst;
		bi.sharingMode = vk::SharingMode::eExclusive;
		const auto created = ctx.device.createBuffer(bi);
		if (created.result != vk::Result::eSuccess) return false;
		h.buffer           = created.value;
		const auto req     = ctx.device.getBufferMemoryRequirements(h.buffer);
		const auto& mp     = ctx.physical_device_memory_properties;
		uint32_t   type    = UINT32_MAX;
		const vk::MemoryPropertyFlags want[2] = {vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCached,
		                                         vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent};
		for (int pass = 0; pass < 2 && type == UINT32_MAX; pass++) {
			for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
				if ((req.memoryTypeBits & (1u << i)) != 0 && (mp.memoryTypes[i].propertyFlags & want[pass]) == want[pass]) {
					type = i;
					break;
				}
			}
		}
		if (type == UINT32_MAX) return false;
		vk::MemoryAllocateInfo allocate {};
		allocate.allocationSize  = req.size;
		allocate.memoryTypeIndex = type;
		const auto allocated     = ctx.device.allocateMemory(allocate);
		if (allocated.result != vk::Result::eSuccess) return false;
		h.memory   = allocated.value;
		h.coherent = (mp.memoryTypes[type].propertyFlags & vk::MemoryPropertyFlagBits::eHostCoherent) ? true : false;
		return ctx.device.bindBufferMemory(h.buffer, h.memory, 0) == vk::Result::eSuccess;
	}

	static void FreeHost(vk::Device device, const Host& h) {
		if (h.buffer) device.destroyBuffer(h.buffer);
		if (h.memory) device.freeMemory(h.memory);
	}

	static void Compare(vk::Device device, Host a, Host b, Host c, NativeGpu::NativeDisplayDcc d, uint32_t n, uint64_t bytes,
	                    std::atomic<bool>* busy) {
		const auto ma = device.mapMemory(a.memory, 0, VK_WHOLE_SIZE);
		const auto mb = device.mapMemory(b.memory, 0, VK_WHOLE_SIZE);
		void*      mc = nullptr;
		if (c.memory) {
			const auto m = device.mapMemory(c.memory, 0, VK_WHOLE_SIZE);
			mc           = m.result == vk::Result::eSuccess ? m.value : nullptr;
		}
		if (ma.result == vk::Result::eSuccess && mb.result == vk::Result::eSuccess) {
			for (const Host* h: {&a, &b, &c}) {
				if (h->memory && !h->coherent) {
					vk::MappedMemoryRange range {};
					range.memory = h->memory;
					range.size   = VK_WHOLE_SIZE;
					(void)device.invalidateMappedMemoryRanges(1, &range);
				}
			}
			const auto*    pa    = static_cast<const uint32_t*>(ma.value);
			const auto*    pb    = static_cast<const uint32_t*>(mb.value);
			const auto*    pc    = static_cast<const uint32_t*>(mc);
			uint64_t       raw_diff = 0;
			const uint64_t count = bytes / 4u;
			uint64_t       diff = 0, zero_a = 0, zero_b = 0, first = UINT64_MAX;
			uint64_t       hash_a = 1469598103934665603ull, hash_b = 1469598103934665603ull;
			uint32_t       bits = 0;
			for (uint64_t i = 0; i < count; i++) {
				const uint32_t x = pa[i];
				const uint32_t y = pb[i];
				hash_a           = (hash_a ^ x) * 1099511628211ull;
				hash_b           = (hash_b ^ y) * 1099511628211ull;
				zero_a += x == 0 ? 1u : 0u;
				zero_b += y == 0 ? 1u : 0u;
				if (pc != nullptr && pc[i] != y) raw_diff++;
				if (x != y) {
					if (first == UINT64_MAX) first = i;
					diff++;
					bits |= x ^ y;
				}
			}
			char where[160] = "";
			if (first != UINT64_MAX) {
				std::snprintf(where, sizeof(where), " (first at %llu,%llu: import 0x%08x, plain 0x%08x; differing bits 0x%08x)",
				              static_cast<unsigned long long>(first % d.width), static_cast<unsigned long long>(first / d.width),
				              pa[first], pb[first], bits);
			}
			std::fprintf(stderr, "presenter: KYTY_PRESENT_DCC_COMPARE: comparison %u: buffer 0x%llx, DCC 0x%llx (T# dwords 6/7 0x%08x "
			             "0x%08x), %ux%u: %llu of %llu pixels differ%s; hash import %016llx plain %016llx; zero pixels import "
			             "%llu plain %llu\n", n, static_cast<unsigned long long>(d.source), static_cast<unsigned long long>(d.dcc),
			             d.dcc6, d.dcc7, d.width, d.height, static_cast<unsigned long long>(diff),
			             static_cast<unsigned long long>(count), where, static_cast<unsigned long long>(hash_a),
			             static_cast<unsigned long long>(hash_b), static_cast<unsigned long long>(zero_a),
			             static_cast<unsigned long long>(zero_b));
			if (pc != nullptr) {
				std::fprintf(stderr, "presenter: KYTY_PRESENT_DCC_COMPARE: comparison %u raw-read control: the same pixels read "
				             "without DCC differ from the plain copy in %llu of %llu pixels\n", n,
				             static_cast<unsigned long long>(raw_diff), static_cast<unsigned long long>(count));
			}
		} else {
			std::fprintf(stderr, "presenter: KYTY_PRESENT_DCC_COMPARE: comparison %u: map failed\n", n);
		}
		if (ma.result == vk::Result::eSuccess) device.unmapMemory(a.memory);
		if (mb.result == vk::Result::eSuccess) device.unmapMemory(b.memory);
		if (mc != nullptr) device.unmapMemory(c.memory);
		FreeHost(device, a);
		FreeHost(device, b);
		FreeHost(device, c);
		busy->store(false, std::memory_order_release);
	}

	// Listed() per (format, modifier), asked once each; bounded (a title shows a few formats).
	static constexpr size_t kMaxListed = 16;
	struct ListedEntry {
		vk::Format format   = vk::Format::eUndefined;
		uint64_t   modifier = 0;
		bool       offered  = false;
	};
	bool ListedCached(GraphicContext& ctx, vk::Format format, uint64_t wanted) {
		for (const auto& l: m_listed) {
			if (l.format == format && l.modifier == wanted) return l.offered;
		}
		const bool offered = Listed(ctx, format, wanted);
		if (m_listed.size() < kMaxListed) m_listed.push_back({format, wanted, offered});
		return offered;
	}
	std::vector<ListedEntry> m_listed;

	std::mutex         m_mutex;
	std::vector<Entry> m_entries;
	uint64_t           m_tick    = 0;
	vk::Image             m_last_raw = nullptr; // GetDcc's entry's raw-read image
	uint64_t           m_flips   = 0;
	uint32_t           m_started = 0;
	uint64_t           m_busy_since = 0;
	uint32_t           m_said    = 0;
	bool               m_checked = false;
	bool               m_off     = false;
	std::atomic<bool>  m_busy {false};
};

static DccCompare& GetDccCompare() {
	static DccCompare c;
	return c;
}


Presenter::Presenter(WindowContext& window): m_impl(std::make_unique<Impl>(window)) {}

Presenter::~Presenter() = default;

Presenter::Frame& Presenter::PrepareFrame(CommandBuffer& buffer, const ImageInfo& info,
                                          uint64_t video_out_format, bool headset, bool native_eop) {
	return *PrepareFrameImpl(buffer, info, video_out_format, headset, false, native_eop);
}

Presenter::Frame* Presenter::TryPrepareFrameAhead(CommandBuffer& buffer, const ImageInfo& info,
                                                  uint64_t video_out_format) {
	std::vector<NativeGpu::NativeDmabufPiece> pieces;
	if (!m_impl->window.graphic_ctx.dma_buf_import_enabled ||
	    !NativeGpu::ShadowDmabufPieces(info.data.address, info.data.size, pieces)) return nullptr;
	return PrepareFrameImpl(buffer, info, video_out_format, false, true, false);
}

Presenter::Frame* Presenter::PrepareFrameImpl(CommandBuffer& buffer, const ImageInfo& info,
                                             uint64_t video_out_format, bool headset, bool ahead, bool native_eop) {
	KYTY_PROFILER_FUNCTION();
	EXIT_IF(buffer.IsInvalid());
	auto frame_format = info.pixel_format;
	switch (frame_format) {
		case vk::Format::eR8G8B8A8Srgb: frame_format = vk::Format::eR8G8B8A8Unorm; break;
		case vk::Format::eB8G8R8A8Srgb: frame_format = vk::Format::eB8G8R8A8Unorm; break;
		case vk::Format::eA2R10G10B10UnormPack32:
			// FSR's Vulkan backend accepts A2B10G10R10. Convert the displayed channels on the GPU rather than
			// reinterpreting the bits (which swaps red/blue), so Astro can use the same interpolation path.
			if (FrameGen::Enabled() && !headset) frame_format = vk::Format::eA2B10G10R10UnormPack32;
			break;
		default: break;
	}
	auto* frame = m_impl->frames.Acquire({info.extent.width, info.extent.height}, frame_format, ahead);
	if (frame == nullptr) return nullptr;
	frame->source_flags = VideoOutSourceFlags(video_out_format);
	frame->blank        = false;
	frame->fg_boundary  = 0;
	if (ahead) {
		(void)m_impl->renderer.InvalidateMemory(info.data.address, info.data.size, true);
	}
	Common::LockGuard render_lock(m_impl->renderer.GetMutex());
	static const bool direct_upload = [] {
		const char* value = std::getenv("KYTY_NATIVE_GPU_DIRECT_FRAME_UPLOAD");
		return value && value[0] == '1';
	}();
	// PresentSource: KYTY_NATIVE_GPU_DIRECT_FRAME_UPLOAD detiles the mirror into the frame, KYTY_PRESENT_DIRECT_DETILE
	// also reads supported display fragments in place (falling back to the mirror, then to the texture-cache path).
	auto&      scheduler = m_impl->renderer.GetCommandScheduler();
	const auto path      = PresentSource::Choose(direct_upload, PresentDirectDetile() || PresentTiledImport() ||
	                                             PresentDccImport() != 0 || PresentDccCompareEvery() != 0, native_eop, headset,
	                                             CanUploadNativeVideoOut(info, frame_format),
	                                             scheduler.Active() && &scheduler.Current() == &buffer);
	if (path != PresentSource::Path::TextureCache) {
		// KYTY_PRESENT_DIRECT_DETILE: the display buffer straight into the frame, when the frame keeps the buffer's bits
		// (the sRGB views map to UNORM of the same layout; the frame generation's A2R10G10B10 swap needs the blit).
		const bool same_bits = frame_format == info.pixel_format || info.pixel_format == vk::Format::eR8G8B8A8Srgb ||
		                       info.pixel_format == vk::Format::eB8G8R8A8Srgb;
		// KYTY_PRESENT_DCC_IMPORT: the title's DCC display buffer through RADV's DCC import, one copy into the frame (=1);
		// =2 imports only (control).
		if (same_bits && PresentDccImport() != 0 && NativeGpu::ShadowShowsNativeFrames()) {
			const auto copy_format = info.pixel_format == vk::Format::eR8G8B8A8Srgb   ? vk::Format::eR8G8B8A8Unorm
			                         : info.pixel_format == vk::Format::eB8G8R8A8Srgb ? vk::Format::eB8G8R8A8Unorm
			                                                                           : info.pixel_format;
			NativeGpu::NativeDisplayDcc d;
			const auto source = GetDccCompare().ForPresent(m_impl->window.graphic_ctx, m_impl->renderer.GetCommandScheduler(), info,
			                                               copy_format, &d);
			if (source && PresentDccImport() == 1 && PresentDccCompareEvery() == 0) {
				frame->Configure(m_impl->window.graphic_ctx, {info.extent.width, info.extent.height}, frame_format);
				frame->CopyFromImported(buffer, source, {info.extent.width, info.extent.height}, m_impl->window.graphic_ctx.queue_family);
				return frame;
			}
		}
		// KYTY_PRESENT_TILED_IMPORT: the display buffer imported as a tiled image, one copy into the frame.
		if (same_bits && PresentDccCompareEvery() == 0 && PresentDccImport() != 2 && PresentTiledImport() && NativeGpu::ShadowShowsNativeFrames()) {
			const auto source = GetTiledImports().Get(m_impl->window.graphic_ctx, m_impl->renderer.GetCommandScheduler(), info,
			                                          frame_format);
			if (source) {
				frame->Configure(m_impl->window.graphic_ctx, {info.extent.width, info.extent.height}, frame_format);
				frame->CopyFromImported(buffer, source, {info.extent.width, info.extent.height}, m_impl->window.graphic_ctx.queue_family);
				static std::atomic<bool> told {false};
				if (!told.exchange(true)) {
					std::fprintf(stderr, "presenter: KYTY_PRESENT_TILED_IMPORT: %ux%u display buffer (format %d) copied straight "
					             "from its tiled import\n", info.extent.width, info.extent.height, static_cast<int>(info.pixel_format));
				}
				return frame;
			}
		}

		{
			bool       in_place = false;
			const auto linear =
			    m_impl->renderer.GetTextureCache().DetileNativeVideoOut(info, path == PresentSource::Path::InPlace, &in_place);
			if (path == PresentSource::Path::InPlace) {
				// Under the renderer lock. Once each way, then a count every 3600 direct flips.
				static uint64_t direct_flips = 0, mirrored = 0;
				direct_flips++;
				mirrored += in_place ? 0 : 1;
				if (direct_flips == 1 || (!in_place && mirrored == 1) || direct_flips % 3600 == 0) {
					std::fprintf(stderr,
					             "presenter: KYTY_PRESENT_DIRECT_DETILE: %ux%u format %u %s; %llu of %llu direct flips "
					             "took the mirror\n",
					             info.extent.width, info.extent.height, static_cast<unsigned>(frame_format),
					             !linear.buffer ? "has no native source (texture-cache path)"
					             : in_place     ? "read in place"
					                            : "is in several pieces (mirror copy)",
					             static_cast<unsigned long long>(mirrored), static_cast<unsigned long long>(direct_flips));
				}
			}
			if (linear.buffer) {
				frame->Configure(m_impl->window.graphic_ctx, {info.extent.width, info.extent.height}, frame_format);
				const auto command = buffer.Handle();
				frame->Transit(command, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
				const auto copies = info.BufferCopies(linear.offset);
				Image::RecordUpload(command, frame->image.image, copies, linear.buffer, linear.offset, linear.size);
				if (same_bits && PresentDccCompareEvery() != 0) {
					GetDccCompare().Maybe(m_impl->window.graphic_ctx, scheduler, buffer, info, frame_format,
					                      {linear.buffer, linear.offset, linear.size, {copies.begin(), copies.end()}});
				}
				Common::DebugCounters::Add(Common::DebugCounters::Counter::TextureUploadBytes, linear.size);
				static bool reported = false; // under the renderer lock
				if (!reported) {
					reported = true;
					std::fprintf(stderr, "presenter: direct native EOP upload active (%ux%u, format %u)\n",
					             info.extent.width, info.extent.height, static_cast<unsigned>(frame_format));
				}
				return frame;
			}
		}
	}
	auto&             image = m_impl->ResolveSurface(info);
	if (image.backing.format == vk::Format::eUndefined) {
		EXIT("unsupported presentation source, image=%p\n", static_cast<const void*>(&image));
	}
	frame->Configure(m_impl->window.graphic_ctx,
	                 {image.backing.extent.width, image.backing.extent.height}, frame_format);
	frame->CopyFrom(buffer, image);
	if (headset) {
		// The frame holds the raw display-encoded pixels the headset needs.
		frame->Transit(buffer.Handle(), vk::ImageLayout::eTransferSrcOptimal,
		               vk::AccessFlagBits2::eTransferRead);
		Vr::OpenXrQueueEyeSource(buffer, frame->image);
	}
	return frame;
}

Presenter::Frame& Presenter::PrepareBlankFrame(uint32_t width, uint32_t height, bool opaque,
                                               CommandBuffer* producer) {
	KYTY_PROFILER_FUNCTION();
	auto              format = m_impl->frames.GetFormat();
	auto*             frame  = m_impl->frames.Acquire({width, height}, format);
	frame->source_flags = 0;
	frame->blank        = true;
	frame->fg_boundary  = 0;
	frame->Configure(m_impl->window.graphic_ctx, {width, height}, format);
	vk::ClearColorValue clear {};
	clear.float32[3] = opaque ? 1.0f : 0.0f;
	if (producer != nullptr) {
		EXIT_IF(producer->IsInvalid());
		frame->Clear(*producer, clear);
	} else {
		Common::LockGuard lock(m_impl->present_mutex);
		auto& command = m_impl->present_scheduler.BeginCommand();
		frame->Clear(command, clear);
		frame->present_tick = m_impl->present_scheduler.Submit();
	}
	return *frame;
}

bool Presenter::PresentLastFrame() {
	Common::LockGuard lock(m_impl->present_mutex);
	// Overlay refreshes only present what is on screen. Flushing here would break dynamic frame
	// generation's pair chain on nearly every vblank. The upstream window loop no longer exposes
	// a guest-paused state, so there is no pause-specific flush in this path.
	if (m_impl->PresentPendingReal()) {
		return true;
	}
	if (m_impl->layers[0].frame == nullptr && m_impl->layers[1].frame == nullptr) {
		return false;
	}
	m_impl->Present();
	return true;
}

bool Presenter::IsHdrSupported() const noexcept {
	return m_impl->swapchain.IsHdrSupported();
}

bool Presenter::NeedsSystemOverlayRefresh() const noexcept {
	const auto visual = GetSystemOverlayVisualState();
	// The external overlay is drawn into every present; it needs one only for a change while the game shows none
	// (its seq is part of the revision).
	return visual.active ||
	       visual.revision != m_impl->presented_overlay_revision.load(std::memory_order_acquire);
}

RenderContext& Presenter::Renderer() const noexcept {
	return m_impl->renderer;
}

void Presenter::Present(Frame& frame) {
	const Layer layer {&frame, 0, false};
	Present(std::span(&layer, 1));
}

void Presenter::Present(std::span<const Layer> layers) {
	Common::LockGuard lock(m_impl->present_mutex);
	auto&             impl = *m_impl;
	static uint64_t fg_present_inputs = 0;
	if (!Common::QuietPlay() && FrameGen::Enabled() && (++fg_present_inputs <= 3 || fg_present_inputs % 600 == 0)) {
		std::fprintf(stderr, "[frame generation] present layers=%zu first_bus=%d active=%d\n", layers.size(),
		             layers.empty() ? -1 : layers[0].bus, FrameGen::Active() ? 1 : 0);
	}
	if (impl.fg != nullptr) {
		impl.fg->Retire(impl.present_scheduler.GetMasterSemaphore());
	}
	// A real frame still waiting for its tick goes first (a flip came before it), then this one.
	(void)impl.PresentPendingReal();
	if (layers.size() == 1 && layers[0].bus == 0 && layers[0].frame != nullptr && impl.EnqueueDynamic(*layers[0].frame)) {
		return; // shown by DynamicTick, on this vblank or a later one
	}
	impl.FlushDynamic();
	if (layers.size() == 1 && layers[0].bus == 0 && layers[0].frame != nullptr && impl.TryFrameGen(*layers[0].frame)) {
		return;
	}
	for (const auto& layer: layers) {
		EXIT_IF(layer.bus < 0 || layer.bus >= static_cast<int>(m_impl->layers.size()));
		auto& previous = m_impl->layers[layer.bus];
		if (previous.frame != nullptr) {
			m_impl->frames.Release(previous.frame);
		}
		previous = layer;
	}
	m_impl->Present();
}

void Presenter::SetFrameGuides(Frame& frame, uint64_t boundary) {
	frame.fg_boundary = boundary;
}

void Presenter::ClearLayer(int bus) {
	if (static_cast<size_t>(bus) >= m_impl->layers.size()) {
		return;
	}
	Common::LockGuard lock(m_impl->present_mutex);
	if (bus == 0) {
		m_impl->DropPendingReal();
		m_impl->FlushDynamic();
	}
	auto& layer = m_impl->layers[bus];
	if (layer.frame != nullptr) {
		m_impl->frames.Release(layer.frame);
		layer = {};
	}
}

void Presenter::Impl::Present() {
	KYTY_PROFILER_FUNCTION();
	using Common::DebugCounters::Counter;
	using Common::DebugCounters::ScopedTimer;
	ScopedTimer present_time(Counter::PresentNs);

	const auto overlay_visual = GetSystemOverlayVisualState();
	direct_streak.store(0, std::memory_order_relaxed);
	// Keep black/blank flips in the current color space; only real main-bus frames switch it.
	const auto* main_frame = layers[0].frame;
	const bool hdr_changed = main_frame != nullptr && !main_frame->blank &&
	                         swapchain.SetHdr(main_frame->IsHdr());
	if (!swapchain.Exists()) {
		// Released while direct flips ran; this present (menu, toast, fallback flip) needs it again.
		swapchain.Create();
		frames.SetFormat(swapchain.Format());
		NoteSwapchain();
		std::fprintf(stderr, "direct present: Vulkan swapchain created again\n");
	} else if (hdr_changed || swapchain.NeedsResize()) {
		// Some window systems keep presenting an old swapchain after a resize.
		RecoverSwapchain(Swapchain::Status::Recreate);
	}
	for (uint32_t attempt = 0; attempt < 2; attempt++) {
		if (swapchain.ImageCount() == 0) {
			return;
		}
		auto status = [&] {
			ScopedTimer acquire_time(Counter::PresentAcquireNs);
			return swapchain.AcquireNextImage(present_scheduler);
		}();
		if (status != Swapchain::Status::Success) {
			RecoverSwapchain(status);
			continue;
		}
		// present_mutex owns the prepared frames and this scheduler. Only queue submission
		// is shared with rendering, and it has its own queue_mutex.
		auto&      command = present_scheduler.BeginCommand();
		const bool draw_system_overlay = [&] {
			ScopedTimer overlay_time(Counter::OverlayNs);
			return (overlay_visual.active || PerformanceOverlayEnabled()) &&
			       swapchain.PrepareSystemOverlay();
		}();
		swapchain.RecordPresentCommands(command, layers[0].frame, layers[1],
		                                draw_system_overlay);
		NativeGpu::ShadowYieldGfxRing();
		const auto tick = swapchain.Submit(present_scheduler);
		for (const auto& layer: layers) {
			if (layer.frame != nullptr) {
				layer.frame->present_tick = tick;
				if (layer.frame->fg_detail) layer.frame->fg_detail->present_tick = tick;
			}
		}
		status = swapchain.Present(layers[0].frame);
		if (status != Swapchain::Status::Success) {
			RecoverSwapchain(status);
			continue;
		}

		presented_overlay_revision.store(overlay_visual.revision, std::memory_order_release);
		window.loop.presented_frames.fetch_add(1, std::memory_order_relaxed);
		PerformanceOverlayRecordDisplayPresent(layers[0].frame != nullptr && layers[0].frame->fg_generated);
		return;
	}
	LOGF("Vulkan presentation retry exhausted; dropping frame\n");
	Common::DebugCounters::Add(Common::DebugCounters::Counter::DroppedPresents);
}

void Presenter::Discard(Frame& frame) {
	m_impl->frames.Release(&frame);
}

bool Presenter::PresentPendingFrame(bool allow_repeat) {
	Common::LockGuard lock(m_impl->present_mutex);
	if (!allow_repeat && m_impl->fg_real == nullptr) return false;
	return m_impl->PresentPendingReal();
}

bool Presenter::FrameGenTick() {
	Common::LockGuard lock(m_impl->present_mutex);
	return m_impl->DynamicTick();
}

static void CountFgPresent(bool generated);
// Dynamic mode diagnostics, printed with the cadence line: ticks, ticks between two real frames (interpolation
// wanted), and why none was made (no guides for the pair, Advance failed, a priming generation).
static struct {
	uint64_t ticks, between, wanted, no_guides, advance_failed, advances, resets, priming, gaps[5], untagged, arrived;
} g_dyn {};

void Presenter::Impl::Unref(Frame* f) {
	if (f != nullptr && f != layers[0].frame && f != fg_real && !Queued(f)) {
		frames.Release(f);
	}
}

void Presenter::Impl::ShowFrame(Frame* f) {
	Frame* old = layers[0].frame;
	layers[0]  = {f, 0, false};
	if (old != f) {
		Unref(old);
	}
	Present();
}

// Leaves dynamic mode: the newest queued frame is shown, the rest go back (with their guides).
void Presenter::Impl::FlushDynamic() {
	if (fg_reals.empty()) {
		return;
	}
	Frame* newest = fg_reals.back().frame;
	for (auto& r: fg_reals) {
		if (r.guides_ok) NativeUpscaler::FgRelease(r.guides.set); // (FSR 3's DropGuides, or MAKO FG's)
	}
	std::vector<Frame*> queued;
	for (auto& r: fg_reals) queued.push_back(r.frame);
	fg_reals.clear();
	fg_gaps.clear();
	dyn_need.clear();
	dyn_interval = 0;
	fg_pair_a = fg_pair_b = nullptr;
	Frame* previously_shown = layers[0].frame;
	const bool replaced = newest != previously_shown;
	if (replaced) ShowFrame(newest); // releases the previous layer after the queue was detached
	for (Frame* f: queued) {
		if (!replaced || f != previously_shown) Unref(f); // that queued layer was already released by ShowFrame
	}
}

// A flip's real frame in dynamic mode (`real` owned: busy). False: not this mode or not such a frame.
static double SteadySec() {
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// KYTY_FRAMEGEN_DYNAMIC_CLOCK=tick|smooth (read once; unset: smooth; Etisare 536f865e4): how the dynamic cadence (FSR 3
// and MAKO FG) decides what each vblank shows.
//  tick    a real frame's content time is the whole tick it arrived at, and the vblank shows the time (gap - 1) ticks
//          back, gap being the largest of the last 8 arrival gaps. A title a little under half the refresh rate
//          (about 29 real frames a second on 60 ticks) arrives 2, 2, ... 2, 3 ticks apart: every 3 moves the shown time
//          one tick back and, 8 frames later, one tick forward: two hitches per slow frame.
//  smooth  a real frame's content time is where in the tick it arrived (a fraction), smoothed by the frames' own
//          interval, and the vblank shows a time a fixed latency back: the largest (arrival tick - time of the frame
//          before - 1) of the last 16 frames, raised at once and lowered by 0.02 tick per tick. Content then moves
//          one tick per tick, and the generated frame's place between its two real frames is whatever that asks for.
static bool DynSmooth() {
	static const bool on = [] {
		const char* v = std::getenv("KYTY_FRAMEGEN_DYNAMIC_CLOCK");
		const bool  b = v == nullptr || std::strcmp(v, "tick") != 0;
		if (!b) std::fprintf(stderr, "[frame generation] dynamic: the whole-tick content clock (KYTY_FRAMEGEN_DYNAMIC_CLOCK=tick; unset: smooth)\n");
		return b;
	}();
	return on;
}

static void TrimHostHeap() {
#if defined(__GLIBC__)
	malloc_trim(0);
#endif
}

static vk::Extent2D MakoWorkingExtent(vk::Extent2D real) {
	const uint32_t wh = NativeUpscaler::FgPresenterWorkingHeight();
	if (wh == 0 || real.height <= wh) return real;
	return {static_cast<uint32_t>(static_cast<uint64_t>(real.width) * wh / real.height), wh};
}

static uint64_t MakoEstimateBytes(vk::Extent2D extent, bool lsfg) {
	const uint64_t px = static_cast<uint64_t>(extent.width) * extent.height;
	return lsfg ? (px * 16u + (32ull << 20)) : (px * 14u + (50ull << 20));
}

// MAKO FG's generator for this flip (2x or dynamic), made anew when the variant row changed what runs. Null: none
// (the presenter cannot start frame generation yet or it failed).
MakoFrameGen::Generator* Presenter::Impl::MakoGenerator() {
	auto keep_ext = [&]() -> vk::Extent2D {
		return layers[0].frame ? vk::Extent2D {layers[0].frame->image.extent.width, layers[0].frame->image.extent.height} : vk::Extent2D {};
	};
	if (const uint32_t e = MakoVariant::Epoch().load(std::memory_order_relaxed); e != mako_epoch) {
		if (mako != nullptr) {
			std::fprintf(stderr, "[MAKO FG] variant changed to %s during play: a new generator\n", MakoVariant::Value(MakoVariant::Current()));
			mako.reset();
			frames.TrimIdle(keep_ext());
			TrimHostHeap();
		}
		if (mako_fail_told) ImagePipeline::ClearFallback("framegen"); // (the new one gets its own try)
		mako_fail_told = false;
		mako_epoch     = e;
	}
	// LSFG (Cralant's PR 68) is the Generator's other backend: one Generator, made for the one chosen.
	if (mako != nullptr && mako->IsLsfg() != FrameGen::Lsfg()) {
		mako.reset();
		frames.TrimIdle(keep_ext());
		TrimHostHeap();
		if (mako_fail_told) ImagePipeline::ClearFallback("framegen");
		mako_fail_told = false;
	}
	if (mako_fail_told) return nullptr;
	if (mako == nullptr) {
		if (!NativeUpscaler::FgPresenterCanStart()) return nullptr;
		mako = std::make_unique<MakoFrameGen::Generator>(window.graphic_ctx, present_scheduler,
		                                                 FrameGen::Lsfg() ? MakoFrameGen::Backend::Lsfg : MakoFrameGen::Backend::Mako);
	}
	if (mako->Failed()) {
		// (off until the variant or the setting changes; its reason is in the log above)
		mako_fail_told = true;
		if (mako->IsLsfg()) {
			ImagePipeline::ReportFallback("framegen", "LSFG (2x)", "Off", "LSFG did not start or stopped (libkyty-lsfg.so or Lossless.dll: see the log)");
		} else {
			ImagePipeline::ReportFallback("framegen", "MAKO FG", "Off", "MAKO FG did not start (its program or model: see the log)");
		}
		mako.reset();
		frames.TrimIdle(keep_ext());
		TrimHostHeap();
		NativeUpscaler::FgPresenterFailed();
		return nullptr;
	}
	return mako.get();
}

// A flip's real frame in dynamic mode (`real` owned: busy). False: not this mode or not such a frame.
bool Presenter::Impl::EnqueueDynamic(Frame& real) {
	auto keep_ext = [&]() -> vk::Extent2D {
		return layers[0].frame ? vk::Extent2D {layers[0].frame->image.extent.width, layers[0].frame->image.extent.height} : vk::Extent2D {};
	};
	if (!FrameGen::Dynamic() || !FrameGen::Active()) {
		if (fg_was_dynamic) {
			FlushDynamic();
			if (fg != nullptr) {
				fg.reset(); // the 2x mode or none: its own generator, fresh
				frames.TrimIdle(keep_ext());
				TrimHostHeap();
			}
			if (!FrameGen::Active() && mako != nullptr) {
				mako.reset();
				frames.TrimIdle(keep_ext());
				TrimHostHeap();
			} else if (mako != nullptr) {
				mako->Reset(); // (MAKO FG's 2x: a new history)
			}
			fg_was_dynamic = false;
		}
		return false;
	}
	if (real.blank || !(real.image.usage & vk::ImageUsageFlagBits::eSampled)) {
		return false;
	}
	// KYTY_FRAMEGEN=mako_dynamic: MAKO FG generates (Kyty's runtime, at the phase's time t), else FSR 3.
	const bool mk = FrameGen::Mako();
	if (!fg_was_dynamic) {
		if (fg != nullptr) {
			fg.reset();
			frames.TrimIdle(keep_ext());
			TrimHostHeap();
		}
		if (mako != nullptr) mako->Reset();
		fg_was_dynamic = true;
	}
	if (mk) {
		if (fg != nullptr) {
			fg.reset();
			frames.TrimIdle(keep_ext());
			TrimHostHeap();
		}
		if (mako != nullptr && mako->IsLsfg()) {
			mako.reset(); // (LSFG runs 2x only)
			frames.TrimIdle(keep_ext());
			TrimHostHeap();
		}
		if (MakoGenerator() == nullptr) return false;
		static bool told = false;
		if (!mako->CanDynamic() && !told) {
			told = true;
			std::fprintf(stderr, "[MAKO FG] the dynamic cadence (KYTY_FRAMEGEN=mako_dynamic) needs Kyty's runtime "
			                     "(MAKO FG variant flow or game): MAKO FG's program generates nothing at it\n");
		}
	} else {
		if (mako != nullptr) {
			mako.reset();
			frames.TrimIdle(keep_ext());
			TrimHostHeap();
		}
		if (fg == nullptr) {
			fg = std::make_unique<FrameGen::Generator>(window.graphic_ctx);
		}
	}
	FgReal r {&real, fg_tick + 1, false, {}};
	{ // its content time: where in the running tick it arrived, smoothed by the frames' interval (DynSmooth)
		const double raw  = dyn_period > 0 && dyn_tick_t > 0 ? static_cast<double>(fg_tick) + std::clamp((SteadySec() - dyn_tick_t) / dyn_period, 0.0, 1.0)
		                                                     : static_cast<double>(fg_tick + 1);
		const double step = raw - dyn_prev_raw;
		if (fg_reals.empty() || step <= 0 || step > 6.0) { // the first one, or after a pause: no interval yet
			r.time       = raw;
			dyn_interval = 0;
		} else {
			dyn_interval      = dyn_interval <= 0 ? step : dyn_interval + 0.1 * (step - dyn_interval);
			const double pred = fg_reals.back().time + dyn_interval;
			r.time            = std::max(fg_reals.back().time + 0.25, pred + 0.25 * (raw - pred));
			dyn_need.push_back(static_cast<double>(r.tick) - fg_reals.back().time - 1.0);
			while (dyn_need.size() > 16) dyn_need.pop_front();
		}
		dyn_prev_raw = raw;
	}
	g_dyn.arrived++;
	g_dyn.untagged += real.fg_boundary == 0 ? 1 : 0;
	r.guides_ok = mk ? !mako->Failed() && mako->TakeGuides(&r.guides, real.fg_boundary) : fg->TakeGuides(&r.guides, real.fg_boundary);
	if (!fg_reals.empty()) {
		fg_gaps.push_back(std::max<uint64_t>(1, r.tick - fg_reals.back().tick));
		while (fg_gaps.size() > 8) fg_gaps.pop_front();
	}
	fg_reals.push_back(r);
	while (fg_reals.size() > 4) { // (a stall: the oldest can no longer be shown)
		FgReal old = fg_reals.front();
		fg_reals.pop_front();
		if (old.guides_ok) NativeUpscaler::FgRelease(old.guides.set);
		Unref(old.frame);
	}
	return true;
}

// Once per vblank (VideoOut PresentThread, after its flips): presents what dynamic mode shows on this vblank.
bool Presenter::Impl::DynamicTick() {
	fg_tick++;
	g_dyn.ticks++;
	const double tick_now = SteadySec();
	if (dyn_tick_t > 0) {
		if (const double dt = tick_now - dyn_tick_t; dt > 0.002 && dt < 0.1) dyn_period = dyn_period <= 0 ? dt : dyn_period + 0.05 * (dt - dyn_period);
	}
	dyn_tick_t = tick_now;
	if (fg_reals.empty()) {
		return false;
	}
	const bool mk = FrameGen::Mako(); // (KYTY_FRAMEGEN=mako_dynamic: EnqueueDynamic made `mako`, not `fg`)
	if (fg != nullptr) {
		fg->Retire(present_scheduler.GetMasterSemaphore());
	}
	uint64_t gap = 1;
	for (const uint64_t g: fg_gaps) gap = std::max(gap, g);
	gap                 = std::min<uint64_t>(gap, 4);
	double     tau    = static_cast<double>(fg_tick - (gap - 1)); // the content time this vblank shows, in ticks
	const bool smooth = DynSmooth();
	if (smooth) {
		double want = 1.0;
		for (const double d: dyn_need) want = std::max(want, d);
		dyn_latency += std::clamp(std::min(want, 4.0) - dyn_latency, -0.02, 0.5);
		tau = static_cast<double>(fg_tick) - dyn_latency;
	}
	const auto when = [smooth](const FgReal& r) { return smooth ? r.time : static_cast<double>(r.tick); };
	if (auto* trace = Kyty::CriticalPath::Get()) {
		trace->Put(Kyty::CriticalPath::Event::DynamicTick, Kyty::CriticalPath::Now(), fg_tick, gap - 1,
		           fg_reals.size(), fg_reals.back().frame->fg_boundary);
	}
	// A: the newest real frame at or before tau; B: the one after it.
	size_t a = 0;
	for (size_t i = 0; i < fg_reals.size(); i++) {
		if (when(fg_reals[i]) <= tau) a = i;
	}
	while (a > 0) { // older frames can no longer be shown
		FgReal old = fg_reals.front();
		fg_reals.pop_front();
		a--;
		if (old.guides_ok) NativeUpscaler::FgRelease(old.guides.set);
		if (old.frame == fg_pair_a || old.frame == fg_pair_b) {
			// still the generator's pair: keep nothing (a later pair starts over if it does not follow)
		}
		Unref(old.frame);
	}
	FgReal&        A       = fg_reals[0];
	FgReal*        B       = fg_reals.size() >= 2 ? &fg_reals[1] : nullptr;
	CommandBuffer* command = nullptr;
	const bool     usable  = (mk ? mako != nullptr && !mako->Failed() && mako->CanDynamic() : fg != nullptr) && FrameGen::Active() && B != nullptr && A.frame->image.extent == B->frame->image.extent &&
	                    A.frame->image.format == B->frame->image.format && A.frame->source_flags == B->frame->source_flags;
	const vk::Extent2D extent = B != nullptr ? vk::Extent2D {B->frame->image.extent.width, B->frame->image.extent.height} : vk::Extent2D {};
	FrameGen::Target   bt {}, at {};
	if (B != nullptr) {
		bt = {B->frame->image.image, B->frame->image.format, extent, B->frame->image.usage, B->frame->fg_boundary, B->frame->IsLinear()};
		at = {A.frame->image.image, A.frame->image.format, extent, A.frame->image.usage, A.frame->fg_boundary, A.frame->IsLinear()};
	}
	// The generator follows every pair in order, as soon as its second frame is here, generating or not: optical flow
	// and FSR's history need each frame (a pair of back-to-back frames, which needs no generated frame, included).
	bool ready = B != nullptr && fg_pair_a == A.frame && fg_pair_b == B->frame;
	if (usable && !ready && !B->guides_ok) g_dyn.no_guides++;
	auto ensure_view = [&](Frame& f) {
		if (f.view) return true;
		vk::ImageViewCreateInfo v {};
		v.image = f.image.image; v.viewType = vk::ImageViewType::e2D; v.format = f.image.format;
		v.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
		return window.graphic_ctx.device.createImageView(&v, nullptr, &f.view) == vk::Result::eSuccess;
	};
	const vk::Extent2D work_extent = (mk && B != nullptr && (B->frame->image.usage & vk::ImageUsageFlagBits::eTransferSrc))
	                                     ? MakoWorkingExtent(extent)
	                                     : extent;
	Frame*             work_a      = nullptr;
	Frame*             work_b      = nullptr;
	auto               prepare_mako_input = [&](Frame& src, Frame*& work_out, MakoFrameGen::FrameRef* out_ref) {
		if (work_extent != extent) {
			if (!(src.image.usage & vk::ImageUsageFlagBits::eTransferSrc)) return false;
			work_out = frames.Acquire(work_extent, src.image.format);
			if (!work_out->Configure(window.graphic_ctx, work_extent, src.image.format, true) || !ensure_view(*work_out)) {
				frames.Release(work_out);
				work_out = nullptr;
				return false;
			}
			work_out->source_flags = src.source_flags;
			work_out->blank        = false;
			work_out->fg_boundary  = src.fg_boundary;
			src.Transit(command->Handle(), vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead);
			work_out->Transit(command->Handle(), vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
			vk::ImageBlit blit {};
			blit.srcSubresource = blit.dstSubresource = vk::ImageSubresourceLayers {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
			blit.srcOffsets[1]  = vk::Offset3D {static_cast<int32_t>(extent.width), static_cast<int32_t>(extent.height), 1};
			blit.dstOffsets[1]  = vk::Offset3D {static_cast<int32_t>(work_extent.width), static_cast<int32_t>(work_extent.height), 1};
			command->Handle().blitImage(src.image.image, vk::ImageLayout::eTransferSrcOptimal, work_out->image.image,
			                            vk::ImageLayout::eTransferDstOptimal, blit, vk::Filter::eLinear);
			work_out->Transit(command->Handle(), vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
			*out_ref = {work_out->view, work_extent, src.IsHdr(), src.IsLinear(), work_out->image.format, src.fg_boundary,
			            work_out->image.image};
			return true;
		}
		if (!ensure_view(src)) return false;
		src.Transit(command->Handle(), vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
		*out_ref = {src.view, extent, src.IsHdr(), src.IsLinear(), src.image.format, src.fg_boundary, src.image.image};
		return true;
	};
	if (usable && !ready && B->guides_ok && mk) {
		// MAKO FG: each real frame into its history once, in order (A first when the pair does not follow the last one).
		command            = &present_scheduler.BeginCommand();
		const bool follows = fg_pair_b == A.frame;
		bool       in      = true;
		MakoFrameGen::FrameRef ref_a {}, ref_b {};
		if (!follows) {
			mako->Reset();
			in = prepare_mako_input(*A.frame, work_a, &ref_a) && mako->RecordInputDynamic(command->Handle(), ref_a, nullptr);
		}
		if (in && prepare_mako_input(*B->frame, work_b, &ref_b)) {
			in = mako->RecordInputDynamic(command->Handle(), ref_b, &B->guides); // (consumes the guides)
		} else {
			in = false;
			NativeUpscaler::FgRelease(B->guides.set);
		}
		ready = in && mako->Schedule();
		g_dyn.advances++;
		g_dyn.resets += follows ? 0 : 1;
		g_dyn.advance_failed += ready ? 0 : 1;
		B->guides_ok = false;
		fg_pair_a    = ready ? A.frame : nullptr;
		fg_pair_b    = ready ? B->frame : nullptr;
	} else if (usable && !ready && B->guides_ok) {
		command            = &present_scheduler.BeginCommand();
		const bool follows = fg_pair_b == A.frame;
		B->frame->Transit(command->Handle(), vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead);
		A.frame->Transit(command->Handle(), vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
		fg->SetHdr(B->frame->IsHdr());
		ready = fg->Advance(command->Handle(), follows ? &at : nullptr, bt, B->guides, !follows);
		g_dyn.advances++;
		g_dyn.resets += follows ? 0 : 1;
		g_dyn.advance_failed += ready ? 0 : 1;
		B->guides_ok = false; // read (or released) by Advance
		fg_pair_a    = ready ? A.frame : nullptr;
		fg_pair_b    = ready ? B->frame : nullptr;
	}
	// What this vblank shows: the real frame at tau, a generated one between A and B, or the nearer real one.
	const double ta      = when(A), tb = B != nullptr ? when(*B) : ta;
	const bool   between = B != nullptr && tau > ta && tb > ta;
	const float  phase   = between ? static_cast<float>(std::min(1.0, (tau - ta) / (tb - ta))) : 0.0f;
	const bool  wanted  = between && phase > 0.08f && phase < 0.92f; // (near a real frame: that frame)
	if (between) {
		g_dyn.between++;
		g_dyn.wanted += wanted ? 1 : 0;
		g_dyn.gaps[std::min<uint64_t>(B->tick - A.tick, 4)]++;
	}
	Frame* generated = nullptr;
	bool   shown     = false;
	bool   dumping   = false;
	if (usable && ready && wanted) {
		if (command == nullptr) command = &present_scheduler.BeginCommand();
		const vk::Extent2D out_extent = mk ? work_extent : fg->OutputExtent(extent);
		generated        = frames.Acquire(out_extent, B->frame->image.format);
		generated->source_flags = B->frame->source_flags;
		generated->blank        = false;
		generated->fg_generated = true;
		generated->fg_boundary  = 0;
		generated->fg_parent    = B->frame->fg_boundary;
		generated->Configure(window.graphic_ctx, out_extent, B->frame->image.format);
		B->frame->Transit(command->Handle(), vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
		generated->Transit(command->Handle(), vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderWrite);
		if (mk) { // (MAKO FG reads its own history copies of A and B)
			shown = static_cast<bool>(generated->image.usage & vk::ImageUsageFlagBits::eStorage) && ensure_view(*generated);
			if (shown) {
				NativeUpscaler::FgNoteExternalPresenter(out_extent.width, out_extent.height, MakoEstimateBytes(out_extent, false));
				mako->RecordOutputAt(command->Handle(),
				                     {generated->view, out_extent, B->frame->IsHdr(), B->frame->IsLinear(), generated->image.format, 0, generated->image.image},
				                     phase);
			}
		} else {
			const FrameGen::Target ot {generated->image.image, generated->image.format, out_extent, generated->image.usage};
			shown = (generated->image.usage & vk::ImageUsageFlagBits::eStorage) && fg->Generate(command->Handle(), bt, ot, phase);
			dumping = shown && fg->DumpRecord(command->Handle(), bt, ot);
		}
		generated->image.state = {vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderWrite, vk::ImageLayout::eGeneral};
	}
	if (command != nullptr) {
		const uint64_t tick = present_scheduler.Submit();
		if (mk) {
			mako->Submitted(tick);
		} else {
			fg->Submitted(tick);
		}
		if (work_a != nullptr) {
			work_a->present_tick = tick;
			frames.Release(work_a);
		}
		if (work_b != nullptr) {
			work_b->present_tick = tick;
			frames.Release(work_b);
		}
		if (dumping) { present_scheduler.Wait(tick); fg->DumpWrite(); }
		A.frame->present_tick = std::max(A.frame->present_tick, tick); // read by this submission
		B->frame->present_tick = std::max(B->frame->present_tick, tick);
		if (generated != nullptr) {
			generated->present_tick = tick;
		}
	}
	if (shown) {
		ShowFrame(generated);
		CountFgPresent(true);
		return true;
	}
	if (generated != nullptr) {
		g_dyn.priming++;
		frames.Release(generated);
	}
	Frame* real = !between || phase < 0.5f ? A.frame : B->frame;
	if (layers[0].frame == real) {
		return false;
	}
	ShowFrame(real);
	CountFgPresent(false);
	return true;
}

// Frame generation's cadence, every 5 s on stderr: generated and real frames presented.
static void CountFgPresent(bool generated) {
	if (Common::QuietPlay()) { g_dyn = {}; return; }
	static uint64_t gen = 0, real = 0;
	static auto     since = std::chrono::steady_clock::now();
	(generated ? gen : real)++;
	const auto now = std::chrono::steady_clock::now();
	if (const double s = std::chrono::duration<double>(now - since).count(); s >= 5.0) {
		std::fprintf(stderr, "[frame generation] %.1f s: %llu generated + %llu real presents (%.1f + %.1f per second)\n", s,
		             static_cast<unsigned long long>(gen), static_cast<unsigned long long>(real), gen / s, real / s);
		if (g_dyn.ticks != 0) {
			std::fprintf(stderr,
			             "[frame generation] dynamic: %llu ticks, %llu between frames (%llu wanted), gaps 1:%llu 2:%llu 3:%llu 4+:%llu; "
			             "%llu advances (%llu resets, %llu failed), %llu without guides, %llu priming; %llu frames, %llu untagged\n",
			             (unsigned long long)g_dyn.ticks, (unsigned long long)g_dyn.between, (unsigned long long)g_dyn.wanted,
			             (unsigned long long)g_dyn.gaps[1], (unsigned long long)g_dyn.gaps[2], (unsigned long long)g_dyn.gaps[3],
			             (unsigned long long)g_dyn.gaps[4], (unsigned long long)g_dyn.advances, (unsigned long long)g_dyn.resets,
			             (unsigned long long)g_dyn.advance_failed, (unsigned long long)g_dyn.no_guides, (unsigned long long)g_dyn.priming,
			             (unsigned long long)g_dyn.arrived, (unsigned long long)g_dyn.untagged);
			g_dyn = {};
		}
		gen = real = 0;
		since      = now;
	}
}

bool Presenter::Impl::PresentPendingReal() {
	if (fg_real == nullptr) {
		if (fg_repeat && layers[0].frame != nullptr && NativeUpscaler::FrameGenActive()) {
			fg_repeat = false;
			Present();
			return true;
		}
		fg_repeat = false;
		return false;
	}
	CountFgPresent(false);
	auto& main = layers[0];
	if (main.frame != nullptr && main.frame != fg_real) {
		frames.Release(main.frame);
	}
	main    = {fg_real, 0, false};
	fg_real = nullptr;
	Present();
	return true;
}

// Called with present_mutex held and `real` this flip's main-bus frame (owned: busy).

bool Presenter::Impl::TryMakoFrameGen(Frame& real) {
	if (MakoGenerator() == nullptr || mako->Failed()) return false;
	if (real.blank || !(real.image.usage & vk::ImageUsageFlagBits::eSampled)) {
		mako->Reset();
		return false;
	}
	const vk::Extent2D extent {real.image.extent.width, real.image.extent.height};
	const vk::Extent2D work_extent = (real.image.usage & vk::ImageUsageFlagBits::eTransferSrc) ? MakoWorkingExtent(extent) : extent;
	const bool         scaled      = work_extent != extent;
	auto ensure_view = [&](Frame& f) {
		if (f.view) return true;
		vk::ImageViewCreateInfo v {};
		v.image = f.image.image; v.viewType = vk::ImageViewType::e2D; v.format = f.image.format;
		v.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
		return window.graphic_ctx.device.createImageView(&v, nullptr, &f.view) == vk::Result::eSuccess;
	};
	if (!scaled && !ensure_view(real)) return false;
	Frame* work = nullptr;
	if (scaled) {
		work = frames.Acquire(work_extent, real.image.format);
		if (!work->Configure(window.graphic_ctx, work_extent, real.image.format, true) || !ensure_view(*work)) {
			frames.Release(work);
			mako->Reset();
			return false;
		}
		work->source_flags = real.source_flags;
		work->blank        = false;
		work->fg_boundary  = real.fg_boundary;
	}
	Frame* generated = frames.Acquire(work_extent, real.image.format);
	if (!generated->Configure(window.graphic_ctx, work_extent, real.image.format, true) ||
	    !(generated->image.usage & vk::ImageUsageFlagBits::eStorage) || !ensure_view(*generated)) {
		if (work != nullptr) frames.Release(work);
		frames.Release(generated);
		mako->Reset();
		return false;
	}
	generated->source_flags = real.source_flags;
	generated->blank        = false;
	generated->fg_generated = true;
	generated->fg_boundary  = 0;
	generated->fg_parent    = real.fg_boundary;
	generated->fg_detail    = nullptr;
	auto& input = present_scheduler.BeginCommand();
	if (scaled) {
		real.Transit(input.Handle(), vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead);
		work->Transit(input.Handle(), vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
		vk::ImageBlit blit {};
		blit.srcSubresource = blit.dstSubresource = vk::ImageSubresourceLayers {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
		blit.srcOffsets[1]  = vk::Offset3D {static_cast<int32_t>(extent.width), static_cast<int32_t>(extent.height), 1};
		blit.dstOffsets[1]  = vk::Offset3D {static_cast<int32_t>(work_extent.width), static_cast<int32_t>(work_extent.height), 1};
		input.Handle().blitImage(real.image.image, vk::ImageLayout::eTransferSrcOptimal, work->image.image,
		                         vk::ImageLayout::eTransferDstOptimal, blit, vk::Filter::eLinear);
		work->Transit(input.Handle(), vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
	} else {
		real.Transit(input.Handle(), vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
	}
	const Frame&                 in_frame = scaled ? *work : real;
	const MakoFrameGen::FrameRef source {in_frame.view, work_extent, real.IsHdr(), real.IsLinear(), in_frame.image.format,
	                                     real.fg_boundary, in_frame.image.image};
	SubmitInfo     in_submit;
	const bool     recorded = mako->RecordInput(input.Handle(), source, &in_submit);
	const uint64_t in_tick  = present_scheduler.Submit(in_submit);
	mako->Submitted(in_tick);
	real.present_tick = std::max(real.present_tick, in_tick);
	if (work != nullptr) {
		work->present_tick = in_tick;
		frames.Release(work);
	}
	if (!recorded || !mako->Schedule()) {
		frames.Release(generated);
		// The first frame of a history only primes it: shown now and again at the next vblank, as a skipped FSR 3 one.
		fg_repeat = recorded && !mako->Failed() && NativeUpscaler::FrameGenActive();
		return false;
	}
	auto& output = present_scheduler.BeginCommand();
	generated->Transit(output.Handle(), vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderWrite);
	SubmitInfo out_submit;
	mako->RecordOutput(output.Handle(), {generated->view, work_extent, real.IsHdr(), real.IsLinear(), generated->image.format, 0, generated->image.image},
	                   &out_submit);
	generated->image.state = {vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderWrite, vk::ImageLayout::eGeneral};
	const uint64_t tick    = present_scheduler.Submit(out_submit);
	mako->Submitted(tick);
	// The live PSSR session counts real/generated pairs once the presenter reports its interpolation height.
	NativeUpscaler::FgNoteExternalPresenter(work_extent.width, work_extent.height, MakoEstimateBytes(work_extent, mako->IsLsfg()));
	generated->present_tick = tick;
	auto& main              = layers[0];
	if (main.frame != nullptr) frames.Release(main.frame);
	main = {generated, 0, false};
	Present();
	CountFgPresent(true);
	fg_real = &real;
	return true;
}

bool Presenter::Impl::TryFrameGen(Frame& real) {
    auto keep_ext = [&]() -> vk::Extent2D {
        return layers[0].frame ? vk::Extent2D {layers[0].frame->image.extent.width, layers[0].frame->image.extent.height} : vk::Extent2D {};
    };
    if (FrameGen::Mako() || FrameGen::Lsfg()) { // (MAKO FG and LSFG: the same 2x path, makoFrameGen.h)
        if (fg != nullptr) {
            fg.reset(); // (FSR 3's FidelityFX contexts and images go: one generator at a time)
            frames.TrimIdle(keep_ext());
            TrimHostHeap();
        }
        if (!FrameGen::Active()) {
            if (mako != nullptr) {
                mako.reset(); // (its program ends and the shared images go)
                frames.TrimIdle(keep_ext());
                TrimHostHeap();
            }
            return false;
        }
        return TryMakoFrameGen(real);
    }
    if (mako != nullptr) {
        mako.reset();
        frames.TrimIdle(keep_ext());
        TrimHostHeap();
    }

	if (fg_reclaim.valid()) {
        if (fg_reclaim.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
        fg_reclaim.get();
        frames.TrimIdle(keep_ext());
        TrimHostHeap();
    }
    if (!FrameGen::Active()) {
        if (NativeUpscaler::LiveFrameGenSession()) {
            if (fg != nullptr) {
                fg->Reset();
                if (fg->Quiescent()) {
                    // Every FG command has completed. Never wait for unrelated Vulkan/native work.
                    // Keep the presenter running while the driver destroys the private FG allocations.
                    fg->ReleaseQuiescent();
                    fg_reclaim = std::async(std::launch::async, [old = std::move(fg)]() mutable {
                        std::fprintf(stderr,"[live FG] Vulkan reclaim begin\n");
                        old.reset();
                        TrimHostHeap();
                        std::fprintf(stderr,"[live FG] Vulkan reclaim complete\n");
                    });
                }
            }
        } else if (fg != nullptr) {
            fg.reset();
            frames.TrimIdle(keep_ext());
            TrimHostHeap();
        }
        return false;
    }
	if (fg == nullptr) {
		if (!NativeUpscaler::FgPresenterCanStart()) return false;
		fg = std::make_unique<FrameGen::Generator>(window.graphic_ctx);
	}
	static uint64_t fg_inputs = 0;
	if (!Common::QuietPlay() && (++fg_inputs <= 3 || fg_inputs % 600 == 0)) {
		std::fprintf(stderr, "[frame generation] input %llu: format=%u hdr=%u blank=%u usage=0x%x guides=%llu\n",
		             static_cast<unsigned long long>(fg_inputs), static_cast<unsigned>(real.image.format), real.IsHdr() ? 1u : 0u,
		             real.blank ? 1u : 0u, static_cast<unsigned>(static_cast<VkImageUsageFlags>(real.image.usage)),
		             static_cast<unsigned long long>(real.fg_boundary));
	}
	if (real.blank || !(real.image.usage & vk::ImageUsageFlagBits::eSampled)) {
		fg->Reset();
		return false;
	}
	fg->SetHdr(real.IsHdr());
	const vk::Extent2D extent {real.image.extent.width, real.image.extent.height};
	auto&              command = present_scheduler.BeginCommand();
	const FrameGen::Target source {real.image.image, real.image.format, extent, real.image.usage, real.fg_boundary, real.IsLinear()};
	if (fg->NeedsRealTransferSrc(source)) {
		real.Transit(command.Handle(), vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead);
	}
	Frame*                 generated = nullptr;
	bool                   shown     = false;
	bool                   dumping   = false;
	if (auto* trace = Kyty::CriticalPath::Get()) {
		trace->Put(Kyty::CriticalPath::Event::FgInput, real.fg_boundary, Kyty::CriticalPath::Now(),
		           VideoOut::Vrr::Active(), VideoOut::Vrr::DisplayHz(), static_cast<uint32_t>(swapchain.PresentMode()),
		           extent.width, extent.height);
	}
	if (fg->Begin(command.Handle(), source)) {
		const vk::Extent2D out_extent = fg->OutputExtent(extent);
		generated        = frames.Acquire(out_extent, real.image.format);
		generated->source_flags = real.source_flags;
		generated->blank        = false;
		generated->fg_generated = true;
		generated->fg_boundary  = 0;
		generated->fg_parent    = real.fg_boundary;
		if (!generated->Configure(window.graphic_ctx, out_extent, real.image.format, true) ||
		    !(generated->image.usage & vk::ImageUsageFlagBits::eStorage)) {
			// Begin already recorded the guide copies. Retire that submission normally and present only the real frame.
			const auto tick = present_scheduler.Submit();
			fg->Submitted(tick);
			real.present_tick = std::max(real.present_tick, tick);
			frames.Release(generated);
			fg->Reset();
			NativeUpscaler::FgPresenterFailed();
			return false;
		}
		real.Transit(command.Handle(), vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
		generated->Transit(command.Handle(), vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderWrite);
		static const bool reconstruct = [] {
			const auto* v = std::getenv("KYTY_FRAMEGEN_RECONSTRUCT");
			return v && std::string_view(v) == "1" && !std::getenv("KYTY_FRAMEGEN_DUMP");
		}();
		const bool detail = reconstruct && swapchain.Extent() == extent && NativeUpscaler::FgRequiresHudless() &&
		                    extent == vk::Extent2D {3840, 2160} && out_extent == vk::Extent2D {2560, 1440} &&
		                    real.image.format == vk::Format::eR8G8B8A8Unorm && !real.IsHdr() && !real.IsLinear();
		generated->fg_detail = detail ? &real : nullptr;
		const FrameGen::Target output {generated->image.image, generated->image.format, out_extent, generated->image.usage, 0, false, detail};
		shown = fg->Record(command.Handle(), source, output);
		dumping = shown && fg->DumpRecord(command.Handle(), source, output); // (diagnostic, KYTY_FRAMEGEN_DUMP)
		generated->image.state = {vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderWrite,
		                          vk::ImageLayout::eGeneral};
	}
	// Fast path: fuse FrameGen + Swapchain Present into a single vkQueueSubmit so `generated` stays hot in L2
	// for the swapchain blit and we avoid a second kernel CS submission + GPU queue bubble per generated frame.
	// A/B: submit interpolation before acquiring the swapchain image, as in MastaG's fixed 2x path.
	static const bool fuse_fg_present = [] {
		const char* v = std::getenv("KYTY_FG_FUSE_PRESENT");
		const bool fused = v == nullptr || v[0] != '0';
		std::fprintf(stderr, "[FG pacing] interpolation/present submissions: %s\n", fused ? "fused" : "separate");
		return fused;
	}();
	if (fuse_fg_present && shown && !dumping && swapchain.Exists() && !swapchain.NeedsResize() && swapchain.ImageCount() > 0 &&
	    !swapchain.SetHdr(generated->IsHdr())) {
		const auto acquire_status = swapchain.AcquireNextImage(present_scheduler);
		if (acquire_status == Swapchain::Status::Success) {
			const auto overlay_visual = GetSystemOverlayVisualState();
			direct_streak.store(0, std::memory_order_relaxed);
			auto& main = layers[0];
			if (main.frame != nullptr) {
				frames.Release(main.frame);
			}
			main = {generated, 0, false};
			const bool draw_system_overlay =
			    (overlay_visual.active || PerformanceOverlayEnabled()) && swapchain.PrepareSystemOverlay();
			swapchain.RecordPresentCommands(command, layers[0].frame, layers[1], draw_system_overlay);
			NativeGpu::ShadowYieldGfxRing();
			const uint64_t tick = swapchain.Submit(present_scheduler);
			fg->Submitted(tick);
			real.present_tick = std::max(real.present_tick, tick);
			for (const auto& layer: layers) {
				if (layer.frame != nullptr) {
					layer.frame->present_tick = tick;
				}
			}
			const auto present_status = swapchain.Present(layers[0].frame);
			if (present_status == Swapchain::Status::Success) {
				presented_overlay_revision.store(overlay_visual.revision, std::memory_order_release);
				window.loop.presented_frames.fetch_add(1, std::memory_order_relaxed);
				PerformanceOverlayRecordDisplayPresent(true);
			} else {
				RecoverSwapchain(present_status);
				Present();
			}
			CountFgPresent(true);
			fg_real = &real;
			return true;
		}
		const uint64_t tick = present_scheduler.Submit();
		fg->Submitted(tick);
		real.present_tick      = std::max(real.present_tick, tick);
		generated->present_tick = tick;
		RecoverSwapchain(acquire_status);
		auto& main = layers[0];
		if (main.frame != nullptr) {
			frames.Release(main.frame);
		}
		main = {generated, 0, false};
		Present();
		CountFgPresent(true);
		fg_real = &real;
		return true;
	}
	// (Submitted even when nothing was generated: the recorded transitions are the frames' tracked state.)
	const uint64_t tick = present_scheduler.Submit();
	fg->Submitted(tick);
	if (dumping) {
		present_scheduler.Wait(tick);
		fg->DumpWrite();
	}
	real.present_tick = std::max(real.present_tick, tick);
	if (generated != nullptr) {
		generated->present_tick = tick;
	}
	if (!shown) {
		if (generated != nullptr) {
			frames.Release(generated);
		}
		fg_repeat = NativeUpscaler::FrameGenActive(); // Do not insert a repeat after FG has stopped or paused.
		return false;
	}
	auto& main = layers[0];
	if (main.frame != nullptr) {
		frames.Release(main.frame);
	}
	main = {generated, 0, false};
	Present();
	CountFgPresent(true);
	fg_real = &real;
	return true;
}

DirectPresenter* Presenter::Direct() const noexcept {
	return m_impl->direct.get();
}

void Presenter::OnDirectShown() noexcept {
	m_impl->direct_streak.fetch_add(1, std::memory_order_relaxed);
}

static bool KeepSwapchainForDirect() {
	static const bool keep = [] {
		const char* v = std::getenv("KYTY_DIRECT_PRESENT_KEEP_SWAPCHAIN");
		return v != nullptr && v[0] == '1';
	}();
	return keep;
}

void Presenter::MaintainDirect() {
	// About half a second of direct flips: a toast or the cursor flickering on and off does not make
	// the swapchain go and come back every few frames.
	constexpr uint32_t kStreak = 30;
	auto&              impl    = *m_impl;
	if (impl.direct == nullptr || impl.direct_streak.load(std::memory_order_relaxed) < kStreak ||
	    KeepSwapchainForDirect() || GetSystemOverlayVisualState().active || GetSystemOverlayVisualState().external ||
	    PerformanceOverlayEnabled()) {
		return;
	}
	Common::LockGuard lock(impl.present_mutex);
	// A Vulkan present may have run in between; it resets the streak under this lock.
	const uint32_t streak = impl.direct_streak.load(std::memory_order_relaxed);
	if (!impl.swapchain.Exists() || streak < kStreak) {
		return;
	}
	impl.swapchain.Release(impl.present_scheduler);
	std::fprintf(stderr, "direct present: Vulkan swapchain released after %u direct flips\n", streak);
}

void Presenter::SetMainLayer(Frame& frame) {
	Common::LockGuard lock(m_impl->present_mutex);
	if (m_impl->fg_real != &frame) {
		m_impl->DropPendingReal();
	} else {
		m_impl->fg_real = nullptr;
	}
	m_impl->FlushDynamic();
	auto& main = m_impl->layers[0];
	if (main.frame != nullptr && main.frame != &frame) {
		m_impl->frames.Release(main.frame);
	}
	main = {&frame, 0, false};
}

bool Presenter::HdrSwapchainEverUsed() const noexcept {
	return m_impl->hdr_ever.load();
}

WindowContext::WindowContext() = default;

} // namespace Libs::Graphics

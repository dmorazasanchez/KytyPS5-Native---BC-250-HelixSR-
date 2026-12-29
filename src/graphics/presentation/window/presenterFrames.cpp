#include "graphics/presentation/window/presenterFrames.h"

#include "common/assert.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/vulkanCommon.h"
#include "graphics/presentation/window/frameDisplay.h"
#include "graphics/presentation/window/frameGenSetting.h"
#include "graphics/presentation/window/lentFrames.h"
#include "graphics/presentation/window/windowInternal.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <utility>

namespace Libs::Graphics {

// KYTY_FRAMEPOOL_GROW=1 (from superkeka's dev, e642d23b, txjc #58): Acquire takes the free frame whose presentation
// is the oldest, and while that presentation is still on the GPU it allocates another frame (up to kGrowCap in the
// pool) instead of waiting for it. Off by default on the bc250 line until measured on its titles; off, Acquire takes
// the first compatible free frame and waits for its presentation, and the pool grows only when no frame is free.
static bool FramePoolGrowEnabled() {
	static const bool enabled = [] {
		const char* v = std::getenv("KYTY_FRAMEPOOL_GROW");
		return v != nullptr && v[0] == '1' && v[1] == '\0';
	}();
	return enabled;
}

FramePool::FramePool(WindowContext& window, CommandScheduler& scheduler)
    : m_window(window), m_scheduler(scheduler) {}

FramePool::~FramePool() {
	m_scheduler.Wait(m_scheduler.CurrentTick() - 1);
	for (auto& frame: m_frames) {
		frame->FreeImage(m_window.graphic_ctx);
	}
}

Presenter::Frame& FramePool::Add() {
	m_frames.push_back(std::make_unique<Presenter::Frame>());
	m_frames.back()->screen = m_display;
	m_free.push_back(m_frames.back().get());
	return *m_free.back();
}

void FramePool::Initialize(uint32_t count, vk::Format format) {
	Common::LockGuard lock(m_mutex);
	m_format = format;
	m_frames.reserve(count);
	m_free.reserve(count);
	for (uint32_t i = 0; i < count; i++) {
		(void)Add();
	}
}

void FramePool::SetFormat(vk::Format format) {
	Common::LockGuard lock(m_mutex);
	m_format = format;
}

vk::Format FramePool::GetFormat() {
	Common::LockGuard lock(m_mutex);
	return m_format;
}

Presenter::Frame* FramePool::Acquire(vk::Extent2D extent, vk::Format format) {
	m_mutex.Lock();
	std::vector<Presenter::Frame*>::iterator chosen;
	if (FramePoolGrowEnabled()) {
		// Prefer the oldest compatible free frame (smallest present_tick) so GuestGpu reuses a
		// frame whose presentation already completed rather than stalling behind PresentThread.
		auto pick_oldest = [&](bool only_compatible) {
			auto best = m_free.end();
			for (auto it = m_free.begin(); it != m_free.end(); ++it) {
				const auto* f = *it;
				if (only_compatible &&
				    (f->image.extent.width != extent.width ||
				     f->image.extent.height != extent.height || f->image.format != format)) {
					continue;
				}
				if (best == m_free.end() || f->present_tick < (*best)->present_tick) {
					best = it;
				}
			}
			return best;
		};
		chosen = pick_oldest(true);
		if (chosen == m_free.end()) {
			chosen = pick_oldest(false);
		}
		// If every free frame's presentation is still in flight on the GPU, allocate another frame
		// (up to kGrowCap) instead of blocking GuestGpu for 16-50 ms on m_scheduler.Wait.
		// Do not speculatively grow past the display's scan-out VRAM budget: reuse an existing frame instead.
		const bool can_grow = m_frames.size() < kGrowCap &&
		                      (m_display == nullptr || !m_display->Takes(extent, format) || m_display->HasRoom(extent));
		if (chosen != m_free.end() && !m_scheduler.IsFree((*chosen)->present_tick) && can_grow) {
			chosen = m_free.end();
		}
		if (chosen == m_free.end()) {
			(void)Add();
			chosen = std::prev(m_free.end());
		}
	} else {
		// A synchronized flip may need more frames than the swapchain has images.
		// Queue capacity bounds growth; waiting here can prevent its master from recording.
		if (m_free.empty()) {
			(void)Add();
		}
		chosen = std::ranges::find_if(m_free, [&](const auto* frame) {
			return frame->image.extent.width == extent.width &&
			       frame->image.extent.height == extent.height && frame->image.format == format;
		});
		if (chosen == m_free.end()) {
			chosen = std::prev(m_free.end()); // none compatible: the last free frame, reconfigured by its user
		}
	}
	// A temporary overflow image can have exactly the requested format and an
    // earlier tick. Reuse an available display image before attempting another allocation.
    if (m_display && (*chosen)->display == 0 && m_display->Takes(extent, format) && !m_display->HasRoom(extent)) {
        const auto reusable = std::ranges::find_if(m_free, [&](const auto* f) {
            return f->display && f->image.extent.width == extent.width &&
                   f->image.extent.height == extent.height && f->image.format == format;
        });
        if (reusable != m_free.end()) chosen = reusable;
    }
    auto* frame = *chosen;
	*chosen     = m_free.back();
	m_free.pop_back();
	frame->busy         = true;
	frame->last_acquire = ++m_acquisitions;
	frame->serial       = ++m_serial;
	// Idle frames of another size or format (the startup's blank frames in the swapchain's format, a mode the
	// title left) give their image back after ~2 s unused: each is a whole frame of GPU memory, which is RAM here.
	std::vector<Presenter::Frame*> stale;
	for (auto* f: m_free) {
		if (f->image.image != nullptr && m_acquisitions - f->last_acquire > 120 &&
		    (f->image.format != format || f->image.extent.width != extent.width || f->image.extent.height != extent.height) &&
		    m_scheduler.IsFree(f->present_tick)) {
			stale.push_back(f);
		}
	}
	for (auto* f: stale) {
		std::fprintf(stderr, "presenter: idle %ux%u frame (format %d) freed\n", f->image.extent.width, f->image.extent.height,
		             static_cast<int>(f->image.format));
		FreeImage(*f);
	}
	for (auto* f: m_free) { // (idle for some frames: one that was thrown away unshown can still be the target of a copy of the game's queue)
		if (f->image.image == nullptr || m_acquisitions - f->last_acquire <= 16 || !m_scheduler.IsFree(f->present_tick)) continue;
		if (!m_spare.OneGoes(Images())) break;
		FreeImage(*f);
	}
	m_mutex.Unlock();

	m_scheduler.Wait(frame->present_tick);
	return frame;
}

size_t FramePool::Images() const {
	return static_cast<size_t>(std::ranges::count_if(m_frames, [](const auto& f) { return f->image.image != nullptr; }));
}

void FramePool::FreeImage(Presenter::Frame& frame) {
	frame.FreeImage(m_window.graphic_ctx);
	frame.image.extent = vk::Extent3D {}; // (Acquire takes one that has an image before this one)
}

void FramePool::SetDisplay(FrameDisplay* display) {
	Common::LockGuard lock(m_mutex);
	for (auto& f: m_frames) {
		if (display == nullptr && f->display != 0) {
			m_display->Forget(*f);
		}
		f->screen = display;
		if (display == nullptr && std::exchange(f->shown, 0) != 0 && !f->busy) {
			m_free.push_back(f.get());
		}
	}
	m_display = display;
}

void FramePool::Given(Presenter::Frame& frame) {
	Common::LockGuard lock(m_mutex);
	frame.shown++;
}

void FramePool::Returned(Presenter::Frame& frame) {
	m_mutex.Lock();
	frame.shown--;
	UnlockAndFree(frame);
}

void FramePool::UnlockAndFree(Presenter::Frame& frame) {
	const bool unused = !frame.busy && frame.shown == 0;
	if (unused && frame.lender == nullptr) {
		m_free.push_back(&frame);
	}
	m_mutex.Unlock();
	if (unused && frame.lender != nullptr) {
		frame.lender->Over(frame);
	}
}

void FramePool::FreeScanOut() {
	Common::LockGuard lock(m_mutex);
	for (auto* f: m_free) {
		if (f->display != 0 && m_scheduler.IsFree(f->present_tick)) {
			FreeImage(*f);
		}
	}
}

void FramePool::FrameGenBegan() {
	Common::LockGuard lock(m_mutex);
	m_spare.Began(Images());
}
void FramePool::FrameGenEnded() {
	Common::LockGuard lock(m_mutex);
	m_spare.Ended();
}

void FramePool::Release(Presenter::Frame* frame) {
	m_mutex.Lock();
	if (!frame->busy) {
		EXIT("prepared frame was released twice\n");
	}
	frame->busy = false;
	UnlockAndFree(*frame);
}

void Presenter::Frame::FreeImage(GraphicContext& graphics) {
	if (image.image == nullptr) {
		return;
	}
	graphics.device.destroyImageView(view, nullptr);
	view = nullptr;
	if (scan_out.image == nullptr) {
		graphics.DeleteImage(image);
		return;
	}
	if (display != 0) {
		screen->Forget(*this);
	}
	FreeScanOutImage(graphics, &scan_out);
	image.image = nullptr;
}

void Presenter::Frame::Configure(GraphicContext& graphics, vk::Extent2D extent, vk::Format format) {
	if (extent.width == 0 || extent.height == 0 || format == vk::Format::eUndefined) {
		EXIT("unsupported prepared frame, extent=%ux%u format=%d\n", extent.width, extent.height,
		     static_cast<int>(format));
	}
	auto&      dst     = image;
	const auto features = graphics.GetFormatProperties(format).optimalTilingFeatures;
	// While frame generation is on every frame can be its output (a storage image); real frames keep the
	// usage too, so the pool does not reallocate between the two.
	const bool storage    = FrameGen::Enabled() && static_cast<bool>(features & vk::FormatFeatureFlagBits::eStorageImage);
	const bool as_it_is   = storage && screen != nullptr && screen->Takes(extent, format) &&
	                          (display != 0 || dst.image == nullptr || screen->HasRoom(extent));
	const bool compatible = dst.image != nullptr && dst.extent.width == extent.width &&
	                        dst.extent.height == extent.height && dst.format == format &&
	                        (!storage || static_cast<bool>(dst.usage & vk::ImageUsageFlagBits::eStorage)) && (display != 0) == as_it_is;
	if (compatible) {
		return;
	}

	const auto required =
	    vk::FormatFeatureFlagBits::eBlitSrc | vk::FormatFeatureFlagBits::eSampledImageFilterLinear |
	    vk::FormatFeatureFlagBits::eSampledImage | vk::FormatFeatureFlagBits::eTransferSrc |
	    vk::FormatFeatureFlagBits::eTransferDst;
	if ((features & required) != required) {
		EXIT("prepared presentation format lacks optimal blit support: format=%d features=0x%x\n",
		     static_cast<int>(format), static_cast<vk::FormatFeatureFlags::MaskType>(features));
	}

	FreeImage(graphics);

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
	if (as_it_is && screen->Make(*this, extent, format, create.usage)) {
		return;
	}
	if (!graphics.CreateImage(create, dst)) {
		EXIT("failed to allocate prepared presentation image, extent=%ux%u format=%d\n",
		     extent.width, extent.height, static_cast<int>(format));
	}
}

void Presenter::Frame::EnsureView(GraphicContext& graphics) {
	if (view != nullptr) {
		return;
	}
	vk::ImageViewCreateInfo create {};
	create.image            = image.image;
	create.viewType         = vk::ImageViewType::e2D;
	create.format           = image.format;
	create.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	RequireVulkanSuccess(graphics.device.createImageView(&create, nullptr, &view), "create frame image view");
}

void Presenter::Frame::Transit(vk::CommandBuffer command, vk::ImageLayout layout,
                               vk::AccessFlags2 access) {
	const auto     stage  = access == vk::AccessFlagBits2::eTransferRead ||
	                                access == vk::AccessFlagBits2::eTransferWrite
	                            ? vk::PipelineStageFlagBits2::eTransfer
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

void Presenter::Frame::UploadFrom(CommandBuffer& command_buffer, const DisplayUpload& upload) {
	auto                     command = command_buffer.Handle();
	vk::BufferMemoryBarrier2 source {};
	source.srcStageMask        = vk::PipelineStageFlagBits2::eAllCommands;
	source.srcAccessMask       = vk::AccessFlagBits2::eMemoryWrite;
	source.dstStageMask        = vk::PipelineStageFlagBits2::eTransfer;
	source.dstAccessMask       = vk::AccessFlagBits2::eTransferRead;
	source.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	source.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	source.buffer              = upload.buffer;
	source.offset              = upload.offset;
	source.size                = upload.size;
	vk::DependencyInfo dependency {};
	dependency.bufferMemoryBarrierCount = 1;
	dependency.pBufferMemoryBarriers    = &source;
	command.pipelineBarrier2(dependency);
	Transit(command, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
	command.copyBufferToImage(upload.buffer, image.image, vk::ImageLayout::eTransferDstOptimal,
	                          static_cast<uint32_t>(upload.copies.size()), upload.copies.data());
	// The scratch buffer is reused by the next detile: its read here ends before any later write to it.
	source.srcStageMask  = vk::PipelineStageFlagBits2::eTransfer;
	source.srcAccessMask = vk::AccessFlagBits2::eTransferRead;
	source.dstStageMask  = vk::PipelineStageFlagBits2::eAllCommands;
	source.dstAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite;
	command.pipelineBarrier2(dependency);
}

void Presenter::Frame::ConvertFrom(CommandBuffer& command_buffer, Frame& source) {
	auto command = command_buffer.Handle();
	source.Transit(command, vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead);
	Transit(command, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
	vk::ImageBlit blit {};
	blit.srcSubresource = {vk::ImageAspectFlagBits::eColor, 0, 0, 1};
	blit.dstSubresource = blit.srcSubresource;
	blit.srcOffsets[1]  = vk::Offset3D {static_cast<int32_t>(source.image.extent.width), static_cast<int32_t>(source.image.extent.height), 1};
	blit.dstOffsets[1]  = vk::Offset3D {static_cast<int32_t>(image.extent.width), static_cast<int32_t>(image.extent.height), 1};
	command.blitImage(source.image.image, vk::ImageLayout::eTransferSrcOptimal, image.image, vk::ImageLayout::eTransferDstOptimal, blit,
	                  vk::Filter::eNearest);
}

void Presenter::Frame::CopyFromTiled(CommandBuffer& command_buffer, vk::Image source, vk::Extent2D extent, bool fresh) {
	auto command = command_buffer.Handle();
	// The title's GPU wrote the buffer outside this device (ordered by the kernel's implicit sync on the dma-buf, as
	// the buffer import of DIRECT_DETILE is): make those writes visible to the copy. The image stays in GENERAL; a
	// new import starts from UNDEFINED once (no compression metadata with this modifier, so nothing is discarded).
	vk::ImageMemoryBarrier2 barrier {};
	barrier.srcStageMask        = vk::PipelineStageFlagBits2::eAllCommands;
	barrier.srcAccessMask       = vk::AccessFlagBits2::eMemoryWrite;
	barrier.dstStageMask        = vk::PipelineStageFlagBits2::eTransfer;
	barrier.dstAccessMask       = vk::AccessFlagBits2::eTransferRead;
	barrier.oldLayout           = fresh ? vk::ImageLayout::eUndefined : vk::ImageLayout::eGeneral;
	barrier.newLayout           = vk::ImageLayout::eGeneral;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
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
}

void Presenter::Frame::CopyFromDcc(CommandBuffer& command_buffer, vk::Image source, vk::Extent2D extent, uint32_t queue_family) {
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
}

void Presenter::Frame::Clear(CommandBuffer& command_buffer, const vk::ClearColorValue& color) {
	auto command = command_buffer.Handle();
	Transit(command, vk::ImageLayout::eTransferDstOptimal, vk::AccessFlagBits2::eTransferWrite);
	const vk::ImageSubresourceRange range {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	command.clearColorImage(image.image, vk::ImageLayout::eTransferDstOptimal, &color, 1, &range);
}

} // namespace Libs::Graphics

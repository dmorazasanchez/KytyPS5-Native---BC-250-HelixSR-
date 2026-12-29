#include "graphics/presentation/window/hudPlane.h"

#include "common/profiler.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/presentation/window/directPresent.h"
#include "graphics/presentation/window/gamescopeDirect.h"

#include <chrono>
#include <cstdio>
#include <unistd.h>

namespace Libs::Graphics {

namespace {

constexpr vk::Format kFormat = vk::Format::eR8G8B8A8Unorm;
// A picture that no flip has taken along by then goes by itself: the title shows nothing new.
constexpr double kAlone = 0.05;

double Now() {
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct Access {
	vk::ImageLayout         layout;
	vk::PipelineStageFlags2 stage;
	vk::AccessFlags2        access;
};
constexpr auto   kDraws = vk::AccessFlagBits2::eColorAttachmentRead | vk::AccessFlagBits2::eColorAttachmentWrite;
constexpr Access kFresh {vk::ImageLayout::eUndefined, vk::PipelineStageFlagBits2::eColorAttachmentOutput, vk::AccessFlagBits2::eNone};
constexpr Access kDrawn {vk::ImageLayout::eColorAttachmentOptimal, vk::PipelineStageFlagBits2::eColorAttachmentOutput, kDraws};
constexpr Access kShown {vk::ImageLayout::eGeneral, vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eMemoryRead};

void Transit(vk::CommandBuffer command, vk::Image image, const Access& from, const Access& to) {
	vk::ImageMemoryBarrier2 barrier {};
	barrier.srcStageMask        = from.stage;
	barrier.srcAccessMask       = from.access;
	barrier.dstStageMask        = to.stage;
	barrier.dstAccessMask       = to.access;
	barrier.oldLayout           = from.layout;
	barrier.newLayout           = to.layout;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image               = image;
	barrier.subresourceRange    = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	vk::DependencyInfo dependency {};
	dependency.imageMemoryBarrierCount = 1;
	dependency.pImageMemoryBarriers    = &barrier;
	command.pipelineBarrier2(dependency);
}

} // namespace

HudPlane::HudPlane(GraphicContext& graphics, CommandScheduler& scheduler, GamescopeDirect& display)
    : m_graphics(graphics), m_scheduler(scheduler), m_display(display) {}

HudPlane::~HudPlane() {
	Free();
}

bool HudPlane::Usable() const {
	return !m_failed.load(std::memory_order_relaxed) && CanMakeScanOutImages(m_graphics) && m_display.HudUsable();
}

void HudPlane::Hide() {
	if (m_shown || m_queued) {
		m_display.HideHud();
	}
	if (m_queued) {
		m_drawing = kNone;
		m_queued  = false;
	}
	m_shown    = false;
	m_revision = ~uint64_t {0};
}

void HudPlane::Tick(vk::Extent2D window, bool wanted, bool moves, uint64_t revision, const Painter& painter) {
	KYTY_PROFILER_FUNCTION();
	if (!wanted || !Usable()) {
		Hide();
		return;
	}
	if (window != m_extent && !Make(window)) {
		return;
	}
	const double now = Now();
	if (m_drawing != kNone && !m_queued) {
		auto& c = m_canvases[m_drawing];
		if (!m_scheduler.IsFree(c.tick)) {
			return;
		}
		c.tick = 0;
		m_display.QueueHud(c.buffer);
		m_queued    = true;
		m_queued_at = now;
		m_shown     = true;
	}
	if (m_queued) {
		// (free or on the screen: a flip took it along)
		if (m_display.HudQueued()) {
			if (now - m_queued_at < kAlone) {
				return;
			}
			m_display.FlushHud();
		}
		m_drawing = kNone;
		m_queued  = false;
	}
	if (!moves && revision == m_revision) {
		return;
	}
	for (uint32_t i = 0; i < m_canvases.size(); i++) {
		if (m_display.HudBufferFree(m_canvases[i].buffer)) {
			if (!painter.prepare(m_extent)) {
				Hide();
				return;
			}
			Draw(m_canvases[i], painter);
			m_drawing  = i;
			m_revision = revision;
			return;
		}
	}
}

void HudPlane::Draw(Canvas& c, const Painter& painter) {
	auto command = m_scheduler.BeginCommand().Handle();
	Transit(command, c.picture.image, kFresh, kDrawn);
	vk::RenderingAttachmentInfo color {};
	color.imageView   = c.view;
	color.imageLayout = vk::ImageLayout::eColorAttachmentOptimal;
	color.loadOp      = vk::AttachmentLoadOp::eClear; // (transparent black)
	color.storeOp     = vk::AttachmentStoreOp::eStore;
	vk::RenderingInfo rendering {};
	rendering.renderArea.extent    = m_extent;
	rendering.layerCount           = 1;
	rendering.colorAttachmentCount = 1;
	rendering.pColorAttachments    = &color;
	command.beginRendering(rendering);
	command.endRendering();
	Transit(command, c.picture.image, kDrawn, kDrawn);
	painter.record(command, c.view, m_extent);
	Transit(command, c.picture.image, kDrawn, kShown);
	c.tick = m_scheduler.Submit();
	painter.submitted(c.tick);
}

bool HudPlane::Make(vk::Extent2D extent) {
	Hide();
	Free();
	if (extent.width == 0 || extent.height == 0) {
		return false;
	}
	for (auto& c: m_canvases) {
		if (!MakeCanvas(c, extent)) {
			std::fprintf(stderr, "direct present: no HUD plane (its %ux%u pictures cannot be made), overlays go through Vulkan\n",
			             extent.width, extent.height);
			m_failed.store(true, std::memory_order_relaxed);
			Free();
			return false;
		}
	}
	m_extent = extent;
	return true;
}

bool HudPlane::MakeCanvas(Canvas& c, vk::Extent2D extent) {
	if (!MakeScanOutImage(m_graphics, extent, kFormat, vk::ImageUsageFlagBits::eColorAttachment, &c.picture)) {
		return false;
	}
	vk::ImageViewCreateInfo view {};
	view.image            = c.picture.image;
	view.viewType         = vk::ImageViewType::e2D;
	view.format           = kFormat;
	view.subresourceRange = {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
	if (m_graphics.device.createImageView(&view, nullptr, &c.view) != vk::Result::eSuccess) {
		return false;
	}
	const DirectSurface surface = SurfaceOf(m_graphics, c.picture, extent);
	if (surface.dmabuf_fd < 0) {
		return false;
	}
	c.buffer = m_display.AddHudBuffer(surface);
	::close(surface.dmabuf_fd);
	return c.buffer != 0;
}

void HudPlane::Free() {
	for (auto& c: m_canvases) {
		if (c.tick != 0) {
			m_scheduler.Wait(c.tick);
		}
		if (c.buffer != 0) {
			m_display.RemoveHudBuffer(c.buffer); // (gamescope has the memory for as long as it shows it)
		}
		m_graphics.device.destroyImageView(c.view, nullptr);
		FreeScanOutImage(m_graphics, &c.picture);
		c = {};
	}
	m_extent  = vk::Extent2D {};
	m_drawing = kNone;
	m_queued  = false;
}

} // namespace Libs::Graphics

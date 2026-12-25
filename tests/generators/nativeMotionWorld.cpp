#include "generators/nativeMotionWorld.h"

#include "picture/check.h"

#include <fcntl.h>

namespace GeneratorTests {
namespace {

using L = vk::ImageLayout;

NativeMotionWorld* g_world    = nullptr; // (the front is plain functions)
uint64_t           g_boundary = 0;
int                g_held     = 0;

bool Take(uint64_t after, Picture::FrameGen::GuideFrame* out, uint64_t /*wanted*/) {
	const auto& w = *g_world;
	if (!w.has_guides || g_boundary <= after) return false;
	Picture::FrameGen::GuideFrame f;
	f.seq         = g_boundary;
	f.set         = static_cast<int>(g_boundary % 6);
	f.depth       = {4096, w.guides.width, w.guides.height, w.guides.width};
	f.motion      = {w.motion_at, w.guides.width, w.guides.height, w.guides.width};
	f.capacity_w  = 1280;
	f.capacity_h  = 720;
	f.mv_scale[0] = f.mv_scale[1] = w.mv_scale;
	f.jitter[0] = f.jitter[1] = w.jitter;
	f.fov_y      = 1.0f;
	f.frame_ms   = 33.3f;
	f.reset      = w.cut;
	f.hudless    = {1u << 20u, w.hudless.width, w.hudless.height, w.hudless.width};
	f.hudless_ok = w.hud_free;
	*out         = f;
	g_held++;
	return true;
}
int BufferFd(uint64_t* size, uint64_t* number) {
	*size   = 64u << 20u;
	*number = 1;
	return ::open("/dev/null", O_RDONLY | O_CLOEXEC);
}

} // namespace

NativeMotionWorld::NativeMotionWorld(long fail_at) {
	CHECK(g_world == nullptr);
	g_world    = this;
	g_boundary = 100;
	g_held     = 0;
	FakeVulkan::Restart(fail_at);
	FakeVulkan::Prepare(m_graphics);
	m_graphics.max_push_descriptors                                              = 32;
	m_graphics.physical_device_properties.limits.maxStorageBufferRange           = 0xffffffffu;
	m_graphics.physical_device_properties.limits.minStorageBufferOffsetAlignment = 16;
	NativeMotion::Setup setup;
	setup.front   = {.guides   = {.take        = Take,
	                              .release     = [](int) { g_held--; },
	                              .buffer_fd   = BufferFd,
	                              .depth_flags = [] { return 1u; },
	                              .has_hudless = [] { return g_world->hud_free; }},
	                 .running  = [] { g_world->off = false, g_world->why.clear(), g_world->told_running++; },
	                 .off      = [](const char* why) { g_world->off = true, g_world->why = why; },
	                 .unusable = [](const char* why) { g_world->why = why, g_world->told_unusable++; }};
	setup.errands = &m_errands;
	setup.passed  = [](uint64_t) { return true; };
	m_generator   = std::make_unique<NativeMotion::Generator>(m_graphics, setup);
}
NativeMotionWorld::~NativeMotionWorld() {
	m_generator.reset();
	CHECK(g_held == 0);
	g_world = nullptr;
}

int NativeMotionWorld::Held() const {
	return g_held;
}
void NativeMotionWorld::Skip() {
	++g_boundary;
}

bool NativeMotionWorld::Next() {
	constexpr auto kUsage = vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage;
	const vk::CommandBuffer    command(reinterpret_cast<VkCommandBuffer>(0x79));
	const NativeMotion::Target real {FakeVulkan::PresenterImage(size, format, L::eTransferSrcOptimal), format, size, kUsage, ++g_boundary};
	const NativeMotion::Target made {FakeVulkan::PresenterImage(size, format, L::eGeneral), format, size, kUsage};
	bool                       shown = false;
	if (m_generator->Begin(command, real, pq)) {
		FakeVulkan::MoveTo(real.image, L::eShaderReadOnlyOptimal);
		shown = m_generator->Record(command, real, made);
	}
	m_generator->Submitted(++m_tick);
	m_generator->Retire([this](uint64_t tick) { return tick < m_tick; }); // (the GPU is one submission behind)
	return shown;
}

} // namespace GeneratorTests

#include "graphics/picture/framegen/native/generator.h"

#include "graphics/picture/framegen/fsr3/generatorRules.h"
#include "graphics/picture/framegen/fsr3/heldGuides.h"
#include "graphics/picture/framegen/fsr3/importedGuides.h"
#include "graphics/picture/framegen/fsr3/report.h"
#include "graphics/picture/framegen/madeAside.h"
#include "graphics/picture/framegen/native/works.h"
#include "graphics/picture/framegen/unusableFrames.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <utility>

namespace Picture::FrameGen::NativeMotion {
namespace {

using L = vk::ImageLayout;
using Fsr3::Guides;
using Fsr3::Health;
using Fsr3::Report;

constexpr const char* kSdrOnly = "native-motion frame generation takes SDR pictures only";

// (What the native path saves without the HUD, and what the shader has been tried with.)
bool FormatTaken(vk::Format f) {
	return f == vk::Format::eA2B10G10R10UnormPack32 || f == vk::Format::eR8G8B8A8Unorm;
}
uint64_t PlaneBytes(const GuidePlane& p) {
	return static_cast<uint64_t>(p.pitch) * p.height * 4;
}
// Beyond FSR 3's rule: motion the shader can read through one buffer binding, and a jitter that is one.
bool Usable(const Guides& f, const vk::PhysicalDeviceLimits& limits) {
	return Fsr3::GuidesUsable(f) && f.motion.pitch >= f.motion.width && std::abs(f.jitter[0]) <= 2.0f && std::abs(f.jitter[1]) <= 2.0f &&
	       PlaneBytes(f.motion) <= limits.maxStorageBufferRange && f.motion.offset % std::max<vk::DeviceSize>(limits.minStorageBufferOffsetAlignment, 1) == 0;
}

} // namespace

struct Generator::Impl {
	Impl(GraphicContext& graphics, const Setup& how)
	    : g(graphics), setup(how), shared_health(std::make_shared<Health>(how.front.off)), health(*shared_health),
	      works(*how.errands, how.passed,
	            [&graphics, shared = shared_health](const Works::Wanted& wanted) {
		            auto made = std::make_unique<Works>(graphics, shared);
		            return made->Make(wanted) ? std::move(made) : nullptr;
	            }),
	      imported(graphics, setup.front.guides, health, vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eStorageBuffer),
	      held(how.front.guides.release) {}
	~Impl() { FreeAll(); }

	bool HasWorks(const Target& real, const Guides& f);
	void Copy(vk::CommandBuffer command, const Target& real);
	void FreeViews(std::array<vk::ImageView, 2>& views);
	void FreeAll(); // waits for the GPU

	GraphicContext&               g;
	const Setup                   setup;
	const std::shared_ptr<Health> shared_health;
	Health&                       health;
	MadeAside<Works>              works;
	Fsr3::ImportedGuides          imported;
	Fsr3::HeldGuides              held;
	UnusableGuides                unusable_guides;

	Guides   guides {};         // of the last frame
	float    old_jitter[2] {};  // of the one before
	uint64_t last_boundary = 0; // of the last guides taken
	uint64_t last_tick     = 0; // of the last submission
	unsigned turn          = 0; // the newer one of the pair
	bool     without_hud   = false; // the last scene is the title's picture without HUD
	bool     reset         = true;  // the next frame does not follow the last one
	bool     told = false, freed = false;

	std::array<vk::ImageView, 2>                                  views {}; // of the frames in the command buffer that is recorded
	std::deque<std::pair<uint64_t, std::array<vk::ImageView, 2>>> submitted; // (tick, views), oldest first
};

void Generator::Impl::FreeViews(std::array<vk::ImageView, 2>& v) {
	for (auto& view: v) {
		if (view) g.device.destroyImageView(view);
		view = nullptr;
	}
}
void Generator::Impl::FreeAll() {
	if (works.Now() != nullptr || imported.Buffer() || !submitted.empty() || views[0]) Fsr3::WaitIdle(g);
	works.Free();
	imported.Free();
	held.ReleaseAll();
	FreeViews(views);
	for (auto& s: submitted) FreeViews(s.second);
	submitted.clear();
}

bool Generator::Impl::HasWorks(const Target& real, const Guides& f) {
	const vk::Extent2D largest {std::max(f.capacity_w, f.depth.width), std::max(f.capacity_h, f.depth.height)};
	switch (works.For({real.extent, largest, real.format}, last_tick)) {
		case MadeAside<Works>::Is::There: return true;
		case MadeAside<Works>::Is::New: break;
		case MadeAside<Works>::Is::Coming:
		case MadeAside<Works>::Is::Failed: return false;
	}
	setup.front.running(); // (after an earlier failure)
	reset = true;
	if (!std::exchange(told, true)) Report("native motion, 2x: %ux%u, motion read from the guide buffer\n", real.extent.width, real.extent.height);
	return true;
}

// The scene and its depth, into this turn's images.
void Generator::Impl::Copy(vk::CommandBuffer command, const Target& real) {
	const Works& w     = *works.Now();
	const auto&  scene = w.scene[turn];
	const auto&  depth = w.depth[turn];
	// (The native GPU wrote it through its own mappings, and had finished before this flip.)
	constexpr Fsr3::Use kReads {vk::PipelineStageFlagBits2::eTransfer | vk::PipelineStageFlagBits2::eComputeShader,
	                            vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eShaderRead};
	Barrier(command, imported.Buffer(), Fsr3::kAnyWrite, kReads);
	for (const auto* i: {&scene, &depth}) Barrier(command, i->Get(), L::eUndefined, L::eTransferDstOptimal, Fsr3::kShaderRead, Fsr3::kCopyWrite);
	if (without_hud) {
		CopyPlane(command, imported.Buffer(), guides.hudless, scene);
	} else {
		Fsr3::Blit(command, real.image, real.extent, scene.Get(), scene.Extent());
	}
	CopyPlane(command, imported.Buffer(), guides.depth, depth);
	for (const auto* i: {&scene, &depth}) Barrier(command, i->Get(), L::eTransferDstOptimal, L::eShaderReadOnlyOptimal, Fsr3::kCopyWrite, Fsr3::kShaderRead);
}

Generator::Generator(GraphicContext& graphics, const Setup& setup): m_impl(std::make_unique<Impl>(graphics, setup)) {}
Generator::~Generator() = default;

bool Generator::Begin(vk::CommandBuffer command, const Target& real, bool pq) {
	auto& i = *m_impl;
	if (i.health.Failed()) return false;
	if (pq || !FormatTaken(real.format) || !Fsr3::LargeEnough(Fsr3::SizeOf(real.extent))) {
		i.setup.front.unusable(pq ? kSdrOnly : kFormatNotTaken);
		i.reset = true;
		return false;
	}
	Guides f {};
	if (!i.setup.front.guides.take(i.last_boundary, &f, real.guides)) {
		i.reset = true; // a flip without this frame's guides: the history no longer follows the frames
		return false;
	}
	const bool follows = f.seq == i.last_boundary + 1 && !f.reset;
	i.last_boundary    = f.seq;
	const auto refuse  = [&] {
		i.setup.front.guides.release(f.set);
		i.reset = true;
		return false;
	};
	if (!Usable(f, i.g.physical_device_properties.limits)) {
		i.unusable_guides.Another(i.setup.front.unusable);
		return refuse();
	}
	i.unusable_guides.Over();
	if (!i.imported.Ready() || !i.HasWorks(real, f)) return refuse();

	const Guides& last       = i.guides;
	const bool    without_hud = f.hudless_ok && Fsr3::SizeOf(f.hudless) == Fsr3::SizeOf(real.extent) && f.hudless.pitch >= f.hudless.width;
	// (Both depths are looked up at one size, and a scene with the HUD next to one without would show it twice.)
	if (!follows || Fsr3::SizeOf(f.depth) != Fsr3::SizeOf(last.depth) || f.mv_scale[0] != last.mv_scale[0] || f.mv_scale[1] != last.mv_scale[1] ||
	    without_hud != i.without_hud) {
		i.reset = true;
	}
	std::copy(std::begin(last.jitter), std::end(last.jitter), std::begin(i.old_jitter));
	i.guides      = f;
	i.without_hud = without_hud;
	i.turn ^= 1u;
	i.held.Recorded(f.set);
	i.Copy(command, real);
	return true;
}

bool Generator::Record(vk::CommandBuffer command, const Target& real, const Target& output) {
	auto& i = *m_impl;
	if (i.health.Failed() || i.works.Now() == nullptr || std::exchange(i.reset, false)) return false;
	if (output.extent != real.extent || output.format != real.format) return false;
	const auto view = [&](const Target& t) {
		vk::ImageViewCreateInfo info {};
		info.image            = t.image;
		info.viewType         = vk::ImageViewType::e2D;
		info.format           = t.format;
		info.subresourceRange = vk::ImageSubresourceRange {vk::ImageAspectFlagBits::eColor, 0, 1, 0, 1};
		const auto made       = i.g.device.createImageView(info);
		return made.result == vk::Result::eSuccess ? made.value : vk::ImageView {};
	};
	i.FreeViews(i.views); // (of a frame that was never submitted)
	i.views = {view(real), view(output)};
	if (!i.views[0] || !i.views[1]) {
		i.FreeViews(i.views);
		i.health.Fail("native motion: no view of a frame");
		return false;
	}
	const Guides& f       = i.guides;
	const bool    ten_bit = real.format == vk::Format::eA2B10G10R10UnormPack32;
	const Numbers numbers {
	    .size          = {static_cast<int32_t>(real.extent.width), static_cast<int32_t>(real.extent.height)},
	    .guide         = {static_cast<int32_t>(f.depth.width), static_cast<int32_t>(f.depth.height)},
	    .scale         = {f.mv_scale[0] / static_cast<float>(f.depth.width), f.mv_scale[1] / static_cast<float>(f.depth.height)},
	    .hud_threshold = i.without_hud ? 0.5f / (ten_bit ? 1023.0f : 255.0f) : 8.0f, // where the real frame differs from the scene the HUD is; 8: never
	    .linear        = real.linear ? 1 : 0,
	    .jitter        = {f.jitter[0], f.jitter[1]},
	    .old_jitter    = {i.old_jitter[0], i.old_jitter[1]},
	    .pitch         = static_cast<int32_t>(f.motion.pitch),
	    .inverted      = static_cast<int32_t>(i.setup.front.guides.depth_flags() & 1u),
	    .light         = i.setup.light,
	};
	i.works.Now()->Record(command, i.turn, i.views[0], i.views[1], {i.imported.Buffer(), f.motion.offset, PlaneBytes(f.motion)}, numbers);
	i.health.MadeFrame();
	return true;
}

void Generator::Submitted(uint64_t tick) {
	auto& i = *m_impl;
	i.held.Submitted(tick);
	i.last_tick = tick;
	if (i.views[0]) i.submitted.emplace_back(tick, std::exchange(i.views, {}));
	// (As FSR 3's: what it held goes now, for the presenter keeps the generator until the stage has given up on it.)
	if (i.health.Failed() && !std::exchange(i.freed, true)) i.FreeAll();
}
void Generator::Retire(const std::function<bool(uint64_t)>& done) {
	auto& i = *m_impl;
	i.held.Retire(done);
	while (!i.submitted.empty() && done(i.submitted.front().first)) {
		i.FreeViews(i.submitted.front().second);
		i.submitted.pop_front();
	}
}
void Generator::Reset() {
	m_impl->reset = true;
}

} // namespace Picture::FrameGen::NativeMotion

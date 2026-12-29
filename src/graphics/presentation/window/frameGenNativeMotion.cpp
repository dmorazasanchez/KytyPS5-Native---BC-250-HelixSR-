// Native-motion frame generation (picture/framegen/native) as the presenter drives it: 2x only.
#include "graphics/presentation/window/frameGenDriver.h"

#if defined(KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER) && defined(__linux__)

#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/commandBuffer.h"
#include "graphics/native_gpu/nativeUpscaler.h"
#include "graphics/picture/framegen/native/generator.h"
#include "graphics/presentation/window/frameGenGuides.h"
#include "graphics/presentation/window/presentGpuTimes.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

namespace Libs::Graphics::FrameGen {
namespace {

namespace NativeMotion = Picture::FrameGen::NativeMotion;

// KYTY_FRAMEGEN_NATIVE_LIGHT=0..1: how much shadows that stand still on the screen are held (0: not at all; 1 when it is not set).
float Light() {
	const char* text = std::getenv("KYTY_FRAMEGEN_NATIVE_LIGHT");
	if (text == nullptr || *text == '\0') return 1.0f;
	const float light = std::strtof(text, nullptr);
	return std::isfinite(light) ? std::clamp(light, 0.0f, 1.0f) : 1.0f;
}
NativeMotion::Setup NewSetup(const DriverParts& parts) {
	return {.front   = {.guides = kGuides, .running = NativeUpscaler::FgWorks, .off = NativeUpscaler::FgBroke, .unusable = NativeUpscaler::FgUnusable},
	        .light   = Light(),
	        .errands = &parts.errands,
	        .passed  = [&scheduler = parts.scheduler](uint64_t tick) { return scheduler.IsFree(tick); }};
}
NativeMotion::Target TargetOf(const Presenter::Frame& f) {
	return {f.image.image, f.image.format, ExtentOf(f), f.image.usage, f.fg_boundary, f.IsLinear()};
}

class NativeMotionDriver final: public Driver {
public:
	explicit NativeMotionDriver(const DriverParts& parts): parts_(parts), generator_(parts.graphics, NewSetup(parts)) {}

	[[nodiscard]] bool CanDynamic() const override { return false; } // (the menu has no such choice of it: framegen/generators.h)

	void Reset() override { generator_.Reset(); }
	void Retire() override {
		generator_.Retire([this](uint64_t tick) { return parts_.scheduler.IsFree(tick); });
	}
	Between Generate(Frame& real) override;

	bool TakeGuides(Picture::FrameGen::GuideFrame* /*out*/, uint64_t /*boundary*/) override { return false; }
	bool Give(vk::CommandBuffer /*command*/, Frame& /*a*/, Frame& /*b*/, const Picture::FrameGen::GuideFrame& guides, bool /*follows*/) override {
		NativeUpscaler::FgRelease(guides.set);
		return false;
	}
	bool GenerateAt(vk::CommandBuffer /*command*/, Frame& /*b*/, Frame& /*generated*/, float /*phase*/) override { return false; }
	void Submitted(uint64_t tick) override { generator_.Submitted(tick); }

private:
	const DriverParts       parts_;
	NativeMotion::Generator generator_;
};

Driver::Between NativeMotionDriver::Generate(Frame& real) {
	if (!CanBeInput(real)) {
		generator_.Reset();
		return {};
	}
	const vk::CommandBuffer command = parts_.scheduler.BeginCommand().Handle();
	auto&                   times   = PresentGpuTimes::Get(); // (KYTY_PRESENT_GPU_TIMES, as for FSR 3: its copies, then its pass)
	const uint32_t          record  = PresentGpuTimes::On() ? times.Begin(parts_.graphics, command, 2) : PresentGpuTimes::kNone;
	real.Transit(command, vk::ImageLayout::eTransferSrcOptimal, vk::AccessFlagBits2::eTransferRead);
	const auto source    = TargetOf(real);
	Frame*     generated = nullptr;
	bool       made      = false;
	if (generator_.Begin(command, source, real.IsHdr())) {
		times.Mark(command, record, 1);
		generated = &NewGenerated(parts_.graphics, parts_.frames, real);
		real.Transit(command, vk::ImageLayout::eShaderReadOnlyOptimal, vk::AccessFlagBits2::eShaderRead);
		generated->Transit(command, vk::ImageLayout::eGeneral, vk::AccessFlagBits2::eShaderWrite);
		made = CanBeOutput(*generated) && generator_.Record(command, source, TargetOf(*generated));
		times.Mark(command, record, 2);
		generated->image.state = {vk::PipelineStageFlagBits2::eComputeShader, vk::AccessFlagBits2::eShaderWrite, vk::ImageLayout::eGeneral};
	}
	// (Submitted even when nothing was generated: the recorded transitions are the frames' tracked state.)
	const uint64_t tick = parts_.scheduler.Submit();
	generator_.Submitted(tick);
	real.present_tick = std::max(real.present_tick, tick); // read by this submission
	if (generated != nullptr) generated->present_tick = tick;
	if (made) return {.picture = generated, .given = true};
	if (generated != nullptr) parts_.frames.Release(generated);
	return {.given = true};
}

} // namespace

std::unique_ptr<Driver> MakeNativeMotionDriver(const DriverParts& parts) {
	return std::make_unique<NativeMotionDriver>(parts);
}

} // namespace Libs::Graphics::FrameGen

#else // it needs the native GPU path's guides, and is not in this build (CMakeLists.txt)

namespace Libs::Graphics::FrameGen {
std::unique_ptr<Driver> MakeNativeMotionDriver(const DriverParts&) {
	return nullptr;
}
} // namespace Libs::Graphics::FrameGen

#endif

#include "graphics/presentation/window/frameGen.h"

#include "graphics/native_gpu/nativeUpscaler.h"
#include "graphics/picture/control/makoSwitches.h"
#include "graphics/picture/framegen/errands.h"
#include "graphics/presentation/window/frameGenSetting.h"
#include "graphics/presentation/window/presenterFrames.h"

namespace Libs::Graphics::FrameGen {
namespace {

std::unique_ptr<Driver> MakeDriver(Maker maker, const DriverParts& parts) {
	switch (maker) {
		case Maker::None: break;
		case Maker::Fsr3: return MakeFsr3Driver(parts);
		case Maker::Mako: return MakeMakoDriver(parts);
		case Maker::NativeMotion: return MakeNativeMotionDriver(parts);
	}
	return nullptr;
}

} // namespace

#if defined(KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER) && defined(__linux__)
bool Enabled() {
	return NativeUpscaler::FrameGen() != NativeUpscaler::FrameGenMode::Off;
}
bool Runs() {
	return NativeUpscaler::FrameGenRuns();
}
#else // frame generation needs the native GPU path's guides
bool Enabled() {
	return false;
}
bool Runs() {
	return false;
}
#endif

Presenter::Frame& NewGenerated(GraphicContext& graphics, FramePool& frames, const Presenter::Frame& real) {
	const vk::Extent2D extent = ExtentOf(real);
	Presenter::Frame&  f      = *frames.Acquire(extent, real.image.format);
	f.source_flags            = real.source_flags;
	f.blank                   = false;
	f.fg_boundary             = 0;
	f.Configure(graphics, extent, real.image.format);
	return f;
}

void Generators::TellLost() const {
	if (m_driver != nullptr && m_driver->Failed()) NativeUpscaler::FgLost(m_grant);
}

void Generators::KeepOnly(const Grant& grant) {
	if (m_grant.choice.maker == Maker::None || m_grant == grant) return;
	m_driver.reset();
	m_grant = {};
	m_frames.FrameGenEnded();
	NativeUpscaler::FgLetGo();
}

Generators::~Generators() {
	m_driver.reset();
	if (m_errands != nullptr) m_errands->WaitForAll();
}

bool Generators::Ready(const Grant& grant) {
	if (m_grant != grant) {
		if (grant.choice.maker == Maker::Mako && grant.choice.dynamic && !Picture::Control::Mako::LocalSelected()) {
			NativeUpscaler::FgBroke("MAKO FG's own program has no dynamic mode. Choose another MAKO FG variant for it");
			return false;
		}
		if (!NativeUpscaler::FgHold(grant)) return false;
		m_grant   = grant;
		m_errands = grant.errands;
		m_frames.FrameGenBegan();
		m_driver = MakeDriver(grant.choice.maker, {m_graphics, m_scheduler, m_frames, *m_errands});
	}
	return m_driver != nullptr && m_driver->Ready();
}

bool Generators::WorksDynamic() const {
	return m_driver != nullptr && m_driver->Ready() && m_driver->CanDynamic();
}

void Generators::Retire() {
	if (m_driver != nullptr) m_driver->Retire();
}

} // namespace Libs::Graphics::FrameGen

// FSR 3 frame generation (picture/framegen/fsr3, with native KFD compute backend on BC-250) as the presenter drives it.
#include "graphics/presentation/window/frameGenDriver.h"

#if defined(KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER) && defined(__linux__)

#include "graphics/host_gpu/renderer/commandBuffer.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/native_gpu/nativeShadow.h"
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
	      kfd_enabled_(KfdFrameGenWanted() && TheKept().settings.dump.dir.empty() && Kfd::Engine::Available()) {}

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
	std::optional<Kfd::Surface> ImportFrame(Frame& frame, bool for_write);
	bool                        TryKfdGenerate(Frame& real, Between* out);

	const DriverParts parts_;
	Fsr3::Generator   generator_;
	bool              dumping_ = false; // the commands that are being recorded copy a dump

	// Native BC-250 KFD compute FSR 3.1.4 path (zero Vulkan submissions for fixed 2x SDR scan-out frames).
	bool                         kfd_enabled_       = false;
	bool                         kfd_failed_        = false;
	bool                         kfd_reset_         = true;
	uint64_t                     kfd_last_boundary_ = 0;
	uint64_t                     kfd_guide_gen_     = 0;
	uint64_t                     kfd_frame_id_      = 0;
	uint32_t                     kfd_w_ = 0, kfd_h_ = 0, kfd_gw_ = 0, kfd_gh_ = 0, kfd_flags_ = 0;
	Fsr3::DepthConvention        kfd_depth_;
	std::unique_ptr<Kfd::Engine> kfd_engine_;
	Kfd::SurfaceCache            kfd_surfaces_;
};

std::optional<Kfd::Surface> Fsr3Driver::ImportFrame(Frame& frame, bool for_write) {
	if (frame.display == 0 || frame.scan_out.image == nullptr) return std::nullopt;
	if (frame.present_tick != 0) parts_.scheduler.Wait(frame.present_tick);
	const uint32_t w   = frame.image.extent.width;
	const uint32_t h   = frame.image.extent.height;
	const uint64_t key = (static_cast<uint64_t>(frame.display) << 32u) ^
	                     static_cast<uint64_t>(reinterpret_cast<uintptr_t>(static_cast<VkDeviceMemory>(frame.scan_out.memory)));
	const bool wait_writer = !for_write && frame.lender == nullptr;
	if (auto hit = kfd_surfaces_.Find(key, w, h, wait_writer, for_write)) return hit;

	if (frame.lender != nullptr) {
		std::vector<NativeGpu::NativeDmabufPiece> pieces;
		if (frame.loan_address == 0 || frame.loan_size == 0 ||
		    !NativeGpu::ShadowDmabufPieces(frame.loan_address, frame.loan_size, pieces) ||
		    pieces.size() != 1 || pieces[0].len < frame.loan_size) {
			return std::nullopt;
		}
		return kfd_surfaces_.Add(key, pieces[0].fd, pieces[0].bo_offset, w, h, false, false);
	}

	const DirectSurface surface = SurfaceOf(parts_.graphics, frame.scan_out, ExtentOf(frame));
	if (surface.dmabuf_fd < 0) return std::nullopt;
	auto imported = kfd_surfaces_.Add(key, surface.dmabuf_fd, surface.offset, w, h, wait_writer, for_write);
	::close(surface.dmabuf_fd);
	return imported;
}

bool Fsr3Driver::TryKfdGenerate(Frame& real, Between* out) {
	if (!kfd_enabled_ || kfd_failed_) return false;
	if (real.IsHdr() || real.image.format != vk::Format::eR8G8B8A8Unorm) {
		if (kfd_engine_ != nullptr) {
			kfd_engine_.reset();
			kfd_surfaces_.Clear();
			kfd_reset_ = true;
		}
		return false;
	}
	if (real.display == 0 || real.scan_out.image == nullptr) {
		if (kfd_engine_ != nullptr) {
			// A single overflow frame when direct scan-out budget is full: skip instead of creating a Vulkan FSR 3 context.
			kfd_reset_ = true;
			*out       = {};
			return true;
		}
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
		kfd_engine_.reset();
		kfd_surfaces_.Clear();
		auto engine = std::make_unique<Kfd::Engine>();
		if (!engine->Start(work.w, work.h, gw, gh, depth_flags, Fsr3::Fallbacks(settings))) {
			release_guides();
			kfd_failed_ = true;
			std::fprintf(stderr, "[KFD FG] init failed (%ux%u, guides %ux%u, flags %u), falling back to Vulkan FSR 3\n",
			             work.w, work.h, gw, gh, depth_flags);
			*out = {};
			return true;
		}
		kfd_engine_   = std::move(engine);
		kfd_w_        = work.w;
		kfd_h_        = work.h;
		kfd_gw_       = gw;
		kfd_gh_       = gh;
		kfd_flags_    = depth_flags;
		kfd_reset_    = true;
		kfd_frame_id_ = 0;
		NativeUpscaler::FgWorks();
	}

	const auto in_surf = ImportFrame(real, false);
	if (!in_surf) {
		release_guides();
		kfd_engine_.reset();
		kfd_surfaces_.Clear();
		kfd_failed_ = true;
		std::fprintf(stderr, "[KFD FG] failed to import input scan-out surface, falling back to Vulkan FSR 3\n");
		*out = {};
		return true;
	}

	Frame*                      generated = nullptr;
	std::optional<Kfd::Surface> out_surf;
	if (!kfd_reset_) {
		generated = &NewGenerated(parts_.graphics, parts_.frames, real);
		if (generated->display != 0 && generated->scan_out.image != nullptr) {
			out_surf = ImportFrame(*generated, true);
			if (!out_surf) {
				parts_.frames.Release(generated);
				generated = nullptr;
			}
		} else {
			parts_.frames.Release(generated);
			generated = nullptr;
		}
	}

	const auto t0 = std::chrono::steady_clock::now();
	const bool ok = kfd_engine_->Run(*in_surf, out_surf.value_or(Kfd::Surface {}), f, guide_va, kfd_reset_, real.IsLinear());
	const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	release_guides();

	if (!ok) {
		if (generated != nullptr) parts_.frames.Release(generated);
		kfd_engine_.reset();
		kfd_surfaces_.Clear();
		kfd_failed_ = true;
		std::fprintf(stderr, "[KFD FG] dispatch failed, falling back to Vulkan FSR 3\n");
		*out = {};
		return true;
	}

	if (TheKept().frames_told++ < 4 || kfd_frame_id_ % 1800 == 0) {
		std::fprintf(stderr,
		             "[KFD FG] frame %llu (boundary %llu): %ux%u -> %ux%u, guides %ux%u (1/%u), hudless=%u, %.2f ms%s\n",
		             static_cast<unsigned long long>(kfd_frame_id_), static_cast<unsigned long long>(f.seq),
		             frame_size.w, frame_size.h, work.w, work.h, f.depth.width, f.depth.height, f.factor,
		             f.hudless_ok ? 1u : 0u, ms, kfd_reset_ ? " (history reset)" : "");
	}

	const bool shown = !kfd_reset_ && generated != nullptr;
	kfd_frame_id_++;
	kfd_reset_ = false;
	if (shown) {
		generated->present_tick = 0; // KFD submission already completed
		*out                    = {.picture = generated, .given = true};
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

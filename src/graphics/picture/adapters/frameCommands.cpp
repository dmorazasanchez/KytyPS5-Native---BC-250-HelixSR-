#include "graphics/picture/adapters/frameCommands.h"

#if defined(__linux__)
#include <algorithm>
#include <bit>

#include "graphics/picture/adapters/motionInput.h"
#include "graphics/picture/adapters/pssr/packetCheck.h"
#include "graphics/picture/adapters/temporalChecks.h"

namespace Picture::Adapters {
namespace {
using Gpu::ProgramId;
using Gpu::SetId;
using Gpu::TableRef;

Size Extent(const CapturedFrame& s, unsigned role) {
	return {s.dims[role][0], s.dims[role][1]};
}

void Run(Gpu::Words& out, const FrameTables& at, ProgramId program, TableRef table, uint32_t s4, Size size) {
	Gpu::Dispatch(out, at.page, {.program = program, .table_va = at.page.TableVa(table), .w = size.w, .h = size.h, .s4 = s4, .compute_ring = at.compute_ring});
}
void Copy(Gpu::Words& out, const FrameTables& at, ProgramId program, TableRef table, const Gpu::Texture& from, const Gpu::Texture& to, uint32_t s4,
          Size size) {
	Gpu::WriteImages(at.page.Table(table), {&from, &to});
	Run(out, at, program, table, s4, size);
}

// `table`: of the plain copy; `rebuilt`: the set with the slot's table for a rebuilt motion.
void Motion(Gpu::Words& out, const FrameTables& at, const CapturedFrame& s, const UpscalerImages& to, const InputPlan& plan, TableRef table, SetId rebuilt,
            Size size) {
	EmitMotionInput(out, at.page, s, {to.image[kMotion], to.plane[kMotion], size}, table, at.Own(rebuilt), plan.rebuilt, at.compute_ring);
}

// A PSSR packet's colour with the repairs its mode bits ask for.
void EmitPackedColour(Gpu::Words& out, const FrameTables& at, const CapturedFrame& s, const UpscalerImages& to) {
	const TableRef table = at.Own(SetId::PssrPack);
	Gpu::WriteImages(at.page.Table(table), {&s.res[kColor].t, &to.image[kColor], &s.res[kDepth].t, &s.pssr_exposure});
	Run(out, at, ProgramId::PssrPack, table, s.pssr_pack, Extent(s, kColor)); // (s4: the mode bits)
	if ((s.pssr_pack & Pssr::kPackTonemap) == 0) return;
	// The exposure the colours are compressed with, copied to where the CPU can read it once the frame is through (OutputSlots).
	const TableRef     sample = at.Own(SetId::PssrExposure), copy = {SetId::PssrTm, at.slot, 128};
	Gpu::LinearPlane   pixel;
	pixel.w = pixel.h = pixel.pitch = 1;
	pixel.bpp                       = 16;
	pixel.format                    = 77; // four 32-bit floats
	*at.page.Table(sample)          = 0u; // (no exposure, until the GPU has been here)
	Gpu::WriteImageAndPlane(at.page.Table(copy), s.pssr_exposure, pixel, at.page.TableVa(sample));
	Run(out, at, ProgramId::Pack, copy, pixel.pitch, {1, 1});
}

// What is stretched: the top left `used` of an image, and how far the picture is moved in it.
struct Stretched {
	const Gpu::Texture& image;
	Size                used;
	Gpu::Shift          shift;
};
// (a value that is no jitter would show another part of the scene: then as if there were none)
Stretched SceneOf(const Gpu::Texture& scene, const Upscale::FrameNumbers& n) {
	return {scene, n.render, JitterPlausible(n.jitter[0], n.jitter[1]) ? Gpu::Shift {n.jitter[0], n.jitter[1]} : Gpu::Shift {}};
}
// (`s4` only goes into the command, the program does not read it)
void Scale(Gpu::Words& out, const FrameTables& at, TableRef table, const Stretched& from, const Gpu::Texture& to, Size size, uint32_t s4) {
	Gpu::WriteScale(at.page.Table(table), from.image, from.used, from.shift, to, size);
	Run(out, at, ProgramId::Scale4A0, table, s4, size);
}
// The same times `factor` and with alpha 1.
void ScaleExposed(Gpu::Words& out, const FrameTables& at, TableRef table, const Stretched& from, const Gpu::Texture& to, Size size, uint32_t s4, float factor) {
	Gpu::WriteScale(at.page.Table(table), from.image, from.used, from.shift, to, size);
	at.page.Table(table)[26] = std::bit_cast<uint32_t>(factor);
	Run(out, at, ProgramId::Scale4ExposedA1, table, s4, size);
}

ProgramId ColourProgram(SceneFilter filter, ProgramId copy) {
	if (copy != ProgramId::Copy4) return copy; // (the filters write four channels)
	return filter == SceneFilter::Specks ? ProgramId::Despeckle4 : filter == SceneFilter::Glints ? ProgramId::Despeckle4g : copy;
}
} // namespace

void EmitInputs(Gpu::Words& out, FrameTables& at, const CapturedFrame& s, const UpscalerImages& to, const InputPlan& plan) {
	for (unsigned i: {kColor, kDepth, kMotion, kReactive, kComposition}) {
		const TableRef table = at.Take(); // (one for each image, used or not)
		const auto&    plane = to.plane[i];
		if (!s.res[i].present) {
			Copy(out, at, ProgramId::Clear1, table, to.image[i], to.image[i], plane.pitch, Extent(s, kColor));
			continue;
		}
		if (s.res[i].t.Base40() == to.image[i].Base40()) continue;
		if (i == kMotion) {
			Motion(out, at, s, to, plan, table, SetId::Mv, Extent(s, i));
			continue;
		}
		ProgramId program = Gpu::CopyFor(plane.format);
		if (i == kColor && s.pssr_pack != 0 && program == ProgramId::Copy4) {
			EmitPackedColour(out, at, s, to);
			continue;
		}
		if (i == kColor) program = ColourProgram(plan.filter, program);
		if (i == kDepth && plan.view_depth) program = ProgramId::Copy1Rz;
		Copy(out, at, program, table, s.res[i].t, to.image[i], plane.pitch, Extent(s, i));
	}
}

void EmitEarlyGuides(Gpu::Words& out, const FrameTables& at, const CapturedFrame& s, const UpscalerImages& to, const InputPlan& plan) {
	const auto fitting = [&](unsigned role) { return Size {std::min(s.n.render.w, to.plane[role].w), std::min(s.n.render.h, to.plane[role].h)}; };
	const auto& depth  = to.plane[kDepth];
	Copy(out, at, plan.view_depth ? ProgramId::Copy1Rz : Gpu::CopyFor(depth.format), {SetId::Early, at.slot}, s.res[kDepth].t, to.image[kDepth], depth.pitch,
	     fitting(kDepth));
	Motion(out, at, s, to, plan, {SetId::Early, at.slot, 64}, SetId::EarlyMv, fitting(kMotion));
}

void EmitEarlyMask(Gpu::Words& out, const FrameTables& at, const CapturedFrame& s, const UpscalerImages& to) {
	Copy(out, at, ProgramId::Copy1, at.Own(SetId::EarlyMask), s.res[kReactive].t, to.image[kReactive], to.plane[kReactive].pitch, s.n.render);
}

void EmitSceneCopy(Gpu::Words& out, const FrameTables& at, const CapturedFrame& s, uint32_t glint_rank) {
	const TableRef table = at.Own(SetId::Passthrough);
	auto*          words = at.page.Table(table);
	words[16]            = std::bit_cast<uint32_t>(s.n.output_scale);
	if (glint_rank != 0) words[17] = glint_rank;
	Copy(out, at, glint_rank != 0 ? ProgramId::Despeckle4gs : ProgramId::Copy4Scale, table, s.res[kColor].t, s.res[kOutput].t, 0, s.n.render);
}

void EmitExposedScene(Gpu::Words& out, const FrameTables& at, const CapturedFrame& s, const UpscalerImages& to) {
	const TableRef table     = at.Own(SetId::Passthrough);
	at.page.Table(table)[16] = std::bit_cast<uint32_t>(s.n.output_scale);
	Copy(out, at, ProgramId::Copy4Scale, table, s.res[kColor].t, to.image[kColor], to.plane[kColor].pitch, s.n.render);
}

void EmitPlainScale(Gpu::Words& out, const FrameTables& at, TableRef table, const Gpu::Texture& scene, const Upscale::FrameNumbers& n, const Gpu::Texture& output,
                    Size size) {
	Scale(out, at, table, SceneOf(scene, n), output, size, 0);
}

void EmitOutput(Gpu::Words& out, FrameTables& at, const CapturedFrame& s, const UpscalerImages& from, OutputWay way, bool plain_if_failed) {
	const auto&    plane   = from.plane[kOutput];
	const auto&    picture = from.image[kOutput];
	const auto&    output  = s.res[kOutput].t;
	const Size     size    = Extent(s, kOutput);
	const bool     stretch = way == OutputWay::Stretch || way == OutputWay::StretchTimesExposure;
	const bool     exposed = way == OutputWay::TimesExposure || way == OutputWay::StretchTimesExposure;
	const TableRef table   = at.Take(stretch || exposed ? 2 : 1);
	const Stretched whole {picture, {plane.w, plane.h}, {}}; // (the upscaler has taken the jitter out)
	Gpu::Words     work;
	switch (way) {
		case OutputWay::Copy: Copy(work, at, ProgramId::Copy4A0, table, picture, output, plane.pitch, size); break;
		case OutputWay::Stretch: Scale(work, at, table, whole, output, size, plane.pitch); break;
		case OutputWay::StretchTimesExposure:
			ScaleExposed(work, at, table, whole, output, size, plane.pitch, s.n.output_scale);
			break;
		case OutputWay::TimesExposure:
			at.page.Table(table)[16] = std::bit_cast<uint32_t>(s.n.output_scale);
			Copy(work, at, ProgramId::Copy4Scale, table, picture, output, plane.pitch, size);
			break;
		case OutputWay::Expand: {
			const TableRef own = at.Own(SetId::PssrTm);
			Gpu::WriteImages(at.page.Table(own), {&picture, &output, &s.pssr_exposure});
			Run(work, at, ProgramId::PssrTmUnpackA0, own, plane.pitch, size);
			break;
		}
	}
	if (s.raster_history.present) { // (the game's TAA can take over at any frame. Its history is as large as its output, and not exposed)
		if (stretch) {
			ScaleExposed(work, at, at.Own(SetId::HistoryScale), whole, s.raster_history.t, size, plane.pitch, 1.0f);
		} else {
			Copy(work, at, ProgramId::Copy4A1, at.Take(), picture, s.raster_history.t, plane.pitch, size);
		}
	}
	if (plain_if_failed) {
		Gpu::Words     plain;
		const TableRef own = at.Own(SetId::Passthrough);
		if (exposed) {
			ScaleExposed(plain, at, own, SceneOf(s.res[kColor].t, s.n), output, size, plane.pitch, s.n.output_scale);
		} else {
			Scale(plain, at, own, SceneOf(s.res[kColor].t, s.n), output, size, plane.pitch);
		}
		if (s.raster_history.present) { // (or the game's TAA, which takes over now, would build on the frame before this one)
			ScaleExposed(plain, at, at.Own(SetId::HistoryPlain), SceneOf(s.res[kColor].t, s.n), s.raster_history.t, size, plane.pitch, 1.0f);
		}
		*at.page.Table(at.Own(SetId::FailFlags)) = 1u;
		Gpu::RunIf(out, at.page.TableVa(at.Own(SetId::FailFlags)), plain, at.compute_ring);
	}
	*at.page.Table(at.Own(SetId::Flags)) = 0u;
	Gpu::RunIf(out, at.page.TableVa(at.Own(SetId::Flags)), work, at.compute_ring);
}

void EmitLastPassStandIn(Gpu::Words& out, FrameTables& at, const CapturedFrame& s) {
	Gpu::Words work;
	EmitPlainScale(work, at, at.Take(2), s.res[kColor].t, s.n, s.res[kOutput].t, Extent(s, kOutput)); // (tables that EmitOutput takes on the other ways)
	Gpu::WaitForWrites(work, at.compute_ring);
	*at.page.Table(at.Own(SetId::FailFlags)) = 1u;
	Gpu::RunIf(out, at.page.TableVa(at.Own(SetId::FailFlags)), work, at.compute_ring);
}

bool EmitInlinePre(Gpu::Words& out, FrameTables& at, const CapturedFrame& s, const UpscalerImages& to, const InputPlan& plan) {
	bool any = false;
	for (unsigned i: {kColor, kDepth, kMotion}) {
		if (!s.res[i].present || to.image[i].Base40() == 0 || s.res[i].t.Base40() == to.image[i].Base40()) continue;
		const TableRef table = at.Take();
		const auto&    plane = to.plane[i];
		if (i == kMotion) {
			Motion(out, at, s, to, plan, table, SetId::Mv, Extent(s, i));
			any = true;
			continue;
		}
		ProgramId program = Gpu::CopyFor(plane.format);
		if (i == kColor && s.pssr_pack != 0 && program == ProgramId::Copy4) {
			EmitPackedColour(out, at, s, to);
			any = true;
			continue;
		}
		if (i == kColor) program = ColourProgram(plan.filter, program);
		if (i == kDepth && plan.view_depth) program = ProgramId::Copy1Rz;
		Copy(out, at, program, table, s.res[i].t, to.image[i], plane.pitch, Extent(s, i));
		any = true;
	}
	return any;
}

void EmitInlinePost(Gpu::Words& out, FrameTables& at, const CapturedFrame& s, const UpscalerImages& from, OutputWay way) {
	const auto&     plane   = from.plane[kOutput];
	const auto&     picture = from.image[kOutput];
	const auto&     output  = s.res[kOutput].t;
	const Size      size    = Extent(s, kOutput);
	const bool      stretch = way == OutputWay::Stretch || way == OutputWay::StretchTimesExposure;
	const bool      exposed = way == OutputWay::TimesExposure || way == OutputWay::StretchTimesExposure;
	const TableRef  table   = at.Take(stretch || exposed ? 2 : 1);
	const Stretched whole {picture, {plane.w, plane.h}, {}};
	switch (way) {
		case OutputWay::Copy: Copy(out, at, ProgramId::Copy4A0, table, picture, output, plane.pitch, size); break;
		case OutputWay::Stretch: Scale(out, at, table, whole, output, size, plane.pitch); break;
		case OutputWay::StretchTimesExposure:
			ScaleExposed(out, at, table, whole, output, size, plane.pitch, s.n.output_scale);
			break;
		case OutputWay::TimesExposure:
			at.page.Table(table)[16] = std::bit_cast<uint32_t>(s.n.output_scale);
			Copy(out, at, ProgramId::Copy4Scale, table, picture, output, plane.pitch, size);
			break;
		case OutputWay::Expand: {
			const TableRef own = at.Own(SetId::PssrTm);
			Gpu::WriteImages(at.page.Table(own), {&picture, &output, &s.pssr_exposure});
			Run(out, at, ProgramId::PssrTmUnpackA0, own, plane.pitch, size);
			break;
		}
	}
	if (s.raster_history.present) {
		if (stretch) {
			ScaleExposed(out, at, at.Own(SetId::HistoryScale), whole, s.raster_history.t, size, plane.pitch, 1.0f);
		} else {
			Copy(out, at, ProgramId::Copy4A1, at.Take(), picture, s.raster_history.t, plane.pitch, size);
		}
	}
}

} // namespace Picture::Adapters
#endif

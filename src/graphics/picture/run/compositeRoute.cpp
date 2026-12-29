// The upscaler at the game's last pass, which draws its picture with the game's UI over it.
#include <atomic>
#include <cstdint>
#include <memory>

#include "graphics/picture/adapters/capturedFrame.h"
#include "graphics/picture/adapters/composite/effectsPass.h"
#include "graphics/picture/adapters/composite/handover.h"
#include "graphics/picture/adapters/composite/lastPassDraw.h"
#include "graphics/picture/adapters/composite/otherPass.h"
#include "graphics/picture/adapters/taa/adapter.h"
#include "graphics/picture/base/base.h"
#include "graphics/picture/control/settings.h"
#include "graphics/picture/gpu/image.h"
#include "graphics/picture/run/frames.h"
#include "graphics/picture/run/title.h"
#include "graphics/picture/titles/renderSize.h"
#include "graphics/picture/upscale/frame.h"
#include "graphics/picture/upscale/session.h"

namespace Picture::Run {

namespace {
using namespace Adapters; // (the images by role: kColor ... kDilatedDepth)

unsigned long long Ull(uint64_t v) {
	return v;
}
// ---- The game's last pass with the upscaler's picture (picture/adapters/composite) ----
const char* LastPassName(Composite::LastPass pass) {
	return pass == Composite::LastPass::Hdr ? "hdr" : "sdr";
}
} // namespace

void Frames::NoteLastPass(Composite::LastPass pass) {
	if (title_.DrewLastPass(pass)) {
		LogJson("{\"event\":\"composite_variant\",\"pass\":\"%s\",\"scene_format\":%u,\"hlx_flags_for\":%d}", LastPassName(pass), title_.LastPassScene().scene_format,
		        static_cast<int>(upscaler_.LastPass()));
	}
}
void Frames::NoteStrictFrame(const Frame& s) const {
	const auto counts = handover_.Strict();
	if (counts.frames != 1 && counts.frames % 1800 != 0) return;
	LogJson("{\"event\":\"exact_inputs\",\"frames\":%llu,\"resets\":%llu,\"mask\":%d,\"live_camera\":%d,\"near\":%.6g,\"far\":%.6g,"
	        "\"fov\":%.6g,\"flags\":\"0x%x\"}",
	        Ull(counts.frames), Ull(counts.resets), s.res[kReactive].present ? 1 : 0,
	        s.live_camera ? 1 : 0, s.n.near_plane, s.n.far_plane, s.n.fov_y, upscaler_.Flags());
}
bool Frames::TakeComposite(uint64_t packet, uint64_t ps, const uint32_t* ud, uint32_t have, Boundary* out, uint64_t* replacement_ud,
                           WrittenNow written) {
	if (!choices_.UpscalesAtLastPass()) return false;
	const auto pass = last_pass_shaders_.Of(ps, title_.Profile());
	if (pass == Composite::LastPass::None) return false;
	NoteLastPass(pass); // (also without an upscaler: its start waits for the first one)
	// The game's TAA may be on another ring, and the next frame's come while this pass is looked at: it waits until this one is through. So does a stop of
	// the upscaler, which asks under the lock what is owed before it lets the images go.
	const QuietLock      lock(mutex_);
	const LastPassChange change(*this, written);
	other_pass_.Seen();
	const bool           taken = TakeLastPass({.packet = packet, .shader = ps, .ud = ud, .have = have}, pass, out, replacement_ud, written);
	// What this frame's TAA has handed over ends with this pass, taken or not: the next frame may have no TAA of its own.
	handover_.PassEnds();
	return taken;
}
// The game's TAA has run for the effects, and this draw puts them and the scene together: it gets the TAA's input, the raw scene. (That nothing draws over it
// in between is a fact of the title, which its profile vouches for by naming the pass.) It stays as it is where it reads something else than the TAA's result or
// cannot be read; the upscaler then gets the resolved scene. So it does when the upscaler has stopped: nobody would smooth the raw one.
bool Frames::TakeEffectsPass(uint64_t ps, const uint32_t* ud, uint32_t have, EffectsDraw* out, WrittenNow written) {
	const auto& last = title_.Profile().last_pass;
	if (!last || !choices_.UpscalesAtLastPass() || !effects_pass_.Is(ps, last->effects)) return false;
	const QuietLock lock(mutex_);
	const auto*     taa = handover_.RawScene();
	if (taa == nullptr || !page_.Page().Ready() || !upscaler_.Session().Running()) return false;
	const LastPassChange change(*this, written);
	const auto           read  = Composite::ReadEffectsTable(ud, have, last->effects);
	const auto&          made  = taa->res[kOutput].t;
	const bool           reads = read && read->scene.Base40() == made.Base40() && Gpu::SizeOf(read->scene) == Gpu::SizeOf(made);
	if (!reads) {
		if (told_.effects_refused()) {
			LogJson("{\"event\":\"effects_pass_refused\",\"why\":\"%s\",\"scene\":\"0x%llx\",\"taa_output\":\"0x%llx\"}",
			        read ? "it reads another scene" : "its table could not be read", read ? Ull(read->scene.Base40()) : 0ull, Ull(made.Base40()));
		}
		return false;
	}
	out->user_data = last->effects.user_data;
	out->table     = Composite::WriteEffectsTable(page_.Page(), static_cast<uint32_t>(taa->id % Gpu::kSlots), *read, last->effects, handover_.RawImage());
	if (told_.effects()) {
		LogJson("{\"event\":\"effects_from_taa\",\"invocation\":%llu,\"raw\":\"0x%llx\",\"taa_output\":\"0x%llx\"}", Ull(taa->id),
		        Ull(handover_.RawImage().Base40()), Ull(made.Base40()));
	}
	if (handover_.RawImage().Base40() != taa->res[kColor].t.Base40()) { // Kyty's copy of it, in the upscaler's image: that stays until the draw has read it
		out->images_of = taa->id;
		upscaler_.UsesImages(Upscale::ImageWork::EffectsDraw, taa->id);
		upscaler_.Session().NoteUse();
		if (written) written->effects_draws.push_back(taa->id);
	}
	handover_.RawSceneTaken();
	return true;
}
// At the last pass: a frame whose raw scene nobody has taken is upscaled from the game's resolved one, which is softer.
void Frames::NoteEffectsPass() {
	if (handover_.RawScene() == nullptr) return;
	if (const unsigned n = told_.effects_missed.fetch_add(1); n < 3 || n % 600 == 0) {
		LogJson("{\"event\":\"effects_pass_missed\",\"invocation\":%llu,\"count\":%u}", Ull(handover_.ArmedId()), n + 1);
	}
}
// The frame whose TAA was handed on, now with its scene. Nothing: this draw shows the game's own.
bool Frames::TakeLastPass(const Taa::Pass& draw, Composite::LastPass pass, Boundary* out, uint64_t* replacement_ud, WrittenNow written) {
	const auto&    title = title_.Profile();
	const uint32_t at    = Composite::LastPassUserData(title);
	if (!title_.Verified() || title_.Calibrating() || !upscaler_.Session().Running() || at + 1u >= 16u || ((draw.have >> at) & 3u) != 3u) return false;
	const auto made_for = upscaler_.LastPass();
	const bool other    = made_for != Composite::LastPass::None && made_for != pass; // the upscaler was told of the other one's colours
	other_pass_.Drawn(other);
	if (other && told_.variant()) LogJson("{\"event\":\"composite_variant_changed\",\"pass\":\"%s\"}", LastPassName(pass));
	const int  level = choices_.Now().level;
	const auto scene = title_.LastPassScene();
	const auto in    = last_pass_reader_.Read(draw.ud, draw.have, title, {scene.scene_format, Titles::LevelSize(level)}, handover_.Armed(), MonoSec());
	if (!in) return false;
	if (in->reused) Taa().CompositeReused();
	NoteEffectsPass();
	const bool strict = title_.ExactInputs() != nullptr;
	const auto frame  = handover_.Take({.packet = draw.packet, .shader = draw.shader, .scene = in->scene, .scene_at = in->scene_at, .level = level, .strict = strict,
	                                    .display_scene = scene.display_colours, .upscaler_flags = upscaler_.Flags()},
	                                   upscaler_.ImagesForCommands(), MonoSec());
	if (!frame) return false;
	const auto s = std::make_shared<Frame>(*frame);
	s->id        = ++sequence_;
	if (written) written->frames.push_back({.id = s->id, .before = nullptr});
	if (other) s->for_upscaler = false; // (frame generation still gets its depth and motion)
	if (strict) NoteStrictFrame(*s);
	emulator_.picture_made(*s);
	if (!Insert(s, false, false, out)) return false;
	if (out->upscaled) handover_.HandedOver();
	if (!out->upscaled) {
		// Guides alone: the upscaler does not take this frame, so its image holds an earlier one. The draw keeps the game's own table.
		out->reads_images = s->early_guides;
		if (const unsigned n = told_.guides_alone.fetch_add(1); n < 3 || n % 600 == 0) {
			LogJson("{\"event\":\"composite_without_job\",\"invocation\":%llu,\"count\":%u}", Ull(s->id), n + 1);
		}
		return true;
	}
	out->reads_later    = true;
	const auto& picture = s->res[kOutput].t; // (the upscaler's own)
	const Size  size    = s->n.output;
	*replacement_ud     = Composite::WriteDrawInputs(page_.Page(), static_cast<uint32_t>(s->id % Gpu::kSlots), *in, title, picture, size);
	// Frame generation's picture without UI is the upscaler's. (Not in HDR, where the scene is not encoded yet: HudPicture::HdrWanted.)
	hud_.CopyUpscaled(picture, s->id, scene.display_colours, out->after);
	if (told_.last_pass() || s->id % 600 == 0) {
		LogJson("{\"event\":\"hlx_composite\",\"invocation\":%llu,\"render\":[%u,%u],\"output\":[%u,%u],\"scene_va\":\"0x%llx\",\"sampled_va\":\"0x%llx\",\"user_data\":%u}",
		        Ull(s->id), s->n.render.w, s->n.render.h, size.w, size.h, Ull(in->scene.Base40()), Ull(picture.Base40()), at);
	}
	return true;
}

} // namespace Picture::Run

#pragma once

// The installer for loader/pssrUnlock.h (KYTY_PSSR_BASE=1). Included once, by runtimeLinker.cpp; runs before guest
// entry. Every check comes before the first write, and a refused install changes nothing and does not stop the launch
// (one "[pssr-base] not installed: <reason>" line; the title then runs as without the switch). Only a failed instruction
// cache flush after the writes began stops it. Method and PPSA38500 data: David (dmorazasanchez), beta d1deec7bd,
// 1c53e545a, e3c55e44e, bf81e0d2a (his PSSR install header).

#include "common/virtualMemory.h"
#include "graphics/picture/control/fallbackStore.h"
#include "graphics/picture/control/imageOptionsCatalog.h"
#include "graphics/picture/control/makoVariant.h"
#include "graphics/picture/control/optionValues.h"
#include "kernel/memory.h"
#include "loader/elf.h"
#include "loader/pssrUnlock.h"
#include "loader/pssrUnlockFile.h"
#include "loader/renderDrsBounds.h"
#include "loader/renderResolution.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace Loader::PssrUnlock {

inline Renderer ReadRenderer(uintptr_t base, const Title& t) {
	if (t.title_render_size) return {}; // (no renderer state on this kind of entry)
	const auto u32 = [base](uint32_t off) {
		return __atomic_load_n(reinterpret_cast<const uint32_t*>(base + off), __ATOMIC_RELAXED);
	};
	return {u32(t.soc) & 255u, u32(t.support), u32(t.mode), u32(t.render_w), u32(t.render_h),
	        u32(t.post_w),     u32(t.post_h),  u32(t.display_w), u32(t.display_h), u32(t.pool)};
}

// KYTY_PSSR_BASE_FREE (on by default since 2026-12-18; acts only on the KYTY_PSSR_BASE path, PPSA38500 01.002.001): unset,
// empty or 1: on; any other value, 0 included: off. See CheckStage.
inline bool FreeWanted() {
	static const bool on = [] {
		const char* v  = std::getenv("KYTY_PSSR_BASE_FREE");
		const bool  r  = v == nullptr || *v == '\0' || std::strcmp(v, "1") == 0;
		if (!r) std::fprintf(stderr, "[pssr-base] KYTY_PSSR_BASE_FREE=%s: off, the PSSR library's unused direct memory stays taken\n", v);
		return r;
	}();
	return on;
}

// libPsml's calls on this path: the renderer is on its PSSR mode at the chosen size, and (shared, context) the blocks
// are one direct-memory allocation of the type the title uses, inside its direct memory. The title ignores allocation
// errors, so the kernel's own record is checked. One log line per stage call (they are few: init, two allocations, the
// first dispatch, releases).
inline bool CheckStage(Stage stage, uint64_t addr, uint64_t bytes) {
	namespace Mem  = Libs::LibKernel::Memory;
	const auto* s  = Active();
	if (s == nullptr) return false;
	const auto state = ReadRenderer(s->base, *s->title);
	const auto stats = Mem::GetDebugStats();
	const auto used  = stats.direct_allocated + stats.automatic_allocated + stats.pooled_allocated;
	bool       ok    = state.soc == 0 && used <= stats.direct_total;
	if ((stage == Stage::Shared || stage == Stage::Context) && !s->title->blocks_apart) { // (apart: TakeBlocksStage)
		struct {
			int64_t start, end;
			int     type;
		} block {};
		ok = ok && Mem::KernelDirectMemoryQuery(static_cast<int64_t>(addr), 0, &block, sizeof(block)) == 0 &&
		     (s->title->title_render_size // (PPSA03671: one block of 2 MiB each, of another type, maybe inside a larger allocation)
		          ? block.start <= static_cast<int64_t>(addr) && block.end >= static_cast<int64_t>(addr + bytes)
		          : block.start == static_cast<int64_t>(addr) && block.end == static_cast<int64_t>(addr + bytes) && block.type == 11);
	}
	if (stage == Stage::Shared || stage == Stage::Context || stage == Stage::Dispatch) {
		ok = ok && Ready(*s->title, state, WantedRenderHeight());
	}
	// KYTY_PSSR_BASE_FREE (on by default): the library's blocks are the title's direct memory, resident from their allocation, and
	// Kyty's PSSR library never reads or writes them (the packets go to the native upscaler): their host pages go back.
	uint64_t released = 0;
	if (ok && (stage == Stage::Shared || stage == Stage::Context) && FreeWanted() && !s->title->blocks_apart) {
		released = Mem::ReleaseUnusedDirectBacking(addr, bytes);
	}
	char freed[40] = "";
	if (FreeWanted() && (stage == Stage::Shared || stage == Stage::Context) && !s->title->blocks_apart) {
		std::snprintf(freed, sizeof(freed), " released_MiB=%llu", static_cast<unsigned long long>(released / kMiB));
	}
	static constexpr const char* kNames[] = {"init", "shared", "context", "dispatch", "release_context", "release_shared"};
	std::fprintf(stderr,
	             "[pssr-base] %s ok=%d soc=%u support=%x mode=%u render=%ux%u post=%ux%u display=%ux%u pool=%u "
	             "block_MiB=%llu used_MiB=%llu direct_MiB=%llu%s\n",
	             kNames[static_cast<unsigned>(stage)], ok ? 1 : 0, state.soc, state.support, state.mode, state.render_w,
	             state.render_h, state.post_w, state.post_h, state.display_w, state.display_h, state.pages,
	             static_cast<unsigned long long>(bytes / kMiB), static_cast<unsigned long long>(used / kMiB),
	             static_cast<unsigned long long>(stats.direct_total / kMiB), freed);
	return ok;
}

// blocks_apart entries (PPSA07631): each block is a direct-memory allocation of its own in the kernel's record (any
// memory type: the type is logged, not required; PPSA38500's 11 was David's observation for his title), and with
// KYTY_PSSR_BASE_FREE its host pages go back (Kyty's PSSR library never reads or writes them). One log line per call.
inline bool TakeBlocksStage(Stage stage, const uint64_t* offsets, uint64_t count) {
	namespace Mem = Libs::LibKernel::Memory;
	bool     ok   = offsets != nullptr && count != 0;
	uint64_t released = 0;
	int      type0 = -1, types_differ = 0;
	for (uint64_t i = 0; ok && i < count; ++i) {
		struct {
			int64_t start, end;
			int     type;
		} block {};
		const auto off = static_cast<int64_t>(offsets[i]);
		ok = Mem::KernelDirectMemoryQuery(off, 0, &block, sizeof(block)) == 0 && block.start <= off &&
		     block.end >= off + static_cast<int64_t>(kBlock);
		if (!ok) break;
		if (type0 < 0) type0 = block.type;
		if (block.type != type0) types_differ = 1;
	}
	if (ok && FreeWanted()) {
		for (uint64_t i = 0; i < count; ++i) released += Mem::ReleaseUnusedDirectBacking(offsets[i], kBlock);
	}
	std::fprintf(stderr, "[pssr-base] %s blocks=%llu apart ok=%d type=%d%s released_MiB=%llu\n",
	             stage == Stage::Shared ? "shared" : "context", static_cast<unsigned long long>(count), ok ? 1 : 0, type0,
	             types_differ ? " (types differ)" : "", static_cast<unsigned long long>(released / kMiB));
	return ok;
}

// title_render_size entries (PPSA07631): the largest render size the title's dynamic resolution allows now, from its
// bounds as the Render resolution rows' backend last read them (percent of the 3840x2160 output per axis); the entry's
// default height at 16:9 until they are read.
inline void MaxRenderNow(uint32_t* w, uint32_t* h) {
	const auto* s = Active();
	const auto  d = RenderDrsBounds::State();
	if (d.status == 1 && d.max > 0) {
		*w = static_cast<uint32_t>(std::ceil(3840.0 * d.max / 100.0));
		*h = static_cast<uint32_t>(std::ceil(2160.0 * d.max / 100.0));
	} else if (s != nullptr) {
		*h = s->title->default_render_h;
		*w = (s->title->default_render_h * s->title->output_w + s->title->output_h - 1) / s->title->output_h;
	} else {
		*w = *h = 0;
	}
}

// Returns false only when the launch must stop (a write began and its flush failed).
inline bool Install(Program* p) {
	std::string  id, ver, problem;
	const bool   named = SystemContentParamSfoGetString("TITLE_ID", &id) && SystemContentParamSfoGetString("APP_VER", &ver);
	// (a region's copy of a listed title: its entry, if the bytes below are the same; gaps.md G17. Also without the switch: the menu asks for
	// it at every look, and the file is read here, before the game runs.)
	const Title* t     = named ? Find(Picture::Control::Catalog::CanonicalTitle(id.c_str()), ver.c_str(), &problem) : nullptr;
	const char*  opt = std::getenv("KYTY_PSSR_BASE");
	if (opt == nullptr || std::strcmp(opt, "1") != 0 || Enabled()) return true;
	const auto refuse = [](const char* why, const char* detail = "", const char* said = "it isn't available for this version of the game") {
		std::fprintf(stderr, "[pssr-base] not installed: %s%s (the title runs as without KYTY_PSSR_BASE)\n", why, detail);
		// The Image source row's fallback (gaps.md G47 D2), in the player's words: `said`
		Picture::Control::ReportFallback("source", "PSSR (as on PS5 Pro)", "Standard", said);
		return true;
	};
	constexpr const char* kSaidFile  = "this game's settings file rules it out";
	constexpr const char* kSaidPatch = "a patch that is on for this game is in the way";
	if (p == nullptr || !p->elf || p->elf->IsShared() || p->file_name.filename() != "eboot.bin") return refuse("no executable");
	if (SystemContentIsTrinityMode()) return refuse("Pro mode is on (the title takes its own PSSR path)", "", "Pro console mode is on");
	if (!named) return refuse("no title id or version");
	if (!problem.empty()) return refuse("its file in title-profiles cannot be used: ", problem.c_str(), "Kyty's file for it is damaged");
	if (t == nullptr) return refuse("no file in title-profiles for this title and version: ", (id + " " + ver).c_str());
	// The route's own conditions (what TryPssrHlx needs at the first packet; checked here so a refusal leaves the title
	// on its base path, where the PSSR output is never left unwritten).
	// (Every upscaler of Kyty's is served through the native boundary. With the game's own nothing would take the PSSR inputs.)
	namespace Choice = Picture::Control;
	const char* up = std::getenv("KYTY_UPSCALER");
	if (up == nullptr || Choice::UpscalerOfKey(up) == Choice::UpscalerKind::Game) {
		return refuse("the upscaler is not one the native boundary serves: ", up != nullptr ? up : "(unset)", "it needs one of Kyty's upscalers");
	}
	if (std::getenv("KYTY_NATIVE_GPU_NULL") != nullptr) {
		return refuse("nothing renders (KYTY_NATIVE_GPU_NULL)", "", kSaidFile);
	}
	// Frame generation: any that takes the guides and the HUD-less frame that this route provides (Guides::ForPackets), so every one but MAKO FG's own
	// program. A name nobody knows is refused too.
	const char* fg         = std::getenv("KYTY_FRAMEGEN");
	const auto  mode       = Choice::FrameGenOfKey(fg != nullptr ? fg : "");
	const bool  by_program = Choice::IsMako(mode) && Choice::MakoVariant::FromEnv() == Choice::MakoVariant::Kind::Program; // (makoVariant.h)
	if (fg != nullptr && *fg != '\0' && std::strcmp(fg, "off") != 0 && (mode == Choice::FrameGenMode::Off || by_program)) {
		return refuse("frame generation is on and neither FSR 3 nor MAKO FG in Kyty's runtime (the ones ported to this route): ", fg,
		              "it does not work with the Original MAKO FG program");
	}
	// (2160 or a reduced output: the size the upscaler makes, stretched into the title's output, picture/run/upscaler.cpp)
	if (const char* o = std::getenv("KYTY_UPSCALE_OUTPUT");
	    o != nullptr && *o != '\0' && std::strcmp(o, "2160") != 0 && RenderResolution::ReducedOutput(std::atoi(o)) == 0) {
		return refuse("an output size is set that no upscaler of Kyty's has: ", o, kSaidFile);
	}
	if (const char* m = std::getenv("KYTY_NATIVE_PSSR"); m != nullptr && *m != '\0' && std::strcmp(m, "hlx-hdr") != 0 &&
	                                                     std::strcmp(m, "linear") != 0 && std::strcmp(m, "probe") != 0) {
		return refuse("KYTY_NATIVE_PSSR is neither hlx-hdr, linear nor probe: ", m, kSaidFile);
	}
	if (p->mapped_size < t->min_mapped) return refuse("the image is smaller than expected");
	const auto* ph = p->elf->GetPhdr();
	if (ph == nullptr || ph->p_type != PT_LOAD || ph->p_vaddr != 0 || (ph->p_flags & PF_X) == 0 || ph->p_filesz != t->text_filesz) {
		return refuse("the code segment differs from the listed executable");
	}
	const uintptr_t base = p->base_vaddr;
	auto*           text = reinterpret_cast<uint8_t*>(base);
	char            at[32];
	for (size_t i = 0; i < t->sites.size(); i++) {
		const uint32_t off = t->sites[i];
		if (!SiteMatches(text + off, off, t->soc)) {
			std::snprintf(at, sizeof(at), "0x%x", off);
			return refuse("a PSSR-path compare differs at ", at);
		}
	}
	// The loaded bytes must still be the file's (no other patch on them), for every site and the intact spans.
	const auto same_as_file = [&](uint32_t off, uint32_t n) {
		std::vector<uint8_t> original(n);
		p->elf->LoadSegment(reinterpret_cast<uint64_t>(original.data()), ph->p_offset + off, n);
		return std::memcmp(text + off, original.data(), n) == 0;
	};
	for (size_t i = 0; i < t->intact.size(); i++) {
		if (!same_as_file(t->intact[i].rva, t->intact[i].bytes)) {
			std::snprintf(at, sizeof(at), "0x%x", t->intact[i].rva);
			return refuse("another patch changed the code at ", at, kSaidPatch);
		}
	}
	for (size_t i = 0; i < t->sites.size(); i++) {
		if (!same_as_file(t->sites[i], 7)) return refuse("another patch changed a PSSR-path compare", "", kSaidPatch);
	}
	for (size_t i = 0; i < t->patches.size(); i++) {
		const auto& pt = t->patches[i];
		std::snprintf(at, sizeof(at), "0x%x", pt.rva);
		if (!PatchMatches(text + pt.rva, pt)) return refuse("the PSSR plugin's start differs at ", at);
		if (!same_as_file(pt.rva, pt.len)) return refuse("another patch changed the code at ", at, kSaidPatch);
	}
	// The render size: the player's Render resolution choice, else the HLX preset's ratio, else the title's default.
	uint32_t rr_fixed = 0, rr_percent = 0;
	if (const char* rr = std::getenv("KYTY_RENDER_RESOLUTION"); rr != nullptr && *rr != '\0') {
		const auto c = RenderResolution::Parse(rr);
		if (c.kind == RenderResolution::Kind::Fixed) rr_fixed = static_cast<uint32_t>(c.value);
		if (c.kind == RenderResolution::Kind::Scale) rr_percent = static_cast<uint32_t>(c.value);
	}
	// (title_render_size: the title's dynamic resolution, bounded by the Render resolution rows' backend; nothing here)
	const uint32_t h     = t->title_render_size ? 0 : RenderHeight(*t, std::getenv("KYTY_UPSCALE_PRESET"), rr_fixed, rr_percent);
	const float    scale = t->title_render_size ? 0.0f : ScaleFor(*t, h);
	std::array<uint8_t, 16> load {};
	if (!t->title_render_size && !ScaleLoad(reinterpret_cast<uint64_t>(&g_scale), t->scale_site, t->scale_resume, &load)) {
		return refuse("the scale load cannot reach its resume point");
	}
	// Writes: none above this line.
	g_scale = scale;
	for (size_t i = 0; i < t->sites.size(); i++) {
		text[t->sites[i] + 6] = 0;
		if (!Common::VirtualMemory::FlushInstructionCache(base + t->sites[i], 7)) return false;
	}
	for (size_t i = 0; i < t->patches.size(); i++) {
		const auto& pt = t->patches[i];
		std::memcpy(text + pt.rva, pt.to, pt.len);
		if (!Common::VirtualMemory::FlushInstructionCache(base + pt.rva, pt.len)) return false;
	}
	if (!t->title_render_size) {
		std::memcpy(text + t->scale_site, load.data(), load.size());
		if (!Common::VirtualMemory::FlushInstructionCache(base + t->scale_site, load.size())) return false;
	}
	static Session session {};
	session = {base, t, static_cast<uint32_t>(static_cast<float>(t->output_w) * scale), h,
	           Libs::LibKernel::Memory::KernelGetDirectMemorySize(), CheckStage, TakeBlocksStage,
	           t->title_render_size ? MaxRenderNow : nullptr};
	g_active.store(&session, std::memory_order_release);
	if (t->title_render_size) {
		std::fprintf(stderr,
		             "[pssr-base] installed: %s %s, %zu patch(es), render size: the title's dynamic resolution (the Render "
		             "resolution rows set its bounds), output %ux%u, direct memory %llu MiB; KYTY_NATIVE_PSSR %s\n",
		             t->title_id.c_str(), t->app_ver.c_str(), t->patches.size(), t->output_w, t->output_h,
		             static_cast<unsigned long long>(session.direct_total / kMiB),
		             std::getenv("KYTY_NATIVE_PSSR") != nullptr ? std::getenv("KYTY_NATIVE_PSSR") : "hlx-hdr (implied)");
		return true;
	}
	std::fprintf(stderr,
	             "[pssr-base] installed: %s %s, %zu PSSR-path compares, render %ux%u (scale %.6f) -> %ux%u, direct memory "
	             "%llu MiB; KYTY_NATIVE_PSSR %s\n",
	             t->title_id.c_str(), t->app_ver.c_str(), t->sites.size(), session.render_w, h, static_cast<double>(scale), t->output_w,
	             t->output_h, static_cast<unsigned long long>(session.direct_total / kMiB),
	             std::getenv("KYTY_NATIVE_PSSR") != nullptr ? std::getenv("KYTY_NATIVE_PSSR") : "hlx-hdr (implied)");
	return true;
}

} // namespace Loader::PssrUnlock

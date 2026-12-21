#pragma once
#include "common/file.h"
#include "common/virtualMemory.h"
#include "kernel/memory.h"
#include "loader/elf.h"
#include "loader/gtaLiveRender.h"
#include "loader/gtaPssr.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"

extern "C" {
#include <libavutil/mem.h>
#include <libavutil/sha.h>
}

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace Loader::GtaPssr {

inline bool ExactSelf(const Program& p, const GtaBuild::Build& b) {
	Common::File f(p.file_name, Common::File::Mode::Read);
	if (f.IsInvalid() || f.Size() != b.self_size) return false;
	std::unique_ptr<AVSHA, decltype(&av_free)> hash(av_sha_alloc(), &av_free);
	if (!hash || av_sha_init(hash.get(), 256) != 0) return false;
	std::vector<uint8_t> buf(1u << 20);
	while (f.Remaining()) {
		const auto n   = static_cast<uint32_t>(std::min<uint64_t>(f.Remaining(), buf.size()));
		uint32_t   got = 0;
		f.Read(buf.data(), n, &got);
		if (got != n) return false;
		av_sha_update(hash.get(), buf.data(), got);
	}
	uint8_t digest[32];
	av_sha_final(hash.get(), digest);
	char hex[65];
	for (unsigned i = 0; i < 32; ++i)
		std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
	return !std::strcmp(hex, b.self_sha256);
}

inline Renderer ReadRenderer(uintptr_t base, const GtaBuild::Build& b) {
	auto u32 = [base](uintptr_t off) {
		return __atomic_load_n(reinterpret_cast<const uint32_t*>(base + off), __ATOMIC_RELAXED);
	};
	return {u32(b.soc) & 255,    u32(b.support),   u32(b.mode),      u32(b.render),    u32(b.render + 4),
	        u32(b.post),         u32(b.post + 4),  u32(b.display_w), u32(b.display_h), u32(b.pool)};
}

inline bool CheckStage(Stage stage, uint64_t addr, uint64_t bytes) {
	namespace Mem    = Libs::LibKernel::Memory;
	const auto state = ReadRenderer(active.load()->base, *g_build);
	const auto stats = Mem::GetDebugStats();
	const auto used  = stats.direct_allocated + stats.automatic_allocated + stats.pooled_allocated;
	bool       ok    = !state.soc && stats.direct_total == kBudget && used <= kBudget;
	if (stage == Stage::Shared || stage == Stage::Context) {
		// GTA builds an array of 2 MiB sub-blocks from a single type 11 allocation.
		// It ignores allocation errors, so verify ownership with the kernel too.
		struct {
			int64_t start, end;
			int     type;
		} block {};
		ok = ok && Mem::KernelDirectMemoryQuery(addr, 0, &block, sizeof(block)) == 0 &&
		     block.start == static_cast<int64_t>(addr) &&
		     block.end == static_cast<int64_t>(addr + bytes) && block.type == 11;
	}
	if (stage == Stage::Shared || stage == Stage::Context || stage == Stage::Dispatch)
		ok = ok && state.Ready(Live());
	size_t demoted_bytes = 0;
	{
		static std::mutex                         scratch_mutex;
		static std::pair<uint64_t, uint64_t>      shared_range {};
		static std::pair<uint64_t, uint64_t>      context_range {};
		std::pair<uint64_t, uint64_t>             demote_list[2] {};
		size_t                                    demote_count = 0;
		{
			std::lock_guard lock(scratch_mutex);
			if (ok && stage == Stage::Shared) {
				shared_range = {addr, bytes};
				demote_list[demote_count++] = shared_range;
			} else if (ok && stage == Stage::Context) {
				context_range = {addr, bytes};
				if (shared_range.second != 0) demote_list[demote_count++] = shared_range;
				demote_list[demote_count++] = context_range;
			} else if (stage == Stage::ReleaseContext) {
				context_range = {};
			} else if (stage == Stage::ReleaseShared) {
				shared_range = {};
			}
		}
		if (demote_count != 0) {
			demoted_bytes = Mem::DemoteUnmappedDirectBlocks(demote_list, demote_count);
		}
	}
	constexpr const char* names[] = {"init",     "shared",          "context",
	                                 "dispatch", "release_context", "release_shared"};
	std::fprintf(stderr,
	             "[pssr-base] %s ok=%d soc=%u mask=%x mode=%u render=%ux%u post=%ux%u "
	             "display=%ux%u pool=%llu "
	             "block_MiB=%llu demoted_MiB=%llu used_MiB=%llu direct_MiB=%llu auto_MiB=%llu mapped_MiB=%llu "
	             "budget_MiB=%llu\n",
	             names[static_cast<unsigned>(stage)], ok, state.soc, state.support, state.mode,
	             state.render_w, state.render_h, state.post_w, state.post_h, state.display_w,
	             state.display_h, (unsigned long long)state.pages,
	             (unsigned long long)(bytes >> 20), (unsigned long long)(demoted_bytes >> 20),
	             (unsigned long long)(used >> 20),
	             (unsigned long long)(stats.direct_allocated >> 20),
	             (unsigned long long)(stats.automatic_allocated >> 20),
	             (unsigned long long)(stats.direct_mapped >> 20),
	             (unsigned long long)(stats.direct_total >> 20));
	return ok;
}

inline bool Install(Program* p) {
	const auto eq = [](const char* key, const char* value) {
		const auto* v = std::getenv(key);
		return v && !std::strcmp(v, value);
	};
	if (!std::getenv("KYTY_GTA_PSSR_BASE")) return true;
	const bool  capture = eq("KYTY_GTA_PSSR_BASE", "capture") && eq("KYTY_NATIVE_PSSR", "probe") &&
	                      eq("KYTY_NATIVE_GPU_NULL", "1") && eq("KYTY_NATIVE_GPU_PRIMARY", "0") &&
	                      eq("KYTY_NATIVE_GPU_GEM", "0") && !std::getenv("KYTY_NATIVE_GPU_SHADOW");
	const bool  fsr4 = eq("KYTY_UPSCALER", "hlx_fsr4");
	const bool  dlss = eq("KYTY_UPSCALER", "hlx_dlss_e");
	const bool  native = eq("KYTY_GTA_PSSR_BASE", "hlx-hdr") && eq("KYTY_NATIVE_PSSR", "hlx-hdr") &&
	                     (fsr4 || dlss) && eq("KYTY_NATIVE_GPU_PRIMARY", "1") &&
	                     eq("KYTY_NATIVE_GPU_GEM", "1") && !eq("KYTY_NATIVE_GPU", "0") &&
	                     !std::getenv("KYTY_NATIVE_GPU_NULL");
	// Frame generation stays off unless the separate PSSR FG opt-in also asks for fixed FSR 3 2x on the native route.
	const bool live = native && eq("KYTY_PSSR_LIVE", "1") && !std::getenv("KYTY_HLX_SOCKET") &&
	                  !std::getenv("KYTY_PSSR_AUTO_EXPOSURE") && !std::getenv("KYTY_UPSCALE_OUTPUT") &&
	                  !std::getenv("KYTY_GTA_LIVE_SCALE_TEST") && !std::getenv("KYTY_GTA_LIVE_SCALE_PROBE");
	if (eq("KYTY_PSSR_LIVE", "1") && !live) return false;
	// (2026-12-21: MAKO FG, 2x or dynamic, and LSFG take the route's guides as FSR 3 does: nativeUpscaler PssrRouteFg)
	const bool  fg_route = eq("KYTY_FRAMEGEN", "fsr3") || eq("KYTY_FRAMEGEN", "mako") || eq("KYTY_FRAMEGEN", "mako_dynamic") ||
	                      eq("KYTY_FRAMEGEN", "lsfg");
	const bool  framegen = eq("KYTY_FRAMEGEN", "off") || (native && fg_route && eq("KYTY_PSSR_FRAMEGEN", "1"));
	std::string title, version;
	const GtaBuild::Build* build = nullptr;
	if ((!capture && !native) || Enabled() || !p || !p->elf || p->elf->IsShared() ||
	    p->file_name.filename() != "eboot.bin" || SystemContentIsTrinityMode() ||
	    !SystemContentParamSfoGetString("TITLE_ID", &title) || !SystemContentParamSfoGetString("APP_VER", &version) ||
	    (build = GtaBuild::Find(title, version)) == nullptr || p->mapped_size < build->mapped_min ||
	    !eq("KYTY_UPSCALE_PRESET", "performance") ||
	    !framegen || std::getenv("KYTY_UPSCALE_OUTPUT") ||
	    eq("KYTY_GTA_LIVE_RENDER", "1") ||
	    Libs::LibKernel::Memory::KernelGetDirectMemorySize() != kBudget || !ExactSelf(*p, *build))
		return false;

	const auto base = p->base_vaddr;
	auto*      text = reinterpret_cast<uint8_t*>(base);
	for (auto off: build->checks)
		if (!Matches(text + off, off, build->soc)) return false;
	// Compare each affected loaded range with the file-backed code before any
	// writes. Reject conflicting graphics mods, including a changed pool.
	const auto* ph = p->elf->GetPhdr();
	if (!ph || ph->p_type != PT_LOAD || ph->p_vaddr || !(ph->p_flags & PF_X) ||
	    ph->p_filesz != build->text_filesz)
		return false;
	for (auto off: build->intact) {
		uint8_t original[18];
		p->elf->LoadSegment(reinterpret_cast<uint64_t>(original), ph->p_offset + off,
		                    sizeof(original));
		if (std::memcmp(text + off, original, sizeof(original))) return false;
	}
	// Installation precedes guest execution. Abort launch on any failed flush.
	for (auto off: build->checks) {
		text[off + 6] = 0;
		if (!Common::VirtualMemory::FlushInstructionCache(base + off, 7)) return false;
	}
	const auto size_load = ScaleLoad();
	const auto bytes = live ? size_load.size() : kPin.size();
	std::memcpy(text + build->size, live ? size_load.data() : kPin.data(), bytes);
	if (!Common::VirtualMemory::FlushInstructionCache(base + build->size, bytes)) return false;
	static const Session session {base, live, CheckStage};
	g_build = build;
	active.store(&session, std::memory_order_release);
	std::fprintf(stderr, "[pssr-base] %s %s exact SELF %s, %zu reconstruction sites, %s\n", build->title, build->version,
	             build->self_sha256, build->checks.size(),
	             native ? (dlss ? "HLX HDR (hlx_dlss_e)" : "HLX HDR (hlx_fsr4)") : "capture only");
	return true;
}

} // namespace Loader::GtaPssr

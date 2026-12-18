#pragma once
// Base-mode PSSR (psml mfsr2) unlocks for titles other than GTA VI, whose own stays in gtaPssrInstall.h. Opt-in:
// KYTY_PSSR_UNLOCK=1 together with KYTY_NATIVE_PSSR=hlx-hdr. A title caches "this is a PS5 Pro" in one byte and tests
// it with `cmp byte [rip+disp32], imm8` wherever it chooses Pro behaviour. For one exact executable, the comparisons
// that gate its PSSR startup get the opposite immediate, so that path runs on the base SoC (and Kyty's PSML HLE
// answers it) while every other Pro choice keeps the base behaviour. The reported SoC is never changed. Publishes the
// session GtaPssr defines (live = false: no live render switching), so the PSML HLE and the native bridge serve it.
// Sites come from static analysis (handoffs/dec17-pssr-all-games); each is verified byte for byte before any write.
#include "common/file.h"
#include "common/virtualMemory.h"
#include "kernel/memory.h"
#include "loader/elf.h"
#include "loader/gtaPssr.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"

extern "C" {
#include <libavutil/mem.h>
#include <libavutil/sha.h>
}

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Loader::BasePssr {

using GtaPssr::Session;
using GtaPssr::Stage;

// `cmp byte [rip+disp32], from` at `rva`, whose operand is the byte at `flag` (0: the title's Pro flag), becomes
// `cmp ..., to`.
struct Site {
	uint32_t rva;
	uint8_t  from;
	uint8_t  to;
	uint32_t flag = 0;
};

// A byte the diagnostic watch logs whenever it changes (first two minutes of the session).
struct Watch {
	uint32_t    rva;
	const char* name;
};

struct Unlock {
	const char*           title;
	const char*           version;
	uint64_t              self_size;
	const char*           self_sha256;
	uint32_t              pro_flag; // the cached Pro byte the sites compare
	std::span<const Site> sites;
	const char*           what;
	std::span<const Watch> watch;
};

// Marvel's Wolverine 01.001.005. KernelGetOperationMode == 3 sets the flag at 0xad13be5 (startup 0x39dc500). The
// PSSR startup 0x3ec4100 needs it set (0x3ec4125) and picks the 3840x2160 PSML sizes with it (0x3ec417c, else
// 3328x1872, which the HLE refuses). Its pass 0x3ec4720 runs once that startup succeeded.
// Run 2 (watch): a boot-time byte 0xbeab174 becomes 1 on the base SoC about 3 s in, and the startup also needs it 0
// (0x3ec4132); the renderer tests it as "Pro flag set and this clear" throughout, so only the startup's test flips.
inline constexpr Site kWolverine[] = {{0x3ec4125, 1, 0}, {0x3ec417c, 0, 1}, {0x3ec4132, 0, 1, 0xbeab174}};
// The startup's gates: 0xbeab174 (above) and 0xbdfa6e0 (set once its CreateContext succeeds, must be 0).
inline constexpr Watch kWolverineWatch[] = {
    {0xad13be4, "mode_aux"}, {0xad13be5, "pro"}, {0xbeab174, "gate_b"}, {0xbdfa6e0, "pssr_ready"}};

inline constexpr Unlock kUnlocks[] = {
    {"PPSA03671", "01.001.005", 192387322, "3f15c99ec93aaf827b2d0338ee730400be12ebc7c20ebfe76773597d015f5497", 0xad13be5,
     kWolverine, "PSSR startup", kWolverineWatch},
};

inline bool ExactFile(const Program& p, uint64_t size, const char* sha256) {
	Common::File f(p.file_name, Common::File::Mode::Read);
	if (f.IsInvalid() || f.Size() != size) return false;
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
	return std::strcmp(hex, sha256) == 0;
}

inline bool Matches(const uint8_t* p, const Site& site, uint32_t pro_flag) {
	int32_t disp;
	std::memcpy(&disp, p + 2, sizeof(disp));
	const uint32_t flag = site.flag != 0 ? site.flag : pro_flag;
	return p[0] == 0x80 && p[1] == 0x3d && p[6] == site.from && int64_t(site.rva) + 7 + disp == int64_t(flag);
}

// The PSML scratch the title allocates must be its own type-11 direct memory (as for GTA VI); the HLE does not read
// it, so it is demoted rather than kept resident (gtaPssrInstall.h, "304 MiB of pinned, unmapped PSML scratch").
inline bool CheckStage(Stage stage, uint64_t addr, uint64_t bytes) {
	namespace Mem = Libs::LibKernel::Memory;
	bool ok       = true;
	if (stage == Stage::Shared || stage == Stage::Context) {
		struct {
			int64_t start, end;
			int     type;
		} block {};
		ok = Mem::KernelDirectMemoryQuery(static_cast<int64_t>(addr), 0, &block, sizeof(block)) == 0 &&
		     block.start == static_cast<int64_t>(addr) && block.end == static_cast<int64_t>(addr + bytes) && block.type == 11;
	}
	size_t demoted = 0;
	{
		static std::mutex                    m;
		static std::pair<uint64_t, uint64_t> shared {}, context {};
		std::pair<uint64_t, uint64_t>        list[2] {};
		size_t                               n = 0;
		{
			std::lock_guard lock(m);
			if (ok && stage == Stage::Shared) {
				shared    = {addr, bytes};
				list[n++] = shared;
			} else if (ok && stage == Stage::Context) {
				context = {addr, bytes};
				if (shared.second != 0) list[n++] = shared;
				list[n++] = context;
			} else if (stage == Stage::ReleaseContext) {
				context = {};
			} else if (stage == Stage::ReleaseShared) {
				shared = {};
			}
		}
		if (n != 0) demoted = Mem::DemoteUnmappedDirectBlocks(list, n);
	}
	constexpr const char* names[] = {"init", "shared", "context", "dispatch", "release_context", "release_shared"};
	if (stage != Stage::Dispatch) {
		std::fprintf(stderr, "[pssr-unlock] %s ok=%d block_MiB=%llu demoted_MiB=%llu\n", names[static_cast<unsigned>(stage)],
		             ok ? 1 : 0, static_cast<unsigned long long>(bytes >> 20u), static_cast<unsigned long long>(demoted >> 20u));
	}
	return ok;
}

// Before guest entry, after game patches. Every check comes before the first write, so a refusal leaves the title as
// it was: it is logged and the launch goes on without the unlock. false only if an instruction-cache flush fails
// after writing (the launch stops then, as GtaPssr's does, rather than run half-patched).
inline bool Install(Program* p) {
	const auto eq = [](const char* key, const char* value) {
		const auto* v = std::getenv(key);
		return v && !std::strcmp(v, value);
	};
	if (!eq("KYTY_PSSR_UNLOCK", "1") || GtaPssr::Enabled()) return true;
	std::string title, version;
	if (!p || !p->elf || p->elf->IsShared() || p->file_name.filename() != "eboot.bin" || SystemContentIsTrinityMode() ||
	    !SystemContentParamSfoGetString("TITLE_ID", &title) || !SystemContentParamSfoGetString("APP_VER", &version))
		return true;
	const Unlock* unlock = nullptr;
	for (const auto& u: kUnlocks) {
		if (title == u.title && version == u.version) unlock = &u;
	}
	if (unlock == nullptr) {
		std::fprintf(stderr, "[pssr-unlock] no PSSR unlock for %s %s\n", title.c_str(), version.c_str());
		return true;
	}
	const bool native = eq("KYTY_NATIVE_PSSR", "hlx-hdr") && eq("KYTY_NATIVE_GPU_PRIMARY", "1") && eq("KYTY_NATIVE_GPU_GEM", "1") &&
	                    !eq("KYTY_NATIVE_GPU", "0") && !std::getenv("KYTY_NATIVE_GPU_NULL") &&
	                    (eq("KYTY_UPSCALER", "hlx_dlss_e") || eq("KYTY_UPSCALER", "hlx_fsr4"));
	if (!native) {
		std::fprintf(stderr, "[pssr-unlock] %s: needs KYTY_NATIVE_PSSR=hlx-hdr, the native GPU path and an HLX upscaler\n",
		             unlock->title);
		return true;
	}
	if (!ExactFile(*p, unlock->self_size, unlock->self_sha256)) {
		std::fprintf(stderr, "[pssr-unlock] %s %s: not the analysed executable (size/SHA-256), not unlocked\n", unlock->title,
		             unlock->version);
		return true;
	}
	const auto base = p->base_vaddr;
	auto*      text = reinterpret_cast<uint8_t*>(base);
	for (const auto& site: unlock->sites) {
		if (!Matches(text + site.rva, site, unlock->pro_flag)) {
			std::fprintf(stderr, "[pssr-unlock] %s: site 0x%x is not the expected comparison (a game patch there?), not unlocked\n",
			             unlock->title, site.rva);
			return true;
		}
	}
	for (const auto& site: unlock->sites) {
		text[site.rva + 6] = site.to;
		if (!Common::VirtualMemory::FlushInstructionCache(base + site.rva, 7)) return false;
	}
	// Diagnostic, read only: log the gate bytes whenever they change, so a run shows which one keeps PSSR off.
	if (!unlock->watch.empty()) {
		std::thread([base, watch = unlock->watch] {
			std::vector<int> last(watch.size(), -1);
			for (int t = 0; t < 1200; t++) {
				for (size_t i = 0; i < watch.size(); i++) {
					const int v = __atomic_load_n(reinterpret_cast<const uint8_t*>(base + watch[i].rva), __ATOMIC_RELAXED);
					if (v != last[i]) {
						std::fprintf(stderr, "[pssr-unlock] t=%.1fs %s (0x%x) = %d\n", t * 0.1, watch[i].name, watch[i].rva, v);
						last[i] = v;
					}
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(100));
			}
		}).detach();
	}
	static const Session session {base, false, CheckStage};
	GtaPssr::active.store(&session, std::memory_order_release);
	std::fprintf(stderr, "[pssr-unlock] %s %s exact SELF %.12s: %zu %s comparisons (Pro flag 0x%x) unlocked\n",
	             unlock->title, unlock->version, unlock->self_sha256, unlock->sites.size(), unlock->what, unlock->pro_flag);
	return true;
}

} // namespace Loader::BasePssr

// SPDX-License-Identifier: GPL-2.0-only
#include "graphics/native_gpu/nativeShaderPatches.h"

#include "common/virtualMemory.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/native_gpu/gemBacking.h"
#include "graphics/native_gpu/shaderNativePatcher.h"
#include "graphics/native_gpu/shaderScan.h"
#include "graphics/shader/shader.h"
#include "kernel/memory.h"

#include <sys/uio.h>
#include <unistd.h>

#include <bit>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Libs::Graphics::NativeGpu {
#if KYTY_GEM_BACKING_SUPPORTED
namespace {
// Patched shaders go into one arena that the GPU reaches from the title's first shader on: a userptr mapping made
// when a shader is created is not there yet for a KFD queue's dispatch (its pages are bound by the next CS job that
// lists it, and the KFD queue has none: VM fault on the first instruction fetch, VMID 8). The arena is an always-valid
// buffer (GemBacking::BindOwnBuffer), resident without being listed.
// KYTY_NATIVE_GPU_SHADER_ARENA_MIB sizes it (default 32, 0 = a mapping per shader as before).
struct ShaderArena {
	uint64_t base = 0, size = 0, used = 0;
};
ShaderArena& Arena() {
	static ShaderArena arena;
	return arena;
}
void ArenaInit(GemBacking* gem) {
	uint64_t mib = 32;
	if (const char* v = std::getenv("KYTY_NATIVE_GPU_SHADER_ARENA_MIB"); v != nullptr && v[0] != '\0') mib = std::strtoull(v, nullptr, 0);
	if (mib == 0 || mib > 512) return;
	const uint64_t size = mib << 20u;
	uint32_t refused = 0;
	for (uint64_t candidate = 0x000000FD00000000ULL; candidate >= 0x000000FC00000000ULL; candidate -= 0x20000000ULL) {
		if (!Common::VirtualMemory::AllocFixed(candidate, size, Common::VirtualMemory::Mode::ReadWrite)) {
			refused++;
			continue;
		}
		// A buffer of its own, resident at once; a userptr range (bound by the next CS job that lists it) only where
		// blocks are not always-valid buffers.
		const bool own = gem->BindOwnBuffer(candidate, size);
		std::memset(reinterpret_cast<void*>(candidate), 0, size);
		if (!own && !gem->BindExternal(candidate, size, false)) {
			gem->UnbindExternal(candidate, size);
			Common::VirtualMemory::Free(candidate, size);
			refused = 1000;
			break;
		}
		Arena().base = candidate;
		Arena().size = size;
		std::fprintf(stderr, "native shader: patched shaders go to an arena at %p, %llu MiB, %s (KYTY_NATIVE_GPU_SHADER_ARENA_MIB)\n",
		             reinterpret_cast<void*>(candidate), static_cast<unsigned long long>(mib), own ? "a buffer of its own" : "a userptr range");
		return;
	}
	std::fprintf(stderr, "native shader: no arena for patched shaders, each gets its own mapping (%u)\n", refused);
}
// Patched copy -> the code hash of the title's shader it was made from (NativePatchedShaderHash). One original per
// copy is enough: copies are shared only by originals with the same code.
std::mutex                             g_original_mutex;
std::unordered_map<uint64_t, uint64_t> g_original_hash;
// FNV-1a 64 over the first 64 dwords at `code` (nativeUpscaler.cpp CodeHash64, nativePassCapture.cpp CodeHash): from
// the copy already made of the shader where it is that long, else read past its end as those do; 0 when unreadable.
uint64_t OriginalHash(uint64_t code, const std::vector<uint32_t>& original) {
	uint32_t w[64] {};
	if (original.size() >= 64) {
		std::memcpy(w, original.data(), sizeof(w));
	} else {
		iovec local {w, sizeof(w)}, remote {reinterpret_cast<void*>(code), sizeof(w)};
		if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != static_cast<ssize_t>(sizeof(w))) return 0;
	}
	uint64_t h = 0xcbf29ce484222325ull;
	for (uint32_t x: w) h = (h ^ x) * 0x100000001b3ull;
	return h;
}
void NoteOriginal(uint64_t copy, uint64_t code, const std::vector<uint32_t>& original) {
	std::lock_guard lock(g_original_mutex);
	if (!g_original_hash.contains(copy)) g_original_hash.emplace(copy, OriginalHash(code, original));
}
uint32_t PopsSleepCycles() {
	static const uint32_t cycles = [] {
		const char* value = std::getenv("KYTY_NATIVE_GPU_POPS_SLEEP");
		if (value == nullptr || *value < '0' || *value > '9') return 0u;
		char* end = nullptr;
		const auto n = std::strtoul(value, &end, 10);
		return *end == '\0' && n <= 0xffff ? static_cast<uint32_t>(n) : 0u;
	}();
	return cycles;
}
} // namespace
#endif
bool NativePatchedShaderHash(uint64_t address, uint64_t* hash) {
#if KYTY_GEM_BACKING_SUPPORTED
	if (address < 0x000000FC00000000ULL || address >= 0x0000010000000000ULL) return false; // (none outside: cheap per dispatch)
	std::lock_guard lock(g_original_mutex);
	if (auto it = g_original_hash.find(address); it != g_original_hash.end()) {
		*hash = it->second;
		return true;
	}
#else
	(void)address;
	(void)hash;
#endif
	return false;
}
bool PrepareNativeShader(Shader* shader, uint32_t* patched_size) {
	if (patched_size) *patched_size = 0;
#if KYTY_GEM_BACKING_SUPPORTED
	static const bool log_success = [] { const char* v = std::getenv("KYTY_LOG_NATIVE_SHADER_PATCH"); return v && v[0] == '1'; }();
	const char* primary = std::getenv("KYTY_NATIVE_GPU_PRIMARY");
	const char* control = std::getenv("KYTY_NATIVE_GPU_INTEGER_PATCH");
	// Explicit 1 forces the shader patch. Auto falls back unless every submission path has kernel support.
	const bool integer_on = control && control[0] == '1';
	if (!primary || primary[0] != '1' || !shader || !shader->code) return true;
	auto* gem = Libs::LibKernel::Memory::GetGemBacking();
	const char* align = std::getenv("KYTY_NATIVE_GPU_ATOMIC_ALIGN");
	const bool align_on = (align != nullptr && std::strcmp(align, "1") == 0) ||
	                      (KernelDwordAlignmentWanted() && gem != nullptr && !gem->KernelDwordAlignmentActive());
	const uint32_t pops_sleep = static_cast<Prospero::ShaderBinaryType>(shader->type) == Prospero::ShaderBinaryType::kPs
	                                ? PopsSleepCycles() : 0;
	if (!integer_on && !align_on && pops_sleep == 0) return true;
	if (!gem || !shader || !shader->code || !shader->shader_size || (shader->shader_size & 3))
		return true;
	// AGC shader_size includes the embedded constants and program trailer.
	// Do not read beyond that declared blob when retaining a relocated copy.
	const uint64_t original_bytes = shader->shader_size;
	if (original_bytes > 4 * 1024 * 1024) return true;
	const auto*           src = reinterpret_cast<const volatile uint32_t*>(shader->code);
	std::vector<uint32_t> original(original_bytes / 4);
	for (size_t i = 0; i < original.size(); ++i)
		original[i] = src[i];
	ShaderScanOptions options;
	options.known_dwords = options.max_dwords = static_cast<uint32_t>(original.size());
	const auto scan                           = ScanShader(original, options);
	bool       needs_patch                    = false;
	for (const auto& finding: scan.findings) {
		if (!integer_on) break;
		needs_patch |= (finding.kind == ScanKind::DotOther || finding.kind == ScanKind::Dot2c) &&
		               (finding.enc == ScanEnc::VOP2 || finding.enc == ScanEnc::VOP3P);
	}
	for (const auto& finding: scan.findings)
		needs_patch |= integer_on && finding.kind == ScanKind::UnknownOpcode && finding.enc == ScanEnc::GLOBAL &&
		               (finding.op == 0x16 || finding.op == 0x17);
	for (const auto& finding: scan.findings)
		needs_patch |= integer_on && finding.kind == ScanKind::UnknownOpcode &&
		               (finding.enc == ScanEnc::MUBUF || finding.enc == ScanEnc::GLOBAL) &&
		               finding.op == 0x34;
	bool needs_scratch = needs_patch;
	for (const auto& finding: scan.findings)
		needs_patch |= integer_on && finding.kind == ScanKind::UnknownOpcode && finding.enc == ScanEnc::VOP3 &&
		               finding.op == 0x182;
	const bool other_patch = needs_patch;
	uint32_t   align_sites = 0;
	for (uint32_t dw = 0; align_on && dw + 1 < original.size(); ++dw)
		align_sites += scan.IsStart(dw) && IsAlignableBufferAtomic(original[dw], original[dw + 1]) ? 1u : 0u;
	needs_scratch |= align_sites != 0;
	const uint32_t kinds = (other_patch ? kNativePatchLowerings : 0u) | (align_sites != 0 ? kNativePatchAtomicAlign : 0u);
	{
		static std::atomic<uint32_t> calls {0}, with_sites {0};
		const uint32_t n = calls.fetch_add(1) + 1, m = with_sites.fetch_add(align_sites != 0 ? 1u : 0u) + (align_sites != 0 ? 1u : 0u);
		if (n <= 4 || (n & (n - 1)) == 0 || (align_sites != 0 && m <= 16))
			std::fprintf(stderr, "native shader: prepare #%u type %u %p +0x%x: scan %s%s, %zu findings, %u alignable atomics (%u shaders so far)\n", n,
			             static_cast<unsigned>(shader->type), const_cast<const void*>(shader->code), static_cast<unsigned>(original_bytes),
			             scan.decode_error ? "decode error" : "ok", scan.truncated ? " truncated" : "", scan.findings.size(), align_sites, m);
	}
    // Explicitly opt-in A/B experiment. The PS5's adjustment flag is not
    // implemented by gfx1013's public ISA. Ordinary sampling preserves the
    // operands and instruction length but is not a proven equivalent.
    const char* sample_control = std::getenv("KYTY_NATIVE_GPU_SAMPLE_ADJUST_EXPERIMENT");
    const bool sample_on = sample_control && sample_control[0]=='1';
    std::vector<uint32_t> sample_sites;
    if(sample_on) {
        for(uint32_t dw=0;dw<original.size();++dw) {
            if(!scan.IsStart(dw)) continue;
            const uint32_t w=original[dw];
            if((w>>26)!=0x3cu) continue;
            const uint32_t op=((w>>18)&0x7fu)|((w&1u)<<7u);
            if(op==0xa0u || op==0xa5u) sample_sites.push_back(dw);
        }
    }
	// A POPS_PACKER write precedes s_sleep 0 and a read of the exiting wave ID. Limit matches to
	// decoded pixel shader instructions and keep the original code and HLX identity intact.
	std::vector<uint32_t> pops_sites;
	for (uint32_t dw = 8; pops_sleep != 0 && dw + 1 < original.size(); ++dw) {
		const uint32_t next = original[dw + 1];
		if (!scan.IsStart(dw) || !scan.IsStart(dw + 1) || original[dw] != 0xbf8e0000u ||
		    (next >> 30u) != 2u || ((next & 0xffu) != 0xefu && ((next >> 8u) & 0xffu) != 0xefu)) continue;
		for (uint32_t prev = dw - 8; prev < dw; ++prev) {
			if (scan.IsStart(prev) && (original[prev] & 0xff80ffffu) == 0xb9801019u) {
				pops_sites.push_back(dw);
				break;
			}
		}
	}
	if (!needs_patch && sample_sites.empty() && align_sites == 0 && pops_sites.empty()) return true;

	auto refuse = [&](const char* why) {
		std::fprintf(stderr, "native shader: instruction patch refused for %p: %s\n",
		             const_cast<const void*>(shader->code), why);
		// KYTY_NATIVE_GPU_DUMP_REFUSED=DIR (diagnostic): the refused shader's code as DIR/<address>-<type>.bin.
		if (static const char* dir = std::getenv("KYTY_NATIVE_GPU_DUMP_REFUSED"); dir != nullptr && dir[0] != '\0') {
			char path[512];
			std::snprintf(path, sizeof(path), "%s/%llx-%u.bin", dir,
			              static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(shader->code)), static_cast<unsigned>(shader->type));
			if (std::FILE* f = std::fopen(path, "wb"); f != nullptr) {
				std::fwrite(original.data(), 4, original.size(), f);
				std::fclose(f);
			}
		}
		return !other_patch;
	};
	if (scan.decode_error || scan.truncated || scan.Count(ScanKind::PcRelOutside) ||
	    scan.Count(ScanKind::IndirectBranch) || scan.Count(ScanKind::BranchOutOfRange) ||
	    scan.Count(ScanKind::OverlapDecode))
		return refuse("incomplete or non-local control flow");

	uint32_t   rsrc_offset = 0, wave = 64;
	const auto type = static_cast<Prospero::ShaderBinaryType>(shader->type);
	switch (type) {
		case Prospero::ShaderBinaryType::kCs:
			if (!shader->specials) return refuse("missing compute dispatch metadata");
			rsrc_offset = Pm4::COMPUTE_PGM_RSRC1;
			wave        = Pm4::ComputeWaveSize(shader->specials->dispatch_modifier);
			break;
		case Prospero::ShaderBinaryType::kPs: {
			rsrc_offset = Pm4::SPI_SHADER_PGM_RSRC1_PS;
			bool found  = false;
			for (uint32_t i = 0; shader->cx_registers && i < shader->num_cx_registers; ++i)
				if (shader->cx_registers[i].offset == Pm4::SPI_PS_IN_CONTROL) {
					wave  = (shader->cx_registers[i].value & 0x8000u) ? 32 : 64;
					found = true;
				}
			if (!found) return refuse("missing pixel wave-size metadata");
			break;
		}
		case Prospero::ShaderBinaryType::kGs:
		case Prospero::ShaderBinaryType::kHs:
			if (!shader->specials) return refuse("missing graphics wave-size metadata");
			rsrc_offset = type == Prospero::ShaderBinaryType::kGs ? Pm4::SPI_SHADER_PGM_RSRC1_GS
			                                                      : Pm4::SPI_SHADER_PGM_RSRC1_HS;
			wave        = (shader->specials->vgt_shader_stages_en.value &
			               (1u << (type == Prospero::ShaderBinaryType::kGs ? 22 : 21)))
			                  ? 32
			                  : 64;
			break;
		default: return refuse("split/fetch shader requires a whole-program patch");
	}
	ShaderRegister* resource = nullptr;
	for (uint32_t i = 0; shader->sh_registers && i < shader->num_sh_registers; ++i)
		if (shader->sh_registers[i].offset == rsrc_offset) resource = &shader->sh_registers[i];
	if (!resource) return refuse("missing VGPR resource register");
	// Appending private scratch VGPRs must not reuse shared VGPR indices.
	const uint32_t shared_offset =
	    type == Prospero::ShaderBinaryType::kCs ? Pm4::COMPUTE_PGM_RSRC3 : rsrc_offset + 1;
	const uint32_t shared_shift = type == Prospero::ShaderBinaryType::kCs ? 0 : 28;
	for (uint32_t i = 0; i < shader->num_sh_registers; ++i)
		if (needs_scratch && shader->sh_registers[i].offset == shared_offset &&
		    ((shader->sh_registers[i].value >> shared_shift) & 15u) != 0)
			return refuse("shared VGPR allocation requires whole-program register planning");
	const auto plan = PlanNativeVgprs(resource->value, wave, 0);
	if (!plan) return refuse("no free VGPRs");

	using Key = std::pair<uint64_t, uint32_t>;
	struct Allocation {
		uint64_t address;
		uint32_t size;
		uint32_t sites;
		uint32_t scratch;
	};
	// Never evict code while a submitted IB can still refer to it. Kernel/OS
	// process teardown owns these mappings; no static destructor unmaps them.
	static std::mutex                mutex;
	static std::multimap<Key, Allocation> cache;
	static uint64_t                  retained = 0;
	constexpr uint64_t               limit    = 128 * 1024 * 1024;
	std::lock_guard                  lock(mutex);
	{
		ShaderPatchResult patched;
        if(kinds != 0) {
            patched=PatchNativeInstructions(original,plan->original_count,kinds);
        } else {
            patched.code=original;
        }
        if(!patched.unsupported_sites && !patched.decode_error) {
			for (const uint32_t dw: pops_sites) {
				if (patched.code[dw] != original[dw]) continue;
				patched.code[dw] |= pops_sleep;
				++patched.patched_sites;
			}
			if (!pops_sites.empty()) {
				static std::atomic<uint32_t> logged {0};
				if (logged.fetch_add(1) < 16)
					std::fprintf(stderr, "native shader: POPS sleep %u for %zu wait loops at %p\n",
					             pops_sleep, pops_sites.size(), const_cast<const void*>(shader->code));
			}
            for(uint32_t dw:sample_sites) {
                // Integer/float lowerings keep original offsets. Verify the
                // actual opcode at each site before changing its high bit.
                if(patched.code[dw]!=original[dw]) continue;
                patched.code[dw]&=~1u;
                ++patched.patched_sites;
            }
            if(log_success && !sample_sites.empty())
                std::fprintf(stderr,"NATIVE_SAMPLE_EXPERIMENT code=%p candidates=%zu\n",
                  const_cast<const void*>(shader->code),sample_sites.size());
        }
		if (patched.unsupported_sites || patched.decode_error)
			return refuse("unsupported operand form, control flow or register allocation");
		if (!patched.patched_sites ||
		    !PlanNativeVgprs(resource->value, wave, patched.scratch_vgprs))
			return refuse("no replacement or insufficient private VGPRs");
		const uint64_t payload = uint64_t(patched.code.size()) * 4;
        uint64_t hash = 14695981039346656037ull;
        for(uint32_t w:patched.code) { hash ^= w; hash *= 1099511628211ull; }
        Key key{hash,patched.scratch_vgprs};
        const auto [first,last]=cache.equal_range(key);
        for(auto it=first;it!=last;++it) {
            const auto& entry=it->second;
            if(entry.size==payload && std::memcmp(reinterpret_cast<const void*>(entry.address),patched.code.data(),payload)==0) {
                NoteOriginal(entry.address, reinterpret_cast<uint64_t>(shader->code), original);
                shader->code=reinterpret_cast<const void*>(entry.address);
                if(patched_size) *patched_size=entry.size;
                resource->value=PlanNativeVgprs(resource->value,wave,entry.scratch)->resource1;
                return true;
            }
        }
        const uint64_t bytes=(payload+4095)&~uint64_t(4095);
		if (bytes > limit - retained)
			return refuse("shader cache budget exhausted");
		// The new VirtualMemory API only maps fixed addresses. Reserve a low, GPU-addressable
		// host VA without replacing another mapping; keep allocations until process teardown.
		// The 64 KiB stepping also prevents a failed attempt from reusing an old shader address.
		static std::atomic<uint64_t> next_shader_va {0x000000FF00000000ULL};
		constexpr uint64_t kVaFloor = 0x000000FC00000000ULL;
		const uint64_t step = (bytes + 65535) & ~uint64_t(65535);
		uint64_t address = 0;
		bool     in_arena = false;
		// Lazily initialize the always-valid shader arena only when a title actually patches a shader,
		// so titles with zero patched shaders (e.g. ASTRO BOT) do not pin 32 MiB of GTT/RAM up front.
		{
			static std::once_flag arena_once;
			std::call_once(arena_once, [gem] { ArenaInit(gem); });
		}
		if (ShaderArena& arena = Arena(); arena.base != 0 && bytes <= arena.size - arena.used) {
			address    = arena.base + arena.used;
			arena.used += bytes;
			in_arena   = true;
			// Usage at each doubling from 1 MiB, so a session's log gives the arena size a title needs.
			if (const uint64_t before = arena.used - bytes; (arena.used >> 20u) != 0 && std::bit_width(arena.used >> 20u) != std::bit_width(before >> 20u)) {
				std::fprintf(stderr, "native shader: arena %llu of %llu MiB used, %zu patched shaders\n", static_cast<unsigned long long>(arena.used >> 20u),
				             static_cast<unsigned long long>(arena.size >> 20u), cache.size() + 1);
			}
			std::memcpy(reinterpret_cast<void*>(address), patched.code.data(), patched.code.size() * 4);
			std::atomic_thread_fence(std::memory_order_seq_cst);
		}
		if (!in_arena && Arena().base != 0) {
			static std::atomic<uint32_t> overflow {0};
			if (const uint32_t n = overflow.fetch_add(1) + 1; (n & (n - 1)) == 0) {
				std::fprintf(stderr, "native shader: ARENA FULL (%llu MiB): %u patched shader(s) get a mapping of their own, which a KFD queue's dispatch may not see yet; raise KYTY_NATIVE_GPU_SHADER_ARENA_MIB\n",
				             static_cast<unsigned long long>(Arena().size >> 20u), n);
			}
		}
		for (int attempt = 0; !in_arena && attempt < 256; ++attempt) {
			const uint64_t top = next_shader_va.fetch_sub(step, std::memory_order_relaxed);
			if (top < step || top - step < kVaFloor) break;
			const uint64_t candidate = top - step;
			if (Common::VirtualMemory::AllocFixed(candidate, bytes, Common::VirtualMemory::Mode::ReadWrite)) {
				address = candidate;
				break;
			}
		}
		if (!address) return refuse("host allocation failed");
		if (!in_arena) std::memcpy(reinterpret_cast<void*>(address), patched.code.data(), patched.code.size() * 4);
		if (!in_arena && (!Common::VirtualMemory::Protect(address, bytes, Common::VirtualMemory::Mode::Read) ||
		    !gem->BindExternal(address, bytes, false))) {
			gem->UnbindExternal(address, bytes);
			Common::VirtualMemory::Free(address, bytes);
			return refuse("GPU shader mapping failed");
		}
		auto it=cache.emplace(key,Allocation{address,static_cast<uint32_t>(payload),patched.patched_sites,patched.scratch_vgprs});
        retained += bytes;
        if(log_success && cache.size()%1000==0) std::fprintf(stderr,"NATIVE_SHADER_CACHE entries=%zu retained_MiB=%.2f\n",cache.size(),double(retained)/1048576.0);
		if (align_sites != 0) {
			static std::atomic<uint32_t> logged {0};
			if (logged.fetch_add(1) < 64)
				std::fprintf(stderr, "native shader: %u buffer atomic(s) get an aligned offset, type %u, wave%u, %p -> %p\n", align_sites,
				             static_cast<unsigned>(shader->type), wave, const_cast<const void*>(shader->code), reinterpret_cast<void*>(address));
		}
		if (log_success) std::fprintf(stderr,
		             "native shader: lowered %u instruction site(s), wave%u, VGPRs %u -> "
		             "%u, %p -> %p\n",
		             patched.patched_sites, wave, plan->original_count,
		             plan->original_count + patched.scratch_vgprs,
		             const_cast<const void*>(shader->code), reinterpret_cast<void*>(address));
    NoteOriginal(it->second.address, reinterpret_cast<uint64_t>(shader->code), original);
    shader->code=reinterpret_cast<const void*>(it->second.address);
    if(patched_size) *patched_size=it->second.size;
    resource->value=PlanNativeVgprs(resource->value,wave,it->second.scratch)->resource1;
    }
#endif
	return true;
}
} // namespace Libs::Graphics::NativeGpu

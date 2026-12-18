#include "loader/graphicsSettings.h"
#include "loader/gtaRenderScaleProbe.h"

#include "common/file.h"
#include "common/stringUtils.h"
#include "common/virtualMemory.h"
#include "kernel/memory.h"
#include "loader/elf.h"
#include "loader/gamePatch.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <nlohmann/json.hpp>
#include <sstream>
#include <system_error>
#include <unordered_map>
#include <utility>

#if defined(__linux__)
#include <unistd.h>
#endif

namespace Loader::GraphicsSettings {

namespace {

using Json = nlohmann::json;

enum class GameId : uint8_t {
	None,
	GtaVi,
	Yotei,
	DemonsSouls,
	AstroBot,
	Wolverine,
};

struct CodePatch {
	uint64_t             rva = 0;
	std::vector<uint8_t> expected;
	std::vector<uint8_t> patched;
};

struct ByteSig {
	uint64_t             rva = 0;
	std::vector<uint8_t> bytes;
};

struct RuntimeSetting {
	std::string              id;
	std::string              category;
	std::string              label;
	std::string              description;
	ControlKind              kind       = ControlKind::Toggle;
	ApplyMode                apply_mode = ApplyMode::RestartRequired;
	std::vector<std::string> choices;
	double                   min_value   = 0.0;
	double                   max_value   = 1.0;
	double                   step        = 1.0;
	double                   stock_hint  = 0.0; // fallback display hint before runtime capture
	std::string              unit_suffix;

	// State
	bool        has_override        = false;
	double      desired_value       = 0.0;
	bool        staged_has_override = false;
	double      staged_value        = 0.0;
	bool        applied_at_startup  = false;
	double      startup_value       = 0.0;
	bool        effective_known     = false;
	double      effective_value     = 0.0;
	bool        original_known      = false;
	double      original_value      = 0.0;
	bool        pending_restart     = false;
	bool        overwritten_by_game = false;
	bool        conflict            = false;
	std::string conflict_reason;

	// Associated RVAs for conflict detection against cheats/render presets
	std::vector<uint64_t> watched_rvas;
	std::vector<std::string> conflicting_cheat_names;

	// Previously verified original from status sidecar (kept at end so aggregate initializers stay intact)
	bool   cached_orig_known = false;
	double cached_orig_value = 0.0;
};

// Captured multi-value originals for atomic restore
struct GtaViCaptured {
	bool                  ready = false;
	std::array<float, 13> tex_lod {};
	std::array<float, 7>  lod_fade {};
	float                 light_cutoff = 1000.0f;
	float                 light_shadow_cutoff = 1001.0f;
	float                 whs_count = 1.0f;
	float                 whs_dist = 50.0f;
};

struct YoteiRow {
	int32_t  f0;
	float    lod_scale;
	int32_t  sun_shadow_delta;
	float    small_caster_cull;
	uint32_t cull_mask; // NEVER modify away from 0 on rows 0..15!
};
static_assert(sizeof(YoteiRow) == 20);

struct YoteiCaptured {
	bool                     ready = false;
	std::array<YoteiRow, 22> rows {};
};

struct DemonsCaptured {
	bool     ready = false;
	uint64_t struct_ptr = 0;
};

struct AstroCaptured {
	bool     ready = false;
	uint64_t cfg_ptr = 0;
};

struct WolverineCaptured {
	bool     ready       = false;
	uint8_t  orig_rt_848 = 0;
	uint8_t  orig_rt_818 = 0;
	uint32_t orig_rt_810 = 0;
};

struct EngineState {
	GameId                game        = GameId::None;
	bool                  supported   = false;
	uint64_t              base_vaddr  = 0;
	uint64_t              mapped_size = 0;
	std::string           title_id;
	std::string           version;
	std::string           game_name;
	std::string           status_message = "No game-specific graphics profile loaded";
	std::string           conflict_summary;
	std::string           last_action_message;
	std::filesystem::path config_path;
	std::filesystem::path last_working_path;
	std::filesystem::path status_path;

	std::vector<std::string>    categories;
	std::vector<RuntimeSetting> settings;
	std::vector<GamePatch::AppliedRange> external_ranges;

	// Live synchronization state
	uint64_t flip_count                = 0;
	bool     initial_live_applied      = false;
	bool     pending_live_commit       = false;
	bool     pending_readback_refresh  = false;
	bool     last_working_auto_saved   = false;
	uint64_t verify_at_flip            = 0;
	bool     smoke_test_enabled        = false;
	bool     smoke_test_done           = false;
	uint64_t smoke_verify_flip         = 0;
	int      smoke_stage               = 0;

	// Per-game captured runtime structures
	GtaViCaptured     gta {};
	YoteiCaptured     yotei {};
	DemonsCaptured    demons {};
	AstroCaptured     astro {};
	WolverineCaptured wolverine {};
};

std::mutex        g_mutex;
EngineState       g_state;
std::atomic<bool> g_active {false};
std::atomic<bool> g_needs_work {false};
std::atomic<uint64_t> g_flips {0};

// Verifies every byte of [addr, addr + size) lies inside committed, CPU-accessible guest memory.
// Works seamlessly on both anonymous code mappings AND AMDGPU GEM dma-buf VM_PFNMAP .data/.bss/heap
// (unlike process_vm_readv/writev, which returns EFAULT on Linux VM_PFNMAP dma-buf mappings).
bool IsGuestRangeAccessible(uint64_t addr, size_t size, bool require_write) {
	if (addr < 0x10000ull || size == 0 || addr > UINT64_MAX - size) return false;
	uint64_t       cur = addr;
	const uint64_t end = addr + size;
	while (cur < end) {
		Libs::LibKernel::Memory::VirtualQueryInfo info {};
		if (Libs::LibKernel::Memory::KernelVirtualQuery(
		        reinterpret_cast<const void*>(cur), 0, &info, sizeof(info)) != 0) {
			return false;
		}
		if (!info.is_committed || info.end <= cur) return false;
		// Bit 0 = CPU_READ (0x1), Bit 1 = CPU_WRITE (0x2), Bit 2 = CPU_EXEC (0x4, readable on x86-64).
		const bool readable = (info.protection & 0x5) != 0;
		const bool writable = (info.protection & 0x2) != 0;
		if (!readable || (require_write && !writable)) return false;
		cur = static_cast<uint64_t>(info.end);
	}
	return true;
}

bool SafeReadMem(uint64_t addr, void* dst, size_t size) {
	if (dst == nullptr || !IsGuestRangeAccessible(addr, size, false)) return false;
	std::memcpy(dst, reinterpret_cast<const void*>(addr), size);
	return true;
}

template <typename T>
bool SafeRead(uint64_t addr, T* out) {
	return SafeReadMem(addr, out, sizeof(T));
}

bool SafeWriteMem(uint64_t addr, const void* src, size_t size) {
	if (src == nullptr || !IsGuestRangeAccessible(addr, size, true)) return false;
	std::memcpy(reinterpret_cast<void*>(addr), src, size);
	return true;
}

template <typename T>
bool SafeWrite(uint64_t addr, const T& val) {
	return SafeWriteMem(addr, &val, sizeof(T));
}

bool InsideModule(const EngineState& s, uint64_t rva, size_t size) {
	return s.base_vaddr != 0 && rva < s.mapped_size && size <= s.mapped_size - rva;
}

bool VerifySignatures(const EngineState& s, const std::vector<ByteSig>& sigs) {
	for (const auto& sig: sigs) {
		if (!InsideModule(s, sig.rva, sig.bytes.size())) return false;
		std::vector<uint8_t> actual(sig.bytes.size());
		if (!SafeReadMem(s.base_vaddr + sig.rva, actual.data(), actual.size())) return false;
		if (actual != sig.bytes) return false;
	}
	return true;
}

bool ApplyStartupCodePatches(const EngineState& s, const std::vector<CodePatch>& patches) {
	// Pre-validate every site before writing a single byte (atomic all-or-nothing!).
	for (const auto& p: patches) {
		if (p.expected.size() != p.patched.size() || p.patched.empty()) return false;
		if (!InsideModule(s, p.rva, p.expected.size())) return false;
		std::vector<uint8_t> actual(p.expected.size());
		if (!SafeReadMem(s.base_vaddr + p.rva, actual.data(), actual.size())) return false;
		if (actual != p.expected) return false;
	}
	for (const auto& p: patches) {
		const uint64_t addr = s.base_vaddr + p.rva;
		std::memcpy(reinterpret_cast<void*>(addr), p.patched.data(), p.patched.size());
		if (!Common::VirtualMemory::FlushInstructionCache(addr, p.patched.size())) {
			return false;
		}
	}
	return true;
}

bool ValuesEqual(const RuntimeSetting& st, double a, double b) {
	if (st.kind == ControlKind::FloatSlider) {
		return std::fabs(a - b) <= std::max(1e-3, st.step * 0.15);
	}
	return std::llround(a) == std::llround(b);
}

std::string FormatRawValue(const RuntimeSetting& st, double val) {
	char buf[64];
	switch (st.kind) {
		case ControlKind::Toggle:
			return val >= 0.5 ? "On" : "Off";
		case ControlKind::Selector: {
			const int idx = static_cast<int>(std::llround(val));
			if (idx >= 0 && idx < static_cast<int>(st.choices.size())) {
				return st.choices[static_cast<size_t>(idx)];
			}
			std::snprintf(buf, sizeof(buf), "%d", idx);
			return buf;
		}
		case ControlKind::IntSlider:
			std::snprintf(buf, sizeof(buf), "%d%s", static_cast<int>(std::llround(val)), st.unit_suffix.c_str());
			return buf;
		case ControlKind::FloatSlider:
			if (st.step >= 1.0) {
				std::snprintf(buf, sizeof(buf), "%.0f%s", val, st.unit_suffix.c_str());
			} else {
				std::snprintf(buf, sizeof(buf), "%.2f%s", val, st.unit_suffix.c_str());
			}
			return buf;
	}
	return "";
}

std::string FormatValue(const RuntimeSetting& st, bool has_val, double val) {
	if (!has_val) {
		if (st.original_known) return FormatRawValue(st, st.original_value) + " (Default)";
		return "Unchanged";
	}
	std::string raw = FormatRawValue(st, val);
	if (st.original_known && ValuesEqual(st, val, st.original_value)) {
		raw += " (Default)";
	}
	return raw;
}

double ClampSettingValue(const RuntimeSetting& st, double v) {
	if (st.kind == ControlKind::Toggle) return v >= 0.5 ? 1.0 : 0.0;
	if (st.kind == ControlKind::Selector) {
		const int max_i = std::max(0, static_cast<int>(st.choices.size()) - 1);
		return static_cast<double>(std::clamp(static_cast<int>(std::llround(v)), 0, max_i));
	}
	v = std::clamp(v, st.min_value, st.max_value);
	if (st.kind == ControlKind::IntSlider) {
		return static_cast<double>(std::llround(v));
	}
	if (st.step > 0.0) {
		v = st.min_value + std::round((v - st.min_value) / st.step) * st.step;
		v = std::clamp(v, st.min_value, st.max_value);
	}
	return v;
}

RuntimeSetting* FindSetting(EngineState& s, const std::string& id) {
	for (auto& st: s.settings) {
		if (st.id == id) return &st;
	}
	return nullptr;
}

const RuntimeSetting* FindSetting(const EngineState& s, const std::string& id) {
	for (const auto& st: s.settings) {
		if (st.id == id) return &st;
	}
	return nullptr;
}

bool WriteJsonAtomic(const std::filesystem::path& path, const Json& doc) {
	if (path.empty()) return false;
	std::error_code ec;
	if (path.has_parent_path()) {
		std::filesystem::create_directories(path.parent_path(), ec);
	}
	const auto tmp = std::filesystem::path(path.string() + ".new");
	{
		std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
		if (!out) return false;
		out << doc.dump(2) << '\n';
		out.flush();
		if (!out) {
			std::filesystem::remove(tmp, ec);
			return false;
		}
	}
	std::filesystem::rename(tmp, path, ec);
	if (ec) {
		std::filesystem::remove(tmp, ec);
		return false;
	}
	return true;
}

Json BuildConfigJson(const EngineState& s) {
	Json values = Json::object();
	for (const auto& st: s.settings) {
		if (!st.has_override) continue;
		switch (st.kind) {
			case ControlKind::Toggle: values[st.id] = (st.desired_value >= 0.5); break;
			case ControlKind::Selector:
			case ControlKind::IntSlider: values[st.id] = static_cast<int>(std::llround(st.desired_value)); break;
			case ControlKind::FloatSlider: values[st.id] = std::round(st.desired_value * 1000.0) / 1000.0; break;
		}
	}
	return Json {
	    {"schema", "kyty-graphics-settings-v1"},
	    {"title_id", s.title_id},
	    {"version", s.version},
	    {"values", std::move(values)},
	};
}

void WriteStatusSidecar(const EngineState& s) {
	if (s.status_path.empty() || !s.supported) return;
	Json eff = Json::object();
	for (const auto& st: s.settings) {
		Json item = Json::object();
		item["apply_mode"] = st.apply_mode == ApplyMode::Live ? "live"
		                   : st.apply_mode == ApplyMode::ReloadRequired ? "reload"
		                                                                : "restart";
		item["effective_known"] = st.effective_known;
		if (st.effective_known) {
			item["effective"]       = FormatRawValue(st, st.effective_value);
			item["effective_value"] = std::round(st.effective_value * 1000.0) / 1000.0;
		}
		item["original_known"] = st.original_known;
		if (st.original_known) {
			item["original"]       = FormatRawValue(st, st.original_value);
			item["original_value"] = std::round(st.original_value * 1000.0) / 1000.0;
		}
		item["pending_restart"] = st.pending_restart;
		item["overwritten"]     = st.overwritten_by_game;
		item["conflict"]        = st.conflict;
		if (!st.conflict_reason.empty()) item["conflict_reason"] = st.conflict_reason;
		eff[st.id] = std::move(item);
	}
	Json doc {
	    {"schema", "kyty-graphics-status-v1"},
	    {"title_id", s.title_id},
	    {"version", s.version},
	    {"conflict_summary", s.conflict_summary},
	    {"settings", std::move(eff)},
	};
	WriteJsonAtomic(s.status_path, doc);
}

void LoadCachedOriginalsFromStatus(const std::filesystem::path& status_path, EngineState& s) {
	if (status_path.empty() || !std::filesystem::exists(status_path)) return;
	std::ifstream in(status_path, std::ios::binary);
	if (!in) return;
	const auto doc = Json::parse(in, nullptr, false);
	if (!doc.is_object()) return;
	if (!doc.contains("title_id") || !doc["title_id"].is_string() ||
	    !Common::EqualNoCase(doc["title_id"].get<std::string>(), s.title_id)) {
		return;
	}
	if (!doc.contains("version") || !doc["version"].is_string() ||
	    doc["version"].get<std::string>() != s.version) {
		return;
	}
	if (!doc.contains("settings") || !doc["settings"].is_object()) return;
	for (auto& st: s.settings) {
		const auto it = doc["settings"].find(st.id);
		if (it == doc["settings"].end() || !it->is_object()) continue;
		if (it->value("original_known", false) && it->contains("original_value") && (*it)["original_value"].is_number()) {
			st.cached_orig_known = true;
			st.cached_orig_value = (*it)["original_value"].get<double>();
		}
	}
}

// Preserves verified originals for startup-patched settings ONLY if all freshly captured
// live originals match the previous session (proving the user did not switch Quality/Performance mode).
void ReconcileStartupCachedOriginals(EngineState& s) {
	bool mode_matches = true;
	int  compared     = 0;
	for (const auto& st: s.settings) {
		if (st.apply_mode == ApplyMode::Live && st.original_known && st.cached_orig_known) {
			compared++;
			if (!ValuesEqual(st, st.original_value, st.cached_orig_value)) {
				mode_matches = false;
				break;
			}
		}
	}
	if (!mode_matches || compared == 0) return;
	for (auto& st: s.settings) {
		if (st.applied_at_startup && !st.original_known && st.cached_orig_known) {
			st.original_known = true;
			st.original_value = st.cached_orig_value;
		}
	}
}

bool LoadConfigFile(const std::filesystem::path& path, EngineState& s) {
	if (path.empty() || !std::filesystem::exists(path)) return false;
	std::ifstream in(path, std::ios::binary);
	if (!in) return false;
	const auto doc = Json::parse(in, nullptr, false);
	if (!doc.is_object()) return false;
	if (doc.contains("title_id") && doc["title_id"].is_string() &&
	    !Common::EqualNoCase(doc["title_id"].get<std::string>(), s.title_id)) {
		return false;
	}
	if (doc.contains("version") && doc["version"].is_string() &&
	    !doc["version"].get<std::string>().empty() &&
	    doc["version"].get<std::string>() != s.version) {
		return false;
	}
	if (!doc.contains("values") || !doc["values"].is_object()) return true;
	for (auto& st: s.settings) {
		st.has_override = false;
		st.staged_has_override = false;
		const auto it = doc["values"].find(st.id);
		if (it == doc["values"].end() || it->is_null()) continue;
		double v = 0.0;
		if (it->is_boolean()) {
			v = it->get<bool>() ? 1.0 : 0.0;
		} else if (it->is_number()) {
			v = it->get<double>();
		} else {
			continue;
		}
		v = ClampSettingValue(st, v);
		st.has_override        = true;
		st.desired_value       = v;
		st.staged_has_override = true;
		st.staged_value        = v;
	}
	return true;
}

void LoadRenderPresetRanges(const std::filesystem::path& preset_path,
                            std::vector<GamePatch::AppliedRange>* ranges) {
	if (preset_path.empty() || !std::filesystem::exists(preset_path)) return;
	std::ifstream in(preset_path, std::ios::binary);
	if (!in) return;
	const auto root = Json::parse(in, nullptr, false);
	if (!root.is_object() || !root.contains("mods") || !root["mods"].is_array()) return;
	const uint64_t source_base = root.contains("source_base") && root["source_base"].is_string()
	                                 ? std::stoull(root["source_base"].get<std::string>(), nullptr, 16)
	                                 : 0ull;
	for (const auto& mod: root["mods"]) {
		if (!mod.is_object() || !mod.value("enabled", true)) continue;
		const std::string name = mod.value("name", "Render preset");
		if (!mod.contains("memory") || !mod["memory"].is_array()) continue;
		for (const auto& m: mod["memory"]) {
			if (!m.is_object() || !m.contains("offset") || !m.contains("on")) continue;
			const uint64_t off = std::stoull(m["offset"].get<std::string>(), nullptr, 16);
			const uint64_t rva = off >= source_base ? (off - source_base) : off;
			const size_t   sz  = m["on"].get<std::string>().size() / 2;
			ranges->push_back({rva, sz, "Render preset: " + name, true});
		}
	}
}

void DetectConflicts(EngineState& s) {
	s.conflict_summary.clear();
	const auto cheats = GamePatch::ListCheats();
	// Specifically audit PPSA38500's shared No Bloom / No lens flare write at 0xa727e9.
	if (s.game == GameId::GtaVi) {
		bool bloom_on = false;
		bool flare_on = false;
		for (const auto& c: cheats) {
			if (!c.applied) continue;
			if (Common::EqualNoCase(c.name, "No Bloom")) bloom_on = true;
			if (Common::EqualNoCase(c.name, "No lens flare")) flare_on = true;
		}
		if (bloom_on && flare_on) {
			s.conflict_summary = "VI-Patch note: active cheats 'No Bloom' and 'No lens flare' share 0xa727e9 (kept separate from Graphics Settings).";
		}
	}

	for (auto& st: s.settings) {
		st.conflict = false;
		st.conflict_reason.clear();
		// 1. Direct RVA overlap against applied cheats and render presets
		for (const uint64_t rva: st.watched_rvas) {
			for (const auto& ext: s.external_ranges) {
				if (!ext.enabled || ext.size == 0) continue;
				if (rva >= ext.rva && rva < ext.rva + ext.size) {
					st.conflict        = true;
					st.conflict_reason = "Overlaps active patch: " + ext.mod_name;
					break;
				}
			}
			if (st.conflict) break;
		}
		// 2. Semantic cheat conflict (e.g., VI-Patch 'No Motion Blur' overrides motion blur strength)
		if (!st.conflict) {
			for (const auto& cname: st.conflicting_cheat_names) {
				for (const auto& c: cheats) {
					if (c.applied && Common::EqualNoCase(c.name, cname)) {
						st.conflict        = true;
						st.conflict_reason = "Overridden by active cheat: " + c.name;
						break;
					}
				}
				if (st.conflict) break;
			}
		}
	}
}

// ============================================================================
// Game 1: PPSA38500 — PPSA38500, 01.002.001 (RAGE 9)
// ============================================================================
namespace GtaVi {

constexpr uint64_t kRvaSettingsMgrPtr      = 0xe76f510;
constexpr uint64_t kRvaLodScale            = 0xd796908;
constexpr uint64_t kRvaTexLodScaleBlock    = 0xc38ce00; // float[13]
constexpr uint64_t kRvaSmallCullThreshold  = 0xa97b700;
constexpr uint64_t kRvaMaxTexUpgrades      = 0xa97b6fc;
constexpr uint64_t kRvaVehicleLodBias      = 0xb03b7d0;
constexpr uint64_t kRvaLodFadeDistBlock    = 0xc684298; // float[7]
constexpr uint64_t kRvaLightCutoffDist     = 0xb536620;
constexpr uint64_t kRvaLightShadowCutoff   = 0xb536624;
constexpr uint64_t kRvaSoftShadowFilter    = 0xbe86d14;
constexpr uint64_t kRvaWorldHeightCount    = 0xbe87758;
constexpr uint64_t kRvaWorldHeightDist     = 0xbe8775c;
constexpr uint64_t kRvaShadowParticle      = 0xbe85dec;
constexpr uint64_t kRvaShadowAlphaTinted   = 0xbe85ddd;
constexpr uint64_t kRvaReflectionMapSize   = 0xbed22b8;
constexpr uint64_t kRvaReflectionTreeClip  = 0xa921c5c;
constexpr uint64_t kRvaVolRaymarch         = 0xbe44d68;
constexpr uint64_t kRvaVolLighting         = 0xbe44d6c;
constexpr uint64_t kRvaTreeTessellation    = 0xc08bb1d;
constexpr uint64_t kRvaTerrainQuality      = 0xbe8472c;
constexpr uint64_t kRvaTessellationScale   = 0xa91d250;
constexpr uint64_t kRvaPedFurLodDist       = 0xc036ce0;
constexpr uint64_t kRvaDecalQuality        = 0xd3fb78c;
constexpr uint64_t kRvaAmbientLighting     = 0xd0b548c;
constexpr uint64_t kRvaBvhQuality          = 0xa919914;
constexpr uint64_t kRvaRtDynamicShadows    = 0xbe77800;
constexpr uint64_t kRvaMotionBlur          = 0xc62c3ec;
constexpr uint64_t kRvaMotionBlurScale     = 0xc62c3f4;
constexpr uint64_t kRvaSharpenEnabled      = 0xbf0e53f;
constexpr uint64_t kRvaSharpenIntensity    = 0xbf0e548;
constexpr uint64_t kRvaShadowTexelSize     = 0xbe86b80; // float[4], 1024.0 / map_size

std::vector<ByteSig> Fingerprints() {
	return {
	    {0x3f73dba, {0x4c, 0x8d, 0xa3, 0x18, 0x0c, 0x00, 0x00}},
	    {0x3f73f47, {0xc5, 0xfa, 0x10, 0x83, 0xe8, 0x0c, 0x00, 0x00}},
	    {0x623a070, {0xc5, 0xfa, 0x10, 0x05, 0x90, 0xc8, 0x55, 0x07}},
	    {0x036e922, {0x48, 0x8d, 0x0d, 0xd7, 0xe4, 0x01, 0x0c}},
	};
}

void BuildCatalog(EngineState& s) {
	s.game_name  = "PPSA38500";
	s.categories = {
	    "LOD & Draw Distance",
	    "Texture Streaming",
	    "Shadows",
	    "Reflections & Volumetrics",
	    "Vegetation, Terrain & Hair",
	    "Ray Tracing",
	    "Post-Processing",
	};

	auto add = [&](RuntimeSetting st) { s.settings.push_back(std::move(st)); };

	// 1. LOD & Draw Distance
	add({"lod_scale", "LOD & Draw Distance", "Geometry LOD Scale",
	     "Scales world geometry LOD switch distance live (0xd796908). Lower improves CPU/GPU frame time; higher extends detail.",
	     ControlKind::FloatSlider, ApplyMode::Live, {}, 0.50, 1.50, 0.05, 1.00, "x"});
	add({"small_cull_threshold", "LOD & Draw Distance", "Small Object Cull Threshold",
	     "Screen-size culling threshold for small objects (0xa97b700). Higher culls distant small props sooner.",
	     ControlKind::FloatSlider, ApplyMode::Live, {}, 0.50, 3.00, 0.10, 1.00, "x"});
	add({"vehicle_lod_bias", "LOD & Draw Distance", "Vehicle LOD Bias",
	     "Bias applied to vehicle mesh LOD selection (0xb03b7d0).",
	     ControlKind::FloatSlider, ApplyMode::Live, {}, -1.00, 2.00, 0.10, 0.00, ""});
	add({"lod_fade_distance", "LOD & Draw Distance", "LOD Fade Transition Distance",
	     "Coherently scales all 7 LOD fade bands (HD through SLOD4, 0xc684298..0xc6842b0).",
	     ControlKind::FloatSlider, ApplyMode::Live, {}, 5.0, 40.0, 2.5, 20.0, "m"});
	add({"light_cutoff_distance", "LOD & Draw Distance", "Local Light Draw Distance",
	     "Cutoff distance for local lights and light shadows (0xb536620 / 0xb536624).",
	     ControlKind::FloatSlider, ApplyMode::Live, {}, 200.0, 1500.0, 50.0, 1000.0, "m"});
	add({"lod_lock", "LOD & Draw Distance", "Lock Timecycle LOD Multipliers (1.0x)",
	     "Prevents area/timecycle presets from lowering terrain, grass and environment LOD below 1.0x (13 code sites).",
	     ControlKind::Toggle, ApplyMode::RestartRequired, {}, 0.0, 1.0, 1.0, 0.0, "",
	     false, 0, false, 0, false, 0, false, 0, true, 0.0, false, false, false, "",
	     {0x623a11b, 0x623a24b, 0x623a25c, 0x623a264, 0x623a289, 0x623a291, 0x623a2b7, 0x623a2d6,
	      0x623a2e7, 0x623a306, 0x623a337, 0x623a359, 0x623a367}});

	// 2. Texture Streaming
	add({"tex_lod_scale", "Texture Streaming", "Texture LOD Distance Scale",
	     "Atomically scales all 13 TexLodScale bands (Global through SLOD4, 0xc38ce00) after engine init.",
	     ControlKind::FloatSlider, ApplyMode::Live, {}, 0.50, 1.50, 0.10, 1.00, "x"});
	add({"max_tex_upgrades", "Texture Streaming", "Max Texture Upgrades / Frame",
	     "Number of streaming texture mip upgrades processed per frame (0xa97b6fc).",
	     ControlKind::IntSlider, ApplyMode::Live, {}, 1.0, 16.0, 1.0, 5.0, ""});

	// 3. Shadows
	add({"directional_shadow_map", "Shadows", "Directional Shadow Map Size",
	     "Sets DirectionalShadowQuality tier in ApplySettings (0x3f74417). Affects shadow map GPU allocation.",
	     ControlKind::Selector, ApplyMode::RestartRequired,
	     {"Low (1280)", "Medium (1536)", "High (2048)", "Ultra (4096)"}, 0, 3, 1, 1, "",
	     false, 0, false, 0, false, 0, false, 0, false, 0, false, false, false, "",
	     {0x3f74417}});
	add({"soft_shadow_filter", "Shadows", "Soft Shadow Filter Quality",
	     "Runtime soft-shadow filter kernel (0xbe86d14: 2=Low, 7=Med, 11=High, 12=Ultra).",
	     ControlKind::Selector, ApplyMode::Live,
	     {"Low (2)", "Medium (7)", "High (11)", "Ultra (12)"}, 0, 3, 1, 3, ""});
	add({"world_height_shadows", "Shadows", "World Height Shadows",
	     "Coherently updates world height shadow cascade count (1..8) and distance (50..400m) (0xbe87758/75c).",
	     ControlKind::FloatSlider, ApplyMode::Live, {}, 0.0, 1.0, 0.25, 0.0, ""});
	add({"shadow_particle", "Shadows", "Particle Shadows",
	     "Enables or disables shadow casting from particles (0xbe85dec).",
	     ControlKind::Toggle, ApplyMode::Live, {}, 0, 1, 1, 1, ""});
	add({"shadow_alpha_tinted", "Shadows", "Alpha-Tinted Shadows",
	     "Enables or disables alpha-tinted shadow rendering (0xbe85ddd).",
	     ControlKind::Toggle, ApplyMode::Live, {}, 0, 1, 1, 1, ""});

	// 4. Reflections & Volumetrics
	add({"reflection_map_size", "Reflections & Volumetrics", "Environment Reflection Map",
	     "Sets environment reflection cubemap size in ApplySettings (0x3f73f1f: 128 vs 256).",
	     ControlKind::Selector, ApplyMode::RestartRequired,
	     {"Low (128)", "High (256)"}, 0, 1, 1, 1, "",
	     false, 0, false, 0, false, 0, false, 0, false, 0, false, false, false, "",
	     {0x3f73f11, 0x3f73f1f}});
	add({"reflection_tree_clip", "Reflections & Volumetrics", "Reflection Tree Clip Distance",
	     "Distance beyond which trees are clipped in reflections (0xa921c5c).",
	     ControlKind::FloatSlider, ApplyMode::Live, {}, 0.5, 10.0, 0.5, 2.5, "m"});
	add({"volumetrics_raymarch", "Reflections & Volumetrics", "Volumetrics Raymarch Quality",
	     "Runtime volumetric fog & cloud raymarch tier (0xbe44d68).",
	     ControlKind::Selector, ApplyMode::Live,
	     {"Low", "Medium", "High", "Ultra"}, 0, 3, 1, 1, ""});
	add({"volumetrics_lighting", "Reflections & Volumetrics", "Volumetrics Lighting Quality",
	     "Runtime volumetric lighting tier (0xbe44d6c).",
	     ControlKind::Selector, ApplyMode::Live,
	     {"Low", "Medium", "High", "Ultra"}, 0, 3, 1, 1, ""});

	// 5. Vegetation, Terrain & Hair
	add({"tree_tessellation", "Vegetation, Terrain & Hair", "Tree Tessellation",
	     "Enables or disables tree trunk/branch tessellation (0xc08bb1d).",
	     ControlKind::Toggle, ApplyMode::Live, {}, 0, 1, 1, 0, ""});
	add({"terrain_quality", "Vegetation, Terrain & Hair", "Terrain Quality",
	     "Runtime terrain detail quality tier (0xbe8472c).",
	     ControlKind::Selector, ApplyMode::Live,
	     {"Low", "Medium", "High", "Ultra"}, 0, 3, 1, 1, ""});
	add({"tessellation_scale", "Vegetation, Terrain & Hair", "Tessellation Scale",
	     "Runtime geometric tessellation scale factor (0xa91d250).",
	     ControlKind::FloatSlider, ApplyMode::Live, {}, 0.0, 1.5, 0.25, 1.0, "x"});
	add({"ped_fur_lod_dist", "Vegetation, Terrain & Hair", "Character Fur / Hair LOD Distance",
	     "Distance at which character fur/hair simplifies (0xc036ce0).",
	     ControlKind::FloatSlider, ApplyMode::Live, {}, 5.0, 40.0, 2.5, 23.0, "m"});
	add({"hair_sim_quality", "Vegetation, Terrain & Hair", "Hair Simulation Quality",
	     "Sets HairSimulationQuality iteration tier in ApplySettings (0x3f7446d).",
	     ControlKind::Selector, ApplyMode::RestartRequired,
	     {"Low (6/40)", "Medium (7/80)", "High (8/100)", "Ultra (10/120)"}, 0, 3, 1, 1, "",
	     false, 0, false, 0, false, 0, false, 0, false, 0, false, false, false, "",
	     {0x3f7446d}});
	add({"decal_quality", "Vegetation, Terrain & Hair", "Decal Quality",
	     "Runtime surface decal quality tier (0xd3fb78c).",
	     ControlKind::Selector, ApplyMode::Live,
	     {"Low", "Medium", "High", "Ultra"}, 0, 3, 1, 2, ""});
	add({"ambient_lighting_quality", "Vegetation, Terrain & Hair", "Ambient Lighting Quality",
	     "Runtime ambient lighting tier (0xd0b548c).",
	     ControlKind::Selector, ApplyMode::Live,
	     {"Low", "Medium", "High", "Ultra"}, 0, 3, 1, 1, ""});

	// 6. Ray Tracing
	add({"bvh_quality", "Ray Tracing", "RT BVH Geometry Quality",
	     "Sets ray-tracing BVH acceleration structure quality tier in ApplySettings (0x3f7444f). Preserves native RT.",
	     ControlKind::Selector, ApplyMode::RestartRequired,
	     {"Low", "Medium", "High", "Ultra"}, 0, 3, 1, 1, "",
	     false, 0, false, 0, false, 0, false, 0, false, 0, false, false, false, "",
	     {0x3f7444f}});
	add({"rt_dynamic_shadows", "Ray Tracing", "RT Dynamic Shadows",
	     "Enables or disables dynamic ray-traced shadows runtime flag (0xbe77800).",
	     ControlKind::Toggle, ApplyMode::Live, {}, 0, 1, 1, 1, "",
	     false, 0, false, 0, false, 0, false, 0, false, 0, false, false, false, "",
	     {0x41bc678}});
	add({"rt_lod_light_shadows", "Ray Tracing", "RT LOD Light Shadows",
	     "Controls ray-traced shadows on distant LOD lights (0x2f2e07d).",
	     ControlKind::Toggle, ApplyMode::RestartRequired, {}, 0, 1, 1, 1, "",
	     false, 0, false, 0, false, 0, false, 0, false, 0, false, false, false, "",
	     {0x2f2e07d}});

	// 7. Post-Processing
	add({"motion_blur", "Post-Processing", "Motion Blur",
	     "Runtime motion blur enable toggle (0xc62c3ec). Detects conflict with VI-Patch No Motion Blur.",
	     ControlKind::Toggle, ApplyMode::Live, {}, 0, 1, 1, 1, "",
	     false, 0, false, 0, false, 0, false, 0, false, 0, false, false, false, "",
	     {0x38ec0ef, 0x38ec232, 0x4067792, 0x64bbf36}, {"No Motion Blur"}});
	add({"motion_blur_scale", "Post-Processing", "Motion Blur Strength",
	     "Runtime motion blur intensity scale (0xc62c3f4). Detects conflict with VI-Patch No Motion Blur.",
	     ControlKind::FloatSlider, ApplyMode::Live, {}, 0.0, 1.5, 0.10, 1.0, "x",
	     false, 0, false, 0, false, 0, false, 0, false, 0, false, false, false, "",
	     {0x38ec0ef, 0x38ec232}, {"No Motion Blur"}});
	add({"sharpen_enabled", "Post-Processing", "In-Game Sharpening",
	     "Runtime post-process sharpening toggle (0xbf0e53f).",
	     ControlKind::Toggle, ApplyMode::Live, {}, 0, 1, 1, 1, ""});
	add({"sharpen_intensity", "Post-Processing", "Sharpening Intensity",
	     "Runtime post-process sharpening strength (0xbf0e548).",
	     ControlKind::FloatSlider, ApplyMode::Live, {}, 0.0, 1.0, 0.05, 0.15, ""});
}

void ApplyStartup(EngineState& s) {
	// 1. DirectionalShadowQuality (0x3f74417): UI 0=1280(tier 1), 1=1536(tier 0), 2=2048(tier 2), 3=4096(tier 3)
	if (auto* st = FindSetting(s, "directional_shadow_map"); st && st->has_override && !st->conflict) {
		static constexpr uint32_t kMap[4] = {1u, 0u, 2u, 3u};
		const int idx = std::clamp(static_cast<int>(std::llround(st->desired_value)), 0, 3);
		const uint32_t tier = kMap[idx];
		std::vector<uint8_t> patch = {0xb8, static_cast<uint8_t>(tier & 0xff), 0x00, 0x00, 0x00, 0x90};
		if (ApplyStartupCodePatches(s, {{0x3f74417, {0x8b, 0x83, 0x64, 0x0c, 0x00, 0x00}, patch}})) {
			st->applied_at_startup = true;
			st->startup_value      = st->desired_value;
			::printf("[GraphicsSettings] PPSA38500 startup applied directional_shadow_map=%d (tier %u)\n", idx, tier);
		}
	}
	// 2. ReflectionQuality map size (0x3f73f1f: setg cl -> mov cl, 0/1; nop)
	if (auto* st = FindSetting(s, "reflection_map_size"); st && st->has_override && !st->conflict) {
		const uint8_t high = st->desired_value >= 0.5 ? 1u : 0u;
		if (ApplyStartupCodePatches(s, {{0x3f73f1f, {0x0f, 0x9f, 0xc1}, {0xb1, high, 0x90}}})) {
			st->applied_at_startup = true;
			st->startup_value      = st->desired_value;
			::printf("[GraphicsSettings] PPSA38500 startup applied reflection_map_size=%s\n", high ? "256" : "128");
		}
	}
	// 3. HairSimulationQuality (0x3f7446d: mov eax, [rbx+0xce4] -> mov eax, tier; nop)
	if (auto* st = FindSetting(s, "hair_sim_quality"); st && st->has_override && !st->conflict) {
		const uint8_t tier = static_cast<uint8_t>(std::clamp(static_cast<int>(std::llround(st->desired_value)), 0, 3));
		if (ApplyStartupCodePatches(s, {{0x3f7446d, {0x8b, 0x83, 0xe4, 0x0c, 0x00, 0x00}, {0xb8, tier, 0, 0, 0, 0x90}}})) {
			st->applied_at_startup = true;
			st->startup_value      = st->desired_value;
			::printf("[GraphicsSettings] PPSA38500 startup applied hair_sim_quality=%u\n", tier);
		}
	}
	// 4. BvhQuality (0x3f7444f: mov eax, [rbx+0xcbc] -> mov eax, tier; nop)
	if (auto* st = FindSetting(s, "bvh_quality"); st && st->has_override && !st->conflict) {
		const uint8_t tier = static_cast<uint8_t>(std::clamp(static_cast<int>(std::llround(st->desired_value)), 0, 3));
		if (ApplyStartupCodePatches(s, {{0x3f7444f, {0x8b, 0x83, 0xbc, 0x0c, 0x00, 0x00}, {0xb8, tier, 0, 0, 0, 0x90}}})) {
			st->applied_at_startup = true;
			st->startup_value      = st->desired_value;
			::printf("[GraphicsSettings] PPSA38500 startup applied bvh_quality=%u\n", tier);
		}
	}
	// 5. RtLODLightShadows (0x2f2e07d: mov cl, [rbx+0x13c] -> mov cl, 0/1; nop*4)
	if (auto* st = FindSetting(s, "rt_lod_light_shadows"); st && st->has_override && !st->conflict) {
		const uint8_t on = st->desired_value >= 0.5 ? 1u : 0u;
		if (ApplyStartupCodePatches(s, {{0x2f2e07d, {0x8a, 0x8b, 0x3c, 0x01, 0x00, 0x00}, {0xb1, on, 0x90, 0x90, 0x90, 0x90}}})) {
			st->applied_at_startup = true;
			st->startup_value      = st->desired_value;
			::printf("[GraphicsSettings] PPSA38500 startup applied rt_lod_light_shadows=%u\n", on);
		}
	}
	// 6. LOD Lock (13 verified instructions from Issue #20)
	if (auto* st = FindSetting(s, "lod_lock"); st && st->has_override && st->desired_value >= 0.5 && !st->conflict) {
		const std::vector<CodePatch> patches = {
		    {0x623a11b, {0xc5, 0xfa, 0x10, 0x2d, 0x29, 0x09, 0x56, 0x07}, {0xc5, 0xfa, 0x10, 0x2d, 0x25, 0x4e, 0xa4, 0x03}},
		    {0x623a24b, {0xc5, 0xfa, 0x10, 0x05, 0x59, 0x08, 0x56, 0x07}, {0xc5, 0xfa, 0x10, 0x05, 0xf5, 0x4c, 0xa4, 0x03}},
		    {0x623a25c, {0xc5, 0xf8, 0x10, 0x05, 0xec, 0x07, 0x56, 0x07}, {0xc5, 0xf8, 0x10, 0x05, 0xe4, 0x4c, 0xa4, 0x03}},
		    {0x623a264, {0xc5, 0xf8, 0xc6, 0x05, 0xef, 0x07, 0x56, 0x07, 0x48}, {0xc5, 0xf8, 0xc6, 0x05, 0xdb, 0x4c, 0xa4, 0x03, 0x48}},
		    {0x623a289, {0xc5, 0xf8, 0x10, 0x05, 0xd3, 0x07, 0x56, 0x07}, {0xc5, 0xf8, 0x10, 0x05, 0xb7, 0x4c, 0xa4, 0x03}},
		    {0x623a291, {0xc4, 0xe3, 0x79, 0x21, 0x05, 0xb9, 0x07, 0x56, 0x07, 0x10}, {0xc4, 0xe3, 0x79, 0x21, 0x05, 0xad, 0x4c, 0xa4, 0x03, 0x10}},
		    {0x623a2b7, {0xc5, 0xfa, 0x10, 0x05, 0xa9, 0x07, 0x56, 0x07}, {0xc5, 0xfa, 0x10, 0x05, 0x89, 0x4c, 0xa4, 0x03}},
		    {0x623a2d6, {0xc5, 0xfb, 0x10, 0x0d, 0xc6, 0x07, 0x56, 0x07}, {0xc5, 0xfb, 0x10, 0x0d, 0x6a, 0x4c, 0xa4, 0x03}},
		    {0x623a2e7, {0xc5, 0xf8, 0x10, 0x05, 0x9d, 0x07, 0x56, 0x07}, {0xc5, 0xf8, 0x10, 0x05, 0x59, 0x4c, 0xa4, 0x03}},
		    {0x623a306, {0xc5, 0xf9, 0x10, 0x0d, 0xa2, 0x07, 0x56, 0x07}, {0xc5, 0xf9, 0x10, 0x0d, 0x3a, 0x4c, 0xa4, 0x03}},
		    {0x623a337, {0xc5, 0xfc, 0x10, 0x05, 0x2d, 0x07, 0x56, 0x07}, {0xc5, 0xfc, 0x10, 0x05, 0x09, 0x4c, 0xa4, 0x03}},
		    {0x623a359, {0xc5, 0xf8, 0x10, 0x05, 0x2f, 0x07, 0x56, 0x07}, {0xc5, 0xf8, 0x10, 0x05, 0xe7, 0x4b, 0xa4, 0x03}},
		    {0x623a367, {0xc5, 0xfa, 0x10, 0x05, 0x31, 0x07, 0x56, 0x07}, {0xc5, 0xfa, 0x10, 0x05, 0xd9, 0x4b, 0xa4, 0x03}},
		};
		if (ApplyStartupCodePatches(s, patches)) {
			st->applied_at_startup = true;
			st->startup_value      = 1.0;
			::printf("[GraphicsSettings] PPSA38500 startup applied lod_lock (13/13 sites)\n");
		}
	}
}

bool TryCaptureOriginals(EngineState& s) {
	if (s.gta.ready) return true;
	const uint64_t b = s.base_vaddr;
	float lod = 0.0f;
	float tex0 = 0.0f;
	uint64_t mgr_outer = 0;
	if (!SafeRead(b + kRvaLodScale, &lod) || !SafeRead(b + kRvaTexLodScaleBlock, &tex0) ||
	    !SafeRead(b + kRvaSettingsMgrPtr, &mgr_outer)) {
		return false;
	}
	// Wait until CSettingsManager::ApplySettings has initialized the runtime globals cleanly!
	if (mgr_outer == 0 || lod < 0.05f || lod > 10.0f || tex0 < 0.05f || tex0 > 10.0f) {
		return false;
	}
	if (!SafeReadMem(b + kRvaTexLodScaleBlock, s.gta.tex_lod.data(), sizeof(s.gta.tex_lod)) ||
	    !SafeReadMem(b + kRvaLodFadeDistBlock, s.gta.lod_fade.data(), sizeof(s.gta.lod_fade))) {
		return false;
	}
	float lc = 0.0f, lsc = 0.0f;
	if (!SafeRead(b + kRvaLightCutoffDist, &lc) || !SafeRead(b + kRvaLightShadowCutoff, &lsc)) {
		return false;
	}
	// Wait until late-initialized world/renderer globals (lod_fade, light_cutoff, reflection_tree_clip,
	// rt_dynamic_shadows, sharpen_intensity) have finished initializing past boot-splash defaults!
	if (s.gta.lod_fade[0] < 0.5f || lc < 10.0f) {
		return false;
	}
	s.gta.light_cutoff        = lc;
	s.gta.light_shadow_cutoff = lsc;
	SafeRead(b + kRvaWorldHeightCount, &s.gta.whs_count);
	SafeRead(b + kRvaWorldHeightDist, &s.gta.whs_dist);
	s.gta.ready = true;
	return true;
}

int SoftShadowFilterToIndex(int32_t filter) {
	if (filter <= 4) return 0;
	if (filter <= 9) return 1;
	if (filter <= 11) return 2;
	return 3;
}

int32_t IndexToSoftShadowFilter(int idx) {
	static constexpr int32_t kVals[4] = {2, 7, 11, 12};
	return kVals[std::clamp(idx, 0, 3)];
}

void ReadbackAll(EngineState& s, bool capture_originals) {
	if (!s.gta.ready) return;
	const uint64_t b = s.base_vaddr;
	auto set_eff = [&](const char* id, double val) {
		if (auto* st = FindSetting(s, id)) {
			st->effective_known = true;
			st->effective_value = val;
			// Never record a startup-patched value as the game's original default!
			if (capture_originals && !st->original_known && !st->applied_at_startup) {
				st->original_known = true;
				st->original_value = val;
			}
			if (st->apply_mode == ApplyMode::Live && st->has_override && !st->conflict) {
				st->overwritten_by_game = !ValuesEqual(*st, val, st->desired_value);
			} else {
				st->overwritten_by_game = false;
			}
		}
	};

	float f = 0.0f;
	int32_t i32 = 0;
	uint8_t u8 = 0;

	if (SafeRead(b + kRvaLodScale, &f)) set_eff("lod_scale", f);
	if (SafeRead(b + kRvaSmallCullThreshold, &f)) set_eff("small_cull_threshold", f);
	if (SafeRead(b + kRvaVehicleLodBias, &f)) set_eff("vehicle_lod_bias", f);
	if (SafeRead(b + kRvaLodFadeDistBlock, &f) && f > 0.0f) set_eff("lod_fade_distance", f);
	if (SafeRead(b + kRvaLightCutoffDist, &f) && f > 0.0f) set_eff("light_cutoff_distance", f);
	if (SafeRead(b + kRvaTexLodScaleBlock, &f) && s.gta.tex_lod[0] > 0.01f) set_eff("tex_lod_scale", f / s.gta.tex_lod[0]);
	if (SafeRead(b + kRvaMaxTexUpgrades, &i32)) set_eff("max_tex_upgrades", i32);

	if (SafeRead(b + kRvaShadowTexelSize, &f) && f > 0.01f) {
		const int map_sz = static_cast<int>(std::llround(1024.0 / f));
		int idx = 1; // 1536
		if (map_sz <= 1350) idx = 0;      // 1280
		else if (map_sz <= 1700) idx = 1; // 1536
		else if (map_sz <= 3000) idx = 2; // 2048
		else idx = 3;                     // 4096
		set_eff("directional_shadow_map", idx);
	}
	if (SafeRead(b + kRvaSoftShadowFilter, &i32)) set_eff("soft_shadow_filter", SoftShadowFilterToIndex(i32));
	if (SafeRead(b + kRvaWorldHeightDist, &f)) set_eff("world_height_shadows", std::clamp((f - 50.0) / 350.0, 0.0, 1.0));
	if (SafeRead(b + kRvaShadowParticle, &u8)) set_eff("shadow_particle", u8 != 0 ? 1.0 : 0.0);
	if (SafeRead(b + kRvaShadowAlphaTinted, &u8)) set_eff("shadow_alpha_tinted", u8 != 0 ? 1.0 : 0.0);

	if (SafeRead(b + kRvaReflectionMapSize, &i32) && i32 > 0) set_eff("reflection_map_size", i32 >= 200 ? 1.0 : 0.0);
	if (SafeRead(b + kRvaReflectionTreeClip, &f)) set_eff("reflection_tree_clip", f);
	if (SafeRead(b + kRvaVolRaymarch, &i32)) set_eff("volumetrics_raymarch", std::clamp(i32, 0, 3));
	if (SafeRead(b + kRvaVolLighting, &i32)) set_eff("volumetrics_lighting", std::clamp(i32, 0, 3));

	if (SafeRead(b + kRvaTreeTessellation, &u8)) set_eff("tree_tessellation", u8 != 0 ? 1.0 : 0.0);
	if (SafeRead(b + kRvaTerrainQuality, &i32)) set_eff("terrain_quality", std::clamp(i32, 0, 3));
	if (SafeRead(b + kRvaTessellationScale, &f)) set_eff("tessellation_scale", f);
	if (SafeRead(b + kRvaPedFurLodDist, &f)) set_eff("ped_fur_lod_dist", f);
	if (SafeRead(b + kRvaDecalQuality, &i32)) set_eff("decal_quality", std::clamp(i32, 0, 3));
	if (SafeRead(b + kRvaAmbientLighting, &i32)) set_eff("ambient_lighting_quality", std::clamp(i32, 0, 3));

	if (SafeRead(b + kRvaBvhQuality, &i32)) set_eff("bvh_quality", std::clamp(i32, 0, 3));
	if (SafeRead(b + kRvaRtDynamicShadows, &u8)) set_eff("rt_dynamic_shadows", u8 != 0 ? 1.0 : 0.0);

	if (SafeRead(b + kRvaMotionBlur, &u8)) set_eff("motion_blur", u8 != 0 ? 1.0 : 0.0);
	if (SafeRead(b + kRvaMotionBlurScale, &f)) set_eff("motion_blur_scale", f);
	if (SafeRead(b + kRvaSharpenEnabled, &u8)) set_eff("sharpen_enabled", u8 != 0 ? 1.0 : 0.0);
	if (SafeRead(b + kRvaSharpenIntensity, &f)) set_eff("sharpen_intensity", f);
	if (auto* st = FindSetting(s, "lod_lock")) {
		st->effective_known = true;
		st->effective_value = st->applied_at_startup ? 1.0 : 0.0;
	}
}

bool ApplyLiveTransaction(EngineState& s) {
	if (!s.gta.ready) return false;
	const uint64_t b = s.base_vaddr;

	// Build full validated write list first to guarantee zero partial application!
	struct MemWrite {
		uint64_t             addr = 0;
		std::vector<uint8_t> data;
	};
	std::vector<MemWrite> writes;
	auto push_val = [&]<typename T>(uint64_t rva, const T& val) {
		std::vector<uint8_t> bytes(sizeof(T));
		std::memcpy(bytes.data(), &val, sizeof(T));
		writes.push_back({b + rva, std::move(bytes)});
	};

	for (const auto& st: s.settings) {
		if (st.apply_mode != ApplyMode::Live || st.conflict) continue;
		if (!st.has_override && !st.original_known) continue;
		const double val = st.has_override ? st.desired_value : st.original_value;

		if (st.id == "lod_scale") {
			push_val(kRvaLodScale, static_cast<float>(val));
		} else if (st.id == "small_cull_threshold") {
			push_val(kRvaSmallCullThreshold, static_cast<float>(val));
		} else if (st.id == "vehicle_lod_bias") {
			push_val(kRvaVehicleLodBias, static_cast<float>(val));
		} else if (st.id == "lod_fade_distance") {
			std::array<float, 7> arr = s.gta.lod_fade;
			if (st.has_override && s.gta.lod_fade[0] > 0.01f) {
				const float scale = static_cast<float>(val) / s.gta.lod_fade[0];
				for (float& x: arr) x *= scale;
			}
			std::vector<uint8_t> bytes(sizeof(arr));
			std::memcpy(bytes.data(), arr.data(), sizeof(arr));
			writes.push_back({b + kRvaLodFadeDistBlock, std::move(bytes)});
		} else if (st.id == "light_cutoff_distance") {
			const float d = st.has_override ? static_cast<float>(val) : s.gta.light_cutoff;
			const float sd = st.has_override ? (d + 1.0f) : s.gta.light_shadow_cutoff;
			push_val(kRvaLightCutoffDist, d);
			push_val(kRvaLightShadowCutoff, sd);
		} else if (st.id == "tex_lod_scale") {
			std::array<float, 13> arr = s.gta.tex_lod;
			if (st.has_override) {
				const float scale = static_cast<float>(val);
				for (float& x: arr) x *= scale;
			}
			std::vector<uint8_t> bytes(sizeof(arr));
			std::memcpy(bytes.data(), arr.data(), sizeof(arr));
			writes.push_back({b + kRvaTexLodScaleBlock, std::move(bytes)});
		} else if (st.id == "max_tex_upgrades") {
			push_val(kRvaMaxTexUpgrades, static_cast<int32_t>(std::llround(val)));
		} else if (st.id == "soft_shadow_filter") {
			push_val(kRvaSoftShadowFilter, IndexToSoftShadowFilter(static_cast<int>(std::llround(val))));
		} else if (st.id == "world_height_shadows") {
			const float cnt = st.has_override ? static_cast<float>(1.0 + 7.0 * val) : s.gta.whs_count;
			const float dst = st.has_override ? static_cast<float>(50.0 + 350.0 * val) : s.gta.whs_dist;
			push_val(kRvaWorldHeightCount, cnt);
			push_val(kRvaWorldHeightDist, dst);
		} else if (st.id == "shadow_particle") {
			push_val(kRvaShadowParticle, static_cast<uint8_t>(val >= 0.5 ? 1 : 0));
		} else if (st.id == "shadow_alpha_tinted") {
			push_val(kRvaShadowAlphaTinted, static_cast<uint8_t>(val >= 0.5 ? 1 : 0));
		} else if (st.id == "reflection_tree_clip") {
			push_val(kRvaReflectionTreeClip, static_cast<float>(val));
		} else if (st.id == "volumetrics_raymarch") {
			push_val(kRvaVolRaymarch, static_cast<int32_t>(std::llround(val)));
		} else if (st.id == "volumetrics_lighting") {
			push_val(kRvaVolLighting, static_cast<int32_t>(std::llround(val)));
		} else if (st.id == "tree_tessellation") {
			push_val(kRvaTreeTessellation, static_cast<uint8_t>(val >= 0.5 ? 1 : 0));
		} else if (st.id == "terrain_quality") {
			push_val(kRvaTerrainQuality, static_cast<int32_t>(std::llround(val)));
		} else if (st.id == "tessellation_scale") {
			push_val(kRvaTessellationScale, static_cast<float>(val));
		} else if (st.id == "ped_fur_lod_dist") {
			push_val(kRvaPedFurLodDist, static_cast<float>(val));
		} else if (st.id == "decal_quality") {
			push_val(kRvaDecalQuality, static_cast<int32_t>(std::llround(val)));
		} else if (st.id == "ambient_lighting_quality") {
			push_val(kRvaAmbientLighting, static_cast<int32_t>(std::llround(val)));
		} else if (st.id == "rt_dynamic_shadows") {
			push_val(kRvaRtDynamicShadows, static_cast<uint8_t>(val >= 0.5 ? 1 : 0));
		} else if (st.id == "motion_blur") {
			push_val(kRvaMotionBlur, static_cast<uint8_t>(val >= 0.5 ? 1 : 0));
		} else if (st.id == "motion_blur_scale") {
			push_val(kRvaMotionBlurScale, static_cast<float>(val));
		} else if (st.id == "sharpen_enabled") {
			push_val(kRvaSharpenEnabled, static_cast<uint8_t>(val >= 0.5 ? 1 : 0));
		} else if (st.id == "sharpen_intensity") {
			push_val(kRvaSharpenIntensity, static_cast<float>(val));
		}
	}

	// Pre-check all target addresses before writing any byte
	for (const auto& w: writes) {
		std::vector<uint8_t> probe(w.data.size());
		if (!SafeReadMem(w.addr, probe.data(), probe.size())) return false;
	}
	for (const auto& w: writes) {
		if (!SafeWriteMem(w.addr, w.data.data(), w.data.size())) return false;
	}
	ReadbackAll(s, false);
	return true;
}

} // namespace GtaVi

// ============================================================================
// Game 2: Ghost of Yotei — PPSA26344, 02.002.000
// ============================================================================
namespace Yotei {

constexpr uint64_t kRvaScalabilityTable = 0x20382e0; // 22 x 20B in writable .data
constexpr uint64_t kRvaCurrentRow       = 0x509e1b0; // int32
constexpr uint64_t kRvaRtgiByteA        = 0x53c20b0; // uint8

// Safe preset row indices (NEVER expose rows 16..21 where f16 != 0 causes characters to disappear!)
constexpr int kSafeMaxRow = 15;
constexpr std::array<int, 5> kPresetRows = {0, 4, 8, 11, 15};

std::vector<ByteSig> Fingerprints() {
	return {
	    {0x0c47c1b, {0x48, 0x63, 0x05, 0x8e, 0x65, 0x45, 0x04}},
	    {0x16278ec, {0x48, 0x63, 0x05, 0xbd, 0x68, 0xa7, 0x03}},
	    {0x13c2591, {0x48, 0x63, 0x0d, 0x18, 0xbc, 0xcd, 0x03}},
	    {0x11062d4, {0x80, 0x3d, 0xd5, 0xbd, 0x2b, 0x04, 0x01}},
	};
}

void BuildCatalog(EngineState& s) {
	s.game_name  = "Ghost of Yotei";
	s.categories = {
	    "Scalability Ladder",
	    "Geometry & LOD",
	    "Shadows",
	    "Lighting & Ray Tracing",
	};
	auto add = [&](RuntimeSetting st) { s.settings.push_back(std::move(st)); };

	add({"ladder_preset", "Scalability Ladder", "Quality Ladder Preset (Safe Rows 0-15)",
	     "Updates safe scalability rows 0-15 live in writable .data (0x20382e0). Rows 16-21 excluded to prevent disappearing character geometry.",
	     ControlKind::Selector, ApplyMode::Live,
	     {"Row 0 - Full", "Row 4 - High", "Row 8 - Medium", "Row 11 - Balanced", "Row 15 - Performance"},
	     0, 4, 1, 0, "",
	     false, 0, false, 0, false, 0, false, 0, false, 0, false, false, false, "",
	     {0x0c47c1b, 0x16278ec, 0x13c2591, 0x13a8aae}});

	add({"lod_scale", "Geometry & LOD", "Geometry LOD Scale",
	     "Independent geometry LOD multiplier applied live across safe scalability rows (0x20382e0 +0x04).",
	     ControlKind::FloatSlider, ApplyMode::Live, {}, 0.10, 1.00, 0.10, 1.00, "x",
	     false, 0, false, 0, false, 0, false, 0, false, 0, false, false, false, "",
	     {0x16278ec}});
	add({"dynamic_detail_reduce", "Geometry & LOD", "Detail Reduction Flag",
	     "Engine scalability detail-reduction switch (0x20382e0 +0x00; Off on Row 0, On on Rows 1-15).",
	     ControlKind::Toggle, ApplyMode::Live, {}, 0, 1, 1, 0, "",
	     false, 0, false, 0, false, 0, false, 0, false, 0, false, false, false, "",
	     {0x12388c7, 0x1636736}});

	add({"sun_shadow_views_delta", "Shadows", "Sun Shadow Views",
	     "Independent sun shadow cascade/view count reduction (0x20382e0 +0x08 added to base 4 views).",
	     ControlKind::Selector, ApplyMode::Live,
	     {"4 Views (+0)", "3 Views (-1)", "2 Views (-2)", "1 View (-3)"}, 0, 3, 1, 0, "",
	     false, 0, false, 0, false, 0, false, 0, false, 0, false, false, false, "",
	     {0x13c2591}});
	add({"small_caster_cull", "Shadows", "Small Shadow Caster Cull",
	     "Independent threshold for culling small shadow casters (0x20382e0 +0x0c; 0.00=Off, 0.20=Performance).",
	     ControlKind::FloatSlider, ApplyMode::Live, {}, 0.00, 0.20, 0.05, 0.00, "",
	     false, 0, false, 0, false, 0, false, 0, false, 0, false, false, false, "",
	     {0x13a8aae}});

	add({"rtgi_disable", "Lighting & Ray Tracing", "Force RTGI Off (Avoid 364 MB Arena)",
	     "Redirects all 10 verified RTGI flag reads to constant zero (0x1a4e666). Unpatched executable keeps game RTGI behavior.",
	     ControlKind::Toggle, ApplyMode::RestartRequired, {}, 0, 1, 1, 0, "",
	     false, 0, false, 0, false, 0, false, 0, true, 0.0, false, false, false, "",
	     {0x11062d4, 0x11064ba, 0x11091fa, 0x13eeb8c, 0x0c17bc0, 0x0c18652, 0x0c31e4e, 0x0c36d52, 0x0c36d78, 0x0c36de0}});
}

void ApplyStartup(EngineState& s) {
	if (auto* st = FindSetting(s, "rtgi_disable"); st && st->has_override && st->desired_value >= 0.5 && !st->conflict) {
		const std::vector<CodePatch> patches = {
		    {0x11062d4, {0x80, 0x3d, 0xd5, 0xbd, 0x2b, 0x04, 0x01}, {0x80, 0x3d, 0x8b, 0x83, 0x94, 0x00, 0x01}},
		    {0x11064ba, {0x80, 0x3d, 0xef, 0xbb, 0x2b, 0x04, 0x01}, {0x80, 0x3d, 0xa5, 0x81, 0x94, 0x00, 0x01}},
		    {0x11091fa, {0x80, 0x3d, 0xaf, 0x8e, 0x2b, 0x04, 0x00}, {0x80, 0x3d, 0x65, 0x54, 0x94, 0x00, 0x00}},
		    {0x13eeb8c, {0x80, 0x3d, 0x1d, 0x35, 0xfd, 0x03, 0x01}, {0x80, 0x3d, 0xd3, 0xfa, 0x65, 0x00, 0x01}},
		    {0x0c17bc0, {0x80, 0x3d, 0xe9, 0xa4, 0x7a, 0x04, 0x01}, {0x80, 0x3d, 0x9f, 0x6a, 0xe3, 0x00, 0x01}},
		    {0x0c18652, {0x80, 0x3d, 0x57, 0x9a, 0x7a, 0x04, 0x00}, {0x80, 0x3d, 0x0d, 0x60, 0xe3, 0x00, 0x00}},
		    {0x0c31e4e, {0x80, 0x3d, 0x5b, 0x02, 0x79, 0x04, 0x01}, {0x80, 0x3d, 0x11, 0xc8, 0xe1, 0x00, 0x01}},
		    {0x0c36d52, {0x80, 0x3d, 0x57, 0xb3, 0x78, 0x04, 0x00}, {0x80, 0x3d, 0x0d, 0x79, 0xe1, 0x00, 0x00}},
		    {0x0c36d78, {0x80, 0x3d, 0x31, 0xb3, 0x78, 0x04, 0x01}, {0x80, 0x3d, 0xe7, 0x78, 0xe1, 0x00, 0x01}},
		    {0x0c36de0, {0x80, 0x3d, 0xc9, 0xb2, 0x78, 0x04, 0x01}, {0x80, 0x3d, 0x7f, 0x78, 0xe1, 0x00, 0x01}},
		};
		if (ApplyStartupCodePatches(s, patches)) {
			st->applied_at_startup = true;
			st->startup_value      = 1.0;
			::printf("[GraphicsSettings] Ghost of Yotei startup applied rtgi_disable (10/10 sites)\n");
		}
	}
}

bool TryCaptureOriginals(EngineState& s) {
	if (s.yotei.ready) return true;
	if (!InsideModule(s, kRvaScalabilityTable, sizeof(s.yotei.rows))) return false;
	if (!SafeReadMem(s.base_vaddr + kRvaScalabilityTable, s.yotei.rows.data(), sizeof(s.yotei.rows))) return false;
	// Verify expected stock Row 0 (lod=1.0, delta=0, cull=0.0, mask=0) and Row 15 (lod=0.1, delta=-3, cull=0.2, mask=0)
	if (std::fabs(s.yotei.rows[0].lod_scale - 1.0f) > 1e-3f || s.yotei.rows[0].cull_mask != 0 ||
	    std::fabs(s.yotei.rows[15].lod_scale - 0.1f) > 1e-3f || s.yotei.rows[15].sun_shadow_delta != -3 ||
	    s.yotei.rows[15].cull_mask != 0) {
		return false;
	}
	s.yotei.ready = true;
	return true;
}

YoteiRow ComputeTargetRow(const EngineState& s, int row_idx) {
	YoteiRow out = s.yotei.rows[static_cast<size_t>(std::clamp(row_idx, 0, kSafeMaxRow))];
	if (const auto* preset = FindSetting(s, "ladder_preset"); preset && preset->has_override && !preset->conflict) {
		const int p = std::clamp(static_cast<int>(std::llround(preset->desired_value)), 0, 4);
		out = s.yotei.rows[static_cast<size_t>(kPresetRows[static_cast<size_t>(p)])];
	}
	if (const auto* lod = FindSetting(s, "lod_scale"); lod && lod->has_override && !lod->conflict) {
		out.lod_scale = static_cast<float>(lod->desired_value);
	}
	if (const auto* f0 = FindSetting(s, "dynamic_detail_reduce"); f0 && f0->has_override && !f0->conflict) {
		out.f0 = f0->desired_value >= 0.5 ? 1 : 0;
	}
	if (const auto* sv = FindSetting(s, "sun_shadow_views_delta"); sv && sv->has_override && !sv->conflict) {
		out.sun_shadow_delta = -std::clamp(static_cast<int>(std::llround(sv->desired_value)), 0, 3);
	}
	if (const auto* cull = FindSetting(s, "small_caster_cull"); cull && cull->has_override && !cull->conflict) {
		out.small_caster_cull = static_cast<float>(cull->desired_value);
	}
	// Safety invariant: NEVER allow non-zero character cull mask on safe rows 0..15!
	out.cull_mask = 0;
	return out;
}

void ReadbackAll(EngineState& s, bool capture_originals) {
	if (!s.yotei.ready) return;
	int32_t active_row = 0;
	SafeRead(s.base_vaddr + kRvaCurrentRow, &active_row);
	const int safe_row = std::clamp(active_row, 0, kSafeMaxRow);
	YoteiRow cur {};
	if (!SafeRead(s.base_vaddr + kRvaScalabilityTable + static_cast<uint64_t>(safe_row) * sizeof(YoteiRow), &cur)) {
		return;
	}
	const YoteiRow expected = ComputeTargetRow(s, safe_row);

	auto set_eff = [&](const char* id, double val, double expected_val) {
		if (auto* st = FindSetting(s, id)) {
			st->effective_known = true;
			st->effective_value = val;
			if (capture_originals && !st->original_known) {
				st->original_known = true;
				st->original_value = val;
			}
			if (st->apply_mode == ApplyMode::Live && st->has_override && !st->conflict) {
				st->overwritten_by_game = !ValuesEqual(*st, val, expected_val);
			} else {
				st->overwritten_by_game = false;
			}
		}
	};

	// Match active row values strictly against our verified preset rows (never guess Row 0!)
	int matched_preset = -1;
	for (int p = 0; p < 5; ++p) {
		const auto& pr = s.yotei.rows[static_cast<size_t>(kPresetRows[static_cast<size_t>(p)])];
		if (cur.f0 == pr.f0 && std::fabs(cur.lod_scale - pr.lod_scale) < 0.02f &&
		    cur.sun_shadow_delta == pr.sun_shadow_delta &&
		    std::fabs(cur.small_caster_cull - pr.small_caster_cull) < 0.01f) {
			matched_preset = p;
			break;
		}
	}
	const bool any_child_override = [&]() {
		for (const char* cid: {"lod_scale", "dynamic_detail_reduce", "sun_shadow_views_delta", "small_caster_cull"}) {
			if (const auto* c = FindSetting(s, cid); c && c->has_override && !c->conflict) return true;
		}
		return false;
	}();
	if (matched_preset >= 0) {
		set_eff("ladder_preset", matched_preset,
		        FindSetting(s, "ladder_preset") ? FindSetting(s, "ladder_preset")->desired_value : 0.0);
	}
	if (any_child_override) {
		if (auto* lp = FindSetting(s, "ladder_preset")) lp->overwritten_by_game = false;
	}
	set_eff("lod_scale", cur.lod_scale, expected.lod_scale);
	set_eff("dynamic_detail_reduce", cur.f0 != 0 ? 1.0 : 0.0, expected.f0 != 0 ? 1.0 : 0.0);
	set_eff("sun_shadow_views_delta", std::clamp(-cur.sun_shadow_delta, 0, 3), std::clamp(-expected.sun_shadow_delta, 0, 3));
	set_eff("small_caster_cull", cur.small_caster_cull, expected.small_caster_cull);

	if (auto* rtgi = FindSetting(s, "rtgi_disable")) {
		rtgi->effective_known = true;
		rtgi->effective_value = rtgi->applied_at_startup ? 1.0 : 0.0;
	}
}

bool ApplyLiveTransaction(EngineState& s) {
	if (!s.yotei.ready) return false;
	const bool any_table_override = std::any_of(s.settings.begin(), s.settings.end(), [](const RuntimeSetting& st) {
		return st.apply_mode == ApplyMode::Live && st.has_override && !st.conflict;
	});
	std::array<YoteiRow, kSafeMaxRow + 1> block {};
	for (int r = 0; r <= kSafeMaxRow; ++r) {
		block[static_cast<size_t>(r)] = any_table_override ? ComputeTargetRow(s, r) : s.yotei.rows[static_cast<size_t>(r)];
	}
	// Atomic write of all 16 safe rows (320 bytes) into writable .data; rows 16..21 untouched!
	if (!SafeWriteMem(s.base_vaddr + kRvaScalabilityTable, block.data(), sizeof(block))) return false;
	ReadbackAll(s, false);
	return true;
}

} // namespace Yotei

// ============================================================================
// Game 3: Demon's Souls — PPSA01341, 01.007.000 (Bluepoint Engine)
// ============================================================================
namespace DemonsSouls {

constexpr uint64_t kRvaRenderConfigPtr = 0x26d22f0;

struct ConvarSpec {
	const char* id;
	const char* category;
	const char* label;
	const char* convar_name;
	const char* desc;
	uint64_t    convar_obj_rva;
	uint32_t    field_offset;
};

constexpr ConvarSpec kSpecs[] = {
    {"sun_shadows", "Shadows", "Sun / Cascade Shadows", "r_enableCascadeShadows",
     "Direct sun directional cascade shadows (r_enableCascadeShadows).", 0x2f1cce0, 0xcd},
    {"contact_shadows", "Shadows", "Contact Shadows", "r_contactShadowsEnabled",
     "Screen-space contact shadows (r_contactShadowsEnabled).", 0x2f1c300, 0x91},
    {"torch_shadows", "Shadows", "Torch / Spot Shadows", "r_enableSpotShadows",
     "Local torch and spot-light shadows (r_enableSpotShadows).", 0x2f1a190, 0xf0},
    {"volumetric_fog", "Atmosphere & Lighting", "Volumetric Fog", "fog_enable",
     "Volumetric fog pass (fog_enable).", 0x2f27c98, 0x8e0},
    {"bloom", "Post-Processing", "Bloom", "r_bloomEnable",
     "Post-process HDR bloom (r_bloomEnable).", 0x2f0ba58, 0xa50},
    {"depth_of_field", "Post-Processing", "Depth of Field", "r_dofEnable",
     "Camera depth-of-field blur (r_dofEnable).", 0x2f0c718, 0xc08},
    {"film_grain", "Post-Processing", "Film Grain", "filmGrain_enable",
     "Post-process film grain overlay (filmGrain_enable).", 0x2f12f38, 0xc28},
};

std::vector<ByteSig> Fingerprints() {
	return {
	    {0x95f516, {0xba, 0xe0, 0x08, 0x00, 0x00, 0x48, 0x03, 0x15}},
	    {0x9476d4, {0xba, 0xcd, 0x00, 0x00, 0x00, 0x48, 0x03, 0x15}},
	    {0x921105, {0xba, 0x50, 0x0a, 0x00, 0x00, 0x48, 0x03, 0x15}},
	    {0x925bbf, {0xba, 0x28, 0x0c, 0x00, 0x00, 0x48, 0x03, 0x15}},
	};
}

void BuildCatalog(EngineState& s) {
	s.game_name  = "Demon's Souls";
	s.categories = {"Shadows", "Atmosphere & Lighting", "Post-Processing"};
	for (const auto& sp: kSpecs) {
		RuntimeSetting st;
		st.id          = sp.id;
		st.category    = sp.category;
		st.label       = sp.label;
		st.description = sp.desc;
		st.kind        = ControlKind::Toggle;
		st.apply_mode  = ApplyMode::Live;
		st.min_value   = 0.0;
		st.max_value   = 1.0;
		st.step        = 1.0;
		st.stock_hint  = 1.0;
		s.settings.push_back(std::move(st));
	}
}

std::string BuildExtraCmdlineArgs(const EngineState& s) {
	if (s.game != GameId::DemonsSouls || !s.supported) return {};
	std::string out;
	for (const auto& sp: kSpecs) {
		const auto* st = FindSetting(s, sp.id);
		// Only inject startup-only (RestartRequired) convars via packagecmdlineargs.txt;
		// Live convars are captured untouched at first frame so original mode defaults are always exact!
		if (st && st->apply_mode != ApplyMode::Live && st->has_override && !st->conflict) {
			out += "+";
			out += sp.convar_name;
			out += "=";
			out += (st->desired_value >= 0.5 ? "true\n" : "false\n");
		}
	}
	return out;
}

bool TryCaptureOriginals(EngineState& s) {
	// Wait until Bluepoint's first render-graph/pipeline init frames complete (~60 flips) before
	// touching live ConVars so saved overrides never collide with boot frame-1 GPU init!
	if (s.flip_count < 60) return false;
	if (s.demons.ready) return true;
	uint64_t cfg_ptr = 0;
	if (!SafeRead(s.base_vaddr + kRvaRenderConfigPtr, &cfg_ptr) || cfg_ptr < 0x10000ull) return false;
	// Verify the render config struct is mapped writable through the highest convar offset (0xc28).
	if (!IsGuestRangeAccessible(cfg_ptr, 0xc30, true)) return false;
	// Wait until Bluepoint's static ConVar defaults have initialized (all 7 bytes valid booleans, at least 1 set).
	int ones = 0;
	for (const auto& sp: kSpecs) {
		uint8_t v = 0xff;
		if (!SafeRead(cfg_ptr + sp.field_offset, &v) || v > 1) return false;
		if (v == 1) ones++;
	}
	if (ones == 0) return false;
	s.demons.struct_ptr = cfg_ptr;
	s.demons.ready      = true;
	return true;
}

void ReadbackAll(EngineState& s, bool capture_originals) {
	if (!s.demons.ready) return;
	for (const auto& sp: kSpecs) {
		uint8_t v = 0;
		if (!SafeRead(s.demons.struct_ptr + sp.field_offset, &v)) continue;
		if (auto* st = FindSetting(s, sp.id)) {
			const double eff = v != 0 ? 1.0 : 0.0;
			st->effective_known = true;
			st->effective_value = eff;
			if (capture_originals && !st->original_known && !st->applied_at_startup) {
				st->original_known = true;
				st->original_value = eff;
			}
			if (st->has_override && !st->conflict) {
				st->overwritten_by_game = !ValuesEqual(*st, eff, st->desired_value);
			} else {
				st->overwritten_by_game = false;
			}
		}
	}
}

bool ApplyLiveTransaction(EngineState& s) {
	if (!s.demons.ready) return false;
	// Pre-validate all target addresses first
	for (const auto& sp: kSpecs) {
		uint8_t probe = 0;
		if (!SafeRead(s.demons.struct_ptr + sp.field_offset, &probe)) return false;
	}
	for (const auto& sp: kSpecs) {
		const auto* st = FindSetting(s, sp.id);
		if (!st || st->conflict) continue;
		if (!st->has_override && !st->original_known) continue;
		const uint8_t target = (st->has_override ? st->desired_value : st->original_value) >= 0.5 ? 1u : 0u;
		if (!SafeWrite(s.demons.struct_ptr + sp.field_offset, target)) return false;
	}
	ReadbackAll(s, false);
	return true;
}

} // namespace DemonsSouls

// ============================================================================
// Game 4: Astro Bot — PPSA21567, 01.018.000 (Team ASOBI Engine)
// ============================================================================
namespace AstroBot {

constexpr uint64_t kRvaGlobalConfigPtr = 0xf372cf8;

struct FieldSpec {
	const char* id;
	const char* category;
	const char* label;
	const char* desc;
	ControlKind kind;
	uint32_t    offset;
	double      min_v;
	double      max_v;
	double      step;
	double      stock_hint;
	const char* suffix;
};

constexpr FieldSpec kFields[] = {
    {"disable_global_mip_bias", "Texture & Shading", "Disable Global Mip Bias",
     "Disables engine global texture mip LOD bias (0xf372cf8 -> +0x308ad9; consumers 0x7087f1c, 0x739e18e).",
     ControlKind::Toggle, 0x308ad9, 0.0, 1.0, 1.0, 0.0, ""},
    {"specular_aa", "Texture & Shading", "Specular Anti-Aliasing",
     "Toggles specular anti-aliasing (0xf372cf8 -> +0x308add; consumer 0x73418dc).",
     ControlKind::Toggle, 0x308add, 0.0, 1.0, 1.0, 1.0, ""},
    {"conservative_tonemap_sdr", "Texture & Shading", "Conservative Tonemap (SDR)",
     "Switches SDR tonemapping curve (0xf372cf8 -> +0x308ad4; consumers 0x7371ab5, 0x737e8d4, 0x744da84).",
     ControlKind::Toggle, 0x308ad4, 0.0, 1.0, 1.0, 0.0, ""},
    {"fluid_rendering", "Fluids, Water & Particles", "Fluid Rendering",
     "Enables or disables dynamic fluid rendering pass (0xf372cf8 -> +0x308acd; 4 renderer consumers).",
     ControlKind::Toggle, 0x308acd, 0.0, 1.0, 1.0, 1.0, ""},
    {"fluid_blob_scale", "Fluids, Water & Particles", "Fluid Blob Scale",
     "Scales fluid simulation metaball/blob size (0xf372cf8 -> +0x308aa8; engine bounds 0.01..4.0).",
     ControlKind::FloatSlider, 0x308aa8, 0.25, 2.00, 0.05, 0.70, "x"},
    {"particle_rendering", "Fluids, Water & Particles", "Particle Rendering",
     "Enables or disables particle rendering pass (0xf372cf8 -> +0x308ad0; consumer 0x739d4f5).",
     ControlKind::Toggle, 0x308ad0, 0.0, 1.0, 1.0, 1.0, ""},
    {"water_frustum_cull", "Fluids, Water & Particles", "Water Volume Frustum Culling",
     "Frustum culling for water volumes (0xf372cf8 -> +0x308b08; 3 renderer consumers).",
     ControlKind::Toggle, 0x308b08, 0.0, 1.0, 1.0, 1.0, ""},
    {"water_occlusion_query", "Fluids, Water & Particles", "Water Volume Occlusion Query",
     "GPU occlusion queries for water volumes (0xf372cf8 -> +0x308ade; consumer 0x748c721).",
     ControlKind::Toggle, 0x308ade, 0.0, 1.0, 1.0, 1.0, ""},
};

std::vector<ByteSig> Fingerprints() {
	return {
	    {0x0c62a77, {0x48, 0x8b, 0x05, 0x7a, 0x02, 0x71, 0x0e}},
	    {0x703e5d4, {0xba, 0xd9, 0x8a, 0x30, 0x00, 0x48, 0x03, 0x15}},
	    {0x703e798, {0xba, 0xa8, 0x8a, 0x30, 0x00, 0x48, 0x03, 0x15}},
	};
}

void BuildCatalog(EngineState& s) {
	s.game_name  = "ASTRO BOT";
	s.categories = {"Texture & Shading", "Fluids, Water & Particles"};
	for (const auto& f: kFields) {
		RuntimeSetting st;
		st.id          = f.id;
		st.category    = f.category;
		st.label       = f.label;
		st.description = f.desc;
		st.kind        = f.kind;
		st.apply_mode  = ApplyMode::Live;
		st.min_value   = f.min_v;
		st.max_value   = f.max_v;
		st.step        = f.step;
		st.stock_hint  = f.stock_hint;
		st.unit_suffix = f.suffix;
		s.settings.push_back(std::move(st));
	}
}

bool TryCaptureOriginals(EngineState& s) {
	if (s.flip_count < 30) return false;
	if (s.astro.ready) return true;
	uint64_t cfg = 0;
	if (!SafeRead(s.base_vaddr + kRvaGlobalConfigPtr, &cfg) || cfg < 0x10000ull) return false;
	float blob = 0.0f;
	uint8_t fluid = 0;
	if (!SafeRead(cfg + 0x308aa8, &blob) || !SafeRead(cfg + 0x308acd, &fluid)) return false;
	if (!std::isfinite(blob) || blob < 0.005f || blob > 10.0f) return false;
	s.astro.cfg_ptr = cfg;
	s.astro.ready   = true;
	return true;
}

void ReadbackAll(EngineState& s, bool capture_originals) {
	if (!s.astro.ready) return;
	for (const auto& f: kFields) {
		double eff = 0.0;
		if (f.kind == ControlKind::FloatSlider) {
			float v = 0.0f;
			if (!SafeRead(s.astro.cfg_ptr + f.offset, &v) || !std::isfinite(v)) continue;
			eff = v;
		} else {
			uint8_t v = 0;
			if (!SafeRead(s.astro.cfg_ptr + f.offset, &v)) continue;
			eff = v != 0 ? 1.0 : 0.0;
		}
		if (auto* st = FindSetting(s, f.id)) {
			st->effective_known = true;
			st->effective_value = eff;
			if (capture_originals && !st->original_known) {
				st->original_known = true;
				st->original_value = eff;
			}
			if (st->has_override && !st->conflict) {
				st->overwritten_by_game = !ValuesEqual(*st, eff, st->desired_value);
			} else {
				st->overwritten_by_game = false;
			}
		}
	}
}

bool ApplyLiveTransaction(EngineState& s) {
	if (!s.astro.ready) return false;
	for (const auto& f: kFields) {
		uint32_t probe = 0;
		if (!SafeRead(s.astro.cfg_ptr + f.offset, &probe)) return false;
	}
	for (const auto& f: kFields) {
		const auto* st = FindSetting(s, f.id);
		if (!st || st->conflict) continue;
		if (!st->has_override && !st->original_known) continue;
		const double val = st->has_override ? st->desired_value : st->original_value;
		if (f.kind == ControlKind::FloatSlider) {
			const float fv = static_cast<float>(val);
			if (!SafeWrite(s.astro.cfg_ptr + f.offset, fv)) return false;
		} else {
			const uint8_t bv = val >= 0.5 ? 1u : 0u;
			if (!SafeWrite(s.astro.cfg_ptr + f.offset, bv)) return false;
		}
	}
	ReadbackAll(s, false);
	return true;
}

} // namespace AstroBot

// ============================================================================
// Marvel's Wolverine (PPSA03671 01.001.005) — Static Renderer Globals & Frame Table
// ============================================================================
namespace Wolverine {

// Verified against eboot.bin sha256 3f15c99ec93aaf827b2d0338ee730400be12ebc7c20ebfe76773597d015f5497.
// Static renderer globals in .bss (0xbeab...) and frame-rate table in .data (0x9b7c0c8).
constexpr uint64_t kRvaRtAdvanced848 = 0xbeab848; // uint8_t (0=Off, 1=On)
constexpr uint64_t kRvaRtAdvanced818 = 0xbeab818; // uint8_t (0=Off, 1=On)
constexpr uint64_t kRvaRtAdvanced810 = 0xbeab810; // uint32_t (0=Off, 3=On)
constexpr uint64_t kRvaFidelityFps   = 0x9b7c0c8; // float in 0x9b7c060 row 6 (stock 30.0f)

enum class FieldKind : uint8_t {
	BoolDirect,      // uint8_t: 1 = Enabled, 0 = Disabled
	BoolDisableFlag, // uint8_t: 0 = Enabled, 1 = Disabled (engine disable flag)
	FloatScale,      // float intensity multiplier (0.0..1.0)
	RtAdvancedGroup, // atomic triple (0xbeab848, 0xbeab818, 0xbeab810)
	FidelityFpsSel,  // float 30/40/60 at 0x9b7c0c8
};

struct FieldSpec {
	const char* id;
	const char* category;
	const char* label;
	const char* desc;
	ControlKind kind;
	FieldKind   field_kind;
	uint64_t    rva;
	double      min_v;
	double      max_v;
	double      step;
	double      stock_hint;
	const char* suffix;
};

constexpr FieldSpec kFields[] = {
    // 1. Lighting & Reflections
    {"ambient_occlusion", "Lighting & Reflections", "Ambient Occlusion (SSAO / XeGTAO)",
     "Enables or disables screen-space ambient occlusion (0xbeab6dd disable flag; consumer 0x3ec0973 -> AO/SSAO 0x3cdca4b).",
     ControlKind::Toggle, FieldKind::BoolDisableFlag, 0xbeab6dd, 0.0, 1.0, 1.0, 1.0, ""},
    {"reflections", "Lighting & Reflections", "Screen-Space & RT Reflections",
     "Enables or disables reflection passes (0xbeab6e1 disable flag; gates SSR 0x3d18672, BlendedRayTracing 0x3d18743, RayTracingReflections 0x3ee83ba).",
     ControlKind::Toggle, FieldKind::BoolDisableFlag, 0xbeab6e1, 0.0, 1.0, 1.0, 1.0, ""},
    {"rt_reflections", "Lighting & Reflections", "Ray-Traced Reflections (Hardware RT)",
     "Toggles hardware ray-traced reflections flag (0xbeab816; consumers 0x3cc42e7, 0x3ede0fe, 0x3ee4451, 0x3effc25).",
     ControlKind::Toggle, FieldKind::BoolDirect, 0xbeab816, 0.0, 1.0, 1.0, 1.0, ""},
    {"rt_advanced", "Lighting & Reflections", "Advanced Ray Tracing (RT Shadows & AO)",
     "Atomically toggles advanced RT flags (0xbeab848, 0xbeab818, 0xbeab810; PlayerSettingsSystemShared 0x4ace17d..0x4ace216).",
     ControlKind::Toggle, FieldKind::RtAdvancedGroup, kRvaRtAdvanced848, 0.0, 1.0, 1.0, 0.0, ""},

    // 2. Atmosphere & Fog
    {"volumetric_fog", "Atmosphere & Fog", "Volumetric Fog",
     "Enables or disables volumetric fog pass (0xbeab70d disable flag; consumer 0x3ec08c1 -> VolumetricFogInitialize 0x3b2542d).",
     ControlKind::Toggle, FieldKind::BoolDisableFlag, 0xbeab70d, 0.0, 1.0, 1.0, 1.0, ""},
    {"atmospheric_fog", "Atmosphere & Fog", "Atmospheric / Distance Fog",
     "Enables or disables global distance & volumetric fog (0xbeab70c disable flag; consumer 0x3ec0898 -> Fog 0x3b27f06).",
     ControlKind::Toggle, FieldKind::BoolDisableFlag, 0xbeab70c, 0.0, 1.0, 1.0, 1.0, ""},

    // 3. Post-Processing
    {"bloom", "Post-Processing", "Bloom",
     "Enables or disables HDR bloom (0xbeab70b -no_bloom flag; consumers 0x3ec020d, 0x3ec0861 -> ToneMap 0x3ecd728).",
     ControlKind::Toggle, FieldKind::BoolDisableFlag, 0xbeab70b, 0.0, 1.0, 1.0, 1.0, ""},
    {"depth_of_field", "Post-Processing", "Depth of Field",
     "Enables or disables camera depth-of-field blur (0xbeab719 disable flag; consumers 0x3ec08f9, 0x3fb462b).",
     ControlKind::Toggle, FieldKind::BoolDisableFlag, 0xbeab719, 0.0, 1.0, 1.0, 1.0, ""},
    {"motion_blur_strength", "Post-Processing", "Motion Blur Strength",
     "Scales camera & object motion blur intensity (0xbeab4e0; consumer 0x3ec0ae0 -> [pp+0x308]; 0.00 disables motion blur).",
     ControlKind::FloatSlider, FieldKind::FloatScale, 0xbeab4e0, 0.0, 1.0, 0.10, 1.0, "x"},
    {"film_grain_strength", "Post-Processing", "Film Grain Strength",
     "Scales post-process film grain intensity (0xbeab4ec; consumer 0x3ec0b04 -> ToneMap 0x3ecfca2; 0.00 disables film grain).",
     ControlKind::FloatSlider, FieldKind::FloatScale, 0xbeab4ec, 0.0, 1.0, 0.10, 1.0, "x"},
    {"chromatic_aberration", "Post-Processing", "Chromatic Aberration",
     "Enables or disables lens chromatic aberration (0xbeab4e9; consumer 0x3ec0b31 -> ToneMap 0x3ecef7d).",
     ControlKind::Toggle, FieldKind::BoolDirect, 0xbeab4e9, 0.0, 1.0, 1.0, 1.0, ""},
    {"vignette", "Post-Processing", "Vignette",
     "Enables or disables screen-edge vignette darkening (0xbeab716 disable flag; consumer 0x3ec087b -> ToneMap 0x3ecfd35).",
     ControlKind::Toggle, FieldKind::BoolDisableFlag, 0xbeab716, 0.0, 1.0, 1.0, 1.0, ""},

    // 4. Display & Frame Pacing
    {"fidelity_fps_target", "Display & Frame Pacing", "Fidelity Mode Target FPS",
     "Adjusts Fidelity mode target frame rate in the frame-rate table (0x9b7c0c8; stock 30 FPS). Detects conflict with 60 FPS cheat.",
     ControlKind::Selector, FieldKind::FidelityFpsSel, kRvaFidelityFps, 0.0, 2.0, 1.0, 0.0, ""},
};

std::vector<ByteSig> Fingerprints() {
	// Strictly immutable .text instructions (never patched by community cheats or render presets).
	return {
	    {0x4acde5b, {0xc5, 0xfa, 0x11, 0x15, 0x7d, 0xd6, 0x3d, 0x07}}, // vmovss [0xbeab4e0], xmm2
	    {0x4acdec2, {0xc5, 0xfa, 0x11, 0x15, 0x22, 0xd6, 0x3d, 0x07}}, // vmovss [0xbeab4ec], xmm2
	    {0x4acdf08, {0x0f, 0x94, 0x05, 0x0a, 0xd8, 0x3d, 0x07}},       // sete   [0xbeab719]
	    {0x3ec0861, {0x40, 0x0a, 0x35, 0xa3, 0xae, 0xfe, 0x07}},       // or     sil, [0xbeab70b]
	    {0x3ec08c1, {0x0f, 0xb6, 0x35, 0x45, 0xae, 0xfe, 0x07}},       // movzx  esi, byte [0xbeab70d]
	    {0x3ec0973, {0x80, 0x3d, 0x63, 0xad, 0xfe, 0x07, 0x00}},       // cmp    byte [0xbeab6dd], 0
	    {0x3ec09b6, {0x80, 0x3d, 0x24, 0xad, 0xfe, 0x07, 0x01}},       // cmp    byte [0xbeab6e1], 1
	    {0x3f846cb, {0x48, 0x8d, 0x15, 0x8e, 0x79, 0xbf, 0x05}},       // lea    rdx, [0x9b7c060]
	    {0x4ace204, {0x88, 0x05, 0x3e, 0xd6, 0x3d, 0x07, 0x88, 0x05, 0x08, 0xd6, 0x3d, 0x07, 0x89, 0x0d, 0xfa, 0xd5, 0x3d, 0x07}},
	};
}

double FpsFloatToChoice(float fps) {
	if (fps >= 50.0f) return 2.0; // 60 FPS
	if (fps >= 35.0f) return 1.0; // 40 FPS
	return 0.0;                   // 30 FPS (Stock)
}

float ChoiceToFpsFloat(double choice) {
	const int idx = std::clamp(static_cast<int>(std::llround(choice)), 0, 2);
	if (idx == 2) return 60.0f;
	if (idx == 1) return 40.0f;
	return 30.0f;
}

void BuildCatalog(EngineState& s) {
	s.game_name  = "Marvel's Wolverine";
	s.categories = {"Lighting & Reflections", "Atmosphere & Fog", "Post-Processing", "Display & Frame Pacing"};
	for (const auto& f: kFields) {
		RuntimeSetting st;
		st.id          = f.id;
		st.category    = f.category;
		st.label       = f.label;
		st.description = f.desc;
		st.kind        = f.kind;
		st.apply_mode  = ApplyMode::Live;
		st.min_value   = f.min_v;
		st.max_value   = f.max_v;
		st.step        = f.step;
		st.stock_hint  = f.stock_hint;
		st.unit_suffix = f.suffix;
        if (st.id == "bloom") st.conflicting_cheat_names = {"No Bloom", "No Bloom (ZiZc3)"};
        if (st.id == "depth_of_field") st.conflicting_cheat_names = {"No depth of field", "No depth of field (TeeKay87)", "No depth of field (ZiZc3)"};
        if (st.id == "motion_blur_strength") st.conflicting_cheat_names = {"No Motion Blur", "No Motion Blur (TeeKay87)", "No Motion Blur (ZiZc3)"};
        if (st.id == "vignette") st.conflicting_cheat_names = {"No Vignette", "No Vignette (ZiZc3)"};
        if (f.field_kind == FieldKind::FidelityFpsSel) {
			st.choices                 = {"30 FPS (Stock)", "40 FPS", "60 FPS"};
			st.watched_rvas            = {kRvaFidelityFps};
			st.conflicting_cheat_names = {"60 FPS (60 Hz) (zer0day)", "60 FPS (TeeKay87)", "40 FPS (TeeKay87)", "Unlock FPS (ZiZc3, Criminal, HSgod)", "60 FPS", "40 FPS", "Unlock FPS"};
		}
		s.settings.push_back(std::move(st));
	}
}

bool TryCaptureOriginals(EngineState& s) {
	if (s.flip_count < 30) return false;
	if (s.wolverine.ready) return true;
	float fps = 0.0f;
	float mb  = 0.0f;
	float fg  = 0.0f;
	if (!InsideModule(s, kRvaFidelityFps, sizeof(float)) || !InsideModule(s, kRvaRtAdvanced848, 1)) return false;
	if (!SafeRead(s.base_vaddr + kRvaFidelityFps, &fps) || !std::isfinite(fps) || fps < 15.0f || fps > 240.0f) return false;
	if (!SafeRead(s.base_vaddr + 0xbeab4e0, &mb) || !std::isfinite(mb)) return false;
	if (!SafeRead(s.base_vaddr + 0xbeab4ec, &fg) || !std::isfinite(fg)) return false;
	uint8_t  v848 = 0, v818 = 0;
	uint32_t v810 = 0;
	if (!SafeRead(s.base_vaddr + kRvaRtAdvanced848, &v848) ||
	    !SafeRead(s.base_vaddr + kRvaRtAdvanced818, &v818) ||
	    !SafeRead(s.base_vaddr + kRvaRtAdvanced810, &v810)) {
		return false;
	}
	s.wolverine.orig_rt_848 = v848;
	s.wolverine.orig_rt_818 = v818;
	s.wolverine.orig_rt_810 = v810;
	s.wolverine.ready       = true;
	return true;
}

void ReadbackAll(EngineState& s, bool capture_originals) {
	if (!s.wolverine.ready) return;
	for (const auto& f: kFields) {
		double eff = 0.0;
		bool   ok  = false;
		switch (f.field_kind) {
			case FieldKind::BoolDirect: {
				uint8_t v = 0;
				ok        = SafeRead(s.base_vaddr + f.rva, &v);
				eff       = v != 0 ? 1.0 : 0.0;
				break;
			}
			case FieldKind::BoolDisableFlag: {
				uint8_t v = 0;
				ok        = SafeRead(s.base_vaddr + f.rva, &v);
				eff       = v == 0 ? 1.0 : 0.0;
				break;
			}
			case FieldKind::FloatScale: {
				float v = 0.0f;
				ok      = SafeRead(s.base_vaddr + f.rva, &v) && std::isfinite(v);
				eff     = v;
				break;
			}
			case FieldKind::RtAdvancedGroup: {
				uint8_t  v848 = 0, v818 = 0;
				uint32_t v810 = 0;
				ok            = SafeRead(s.base_vaddr + kRvaRtAdvanced848, &v848) &&
				                SafeRead(s.base_vaddr + kRvaRtAdvanced818, &v818) &&
				                SafeRead(s.base_vaddr + kRvaRtAdvanced810, &v810);
				// In Performance mode the game sets 0xbeab810 = 3 while keeping 0xbeab848 = 0 and 0xbeab818 = 0,
				// so only the two boolean RT flags indicate whether Advanced Ray Tracing is active.
				eff = (v848 != 0 || v818 != 0) ? 1.0 : 0.0;
				break;
			}
			case FieldKind::FidelityFpsSel: {
				float v = 0.0f;
				ok      = SafeRead(s.base_vaddr + f.rva, &v) && std::isfinite(v) && v >= 15.0f && v <= 240.0f;
				eff     = FpsFloatToChoice(v);
				break;
			}
		}
		if (!ok) continue;
		if (auto* st = FindSetting(s, f.id)) {
			st->effective_known = true;
			st->effective_value = eff;
			if (capture_originals && !st->original_known) {
				st->original_known = true;
				st->original_value = eff;
			}
			if (st->has_override && !st->conflict) {
				st->overwritten_by_game = !ValuesEqual(*st, eff, st->desired_value);
			} else {
				st->overwritten_by_game = false;
			}
		}
	}
}

bool ApplyLiveTransaction(EngineState& s) {
	if (!s.wolverine.ready) return false;
	// Pre-validate every writable address before modifying a single byte.
	for (const auto& f: kFields) {
		const size_t sz = (f.field_kind == FieldKind::FloatScale || f.field_kind == FieldKind::FidelityFpsSel) ? 4u : 1u;
		if (!IsGuestRangeAccessible(s.base_vaddr + f.rva, sz, true)) return false;
	}
	if (!IsGuestRangeAccessible(s.base_vaddr + kRvaRtAdvanced818, 1, true) ||
	    !IsGuestRangeAccessible(s.base_vaddr + kRvaRtAdvanced810, 4, true)) {
		return false;
	}

	for (const auto& f: kFields) {
		const auto* st = FindSetting(s, f.id);
		if (!st || st->conflict) continue;
		if (!st->has_override && !st->original_known) continue;
		const double val = st->has_override ? st->desired_value : st->original_value;
		switch (f.field_kind) {
			case FieldKind::BoolDirect: {
				const uint8_t bv = val >= 0.5 ? 1u : 0u;
				if (!SafeWrite(s.base_vaddr + f.rva, bv)) return false;
				break;
			}
			case FieldKind::BoolDisableFlag: {
				const uint8_t bv = val >= 0.5 ? 0u : 1u;
				if (!SafeWrite(s.base_vaddr + f.rva, bv)) return false;
				break;
			}
			case FieldKind::FloatScale: {
				const float fv = static_cast<float>(val);
				if (!SafeWrite(s.base_vaddr + f.rva, fv)) return false;
				break;
			}
			case FieldKind::RtAdvancedGroup: {
				const uint8_t  v848 = st->has_override ? (val >= 0.5 ? 1u : 0u) : s.wolverine.orig_rt_848;
				const uint8_t  v818 = st->has_override ? (val >= 0.5 ? 1u : 0u) : s.wolverine.orig_rt_818;
				const uint32_t v810 = st->has_override ? (val >= 0.5 ? 3u : 0u) : s.wolverine.orig_rt_810;
				if (!SafeWrite(s.base_vaddr + kRvaRtAdvanced848, v848) ||
				    !SafeWrite(s.base_vaddr + kRvaRtAdvanced818, v818) ||
				    !SafeWrite(s.base_vaddr + kRvaRtAdvanced810, v810)) {
					return false;
				}
				break;
			}
			case FieldKind::FidelityFpsSel: {
				const float fv = ChoiceToFpsFloat(val);
				if (!SafeWrite(s.base_vaddr + f.rva, fv)) return false;
				break;
			}
		}
	}
	ReadbackAll(s, false);
	return true;
}

} // namespace Wolverine

// ============================================================================
// Shared Dispatch Helpers
// ============================================================================

void UpdatePendingRestartFlags(EngineState& s) {
	for (auto& st: s.settings) {
		if (st.apply_mode == ApplyMode::Live) {
			st.pending_restart = false;
			continue;
		}
		if (st.has_override != st.applied_at_startup) {
			st.pending_restart = true;
		} else if (st.has_override && !ValuesEqual(st, st.desired_value, st.startup_value)) {
			st.pending_restart = true;
		} else {
			st.pending_restart = false;
		}
	}
}

bool TryCaptureGameOriginals(EngineState& s) {
	switch (s.game) {
		case GameId::GtaVi: return GtaVi::TryCaptureOriginals(s);
		case GameId::Yotei: return Yotei::TryCaptureOriginals(s);
		case GameId::DemonsSouls: return DemonsSouls::TryCaptureOriginals(s);
		case GameId::AstroBot: return AstroBot::TryCaptureOriginals(s);
		case GameId::Wolverine: return Wolverine::TryCaptureOriginals(s);
		default: return false;
	}
}

void ReadbackGame(EngineState& s, bool capture_originals) {
	switch (s.game) {
		case GameId::GtaVi: GtaVi::ReadbackAll(s, capture_originals); break;
		case GameId::Yotei: Yotei::ReadbackAll(s, capture_originals); break;
		case GameId::DemonsSouls: DemonsSouls::ReadbackAll(s, capture_originals); break;
		case GameId::AstroBot: AstroBot::ReadbackAll(s, capture_originals); break;
		case GameId::Wolverine: Wolverine::ReadbackAll(s, capture_originals); break;
		default: break;
	}
}

bool ApplyLiveGame(EngineState& s) {
	switch (s.game) {
		case GameId::GtaVi: return GtaVi::ApplyLiveTransaction(s);
		case GameId::Yotei: return Yotei::ApplyLiveTransaction(s);
		case GameId::DemonsSouls: return DemonsSouls::ApplyLiveTransaction(s);
		case GameId::AstroBot: return AstroBot::ApplyLiveTransaction(s);
		case GameId::Wolverine: return Wolverine::ApplyLiveTransaction(s);
		default: return false;
	}
}

// Opt-in diagnostic smoke test (ONLY active when KYTY_GRAPHICS_SMOKE_TEST=1!)
void StepSmokeTestLocked(EngineState& s) {
	if (!s.smoke_test_enabled || s.smoke_test_done) return;
	if (!s.initial_live_applied) return;
	// Wait until the game has rendered >= 240 flips (past boot splashes into active 3D rendering / Helix)
	if (s.flip_count < 240) return;

	if (s.game == GameId::DemonsSouls) {
		// Step Demon's Souls ConVars one by one (every 30 flips) to isolate any GPU-stall-sensitive ConVar!
		const int n = static_cast<int>(s.settings.size());
		if (s.smoke_stage == 0) {
			ReadbackGame(s, true);
			s.smoke_stage       = 1;
			s.smoke_verify_flip = s.flip_count;
		}
		if (s.flip_count < s.smoke_verify_flip) return;
		const int idx = (s.smoke_stage - 1) / 2;
		const bool is_verify = ((s.smoke_stage - 1) % 2) == 1;
		if (idx < n) {
			auto& st = s.settings[static_cast<size_t>(idx)];
			if (!is_verify) {
				st.has_override  = true;
				st.desired_value = st.original_value >= 0.5 ? 0.0 : 1.0;
				::printf("[graphics-settings-smoke] demons_step_apply id=%s orig=%.0f target=%.0f flip=%llu\n",
				         st.id.c_str(), st.original_value, st.desired_value, static_cast<unsigned long long>(s.flip_count));
				::fflush(stdout);
				ApplyLiveGame(s);
				s.smoke_stage++;
				s.smoke_verify_flip = s.flip_count + 30;
			} else {
				ReadbackGame(s, false);
				const bool held = st.effective_known && ValuesEqual(st, st.effective_value, st.desired_value);
				::printf("[graphics-settings-smoke] demons_step_verify id=%s held=%d eff=%.0f flip=%llu\n",
				         st.id.c_str(), held ? 1 : 0, st.effective_value, static_cast<unsigned long long>(s.flip_count));
				::fflush(stdout);
				st.has_override = false;
				ApplyLiveGame(s);
				s.smoke_stage++;
				s.smoke_verify_flip = s.flip_count + 15;
			}
		} else {
			ReadbackGame(s, false);
			int restored_exact = 0, restored_total = 0;
			for (const auto& st: s.settings) {
				if (st.apply_mode != ApplyMode::Live || !st.original_known) continue;
				restored_total++;
				if (st.effective_known && ValuesEqual(st, st.effective_value, st.original_value)) restored_exact++;
			}
			::printf("[graphics-settings-smoke] stage=restored title=%s exact=%d/%d\n",
			         s.title_id.c_str(), restored_exact, restored_total);
			::fflush(stdout);
			s.smoke_test_done = true;
		}
		return;
	}

	if (s.smoke_stage == 0) {
		// Refresh originals at flip 240 in case late-init globals (e.g. PPSA38500 fade/cutoff) initialized after flip 1!
		ReadbackGame(s, true);
		if (s.game == GameId::GtaVi) {
			float f1 = -1.0f, f2 = -1.0f;
			SafeRead(s.base_vaddr + GtaVi::kRvaLodFadeDistBlock, &f1);
			SafeRead(s.base_vaddr + GtaVi::kRvaLightCutoffDist, &f2);
			::printf("[graphics-settings-smoke] gtavi_late_probe lod_fade0=%.3f light_cutoff=%.3f flip=%llu\n",
			         f1, f2, static_cast<unsigned long long>(s.flip_count));
		}
		// Stage 0: dump captured original values and perform a safe live test write on every live setting!
		Json orig = Json::object();
		for (auto& st: s.settings) {
			if (st.effective_known) orig[st.id] = st.effective_value;
			if (st.apply_mode != ApplyMode::Live || st.conflict || !st.original_known) continue;
			if (s.game == GameId::Yotei && st.id == "ladder_preset") continue; // don't collide with child sliders in batch test
			st.has_override = true;
			if (st.kind == ControlKind::Toggle) {
				st.desired_value = st.original_value >= 0.5 ? 0.0 : 1.0;
			} else if (st.kind == ControlKind::Selector) {
				const int cur = static_cast<int>(std::llround(st.original_value));
				const int max_i = std::max(0, static_cast<int>(st.choices.size()) - 1);
				st.desired_value = static_cast<double>(cur == max_i ? std::max(0, cur - 1) : cur + 1);
			} else {
				double candidate = st.original_value - st.step;
				if (candidate < st.min_value) candidate = st.original_value + st.step;
				st.desired_value = ClampSettingValue(st, candidate);
			}
		}
		const bool ok = ApplyLiveGame(s);
		::printf("[graphics-settings-smoke] stage=apply title=%s ver=%s ok=%d orig=%s\n",
		         s.title_id.c_str(), s.version.c_str(), ok ? 1 : 0, orig.dump().c_str());
		::fflush(stdout);
		s.smoke_stage       = 1;
		s.smoke_verify_flip = s.flip_count + 30;
	} else if (s.smoke_stage == 1 && s.flip_count >= s.smoke_verify_flip) {
		// Stage 1: read back after 30 live frames to see which held vs were overwritten by the game!
		ReadbackGame(s, false);
		Json held = Json::object();
		Json overwritten = Json::object();
		for (auto& st: s.settings) {
			if (st.apply_mode != ApplyMode::Live || st.conflict || !st.original_known) continue;
			if (s.game == GameId::Yotei && st.id == "ladder_preset") continue;
			if (!st.overwritten_by_game && st.effective_known && ValuesEqual(st, st.effective_value, st.desired_value)) {
				held[st.id] = st.effective_value;
			} else {
				overwritten[st.id] = Json {{"wanted", st.desired_value}, {"actual", st.effective_value}};
			}
			// Restore original value now
			st.has_override = false;
			st.staged_has_override = false;
		}
		const bool restore_ok = ApplyLiveGame(s);
		::printf("[graphics-settings-smoke] stage=verify title=%s ver=%s held_count=%zu overwritten_count=%zu restore_ok=%d\n",
		         s.title_id.c_str(), s.version.c_str(), held.size(), overwritten.size(), restore_ok ? 1 : 0);
		::printf("[graphics-settings-smoke] held=%s\n", held.dump().c_str());
		::printf("[graphics-settings-smoke] overwritten=%s\n", overwritten.dump().c_str());
		::fflush(stdout);
		s.smoke_stage       = 2;
		s.smoke_verify_flip = s.flip_count + 15;
	} else if (s.smoke_stage == 2 && s.flip_count >= s.smoke_verify_flip) {
		ReadbackGame(s, false);
		int restored_exact = 0, restored_total = 0;
		for (const auto& st: s.settings) {
			if (st.apply_mode != ApplyMode::Live || st.conflict || !st.original_known) continue;
			restored_total++;
			if (st.effective_known && ValuesEqual(st, st.effective_value, st.original_value)) restored_exact++;
		}
		::printf("[graphics-settings-smoke] stage=restored title=%s exact=%d/%d\n",
		         s.title_id.c_str(), restored_exact, restored_total);
		::fflush(stdout);
		s.smoke_test_done = true;
	}
}

bool HasWorkPendingLocked(const EngineState& s) {
	if (!s.supported) return false;
	if (!s.initial_live_applied) return true;
	if (s.pending_live_commit || s.pending_readback_refresh) return true;
	if (s.verify_at_flip != 0 && s.flip_count < s.verify_at_flip) return true;
	if (!s.last_working_auto_saved && !s.config_path.empty()) return true;
	if (s.smoke_test_enabled && !s.smoke_test_done) return true;
	return false;
}

} // namespace

void Initialize(Program* main_program, const std::filesystem::path& render_preset_path) {
	std::scoped_lock lock(g_mutex);
	g_state = EngineState {};
	g_active.store(false, std::memory_order_relaxed);
	g_needs_work.store(false, std::memory_order_relaxed);
	g_flips.store(0, std::memory_order_relaxed);

	if (main_program == nullptr || main_program->elf == nullptr || main_program->elf->IsShared() ||
	    main_program->base_vaddr == 0) {
		g_state.status_message = "Main executable unavailable";
		return;
	}

	std::string title_id, version;
	if (!SystemContentParamSfoGetString("TITLE_ID", &title_id) ||
	    !SystemContentParamSfoGetString("APP_VER", &version)) {
		g_state.status_message = "Title metadata unavailable";
		return;
	}

	g_state.title_id    = title_id;
	g_state.version     = version;
	g_state.base_vaddr  = main_program->base_vaddr;
	g_state.mapped_size = main_program->mapped_size;

	if (const char* cfg = std::getenv("KYTY_GRAPHICS_SETTINGS"); cfg != nullptr && cfg[0] != '\0') {
		g_state.config_path       = cfg;
		g_state.last_working_path = std::string(cfg) + ".last-working.json";
		g_state.status_path       = std::string(cfg) + ".status.json";
	}
	if (const char* sm = std::getenv("KYTY_GRAPHICS_SMOKE_TEST"); sm != nullptr && std::strcmp(sm, "1") == 0) {
		g_state.smoke_test_enabled = true;
	}

	// Match exact Title ID + executable version + binary instruction fingerprints!
	if (Common::EqualNoCase(title_id, "PPSA38500") && version == "01.002.001") {
		if (!VerifySignatures(g_state, GtaVi::Fingerprints())) {
			g_state.status_message = "PPSA38500 01.002.001 fingerprint mismatch; graphics overrides disabled";
			return;
		}
		g_state.game      = GameId::GtaVi;
		g_state.supported = true;
		GtaVi::BuildCatalog(g_state);
	} else if (Common::EqualNoCase(title_id, "PPSA26344") && version == "02.002.000") {
		if (!VerifySignatures(g_state, Yotei::Fingerprints())) {
			g_state.status_message = "Ghost of Yotei 02.002.000 fingerprint mismatch; graphics overrides disabled";
			return;
		}
		g_state.game      = GameId::Yotei;
		g_state.supported = true;
		Yotei::BuildCatalog(g_state);
	} else if (Common::EqualNoCase(title_id, "PPSA01341") && version == "01.007.000") {
		if (!VerifySignatures(g_state, DemonsSouls::Fingerprints())) {
			g_state.status_message = "Demon's Souls 01.007.000 fingerprint mismatch; graphics overrides disabled";
			return;
		}
		g_state.game      = GameId::DemonsSouls;
		g_state.supported = true;
		DemonsSouls::BuildCatalog(g_state);
	} else if (Common::EqualNoCase(title_id, "PPSA21567") && version == "01.018.000") {
		if (!VerifySignatures(g_state, AstroBot::Fingerprints())) {
			g_state.status_message = "ASTRO BOT 01.018.000 fingerprint mismatch; graphics overrides disabled";
			return;
		}
		g_state.game      = GameId::AstroBot;
		g_state.supported = true;
		AstroBot::BuildCatalog(g_state);
	} else if (Common::EqualNoCase(title_id, "PPSA03671") && version == "01.001.005") {
		if (!VerifySignatures(g_state, Wolverine::Fingerprints())) {
			g_state.status_message = "Marvel's Wolverine 01.001.005 fingerprint mismatch; graphics overrides disabled";
			return;
		}
		g_state.game      = GameId::Wolverine;
		g_state.supported = true;
		Wolverine::BuildCatalog(g_state);
	} else {
		g_state.status_message = "No verified graphics profile for " + title_id + " (" + version + ")";
		return;
	}

	// Collect active cheat + render preset write ranges for conflict detection
	g_state.external_ranges = GamePatch::AppliedRanges();
	LoadRenderPresetRanges(render_preset_path, &g_state.external_ranges);
	DetectConflicts(g_state);

	// Load saved per-game graphics overrides (never reduces quality or modifies anything if absent!)
	LoadConfigFile(g_state.config_path, g_state);
	LoadCachedOriginalsFromStatus(g_state.status_path, g_state);

	// Apply startup-only patches strictly for explicitly saved overrides
	if (g_state.game == GameId::GtaVi) {
		GtaVi::ApplyStartup(g_state);
	} else if (g_state.game == GameId::Yotei) {
		Yotei::ApplyStartup(g_state);
		// Snapshot the untouched 22-row .data scalability table immediately before the game runs,
		// while deferring active_row original capture until OnFrameBoundary (after the game sets its mode!).
		Yotei::TryCaptureOriginals(g_state);
	} else if (g_state.game == GameId::DemonsSouls) {
		for (auto& st: g_state.settings) {
			if (st.apply_mode != ApplyMode::Live && st.has_override && !st.conflict) {
				st.applied_at_startup = true;
				st.startup_value      = st.desired_value;
			}
		}
	}

	UpdatePendingRestartFlags(g_state);
	g_state.status_message = g_state.game_name + " (" + title_id + " " + version + ") verified";
	WriteStatusSidecar(g_state);

	g_active.store(true, std::memory_order_release);
	g_needs_work.store(HasWorkPendingLocked(g_state), std::memory_order_release);
	::printf("[GraphicsSettings] Initialized %s (%s %s), %zu settings, config=%s\n",
	         g_state.game_name.c_str(), title_id.c_str(), version.c_str(),
	         g_state.settings.size(), g_state.config_path.empty() ? "(none)" : g_state.config_path.c_str());
}

void Clear() {
	g_active.store(false, std::memory_order_release);
	g_needs_work.store(false, std::memory_order_release);
	std::scoped_lock lock(g_mutex);
	g_state = EngineState {};
}

void OnFrameBoundary() {
#if defined(KYTY_ENABLE_EXPERIMENTAL_NATIVE_UPSCALER) && defined(__linux__) && defined(__x86_64__)
	GtaRenderScaleProbe::OnFlip();
#endif
	if (!g_active.load(std::memory_order_relaxed)) return;
	const uint64_t flip = g_flips.fetch_add(1, std::memory_order_relaxed) + 1;
	if (!g_needs_work.load(std::memory_order_acquire)) return;

	std::scoped_lock lock(g_mutex);
	if (!g_state.supported) {
		g_needs_work.store(false, std::memory_order_release);
		return;
	}
	g_state.flip_count = flip;

	// 1. Lazy original capture + initial apply of saved live overrides once the engine initializes its globals/pointers
	if (!g_state.initial_live_applied) {
		const bool yotei_wait = (g_state.game == GameId::Yotei && flip < 30);
		if (!yotei_wait && TryCaptureGameOriginals(g_state)) {
			ReadbackGame(g_state, true);
			ReconcileStartupCachedOriginals(g_state);
			const bool any_live = std::any_of(g_state.settings.begin(), g_state.settings.end(), [](const RuntimeSetting& st) {
				return st.apply_mode == ApplyMode::Live && st.has_override && !st.conflict;
			});
			if (any_live) {
				ApplyLiveGame(g_state);
				g_state.verify_at_flip = flip + 15;
			}
			g_state.initial_live_applied = true;
			WriteStatusSidecar(g_state);
			::printf("[GraphicsSettings] Captured runtime originals for %s at flip %llu\n",
			         g_state.game_name.c_str(), static_cast<unsigned long long>(flip));
			::fflush(stdout);
		} else if (g_state.smoke_test_enabled && (flip == 30 || flip == 180 || flip == 600)) {
			::printf("[graphics-settings-smoke] waiting_for_init title=%s flip=%llu\n",
			         g_state.title_id.c_str(), static_cast<unsigned long long>(flip));
			::fflush(stdout);
		}
	}

	// 2. Commit queued atomic live transaction on this frame synchronization boundary
	if (g_state.pending_live_commit && g_state.initial_live_applied) {
		g_state.pending_live_commit = false;
		if (ApplyLiveGame(g_state)) {
			g_state.verify_at_flip = flip + 12;
			WriteStatusSidecar(g_state);
		} else {
			g_state.last_action_message = "Live apply deferred: engine runtime state not ready.";
		}
	}

	// 3. Deferred post-frame readback verification (detects overwrites by the game!)
	if (g_state.verify_at_flip != 0 && flip >= g_state.verify_at_flip && g_state.initial_live_applied) {
		g_state.verify_at_flip = 0;
		ReadbackGame(g_state, false);
		WriteStatusSidecar(g_state);
	}

	// 4. On-demand refresh when PS button menu opens
	if (g_state.pending_readback_refresh && g_state.initial_live_applied) {
		g_state.pending_readback_refresh = false;
		ReadbackGame(g_state, false);
	}

	// 5. Auto-snapshot Last Known Working configuration after 120 stable flips (~2-4s of rendering)
	if (!g_state.last_working_auto_saved && g_state.initial_live_applied && flip >= 120 &&
	    !g_state.last_working_path.empty()) {
		WriteJsonAtomic(g_state.last_working_path, BuildConfigJson(g_state));
		g_state.last_working_auto_saved = true;
	}

	// 6. Optional smoke test (strictly opt-in via KYTY_GRAPHICS_SMOKE_TEST=1)
	if (g_state.smoke_test_enabled && !g_state.smoke_test_done) {
		StepSmokeTestLocked(g_state);
	}

	g_needs_work.store(HasWorkPendingLocked(g_state), std::memory_order_release);
}

MenuSnapshot Snapshot() {
	std::scoped_lock lock(g_mutex);
	MenuSnapshot snap;
	snap.supported           = g_state.supported;
	snap.title_id            = g_state.title_id;
	snap.version             = g_state.version;
	snap.game_name           = g_state.game_name;
	snap.status_message      = g_state.status_message;
	snap.conflict_summary    = g_state.conflict_summary;
	snap.last_action_message = g_state.last_action_message;
	snap.categories          = g_state.categories;
	snap.has_last_working    = !g_state.last_working_path.empty() && std::filesystem::exists(g_state.last_working_path);

	snap.settings.reserve(g_state.settings.size());
	for (const auto& st: g_state.settings) {
		SettingView v;
		v.id                  = st.id;
		v.category            = st.category;
		v.label               = st.label;
		v.description         = st.description;
		v.kind                = st.kind;
		v.apply_mode          = st.apply_mode;
		v.choices             = st.choices;
		v.min_value           = st.min_value;
		v.max_value           = st.max_value;
		v.step                = st.step;
		v.has_override        = st.has_override;
		v.desired_value       = st.desired_value;
		v.staged_has_override = st.staged_has_override;
		v.staged_value        = st.staged_value;
		v.effective_known     = st.effective_known;
		v.effective_value     = st.effective_value;
		v.original_known      = st.original_known;
		v.original_value      = st.original_value;
		v.pending_restart     = st.pending_restart;
		v.overwritten_by_game = st.overwritten_by_game;
		v.conflict            = st.conflict;
		v.conflict_reason     = st.conflict_reason;
		v.formatted_staged    = FormatValue(st, st.staged_has_override, st.staged_value);
		v.formatted_desired   = FormatValue(st, st.has_override, st.desired_value);
		v.formatted_effective = st.effective_known ? FormatRawValue(st, st.effective_value) : "n/a";
		v.formatted_original  = st.original_known ? FormatRawValue(st, st.original_value) : "";
		v.unit_suffix         = st.unit_suffix;

		if (st.staged_has_override != st.has_override ||
		    (st.staged_has_override && !ValuesEqual(st, st.staged_value, st.desired_value))) {
			snap.has_staged_changes = true;
		}
		if (st.pending_restart) snap.any_pending_restart = true;
		if (st.has_override) snap.any_overrides = true;
		snap.settings.push_back(std::move(v));
	}
	return snap;
}

bool StageStep(const std::string& id, int delta) {
	if (delta == 0) return false;
	std::scoped_lock lock(g_mutex);
	auto* st = FindSetting(g_state, id);
	if (!st || st->conflict) {
		if (st && st->conflict) {
			g_state.last_action_message = st->conflict_reason;
		}
		return false;
	}

	const double base = st->staged_has_override ? st->staged_value
	                  : st->effective_known     ? st->effective_value
	                  : st->original_known      ? st->original_value
	                                            : st->stock_hint;

	if (st->kind == ControlKind::Toggle) {
		if (!st->staged_has_override) {
			st->staged_has_override = true;
			st->staged_value        = base >= 0.5 ? 0.0 : 1.0;
		} else {
			st->staged_value = st->staged_value >= 0.5 ? 0.0 : 1.0;
		}
	} else if (st->kind == ControlKind::Selector) {
		const int n = static_cast<int>(st->choices.size());
		if (n <= 0) return false;
		if (!st->staged_has_override) {
			const int cur = std::clamp(static_cast<int>(std::llround(base)), 0, n - 1);
			st->staged_has_override = true;
			st->staged_value        = static_cast<double>((cur + (delta > 0 ? 1 : n - 1)) % n);
		} else {
			const int cur = std::clamp(static_cast<int>(std::llround(st->staged_value)), 0, n - 1);
			const int nxt = (cur + (delta > 0 ? 1 : n - 1)) % n;
			st->staged_value = static_cast<double>(nxt);
		}
	} else {
		const double next = ClampSettingValue(*st, base + static_cast<double>(delta) * st->step);
		st->staged_has_override = true;
		st->staged_value        = next;
	}
	// If the user selects a new Yotei ladder preset, clear individual child overrides so the preset takes effect cleanly.
	if (g_state.game == GameId::Yotei && st->id == "ladder_preset") {
		for (const char* cid: {"lod_scale", "dynamic_detail_reduce", "sun_shadow_views_delta", "small_caster_cull"}) {
			if (auto* c = FindSetting(g_state, cid)) c->staged_has_override = false;
		}
	}
	// If a restart-only setting is stepped back onto its verified original value, clear its override cleanly.
	if (st->apply_mode != ApplyMode::Live && st->original_known && st->staged_has_override &&
	    ValuesEqual(*st, st->staged_value, st->original_value)) {
		st->staged_has_override = false;
	}
	g_state.last_action_message = "Staged " + st->label + " = " + FormatValue(*st, st->staged_has_override, st->staged_value) +
	                              " (select Apply Changes to commit)";
	return true;
}

bool ApplyStaged(std::string* message) {
	std::scoped_lock lock(g_mutex);
	if (!g_state.supported) {
		if (message) *message = g_state.status_message;
		return false;
	}
	int live_changed = 0;
	int restart_changed = 0;
	for (auto& st: g_state.settings) {
		if (st.conflict) continue;
		const bool changed = (st.staged_has_override != st.has_override) ||
		                     (st.staged_has_override && !ValuesEqual(st, st.staged_value, st.desired_value));
		if (!changed) continue;
		st.has_override  = st.staged_has_override;
		st.desired_value = st.staged_value;
		if (st.apply_mode == ApplyMode::Live) live_changed++;
		else restart_changed++;
	}
	UpdatePendingRestartFlags(g_state);
	if (live_changed > 0) {
		g_state.pending_live_commit = true;
		g_needs_work.store(true, std::memory_order_release);
	}
	std::string msg;
	if (live_changed > 0 && restart_changed > 0) {
		msg = "Applied " + std::to_string(live_changed) + " live setting(s); " +
		      std::to_string(restart_changed) + " restart-required change(s) pending (Save & restart).";
	} else if (live_changed > 0) {
		msg = "Applied " + std::to_string(live_changed) + " live setting(s) on next frame boundary.";
	} else if (restart_changed > 0) {
		msg = std::to_string(restart_changed) + " restart-required setting(s) staged (Save & restart game).";
	} else {
		msg = "No pending changes to apply.";
	}
	g_state.last_action_message = msg;
	if (message) *message = msg;
	return true;
}

bool SaveCustomConfig(std::string* message) {
	std::scoped_lock lock(g_mutex);
	if (!g_state.supported) {
		if (message) *message = g_state.status_message;
		return false;
	}
	// Commit any staged edits as part of save so launcher and in-game config never diverge
	bool has_live = false;
	for (auto& st: g_state.settings) {
		if (st.conflict) continue;
		if (st.staged_has_override != st.has_override ||
		    (st.staged_has_override && !ValuesEqual(st, st.staged_value, st.desired_value))) {
			st.has_override  = st.staged_has_override;
			st.desired_value = st.staged_value;
			if (st.apply_mode == ApplyMode::Live) has_live = true;
		}
	}
	UpdatePendingRestartFlags(g_state);
	if (has_live) {
		g_state.pending_live_commit = true;
		g_needs_work.store(true, std::memory_order_release);
	}
	if (g_state.config_path.empty()) {
		const std::string msg = "Applied in session (no persistent config path set).";
		g_state.last_action_message = msg;
		if (message) *message = msg;
		return false;
	}
	const Json doc = BuildConfigJson(g_state);
	if (!WriteJsonAtomic(g_state.config_path, doc)) {
		const std::string msg = "Failed to write " + g_state.config_path.string();
		g_state.last_action_message = msg;
		if (message) *message = msg;
		return false;
	}
	if (g_state.initial_live_applied && !g_state.last_working_path.empty()) {
		WriteJsonAtomic(g_state.last_working_path, doc);
	}
	WriteStatusSidecar(g_state);
	const bool pending = std::any_of(g_state.settings.begin(), g_state.settings.end(),
	                                 [](const RuntimeSetting& st) { return st.pending_restart; });
	const std::string msg = pending ? "Saved custom config. Restart the game to apply restart-only settings."
	                                : "Saved custom configuration (shared with launcher).";
	g_state.last_action_message = msg;
	if (message) *message = msg;
	return true;
}

bool RestoreOriginal(std::string* message) {
	std::scoped_lock lock(g_mutex);
	if (!g_state.supported) {
		if (message) *message = g_state.status_message;
		return false;
	}
	for (auto& st: g_state.settings) {
		st.has_override        = false;
		st.staged_has_override = false;
		st.overwritten_by_game = false;
	}
	UpdatePendingRestartFlags(g_state);
	g_state.pending_live_commit = true;
	g_needs_work.store(true, std::memory_order_release);

	if (!g_state.config_path.empty()) {
		WriteJsonAtomic(g_state.config_path, BuildConfigJson(g_state));
		WriteStatusSidecar(g_state);
	}
	const bool pending = std::any_of(g_state.settings.begin(), g_state.settings.end(),
	                                 [](const RuntimeSetting& st) { return st.pending_restart; });
	const std::string msg = pending
	                            ? "Restored live settings to stock. Restart game to clear startup-only patches."
	                            : "Restored original game settings.";
	g_state.last_action_message = msg;
	if (message) *message = msg;
	return true;
}

bool RecoverLastWorking(std::string* message) {
	std::scoped_lock lock(g_mutex);
	if (!g_state.supported) {
		if (message) *message = g_state.status_message;
		return false;
	}
	if (g_state.last_working_path.empty() || !std::filesystem::exists(g_state.last_working_path)) {
		const std::string msg = "No last-known-working snapshot saved yet for this game.";
		g_state.last_action_message = msg;
		if (message) *message = msg;
		return false;
	}
	if (!LoadConfigFile(g_state.last_working_path, g_state)) {
		const std::string msg = "Last-known-working snapshot is invalid or mismatched.";
		g_state.last_action_message = msg;
		if (message) *message = msg;
		return false;
	}
	UpdatePendingRestartFlags(g_state);
	g_state.pending_live_commit = true;
	g_needs_work.store(true, std::memory_order_release);
	if (!g_state.config_path.empty()) {
		WriteJsonAtomic(g_state.config_path, BuildConfigJson(g_state));
		WriteStatusSidecar(g_state);
	}
	const bool pending = std::any_of(g_state.settings.begin(), g_state.settings.end(),
	                                 [](const RuntimeSetting& st) { return st.pending_restart; });
	const std::string msg = pending
	                            ? "Recovered last-known-working config (restart to apply startup settings)."
	                            : "Recovered last-known-working configuration.";
	g_state.last_action_message = msg;
	if (message) *message = msg;
	return true;
}

void RefreshReadbackNow() {
	if (!g_active.load(std::memory_order_relaxed)) return;
	std::scoped_lock lock(g_mutex);
	if (!g_state.supported) return;
	g_state.pending_readback_refresh = true;
	g_needs_work.store(true, std::memory_order_release);
}

namespace {

bool IsDemonsArgsFile(const std::filesystem::path& real, std::string* extra_out) {
	if (!g_active.load(std::memory_order_relaxed)) return false;
	auto name = real.filename().string();
	for (auto& c: name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
	if (name != "packagecmdlineargs.txt") return false;
	std::scoped_lock lock(g_mutex);
	if (g_state.game != GameId::DemonsSouls || !g_state.supported) return false;
	*extra_out = DemonsSouls::BuildExtraCmdlineArgs(g_state);
	return !extra_out->empty();
}

std::string ReadMergedArgsText(const std::filesystem::path& real, const std::string& extra) {
	std::string text;
	Common::File in;
	if (in.Open(real, Common::File::Mode::Read)) {
		text.resize(static_cast<size_t>(in.Size()));
		uint32_t read = 0;
		in.Read(text.data(), static_cast<uint32_t>(text.size()), &read);
		text.resize(read);
	}
	if (!text.empty() && text.back() != '\n') text += '\n';
	return text + extra;
}

} // namespace

std::filesystem::path RedirectReadFile(const std::filesystem::path& real) {
	std::string extra;
	if (!IsDemonsArgsFile(real, &extra)) return {};
	static std::mutex io_mutex;
	std::scoped_lock  lock(io_mutex);
	std::error_code   ec;
	const auto copy = std::filesystem::temp_directory_path(ec) /
	                  ("kyty-demons-args-" + std::to_string(static_cast<unsigned long>(::getpid())) + ".txt");
	if (ec) return {};
	const std::string text = ReadMergedArgsText(real, extra);
	std::ofstream out(copy, std::ios::binary | std::ios::trunc);
	out.write(text.data(), static_cast<std::streamsize>(text.size()));
	out.close();
	if (!out) return {};
	::printf("[GraphicsSettings] Demon's Souls startup convars:\n%s", extra.c_str());
	::fflush(stdout);
	return copy;
}

std::optional<uint64_t> RedirectedFileSize(const std::filesystem::path& real) {
	std::string extra;
	if (!IsDemonsArgsFile(real, &extra)) return std::nullopt;
	return static_cast<uint64_t>(ReadMergedArgsText(real, extra).size());
}

} // namespace Loader::GraphicsSettings

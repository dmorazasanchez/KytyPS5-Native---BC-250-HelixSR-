#pragma once
// The exact GTA VI executables the guarded PSSR route (gtaPssr.h, gtaPssrInstall.h) and its live resize executor
// (gtaRenderScaleProbe.h) were analysed on, one entry each. Consumers find the entry by TITLE_ID and APP_VER, then
// prove it is that executable before relying on it: the PSSR install by size and SHA-256 and the byte pattern of every
// site; the resize executor by the bytes of every site; the native upscaler by the profile's SHA-256.
//
// PPSA38500 01.002.001: the original analysis (Nov 27 - Dec 14).
// PPSA01547 01.003.001 (EU, Dec 20): every address re-located from that executable, read only: the same PSSR (mode 5)
// methods, size code and getters moved as one block (-0xf14e0), the reset executor (-0x8b6c0), the late .bss (-0xe3980);
// each check site verified as a Pro-flag compare next to a PSML support-bit test (handoffs/dec20-gta-01.003.001-port).
// Its scene projection CS is the same code with 11 descriptor-table offsets (s[0:1]) moved, so its hash changed
// (shaders.rpf 0xa88bc50); the pair-2 + 0xd0 pointer and the reads behind it are unchanged.
// The TAA live render, the scale/getter/lifecycle diagnostics and the startup render presets (0x62eadc0 family) stay
// with the original build only (`original`).
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace Loader::GtaBuild {

struct CodeSite {
	uint64_t                rva;
	std::array<uint8_t, 8> bytes;
	size_t                  length;
};

struct Build {
	const char* title;
	const char* version;
	const char* profile; // tested upscaler profile stem (+ ".json" or ".tested.json")
	uint64_t    self_size;
	const char* self_sha256;
	uint64_t    text_filesz; // first PT_LOAD
	uint64_t    mapped_min;  // end of the last read-write PT_LOAD

	// Pro flag (cached Trinity result) and the mode 5 PSSR route.
	uint32_t                 soc;    // the cached flag every check compares
	uint32_t                 pool;   // render-target pool pages (u64)
	uint32_t                 size;   // mode 5 +0x58 size code: the pin / scale load goes here
	std::array<uint32_t, 22> checks; // `cmp byte [soc],1` -> 0: support, init, release, dispatch, selectors, predicates
	std::array<uint32_t, 8>  intact; // loaded code compared with the file before any write (no conflicting mod)

	// Renderer state the PSSR session checks (GtaPssr::Renderer).
	uint32_t support, mode, render, post, display_w, display_h; // render/post: w at +0, h at +4

	// Live resize executor (the title's own graphics reset).
	uint64_t                 reset_flag, reset_busy, reset_list, reset_count, renderer_ready, final_output, frame_check;
	std::array<CodeSite, 5> reset_sites; // RequestReset, consumer cmp, consumer clear, HDR trigger, callback loop
	std::array<CodeSite, 2> pool_sites;  // pool size choice, pool assert
	std::array<uint64_t, 2> reset_callbacks; // render-size recompute, scaler re-create
	uint64_t                 reset_invoker;

	// Runtime code hash (FNV-1a 64 over the first 64 dwords) of the scene compute shader whose user-data pair 2
	// + 0xd0 points at the frame's constants, projection at +64 (the PSSR route's camera match for its guides).
	uint64_t scene_projection_cs;

	bool original;
};

inline constexpr Build kPpsa38500 {
    "PPSA38500", "01.002.001", "PPSA38500-01.002.001-f32c890c6adf", 195555354,
    "f32c890c6adfd788ef3ec01035498dc3a3f4c6d4a93098e321091de68c078772", 0x8f692dc, 0xe7c54e8,
    0xe0e7650, 0xe3d1f20, 0x62e6bc5,
    {0x62e5ef3, 0x62e5f8b, 0x62e6768, 0x62e6c96, 0x2993530, 0x2afc165, 0x64b09ca, 0x64b103e, 0xf3445, 0xf3488, 0xf6e22,
     0xf6e71, 0xf7012, 0xf7053, 0xfb9c7, 0x356283, 0x14960f0, 0x14997a4, 0x3858248, 0x385829c, 0x38583da, 0x642b77a},
    {0x62e6bc5, 0x62e6c07, 0x62e6c18, 0x62e6c22, 0x62e6a16, 0x3e0fb69, 0x8530d97, 0x64b13a0},
    0xb3d212c, 0xb3d2130, 0xd6fabb0, 0xd6ff360, 0xc042d18, 0xcd74850,
    0xe3bdd40, 0xe3bdd41, 0xe3bd538, 0xe3bd53c, 0xe38418c, 0xcd4e260, 0x8bd27a5,
    {{{0x852f9a0, {0xc6, 0x05, 0x99, 0xe3, 0xe8, 0x05, 0x01, 0xc3}, 8},
      {0x852fd70, {0x80, 0x3d, 0xc9, 0xdf, 0xe8, 0x05, 0x01}, 7},
      {0x852fdb0, {0x88, 0x05, 0x8a, 0xdf, 0xe8, 0x05}, 6},
      {0x3f712e4, {0xc6, 0x05, 0x55, 0xca, 0x44, 0x0a, 0x01}, 7},
      {0x852fd96, {0x4b, 0x8d, 0x7c, 0x27, 0x08, 0xff, 0x57, 0x18}, 8}}},
    {{{0x3e0fb70, {0xb8, 0x50, 0x35, 0x00, 0x00, 0xbb, 0x80, 0x2d}, 8},
      {0x8530d97, {0x48, 0x8b, 0x05, 0x82, 0x11, 0xea, 0x05, 0x48}, 8}}},
    {0x64fe220, 0x64b0940}, 0x113c110,
    0x9de67a7435960e6a,
    true};

inline constexpr Build kPpsa01547 {
    "PPSA01547", "01.003.001", "PPSA01547-01.003.001-c6ffaa504ac5", 194873497,
    "c6ffaa504ac5e046492fbe6d377453d26c5894fefafe715b6daceeac55a8f910", 0x8ec92cc, 0xe6e1da8,
    0xe003cd0, 0xe2ee5a0, 0x61f56e5,
    {0x61f4a13, 0x61f4aab, 0x61f5288, 0x61f57b6, 0x287c980, 0x299af75, 0x63c6bea, 0x63c725e, 0xf36f5, 0xf3738, 0xf70cc,
     0xf711b, 0xf72bc, 0xf72fd, 0xfbc7a, 0x7f02cc, 0x7d147a, 0x7d4b91, 0x370f501, 0x370f555, 0x370f6b7, 0x633d30a},
    {0x61f56e5, 0x61f5727, 0x61f5738, 0x61f5742, 0x61f5536, 0x3c977b9, 0x84a56d7, 0x63c75c0},
    0xb32ed0c, 0xb32ed10, 0xd6164f0, 0xd61aca0, 0xbf9fc78, 0xcc8fff0,
    0xe2da3c0, 0xe2da3c1, 0xe2d9bb8, 0xe2d9bbc, 0xe2a080c, 0xcc69a00, 0x8b3e795,
    {{{0x84a42e0, {0xc6, 0x05, 0xd9, 0x60, 0xe3, 0x05, 0x01, 0xc3}, 8},
      {0x84a46b0, {0x80, 0x3d, 0x09, 0x5d, 0xe3, 0x05, 0x01}, 7},
      {0x84a46f0, {0x88, 0x05, 0xca, 0x5c, 0xe3, 0x05}, 6},
      {0x3d1b1c4, {0xc6, 0x05, 0xf5, 0xf1, 0x5b, 0x0a, 0x01}, 7},
      {0x84a46d6, {0x4b, 0x8d, 0x7c, 0x27, 0x08, 0xff, 0x57, 0x18}, 8}}},
    {{{0x3c977c0, {0xb8, 0x50, 0x35, 0x00, 0x00, 0xbb, 0x80, 0x2d}, 8},
      {0x84a56d7, {0x48, 0x8b, 0x05, 0xc2, 0x8e, 0xe4, 0x05, 0x48}, 8}}},
    {0x6414520, 0x63c6b60}, 0x1076b70,
    0x9b8df8d0cdd6d0ea,
    false};

inline constexpr std::array<const Build*, 2> kBuilds {&kPpsa38500, &kPpsa01547};

inline const Build* Find(std::string_view title, std::string_view version) {
	for (const auto* b: kBuilds)
		if (title == b->title && version == b->version) return b;
	return nullptr;
}
inline const Build* FindBySha256(std::string_view sha256) {
	for (const auto* b: kBuilds)
		if (sha256 == b->self_sha256) return b;
	return nullptr;
}
// `name` (a path or file name) is this build's tested profile: <stem>.json or <stem>.tested.json.
inline bool IsProfile(const Build& b, std::string_view name) {
	const std::string_view stem(b.profile);
	for (std::string_view suffix: {std::string_view(".json"), std::string_view(".tested.json")}) {
		if (name.size() < stem.size() + suffix.size() || !name.ends_with(suffix)) continue;
		const auto at = name.size() - suffix.size() - stem.size();
		if (name.substr(at, stem.size()) == stem && (at == 0 || name[at - 1] == '/')) return true;
	}
	return false;
}
// Every check is `cmp byte [rip+disp32], 1` (80 3d disp32 01) on the build's cached flag.
inline bool IsSocCheck(const uint8_t* p, uint32_t rva, uint32_t soc) {
	int32_t disp;
	std::memcpy(&disp, p + 2, sizeof(disp));
	return p[0] == 0x80 && p[1] == 0x3d && p[6] == 1 && int64_t(rva) + 7 + disp == int64_t(soc);
}
// A rip-relative site whose displacement must reach `target` (data written by the title, read by Kyty).
inline bool RipReaches(const CodeSite& s, size_t disp_at, size_t insn_len, uint64_t target) {
	int32_t disp;
	std::memcpy(&disp, s.bytes.data() + disp_at, sizeof(disp));
	return int64_t(s.rva) + int64_t(insn_len) + disp == int64_t(target);
}

} // namespace Loader::GtaBuild

// Kyty's upscalers: of each one description of how it runs, from which its files, its start and its messages are read. What the player reads of it, its
// place in the menu and the memory it takes are in beta/image-options.json under the same key (control/optionValues.cpp holds the two together).
// How to add one: ../README.md.
#pragma once
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string_view>

#include "graphics/picture/upscale/wire.h"

namespace Picture::Upscale {

// In the order of the menu's row. Files hold the keys, never these numbers.
enum class Kind : uint8_t {
	Game,    // none of Kyty's: the game's own
	Fsr3,    // FidelityFX FSR 3.1
	Qssr,    // Sony QSSR (libScePsmlMfsr2b.prx, native BC-250 compute)
	Hlx,     // HLX FSR 4
	HlxFull, // the same with its larger network
	HlxDlss, // HLX DLSS
	Count
};

enum class Server : uint8_t {
	None,
	Here,   // a thread of this process (fsr31/host.h)
	Inline, // native GPU compute inserted directly into the game's commands (nativeQssr)
	Helper, // a program of its own (helperProcess.h)
};
// Where the library of one in the helper comes from, which says what it means when it is not there.
enum class Library : uint8_t {
	WithTheHelper,  // they come together: HelperSetUp answers for both
	InSomeReleases, // of HelixSR: without it this upscaler cannot be had
	BuiltHere,      // on this PC, before a start of the game: it is still to come
};

struct Description {
	Kind          kind;
	const char*   key; // in the menu file, and as the helper is told
	Server        server  = Server::None;
	Wire::Backend backend = Wire::kBackendHlxFsr4; // in each frame's message
	// In the helper:
	const char* library    = nullptr; // under KYTY_HLX_HOME
	size_t      argument   = 0;       // its place among the libraries that the helper is started with
	Library     comes      = Library::WithTheHelper;
	Kind        stand_in   = Kind::Game; // starts in its place when the library is missing, for it takes the same input; Game: none does
	bool        notes_tier = false;      // the library's log says which shader set it took (TierNote)
	bool        on_vulkan  = false;      // the helper can serve it without D3D12 too (KYTY_HLX_BACKEND=vulkan)
	bool        per_size   = false;      // its network is for one size, and is built again for a frame in another (networkSize.h)
	// What it is told and given of the pictures:
	bool told_encoded = false; // that an SDR scene is gamma-encoded (DisplayFlags); the others take that for granted
	bool tonemapped   = false; // PSSR's HDR picture compressed for it, with KYTY_PSSR_TONEMAP_BRIDGE: it is made for display colours
};

inline constexpr Description kUpscalers[] = {
    {.kind = Kind::Game, .key = "game"},
    {.kind = Kind::Fsr3, .key = "fsr3", .server = Server::Here, .backend = Wire::kBackendFsr3},
    {.kind = Kind::Qssr, .key = "qssr", .server = Server::Inline, .comes = Library::InSomeReleases},
    {.kind         = Kind::Hlx,
     .key          = "hlx_fsr4",
     .server       = Server::Helper,
     .library      = "/dlls/hlx/amd_fidelityfx_upscaler_dx12.dll",
     .notes_tier   = true,
     .told_encoded = true},
    {.kind         = Kind::HlxFull,
     .key          = "hlx_fsr4_full",
     .server       = Server::Helper,
     .library      = "/dlls/hlx-full/amd_fidelityfx_upscaler_dx12.dll",
     .comes        = Library::InSomeReleases,
     .stand_in     = Kind::Hlx,
     .told_encoded = true},
    {.kind       = Kind::HlxDlss, // (built from NVIDIA's DLL, by HelixSR's own setup)
     .key        = "hlx_dlss_e",
     .server     = Server::Helper,
     .backend    = Wire::kBackendHlxDlss,
     .library    = "/dlls/hlx-dlss/helixsr.dll",
     .argument   = 1,
     .comes      = Library::BuiltHere,
     .on_vulkan  = true,
     .per_size   = true, // (hlx_dlss_ngx.h Ensure)
     .tonemapped = true},
};

constexpr const Description& Of(Kind kind) {
	return kUpscalers[kind < Kind::Count ? static_cast<size_t>(kind) : 0];
}

// Every kind has its description, at its own place. One that runs in the helper has a library, and a key by which the run script and the Decky plugin
// know that it needs the helper's files.
static_assert([] {
	for (size_t i = 0; i < std::size(kUpscalers); i++) {
		const auto& d      = kUpscalers[i];
		const bool  helper = d.server == Server::Helper;
		if (d.kind != static_cast<Kind>(i) || helper != (d.library != nullptr) || helper != std::string_view(d.key).starts_with("hlx_")) return false;
	}
	return std::size(kUpscalers) == static_cast<size_t>(Kind::Count);
}());

} // namespace Picture::Upscale

#ifndef KYTY_LOADER_PAD_GLYPHS_H_
#define KYTY_LOADER_PAD_GLYPHS_H_

// Controller glyphs that follow the pad in use (design-pad-glyphs.md; KYTY_PAD_GLYPHS, off by default). For PPSA38500
// 01.002.001 (PPSA38500), at start:
//  - the executable is checked byte for byte at every place this touches (another version: nothing is done);
//  - the game's prompt archive (scaleform_platform_ps5.rpf, nested in the user's data_concat.rpf) gets its table
//    decrypted with the user's own executable (loader/rpf9Archive.h), its icon movie three more icon sets drawn from
//    the user's Steam glyphs (Xbox, Steam Controller 2026, Switch Pro; loader/gfxMovie.h) and its three UI movies a
//    call that re-reads the platform name for every prompt (loader/gfxAbc.h). The result is one file in Kyty's cache
//    (one per title, rebuilt when the game's archive or the glyphs change) that the game finds as its loose-file
//    override (/app0/data/data/ui/scaleform/scaleform_platform_ps5.rpf, resolved by kernel/fileSystem.cpp);
//  - the 6-byte skip of the archive signature check is written (the game refuses an archive it cannot verify);
//  - the platform name the game hands to its UI ("Ps5", Capabilities.os) and the class name its code builds for bare
//    icons ("platform_ps5.input_icons.Main_Button_%d") get the set's three letters (Ps5 / Xbx / Stm / Nsw), now and
//    whenever player 1's pad changes kind (KYTY_PAD_GLYPHS=auto), or once (a fixed choice). Prompts already on screen
//    change when the game sets them up again.
// The idea, the signature skip and the Steam Controller picture come from Cralant's controller patch.
// Not covered: the HUD's MeterMicrogame prompts (their own copy of the platform path); other titles.
#include "loader/gfxSvg.h"
#include "loader/rpf9Archive.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Loader::PadGlyphs {

enum class Pad { Ps = 0, Xbox, Steam, Switch };
const char* Tag(Pad pad);  // "Ps5", "Xbx", "Stm", "Nsw"
const char* Name(Pad pad); // "PlayStation", "Xbox", "Steam Controller", "Switch Pro"

// KYTY_PAD_GLYPHS: "0", "off": off; unset, "", "1", "auto": follow player 1's pad (the default since 2026-12-18; with a
// DualSense that is the game's own prompts; it acts only for a title with a recipe); "ps", "xbox", "steam", "switch":
// always that set. Anything else: off (and `valid` false).
struct Choice {
	bool on = false, follow = false, valid = true;
	Pad  pad = Pad::Ps;
};
Choice ParseChoice(const char* value);
// The KYTY_PAD_GLYPHS value that ParseChoice reads back as `c` ("0", "auto", "ps", "xbox", "steam", "switch").
const char* ChoiceValue(const Choice& c);

// "/app0/./data//x" -> "/app0/data/x"
std::string NormalizeGuestPath(const std::string& path);

// One title's recipe (all addresses relative to the executable's base).
struct Patch {
	uint64_t             at;
	std::vector<uint8_t> off, on;
};
struct Recipe {
	const char*        title;
	const char*        version;
	const char*        container;  // guest path of the archive holding the prompt archive
	uint64_t           nested_offset, nested_size;
	const char*        loose;      // guest path the game tries first (normalised)
	int                icon_entry;
	std::vector<int>   ui_entries;
	Rpf9::EbootLayout  layout;
	Patch              signature_skip;
	uint64_t           os_name, os_ref;   // "Ps5\0" and the lea that loads it (followed by mov edx,3)
	uint64_t           icon_name, icon_ref; // "platform_ps5.input_icons.Main_Button_%d\0" and its lea
	// The controller picture on the Settings page: one range of a file the game reads again on every visit (APR).
	struct Picture {
		const char*          path;          // guest path
		uint64_t             file_size;     // the game's file
		uint64_t             offset, size;  // the range replaced: the picture (BC7, 64 KiB tiles), from the assets
		std::vector<uint8_t> head;          // the file's first bytes (header and texture descriptors) as analysed
	} picture;
};
const Recipe& Ppsa38500V01002001();

using Reader = std::function<bool(uint64_t rva, void* dst, size_t size)>;

// The executable is the one analysed: the signature check is unpatched (or already skipped), both names and the code
// that loads them are where the recipe says, and each name holds one of the four tags.
bool CheckExecutable(const Recipe& r, const Reader& read, std::string* why);
// The Settings picture's file is the one analysed: its size and its first bytes.
bool CheckPicture(const Recipe& r, const uint8_t* head, size_t head_size, uint64_t file_size, std::string* why);

// The served archive: the nested prompt archive made plain, its icon movie with the three sets, its UI movies with
// the re-read call. `pads`: the sets' stock names (gfxMovie StockGlyphSet).
bool BuildArchive(const Recipe& r, const std::vector<uint8_t>& nested, const Rpf9::Keys& keys, const GfxSvg::SvgSource& svg,
                  std::vector<uint8_t>* out, std::string* error);

// Names of every Steam glyph the build reads (for the cache key).
std::vector<std::string> GlyphNames();
// 64-bit FNV-1a, chained
uint64_t Fnv(const void* data, size_t size, uint64_t h = 0xcbf29ce484222325ull);

// ---- runtime (kyty_emulator)

// After the executable is mapped and relocated (runtimeLinker.cpp), before the game runs.
void Setup(uint64_t base, uint64_t size);
// Host file for a guest path when the switch serves it (fileSystem.cpp ResolvePath), else "".
std::string Overlay(const std::string& guest_path);
// Player 1's pad kind now (controller.cpp); also before Setup (kept for it).
void ActivePad(Pad pad);

struct Info {
	int         status = 0; // 1 active, -1 not available (message says why), 0 off or another title
	Pad         shown  = Pad::Ps;
	bool        follow = false;
	std::string message;
};
Info State();

// The Home menu's Controller prompts row (gameMenu.cpp). TitleSupported: the running title has a recipe (the row is
// shown). CurrentChoice: KYTY_PAD_GLYPHS as the game started, or the row's last choice. SetChoice: the row's choice,
// live when the switch is active (off shows the game's own PlayStation set); otherwise it waits for the next start,
// which NeedsRestart says.
bool   TitleSupported();
Choice CurrentChoice();
void   SetChoice(const Choice& c);
bool   NeedsRestart();

// APR (libAmpr.cpp): a file id resolved to the host file `host`; the Settings picture's file is noted.
void NoteAprFile(uint32_t id, const std::string& host);
// After an APR read of `size` bytes at `file_offset` into guest memory at `destination`: in the Settings picture's
// file, the picture's bytes come from the set shown (the game's own for PlayStation). One atomic compare otherwise.
void PatchAprRead(uint32_t id, uint64_t file_offset, uint64_t destination, uint64_t size);

} // namespace Loader::PadGlyphs

#endif

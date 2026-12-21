#include "common/virtualMemory.h"
#include "graphics/native_gpu/imageOptionsCatalog.h"
#include "kernel/fileSystem.h"
#include "loader/padGlyphs.h"
#include "loader/renderGuestMemory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <vector>

// The running part of the controller-glyph switch (padGlyphs.h). Everything happens in Setup, before the game runs,
// except the tag writes on a pad change (ActivePad, from the input side; two 3-byte writes through /proc/self/mem,
// renderGuestMemory.h). The cache holds one archive per title (`<cache>/KytyPS5-Native/pad-glyphs/<title>.rpf`, about
// 5 MB, and its key), replaced when the key changes: FNV-1a over the game's prompt archive, every Steam glyph the build
// reads and the writer's version.
namespace Loader::PadGlyphs {

namespace {

constexpr char kWriter[]  = "pad-glyphs writer 1 (gfxAbc, gfxMovie, gfxSvg, rpf9Archive)";
constexpr int  kLogMax    = 64; // tag changes logged per run

std::mutex        g_mutex;
std::atomic<bool> g_ready {false};
std::string       g_loose;   // guest path served (set before g_ready)
std::string       g_host;    // the cache file
uint64_t          g_base   = 0;
const Recipe*     g_recipe = nullptr;
Choice            g_choice;
Info              g_info;
std::atomic<int>  g_active {static_cast<int>(Pad::Ps)}; // player 1's pad kind, also before Setup
int               g_logged = 0;
bool              g_written = false; // a tag was written this run

// Settings picture: one per set (PlayStation empty: the game's own bytes), read from the assets at Setup, then fixed;
// 512 KiB each. g_picture_id is set (release) only after they are, by the APR resolve of the picture's file.
std::array<std::vector<uint8_t>, 4> g_pictures;
std::string                         g_picture_host;
std::atomic<bool>                   g_pictures_ready {false};
std::atomic<uint32_t>               g_picture_id {0};
std::atomic<int>                    g_shown {static_cast<int>(Pad::Ps)};
std::atomic<int>                    g_picture_logged {-1};

void Say(const std::string& line) {
	::printf("pad glyphs: %s\n", line.c_str());
	std::fflush(stdout);
}

std::string TitleOfMenu() {
	const char* m = std::getenv("KYTY_MENU_SETTINGS"); // <config>/menu/<title id>, set by the run script
	if (m == nullptr) return "";
	const char* s = std::strrchr(m, '/');
	return s != nullptr ? s + 1 : m;
}

std::filesystem::path CacheDir() {
	const char* xdg  = std::getenv("XDG_CACHE_HOME");
	const char* home = std::getenv("HOME");
	std::filesystem::path base = xdg != nullptr && *xdg != 0 ? std::filesystem::path(xdg) : std::filesystem::path(home != nullptr ? home : "/tmp") / ".cache";
	return base / "KytyPS5-Native" / "pad-glyphs";
}

// KYTY_PAD_GLYPHS_DIR, else Steam's light glyphs in the usual places
std::filesystem::path GlyphDir() {
	std::vector<std::filesystem::path> tries;
	if (const char* d = std::getenv("KYTY_PAD_GLYPHS_DIR"); d != nullptr && *d != 0) tries.emplace_back(d);
	if (const char* home = std::getenv("HOME"); home != nullptr) {
		tries.push_back(std::filesystem::path(home) / ".local/share/Steam/controller_base/images/api/light");
		tries.push_back(std::filesystem::path(home) / ".steam/steam/controller_base/images/api/light");
	}
	std::error_code ec;
	for (const auto& t: tries)
		if (std::filesystem::is_regular_file(t / "shared_button_a.svg", ec)) return t;
	return {};
}

bool ReadFile(const std::filesystem::path& p, std::string* out, size_t max) {
	std::ifstream f(p, std::ios::binary);
	if (!f) return false;
	f.seekg(0, std::ios::end);
	const auto n = static_cast<size_t>(f.tellg());
	if (n > max) return false;
	f.seekg(0);
	out->resize(n);
	return static_cast<bool>(f.read(out->data(), static_cast<std::streamsize>(n)));
}

// writes the three letters of `pad` into both names (each checked to hold a tag first)
bool WriteTags(Pad pad) {
	const Recipe& r = *g_recipe;
	char          os[4], name[12];
	if (!RenderGuestMemory::Read(g_base + r.os_name, os, 4) || !RenderGuestMemory::Read(g_base + r.icon_name, name, 12)) return false;
	const char* t = Tag(pad);
	bool        ok = false;
	for (Pad p: {Pad::Ps, Pad::Xbox, Pad::Steam, Pad::Switch}) {
		const char* c = Tag(p);
		char        l[3] = {static_cast<char>(c[0] | 0x20), c[1], c[2]};
		ok = ok || (std::memcmp(os, c, 3) == 0 && std::memcmp(name + 9, l, 3) == 0);
	}
	if (!ok) return false;
	char lower[3] = {static_cast<char>(t[0] | 0x20), t[1], t[2]};
	return RenderGuestMemory::Write(g_base + r.os_name, t, 3) && RenderGuestMemory::Write(g_base + r.icon_name + 9, lower, 3);
}

// under g_mutex
void Show(Pad pad, const char* why) {
	if (g_info.status != 1 || (g_written && g_info.shown == pad)) return;
	if (!WriteTags(pad)) {
		if (g_logged++ < kLogMax) Say(std::string("could not write the ") + Tag(pad) + " tag (bytes changed?)");
		return;
	}
	g_info.shown = pad;
	g_written    = true;
	g_shown.store(static_cast<int>(pad), std::memory_order_relaxed);
	if (g_logged++ < kLogMax) Say(std::string(Name(pad)) + " glyphs (" + Tag(pad) + ", " + why + ")");
}

std::string HostKey(const std::filesystem::path& p) {
	return p.lexically_normal().string();
}

// The three pictures from <kyty>/assets/pad-glyphs/<title>/settings-<tag>.bc7; "" when ready, else why not.
std::string LoadPictures(const Recipe& r) {
	const auto&     p    = r.picture;
	const auto      host = Libs::LibKernel::FileSystem::GetRealFilename(p.path);
	std::error_code ec;
	const auto      size = std::filesystem::file_size(host, ec);
	std::vector<uint8_t> head(p.head.size());
	{
		std::ifstream f(host, std::ios::binary);
		if (ec || !f || !f.read(reinterpret_cast<char*>(head.data()), static_cast<std::streamsize>(head.size())))
			return std::string("cannot read ") + p.path;
	}
	std::string why;
	if (!CheckPicture(r, head.data(), head.size(), ec ? 0 : size, &why)) return why;
	const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
	if (ec) return "cannot find Kyty's folder";
	const auto dir = exe.parent_path() / "assets" / "pad-glyphs" / r.title;
	for (Pad pad: {Pad::Xbox, Pad::Steam, Pad::Switch}) {
		std::string tag = Tag(pad);
		tag[0]          = static_cast<char>(tag[0] | 0x20);
		std::string data;
		const auto  file = dir / ("settings-" + tag + ".bc7");
		if (!ReadFile(file, &data, p.size) || data.size() != p.size) return "picture " + file.string() + " missing or not " + std::to_string(p.size) + " bytes";
		g_pictures[static_cast<size_t>(pad)].assign(data.begin(), data.end());
	}
	g_picture_host = HostKey(host);
	return "";
}

void Unavailable(const std::string& why) {
	std::scoped_lock lock(g_mutex);
	g_info.status  = -1;
	g_info.message = why;
	Say("off: " + why);
}

} // namespace

void Setup(uint64_t base, uint64_t size) {
	const char* env = std::getenv("KYTY_PAD_GLYPHS");
	Choice      c   = ParseChoice(env);
	{
		std::scoped_lock lock(g_mutex);
		g_choice = c; // (the menu row shows it also when the switch does not start)
	}
	if (!c.on) {
		if (!c.valid) Say(std::string("KYTY_PAD_GLYPHS=") + env + " not understood (auto, xbox, steam, switch, ps or 0): off");
		return;
	}
	const auto t0 = std::chrono::steady_clock::now();
	const Recipe& r = Ppsa38500V01002001();
	if (std::strcmp(ImagePipeline::Catalog::CanonicalTitle(TitleOfMenu().c_str()), r.title) != 0) { // (other regions too: G17)
		if (env != nullptr && *env != '\0') Say("no recipe for this title: off"); // (the default auto: silent)
		return;
	}
#if !defined(__linux__)
	Unavailable("Linux only");
	return;
#endif
	Reader read = [&](uint64_t rva, void* dst, size_t n) {
		if (base == 0 || rva + n > size) return false;
		std::memcpy(dst, reinterpret_cast<const void*>(base + rva), n);
		return true;
	};
	std::string why;
	if (!CheckExecutable(r, read, &why)) return Unavailable(std::string("not PPSA38500 ") + r.version + " as analysed (" + why + ")");
	const auto dir = GlyphDir();
	if (dir.empty()) return Unavailable("no Steam glyphs found (controller_base/images/api/light; KYTY_PAD_GLYPHS_DIR)");

	// inputs and their key
	const auto container = Libs::LibKernel::FileSystem::GetRealFilename(r.container);
	std::vector<uint8_t> nested(r.nested_size);
	{
		std::ifstream f(container, std::ios::binary);
		f.seekg(static_cast<std::streamoff>(r.nested_offset));
		if (!f || !f.read(reinterpret_cast<char*>(nested.data()), static_cast<std::streamsize>(nested.size())))
			return Unavailable(std::string("cannot read the prompt archive from ") + r.container);
	}
	uint64_t key = Fnv(kWriter, sizeof(kWriter));
	key          = Fnv(nested.data(), nested.size(), key);
	std::map<std::string, std::string> glyphs;
	for (const auto& n: GlyphNames()) {
		std::string text;
		if (!ReadFile(dir / (n + ".svg"), &text, GfxSvg::kMaxSvg)) return Unavailable("Steam glyph " + n + ".svg missing in " + dir.string());
		key = Fnv(n.data(), n.size(), key);
		key = Fnv(text.data(), text.size(), key);
		glyphs[n] = std::move(text);
	}
	char key_text[17];
	std::snprintf(key_text, sizeof(key_text), "%016" PRIx64, key);

	const auto      cache = CacheDir();
	const auto      file  = cache / (std::string(r.title) + ".rpf");
	const auto      kfile = cache / (std::string(r.title) + ".key");
	std::string     old_key;
	std::error_code ec;
	bool            reuse = ReadFile(kfile, &old_key, 64) && old_key == key_text && std::filesystem::is_regular_file(file, ec);
	if (!reuse) {
		Rpf9::Keys keys;
		if (!keys.Load(r.layout, read, base, &why)) return Unavailable("archive keys: " + why);
		GfxSvg::SvgSource svg = [&](const std::string& name, std::string* text, std::string* error) {
			auto it = glyphs.find(name);
			if (it == glyphs.end()) {
				*error = name + ": not read";
				return false;
			}
			*text = it->second;
			return true;
		};
		std::vector<uint8_t> archive;
		if (!BuildArchive(r, nested, keys, svg, &archive, &why)) return Unavailable("build: " + why);
		std::filesystem::create_directories(cache, ec);
		const auto tmp = cache / (std::string(r.title) + ".rpf.tmp");
		{
			std::ofstream o(tmp, std::ios::binary | std::ios::trunc);
			o.write(reinterpret_cast<const char*>(archive.data()), static_cast<std::streamsize>(archive.size()));
			if (!o) return Unavailable("cannot write " + tmp.string());
		}
		std::filesystem::rename(tmp, file, ec);
		if (ec) return Unavailable("cannot write " + file.string());
		std::ofstream(kfile, std::ios::trunc) << key_text;
	}

	// Settings picture (optional: the prompts work without it)
	const std::string pictures = LoadPictures(r);

	// signature skip, then the tags
	const auto& s = r.signature_skip;
	if (std::memcmp(reinterpret_cast<const void*>(base + s.at), s.on.data(), s.on.size()) != 0) {
		std::memcpy(reinterpret_cast<void*>(base + s.at), s.on.data(), s.on.size());
		(void)Common::VirtualMemory::FlushInstructionCache(base + s.at, s.on.size());
	}
	const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
	{
		std::scoped_lock lock(g_mutex);
		g_base   = base;
		g_recipe = &r;
		g_choice = c;
		g_loose  = r.loose;
		g_host   = file.string();
		g_info.status  = 1;
		g_info.follow  = c.follow;
		g_info.message = std::string(reuse ? "cached " : "built ") + file.string();
		g_ready.store(true, std::memory_order_release);
		g_pictures_ready.store(pictures.empty(), std::memory_order_release);
		Say(std::string("PPSA38500 ") + r.version + ": " + g_info.message + " (" + std::to_string(ms) + " ms, glyphs " + dir.string() +
		    "), signature check skipped, " + (c.follow ? "following player 1's pad" : std::string("fixed ") + Name(c.pad)) +
		    (pictures.empty() ? ", Settings pictures ready" : ", no Settings pictures (" + pictures + ")"));
		Show(c.follow ? static_cast<Pad>(g_active.load()) : c.pad, "start");
	}
}

std::string Overlay(const std::string& guest_path) {
	if (!g_ready.load(std::memory_order_acquire)) return {};
	return NormalizeGuestPath(guest_path) == g_loose ? g_host : std::string();
}

void ActivePad(Pad pad) {
	g_active.store(static_cast<int>(pad));
	std::scoped_lock lock(g_mutex);
	if (g_info.status == 1 && g_choice.on && g_choice.follow) Show(pad, "player 1's pad");
}

Info State() {
	std::scoped_lock lock(g_mutex);
	return g_info;
}

void NoteAprFile(uint32_t id, const std::string& host) {
	if (!g_pictures_ready.load(std::memory_order_acquire) || HostKey(host) != g_picture_host) return;
	g_picture_id.store(id, std::memory_order_release);
	Say("Settings picture file: APR id " + std::to_string(id));
}

void PatchAprRead(uint32_t id, uint64_t file_offset, uint64_t destination, uint64_t size) {
	if (id == 0 || id != g_picture_id.load(std::memory_order_acquire)) return;
	const auto&    p     = g_recipe->picture;
	const int      shown = g_shown.load(std::memory_order_relaxed);
	const uint64_t lo    = std::max(file_offset, p.offset);
	const uint64_t hi    = std::min(file_offset + size, p.offset + p.size);
	if (lo >= hi) return;
	const auto& picture = g_pictures[static_cast<size_t>(shown)];
	if (!picture.empty()) {
		std::memcpy(reinterpret_cast<void*>(destination + (lo - file_offset)), picture.data() + (lo - p.offset), hi - lo);
	}
	if (g_picture_logged.exchange(shown) != shown) {
		std::scoped_lock lock(g_mutex);
		if (g_logged++ < kLogMax) Say(std::string("Settings picture: ") + Name(static_cast<Pad>(shown)));
	}
}

bool TitleSupported() {
	return std::strcmp(ImagePipeline::Catalog::CanonicalTitle(TitleOfMenu().c_str()), Ppsa38500V01002001().title) == 0;
}

Choice CurrentChoice() {
	std::scoped_lock lock(g_mutex);
	return g_choice;
}

void SetChoice(const Choice& c) {
	std::scoped_lock lock(g_mutex);
	g_choice = c;
	if (g_info.status != 1) return; // (off at start, or not available: the next start reads it from the menu file)
	g_info.follow = c.on && c.follow;
	Show(!c.on ? Pad::Ps : c.follow ? static_cast<Pad>(g_active.load()) : c.pad, "menu");
}

bool NeedsRestart() {
	std::scoped_lock lock(g_mutex);
	return g_info.status == 0 && g_choice.on && TitleSupported();
}

} // namespace Loader::PadGlyphs

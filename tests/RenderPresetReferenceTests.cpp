// KYTY_RENDER_PRESET_SCALED: the output height a startup render-preset plan was made for
// (NativeUpscaler::Profiles::StartupPresetReferenceHeight, upscaler/titleProfile.h). After dmorazasanchez's
// tests/RenderPresetReferenceTests.cpp (his fork, 7cd7f8f1e), which takes plan files on the command line; this one writes
// its own plans (the forms ppsa38500-render-preset.py and the shipped PPSA38500-render-*.json use, and broken ones) and needs
// no arguments. Every case must give the expected height; anything unreadable must give 2160 (the old behaviour).

#include "graphics/native_gpu/upscaler/titleProfile.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>

namespace {

int g_failed = 0;
int g_cases  = 0;

void Case(const char* what, const std::string& text, int expected) {
	char path[] = "/tmp/kyty-render-preset-XXXXXX";
	const int fd = mkstemp(path);
	if (fd < 0) {
		std::fprintf(stderr, "%s: mkstemp failed\n", what);
		g_failed++;
		return;
	}
	if (write(fd, text.data(), text.size()) != static_cast<ssize_t>(text.size())) {
		std::fprintf(stderr, "%s: write failed\n", what);
		g_failed++;
	}
	close(fd);
	const int got = NativeUpscaler::Profiles::StartupPresetReferenceHeight(path);
	unlink(path);
	g_cases++;
	if (got != expected) {
		std::fprintf(stderr, "FAIL %s: expected %d, got %d\n", what, expected, got);
		g_failed++;
	}
}

std::string Plan(const std::string& extra, const std::string& first_mod_name) {
	return "{\"id\": \"PPSA38500\", \"version\": \"01.002.001\", \"process\": \"eboot.bin\", " + extra +
	       "\"mods\": [{\"name\": \"" + first_mod_name +
	       "\", \"enabled\": true, \"memory\": [{\"offset\": \"62eadc0\", \"off\": \"c3\", \"on\": \"c3\"}]}]}";
}

} // namespace

int main() {
	// ppsa38500-render-preset.py's plans: the explicit field (and the name agrees).
	for (const int h: {1080, 1440, 1800, 2160}) {
		const std::string out = std::to_string(h * 16 / 9) + "x" + std::to_string(h);
		Case(("generated, " + out).c_str(),
		     Plan("\"render_preset_reference_height\": " + std::to_string(h) + ", \"restart_only\": true, ",
		          "quality: render 1664x936 (level 17) -> HLX " + out),
		     h);
	}
	// The explicit field wins over the name.
	Case("field 1440, name 3840x2160", Plan("\"render_preset_reference_height\": 1440, ", "quality: render x -> HLX 3840x2160"), 1440);
	// Without the field: the first mod's name (older generated plans; the shipped plans name 3840x2160).
	Case("shipped quality plan", Plan("", "quality: render 2560x1440 (base PS5 render scale 0.667, unchanged) -> HLX 3840x2160"), 2160);
	Case("name only, 1440", Plan("", "performance: render 1280x720 (level 20) -> HLX 2560x1440"), 1440);
	Case("name only, 1800", Plan("", "balanced: render 1920x1080 (level 15) -> HLX 3200x1800"), 1800);
	// Values that are not an output height, or not a number: the name, else 2160.
	Case("field 1234", Plan("\"render_preset_reference_height\": 1234, ", "x -> HLX 2560x1440"), 1440);
	Case("field negative", Plan("\"render_preset_reference_height\": -1440, ", "no suffix"), 2160);
	Case("field as string", Plan("\"render_preset_reference_height\": \"1440\", ", "no suffix"), 2160);
	Case("name not at the end", Plan("", "x -> HLX 2560x1440 (old)"), 2160);
	Case("no mods", "{\"id\": \"PPSA38500\"}", 2160);
	Case("mods not an array", "{\"mods\": 5}", 2160);
	Case("not an object", "[1440]", 2160);
	Case("not JSON", "render_preset_reference_height 1440", 2160);
	Case("empty file", "", 2160);
	g_cases++;
	if (NativeUpscaler::Profiles::StartupPresetReferenceHeight("/nonexistent/kyty-render-preset.json") != 2160) {
		std::fprintf(stderr, "FAIL missing file: expected 2160\n");
		g_failed++;
	}
	if (g_failed != 0) {
		std::fprintf(stderr, "RenderPresetReferenceTests: %d of %d failed\n", g_failed, g_cases);
		return 1;
	}
	std::printf("RenderPresetReferenceTests: all %d passed\n", g_cases);
	return 0;
}

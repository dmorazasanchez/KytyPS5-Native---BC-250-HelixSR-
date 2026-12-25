// The frame generators: of each one description, and the choices of the menu's row that they come to. What the player reads of a choice is in
// beta/image-options.json under the same key (control/optionValues.cpp holds the two together); how much memory a generator takes it says itself
// (memoryNeed.h); how the presenter drives it is in presentation/window/frameGenDriver.h. How to add one: ../README.md.
#pragma once
#include <cstddef>
#include <cstdint>
#include <iterator>

namespace Picture::FrameGen {

enum class Maker : uint8_t {
	None,
	Fsr3, // FidelityFX FSR 3.1 (fsr3/)
	Mako, // MAKO FG by Eugenio Segala (mako/)
	NativeMotion, // Kyty's own pass on the game's motion vectors (native/)
};
struct Description {
	Maker maker;
	// It works with what the title's profile knows: it starts by itself only once that is proven, and keeps to the cadence that the profile names. Not so
	// MAKO FG, whose own program needs none.
	bool needs_profile = true;
	bool own_files     = false; // it needs files that do not come with Kyty: without them no choice of it can be made (`missing` in the catalog)
	bool own_motion    = false; // it takes the motion that a calibration measures, and so waits until that is over
	bool live_fov      = false; // it wants the field of view of the scene itself (KYTY_PSSR_FG_LIVE_FOV)
};
inline constexpr Description kGenerators[] = {
    {.maker = Maker::None},
    {.maker = Maker::Fsr3, .own_motion = true, .live_fov = true},
    {.maker = Maker::Mako, .needs_profile = false, .own_files = true},
    {.maker = Maker::NativeMotion, .own_motion = true},
};

// In the order of the menu's row. Files hold the keys, never these numbers.
enum class Mode : uint8_t {
	Off,
	Fsr3,
	Fsr3Dynamic,
	Mako,
	MakoDynamic,
	NativeMotion, // (2x only)
	Count
};
struct ModeDescription {
	Mode        mode;
	const char* key; // in the menu file
	Maker       maker   = Maker::None;
	bool        dynamic = false; // only for the refreshes the game misses; else one after each of the game's, where the display has room for two
};
inline constexpr ModeDescription kModes[] = {
    {Mode::Off, "off"},
    {Mode::Fsr3, "fsr3", Maker::Fsr3},
    {Mode::Fsr3Dynamic, "fsr3_dynamic", Maker::Fsr3, true},
    {Mode::Mako, "mako", Maker::Mako},
    {Mode::MakoDynamic, "mako_dynamic", Maker::Mako, true},
    {Mode::NativeMotion, "native_motion", Maker::NativeMotion},
};

constexpr const Description& Of(Maker maker) {
	return kGenerators[static_cast<size_t>(maker) < std::size(kGenerators) ? static_cast<size_t>(maker) : 0];
}
constexpr const ModeDescription& Of(Mode mode) {
	return kModes[mode < Mode::Count ? static_cast<size_t>(mode) : 0];
}
// A generator at a cadence. Off: it has none such.
constexpr Mode ModeOf(Maker maker, bool dynamic) {
	for (const auto& m: kModes) {
		if (m.maker == maker && m.dynamic == dynamic) return m.mode;
	}
	return Mode::Off;
}

// Every one has its description, at its own place; no two choices are the same, and none is of a generator that nobody describes.
static_assert([] {
	for (size_t i = 0; i < std::size(kGenerators); i++) {
		if (kGenerators[i].maker != static_cast<Maker>(i)) return false;
	}
	for (size_t i = 0; i < std::size(kModes); i++) {
		const auto& m = kModes[i];
		if (m.mode != static_cast<Mode>(i) || ModeOf(m.maker, m.dynamic) != m.mode || static_cast<size_t>(m.maker) >= std::size(kGenerators)) return false;
	}
	return std::size(kModes) == static_cast<size_t>(Mode::Count);
}());

} // namespace Picture::FrameGen

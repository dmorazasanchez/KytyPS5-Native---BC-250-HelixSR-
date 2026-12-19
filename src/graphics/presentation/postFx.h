#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_POSTFX_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_POSTFX_H_

#include <cstdint>
#include <string>

// Post-processing of the final frame (window/postFxPass.cpp draws it): sharpening (AMD CAS), debanding, colour
// adjust and a 3D LUT. Off unless a value is set. The values are read once from the environment
// (KYTY_POSTFX_SHARPEN, ..._DEBAND, ..._SATURATION, ..._VIBRANCE, ..._CONTRAST, ..._GAMMA, ..._BRIGHTNESS,
// ..._LUT_MIX, and KYTY_POSTFX_LUT, the .cube file), changed live from the Home menu's Picture page and kept in the
// game's menu file (SaveLines).
namespace Libs::Graphics::PostFx {

enum class Value : uint8_t { Sharpen, Deband, Saturation, Vibrance, Contrast, Gamma, Brightness, LutMix, Count };

struct Range {
	int min, max, neutral, step;
};

[[nodiscard]] Range       RangeOf(Value v);
[[nodiscard]] const char* EnvName(Value v);
[[nodiscard]] int         Get(Value v);
void                      Set(Value v, int value); // clamped to the range
// The image pipeline's one Sharpening row (KYTY_SHARPEN: game | off | 1..10; imagePipeline.h): -1 Game, 0 Off, 1..10.
// Read at start (ImagePipeline::StartSharpen: the former KYTY_UPSCALER_SHARPNESS / KYTY_POSTFX_SHARPEN without it).
[[nodiscard]] int SharpenStep();
// Sets it: with `kyty_upscaler` the upscaler sharpens (NativeUpscaler) and CAS here is off; else CAS at step x 10. Never
// both. KYTY_POSTFX_SHARPEN is no longer written (SaveLines): the menu writes KYTY_SHARPEN.
void SetSharpenStep(int step, bool kyty_upscaler);
void                      Reset();                 // every value neutral
// A value is not neutral (the LUT's strength counts only with a LUT file named).
[[nodiscard]] bool        Active();
[[nodiscard]] const std::string& LutPath(); // KYTY_POSTFX_LUT, empty: none
// The NAME=VALUE lines for the menu file: every value that is not neutral, and the LUT's strength whenever a LUT is
// named (its strength 0 turns a LUT the run script names off).
[[nodiscard]] std::string SaveLines();

} // namespace Libs::Graphics::PostFx

#endif /* EMULATOR_SRC_GRAPHICS_PRESENTATION_POSTFX_H_ */

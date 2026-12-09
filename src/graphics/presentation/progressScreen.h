#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_PROGRESSSCREEN_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_PROGRESSSCREEN_H_

namespace Libs::Graphics {

// `kyty_emulator --progress-screen <status file>`: a full-screen progress window for a one-time setup before a game
// (kytyps5-run.sh: HLX DLSS's first build). The file holds KEY=VALUE lines: title, text, note, percent (0-100) and
// state (running, done, failed). Under gamescope it marks its window like the videos (KYTY_GAMESCOPE_APPID).
int ShowProgressScreen(const char* status_path);

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_PROGRESSSCREEN_H_

#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_MAKOMODEL_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_MAKOMODEL_H_

#include <cstdint>
#include <cstdlib>
#include <string>

// MAKO FG's model (MAKO FG by Eugenio Segala, CC BY-NC 4.0) for Kyty's own MAKO FG runtime (makoRuntime.cpp). Kyty does
// not ship it. The Home menu's Graphics tab offers it when MAKO FG is greyed for want of it: after the licence is shown
// and accepted, kytyps5_mako.py (the Decky plugin's file, shipped in decky/KytyPS5-Native next to kyty_emulator; the
// plugin's Setup tab uses the same code) downloads the pinned files, checks their SHA-256 and puts them in Dir(). Its
// status file (one line) drives the row's progress bar. Kyty itself opens no network connection.
namespace Libs::Graphics::MakoModel {

// What the licence dialog names (kytyps5_mako.py VERSION / REPO / FILES; a Decky test compares them).
constexpr const char* kVersion = "V1.33";
constexpr const char* kSource  = "huggingface.co/eugeniosegala/MAKO-FG";
constexpr int         kBytes   = 77056; // transport.spv, weights.bin, LICENSE
// MAKO FG's own program (kytyps5_mako.py PROGRAM_VERSION / PROGRAM_FILES): mako-fg-host, its four model files, LICENSE,
// THIRD_PARTY_NOTICES and RUNTIME.json.
constexpr const char* kProgramVersion = "V1.34";
constexpr int         kProgramBytes   = 24061764;

// What a download is of: the model Kyty's runtime reads, or MAKO FG's own program. One runs at a time.
enum class What : uint8_t { Model, Program };

enum class Job : uint8_t {
	None,
	Running, // the helper runs
	Done,    // its last result (one day at most): ok
	Failed,  // an error (its text)
	Stopped, // the helper ended without a result
};

struct Status {
	Job         job   = Job::None;
	int64_t     done  = 0; // Running: bytes so far
	int64_t     total = 0; // Running: bytes in all
	std::string file;      // Running: the file being fetched ("-" before the first)
	std::string text;      // Done / Failed: the result's text
	std::string time;      // Done / Failed: when, "HH:MM"
	bool        here = false; // started from this Kyty (not a result of an earlier start)
};

// One status-file line: "running <done> <total> <file>", "ok <text>", "error <text>". Unknown: Job::None.
inline Status ParseLine(const std::string& line) {
	Status            s;
	const auto        sp   = line.find(' ');
	const std::string word = line.substr(0, sp);
	const std::string rest = sp == std::string::npos ? std::string() : line.substr(sp + 1);
	if (word == "running") {
		s.job = Job::Running;
		char* end = nullptr;
		s.done    = std::strtoll(rest.c_str(), &end, 10);
		s.total   = std::strtoll(end, &end, 10);
		while (*end == ' ') end++;
		s.file = end;
		if (s.done < 0 || s.total < 0 || s.done > s.total) s.done = s.total = 0;
	} else if (word == "ok" || word == "error") {
		s.job  = word == "ok" ? Job::Done : Job::Failed;
		s.text = rest;
	}
	return s;
}

// 0..1 for the row's bar (0 while the size is unknown).
inline float Fraction(const Status& s) {
	return s.total > 0 ? static_cast<float>(static_cast<double>(s.done) / static_cast<double>(s.total)) : 0.0f;
}

// Whether the menu can offer the download: kytyps5_mako.py ships next to kyty_emulator. Read once.
[[nodiscard]] bool Available();

// Whether the model's two files are in Dir() (checked again after a download).
[[nodiscard]] bool Installed();

// $XDG_DATA_HOME (else ~/.local/share), then KytyPS5-Native/mako-fg/model: where makoRuntime.cpp reads it.
[[nodiscard]] std::string Dir();

// MAKO FG's own program (mako-fg-host; the Decky plugin's Setup tab downloads it into KytyPS5-Native/mako-fg/program
// with its model files, after its terms are accepted): KYTY_MAKO_FG_HOST if set, else that folder's mako-fg-host if it
// can be run, else "". Looked up on every call (a download can end while a game runs).
[[nodiscard]] std::string HostPath();
// The model directory for that program: KYTY_MAKO_FG_PACKAGE if set; "model" next to the downloaded program when
// HostPath() is the downloaded one; else "" (the program's own).
[[nodiscard]] std::string HostPackage();

// The folder the program is downloaded into: KytyPS5-Native/mako-fg/program.
[[nodiscard]] std::string ProgramFolder();

// The helper's status for that download, read at most every 0.25 s while it runs.
[[nodiscard]] Status Get(What what = What::Model);

// Starts the download (the licence was accepted in the menu). False: not available, or one runs already.
bool Start(What what = What::Model);

// Stops a running download (SIGTERM; the helper removes its half-done folder, the model already there stays).
bool Cancel();

// Bumped when the status changes (the menu is drawn again on it).
[[nodiscard]] uint64_t Revision() noexcept;

} // namespace Libs::Graphics::MakoModel

#endif /* EMULATOR_SRC_GRAPHICS_PRESENTATION_MAKOMODEL_H_ */

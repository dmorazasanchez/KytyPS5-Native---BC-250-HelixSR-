// HLX FSR 4's running tier and its skip list from HelixSR's HLX_FSR.log (upscaler/hlxSkipNote.h), for the Home menu's
// status line. The log lines are HelixSR 3.4.1's, as the BC-250 wrote them on 2026-12-12 (12:52 with HLX_FSR_skip.txt
// holding tiers 0, 8 and 2; 13:22 with the file moved aside). Pure text, so it runs everywhere.
#include "graphics/native_gpu/upscaler/hlxSkipNote.h"

#include <cstdio>
#include <cstdlib>
#include <string>

using NativeUpscaler::HlxSkip::LogFacts;
using NativeUpscaler::HlxSkip::Note;
using NativeUpscaler::HlxSkip::Parse;
using NativeUpscaler::HlxSkip::ReadTail;

namespace {

void Check(bool value, const char* message) {
	if (!value) {
		std::fprintf(stderr, "NativeGpuHlxSkipNoteTests: failed: %s\n", message);
		std::abort();
	}
}

const char* const kHead = "[13:22:08.424000] [I] HLX-FSR-4 loaded (build Nov 15 2026 19:28:31)\n"
                          "[13:22:08.424000] [I] HLX-FSR-4 AMD's original (<name>.amd.dll or <name>.original.dll) not next to this file: HLX FSR 4 only\n"
                          "[13:22:08.424000] [I] HLX-FSR-4 GPU: AMD BC-250 (RADV GFX1013) (PCI 1002:13fe)\n"
                          "[13:22:08.580000] [I] HLX-FSR-4 GPU caps: shader model 6.8, native 16-bit ops yes, wave lanes 32-64, VRS yes\n"
                          "[13:22:08.580000] [I] HLX-FSR-4 RADV: yes, no hardware int8 dot product (INT8 set skipped)\n";
const char* const kTier0 = "[13:22:08.707000] [I] HLX-FSR-4 own runtime active: fast-m-std-k03 (tier 0), output 3840x2160, max render 2560x1440, flags 0x79\n";
std::string Skip(int tier) {
	return "[12:52:47.829000] [I] HLX-FSR-4 own runtime: tier " + std::to_string(tier) +
	       " skipped, the game ended while it was being built on this Proton or driver (delete HLX_FSR_skip.txt to try it again)\n";
}
const char* const kTier1 = "[12:52:48.101000] [I] HLX-FSR-4 own runtime active: pascal-m-std-k03 (tier 1), output 3840x2160, max render 2560x1440, flags 0x79\n";

void TestTier0NoSkip() {
	const LogFacts f = Parse(std::string(kHead) + kTier0);
	Check(f.active_tier == 0, "tier 0 read");
	Check(f.active_set == "fast-m-std-k03", "set name read");
	Check(f.skipped.empty(), "nothing skipped");
	Check(Note(f).empty(), "no note at tier 0");
}

void TestSkipListForcesTier1() {
	const LogFacts f = Parse(std::string(kHead) + Skip(0) + Skip(8) + Skip(2) + kTier1);
	Check(f.active_tier == 1, "tier 1 read");
	Check(f.active_set == "pascal-m-std-k03", "set name read");
	Check(f.skipped.size() == 3 && f.skipped[0] == 0 && f.skipped[1] == 8 && f.skipped[2] == 2, "skipped tiers in order");
	Check(Note(f) == "tier 1 (skip list)", "note names the tier");
}

void TestOtherSkipReasonsNotCounted() {
	// Tiers left out for other reasons (the INT8 set, SM 6.9 on this vkd3d-proton, a build that failed on this GPU) are
	// not the skip list: no note.
	const std::string log = std::string(kHead) +
	                        "[..] [I] HLX-FSR-4 own runtime: tier 7 skipped, this vkd3d-proton cannot build shader model 6.9 shaders (Proton Hotfix and "
	                        "Proton Experimental can)\n"
	                        "[..] [I] HLX-FSR-4 own runtime: tier 0 shader set fast-m-std-k03 could not be built on this GPU\n" +
	                        kTier1;
	const LogFacts f = Parse(log);
	Check(f.active_tier == 1, "tier 1 read");
	Check(f.skipped.empty(), "other reasons are not the skip list");
	Check(Note(f).empty(), "no note");
}

void TestNotYetActive() {
	const LogFacts f = Parse(std::string(kHead) + Skip(0));
	Check(f.active_tier == -1, "no running tier yet");
	Check(f.skipped.size() == 1, "skip line read");
	Check(Note(f).empty(), "no note before a tier runs");
	const std::string vk = "HLX FSR 4 (Vulkan): loaded (build Nov 16 2026 23:18:16)\n"
	                       "HLX FSR 4 (Vulkan): tier 0 skipped: the game ended while it was being built on this driver (delete x)\n"
	                       "HLX FSR 4 (Vulkan): tier 8 skipped: the game ended while it was being built on this driver (delete x)\n"
	                       "HLX FSR 4 (Vulkan): active: pascal-m-std-k01 (tier 1), output 3840x2160, max render 3328x1872, flags 0x49\n";
	const LogFacts v = Parse(vk);
	Check(v.active_tier == 1 && v.active_set == "pascal-m-std-k01" && v.skipped == std::vector<int> {0, 8}, "the Vulkan DLL's log");
	Check(Note(v) == "tier 1 (skip list)", "the Vulkan DLL's skip list is named");
	Check(Parse(std::string(kHead) + kTier0 + vk).active_tier == 1 && Parse(vk + kHead + kTier0).active_tier == 0, "the last load of either DLL");
	Check(Parse("").active_tier == -1 && Note(Parse("")).empty(), "empty log");
}

void TestOnlyTheLastLoadCounts() {
	// An appended log: the earlier load ran tier 1 by the skip list, the last one tier 0.
	const LogFacts f = Parse(std::string(kHead) + Skip(0) + kTier1 + kHead + kTier0);
	Check(f.active_tier == 0 && f.skipped.empty(), "the last load's facts");
	Check(Note(f).empty(), "no note");
	// And the other way round.
	const LogFacts g = Parse(std::string(kHead) + kTier0 + kHead + Skip(0) + kTier1);
	Check(Note(g) == "tier 1 (skip list)", "the last load's skip list");
}

void TestSkipAfterActiveIgnored() {
	// Lines after the running tier (a later message mentioning a tier) do not count.
	const LogFacts f = Parse(std::string(kHead) + kTier0 + Skip(0));
	Check(f.active_tier == 0 && f.skipped.empty(), "skip line after the running tier ignored");
}

void TestCrLfAndGarbage() {
	std::string log = std::string(kHead) + Skip(0) + kTier1;
	for (size_t at = log.find('\n'); at != std::string::npos; at = log.find('\n', at + 2)) log.insert(at, "\r");
	Check(Note(Parse(log)) == "tier 1 (skip list)", "CRLF lines");
	Check(Parse("own runtime active: x (tier ), y\n").active_tier == -1, "tier without digits");
	Check(Parse("own runtime active: no tier here\n").active_tier == -1, "no tier field");
	Check(Parse("own runtime: tier x skipped, the game ended while it was being built\n").skipped.empty(), "skip line without digits");
}

void TestReadTail() {
	char path[] = "/tmp/hlx-skip-note-XXXXXX";
	const int fd = mkstemp(path);
	Check(fd >= 0, "temp file");
	FILE* f = fdopen(fd, "wb");
	// More than the tail's 64 KB: an old load first, the last load at the end.
	std::string old = std::string(kHead) + kTier0;
	while (old.size() < 80 * 1024) old += "[..] [I] HLX-FSR-4 filler line\n";
	const std::string last = std::string(kHead) + Skip(0) + Skip(8) + kTier1;
	std::fwrite(old.data(), 1, old.size(), f);
	std::fwrite(last.data(), 1, last.size(), f);
	std::fclose(f);
	const std::string tail = ReadTail(path);
	Check(tail.size() == NativeUpscaler::HlxSkip::kMaxBytes, "tail bounded");
	Check(Note(Parse(tail)) == "tier 1 (skip list)", "tail holds the last load");
	std::remove(path);
	Check(ReadTail("/nonexistent/HLX_FSR.log").empty(), "missing file");
}

} // namespace

int main() {
	TestTier0NoSkip();
	TestSkipListForcesTier1();
	TestOtherSkipReasonsNotCounted();
	TestNotYetActive();
	TestOnlyTheLastLoadCounts();
	TestSkipAfterActiveIgnored();
	TestCrLfAndGarbage();
	TestReadTail();
	std::printf("NativeGpuHlxSkipNoteTests: all passed\n");
	return 0;
}

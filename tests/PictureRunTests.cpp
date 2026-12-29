// One game's run (src/graphics/picture/run/) with threads: what happens when the menu, the automatic start, the game and the frame worker want something at
// the same time. The run is the real one, made for each test over an emulator of the test's own (run/emulator.h); there is no GPU, no game and no helper
// program; the upscaler that starts is a made-up server (fakeBoard.h). What the run does for a frame, word for word, is in picture_golden_tests.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "fakeBoard.h"
#include "graphics/guest_gpu/pssr.h"
#include "graphics/picture/adapters/capturedFrame.h"
#include "graphics/picture/adapters/composite/lastPassDraw.h"
#include "graphics/picture/adapters/frameFit.h"
#include "graphics/picture/adapters/liveCheck.h"
#include "graphics/picture/adapters/pssr/packetRoute.h"
#include "graphics/picture/adapters/writerChoice.h"
#include "graphics/picture/base/base.h"
#include "graphics/picture/control/fallbackStore.h"
#include "graphics/picture/control/imageOptions.h"
#include "graphics/picture/control/settings.h"
#include "graphics/picture/control/stagedRows.h"
#include "graphics/picture/control/upscalerStatus.h"
#include "graphics/picture/framegen/generators.h"
#include "graphics/picture/framegen/stageState.h"
#include "graphics/picture/gpu/controlLayout.h"
#include "graphics/picture/gpu/image.h"
#include "graphics/picture/ledger/missingGuides.h"
#include "graphics/picture/memory/systemMemory.h"
#include "graphics/picture/run/dump.h"
#include "graphics/picture/run/emulator.h"
#include "graphics/picture/run/gameRun.h"
#include "graphics/picture/run/written.h"
#include "graphics/picture/run/menuRoom.h"
#include "graphics/picture/titles/renderSize.h"
#include "graphics/picture/upscale/sessionState.h"
#include "graphics/picture/upscale/upscalers.h"
#include "picture/check.h"
#include "picture/fakeKfd.h"
#include "picture/fakeShaders.h"
#include "picture/meanwhile.h"

using namespace Picture;
using Control::FrameGenMode;
using Control::FrameGenName;
using Control::UpscalerKind;
using Titles::Preset;

namespace {
constexpr Memory::SystemMemory kPlenty {6000, 500, 0.0, 5000, 14000, 30000}, kNone {100, 0, 0.0, 5000, 14000, 30000};
Memory::SystemMemory  g_memory = kPlenty;
std::function<void()> g_meanwhile; // once, as an upscaler's library is next looked for (kFull), or the sharpness is passed on: before and after a change is stored
std::mutex            g_memory_mutex; // for both
std::atomic<long>     g_own_takes {0}; // MiB, of the game's own upscaler, while its memory is there
std::atomic<bool>     g_own_there {true};
std::atomic<int>      g_sharpen {-1};
std::atomic<bool>     g_filter_sharpens {false}; // the filter after the picture, and not the upscaler
std::atomic<const char*> g_title {"PPSA38500"};
std::atomic<bool>     g_pssr {false}; // the loader has opened the game's PSSR
struct FakeQssr {
	std::atomic<bool>     available {false};
	std::atomic<int>      starts {0};
	std::atomic<int>      emits {0};
	std::atomic<int>      released {0};
	std::mutex            mu;
	Run::Emulator::QssrStart last_start {};
	Run::Emulator::QssrFrame last_frame {};
} g_qssr;
std::atomic<Run::GameRun*> g_shares {nullptr}; // what the frame generation of this one holds is missing in the system
thread_local int      t_looks = 0;    // how often this thread has read what memory there is
std::atomic<int>      g_looks {0};    // how often anybody has read what memory there is
} // namespace

namespace {
void InTheMiddle() {
	std::function<void()> meanwhile;
	{
		std::lock_guard lock(g_memory_mutex);
		meanwhile = std::exchange(g_meanwhile, nullptr);
	}
	if (meanwhile) meanwhile();
}
constexpr const char* kFullHome = "/kyty-run-tests-home"; // a folder of the helper's with every library in it
} // namespace

extern "C" int access(const char* path, int how) noexcept {
	static const auto real = reinterpret_cast<int (*)(const char*, int)>(dlsym(RTLD_NEXT, "access"));
	if (!std::string_view(path).starts_with(kFullHome)) return real(path, how);
	InTheMiddle();
	return 0;
}

// ---- What a run is linked with and this test plays ----
namespace Picture::Memory {
SystemMemory ReadSystemMemory(bool) {
	SystemMemory now;
	t_looks++, g_looks++;
	{
		std::lock_guard lock(g_memory_mutex);
		now = g_memory;
	}
	const long held = FakeBoard::g_server.holds, swapped = held != 0 ? FakeBoard::g_server.swapped.load() : 0;
	now.available -= held - swapped + (g_own_there ? g_own_takes.load() : 0);
	if (const auto* run = g_shares.load()) now.available -= run->guides.Stage().HeldMiB();
	now.swap_free -= swapped;
	return now;
}
long AvailableMiB() { return ReadSystemMemory(false).available; }
} // namespace Picture::Memory
namespace {
using Env = std::vector<std::pair<const char*, std::string>>;

std::optional<Run::Emulator::ModeSizes> g_mode_sizes {std::in_place}; // what the loader wrote; none: it has not got there yet

constexpr Run::Emulator kEmulator {
    .title_id            = [] { return std::string(g_title); },
    .pro_mode            = [] { return false; },
    .mode_sizes          = [](bool, bool) { return g_mode_sizes; },
    .pssr_session        = [] { return Adapters::Pssr::BaseSession {.on = g_pssr.load()}; },
    .pssr_largest_render = [] { return Size {}; },
    .pssr_undecided      = [] { return false; },
    .want_upsampling     = [](bool) {},
    .writes_own_target   = [] { return false; },
    .sharpen_step        = [] { return g_sharpen.load(); },
    .set_sharpen_step    = [](int step, bool upscaler) { g_sharpen = step, g_filter_sharpens = !upscaler, InTheMiddle(); },
    .mako_variant        = [] { return 0u; },
    .wake_held           = [] {},
    .graphics_waits_for  = [](int) { return false; },
    .lend                = {.give = [](uint64_t, uint64_t) { g_own_there = false; return uint64_t {224} << 20u; }, // (14 of its blocks: PPSA26344's 253 MiB)
                            .take = [](uint64_t, uint64_t) { g_own_there = true; return Memory::LentMemory::Ops::Taken {1, true}; }},
    .qssr                = {.available = [] { return g_qssr.available.load(); },
                            .output_format_ok = [](uint32_t fmt) { return fmt == 30u || fmt == 36u || fmt == 50u || fmt == 56u || fmt == 65u || fmt == 71u; },
                            .start = [](const Run::Emulator::QssrStart& cfg) {
                                {
                                    std::lock_guard lock(g_qssr.mu);
                                    g_qssr.last_start = cfg;
                                }
                                g_qssr.starts++;
                                Run::Emulator::QssrStarted s {};
                                s.ok          = true;
                                s.total_bytes = uint64_t {164} << 20u;
                                s.ctx_w       = (cfg.output_w + 7u) & ~7u;
                                s.ctx_h       = (cfg.output_h + 7u) & ~7u;
                                auto cp = [](std::array<uint32_t, 8>& dst, const Gpu::Texture& t) { std::memcpy(dst.data(), t.fields, sizeof(t.fields)); };
                                if (cfg.scratch_color) cp(s.color_t, Gpu::LinearTexture(0x6100000000ull, cfg.max_render_w, cfg.max_render_h, cfg.color_format));
                                if (cfg.scratch_depth) cp(s.depth_t, Gpu::LinearTexture(0x6200000000ull, cfg.max_render_w, cfg.max_render_h, cfg.depth_format));
                                if (cfg.scratch_motion) cp(s.motion_t, Gpu::LinearTexture(0x6300000000ull, cfg.max_render_w, cfg.max_render_h, cfg.motion_format));
                                if (cfg.scratch_output) cp(s.output_t, Gpu::LinearTexture(0x6400000000ull, s.ctx_w, s.ctx_h, cfg.output_format));
                                s.release = [] { g_qssr.released++; };
                                return s;
                            },
                            .emit = [](const Run::Emulator::QssrFrame& in, std::vector<uint32_t>& out_ib) {
                                {
                                    std::lock_guard lock(g_qssr.mu);
                                    g_qssr.last_frame = in;
                                }
                                g_qssr.emits++;
                                out_ib.push_back(0xc0001000u); // valid 1-dword Type-3 NOP marker representing inline QSSR PM4
                                return true;
                            }},
    .call_began          = [](uint64_t) {},
    .output_written      = [](const uint32_t (&)[8]) {},
    .picture_made        = [](const Adapters::CapturedFrame&) {},
    .guides_missing      = [](bool) { return NoGuides::None; },
    .stamps              = [] { return false; },
    .stamp_with          = [](const Gpu::ControlPage*) {},
};

void MemoryIs(const Memory::SystemMemory& now) {
	std::lock_guard lock(g_memory_mutex);
	g_memory = now;
}

// A title that renders at 1440 lines from its start on, with a TAA and a last pass that its profile knows. Never freed, as the one of the emulator.
Run::GameRun& NewRun(const Env& more, const char* title = "PPSA38500", bool loads = true) { // `loads`: its settings
	g_title = title;
	static std::vector<std::string> set;
	for (const auto& name: set) unsetenv(name.c_str());
	set.clear();
	const std::string profiles = KYTY_TITLE_PROFILES;
	Env env = {{"KYTY_UPSCALER_PROFILE", profiles + "/PPSA38500-01.002.001-4a8b2d1dc72d.json"},
	           {"KYTY_RENDER_PRESET_PATCH", profiles + "/PPSA38500-01.002.001-render-quality.json"},
	           {"KYTY_UPSCALE_PRESET", "quality"},
	           {"KYTY_UPSCALER_RUNTIME_RESULTS", ""}};
	env.insert(env.end(), more.begin(), more.end());
	for (const auto& [name, value]: env) setenv(name, value.c_str(), 1), set.emplace_back(name);
	PictureTests::FakeKfd::Install(FakeBoard::kDrm);
	FakeBoard::g_server.there = FakeBoard::g_server.late = FakeBoard::g_server.dies = false;
	FakeBoard::g_server.takes = FakeBoard::g_server.swapped = 0;
	g_own_takes = 0;
	g_own_there = true;
	g_shares    = nullptr;
	g_qssr.available = false;
	g_qssr.starts = g_qssr.emits = g_qssr.released = 0;
	Control::ClearFallback("upscaler");
	g_sharpen = -1;
	MemoryIs(kPlenty);
	static auto& runs = *new std::vector<Run::GameRun*>; // (held, so that a leak checker finds nothing lost)
	auto&        run  = *runs.emplace_back(new Run::GameRun(kEmulator));
	run.title.ReadFiles();
	if (loads) run.choices.Load();
	return run;
}
// In the middle of the next change: `f` on a thread of its own. The change goes on when that has ended, or after a while: when it waits for the change.
std::thread g_other;
void        Meanwhile(std::function<void()> f) {
    std::lock_guard lock(g_memory_mutex);
    g_meanwhile = [f = std::move(f)] {
        static std::atomic<bool> done;
        done    = false;
        g_other = std::thread([f] { f(), done = true; });
        for (int i = 0; i < 50 && !done; i++) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    };
}
void Joined() {
	CHECK(g_other.joinable()); // the change was in its middle once
	g_other.join();
}
} // namespace

const Env kFull = {{"KYTY_HLX_HOME", kFullHome}};
// The player chooses another upscaler; the translator sees at that moment that the game renders at another size, and follows it.
PICTURE_TEST(RunKeepsTheGamesSize) {
	auto& run = NewRun(kFull);
	CHECK(run.choices.Now().preset == Preset::Quality && Titles::LevelSize(run.choices.Now().level).h == 1440);
	Meanwhile([&] { run.choices.RenderAt(Titles::LevelOfSize({1920, 1080})); });
	run.changes.Apply({.upscaler = UpscalerKind::HlxFull});
	Joined();
	const auto now = run.choices.Now();
	CHECK(now.upscaler == UpscalerKind::HlxFull);
	CHECK(Titles::LevelSize(now.level).h == 1080 && now.preset == Preset::Performance);
}

// The game goes to another size after the player has looked at the menu, and before his choice of an upscaler gets there: he has not asked for the old one.
PICTURE_TEST(RunAnOldSizeIsNotAsked) {
	auto& run = NewRun({});
	run.choices.RenderAt(Titles::LevelOfSize({1920, 1080}));
	run.changes.Apply({.upscaler = UpscalerKind::Fsr3});
	const auto now = run.choices.Now();
	CHECK(now.upscaler == UpscalerKind::Fsr3 && Titles::LevelSize(now.level).h == 1080 && now.preset == Preset::Performance);
}
// He asks for the size that is in use, and at that moment the game goes to another: he gets the one he has asked for.
PICTURE_TEST(RunTakesTheSizeThatIsThere) {
	auto& run = NewRun(kFull);
	CHECK(run.choices.Now().preset == Preset::Quality);
	Meanwhile([&] { run.choices.RenderAt(Titles::LevelOfSize({1920, 1080})); });
	run.changes.Apply({.upscaler = UpscalerKind::HlxFull, .render = {{.preset = Preset::Quality, .level = run.choices.LevelOf(Preset::Quality)}}});
	Joined();
	CHECK(run.choices.Now().preset == Preset::Quality && Titles::LevelSize(run.choices.Now().level).h == 1440);
}

// The player asks for a size, which goes before the one that the game was seen at.
PICTURE_TEST(RunTakesThePlayersSize) {
	auto& run = NewRun(kFull);
	Meanwhile([&] { run.choices.RenderAt(Titles::LevelOfSize({1920, 1080})); });
	run.changes.Apply({.upscaler = UpscalerKind::HlxFull, .render = {{.preset = Preset::UltraQuality, .level = run.choices.LevelOf(Preset::UltraQuality)}}});
	Joined();
	CHECK(run.choices.Now().preset == Preset::UltraQuality && Titles::LevelSize(run.choices.Now().level).h > 1440);
}

// The Render resolution row fixes a size, then gives it back: the game, whose table of sizes the profile maps, chooses it again.
PICTURE_TEST(RunGivesTheSizeBack) {
	using Kind = RenderResolution::Kind;
	auto& run  = NewRun({{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA26344-02.002.000-0c5377bb5fa7.json"},
	                     {"KYTY_RENDER_PRESET_PATCH", ""},
	                     {"KYTY_UPSCALE_PRESET", ""}});
	run.title.RunsCode(Run::Title::Code::Profiled); // (its FSR 3 has run)
	run.changes.SetRenderSize({Kind::Fixed, 1440}, true);
	CHECK(Titles::LevelSize(run.choices.Now().level).h == 1440 && run.choices.Now().preset == Preset::Quality);
	run.changes.SetRenderSize({Kind::Default, 0}, true);
	CHECK(run.choices.Now().level == Titles::kNoLevel && run.choices.Now().preset == Preset::Dynamic);
}

// The automatic start is under way when the player chooses: his choice stands, whoever comes first.
PICTURE_TEST(RunPlayerBeforeTheAutomaticStart) {
	const Env automatic = {{"KYTY_UPSCALER", "auto"}, {"KYTY_UPSCALER_AUTO", "fsr3"}, {"KYTY_FRAMEGEN", "fsr3"}};
	auto&     run       = NewRun(automatic);
	Meanwhile([&] {
		run.changes.Apply({.upscaler = UpscalerKind::Hlx});
		run.changes.SetFrameGen(FrameGenMode::Off);
	});
	run.changes.InputProven();
	Joined();
	CHECK(run.choices.Now().upscaler == UpscalerKind::Hlx);
	CHECK(run.choices.Now().framegen == FrameGenMode::Off);

	auto& before = NewRun(automatic);
	before.changes.Apply({.upscaler = UpscalerKind::Game}); // (the game's own is a choice too)
	before.changes.SetFrameGen(FrameGenMode::Off);
	before.changes.InputProven();
	CHECK(before.choices.Now().upscaler == UpscalerKind::Game && before.choices.Now().framegen == FrameGenMode::Off);

	auto& alone = NewRun(automatic);
	alone.changes.InputProven();
	CHECK(alone.choices.Now().upscaler == UpscalerKind::Fsr3 && alone.choices.Now().framegen == FrameGenMode::Fsr3);
}

// A title with its own FSR 3 loads the settings at that FSR 3's first job. The player who turns frame generation off in the menus before is not overruled then, by
// the start or by the automatic one, not even when the choice comes as they are loaded.
PICTURE_TEST(RunPlayerBeforeTheSettings) {
	const auto own_fsr3 = [](const char* framegen, const char* upscaler) {
		return Env {{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA26344-02.002.000-0c5377bb5fa7.json"}, {"KYTY_FRAMEGEN", framegen}, {"KYTY_UPSCALER", upscaler}};
	};
	for (const char* framegen: {"fsr3", "auto"}) {
		for (const char* upscaler: {"fsr3", "auto"}) {
			auto& run = NewRun(own_fsr3(framegen, upscaler), "PPSA26344", false);
			run.changes.SetFrameGen(FrameGenMode::Off);
			run.title.RunsCode(Run::Title::Code::Profiled);
			run.choices.Load();
			run.changes.InputProven();
			CHECK(run.choices.Now().framegen == FrameGenMode::Off);
		}
	}
	for (int i = 0; i < 40; i++) {
		auto&       run = NewRun(own_fsr3("fsr3", "game"), "PPSA26344", false);
		std::thread menu([&] { run.changes.SetFrameGen(FrameGenMode::Off); });
		run.title.RunsCode(Run::Title::Code::Profiled);
		run.choices.Load();
		menu.join();
		CHECK(run.choices.Now().framegen == FrameGenMode::Off);
	}
}

// HLX FSR 4 Full is not among the upscaler files, and HLX DLSS is not built yet: the one cannot be chosen, and Lite stands in for it at the start; the other
// can, for it comes at the next start of the game.
PICTURE_TEST(RunWithoutTheLibraries) {
	auto& run = NewRun({{"KYTY_HLX_HOME", "/nonexistent"}, {"KYTY_HLX_PROTON", "/nonexistent"}, {"KYTY_UPSCALER", "hlx_fsr4_full"}});
	CHECK(run.choices.Now().upscaler == UpscalerKind::Hlx && run.choices.StoodInFor() == UpscalerKind::HlxFull);
	const auto asked = [](Run::GameRun& r) { // in the menu's row, as the player reads it: what he asked for, not what stands in
		std::this_thread::sleep_for(std::chrono::milliseconds(600)); // (a tick does something every half second)
		r.notices.Tick();
		for (const auto& f: Control::RunningFallbacks().All()) {
			if (f.row == "upscaler") return f.asked;
		}
		return std::string();
	};
	CHECK(asked(run) == Control::UpscalerName(UpscalerKind::HlxFull));
	for (int u = 0; u < static_cast<int>(UpscalerKind::Count); u++) {
		const auto kind = static_cast<UpscalerKind>(u);
		CHECK(run.changes.Available(kind) == (Upscale::Of(kind).comes != Upscale::Library::InSomeReleases));
	}
	CHECK(!run.changes.Available(UpscalerKind::HlxFull) && run.changes.Available(UpscalerKind::HlxDlss));
	run.changes.Apply({.upscaler = UpscalerKind::HlxFull});
	CHECK(run.changes.Refused() && run.changes.Refused()->why == Control::kNotInTheFiles);
	CHECK(run.choices.Now().upscaler == UpscalerKind::Hlx && run.choices.StoodInFor() == UpscalerKind::HlxFull);
	run.changes.Apply({.upscaler = UpscalerKind::HlxDlss});
	CHECK(!run.changes.Refused() && run.choices.Now().upscaler == UpscalerKind::HlxDlss && run.choices.StoodInFor() == UpscalerKind::Game);
	CHECK(asked(run) == Control::UpscalerName(UpscalerKind::HlxDlss));

	auto& there = NewRun({{"KYTY_UPSCALER", "hlx_dlss_e"}}); // (it is started all the same: what is missing is told when the start fails)
	CHECK(there.choices.Now().upscaler == UpscalerKind::HlxDlss && there.choices.StoodInFor() == UpscalerKind::Game);
}

// A title whose profile takes only the dynamic cadence: the player reads which mode he asked for and which one runs, at the start and at a change.
PICTURE_TEST(RunTellsTheCadenceOfTheTitle) {
	const std::string shipped = std::string(KYTY_TITLE_PROFILES) + "/PPSA38500-01.002.001-4a8b2d1dc72d.json";
	std::ifstream     in(shipped);
	auto              profile = nlohmann::json::parse(in);
	profile["runtime"]["taa"]["framegen_cadence"] = "dynamic_only";
	const auto file = std::filesystem::temp_directory_path() / ("kyty-run-tests-" + std::to_string(getpid()) + ".json");
	std::ofstream(file) << profile;

	auto&      run  = NewRun({{"KYTY_UPSCALER_PROFILE", file.string()}, {"KYTY_FRAMEGEN", "fsr3"}});
	const auto told = [] {
		for (const auto& f: Control::RunningFallbacks().All()) {
			if (f.row == "framegen_cadence") return f.asked + " > " + f.running;
		}
		return std::string();
	};
	const std::string both = std::string(FrameGenName(FrameGenMode::Fsr3)) + " > " + FrameGenName(FrameGenMode::Fsr3Dynamic);
	CHECK(run.title.Profile().framegen.dynamic_only && run.choices.Now().framegen == FrameGenMode::Fsr3Dynamic && told() == both);
	run.changes.SetFrameGen(FrameGenMode::Off);
	CHECK(told().empty());
	run.changes.SetFrameGen(FrameGenMode::Fsr3);
	CHECK(run.choices.Now().framegen == FrameGenMode::Fsr3Dynamic && told() == both);
	run.changes.SetFrameGen(FrameGenMode::Off);
	std::filesystem::remove(file);
}

// HLX DLSS is not built on this PC yet: the player reads that it comes at the next start, before any packet was tried.
PICTURE_TEST(RunTellsWhatIsNotBuiltYet) {
	const auto told = [](const char* upscaler) {
		auto& run = NewRun({{"KYTY_NATIVE_PSSR", "hlx-hdr"}, {"KYTY_HLX_HOME", "/nonexistent"}, {"KYTY_HLX_PROTON", "/nonexistent"}, {"KYTY_UPSCALER", upscaler}});
		run.notices.Tick();
		for (const auto& f: Control::RunningFallbacks().All()) {
			if (f.row == "upscaler" && f.why.find("at the next game start") != std::string::npos) return f.asked;
		}
		return std::string();
	};
	g_pssr = true;
	CHECK(told("hlx_dlss_e") == Control::UpscalerName(UpscalerKind::HlxDlss) && told("hlx_fsr4").empty());
	g_pssr = false;
}

// Every generator that reads guides works on the packets of a game's PSSR; the scene's own field of view is looked for only for one that wants it.
PICTURE_TEST(RunGeneratorsOnPackets) {
	for (const bool pssr: {false, true}) {
		g_pssr    = pssr;
		auto& run = NewRun({{"KYTY_NATIVE_PSSR", "hlx-hdr"}});
		for (const auto& m: FrameGen::kModes) {
			run.choices.Change([&](Control::Choices& c) { c.framegen = m.mode; });
			CHECK(run.guides.Chosen().maker == m.maker && run.guides.Chosen().dynamic == m.dynamic);
			CHECK(run.guides.ForPackets() == (pssr && m.maker != FrameGen::Maker::None));
			CHECK(run.guides.WantsLiveFov() == (pssr && m.maker == FrameGen::Maker::Fsr3));
		}
	}
	g_pssr = false;
}

// What the player reads of frame generation is its last state, whichever thread changed it: there is no memory for it, then it is off.
PICTURE_TEST(RunTellsTheLastState) {
	auto&      run    = NewRun({});
	const auto waits  = [] {
        const auto all = Control::RunningFallbacks().All();
        return std::any_of(all.begin(), all.end(), [](const auto& f) { return f.row == "framegen_pause" || f.row == "framegen"; });
	};
	MemoryIs(kNone);
	run.changes.SetFrameGen(FrameGenMode::Fsr3);
	(void)run.guides.Stage().GuidesFor({3840, 2160}); // (a frame that could have guides: the question is asked)
	for (int i = 0; i < 200 && !waits(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	CHECK(waits());
	for (int i = 0; i < 100; i++) {
		std::thread other([&] { run.changes.SetFrameGen(FrameGenMode::Fsr3); });
		run.guides.Stage().Choose({});
		other.join();
	}
	run.changes.SetFrameGen(FrameGenMode::Off);
	std::this_thread::sleep_for(std::chrono::milliseconds(300)); // (the stage has looked once more)
	CHECK(!waits());
	MemoryIs(kPlenty);
}

// A start lays the images out while the translator looks what they are: it finds none until the upscaler runs. (Here no server comes up, so it never does.)
PICTURE_TEST(RunStartsWhileRecordLooks) {
	auto& run = NewRun({});
	run.changes.Apply({.upscaler = UpscalerKind::Fsr3});
	std::atomic<bool> over {false};
	bool              none = true;
	std::thread       record([&] {
        while (!over) {
            const auto& images = run.upscaler.Images();
            none               = none && images.region[Adapters::kColor].w == 0 && !images.output_as_target;
        }
	});
	auto& session = run.upscaler.Session();
	int   starts  = 0;
	for (int i = 0; i < 20; i++) {
		const auto asked = run.upscaler.Ask({}, {.chosen = true, .checked = true, .run = session.Now()});
		starts += asked == Adapters::Admission::Starts ? 1 : 0;
		while (session.Now().phase == Upscale::Phase::Starting) std::this_thread::sleep_for(std::chrono::milliseconds(1));
		CHECK(session.Now().phase == Upscale::Phase::Failed);
		session.NewAttempt();
	}
	over = true;
	record.join();
	CHECK(starts == 20 && none);
}

// RECORD notes a draw while VideoOut's line about a flip is written.
PICTURE_TEST(RunFlipsAreFreeForTheLog) {
	auto& flips = NewRun({}).flips;
	for (int i = 0; i < 599; i++) (void)flips.FrameOf(0x1000, 0); // (a line at the 600th)
	PictureTests::Meanwhile other([&] { (void)flips.FrameOf(0x1000, 0); });
	(void)flips.FrameOf(0x1000, 0);
	CHECK(other.AtOnce(1));
}

// ---- With an upscaler ----
namespace {
template <class Done>
bool Soon(Done done, int ms = 8000) {
	for (int i = 0; i < ms && !done(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
	return done();
}
// A frame as its TAA shows it, all of it at the size the title renders at.
Adapters::CapturedFrame TaaFrame() {
	Adapters::CapturedFrame s;
	constexpr Size          kRender {2560, 1440};
	const auto              image = [&](unsigned role, uint32_t format) {
        s.res[role] = {.t = Gpu::LinearTexture(0x4000000000ull + role * 0x10000000ull, kRender.w, kRender.h, format), .present = true};
	};
	image(Adapters::kColor, Gpu::kRgba16f);
	image(Adapters::kDepth, Gpu::kR32f);
	image(Adapters::kMotion, Gpu::kRg16f);
	image(Adapters::kOutput, Gpu::kRgba16f);
	s.stage      = 4;
	s.n.render   = kRender;
	s.n.output   = kRender;
	s.n.frame_ms = 25;
	s.n.jitter[0] = std::numeric_limits<float>::quiet_NaN(); // (no server gets such a number)
	return s;
}
// The player chooses Kyty's FSR 3.1, and a frame asks for its start.
void Starts(Run::GameRun& run) {
	FakeBoard::g_server.there = true;
	FakeBoard::g_server.frames.clear();
	run.changes.Apply({.upscaler = UpscalerKind::Fsr3});
	run.frames.StartWorker();
	CHECK(run.upscaler.Ask(TaaFrame(), {.chosen = true, .checked = true, .run = run.upscaler.Session().Now()}) == Adapters::Admission::Starts);
}
void Proves(Run::GameRun& run) { // the check of its first frames passes
	for (int i = 0; i < Adapters::LiveCheck::kPasses; i++) run.title.Complete(TaaFrame());
	CHECK(run.title.Verified());
}
const std::string kWaits = Control::kWaitsForMemory;
struct AllLines { // of the log, from all threads
	AllLines() {
		Set("");
		LogSetSink([](const char* line) {
			std::lock_guard lock(g_lines_mutex);
			g_lines += line;
		});
	}
	~AllLines() { LogSetSink(nullptr); }
	AllLines(const AllLines&)            = delete;
	AllLines& operator=(const AllLines&) = delete;
	[[nodiscard]] bool Any(const char* part) const {
		std::lock_guard lock(g_lines_mutex);
		return g_lines.find(part) != std::string::npos;
	}

private:
	static void Set(const char* to) {
		std::lock_guard lock(g_lines_mutex);
		g_lines = to;
	}
	inline static std::mutex  g_lines_mutex;
	inline static std::string g_lines;
};
void Leaves(Run::GameRun& run) { // the player goes back to the game's own: nobody looks for room any more
	run.changes.Apply({.upscaler = UpscalerKind::Game});
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
}
std::string RowOfUpscaler(Run::GameRun& run) { // as the player reads it: what runs instead, and why; empty: it runs as asked, or nothing is said yet
	std::this_thread::sleep_for(std::chrono::milliseconds(600)); // (a tick does something every half second)
	run.notices.Tick();
	for (const auto& f: Control::RunningFallbacks().All()) {
		if (f.row == "upscaler") return f.running + ": " + f.why;
	}
	return {};
}
} // namespace

// The server's first frame is a trial on the start's thread, in the sizes that the game's first one will have: it is upscaled at the last pass, though this title's
// TAA writes at the render size. Meanwhile nothing runs. Then the game's first frame begins a history of its own.
PICTURE_TEST(RunTriesTheUpscalerFirst) {
	auto& run                       = NewRun({});
	auto& session                   = run.upscaler.Session();
	FakeBoard::g_server.holds_trial = true;
	g_sharpen = 7;
	Starts(run);
	CHECK(Soon([] { return FakeBoard::g_server.Frames().size() == 1; }));
	(void)run.upscaler.TakeHistoryBegins(); // (the choice has asked for one too)
	CHECK(session.Now().phase == Upscale::Phase::Starting && run.upscaler.Images().region[Adapters::kColor].w == 0 && run.frames.StageFacts().upscaler_ahead);
	FakeBoard::g_server.holds_trial = false;
	CHECK(Soon([&] { return session.Running(); }) && !run.frames.StageFacts().upscaler_ahead && FakeBoard::g_images == 6);
	CHECK(run.upscaler.TakeHistoryBegins());
	const auto trial = FakeBoard::g_server.Frames().front();
	CHECK(trial.id == 0 && trial.reset == 1 && trial.rw == 2560 && trial.rh == 1440 && trial.ow == 3840 && trial.oh == 2160);
	CHECK(trial.frame_ms == 25 && trial.jitter[0] == 0 && trial.sharpen == 1 && trial.sharpness == 0.7f);
	auto later = TaaFrame(); // a last pass's frame has the upscaler's own image for its output
	later.res[Adapters::kOutput].t = Gpu::LinearTexture(0x5000000000ull, 3840, 2160, Gpu::kRgba16f);
	Adapters::SetExtents(later);
	const auto n = run.upscaler.NumbersOf(later);
	CHECK(n.render == Size(2560, 1440) && n.output == Size(3840, 2160));
	run.upscaler.AskStop();
	CHECK(Soon([&] { return session.Now().phase == Upscale::Phase::Off; }) && FakeBoard::g_images == 0);

	FakeBoard::g_server.trial_status = Upscale::Wire::kStatusNoRoom; // the network does not fit after all
	Starts(run);
	CHECK(Soon([&] { return session.Now().phase == Upscale::Phase::Waiting; }) && session.Now().no_room && FakeBoard::g_images == 0);
	CHECK(FakeBoard::g_server.ended == FakeBoard::g_server.started);
	FakeBoard::g_server.trial_status = 0;
	Leaves(run);
}

namespace {
// RECORD's hand to the frame worker, without a game's pass for it. (An explicit instantiation may name a private member.)
Run::InFlight& FlightOf(Run::Frames& f);
template <auto Flight>
struct OpenFrames {
	friend Run::InFlight& FlightOf(Run::Frames& f) { return f.*Flight; }
};
template struct OpenFrames<&Run::Frames::flight_>;
void Owes(Run::GameRun& run, uint64_t id) {
	auto s         = std::make_shared<Adapters::CapturedFrame>(TaaFrame());
	s->id          = id;
	s->n.jitter[0] = 0;
	Adapters::SetExtents(*s);
	FlightOf(run.frames).Owe(s);
}
void GpuMarks(Run::GameRun& run, Upscale::ImageWork work, uint64_t id) { // it is through the frame's work with the upscaler's images
	if (const uint64_t at = run.upscaler.ImagesDoneAt(work, id); at != 0) {
		__atomic_store_n(reinterpret_cast<uint32_t*>(run.page.Page().Cpu() + (at - run.page.Page().Va())), static_cast<uint32_t>(id), __ATOMIC_RELEASE);
	}
}
bool Opens(Run::GameRun& run, uint64_t id) { // its gate, looked at as the translator does
	auto& word = const_cast<uint32_t&>(FlightOf(run.frames).Worker().GateWords()[id % Gpu::kSlots]);
	return Soon([&] { return std::atomic_ref<uint32_t>(word).load(std::memory_order_acquire) == id; });
}
} // namespace

// The GPU never gets to a frame that a pass in place asked for: the upscaler does not see it, so the next one begins a new history, and only that.
PICTURE_TEST(RunBeginsAHistoryBehindAFrameNeverReached) {
	auto& run = NewRun({});
	Starts(run);
	CHECK(Soon([&] { return run.upscaler.Session().Running(); }));
	for (const auto& [id, reached, reset]: {std::tuple {1ull, true, 1}, {2ull, true, 0}, {3ull, false, 0}, {4ull, true, 1}, {5ull, true, 0}}) {
		if (!reached) run.upscaler.UsesImages(Upscale::ImageWork::Frame, id);
		Owes(run, id);
		run.frames.InputsPassed(id, reached);
		CHECK(Opens(run, id));
		const auto last = FakeBoard::g_server.Frames().back();
		CHECK(reached ? last.id == id && static_cast<int>(last.reset) == reset : last.id == id - 1);
	}
	run.upscaler.AskStop();
	CHECK(Soon([&] { return run.upscaler.Session().Now().phase == Upscale::Phase::Off; }) && FakeBoard::g_images == 6); // (frame 3 may still write them: they stay)
	GpuMarks(run, Upscale::ImageWork::Frame, 3); // the GPU has got through it after all
	CHECK(Soon([] { return FakeBoard::g_images == 0; }));
}

// RECORD throws every third frame away while the worker has it recorded ahead, and owes it again under its number: each gate opens once, and a stop waits for nobody.
PICTURE_TEST(RunTakesFramesBack) {
	auto& run = NewRun({{"KYTY_HLX_PRERECORD", "1"}});
	Starts(run);
	CHECK(Soon([&] { return run.upscaler.Session().Running(); }));
	for (uint64_t id = 1; id <= 60; id++) {
		std::shared_ptr<Run::Written> written;
		Owes(run, id);
		if (id % 3 == 0) {
			Run::WrittenNow(&written)->frames.push_back({.id = id, .before = nullptr});
			if (id % 2 == 0) std::this_thread::sleep_for(std::chrono::milliseconds(1)); // (now before the worker looks at it, now behind)
			run.frames.TakeBack(*written);
			CHECK(run.frames.StageFacts().upscaler_ahead == false && FlightOf(run.frames).Worker().Find(id) == nullptr);
			Owes(run, id);
		}
		run.frames.BufferEnds();
		run.frames.InputsPassed(id, true);
		CHECK(Opens(run, id));
		CHECK(FakeBoard::g_server.Frames().back().id == id);
	}
	Owes(run, 61);
	std::shared_ptr<Run::Written> last;
	Run::WrittenNow(&last)->frames.push_back({.id = 61, .before = nullptr});
	run.frames.TakeBack(*last);
	run.upscaler.AskStop();
	CHECK(Soon([&] { return run.upscaler.Session().Now().phase == Upscale::Phase::Off; }) && FakeBoard::g_images == 0); // (not the 30 s of a lost end mark)
}

// The upscaler's server is up and the game goes on without giving it a frame: the player does not read that it runs, nor what it costs.
PICTURE_TEST(RunTellsThatNoFrameComes) {
	static std::atomic<double> later;
	later = 0;
	MonoSetSource([] { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() + later; });
	const uint64_t taa   = PictureTests::FakeShader(1, 0x95523d71c04a6522ull); // (the profile's)
	const auto     flips = [taa](Run::GameRun& run, int n, bool asks) {
		for (int i = 0; i < n; i++) {
			if (asks) run.frames.TaaIndirect(taa, false);
			run.frames.FlipPassed();
		}
	};
	const std::string scene = std::string("Game's own: ") + Control::kNoSceneNow, unusable = std::string("Game's own: ") + Control::kUnusable;
	auto&             run   = NewRun({{"KYTY_RENDER_PRESET_PATCH", ""}, {"KYTY_UPSCALE_PRESET", ""}, {"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"}}, "PPSA01341");
	run.title.RunsCode(Run::Title::Code::Profiled);
	Proves(run);
	Starts(run);
	CHECK(Soon([&] { return run.upscaler.Session().Running(); }));
	Owes(run, 1);
	run.frames.InputsPassed(1, true);
	CHECK(Soon([&] { return run.upscaler.LastMs() > 0; }));
	flips(run, 59, false);
	later = 100; // (the game stands still, under Kyty's menu)
	CHECK(RowOfUpscaler(run).empty() && run.notices.Line().find("ms a frame") != std::string::npos);
	flips(run, 100, false);
	CHECK(RowOfUpscaler(run) == scene && run.notices.Line().find("ms a frame") == std::string::npos && !g_filter_sharpens); // (the next scene's picture is Kyty's)
	flips(run, 1000, true); // its TAA runs, and is none that can be taken
	CHECK(RowOfUpscaler(run) == unusable && g_filter_sharpens);
	run.upscaler.AskStop();
	CHECK(Soon([&] { return run.upscaler.Session().Now().phase == Upscale::Phase::Off; }));
	flips(run, 1, false);
	Starts(run);
	CHECK(Soon([&] { return run.upscaler.Session().Running(); }));
	flips(run, 100, false);
	CHECK(RowOfUpscaler(run).empty()); // the time before its start does not count
	run.upscaler.AskStop();
	CHECK(Soon([&] { return run.upscaler.Session().Now().phase == Upscale::Phase::Off; }));
	flips(run, 60, false); // none runs, and no frame comes to start one
	later = 200;
	flips(run, 1, false);
	CHECK(RowOfUpscaler(run) == scene);
	run.changes.Apply({.upscaler = UpscalerKind::Game});
	flips(run, 100, false);
	CHECK(RowOfUpscaler(run).empty() && run.frames.Idle().seconds == 0);
	MonoSetSource(nullptr);
}

namespace {
struct Helper { // somebody else's, at the end of a socket
	const std::string path = "/tmp/kyty-run-tests-" + std::to_string(getpid()) + ".sock";
	const OwnedFd     listens {socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0)};
	std::thread       serves;
	Helper() {
		sockaddr_un at {};
		at.sun_family = AF_UNIX;
		std::strncpy(at.sun_path, path.c_str(), sizeof(at.sun_path) - 1);
		unlink(path.c_str());
		CHECK(bind(listens.Get(), reinterpret_cast<sockaddr*>(&at), sizeof(at)) == 0 && listen(listens.Get(), 1) == 0);
	}
	void Serves() { // the next that connects
		FakeBoard::g_server.started++;
		serves = std::thread([this] { FakeBoard::Serve(OwnedFd(accept(listens.Get(), nullptr, nullptr))); });
	}
	~Helper() {
		if (serves.joinable()) serves.join();
		unlink(path.c_str());
	}
};
} // namespace

// HLX DLSS makes its network for one size, and the game changes its own in play. The frame of another size goes without, as those after it, and none of them has a
// gate; its network is built meanwhile, once, and then the frames are taken again. Somebody else's helper stands for the program.
PICTURE_TEST(RunBuildsWhileTheGameGoesOn) {
	Helper helper;
	auto& run     = NewRun({{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"}, {"KYTY_RENDER_PRESET_PATCH", ""}, {"KYTY_HLX_SOCKET", helper.path}}, "PPSA01341");
	auto& session = run.upscaler.Session();
	Proves(run);
	FakeBoard::g_server.frames.clear();
	run.changes.Apply({.upscaler = UpscalerKind::HlxDlss});
	run.frames.StartWorker();
	CHECK(run.upscaler.Ask(TaaFrame(), {.chosen = true, .checked = true, .run = session.Now()}) == Adapters::Admission::Starts);
	helper.Serves();
	CHECK(Soon([&] { return session.Running(); }) && FakeBoard::g_server.Frames().size() == 1);
	const auto of_size = [](uint32_t w, uint32_t h) {
		auto s     = TaaFrame();
		s.n.render = {w, h};
		return s;
	};
	(void)run.upscaler.TakeHistoryBegins();
	CHECK(run.upscaler.ReadyFor(TaaFrame()) && session.Running());

	FakeBoard::g_server.holds_trial = true;
	CHECK(!run.upscaler.ReadyFor(of_size(1920, 1080)) && !session.Running() && session.Builds() && !run.frames.StageFacts().upscaler_ahead);
	CHECK(run.upscaler.Images().region[Adapters::kColor].w != 0); // (frames that are owed still work with them)
	CHECK(Soon([] { return FakeBoard::g_server.Frames().size() == 2; }));
	CHECK(run.upscaler.Ask(of_size(1920, 1080), {.chosen = true, .checked = true, .run = session.Now()}) == Adapters::Admission::No);
	CHECK(RowOfUpscaler(run).empty()); // (it is not worth a word yet)
	FakeBoard::g_server.holds_trial = false;
	CHECK(Soon([&] { return session.Running(); }) && run.upscaler.TakeHistoryBegins());
	const auto built = FakeBoard::g_server.Frames().back();
	CHECK(built.id == 0 && built.rw == 1920 && built.rh == 1080 && built.reset == 1 && built.backend == Upscale::Wire::kBackendHlxDlss);
	CHECK(run.upscaler.ReadyFor(of_size(1920, 1080)) && !run.upscaler.SizeMoves());

	CHECK(!run.upscaler.ReadyFor(TaaFrame())); // back after one frame: once more at once, and then not any more
	CHECK(Soon([&] { return session.Running(); }) && FakeBoard::g_server.Frames().size() == 3);
	for (uint32_t i = 0; i < 20; i++) CHECK(!run.upscaler.ReadyFor(of_size(1000 + 8 * i, 600)) && session.Running());
	CHECK(run.upscaler.SizeMoves() && FakeBoard::g_server.Frames().size() == 3);
	CHECK(RowOfUpscaler(run) == std::string("Game's own: ") + Control::kSizeMoves);
	run.changes.Apply({.upscaler = UpscalerKind::Game});
	CHECK(Soon([&] { return session.Now().phase == Upscale::Phase::Off; }));
}

// Dumps beside an upscaler: its start makes the buffer for them, and a frame that was copied there becomes files. Without the buffer the log says why there are none.
PICTURE_TEST(RunDumpsBesideAnUpscaler) {
	const auto folder = std::filesystem::temp_directory_path() / ("kyty-run-dumps-" + std::to_string(getpid()));
	std::filesystem::create_directory(folder);
	static std::atomic<int> refused;
	refused = 0;
	LogSetSink([](const char* line) { refused += std::string_view(line).find("dump_refused") != std::string_view::npos ? 1 : 0; });
	const Env dumps = {{"KYTY_NATIVE_UPSCALER_DUMP_COUNT", "2"}, {"KYTY_NATIVE_UPSCALER_DUMP_EVERY", "7"}, {"KYTY_NATIVE_UPSCALER_DUMP_DIR", folder.string()}};
	for (const bool memory: {false, true}) {
		auto& run     = NewRun(dumps);
		auto& session = run.upscaler.Session();
		if (!memory) CHECK(run.page.Open()), PictureTests::FakeKfd::The().refuse = true;
		Starts(run);
		CHECK(Soon([&] { return session.Running(); }) && (run.upscaler.Staging().Cpu() != nullptr) == memory);
		const auto& planes = run.upscaler.Images().region;
		auto        frame  = TaaFrame();
		Adapters::SetExtents(frame);
		for (auto& d: frame.dims) d = {std::min(d[0], 64u), std::min(d[1], 32u)};
		if (memory) { // (the GPU has copied the depth)
			auto* depth = reinterpret_cast<float*>(run.upscaler.Staging().Cpu() + planes[Adapters::kDepth].offset);
			std::fill_n(depth, planes[Adapters::kDepth].pitch * 32, 0.5f);
		}
		Run::DumpTurns turns(run.title.Switches().diagnostics);
		Run::Dumps     writes(run.title.Switches().diagnostics, run.upscaler);
		int            taken = 0;
		for (uint64_t id = 1; id <= 30; id++) {
			frame.id   = id;
			frame.dump = turns.Take(id);
			CHECK((frame.dump >= 0) == (id == 1 || id == 7) && (frame.dump < 0 || frame.dump == taken++));
			turns.TakeBack(frame.dump); // (its commands are thrown away: it is chosen again)
			CHECK(turns.Take(id) == frame.dump);
			if (frame.dump >= 0) writes.Of(frame);
		}
		const auto file = folder / "inv0007_r_input_depth.pfm";
		CHECK(refused == 1 && Soon([&] { return std::filesystem::exists(file) && std::filesystem::file_size(file) == 14 + 32 * 16 * 12; }, memory ? 8000 : 100) == memory);
		const auto files = [&] { return std::distance(std::filesystem::directory_iterator(folder), std::filesystem::directory_iterator()); };
		if (memory) {
			CHECK(Soon([&] { return files() == 8; })); // colour, depth, motion and output of two frames
			std::ifstream     in(file, std::ios::binary);
			std::vector<char> all(14 + 12);
			float             first = 0;
			in.read(all.data(), static_cast<std::streamsize>(all.size()));
			std::memcpy(&first, &all[14], sizeof(first));
			CHECK(first == 0.5f);
		}
		run.upscaler.AskStop();
		CHECK(Soon([&] { return session.Now().phase == Upscale::Phase::Off; }));
	}
	LogSetSink(nullptr);
	std::filesystem::remove_all(folder);
}

// The system runs short in play: frame generation gives its memory back first, then the upscaler. The player reads that it waits, and nothing starts while there is
// too little.
PICTURE_TEST(RunGivesWay) {
	const Env kNoCalibration = {{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"}, {"KYTY_RENDER_PRESET_PATCH", ""}};
	auto&     run        = NewRun(kNoCalibration, "PPSA01341");
	auto&     session    = run.upscaler.Session();
	auto&     stage      = run.guides.Stage();
	run.upscaler.GameMemory().SetRanges({{0x7000000000ull, 0x7000000000ull + (253ull << 20u)}});
	Proves(run);
	Starts(run);
	CHECK(Soon([&] { return session.Running(); }) && run.upscaler.GameMemory().Away()); // (lent meanwhile)
	run.changes.SetFrameGen(FrameGenMode::Fsr3);
	CHECK(Soon([&] { (void)stage.GuidesFor({3840, 2160}); return stage.Runs(); }));

	MemoryIs({.available = 20, .swappable = 110}); // (at the first look; what lasts for 3 s is tested in picture_tests)
	CHECK(Soon([&] { return !stage.Runs(); }) && stage.Now().state == FrameGen::State::Paused);
	std::this_thread::sleep_for(std::chrono::milliseconds(600));
	CHECK(stage.Holds() && session.Running()); // the GPU may still use the guides, and the upscaler waits for the memory that they are
	CHECK(Soon([&] { stage.FlipPassed(); return !stage.Holds(); }));
	CHECK(Soon([&] { return session.Now().phase == Upscale::Phase::Waiting; }));
	CHECK(session.Now().no_room && FakeBoard::g_images == 0 && FakeBoard::g_server.ended == FakeBoard::g_server.started);
	CHECK(RowOfUpscaler(run).empty()); // it is not known yet what runs instead

	auto& own = run.upscaler.GameMemory();
	MemoryIs({.available = 224 + 63});
	run.upscaler.GiveGameMemoryBack(); // (a frame of the game's asks for it)
	CHECK(Soon([&] { return own.Short(); }) && own.Away()); // it would bring the lack back
	CHECK(RowOfUpscaler(run) == std::string(Control::kPlainScaling) + ": " + kWaits);
	MemoryIs({.available = 224 + 64});
	CHECK(Soon([&] { run.upscaler.GiveGameMemoryBack(); return !own.Away(); }));
	CHECK(RowOfUpscaler(run) == "Game's own: " + kWaits);
	const int starts = FakeBoard::g_server.started;
	for (int i = 0; i < 50; i++) {
		CHECK(run.upscaler.Ask(TaaFrame(), {.chosen = true, .checked = true, .run = session.Now()}) != Adapters::Admission::Starts);
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
	}
	CHECK(FakeBoard::g_server.started == starts);
	run.changes.SetFrameGen(FrameGenMode::Off);
	Leaves(run);

	auto& unguarded = NewRun({{"KYTY_HLX_MEMORY_GUARD", "0"}});
	MemoryIs({.available = 20});
	Starts(unguarded);
	CHECK(Soon([&] { return unguarded.upscaler.Session().Running(); }));
	std::this_thread::sleep_for(std::chrono::milliseconds(1000));
	CHECK(unguarded.upscaler.Session().Running());
	unguarded.upscaler.AskStop();
	CHECK(Soon([&] { return unguarded.upscaler.Session().Now().phase == Upscale::Phase::Off; }));
}

// The profile's passes are not the ones that this version of the game draws with, so no frame has a picture without HUD: the player reads it, and the log names
// the pass that was met. Not of a game that has had one, nor soon of one whose last pass is known: its HUD may be off for a while.
PICTURE_TEST(RunTellsOfAnUnknownHud) {
	constexpr uint64_t kSdr = 0xff9ad6962ce37a33, kHdrLast = 0x7012ebb0c0343d64, kHudBlend = 0xb5196ef797c3effc, kOther = 0xabc;
	struct Case {
		bool                  hdr;
		std::vector<uint64_t> drawn;      // the pixel shaders of its draws into the display, by their hash
		uint32_t              told_after; // frames; 0: never
		bool                  picture = false; // one frame has had one
	};
	const Case cases[] = {{false, {kOther}, 240}, {true, {kOther}, 240}, {true, {kHdrLast, kOther}, 9000}, {true, {kHdrLast, kHudBlend}, 240}, {false, {kSdr, kOther}, 240},
	                      {false, {kSdr}, 0, true}, {true, {kOther}, 0, true}};
	for (const Case& c: cases) {
		auto& run = NewRun({{"KYTY_UPSCALE_PRESET", ""}});
		run.title.ReadCalibration();
		run.title.ToldHdr(c.hdr);
		auto& stage  = run.guides.Stage();
		auto& images = run.guides.Images();
		run.changes.SetFrameGen(FrameGenMode::Fsr3);
		CHECK(Soon([&] { (void)stage.GuidesFor({3840, 2160}); return stage.Runs(); }) && run.hud.Wanted());
		const PictureTests::LogLines log;
		std::vector<uint32_t>        words;
		uint64_t                     frame = 0;
		const auto                   play  = [&](uint32_t frames) { // with the draws of each
			for (uint32_t i = 0; i < frames; i++) {
				const int set = images.sets.Reserve(++frame);
				images.sets.Record({.seq = frame, .set = set}, {});
				images.sets.Complete(set);
				for (size_t n = 0; n < c.drawn.size(); n++) {
					const uint64_t shader = PictureTests::FakeShader(static_cast<unsigned>(n), c.drawn[n]);
					(void)run.hud.CopyScene(shader, nullptr, 0, words);
					(void)run.hud.IsPass(shader);
					(void)run.hud.SaveScene(shader, {.base = 0x730000000, .size = {3840, 2160}, .format = 7}, words);
				}
				FrameGen::GuideFrame guides;
				CHECK(run.guides.Take(0, frame, &guides, frame));
				run.guides.Release(guides.set);
			}
		};
		using Control::HudMiss;
		if (c.picture) {
			play(1);
			CHECK(run.hud.CopyDisplay({.base = 0x740000000, .width = 3840, .height = 2160, .tile = 27, .format = Adapters::Hud::kChannelLayout8888}, words));
		}
		play(c.told_after != 0 ? c.told_after - 1 : 10000);
		CHECK(run.hud.Miss() == HudMiss::None && !log.Any("hudless_unknown"));
		if (c.told_after == 0) {
			run.changes.SetFrameGen(FrameGenMode::Off); // (its stage's thread goes on, and would tell of itself in another test)
			continue;
		}
		play(1);
		CHECK(run.hud.Miss() == HudMiss::NotKnown && run.hud.Miss() == HudMiss::NotKnown);
		CHECK(log.Any(c.drawn.back() == kOther ? "\"display_pass\":\"0x0000000000000abc\"" : "\"display_pass\":\"0xb5196ef797c3effc\""));
		CHECK(log.Any(c.hdr ? "\"hdr\":1" : "\"hdr\":0") && log.Any(c.drawn.front() == kOther ? "\"last_pass_seen\":0" : "\"last_pass_seen\":1"));
		std::this_thread::sleep_for(std::chrono::milliseconds(600)); // (a tick does something every half second)
		run.notices.Tick();
		const auto all = Control::RunningFallbacks().All();
		CHECK(std::any_of(all.begin(), all.end(), [](const auto& f) { return f.row == "framegen_hud" && f.why.find("this version of the game") == 0; }));
		run.changes.SetFrameGen(FrameGenMode::Off);
		CHECK(run.hud.Miss() == HudMiss::None);
	}
}

// The menu asks what is chosen before the loader has written the render size into the game's mode table. The answer of then is not the one that stays.
PICTURE_TEST(RunWaitsForTheWrittenSize) {
	const Env env = {{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"}, {"KYTY_RENDER_PRESET_PATCH", ""},
	                 {"KYTY_UPSCALE_PRESET", ""}, {"KYTY_UPSCALE_OUTPUT", "1080"}, {"KYTY_UPSCALER_RR_COMPOSITE", "1"}, {"KYTY_UPSCALER", "fsr3"}};
	g_mode_sizes = std::nullopt;
	auto& run    = NewRun(env, "PPSA01341");
	CHECK(run.choices.Offered() && !run.title.SizesKnown() && !run.title.SizedAtStart() && run.choices.Now().upscaler == UpscalerKind::Game);
	(void)run.notices.Line();
	g_mode_sizes = Run::Emulator::ModeSizes {.levels = {.first = 20}, .width = 1280, .height = 720};
	CHECK(run.choices.Offered() && run.title.SizesKnown() && run.title.SizedAtStart());
	CHECK(run.choices.Now().upscaler == UpscalerKind::Fsr3 && run.choices.Now().level == 20 && run.choices.UpscalesAtLastPass());
	CHECK(run.choices.LinesWith(run.choices.Now()) == 1080);
	g_mode_sizes.emplace();
	CHECK(run.title.Written().Now() == 20); // (written once a start)
}

// PPSA01341 at its default: the TAA writes 1440 lines, which the game's last pass stretches, and the upscaler takes that TAA's place. What is asked for is what the
// images for 1440 lines take (G236: 444 were asked for and 237 came back), at the choice and at the start; so is what the menu counts.
PICTURE_TEST(RunCountsWhatItLaysOut) {
	const Env  k1440   = {{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"},
	                      {"KYTY_RENDER_PRESET_PATCH", ""}, {"KYTY_UPSCALE_PRESET", ""}, {"KYTY_UPSCALE_OUTPUT", "1440"}};
	auto&      run     = NewRun(k1440, "PPSA01341");
	auto&      session = run.upscaler.Session();
	const long takes   = run.upscaler.NeedMiB(UpscalerKind::Fsr3, 1440, 1440), at_4k = run.upscaler.NeedMiB(UpscalerKind::Fsr3, 1440, 2160);
	CHECK(takes == 334 && at_4k == 444);
	const auto asked = [&](UpscalerKind up) { return run.choices.LinesWith({.upscaler = up, .output_h = 1800}); };
	CHECK(asked(UpscalerKind::Fsr3) == 2160 && run.choices.PassLines() == 0); // (no frame has come)
	Proves(run);
	run.choices.OutputIs(TaaFrame().n.output); // (what a frame of the TAA says)
	CHECK(asked(UpscalerKind::Fsr3) == 1440 && asked(UpscalerKind::Game) == 1440 && run.choices.PassLines() == 1440);
	MemoryIs({.available = takes + 64});
	Starts(run);
	CHECK(run.choices.Now().upscaler == UpscalerKind::Fsr3 && !run.changes.Refused());
	CHECK(Soon([&] { return session.Now().phase != Upscale::Phase::Starting; }) && session.Running() && !session.Now().no_room);
	CHECK(run.upscaler.Images().region[Adapters::kOutput].h == 1440 && run.upscaler.Images().region[Adapters::kColor].h == 1440);
	run.upscaler.AskStop();
	CHECK(Soon([&] { return session.Now().phase == Upscale::Phase::Off; }));

	MemoryIs({.available = takes + 63}); // and not a MiB less
	Starts(run);
	CHECK(Soon([&] { return session.Now().phase == Upscale::Phase::Waiting; }) && session.Now().no_room);
	Leaves(run);

	// Where it works at the last pass (PPSA38500 at a preset) its picture is 4K, or what the player asks for; the TAA's own output is the render size there.
	auto& last = NewRun({});
	last.choices.OutputIs({2560, 1440});
	auto at_1440     = static_cast<Control::Settings>(last.choices.Now());
	at_1440.upscaler = UpscalerKind::Fsr3;
	CHECK(last.choices.LinesWith(at_1440) == 2160 && last.choices.PassLines() == 0);
	at_1440.output_h = 1440;
	CHECK(last.choices.LinesWith(at_1440) == 1440);
	at_1440.level = Titles::LevelOfSize({2944, 1656}); // (an upscaler makes no picture smaller)
	CHECK(last.choices.LinesWith(at_1440) == 2160);
}

// The same title: "Upscale to" 1440 is what the TAA's place gives anyway, so nothing is said against it; 1800 would come to nothing, which is said once a frame has
// shown the TAA's height. What the upscaler makes is known from its first picture until it is gone.
PICTURE_TEST(RunSaysWhatItMakes) {
	const auto with = [](const char* output) -> Run::GameRun& {
		return NewRun({{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"},
		               {"KYTY_RENDER_PRESET_PATCH", ""}, {"KYTY_UPSCALE_PRESET", ""}, {"KYTY_UPSCALER", "fsr3"}, {"KYTY_UPSCALE_OUTPUT", output}}, "PPSA01341");
	};
	const auto told = [](Run::GameRun& run) { return run.notices.Line().find("Upscale to has no effect") != std::string::npos; };
	auto&      other = with("1800");
	CHECK(!told(other));
	other.choices.OutputIs(TaaFrame().n.output);
	CHECK(told(other));
	auto& run = with("1440");
	CHECK(!told(run));
	run.choices.OutputIs(TaaFrame().n.output);
	CHECK(!told(run));

	Proves(run);
	Starts(run);
	CHECK(Soon([&] { return run.upscaler.Session().Running(); }) && run.upscaler.MadeLines() == 0);
	auto frame = TaaFrame();
	Adapters::SetExtents(frame);
	run.upscaler.Served(frame, run.upscaler.NumbersOf(frame).output, 2.0f);
	CHECK(run.upscaler.MadeLines() == 1440);
	run.upscaler.AskStop();
	CHECK(Soon([&] { return run.upscaler.Session().Now().phase == Upscale::Phase::Off; }) && run.upscaler.MadeLines() == 0);
}

// PPSA26344's margins (ip-s0-rmbk2-025733): with the upscaler 87 MiB are available, without it and with the game's own memory still lent 247, which is less than the
// table counts for a start. It ran in that memory, so it starts there again: the player has chosen another size, or the game has.
PICTURE_TEST(RunStartsAgainWhereItRan) {
	const Env kNoCalibration = {{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"}, {"KYTY_RENDER_PRESET_PATCH", ""}};
	auto&      run     = NewRun(kNoCalibration, "PPSA01341");
	auto&      session = run.upscaler.Session();
	const long counted = run.upscaler.NeedMiB(UpscalerKind::Fsr3, 1440, 1440);
	run.upscaler.GameMemory().SetRanges({{0x7000000000ull, 0x7000000000ull + (253ull << 20u)}});
	Proves(run);
	FakeBoard::g_server.takes   = counted - 80;
	FakeBoard::g_server.swapped = 20; // (the next one takes that too at first)
	g_own_takes               = 167;
	MemoryIs({.available = counted - 80 + 87, .swappable = 62, .swap_free = 30000});
	Starts(run);
	CHECK(Soon([&] { return session.Running(); }) && Memory::ReadSystemMemory(true).available == 87 + 20);
	session.FrameOk();
	run.upscaler.AskStop();
	CHECK(Soon([&] { return session.Now().phase == Upscale::Phase::Off; }) && run.upscaler.GameMemory().Away());
	CHECK(Memory::Judge(Memory::ReadSystemMemory(true), counted, 0) == Memory::Room::NoMemory);
	CHECK(run.upscaler.NeedMiB(UpscalerKind::Fsr3, 1440, 1440) == counted - 80 && run.upscaler.NeedMiB(UpscalerKind::Hlx, 1440, 1440) == 477);
	CHECK(run.upscaler.RoomFor(UpscalerKind::Fsr3, 1440, 1440, 0) == Memory::Room::Fits && run.upscaler.RoomFor(UpscalerKind::HlxDlss, 1440, 1440, 0) != Memory::Room::Fits);
	Starts(run);
	CHECK(Soon([&] { return session.Now().phase != Upscale::Phase::Starting; }) && session.Running() && !session.Now().no_room);
	session.FrameOk();
	run.upscaler.AskStop();
	CHECK(Soon([&] { return session.Now().phase == Upscale::Phase::Off; }));

	// The game has grown meanwhile, and this one is refused. Its own upscaler has its memory again, as before all this, though little is left beside it.
	auto& own = run.upscaler.GameMemory();
	MemoryIs({.available = 247, .swappable = 62});
	Starts(run);
	CHECK(Soon([&] { return session.Now().phase == Upscale::Phase::Waiting; }) && session.Now().no_room && own.Away());
	CHECK(RowOfUpscaler(run).empty()); // (plain scaling, for a moment)
	run.upscaler.GiveGameMemoryBack();
	CHECK(Soon([&] { return !own.Away(); }) && !own.Short() && Memory::ReadSystemMemory(true).available == 80);
	CHECK(RowOfUpscaler(run) == "Game's own: " + kWaits);
	Leaves(run);
}

// PPSA03671 loads a save: 36 MiB are left, and the server is late with a frame before the three seconds of memory/pressure.h have passed. That is the end for lack of
// memory, not a failure for good: what the server took comes back, the player reads that it waits, and it starts by itself once there is room for what it took,
// ten seconds on end. His choice is the same all the time, and neither the translator nor the menu reads a file meanwhile.
PICTURE_TEST(RunComesBackAfterALoad) {
	const Env  kNoCalibration = {{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"}, {"KYTY_RENDER_PRESET_PATCH", ""}};
	auto&      run            = NewRun(kNoCalibration, "PPSA01341");
	auto&      session        = run.upscaler.Session();
	const long counted        = run.upscaler.NeedMiB(UpscalerKind::Fsr3, 1440, 1440), took = counted - 90;
	const auto asks           = [&] { return run.upscaler.Ask(TaaFrame(), {.chosen = true, .checked = true, .run = session.Now()}); };
	const AllLines log;
	Proves(run);
	FakeBoard::g_server.takes = took;
	Starts(run);
	CHECK(Soon([&] { return session.Running(); }));
	Owes(run, 1);
	run.frames.InputsPassed(1, true);
	CHECK(Opens(run, 1) && FakeBoard::g_server.Frames().back().id == 1);

	FakeBoard::g_server.late = true;
	MemoryIs({.available = took + 36});
	const auto began = std::chrono::steady_clock::now();
	for (const uint64_t id: {2, 3, 4}) Owes(run, id);
	for (const uint64_t id: {2, 3, 4}) run.frames.InputsPassed(id, true);
	CHECK(Opens(run, 4) && std::chrono::steady_clock::now() - began < std::chrono::milliseconds(1000)); // one wait of 0.5 s, not one for each frame
	CHECK(Soon([&] { return session.Now().phase == Upscale::Phase::Waiting; }) && session.Now().failed == Upscale::FailedAt::Frame);
	CHECK(log.Any("\"why\":\"timeout\"") && !log.Any("upscaler_gives_way") && FakeBoard::g_images == 0);
	CHECK(run.upscaler.NeedMiB(UpscalerKind::Fsr3, 1440, 1440) == took); // what it took is known from this end
	FakeBoard::g_server.late = false;

	const auto rows = [] {
		for (const auto& f: Control::RunningFallbacks().All()) {
			if (f.row == "upscaler") return f;
		}
		return Control::Fallback {};
	};
	t_looks = 0;
	CHECK(RowOfUpscaler(run) == "Game's own: " + kWaits && !Control::FallbackLasting(rows()) && rows().asked == Control::UpscalerName(UpscalerKind::Fsr3));
	CHECK(run.choices.Now().upscaler == UpscalerKind::Fsr3 && !run.frames.StageFacts().upscaler_ahead && !run.changes.Refused());
	MemoryIs({.available = took + 127}); // one MiB too little
	std::this_thread::sleep_for(std::chrono::milliseconds(700));
	CHECK(asks() == Adapters::Admission::No && !run.frames.StageFacts().upscaler_soon);
	MemoryIs({.available = took + 128});
	const auto room = std::chrono::steady_clock::now();
	CHECK(Soon([&] { return run.frames.StageFacts().upscaler_soon; }, 1000) && session.Now().phase == Upscale::Phase::Waiting); // frame generation lets it go first
	CHECK(Soon([&] { return session.Off(); }, 14000));
	const auto waited = std::chrono::steady_clock::now() - room;
	CHECK(waited > std::chrono::milliseconds(9500));
	CHECK(log.Any("\"event\":\"upscaler_waits\"") && Soon([&] { return log.Any("\"event\":\"upscaler_room_again\""); })); // (the line comes after the change)
	CHECK(run.frames.StageFacts().upscaler_ahead);
	CHECK(asks() == Adapters::Admission::Starts && Soon([&] { return session.Running(); }) && !run.frames.StageFacts().upscaler_soon);
	CHECK(t_looks == 0 && RowOfUpscaler(run).empty() && run.choices.Now().upscaler == UpscalerKind::Fsr3);

	FakeBoard::g_server.holds = took - 40; // (the game takes 40 MiB at the moment at which it goes: it has not come to take less by that)
	MemoryIs({.available = took + 20}); // and once more: this time it gives way itself
	CHECK(Soon([&] { return session.Now().phase == Upscale::Phase::Waiting; }) && Soon([&] { return log.Any("upscaler_gives_way"); }));
	CHECK(run.upscaler.NeedMiB(UpscalerKind::Fsr3, 1440, 1440) == took);
	Leaves(run);
	const int looks = g_looks;
	std::this_thread::sleep_for(std::chrono::milliseconds(600));
	CHECK(g_looks == looks && session.Now().phase == Upscale::Phase::Waiting); // nobody looks for one that is not chosen
	MemoryIs(kPlenty);
	Starts(run);
	CHECK(Soon([&] { return session.Running(); })); // and a choice does not wait
	run.upscaler.AskStop();
	CHECK(Soon([&] { return session.Off(); }));
}

// An upscaler that waits has nearly found room, and frame generation holds back for its start. The player takes another in these seconds, which runs at once, or goes
// back to the game's own: nothing is about to start any more, and frame generation goes on.
PICTURE_TEST(RunNothingComesSoonAfterAnotherChoice) {
	for (const auto other: {UpscalerKind::Fsr3, UpscalerKind::Game}) {
		auto& run     = NewRun({{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"}, {"KYTY_RENDER_PRESET_PATCH", ""}}, "PPSA01341");
		auto& session = run.upscaler.Session();
		auto& stage   = run.guides.Stage();
		Proves(run);
		run.frames.StartWorker();
		MemoryIs({.available = 200});
		run.changes.Apply({.upscaler = UpscalerKind::HlxDlss});
		run.changes.SetFrameGen(FrameGenMode::Fsr3);
		(void)stage.GuidesFor({3840, 2160});
		CHECK(run.upscaler.Ask(TaaFrame(), {.chosen = true, .checked = true, .run = session.Now()}) == Adapters::Admission::Starts);
		CHECK(Soon([&] { return session.Now().phase == Upscale::Phase::Waiting; }) && !run.frames.StageFacts().upscaler_soon);
		MemoryIs(kPlenty);
		CHECK(Soon([&] { return run.frames.StageFacts().upscaler_soon && stage.Now().why == FrameGen::Why::Upscaler; }) && !run.frames.StageFacts().upscaler_ahead);
		if (other == UpscalerKind::Game) {
			run.changes.Apply({.upscaler = other});
		} else {
			Starts(run);
			CHECK(Soon([&] { return session.Running(); }, 200)); // (before the watch has looked again)
		}
		CHECK(!run.frames.StageFacts().upscaler_soon && !run.frames.StageFacts().upscaler_ahead);
		CHECK(Soon([&] { return stage.Runs(); }, 12000) && session.Running() == (other != UpscalerKind::Game));
		run.changes.SetFrameGen(FrameGenMode::Off);
		Leaves(run);
		CHECK(Soon([&] { return !Upscale::IsUp(session.Now()); }));
	}
}

// The server ends for want of memory, and has given back what it had before Kyty hears of it. What there was a moment ago says why.
PICTURE_TEST(RunServerDiesForLackOfMemory) {
	auto& run     = NewRun({{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"}, {"KYTY_RENDER_PRESET_PATCH", ""}}, "PPSA01341");
	auto& session = run.upscaler.Session();
	Proves(run);
	FakeBoard::g_server.takes = 300;
	Starts(run);
	CHECK(Soon([&] { return session.Running(); }));
	MemoryIs({.available = 340}); // (40 beside it: too little, and not yet for three seconds)
	const int looks = g_looks;
	CHECK(Soon([&] { return g_looks >= looks + 2; }));
	FakeBoard::g_server.dies = true;
	Owes(run, 1);
	run.frames.InputsPassed(1, true);
	CHECK(Opens(run, 1) && Memory::AvailableMiB() == 340 && Soon([&] { return session.Now().phase == Upscale::Phase::Waiting; }));
	Leaves(run);
}

// The server is late with memory to spare: that is a failure of its own, as before, and lasts.
PICTURE_TEST(RunStopsForALateServer) {
	auto& run     = NewRun({{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"}, {"KYTY_RENDER_PRESET_PATCH", ""}}, "PPSA01341");
	auto& session = run.upscaler.Session();
	Proves(run);
	Starts(run);
	CHECK(Soon([&] { return session.Running(); }));
	FakeBoard::g_server.late = true;
	Owes(run, 1);
	run.frames.InputsPassed(1, true);
	CHECK(Opens(run, 1) && Soon([&] { return session.Now().phase == Upscale::Phase::Failed; }) && !session.Now().no_room);
	CHECK(RowOfUpscaler(run) == "Game's own: it stopped by itself");
}

// Without the guard nobody looks for room, so nothing waits: that memory was short is still what the player reads, for the frame worker has looked itself.
PICTURE_TEST(RunWithoutTheGuardWaitsForNothing) {
	auto& run     = NewRun({{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"}, {"KYTY_RENDER_PRESET_PATCH", ""},
	                        {"KYTY_HLX_MEMORY_GUARD", "0"}}, "PPSA01341");
	auto& session = run.upscaler.Session();
	Proves(run);
	Starts(run);
	CHECK(Soon([&] { return session.Running(); }));
	FakeBoard::g_server.late = true;
	MemoryIs({.available = 36});
	Owes(run, 1);
	run.frames.InputsPassed(1, true);
	CHECK(Opens(run, 1) && Soon([&] { return Upscale::StopAhead(session.Now()) || !Upscale::IsUp(session.Now()); }) && session.Now().no_room);
	CHECK(Soon([&] { return !Upscale::IsUp(session.Now()); }) && RowOfUpscaler(run) == "Game's own: there was not enough memory for it");
	CHECK(session.Now().phase == Upscale::Phase::Failed);
	for (const auto& f: Control::RunningFallbacks().All()) CHECK(f.row != "upscaler" || Control::FallbackLasting(f));
	const int looks = g_looks;
	std::this_thread::sleep_for(std::chrono::milliseconds(600));
	CHECK(g_looks == looks);
}

// It waits for more than there is, and the player takes a smaller render size: the wait is for what that needs, from now on.
PICTURE_TEST(RunWaitsForWhatIsChosenNow) {
	auto&      run     = NewRun({});
	auto&      session = run.upscaler.Session();
	const long large = run.upscaler.NeedMiB(UpscalerKind::Fsr3, 1440, 2160), small = run.upscaler.NeedMiB(UpscalerKind::Fsr3, 1080, 2160);
	CHECK(small + 128 < large + 64);
	run.choices.Change([](Control::Choices& c) { c.upscaler = UpscalerKind::Fsr3; });
	MemoryIs({.available = small + 128});
	FakeBoard::g_server.there = true;
	run.frames.StartWorker();
	CHECK(run.upscaler.Ask(TaaFrame(), {.chosen = true, .checked = true, .run = session.Now()}) == Adapters::Admission::Starts);
	CHECK(Soon([&] { return session.Now().phase == Upscale::Phase::Waiting; }));
	std::this_thread::sleep_for(std::chrono::milliseconds(600));
	CHECK(!run.frames.StageFacts().upscaler_soon);
	run.changes.Apply({.render = {{.preset = Preset::Performance, .level = run.choices.LevelOf(Preset::Performance)}}});
	CHECK(Soon([&] { return run.frames.StageFacts().upscaler_soon; }, 1000) && Soon([&] { return session.Off(); }, 7000)); // (5 s: this has not been tried)
	Leaves(run);
}

// What the automatic start picks is the player's choice of before: without room for it the choice stays, and the start waits as one that was lost in play.
PICTURE_TEST(RunAutomaticStartWaitsForRoom) {
	auto& run = NewRun({{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"}, {"KYTY_RENDER_PRESET_PATCH", ""},
	                    {"KYTY_UPSCALER", "auto"}, {"KYTY_UPSCALER_AUTO", "fsr3"}}, "PPSA01341");
	auto& session = run.upscaler.Session();
	MemoryIs({.available = 200});
	FakeBoard::g_server.there = true;
	Proves(run); // (which tells of it)
	CHECK(Soon([&] { return run.choices.Now().upscaler == UpscalerKind::Fsr3; }) && !run.changes.Refused());
	const int started = FakeBoard::g_server.started;
	CHECK(run.upscaler.Ask(TaaFrame(), {.chosen = true, .checked = true, .run = session.Now()}) == Adapters::Admission::Starts);
	CHECK(Soon([&] { return session.Now().phase == Upscale::Phase::Waiting; }) && session.Now().failed == Upscale::FailedAt::Start && FakeBoard::g_server.started == started);
	CHECK(RowOfUpscaler(run) == "Game's own: " + kWaits);
	Leaves(run);
}

namespace {
// The GPU has got through a boundary's work with the upscaler's images: the marks that the translator puts behind it.
void PassesTheImages(Run::GameRun& run, const Run::Boundary& out) {
	if (out.gate != 0 || out.reads_images) GpuMarks(run, Upscale::ImageWork::Frame, out.id);
	GpuMarks(run, Upscale::ImageWork::EarlyCopies, out.early_copies);
}
// A game's PSSR packets, one after the other, from 1080 lines in images of 1440 to 2160.
struct Packets {
	Run::GameRun& run;
	uint64_t      sent = 0;

	void Send() {
		namespace P = Libs::Graphics::Pssr;
		P::Request   r {};
		P::Extension e {};
		const auto   image = [](uint32_t (&to)[8], uint64_t at, uint32_t w, uint32_t h, uint32_t format) {
			const auto t = Gpu::LinearTexture(at, w, h, format);
			std::memcpy(to, t.fields, sizeof(to));
		};
		image(r.output, 0x5000000000ull, 3840, 2160, 36 /* R11G11B10F */);
		image(r.input, 0x4000000000ull, 2560, 1440, Gpu::kRgba16f);
		image(r.depth, 0x4100000000ull, 2560, 1440, Gpu::kR32f);
		image(r.motion, 0x4200000000ull, 2560, 1440, Gpu::kRg16f);
		r.width           = 1920;
		r.height          = 1080;
		r.context         = 42;
		r.motion_scale[0] = r.motion_scale[1] = r.pre_exposure = 1.0f;
		r.flags = e.title_flags = P::kReverseDepth;
		e.magic              = P::ExtensionMagic;
		e.dwords             = P::ExtensionDwords;
		e.source             = static_cast<uint32_t>(P::Source::Mfsr2);
		e.present            = P::kHasColorSpace | P::kHasDepthRange;
		e.depth_range[0]     = 0.125f;
		e.depth_range[1]     = 1024.0f;
		e.context_width      = 3840;
		e.context_height     = 2160;
		e.context_generation = 1;
		e.dispatch_id        = static_cast<uint32_t>(100 + ++sent);
		uint32_t body[P::PacketBodyV2];
		std::memcpy(body, &r, sizeof(r));
		std::memcpy(body + P::RequestDwords, &e, sizeof(e));
		Run::Boundary                 out;
		std::shared_ptr<Run::Written> written;
		CHECK(run.frames.TakePacket(0x9000 + sent, body, static_cast<uint32_t>(std::size(body)), {}, &out, Run::WrittenNow(&written)));
		if (out.id != 0) run.frames.InputsPassed(out.id, true);
		PassesTheImages(run, out);
		if (out.retire_id != 0) run.frames.OutputPassed(out.retire_id, true);
		run.guides.Stage().FlipPassed();
	}
	template <class Done>
	bool Until(Done done, int ms = 12000) { // a packet every 5 ms
		const auto ends = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
		while (!done() && std::chrono::steady_clock::now() < ends) {
			Send();
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return done();
	}
	[[nodiscard]] std::string Reason() const {
		const char* why = run.frames.Packets().Now().plain_reason;
		return why != nullptr ? why : "";
	}
};
// With images for 4K, so that there is an amount of memory that is too little for the upscaler and enough for frame generation.
Env For4K(Env env) {
	env.emplace_back("KYTY_UPSCALER_FIT", "0");
	return env;
}
Env WithPackets(const char* upscaler, const char* guard = "1") {
	return {{"KYTY_NATIVE_PSSR", "hlx-hdr"}, {"KYTY_UPSCALER", upscaler}, {"KYTY_HLX_MEMORY_GUARD", guard}, {"KYTY_UPSCALE_PRESET", ""}, {"KYTY_RENDER_PRESET_PATCH", ""}};
}
} // namespace

// A game's packets, and too little memory for the upscaler that the player picks: it waits, as on every other way, and frame generation, which has given way for its
// start, comes back beside it. So it does when both have waited from the start, and when the room is gone again before a packet could use it. With room for both the
// upscaler starts by itself, then frame generation. The translator reads no file for any of it.
PICTURE_TEST(RunPacketsWaitAsEveryFrame) {
	using Upscale::Phase;
	g_pssr = true;
	for (const bool picked: {true, false}) {
		auto&      run     = NewRun(For4K(WithPackets(picked ? "game" : "fsr3")), "PPSA38500", false);
		auto&      session = run.upscaler.Session();
		auto&      stage   = run.guides.Stage();
		Packets    game {.run = run};
		const long needs = run.upscaler.NeedMiB(UpscalerKind::Fsr3, 1080, 2160), all = needs - 10;
		const auto apart = [&] { return session.Now().phase == Phase::Waiting && stage.Runs(); };
		FakeBoard::g_server.there = true;
		g_shares                  = &run;
		MemoryIs({.available = (picked ? all : 100) + Memory::kKeepMiB});
		run.frames.Prepare();
		run.frames.StartWorker();
		t_looks = 0;
		game.Send();
		run.changes.SetFrameGen(FrameGenMode::Fsr3);
		(void)stage.GuidesFor({3840, 2160});
		CHECK(stage.CostMiB(run.guides.Chosen()) + 128 <= all); // (memory/returnRule.h)
		if (picked) {
			CHECK(game.Until([&] { return stage.Runs(); }) && game.Reason() == "own");
			run.changes.Apply({.upscaler = UpscalerKind::Fsr3});
		}
		CHECK(game.Until([&] { return session.Now().phase == Phase::Waiting; }) && !run.frames.StageFacts().upscaler_ahead);
		CHECK(game.Until([&] { return stage.Now().why == FrameGen::Why::Memory || apart(); }));
		MemoryIs({.available = all + Memory::kKeepMiB});
		CHECK(game.Until(apart) && run.choices.Now().upscaler == UpscalerKind::Fsr3);
		game.Send();
		CHECK(game.Reason() == "memory");
		CHECK(RowOfUpscaler(run) == std::string(Control::kPlainScaling) + ": " + kWaits);

		if (picked) { // there is room, and the game takes it before its next packet
			MemoryIs(kPlenty);
			CHECK(Soon([&] { return session.Off(); }, 14000) && run.frames.StageFacts().upscaler_ahead);
			MemoryIs({.available = all + Memory::kKeepMiB});
			CHECK(game.Until([&] { return session.Now().phase == Phase::Waiting; }) && game.Until(apart));
		} else {
			MemoryIs(kPlenty);
			CHECK(game.Until([&] { return session.Running(); }, 14000) && game.Until([&] { return stage.Runs(); }));
			CHECK(run.frames.Packets().Upscaled() > 0 && RowOfUpscaler(run).empty());
		}
		CHECK(t_looks == 0);
		run.changes.SetFrameGen(FrameGenMode::Off);
		run.changes.Apply({.upscaler = UpscalerKind::Game});
		CHECK(Soon([&] { return !Upscale::IsUp(session.Now()); }));
	}
	g_pssr = false;
}

// Frame generation runs, and the player picks an upscaler for which there would be too little even with all that it holds. It goes on meanwhile: once stopped it would
// have to find more than it ran in. With a packet of the game's as with a frame of its TAA. Where that is enough it gives way, and the upscaler starts.
PICTURE_TEST(RunFrameGenDoesNotGiveWayForNothing) {
	using Upscale::Phase;
	for (const bool packets: {false, true}) {
		g_pssr             = packets;
		auto&      run     = packets ? NewRun(For4K(WithPackets("game")), "PPSA38500", false)
		                             : NewRun(For4K({{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"}, {"KYTY_RENDER_PRESET_PATCH", ""}}), "PPSA01341");
		auto&      session = run.upscaler.Session();
		auto&      stage   = run.guides.Stage();
		Packets    game {.run = run};
		const auto frame = [&] {
			if (packets) return game.Send();
			stage.FlipPassed();
			if (run.choices.Upscales()) (void)run.upscaler.Ask(TaaFrame(), {.chosen = true, .checked = true, .run = session.Now()});
		};
		const auto until = [&](const std::function<bool()>& done) {
			for (int i = 0; i < 2400 && !done(); i++) {
				frame();
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			return done();
		};
		if (packets) {
			run.frames.Prepare();
		} else {
			Proves(run);
		}
		run.frames.StartWorker();
		FakeBoard::g_server.there = true;
		g_shares                  = &run;
		const long needs = run.upscaler.NeedMiB(UpscalerKind::Fsr3, packets ? 1080 : 1440, 2160);
		run.changes.SetFrameGen(FrameGenMode::Fsr3);
		(void)stage.GuidesFor({3840, 2160});
		const long frames = stage.CostMiB(run.guides.Chosen()), all = frames + 77;
		CHECK(all < needs && all < frames + 128);
		MemoryIs({.available = all + Memory::kKeepMiB});
		CHECK(until([&] { return stage.Runs(); }));
		const uint32_t grant = stage.Allowed(run.guides.Chosen()).number;

		run.changes.Apply({.upscaler = UpscalerKind::Fsr3});
		std::this_thread::sleep_for(std::chrono::milliseconds(600)); // (no frame asks for the start yet, and its stage has looked)
		CHECK(run.frames.StageFacts().upscaler_ahead && stage.Runs());
		CHECK(until([&] { return session.Now().phase == Phase::Waiting; }) && run.choices.Now().upscaler == UpscalerKind::Fsr3);
		const auto began = std::chrono::steady_clock::now();
		CHECK(until([&] { return std::chrono::steady_clock::now() - began > std::chrono::milliseconds(700); })); // (its stage has looked again)
		CHECK(stage.Runs() && stage.Allowed(run.guides.Chosen()).number == grant && session.Now().phase == Phase::Waiting);

		MemoryIs({.available = needs + Memory::kKeepMiB + 64}); // with what it holds there is just enough
		CHECK(until([&] { return session.Running(); }) && !stage.Runs());
		run.changes.SetFrameGen(FrameGenMode::Off);
		Leaves(run);
		CHECK(until([&] { return !Upscale::IsUp(session.Now()); }));
	}
	g_pssr = false;
}

namespace {
// A game that is upscaled on one of the three ways, a frame at a time, as RECORD, MARK and PRESENT go through it.
struct AnyRoute {
	enum class Way { InPlace, LastPass, Packets };
	Way           way;
	Run::GameRun& run;
	Packets       packets {.run = run};
	uint64_t      sent = 0, after = 0, guides = 0, resets = 0, follows = 0; // (frame generation begins anew at a number that is left out)

	static Run::GameRun& New(Way way) {
		const std::string profile = std::string(KYTY_TITLE_PROFILES) + (way == Way::InPlace ? "/PPSA01341-01.007.000-d499226cdc4b.json" : "/PPSA38500-01.002.001-4a8b2d1dc72d.json");
		g_pssr                    = way == Way::Packets;
		auto& run = way == Way::Packets    ? NewRun(For4K(WithPackets("fsr3")), "PPSA38500", false)
		            : way == Way::LastPass ? NewRun(For4K({}))
		                                   : NewRun(For4K({{"KYTY_UPSCALER_PROFILE", profile}, {"KYTY_RENDER_PRESET_PATCH", ""}}), "PPSA01341");
		if (way == Way::Packets) {
			run.frames.Prepare();
		} else {
			run.title.ReadCalibration();
			Proves(run);
			run.changes.Apply({.upscaler = UpscalerKind::Fsr3});
			CHECK(!run.title.Calibrating() && run.choices.UpscalesAtLastPass() == (way == Way::LastPass));
			if (way == Way::LastPass) (void)run.title.DrewLastPass(Adapters::Composite::LastPass::Sdr); // (an upscaler starts once it was seen)
		}
		run.frames.StartWorker();
		return run;
	}
	void Frame() {
		uint64_t id = 0;
		if (way == Way::Packets) {
			packets.Send();
			id = SequenceOf(run.frames);
		} else {
			auto s           = std::make_shared<Adapters::CapturedFrame>(TaaFrame());
			s->packet        = 0x9000 + ++sent;
			s->shader        = 7;
			s->n.jitter[0]   = 0;
			s->for_last_pass = run.choices.UpscalesAtLastPass();
			CHECK(s->for_last_pass == (way == Way::LastPass));
			s->id = s->for_last_pass ? sent : ++SequenceOf(run.frames);
			std::shared_ptr<Run::Written> written;
			Run::Boundary                 out;
			QueueOf(run.frames, s);
			(void)run.frames.TakeBoundary(s->packet, s->shader, false, &out, Run::WrittenNow(&written));
			if (sent % 5 == 0) { // (the commands are thrown away and written once more: the same frame, with the same number)
				run.frames.TakeBack(*written);
				const uint64_t first = std::exchange(out, {}).id;
				(void)run.frames.TakeBoundary(s->packet, s->shader, false, &out, Run::WrittenNow(&written));
				run.frames.BufferEnds();
				CHECK(out.id == first);
			}
			if (out.id != 0) run.frames.InputsPassed(out.id, true);
			PassesTheImages(run, out);
			id = out.id;
			run.guides.Stage().FlipPassed();
		}
		FrameGen::GuideFrame got;
		bool                 there = false;
		if (id != 0 && run.guides.Stage().Runs()) (void)Soon([&] { return there = there || run.guides.Take(after, id, &got, id); }, 20); // (the worker says that they are made)
		if (!there) return;
		CHECK(got.seq == id && id > after);
		follows += id == after + 1 ? 1 : 0;
		after = id;
		guides++, resets += got.reset ? 1 : 0;
		run.guides.Release(got.set);
	}
	template <class Done>
	bool Until(Done done, int ms = 14000) {
		const auto ends = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
		while (!done() && std::chrono::steady_clock::now() < ends) {
			Frame();
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		return done();
	}

private:
	static uint64_t& SequenceOf(Run::Frames& f);
	static void      QueueOf(Run::Frames& f, std::shared_ptr<Adapters::CapturedFrame> s);
};
template <auto Sequence, auto Queue>
struct OpenRecord {
	friend uint64_t& RecordSequence(Run::Frames& f) { return f.*Sequence; }
	friend void      RecordQueue(Run::Frames& f, std::shared_ptr<Adapters::CapturedFrame> s) { (f.*Queue)(std::move(s)); }
};
template struct OpenRecord<&Run::Frames::sequence_, &Run::Frames::Queue>;
uint64_t& RecordSequence(Run::Frames& f);
void      RecordQueue(Run::Frames& f, std::shared_ptr<Adapters::CapturedFrame> s);
uint64_t& AnyRoute::SequenceOf(Run::Frames& f) { return RecordSequence(f); }
void      AnyRoute::QueueOf(Run::Frames& f, std::shared_ptr<Adapters::CapturedFrame> s) { RecordQueue(f, std::move(s)); }
} // namespace

// An upscaler waits for memory, and there is enough for frame generation, which runs beside it: on each of the three ways every frame gives it depth and motion, one
// following the other, as with the game's own upscaler chosen. So it does where the upscaler was lost in play, and where both have waited from the start.
PICTURE_TEST(RunGuidesBesideAWaitingUpscaler) {
	using Upscale::Phase;
	for (const auto way: {AnyRoute::Way::InPlace, AnyRoute::Way::LastPass, AnyRoute::Way::Packets}) {
		for (const bool lost: {true, false}) {
			auto&    run     = AnyRoute::New(way);
			auto&    session = run.upscaler.Session();
			auto&    stage   = run.guides.Stage();
			AnyRoute game {.way = way, .run = run};
			run.changes.SetFrameGen(FrameGenMode::Fsr3);
			FakeBoard::g_server.there = true;
			if (lost) {
				CHECK(game.Until([&] { return session.Running(); }));
				CHECK(session.GiveWay(session.Now().generation));
			}
			MemoryIs({.available = 100});
			CHECK(game.Until([&] { return session.Now().phase == Phase::Waiting && !stage.Holds(); }));
			CHECK(!run.frames.StageFacts().upscaler_ahead);
			// Enough for frame generation, and too little for the upscaler.
			const long need = run.upscaler.NeedMiB(UpscalerKind::Fsr3, way == AnyRoute::Way::Packets ? 1080 : 1440, 2160), cost = stage.CostMiB(run.guides.Chosen());
			CHECK(need > cost + 128);
			MemoryIs({.available = cost + 128 + Memory::kKeepMiB});
			CHECK(game.Until([&] { return stage.Runs() && session.Now().phase == Phase::Waiting; }));
			game.Frame();
			game.guides = game.resets = game.follows = 0;
			for (int i = 0; i < 50; i++) game.Frame();
			CHECK(stage.Runs() && session.Now().phase == Phase::Waiting);
			CHECK(game.guides == 50 && game.resets == 0 && game.follows == 50);
			run.changes.SetFrameGen(FrameGenMode::Off);
			Leaves(run);
			CHECK(FakeBoard::g_images == 0);
		}
	}
	g_pssr = false;
}

// Without the guard nobody looks for room, so a packet's upscaler that its server has refused for memory does not wait: neither the log nor the row says that it does.
PICTURE_TEST(RunPacketsWithoutTheGuard) {
	g_pssr = true;
	auto& run     = NewRun(WithPackets("fsr3", "0"));
	auto& session = run.upscaler.Session();
	Packets game {.run = run};
	FakeBoard::g_server.there        = true;
	FakeBoard::g_server.trial_status = Upscale::Wire::kStatusNoRoom;
	run.frames.Prepare();
	run.frames.StartWorker();
	CHECK(game.Until([&] { return session.Now().no_room && !Upscale::IsUp(session.Now()) && session.Now().phase != Upscale::Phase::Starting; }));
	game.Send();
	CHECK(game.Reason() == "unavailable" && session.Now().phase == Upscale::Phase::Failed);
	CHECK(RowOfUpscaler(run) == std::string(Control::kPlainScaling) + ": there was not enough memory for it");
	FakeBoard::g_server.trial_status = 0;
	Leaves(run);
	g_pssr = false;
}

// The menu says of an upscaler what a start would say, and of frame generation whether it would wait: whatever memory there is, with nothing running and beside both of
// them. It reads no file for that; a thread does, as long as the menu asks.
PICTURE_TEST(RunMenuJudgesAsTheStart) {
	// The menu of a test before looks once a second, for three more after it was asked last.
	int before_us = -1;
	for (int i = 0; i < 10 && before_us != g_looks; i++) {
		before_us = g_looks;
		std::this_thread::sleep_for(std::chrono::milliseconds(1300));
	}
	CHECK(before_us == g_looks);
	const Env k1440 = {{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"},
	                   {"KYTY_RENDER_PRESET_PATCH", ""}, {"KYTY_UPSCALE_PRESET", ""}};
	auto&     run   = NewRun(k1440, "PPSA01341");
	static auto& room = *new Run::MenuRoom(run.title, run.choices, run.guides, run.upscaler, {.every = 0.02, .asked = 0.3, .old = 1}); // (never freed, as the run: its thread)
	CHECK(room.Now().budget_mib < 0); // (nobody has read it yet)
	CHECK(Soon([&] { return room.Now().budget_mib == static_cast<int>(kPlenty.available - Memory::kKeepMiB); }));
	run.choices.OutputIs(TaaFrame().n.output);
	run.upscaler.GameMemory().SetRanges({{0x7000000000ull, 0x7000000000ull + (253ull << 20u)}});

	Control::TitleCaps caps;
	caps.profile = caps.fg_guides = true;
	const auto options = [&](const Control::ImageSettings& want) { // as the menu asks for them, by the figures that are there once it has looked again
		caps.pass_output_h = run.choices.PassLines();
		for (int m = 0; m < static_cast<int>(FrameGenMode::Count); m++) {
			caps.framegen_mib[static_cast<size_t>(m)] = static_cast<int>(run.guides.Stage().CostMiB(run.guides.ChoiceOf(static_cast<FrameGenMode>(m))));
		}
		const auto before = std::chrono::steady_clock::now();
		while (std::chrono::steady_clock::now() - before < std::chrono::milliseconds(100)) {
			(void)room.Now();
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		return Control::Resolve(caps, want, {}, room.Now());
	};
	const auto same = [&](long available, const Control::ImageSettings& want) {
		MemoryIs({.available = available});
		const auto plan = options(want);
		int        waits = 0;
		for (int u = 1; u < static_cast<int>(UpscalerKind::Count); u++) {
			const auto up   = static_cast<UpscalerKind>(u);
			const long back = run.upscaler.GameMemory().MiB() + run.guides.Stage().HeldMiB() + run.upscaler.HoldsMiB();
			const bool fits = run.upscaler.RoomFor(up, 1440, run.choices.LinesWith({.upscaler = up}), back) == Memory::Room::Fits;
			const auto& o   = plan.Row(Control::RowKey::Upscaler).options[static_cast<size_t>(u)];
			CHECK(o.memory.empty() == (fits || (Upscale::IsUp(run.upscaler.Session().Now()) && up == run.choices.Now().upscaler)));
			CHECK(o.ok && o.when == Control::When::Apply && (o.memory.empty() || o.memory[0].starts_with("memory_waits:+")));
			waits += o.memory.empty() ? 0 : 1;
		}
		return waits;
	};
	Control::ImageSettings want;
	want.render_h = 1440;
	// 224 MiB of the game's own upscaler go to one of Kyty's. FSR 3.1 asks for 334, HLX FSR 4 (Lite, and Full as Lite) for 477, HLX DLSS for 545.
	CHECK(same(6000, want) == 0);
	const long own = run.upscaler.GameMemory().MiB();
	CHECK(own > 0 && same(545 - own + 64, want) == 0 && same(545 - own + 63, want) == 1);
	CHECK(same(477 - own + 63, want) == 3 && same(334 - own + 63, want) == 4);

	// Beside one that runs, whose memory comes back for the next: that one stays.
	MemoryIs(kPlenty);
	Proves(run);
	Starts(run);
	CHECK(Soon([&] { return run.upscaler.Session().Running(); }) && run.upscaler.GameMemory().Away());
	want.upscaler = UpscalerKind::Fsr3;
	const long holds = run.upscaler.HoldsMiB();
	CHECK(holds == 334 && same(64 + 545 - holds, want) == 0 && same(64 + 477 - holds, want) == 1 && same(64 + 476 - holds, want) == 3);
	// Frame generation has to find room beside it, and what it has itself counts for its other mode. With the game's own upscaler that takes its memory back.
	const auto dynamic = [&](long available, UpscalerKind up) {
		MemoryIs({.available = available});
		auto with     = want;
		with.upscaler = up;
		const auto o  = options(with).Row(Control::RowKey::FrameGen).options[static_cast<size_t>(FrameGenMode::Fsr3Dynamic)];
		CHECK(o.ok && o.when == Control::When::Apply && (o.memory.empty() || o.memory[0].starts_with("memory_waits:+"))); // (without room it can be chosen all the same)
		return o.memory.empty();
	};
	(void)run.guides.Stage().GuidesFor({2560, 1440}); // (a frame says how large they are)
	const long need = run.guides.Stage().CostMiB(run.guides.ChoiceOf(FrameGenMode::Fsr3Dynamic));
	CHECK(need > 0 && dynamic(64 + need, UpscalerKind::Fsr3) && !dynamic(63 + need, UpscalerKind::Fsr3));
	const long lent = run.upscaler.GameMemory().WholeMiB();
	CHECK(lent == 224 && dynamic(64 + need + lent - holds, UpscalerKind::Game) && !dynamic(63 + need + lent - holds, UpscalerKind::Game));

	// Nobody asks: nobody reads. (g_looks counts every reader's: the watch over the running upscaler is one, so that goes first.)
	run.upscaler.AskStop();
	CHECK(Soon([&] { return run.upscaler.Session().Now().phase == Upscale::Phase::Off; }));
	std::this_thread::sleep_for(std::chrono::milliseconds(600));
	const int looks = g_looks;
	std::this_thread::sleep_for(std::chrono::milliseconds(300));
	CHECK(g_looks == looks);
	const uint32_t changes = room.Changes();
	std::this_thread::sleep_for(std::chrono::milliseconds(1000)); // (the figures are old now)
	CHECK(room.Now().budget_mib < 0 && Soon([&] { return room.Changes() != changes; }) && room.Now().budget_mib >= 0);

	auto& unguarded = NewRun({{"KYTY_HLX_MEMORY_GUARD", "0"}}); // (a start is refused nothing then)
	(void)unguarded.menu_room.Now();
	std::this_thread::sleep_for(std::chrono::milliseconds(100));
	CHECK(unguarded.menu_room.Now().budget_mib < 0);
}

// Frame generation that is chosen while there is no room for it: the choice stands, so that the menu file gets it for the next start, and it starts by itself.
PICTURE_TEST(RunFrameGenWaitsForRoom) {
	auto& run   = NewRun({{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"}, {"KYTY_RENDER_PRESET_PATCH", ""}}, "PPSA01341");
	auto& stage = run.guides.Stage();
	Proves(run);
	MemoryIs({.available = Memory::kKeepMiB + 100});
	run.changes.SetFrameGen(FrameGenMode::Fsr3);
	const auto runs = [&] { (void)stage.GuidesFor({3840, 2160}); return stage.Runs(); };
	CHECK(Soon([&] { (void)runs(); return stage.Now().why == FrameGen::Why::Memory; }));
	for (int i = 0; i < 30; i++) {
		CHECK(!runs());
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	CHECK(run.choices.Now().framegen == FrameGenMode::Fsr3 && !std::string(Control::FrameGenWaitsFor(stage.Now())).empty());
	MemoryIs(kPlenty);
	CHECK(Soon(runs, 20000));
	run.changes.SetFrameGen(FrameGenMode::Off);
}

namespace {
// The menu over a run: its rows, and what applies them (gameMenu.cpp, ApplyStaged).
struct Menu {
	Run::GameRun&      run;
	Control::TitleCaps caps {};
	Run::MenuRoom&     room = Room(run);

	static Run::MenuRoom& Room(Run::GameRun& run) { // (never freed, as the run: its thread)
		static auto& rooms = *new std::vector<Run::MenuRoom*>;
		return *rooms.emplace_back(new Run::MenuRoom(run.title, run.choices, run.guides, run.upscaler, {.every = 0.002, .asked = 0.5, .old = 1}));
	}

	[[nodiscard]] Control::Plan Rows(const Control::ImageSettings& want, bool staged = false) const {
		return Control::Resolve(caps, want, {}, room.Now(staged ? &want : nullptr));
	}
	[[nodiscard]] std::vector<std::string> Says(const Control::ImageSettings& want, bool staged = false) const { // of the upscaler chosen
		const auto o = Rows(want, staged).Row(Control::RowKey::Upscaler).options[static_cast<size_t>(want.upscaler)];
		CHECK(o.ok && o.when == Control::When::Apply);
		return o.memory;
	}
	void MemoryIs(long mib) const { // for Kyty's additions; and the menu has seen it
		::MemoryIs({.available = mib + Memory::kKeepMiB - run.upscaler.GameMemory().MiB() - run.upscaler.HoldsMiB()});
		CHECK(Soon([&] { return room.Now().budget_mib == mib; }));
	}
	[[nodiscard]] Control::RowSetters Sets() const {
		return {.render   = [this](const RenderResolution::Choice& c) { run.changes.SetRenderSize(c, true); }, // (RrLive)
		        .upscaler = [this](UpscalerKind u) { run.changes.Apply({.upscaler = u}); },
		        .framegen = [this](FrameGenMode m) { run.changes.SetFrameGen(m); },
		        .variant  = [](Control::MakoVariant::Kind) {},
		        .output   = [this](int h) { run.changes.Apply({.output_h = h}); }};
	}
};
Control::TitleCaps Caps(Control::Backend backend, const std::vector<int>& render_heights, const std::vector<int>& outputs = {}) {
	Control::TitleCaps c;
	c.backend        = backend;
	c.profile        = true;
	c.backend_live   = backend != Control::Backend::None;
	c.render_heights = render_heights;
	c.outputs_kyty   = outputs;
	return c;
}
Adapters::CapturedFrame FullFrame() { // of a title whose images are for the largest size it may go to
	auto s = TaaFrame();
	s.res[Adapters::kReactive] = s.res[Adapters::kComposition] = {.t = Gpu::LinearTexture(0x4000000000ull, 3840, 2160, 1 /* R8 */), .present = true};
	for (auto& r: s.res) {
		if (r.present) r.t = Gpu::LinearTexture(0x4000000000ull, 3840, 2160, static_cast<uint32_t>(r.t.Format()));
	}
	s.n.render = s.n.output = {3840, 2160};
	return s;
}
Env MappedTable(const char* preset) {
	return {{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA26344-02.002.000-0c5377bb5fa7.json"},
	        {"KYTY_RENDER_PRESET_PATCH", ""}, {"KYTY_UPSCALE_PRESET", preset}, {"KYTY_HLX_HOME", "/nonexistent"}};
}
} // namespace

// What the menu says before Apply is what becomes of it: each upscaler with each render size staged beside it, whatever memory there is. The title's table of sizes is
// mapped, with a size of its default and without one. Nothing is refused: what has no room is chosen, and waits.
PICTURE_TEST(RunMenuSaysWhatBecomesOfIt) {
	using Kind = RenderResolution::Kind;
	int waits = 0, starts = 0;
	for (const char* preset: {"", "quality"}) {
		auto&      run     = NewRun(MappedTable(preset), "PPSA26344");
		auto&      session = run.upscaler.Session();
		const Menu menu {.run = run, .caps = Caps(Control::Backend::Table, {2160, 1800, 1440, 1080})};
		run.title.RunsCode(Run::Title::Code::Profiled); // (its FSR 3 has run)
		run.upscaler.GameMemory().SetRanges({{0x7000000000ull, 0x7000000000ull + (253ull << 20u)}});
		run.frames.StartWorker();
		CHECK(menu.room.Now().now.render_h == (preset[0] != '\0' ? 1440 : 2160)); // (the size that is in use, whatever the row is called)
		for (const int available: {349, 443, 599, 680}) { // (FSR 3.1 asks for 350, 444 and 706 from 1080, 1440 and 2160 lines, HLX FSR 4 for 571, 600 and 677)
			for (const int height: preset[0] != '\0' ? std::vector<int> {-1, 0} : std::vector<int> {-1, 0, 1440, 1080}) { // (-1: that row is not touched)
				for (const auto up: {UpscalerKind::Fsr3, UpscalerKind::Hlx}) {
					menu.MemoryIs(available);
					const auto                   had = run.choices.Now();
					const Control::ImageSettings want {.render = {height > 0 ? Kind::Fixed : Kind::Game, std::max(height, 0)}, .render_h = std::max(height, 0), .upscaler = up};
					const bool                   says = !menu.Says(want, height >= 0).empty();
					Control::Apply({.up = true, .rr = height >= 0, .upscaler = up, .render = want.render}, menu.Sets());
					CHECK(!run.changes.Refused() && run.choices.Now().upscaler == up);
					FakeBoard::g_server.there = true;
					CHECK(run.upscaler.Ask(FullFrame(), {.chosen = true, .checked = true, .run = session.Now()}) == Adapters::Admission::Starts);
					CHECK(Soon([&] { return session.Now().phase != Upscale::Phase::Starting; }));
					CHECK((session.Now().phase == Upscale::Phase::Waiting) == says); // (HLX FSR 4 has no files here: it fails for that where there is room)
					(says ? waits : starts)++;
					Control::Revert({.up = true, .rr = height >= 0, .upscaler = UpscalerKind::Game, .render = {had.row, had.row_value}}, menu.Sets());
					CHECK(run.choices.Now().upscaler == UpscalerKind::Game && (height < 0 || preset[0] != '\0' || run.choices.Now().level == had.level));
					CHECK(Soon([&] { return !Upscale::IsUp(session.Now()); }));
				}
			}
		}
	}
	CHECK(waits > 10 && starts > 10);
}

// Both rows staged, whichever came first, over a menu that stays open while the game takes memory: the text follows, and Apply does what it said last.
PICTURE_TEST(RunMenuFollowsTheMemory) {
	using Kind = RenderResolution::Kind;
	auto&      run = NewRun(MappedTable(""), "PPSA26344");
	const Menu menu {.run = run, .caps = Caps(Control::Backend::Table, {2160, 1440})};
	run.title.RunsCode(Run::Title::Code::Profiled);
	run.upscaler.GameMemory().SetRanges({{0x7000000000ull, 0x7000000000ull + (253ull << 20u)}});
	const Control::ImageSettings upscaler {.upscaler = UpscalerKind::Fsr3}, size {.render = {Kind::Fixed, 1440}, .render_h = 1440};
	auto                         both = size;
	both.upscaler                     = UpscalerKind::Fsr3;
	const std::vector<std::string> alone {"memory_waits:+206", "memory_fits:render=1440"};
	menu.MemoryIs(500);
	CHECK(menu.Says(upscaler) == alone && menu.Says(both, true).empty()); // the upscaler first (706), then the size (444)
	CHECK(menu.Says(size, true).empty() && menu.Says(both, true).empty()); // the size first
	const auto changes = menu.room.Changes();
	menu.MemoryIs(400);
	CHECK(menu.room.Changes() != changes && menu.Says(both, true) == std::vector<std::string> {"memory_waits:+44"});
	run.changes.SetFrameGen(FrameGenMode::Off);
	menu.MemoryIs(444);
	CHECK(menu.Says(both, true).empty());

	FakeBoard::g_server.there = true;
	run.frames.StartWorker();
	Control::Apply({.up = true, .rr = true, .upscaler = UpscalerKind::Fsr3, .render = size.render}, menu.Sets());
	CHECK(Titles::LevelSize(run.choices.Now().level).h == 1440);
	CHECK(run.upscaler.Ask(FullFrame(), {.chosen = true, .checked = true, .run = run.upscaler.Session().Now()}) == Adapters::Admission::Starts);
	CHECK(Soon([&] { return run.upscaler.Session().Running(); }) && run.upscaler.HoldsMiB() == 444);
	Control::Revert({.up = true, .rr = true, .upscaler = UpscalerKind::Game, .render = {Kind::Game, 0}}, menu.Sets());
	CHECK(run.choices.Now().upscaler == UpscalerKind::Game && run.choices.Now().level == Titles::kNoLevel);
	CHECK(Soon([&] { return !Upscale::IsUp(run.upscaler.Session().Now()); }));
}

// Another render size or another output while an upscaler of Kyty's runs: it stops, and starts again laid out for it. What is chosen already stops nothing.
PICTURE_TEST(RunSizesChangeInPlay) {
	using Kind    = RenderResolution::Kind;
	auto&      run     = NewRun(MappedTable(""), "PPSA26344");
	auto&      session = run.upscaler.Session();
	const Menu menu {.run = run, .caps = Caps(Control::Backend::Table, {2160, 1440, 1080}, {1440, 1080})};
	run.title.RunsCode(Run::Title::Code::Profiled);
	FakeBoard::g_server.there = true;
	run.frames.StartWorker();
	const auto starts = [&] {
		menu.MemoryIs(4000);
		CHECK(run.upscaler.Ask(FullFrame(), {.chosen = true, .checked = true, .run = session.Now()}) == Adapters::Admission::Starts);
		CHECK(Soon([&] { return session.Running(); }));
	};
	const auto lines = [&] { return static_cast<int>(Titles::LevelSize(run.choices.Now().level).h); };
	Control::Apply({.up = true, .rr = true, .upscaler = UpscalerKind::Fsr3, .render = {Kind::Fixed, 1440}}, menu.Sets());
	starts();
	CHECK(lines() == 1440);
	Control::Apply({.rr = true, .render = {Kind::Fixed, 1080}}, menu.Sets());
	CHECK(lines() == 1080 && Soon([&] { return session.Off(); }));
	starts();
	Control::Apply({.out = true, .output = 1440}, menu.Sets());
	CHECK(run.choices.Now().output_h == 1440 && lines() == 1080 && Soon([&] { return session.Off(); }));
	starts();
	CHECK(run.upscaler.Images().region[Adapters::kOutput].h == 1440);
	Control::Apply({.rr = true, .out = true, .render = {Kind::Fixed, 1080}, .output = 1440}, menu.Sets());
	CHECK(!Upscale::StopAhead(session.Now()) && session.Running());

	// A share of the mode's best size. While that is not known it is looked for, and all else stays; then it is a size like another.
	run.changes.SetRenderSize({Kind::Scale, 50}, true);
	CHECK(run.title.Table().Finding() && lines() == 1080 && session.Running());
	std::array<uint32_t, 32> sizes {};
	int32_t                  held = -1, entry = 0;
	uint32_t                 now[2] {3840, 2160};
	for (int i = 0; i < 50 && run.title.Table().Finding(); i++) {
		run.title.Table().Frame({.sizes = sizes.data(), .held = &held, .now = now, .entry = &entry}, run.choices.Now().level, Titles::kFullOutput, [&](const auto&) { return run.choices.Now().level; });
	}
	CHECK(run.title.Table().BestLevel() == 0);
	run.changes.SetRenderSize({Kind::Fixed, 1440}, true);
	CHECK(Soon([&] { return session.Off(); }));
	starts();
	run.changes.SetRenderSize({Kind::Scale, 50}, true); // (its mode may be another one by now: looked for at each choice. What is found: PictureGoldenTests, fsr3_scale_in_play)
	CHECK(run.title.Table().Finding() && lines() == 1440 && session.Running());
	Leaves(run);
	CHECK(Soon([&] { return session.Off(); })); // (while it runs its memory is watched: the next test counts who looks)
}

// The render sizes in the game's table of modes are written anew in play: the upscaler starts again for the one that is on. The game's own size is none of them, and
// neither is a size without a level: then it works in the TAA's place.
PICTURE_TEST(RunFollowsWhatIsWritten) {
	const Env env = {{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"}, {"KYTY_RENDER_PRESET_PATCH", ""},
	                 {"KYTY_UPSCALE_PRESET", ""}, {"KYTY_UPSCALER_RR_COMPOSITE", "1"}};
	const auto written = [](int first, int second) {
		g_mode_sizes = Run::Emulator::ModeSizes {.levels = {.first = first, .second = second}, .live = true};
	};
	written(15, -1);
	auto&      run     = NewRun(env, "PPSA01341");
	auto&      session = run.upscaler.Session();
	const auto level   = [&] { return run.choices.Now().level; };
	run.changes.FollowModeSizes(); // (nobody has asked for the sizes yet: the first look finds them)
	Proves(run);
	Starts(run);
	CHECK(Soon([&] { return session.Running(); }) && level() == 15 && run.choices.RowSizesUpscaler() && run.choices.UpscalesAtLastPass());
	run.changes.FollowModeSizes();
	CHECK(session.Running() && !Upscale::StopAhead(session.Now())); // (the same)
	written(20, -1);
	run.changes.FollowModeSizes();
	CHECK(level() == 20 && Soon([&] { return session.Off(); }));
	written(-1, -1);
	run.changes.FollowModeSizes();
	CHECK(level() == Titles::kNoLevel && run.choices.Now().preset == Preset::Dynamic && !run.choices.UpscalesAtLastPass());
	written(15, 10);
	run.changes.FollowModeSizes();
	CHECK(level() == 15 && run.choices.UpscalesAtLastPass() && !run.choices.FollowWritten(15) && !run.choices.FollowWritten(20));
	CHECK(run.choices.FollowWritten(10) && level() == 10 && !run.choices.FollowWritten(10));

	// A frame of one mode comes while sizes are written: whichever is first, the level in use is the one that is followed from.
	for (int i = 0; i < 2000; i++) {
		written(i % 2 != 0 ? 15 : 20, 10);
		std::thread frame([&] { (void)run.choices.FollowWritten(10); });
		run.changes.FollowModeSizes();
		frame.join();
		CHECK(level() == run.title.Written().Now());
	}
	g_mode_sizes.emplace();
	Leaves(run);
	CHECK(Soon([&] { return session.Off(); }));
}

// The player picks another upscaler while one runs, and there is no room for it: it is chosen and waits, without a dialog. The former one has gone for it; it would fit,
// and is not started again, unless he goes back to it. Once there is room the one he has picked starts by itself.
PICTURE_TEST(RunPickedWithoutRoomWaits) {
	Helper     helper;
	auto&      run     = NewRun({{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"}, {"KYTY_RENDER_PRESET_PATCH", ""},
	                             {"KYTY_HLX_SOCKET", helper.path}}, "PPSA01341");
	auto&      session = run.upscaler.Session();
	const Menu menu {.run = run, .caps = Caps(Control::Backend::None, {})};
	const auto asks    = [&] { return run.upscaler.Ask(TaaFrame(), {.chosen = true, .checked = true, .run = session.Now()}); };
	const auto row     = [] {
		for (const auto& f: Control::RunningFallbacks().All()) {
			if (f.row == "upscaler") return f;
		}
		return Control::Fallback {};
	};
	const Control::ImageSettings dlss {.upscaler = UpscalerKind::HlxDlss};
	Proves(run);
	run.choices.OutputIs(TaaFrame().n.output); // (what a frame of the TAA says; to 1440 lines FSR 3.1 takes 334, DLSS 545)
	for (const bool back: {true, false}) {
		Starts(run);
		CHECK(Soon([&] { return session.Running(); }));
		menu.MemoryIs(500);
		CHECK(menu.Says(dlss) == std::vector<std::string>({"memory_waits:+45", "memory_instead:upscaler=fsr3"}));
		run.changes.Apply({.upscaler = UpscalerKind::HlxDlss});
		CHECK(!run.changes.Refused() && run.choices.Now().upscaler == UpscalerKind::HlxDlss);
		CHECK(Soon([&] { return session.Off(); }));
		MemoryIs({.available = 500 + Memory::kKeepMiB}); // (what the former one had is back)
		const int started = FakeBoard::g_server.started;
		CHECK(asks() == Adapters::Admission::Starts && Soon([&] { return session.Now().phase == Upscale::Phase::Waiting; }));
		CHECK(RowOfUpscaler(run) == "Game's own: " + kWaits && row().asked == Control::UpscalerName(UpscalerKind::HlxDlss) && !Control::FallbackLasting(row()));
		CHECK(Soon([&] { return menu.Says(dlss) == std::vector<std::string> {"memory_waits:+45"}; }));
		for (int i = 0; i < 20; i++) {
			CHECK(asks() != Adapters::Admission::Starts);
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		CHECK(FakeBoard::g_server.started == started && run.choices.Now().upscaler == UpscalerKind::HlxDlss);
		if (!back) break;
		Starts(run);
		CHECK(Soon([&] { return session.Running(); }) && session.Now().kind == UpscalerKind::Fsr3 && RowOfUpscaler(run).empty()); // (at once: it fits)
		run.upscaler.AskStop();
		CHECK(Soon([&] { return session.Off(); }));
	}
	MemoryIs(kPlenty);
	CHECK(Soon([&] { return session.Off(); }, 14000));
	helper.Serves();
	CHECK(asks() == Adapters::Admission::Starts && Soon([&] { return session.Running(); }) && session.Now().kind == UpscalerKind::HlxDlss && RowOfUpscaler(run).empty());
	run.changes.Apply({.upscaler = UpscalerKind::Game});
	CHECK(Soon([&] { return session.Off(); }));
}

// A larger size that is stepped to while an upscaler runs, for which there is no room: it can be chosen, the row says before that the upscaler will wait, and so it does.
PICTURE_TEST(RunMenuOfALargerSize) {
	// A render size that the upscaler follows.
	auto&      run = NewRun({{"KYTY_UPSCALE_PRESET", "performance"}, {"KYTY_RENDER_PRESET_PATCH", std::string(KYTY_TITLE_PROFILES) + "/PPSA38500-01.002.001-render-performance.json"}});
	const Menu menu {.run = run, .caps = Caps(Control::Backend::Live, {2160, 1440, 1080})};
	CHECK(run.title.FollowsSize() && menu.room.Now().now.render_h == 1080);
	auto& session = run.upscaler.Session();
	Starts(run);
	CHECK(Soon([&] { return session.Running(); }) && run.upscaler.HoldsMiB() == 350);
	menu.MemoryIs(400);
	const Control::ImageSettings larger {.render = {RenderResolution::Kind::Fixed, 1440}, .render_h = 1440, .upscaler = UpscalerKind::Fsr3};
	CHECK(menu.Says(larger).empty() && menu.Says(larger, true) == std::vector<std::string>({"memory_waits:+44", "memory_fits:render=1080"}));
	MemoryIs({.available = 400 + Memory::kKeepMiB});
	run.choices.RenderAt(Titles::LevelOfSize({2560, 1440})); // (the game goes there: Frames::FollowRenderSize)
	run.upscaler.AskStop();
	CHECK(Soon([&] { return session.Off(); }));
	CHECK(run.upscaler.Ask(TaaFrame(), {.chosen = true, .checked = true, .run = session.Now()}) == Adapters::Admission::Starts);
	CHECK(Soon([&] { return session.Now().phase == Upscale::Phase::Waiting; }) && run.choices.Now().upscaler == UpscalerKind::Fsr3);
	Leaves(run);

	// An output that the engine takes: 334 at 1440 lines, 444 at 4K.
	auto&      engine = NewRun({{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA01341-01.007.000-d499226cdc4b.json"},
	                            {"KYTY_RENDER_PRESET_PATCH", ""}, {"KYTY_UPSCALE_PRESET", ""}}, "PPSA01341");
	Menu       live {.run = engine, .caps = Caps(Control::Backend::Bounds, {}, {1440})};
	live.caps.output_live = live.caps.output_caps_render = true;
	auto&      its = engine.upscaler.Session();
	engine.choices.OutputIs({2560, 1440});
	Proves(engine);
	Starts(engine);
	CHECK(Soon([&] { return its.Running(); }) && engine.upscaler.HoldsMiB() == 334);
	live.MemoryIs(400);
	const auto at = [&](int output) {
		const auto p = live.Rows({.render_h = 2160, .upscaler = UpscalerKind::Fsr3, .output = output});
		return p.Row(Control::RowKey::Output).options[static_cast<size_t>(Control::OptionIndex(Control::RowKey::Output, ""))];
	};
	CHECK(at(1440).ok && at(1440).memory == std::vector<std::string>({"memory_size:+306", "memory_fits:output=1440"}) && at(0).memory == at(1440).memory);
	MemoryIs({.available = 400 + Memory::kKeepMiB});
	auto frame = TaaFrame(); // the engine writes at 4K now, larger than the images
	frame.res[Adapters::kOutput].t = Gpu::LinearTexture(0x5000000000ull, 3840, 2160, Gpu::kRgba16f);
	frame.n.output                 = {3840, 2160};
	for (int i = 0; i < 100 && its.Running(); i++) engine.upscaler.TooSmallFor({.output = true, .need = {3840, 2160}, .have = {2560, 1440}});
	CHECK(Soon([&] { return its.Off(); }));
	CHECK(engine.upscaler.Ask(frame, {.chosen = true, .checked = true, .run = its.Now()}) == Adapters::Admission::Starts);
	CHECK(Soon([&] { return its.Now().phase == Upscale::Phase::Waiting; }) && RowOfUpscaler(engine) == "Game's own: " + kWaits);
	Leaves(engine);
}

// The size that a text names makes room: the next start with it runs in the memory that there was, and without it waits.
PICTURE_TEST(RunMenuNamesASizeThatFits) {
	const long enough = 334 + 50; // FSR 3.1 from 1440 lines asks for 444 to 4K, for 334 to 1440
	Menu       menu {.run = NewRun({}), .caps = Caps(Control::Backend::None, {1440}, {1800, 1440})};
	menu.caps.preset_rows = true;
	menu.MemoryIs(enough);
	const Control::ImageSettings want {.render = {RenderResolution::Kind::Fixed, 1440}, .render_h = 1440, .upscaler = UpscalerKind::Fsr3};
	CHECK(menu.Says(want) == std::vector<std::string>({"memory_waits:+60", "memory_fits:output=1440"}));
	for (const char* output: {"1440", "2160"}) {
		auto& then = NewRun({{"KYTY_UPSCALER", "fsr3"}, {"KYTY_UPSCALE_OUTPUT", output}});
		MemoryIs({.available = enough + Memory::kKeepMiB});
		Starts(then);
		CHECK(Soon([&] { return then.upscaler.Session().Running() || then.upscaler.Session().Now().no_room; }));
		CHECK(then.upscaler.Session().Running() == (std::string(output) == "1440"));
		then.upscaler.AskStop();
		CHECK(Soon([&] { return !Upscale::IsUp(then.upscaler.Session().Now()); }));
		Leaves(then);
	}
}

// Whether the TAA is still being measured is a question that makes nothing: before the calibrator is there the answer is yes.
PICTURE_TEST(RunAsksWhetherItIsMeasured) {
	static Run::Late<int> late; // (it is never freed)
	CHECK(late.There() == nullptr && late.Get([] { return 3; }) == 3 && late.There() != nullptr && *late.There() == 3);

	const std::string profile = std::string(KYTY_TITLE_PROFILES) + "/PPSA03671-01.001.005-3f15c99ec93a";
	auto&             run     = NewRun({{"KYTY_UPSCALER_PROFILE", profile + ".json"}}, "PPSA03671");
	CHECK(run.title.Calibrating());
	run.title.ReadCalibration(); // (the shipped one, beside the profile)
	CHECK(!run.title.Calibrating());
	auto& none = NewRun({{"KYTY_UPSCALER_PROFILE", std::string(KYTY_TITLE_PROFILES) + "/PPSA26344-02.002.000-0c5377bb5fa7.json"}}, "PPSA26344"); // its FSR 3 says all
	CHECK(!none.title.Calibrating());
}

// Everybody at once, for the thread checker: the menu, its tick on two threads, the translator, the end marks.
PICTURE_TEST(RunAllThreads) {
	auto&                    run  = NewRun({});
	const auto               ends = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
	std::vector<std::thread> threads;
	const uint32_t           out_of_nowhere[16] {}; // (user data)
	const auto               often = [&](const std::function<void(unsigned)>& f) {
        threads.emplace_back([&, f] {
            for (unsigned n = 1; std::chrono::steady_clock::now() < ends; n++) f(n);
        });
	};
	often([&](unsigned n) { run.changes.Apply({.upscaler = n % 3 == 0 ? UpscalerKind::Fsr3 : n % 3 == 1 ? UpscalerKind::Game : UpscalerKind::Hlx}); });
	often([&](unsigned n) {
		run.changes.SetFrameGen(n % 2 == 0 ? FrameGenMode::Fsr3 : FrameGenMode::Off);
		run.changes.SetSharpen(static_cast<int>(n % 11));
		run.changes.SetDespeckle(static_cast<int>(n % 3));
	});
	for (int i = 0; i < 2; i++) {
		often([&](unsigned) {
			run.notices.Tick();
			(void)run.notices.Line();
			(void)run.menu_room.Now();
		});
	}
	often([&](unsigned n) { // RECORD
		run.choices.RenderAt(static_cast<int>(10 + n % 3));
		Run::Boundary                 out;
		std::shared_ptr<Run::Written> written; // one translation, which is thrown away every other time
		(void)run.frames.TakeBoundary(n, 0x1000, n % 2 == 0, &out, Run::WrittenNow(&written));
		run.frames.TaaDispatch({.packet = n, .shader = 0x1000, .ud = out_of_nowhere, .have = 0xffff, .compute_ring = false}, Run::WrittenNow(&written));
		if (written && n % 2 == 0) run.frames.TakeBack(*written);
		run.frames.BufferEnds();
		(void)run.frames.SkipDispatch(n, Run::WrittenNow(&written));
		(void)run.frames.Hooks();
		(void)run.frames.StageFacts();
	});
	often([&](unsigned n) { // MARK
		run.frames.InputsPassed(n, true);
		run.frames.OutputPassed(n, n % 2 == 0);
		run.flips.FramePassed(n);
		run.flips.FlipPassed(static_cast<int>(n % 3));
	});
	for (auto& t: threads) t.join();
	CHECK(run.choices.Now().despeckle >= 0);
}

// Native inline QSSR on the PSSR route: zero scratch textures on GTA VI's 4K R11G11B10F target, zero CPU-GPU gate, unswapped near/far,
// raw exposure forwarded, and GPU-proven deferred release via SharedImages::TrackInline.
PICTURE_TEST(RunQssrInlinePssrLifecycle) {
	g_pssr = true;
	auto& no_prx = NewRun({{"KYTY_NATIVE_PSSR", "hlx-hdr"}, {"KYTY_UPSCALER", "game"}});
	CHECK(!no_prx.changes.Available(UpscalerKind::Qssr));
	no_prx.changes.Apply({.upscaler = UpscalerKind::Qssr});
	CHECK(no_prx.changes.Refused() && no_prx.changes.Refused()->why == Control::kNotInTheFiles);

	auto& run = NewRun({{"KYTY_NATIVE_PSSR", "hlx-hdr"}, {"KYTY_UPSCALER", "qssr"}}, "PPSA38500", false);
	g_qssr.available = true;
	run.choices.Load();
	run.frames.Prepare();
	run.frames.StartWorker();
	CHECK(run.changes.Available(UpscalerKind::Qssr) && run.choices.Now().upscaler == UpscalerKind::Qssr);
	auto& session = run.upscaler.Session();

	namespace P = Libs::Graphics::Pssr;
	auto send_packet = [&](uint64_t seq, bool mark_gpu_done, Run::Boundary* out_b) {
		P::Request   r {};
		P::Extension e {};
		const auto   image = [](uint32_t (&to)[8], uint64_t at, uint32_t w, uint32_t h, uint32_t format) {
			const auto t = Gpu::LinearTexture(at, w, h, format);
			std::memcpy(to, t.fields, sizeof(to));
		};
		image(r.output, 0x5000000000ull, 3840, 2160, 36 /* R11G11B10F */);
		image(r.input, 0x4000000000ull, 2560, 1440, Gpu::kRgba16f);
		image(r.depth, 0x4100000000ull, 2560, 1440, Gpu::kR32f);
		image(r.motion, 0x4200000000ull, 2560, 1440, Gpu::kRg16f);
		image(r.exposure, 0x4300000000ull, 1, 1, Gpu::kR32f);
		r.width           = 1920;
		r.height          = 1080;
		r.context         = 42;
		r.motion_scale[0] = r.motion_scale[1] = r.pre_exposure = 1.0f;
		r.flags = e.title_flags = P::kReverseDepth;
		e.magic              = P::ExtensionMagic;
		e.dwords             = P::ExtensionDwords;
		e.source             = static_cast<uint32_t>(P::Source::Mfsr2);
		e.present            = P::kHasColorSpace | P::kHasDepthRange;
		e.depth_range[0]     = 0.125f;
		e.depth_range[1]     = 1024.0f;
		e.context_width      = 3840;
		e.context_height     = 2160;
		e.context_generation = 1;
		e.dispatch_id        = static_cast<uint32_t>(200 + seq);
		uint32_t body[P::PacketBodyV2];
		std::memcpy(body, &r, sizeof(r));
		std::memcpy(body + P::RequestDwords, &e, sizeof(e));
		Run::Boundary                 local {};
		Run::Boundary&                out = out_b ? *out_b : local;
		std::shared_ptr<Run::Written> written;
		CHECK(run.frames.TakePacket(0xa000 + seq, body, static_cast<uint32_t>(std::size(body)), {}, &out, Run::WrittenNow(&written)));
		if (mark_gpu_done) {
			if (out.id != 0) run.frames.InputsPassed(out.id, true);
			PassesTheImages(run, out);
			if (out.retire_id != 0) run.frames.OutputPassed(out.retire_id, true);
		}
		run.guides.Stage().FlipPassed();
	};

	uint64_t seq = 0;
	CHECK(Soon([&] {
		send_packet(++seq, true, nullptr);
		return session.Running();
	}));
	CHECK(session.Now().kind == UpscalerKind::Qssr && run.upscaler.IsInline() && g_qssr.starts.load() == 1);
	{
		std::lock_guard lock(g_qssr.mu);
		CHECK(g_qssr.last_start.output_w == 3840 && g_qssr.last_start.output_h == 2160 && g_qssr.last_start.output_format == 36);
		CHECK(!g_qssr.last_start.scratch_color && !g_qssr.last_start.scratch_depth && !g_qssr.last_start.scratch_motion && !g_qssr.last_start.scratch_output);
	}

	// Send one inline QSSR frame WITHOUT marking GPU EOP done yet, to verify GPU-proven deferred release.
	Run::Boundary in_flight {};
	send_packet(++seq, false, &in_flight);
	CHECK(in_flight.upscaled && in_flight.gate == 0 && in_flight.reads_images && !in_flight.before.empty() && g_qssr.emits.load() >= 1);
	{
		std::lock_guard lock(g_qssr.mu);
		CHECK(g_qssr.last_frame.render_w == 1920 && g_qssr.last_frame.render_h == 1080);
		CHECK(g_qssr.last_frame.near_z == 0.125f && g_qssr.last_frame.far_z == 1024.0f && g_qssr.last_frame.reverse_depth);
		CHECK(g_qssr.last_frame.has_exposure);
	}

	// AskStop must NOT invoke release() while in_flight is still owed / GPU hasn't marked Frame work done!
	run.upscaler.AskStop();
	std::this_thread::sleep_for(std::chrono::milliseconds(200));
	CHECK(g_qssr.released.load() == 0);

	// Complete the owed frame's OutputPassed (still holding back GPU Frame EOP mark -> SharedImages holds release).
	if (in_flight.retire_id != 0) run.frames.OutputPassed(in_flight.retire_id, true);
	CHECK(Soon([&] { return session.Off(); }));
	CHECK(g_qssr.released.load() == 0);

	// Now GPU EOP finishes the in-flight frame -> FrameWorker's Reap() frees the QSSR session safely!
	GpuMarks(run, Upscale::ImageWork::Frame, in_flight.id);
	CHECK(Soon([&] { return g_qssr.released.load() == 1; }));

	g_pssr           = false;
	g_qssr.available = false;
}

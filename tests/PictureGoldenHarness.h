#pragma once
// What tests/PictureGoldenTests.cpp runs the upscaler (picture/run/) in: a machine without a GPU, a game or a helper
// program, in which the same frame always gives the same words.
//   - all of graphics/picture is linked as it is, but for what needs Vulkan or FidelityFX, with native_gpu/nativeUpscaler.cpp; the test reaches
//     into the run through what is under "Inside the upscaler" below;
//   - time stands still until a case moves it (Advance), no thread runs (a case runs what it needs of the ones that were started:
//     HelperStarts), and the helper program is an answer to the layout message. The C library's functions for these are replaced for
//     the whole program, so that holds for every module and for the C++ library, wherever the code moves;
//   - memory, title and mode are what the case says;
//   - guest memory, the control page and every GPU address are at fixed addresses. The only host addresses the upscaler gives
//     out are those of its gate words: they are written as gates+<offset>.

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include "common/childLauncher.h"
#include "graphics/native_gpu/gemBacking.h"
#include "graphics/native_gpu/nativeShaderPatches.h"
#include "graphics/native_gpu/nativeShadow.h"
#include "graphics/native_gpu/nativeUpscaler.h"
#include "graphics/picture/adapters/capturedFrame.h"
#include "graphics/picture/adapters/hud/hdrHud.h"
#include "graphics/picture/adapters/pssr/packetCheck.h"
#include "graphics/picture/base/base.h"
#include "graphics/picture/base/ownedFd.h"
#include "graphics/picture/facts/titleProfile.h"
#include "graphics/picture/framegen/generatorChoice.h"
#include "graphics/picture/framegen/roleImages.h"
#include "graphics/picture/framegen/stage.h"
#include "graphics/picture/gpu/controlLayout.h"
#include "graphics/picture/gpu/guestRead.h"
#include "graphics/picture/gpu/kfd.h"
#include "graphics/picture/gpu/lateBuffer.h"
#include "graphics/picture/memory/lentMemory.h"
#include "graphics/picture/memory/systemMemory.h"
#include "graphics/picture/run/gameRun.h"
#include "graphics/picture/upscale/frameWorker.h"
#include "graphics/picture/upscale/fsr31/host.h"
#include "graphics/picture/upscale/fsr31/server.h"
#include "graphics/picture/upscale/fsr31/settings.h"
#include "graphics/picture/upscale/helperLink.h"
#include "graphics/picture/upscale/imageLayout.h"
#include "graphics/picture/upscale/session.h"
#include "graphics/picture/upscale/sessionState.h"
#include "graphics/picture/upscale/sharedImages.h"
#include "graphics/picture/upscale/wire.h"
#include "graphics/presentation/postFx.h"
#include "graphics/shader/shaderBindings.h"
#include "kernel/memory.h"
#include "loader/renderDrsBounds.h"
#include "loader/renderModeTable.h"
#include "loader/systemContent.h"

namespace Picture::Run {
extern GameRun& g_run; // (nativeUpscaler.cpp)
} // namespace Picture::Run
namespace NU = NativeUpscaler;

#include "graphics/native_gpu/nativeQssr.h"

namespace Golden {

[[noreturn]] inline void Die(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
inline void Die(const char* fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	std::vfprintf(stderr, fmt, ap);
	va_end(ap);
	std::fputc('\n', stderr);
	std::fflush(stderr);
	std::_Exit(3);
}

// ---- Time, threads and the helper program, as a case sees them ----
inline bool    g_made_up = false; // the replaced functions are in force (not in the process that starts the cases)
inline int64_t g_now_ns  = 1000ll * 1000000000ll;
inline void    Advance(double ms) { g_now_ns += static_cast<int64_t>(ms * 1e6); }

// Threads are counted, not run. The upscaler marks "starting" just before it starts the thread that does the work: that thread
// is kept.
bool                         HelperIsStarting(); // (the upscaler's marks: "Inside the upscaler" below)
inline unsigned              g_threads = 0;
// What another thread does while a call is under way: once, as that asks for the time and has the frames' lock.
inline std::function<void()> g_meanwhile;
bool                         FramesAreLocked(); // ("Inside the upscaler" below)
// What waits, reads or writes a file, or changes something elsewhere has no place under that lock (run/frames.h): `what` is about to.
void                         NotUnderTheLock(const char* what);
inline std::function<void()> g_helper_start;
inline bool                  g_in_the_start = false; // it runs: the threads that it makes are none of the kind
// A thread that sleeps goes on at once, and no time passes. What the others do meanwhile, at every sleep:
inline std::function<void()> g_while_asleep;
// The helper takes the connection and the layout, then refuses: handing images over needs a GPU. The layout is kept.
inline std::vector<uint8_t> g_sent;

template <class F>
F* TheRealOne(const char* name, F*) {
	return reinterpret_cast<F*>(::dlsym(RTLD_NEXT, name));
}
} // namespace Golden

// ---- The C library's functions a module can reach the machine with ----
// Defined here they are the ones the whole program calls, libstdc++'s std::thread and clocks included.
extern "C" {
int clock_gettime(clockid_t id, timespec* ts) noexcept {
	static const auto real = Golden::TheRealOne("clock_gettime", &clock_gettime);
	if (!Golden::g_made_up) return real(id, ts);
	if (Golden::g_meanwhile && Golden::FramesAreLocked()) std::exchange(Golden::g_meanwhile, nullptr)();
	ts->tv_sec  = static_cast<time_t>(Golden::g_now_ns / 1000000000ll);
	ts->tv_nsec = static_cast<long>(Golden::g_now_ns % 1000000000ll);
	return 0;
}
int nanosleep(const timespec* time, timespec* left) {
	static const auto real = Golden::TheRealOne("nanosleep", &nanosleep);
	if (!Golden::g_made_up) return real(time, left);
	if (Golden::g_while_asleep) Golden::g_while_asleep();
	return 0;
}
int pthread_create(pthread_t* id, const pthread_attr_t* attributes, void* (*run)(void*), void* argument) noexcept {
	static const auto real = Golden::TheRealOne("pthread_create", &pthread_create);
	if (!Golden::g_made_up) return real(id, attributes, run, argument);
	*id = ++Golden::g_threads; // (not 0: that is a std::thread without a thread)
	if (Golden::HelperIsStarting() && !Golden::g_helper_start && !Golden::g_in_the_start) {
		Golden::g_helper_start = [=] { run(argument); };
	}
	return 0;
}
int pthread_detach(pthread_t id) noexcept {
	static const auto real = Golden::TheRealOne("pthread_detach", &pthread_detach);
	return Golden::g_made_up ? 0 : real(id);
}
int pthread_join(pthread_t id, void** result) {
	static const auto real = Golden::TheRealOne("pthread_join", &pthread_join);
	return Golden::g_made_up ? 0 : real(id, result);
}
int connect(int s, const sockaddr* address, socklen_t size) {
	static const auto real = Golden::TheRealOne("connect", &connect);
	return Golden::g_made_up ? 0 : real(s, address, size);
}
ssize_t send(int s, const void* data, size_t bytes, int flags) {
	static const auto real = Golden::TheRealOne("send", &send);
	if (!Golden::g_made_up) return real(s, data, bytes, flags);
	const auto* p = static_cast<const uint8_t*>(data);
	Golden::g_sent.assign(p, p + bytes);
	return static_cast<ssize_t>(bytes);
}
ssize_t recvmsg(int s, msghdr* m, int flags) {
	static const auto real = Golden::TheRealOne("recvmsg", &recvmsg);
	if (!Golden::g_made_up) return real(s, m, flags);
	const uint32_t refused[2] = {Picture::Upscale::Wire::kLayoutMagic, 1}; // {magic, status}
	std::memset(m->msg_iov[0].iov_base, 0, m->msg_iov[0].iov_len);
	std::memcpy(m->msg_iov[0].iov_base, refused, sizeof(refused));
	m->msg_controllen = 0;
	return static_cast<ssize_t>(m->msg_iov[0].iov_len);
}
DIR* opendir(const char* path) { // (the profile store and /proc are this machine's)
	static const auto real = Golden::TheRealOne("opendir", &opendir);
	if (!Golden::g_made_up) return real(path);
	errno = ENOENT;
	return nullptr;
}
}

namespace Golden {

using Texture = Libs::Graphics::ShaderTextureResource;
using Path    = Picture::Gpu::Path;

constexpr uint64_t kControlVa = 0x600000000000ull; // the upscaler's own GPU memory: none of it exists but the control page
constexpr uint64_t kStagingVa = 0x610000000000ull;
constexpr uint64_t kGuidesVa  = 0x620000000000ull;
constexpr uint64_t kUiCopyVa  = 0x630000000000ull;
constexpr uint64_t kHelperVa  = Picture::Upscale::SharedImages::kBase;
constexpr uint32_t kUntouched = 0xc5c5c5c5u;         // what the control page holds before each step

// ---- What a case sets of the machine ----
inline std::string                  g_title_id, g_app_ver;
inline bool                         g_pro_mode = false;
inline bool                         g_calibration_later = false; // the case has the calibration's file read itself
inline Picture::Memory::SystemMemory g_memory {6000, 500, 0.0, 5000, 14000};
inline Loader::RenderModeTable::Info g_mode_table {.decided = true};
inline Loader::RenderDrsBounds::Info g_drs_bounds;
inline std::map<uint64_t, uint64_t> g_shader_hash; // shader address -> code hash

} // namespace Golden

// ---- Link stubs: what the upscaler and its modules call outside themselves, the ledger's hooks and liveFlags.cpp apart ----
namespace Libs::LibKernel::Memory {
Libs::Graphics::NativeGpu::GemBacking* GetGemBacking() { return nullptr; } // (guest reads: process_vm_readv on this process)
} // namespace Libs::LibKernel::Memory
namespace Libs::Graphics::NativeGpu {
void ShadowWakeHeld() { Golden::NotUnderTheLock("waking the held packets"); }
bool ShadowSetGfxInFence(int) {
	Golden::NotUnderTheLock("a fence for the graphics ring");
	return false;
}
bool NativePatchedShaderHash(uint64_t address, uint64_t* hash) { // every shader of a case is one whose hash is known
	const auto it = Golden::g_shader_hash.find(address);
	if (it == Golden::g_shader_hash.end()) return false;
	*hash = it->second;
	return true;
}
namespace NativeQssr {
std::string PrxPath() { return {}; }
bool        Available() { return false; }
bool        OutputFormatSupported(uint32_t fmt) {
	return fmt == 30u || fmt == 36u || fmt == 50u || fmt == 56u || fmt == 65u || fmt == 71u;
}
QssrStarted Start(const QssrStartConfig&) { return {}; }
bool        Emit(const QssrDispatchInput&, std::vector<uint32_t>&) { return false; }
} // namespace NativeQssr
} // namespace Libs::Graphics::NativeGpu
namespace Libs::Graphics::PostFx {
int SharpenStep() {
	Golden::NotUnderTheLock("the Sharpening row");
	return -1;
}
void SetSharpenStep(int, bool) { Golden::NotUnderTheLock("the Sharpening row"); }
} // namespace Libs::Graphics::PostFx
namespace Picture::Upscale::Fsr31 {
int  Host::Start() { return ::open("/dev/null", O_RDWR | O_CLOEXEC); } // (its end of the socket: send and recvmsg answer)
bool Host::Join(double) { return true; }
void Serve(OwnedFd, const Settings&) {}
} // namespace Picture::Upscale::Fsr31
namespace Common::ChildLauncher {
std::vector<std::string> Environment() { return {}; }

int  Spawn(const Request&, Child*) { return ENOSYS; }
bool Exited(Child&, int, int* wait_status) {
	if (wait_status != nullptr) *wait_status = 0;
	return true;
}
bool Kill(Child&, int) { return true; }
} // namespace Common::ChildLauncher
namespace Loader {
bool SystemContentIsTrinityMode() { return Golden::g_pro_mode; }
bool SystemContentParamSfoGetString(const char* name, std::string* value) {
	Golden::NotUnderTheLock("the title's description");
	*value = std::strcmp(name, "TITLE_ID") == 0 ? Golden::g_title_id : std::strcmp(name, "APP_VER") == 0 ? Golden::g_app_ver : std::string();
	return !value->empty();
}
namespace RenderDrsBounds {
void WantUpsampling(bool) { Golden::NotUnderTheLock("the engine's upsampling"); }
Info State() { return Golden::g_drs_bounds; }
} // namespace RenderDrsBounds
namespace RenderModeTable {
Info State() {
	Golden::NotUnderTheLock("the table of modes");
	return Golden::g_mode_table;
}
} // namespace RenderModeTable
} // namespace Loader
namespace Picture::Memory {
SystemMemory ReadSystemMemory(bool) {
	Golden::NotUnderTheLock("reading what memory there is");
	return Golden::g_memory;
}
long AvailableMiB() { return ReadSystemMemory(false).available; }
} // namespace Picture::Memory

namespace Golden {

// ---- The text of a case ----
inline std::string g_text;
inline void        Line(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
inline void        Line(const char* fmt, ...) {
	char    b[4096];
	va_list ap;
	va_start(ap, fmt);
	std::vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	g_text += b;
	g_text += '\n';
}
inline const char* YesNo(bool v) { return v ? "yes" : "no"; }

// ---- Inside the upscaler ----
// Everything this test reads or sets of the upscaler that is not in nativeUpscaler.h. When its state moves or is renamed, this
// is the place that follows; the golden files do not change.
namespace Inside {

using Picture::Adapters::Hud::HdrHud;
using Picture::FrameGen::GuideSets;
using Picture::FrameGen::RoleImages;
using Picture::FrameGen::Stage;
using Picture::Gpu::LateBuffer;
using Picture::Gpu::OwnedBuffer;
using Picture::Gpu::ProgramId;
using Picture::Memory::LentMemory;
using Picture::Run::InFlight;
using Picture::Upscale::FitPolicy;
namespace Upscale = Picture::Upscale;

// Private members: two counters that the golden files show, the buffers a case gives, and what this test does in the place of the session's
// threads. An explicit instantiation may name them.
int         GameMemoryState(const LentMemory&);
void        BringBack(LentMemory&);
int         Misfits(const FitPolicy&);
LateBuffer& BufferOf(RoleImages&);
LateBuffer& BufferOf(HdrHud&);
void        MakeReady(LateBuffer&, uint64_t bytes);
void        MakeFailed(LateBuffer&);
void        MakeRunning(Upscale::Session&);
Picture::Size OutputOf(const Stage&);
void        MakeRunning(Stage&, bool framegen);
HdrHud&     HdrOf(Picture::Run::HudPicture&);
InFlight&             FlightOf(Picture::Run::Frames&);
inline Upscale::FrameWorker& WorkerOf(Picture::Run::Frames& f) { return FlightOf(f).Worker(); }
std::mutex&           MutexOf(Picture::Run::Frames&);
std::deque<std::shared_ptr<Picture::Adapters::CapturedFrame>>& PendingOf(Picture::Run::Frames&);
Picture::Adapters::Pssr::OutputSlots&    OutputsOf(Picture::Run::Frames&);
Picture::Adapters::Composite::Handover& HandoverOf(Picture::Run::Frames&);
void                  LooksAtStop(InFlight&);
Upscale::Way          Way(const InFlight&);
Picture::Run::Upscaler::Layout& LayoutOf(Picture::Run::Upscaler&);
OwnedBuffer&     StagingOf(Picture::Run::Upscaler&);
Upscale::SharedImages& SharedOf(Picture::Run::Upscaler&);
void                   WantMarks(Upscale::SharedImages&);
bool                   Noted(const Upscale::SharedImages&, Upscale::ImageWork work, uint64_t id);
template <auto Marks, auto Frames>
struct OpenSharedImages {
	friend void WantMarks(Upscale::SharedImages& s) { (s.*Marks).store(true); }
	friend bool Noted(const Upscale::SharedImages& s, Upscale::ImageWork work, uint64_t id) {
		return id != 0 && std::any_of((s.*Frames).begin(), (s.*Frames).end(), [&](const auto& set) {
			return set.noted[static_cast<size_t>(work)][id % Picture::Gpu::kSlots].load() == id;
		});
	}
};
template struct OpenSharedImages<&Upscale::SharedImages::marks_, &Upscale::SharedImages::frames_>;
const FitPolicy& FitOf(const Picture::Run::Upscaler&);
bool             HistoryBegins(const Picture::Run::Upscaler&);
Picture::Adapters::Composite::LastPass SeenLastPass(const Picture::Run::Title&);
bool        TakeAndOpen(Upscale::FrameWorker&, uint64_t id, bool picture, void (*taken)(const Upscale::OwedFrame&));
template <auto State>
struct OpenLentMemory {
	friend int  GameMemoryState(const LentMemory& m) { return static_cast<int>((m.*State).load()); }
	friend void BringBack(LentMemory& m) { (m.*State).store({}); }
};
template <auto Misses>
struct OpenFitPolicy {
	friend int Misfits(const FitPolicy& f) { return (f.*Misses).load(); }
};
template <auto Buffer>
struct OpenRoleImages {
	friend LateBuffer& BufferOf(RoleImages& images) { return images.*Buffer; }
};
template <auto Buffer>
struct OpenHdrHud {
	friend LateBuffer& BufferOf(HdrHud& hud) { return hud.*Buffer; }
};
template <auto Buffer, auto Phase>
struct OpenLateBuffer {
	friend void MakeReady(LateBuffer& late, uint64_t bytes) {
		if (!(late.*Buffer).Create(bytes, false)) Die("no address space");
		(late.*Phase).store(LateBuffer::Phase::Ready);
	}
	friend void MakeFailed(LateBuffer& late) { (late.*Phase).store(LateBuffer::Phase::Failed); }
};
template struct OpenRoleImages<&RoleImages::buffer_>;
template struct OpenHdrHud<&HdrHud::buffer_>;
template struct OpenLateBuffer<&LateBuffer::buffer_, &LateBuffer::phase_>;
template <auto Output>
struct OpenStageOutput {
	friend Picture::Size OutputOf(const Stage& s) {
		const uint64_t v = (s.*Output).load();
		return {static_cast<uint32_t>(v >> 32u), static_cast<uint32_t>(v)};
	}
};
template <auto Grant, auto Wanted>
struct OpenStage { // (as Stage::Start leaves it)
	friend void MakeRunning(Stage& s, bool framegen) {
		(s.*Wanted).store(true);
		if (framegen) (s.*Grant).store(1ull << 32u | 1u);
	}
};
template struct OpenStageOutput<&Stage::output_>;
template struct OpenStage<&Stage::grant_, &Stage::guides_wanted_>;
void NetworkOf(Upscale::Session&, Upscale::NetworkSize size);
template <auto Of, auto Phase, auto BuiltFor>
struct OpenSession {
	friend void NetworkOf(Upscale::Session& s, Upscale::NetworkSize size) { (s.*BuiltFor).store(size.Packed()); }
	friend void MakeRunning(Upscale::Session& s) {
		(s.*Of).phase  = Upscale::Phase::Running;
		(s.*Of).failed = Upscale::FailedAt::None;
		(s.*Phase).store(Upscale::Phase::Running);
	}
};
template <auto Take, auto Open>
struct OpenFrameWorker {
	friend bool TakeAndOpen(Upscale::FrameWorker& w, uint64_t id, bool picture, void (*taken)(const Upscale::OwedFrame&)) {
		auto owed = (w.*Take)(id);
		if (owed.frame == nullptr) return false;
		taken(*owed.frame);
		if (owed.frame->gated) (w.*Open)(owed, picture);
		return true;
	}
};
template <auto Pass>
struct OpenTitle {
	friend Picture::Adapters::Composite::LastPass SeenLastPass(const Picture::Run::Title& t) { return (t.*Pass).load(); }
};
template <auto Hdr>
struct OpenHudPicture {
	friend HdrHud& HdrOf(Picture::Run::HudPicture& hud) { return hud.*Hdr; }
};
template struct OpenHudPicture<&Picture::Run::HudPicture::hdr_>;
template <auto Layout, auto Staging, auto Fit, auto Begins, auto Images>
struct OpenUpscaler {
	friend Picture::Run::Upscaler::Layout& LayoutOf(Picture::Run::Upscaler& u) { return u.*Layout; }
	friend OwnedBuffer&     StagingOf(Picture::Run::Upscaler& u) { return u.*Staging; }
	friend Upscale::SharedImages& SharedOf(Picture::Run::Upscaler& u) { return u.*Images; }
	friend const FitPolicy& FitOf(const Picture::Run::Upscaler& u) { return u.*Fit; }
	friend bool             HistoryBegins(const Picture::Run::Upscaler& u) { return (u.*Begins).load(); }
};
template struct OpenUpscaler<&Picture::Run::Upscaler::layout_, &Picture::Run::Upscaler::staging_, &Picture::Run::Upscaler::fit_, &Picture::Run::Upscaler::history_begins_,
                             &Picture::Run::Upscaler::images_>;
template <auto Flight, auto Mutex, auto Pending, auto Outputs, auto Handover>
struct OpenFrames {
	friend InFlight&   FlightOf(Picture::Run::Frames& f) { return f.*Flight; }
	friend std::mutex& MutexOf(Picture::Run::Frames& f) { return f.*Mutex; }
	friend std::deque<std::shared_ptr<Picture::Adapters::CapturedFrame>>& PendingOf(Picture::Run::Frames& f) { return f.*Pending; }
	friend Picture::Adapters::Pssr::OutputSlots&    OutputsOf(Picture::Run::Frames& f) { return f.*Outputs; }
	friend Picture::Adapters::Composite::Handover& HandoverOf(Picture::Run::Frames& f) { return f.*Handover; }
};
template struct OpenFrames<&Picture::Run::Frames::flight_, &Picture::Run::Frames::mutex_, &Picture::Run::Frames::pending_, &Picture::Run::Frames::packet_outputs_,
                           &Picture::Run::Frames::handover_>;
template <auto Between, auto WayNow>
struct OpenInFlight {
	friend void         LooksAtStop(InFlight& f) { (f.*Between)(); }
	friend Upscale::Way Way(const InFlight& f) { return (f.*WayNow)(); }
};
template struct OpenInFlight<&InFlight::BetweenFrames, &InFlight::WayOfFrame>;
template struct OpenTitle<&Picture::Run::Title::last_pass_>;
template struct OpenLentMemory<&LentMemory::state_>;
template struct OpenSession<&Upscale::Session::machine_, &Upscale::Session::phase_, &Upscale::Session::built_for_>;
template struct OpenFrameWorker<&Upscale::FrameWorker::Take, &Upscale::FrameWorker::Open>;
template struct OpenFitPolicy<&FitPolicy::misses_>;

using Picture::Adapters::kResCount;
constexpr unsigned kWireOrder[] = {Picture::Adapters::kColor, Picture::Adapters::kDepth, Picture::Adapters::kMotion, Picture::Adapters::kReactive, Picture::Adapters::kComposition, Picture::Adapters::kOutput}; // (Wire::Region's)
constexpr size_t   kControlBytes = Picture::Gpu::kControlBytes;
constexpr uint64_t kCodeOfPlainScale = Picture::Gpu::Get(ProgramId::Scale4A0).at, kCodeOfExposedCopy = Picture::Gpu::Get(ProgramId::Copy4Scale).at,
                   kCodeOfGlintCopy = Picture::Gpu::Get(ProgramId::Despeckle4gs).at, kCodeOfGuides = Picture::Gpu::Get(ProgramId::FgGuides).at;

inline const Picture::Facts::TitleProfile& Profile() { return NU::g_run.title.Profile(); }
inline void                              CalibrationIsRead() { NU::g_run.title.ReadCalibration(); } // (NU::PreparePssr, before the first frame)
inline bool                              Verified() { return NU::g_run.title.Verified(); }
inline uint64_t                          ReadGuest(uint64_t at) { return Picture::Gpu::At<uint64_t>(at); }
inline uint64_t                          GateOffset(uint64_t gate) {
	const uint64_t gates = reinterpret_cast<uint64_t>(&WorkerOf(NU::g_run.frames).GateWords()[0]);
	if (gate < gates || gate >= gates + sizeof(Upscale::FrameWorker::Gates)) Die("the gate is not one of the upscaler's gate words");
	return gate - gates;
}

// The control page is opened as in play, on ordinary memory. Every other buffer is refused, as without a GPU, until the case gives it: then it
// is address space (g_give_at) that nothing is written to.
inline uint64_t g_give_at = 0;
inline void     Give(LateBuffer& late, uint64_t bytes, uint64_t at) {
	g_give_at = at;
	MakeReady(late, bytes);
	g_give_at = 0;
}
inline void OpenControlPage() {
	Picture::Gpu::SetKfdOps({.create = [](uint64_t bytes, bool uncached, uint32_t*, int* fd, uint64_t* va, uint64_t*) {
		const bool control = uncached && bytes == kControlBytes;
		if (!control && g_give_at == 0) return false;
		*fd = ::memfd_create("buffer", 0);
		*va = control ? kControlVa : g_give_at;
		return *fd >= 0 && ::ftruncate(*fd, static_cast<off_t>(bytes)) == 0;
	}, .free = [](uint32_t, int fd, uint64_t) { ::close(fd); }});
	if (!NU::g_run.page.Open() || NU::g_run.page.Page().Va() != kControlVa) Die("no control page");
}
inline uint8_t* ControlPage() { return NU::g_run.page.Page().Cpu(); }

inline uint64_t LastNoted(Upscale::ImageWork work) { // of the frames whose work with the upscaler's images a stop waits for
	uint64_t last = 0;
	for (uint64_t id = 1; id < 1000; id++) last = Noted(SharedOf(NU::g_run.upscaler), work, id) ? id : last;
	return last;
}
inline bool WaitsFor(Upscale::ImageWork work, uint64_t id) { return Noted(SharedOf(NU::g_run.upscaler), work, id); } // a stop does, before it frees the images
inline int HelperState() { // 0 none, 1 starting, 2 running, -1 its start has failed
	const auto m = NU::g_run.upscaler.Session().Now();
	return m.phase == Upscale::Phase::Starting ? 1 : Upscale::IsUp(m) ? 2 : m.failed == Upscale::FailedAt::Start ? -1 : 0;
}
inline bool StopAsked() { return Upscale::StopAhead(NU::g_run.upscaler.Session().Now()); }
inline int  GuidesState() { return NU::g_run.guides.Images().Ready() ? 2 : OutputOf(NU::g_run.guides.Stage()) != Picture::Size {} ? 1 : 0; } // (0 none, 1 a frame could use them, 2 there)
inline int  UiCopyState() { return static_cast<int>(HdrOf(NU::g_run.hud).CopyState()); }
inline int  GameMemory() { return GameMemoryState(NU::g_run.upscaler.GameMemory()); } // the game's own FSR 3: 0 there, 1 going, 2 out, 3 coming back
inline double LastRelease() { return NU::g_run.upscaler.Session().LastUse(); }

// What a start leaves when it has succeeded, after the start itself ran up to the images it cannot get here.
inline void HelperIsUp() {
	const bool images = NU::g_run.choices.Mode() == Picture::Control::Mode::Hlx;
	for (unsigned k = 0; images && k < std::size(kWireOrder); k++) {
		const auto&    r  = LayoutOf(NU::g_run.upscaler).region[kWireOrder[k]];
		auto&          t  = LayoutOf(NU::g_run.upscaler).image[kWireOrder[k]];
		const uint64_t va = kHelperVa + k * Picture::Gpu::kImportRoom;
		t                 = {};
		t.fields[0]       = static_cast<uint32_t>(va >> 8u);
		t.fields[1]       = static_cast<uint32_t>(va >> 40u) | (r.format << 20u) | (((r.w - 1u) & 3u) << 30u);
		t.fields[2]       = ((r.w - 1u) >> 2u) | ((r.h - 1u) << 14u);
		t.fields[3]       = 0xfacu | (27u << 20u) | (9u << 28u);
	}
	if (!images || NU::g_run.title.Switches().diagnostics.dump_count != 0) {
		g_give_at = kStagingVa;
		if (!StagingOf(NU::g_run.upscaler).Create(1, false)) Die("no address space");
		g_give_at = 0;
	}
	WantMarks(SharedOf(NU::g_run.upscaler));
	MakeRunning(NU::g_run.upscaler.Session());
}
// The network is for this size alone, as after a trial with such an upscaler; one that was asked for has been built. (Its start gets no further than the images here.)
inline void NetworkIsFor(Picture::Size render, Picture::Size output) {
	auto& session = NU::g_run.upscaler.Session();
	Line("  the network is built for %ux%u to %ux%u; one was asked for: %s", render.w, render.h, output.w, output.h, YesNo(session.Builds()));
	NetworkOf(session, {render, output});
	MakeRunning(session);
}
// The proof that the GPU is done with the upscaler's images (upscale/sharedImages.h): work that uses them is noted, and ends with a mark of the translator's, which
// goes by the boundary's fields (frame_ledger_hooks_tests). In every case, whatever its way.
inline void ImagesAreMarked(const NU::Boundary& b) {
	const auto* p    = reinterpret_cast<const uint32_t*>(ControlPage());
	bool        uses = false;
	for (size_t i = 0; i + 8 <= kControlBytes / 4u; i += 8) { // (tables written in this step: an image's address)
		const uint64_t va = (static_cast<uint64_t>(p[i + 1] & 0xffu) << 40u) | (static_cast<uint64_t>(p[i]) << 8u);
		uses              = uses || (va >= kHelperVa && va < kHelperVa + std::size(kWireOrder) * Picture::Gpu::kImportRoom);
	}
	const bool marked = b.gate != 0 || b.reads_images, early = b.early_copies != 0;
	if (NU::g_run.choices.Mode() != Picture::Control::Mode::Hlx) return;
	if (uses && !marked && !early) Die("boundary %llu uses the upscaler's images, and no mark says when it has", static_cast<unsigned long long>(b.id));
	const auto& images = SharedOf(NU::g_run.upscaler);
	if (marked && !Noted(images, Upscale::ImageWork::Frame, b.id)) Die("boundary %llu is not noted", static_cast<unsigned long long>(b.id));
	if (early && !Noted(images, Upscale::ImageWork::EarlyCopies, b.early_copies)) Die("early copies %llu are not noted", static_cast<unsigned long long>(b.early_copies));
}
// The stage grants what the frame could use. Whether it does is its own tests' matter: the memory, the upscaler that starts first. The buffer is
// refused as the others are, and then there.
inline void GuidesAreUp() {
	const auto plan = NU::g_run.guides.PlanFor(NU::g_run.guides.Chosen(), OutputOf(NU::g_run.guides.Stage()));
	(void)NU::g_run.guides.Images().Make(*plan.guides);
	MakeRunning(NU::g_run.guides.Stage(), NU::g_run.guides.Chosen().maker != Picture::FrameGen::Maker::None);
	Give(BufferOf(NU::g_run.guides.Images()), NU::g_run.guides.Images().Layout().total, kGuidesVa);
}
// What the stage of frame generation is told, by the upscaler's side of the matter.
inline void FramegenFacts() {
	const auto f = NU::g_run.frames.StageFacts();
	Line("  frame generation is told: the upscaler is ahead %s, a calibration runs %s, frames cannot be used %s", YesNo(f.upscaler_ahead), YesNo(f.measuring),
	     YesNo(f.unusable));
}
inline void FramegenNeed() {
	const auto p = NU::g_run.guides.PlanFor({Picture::FrameGen::Maker::Fsr3}, {});
	const auto mib = [](uint64_t bytes) { return static_cast<long>((bytes + Picture::kMiB - 1) / Picture::kMiB); };
	Line("  frame generation asks for: guides %s, a picture without UI %s, a copy for the UI of %ld MiB; its generator works at %u lines", YesNo(p.guides.has_value()),
	     YesNo(p.guides->without_hud != Picture::Size {}), mib(p.more), p.generator.fsr3.working_height);
}
inline void InputIsRefused(int times) {
	for (int i = 0; i < times; i++) NU::g_run.title.Refused("refused by the case");
}
inline void GuidesGo() {
	NU::g_run.guides.Images().Close();
	NU::g_run.guides.Images().Free();
}
inline void EndMarkIsLost(uint64_t id) {
	NU::g_run.guides.Complete(InFlight::Captured(*WorkerOf(NU::g_run.frames).Find(id)).fg_set, false);
	Line("  the guide buffer may go: %s", YesNo(NU::g_run.guides.Images().sets.Idle()));
}
inline void UiCopyIsRefused() { MakeFailed(BufferOf(HdrOf(NU::g_run.hud))); }
inline void UiCopyIsUp(uint64_t bytes) {
	Give(BufferOf(HdrOf(NU::g_run.hud)), bytes + 0x10000u, kUiCopyVa); // (and room to begin at a multiple of 64 KiB)
}
inline void Regions() {
	for (unsigned i = 0; i < kResCount; i++) {
		const auto& r = LayoutOf(NU::g_run.upscaler).region[i];
		if (r.bytes != 0) {
			Line("  %-36s at 0x%llx, 0x%llx bytes, %ux%u, pitch %u, format %u, %u bytes a pixel", Picture::Adapters::kNames[i], static_cast<unsigned long long>(r.offset),
			     static_cast<unsigned long long>(r.bytes), r.w, r.h, r.pitch, r.format, r.bpp);
		}
	}
	if (NU::g_run.guides.Images().Ready()) {
		const auto& l = NU::g_run.guides.Images().Layout();
		Line("  guide buffer: 0x%llx bytes, planes %u of %ux%u, pitch %u, 0x%llx bytes each, pictures without UI at 0x%llx, 0x%llx bytes each",
		     static_cast<unsigned long long>(NU::g_run.guides.Images().Buffer().Size()), l.planes, l.plane.w, l.plane.h, l.pitch,
		     static_cast<unsigned long long>(l.plane_bytes), static_cast<unsigned long long>(l.hud_base), static_cast<unsigned long long>(l.hud_bytes));
	}
}

// The game's own FSR 3 has working memory that can go: `mib` of it, located.
inline void GameMemoryLocated(uint64_t mib) {
	std::vector<LentMemory::Range> ranges;
	if (mib != 0) ranges.emplace_back(0x100000000ull, 0x100000000ull + (mib << 20u));
	NU::g_run.upscaler.GameMemory().SetRanges(std::move(ranges));
}
// (what its thread does at the end)
inline void GameMemoryIsBack() { BringBack(NU::g_run.upscaler.GameMemory()); }
// (a layout no player's choice gives on this route: see the case)
inline void HelperOutputIs(uint32_t w, uint32_t h) {
	auto& r = LayoutOf(NU::g_run.upscaler).region[Picture::Adapters::kOutput];
	r.w     = w;
	r.h     = h;
	r.pitch = ((w * r.bpp + 255u) & ~255u) / r.bpp;
	r.bytes = static_cast<uint64_t>(r.pitch) * h * r.bpp;
	HelperIsUp();
}
inline void HelperMotionLines(uint32_t h) { LayoutOf(NU::g_run.upscaler).region[Picture::Adapters::kMotion].h = h; }

// The worker's end of a frame the helper has answered (`ok`) or failed, a millisecond later.
inline void FrameDone(uint64_t id, bool ok) {
	Advance(1);
	const bool owed = TakeAndOpen(WorkerOf(NU::g_run.frames), id, ok, [](const Upscale::OwedFrame& f) {
		if (const int set = InFlight::Captured(f).fg_set; set >= 0) NU::g_run.guides.Complete(set, true);
	});
	if (!owed) Die("frame %llu is not in flight", static_cast<unsigned long long>(id));
}
// The worker's look, between two frames, at whether a stop asked for can happen now.
// Whether it would have to wait for that now: the frames' lock is taken. (Asked on the thread of the case, which may be the one that has it: POSIX answers then.)
inline bool WorkerWouldWait() {
	auto* const lock = MutexOf(NU::g_run.frames).native_handle();
	if (pthread_mutex_trylock(lock) != 0) return true;
	pthread_mutex_unlock(lock);
	return false;
}
// A read that may wait does so for a lock whose holder can wait for work that RECORD still owes, and RECORD waits for the frames' lock: no case makes one under it.
inline void WatchReads() {
	Picture::Gpu::SetGuestBacking({.copy = [](uint64_t, void*, size_t) {
		if (WorkerWouldWait()) Die("guest memory is read under the frames' lock, by a read that may wait");
		return false; // (process_vm_readv on this process then)
	}, .patched_hash = Libs::Graphics::NativeGpu::NativePatchedShaderHash, .proc_mem_when_busy = [] { return NU::g_run.title.SlowReads(); }});
}
inline void WorkerLooksAtStop() { LooksAtStop(FlightOf(NU::g_run.frames)); }
inline void HistoryBegun() { (void)NU::g_run.upscaler.TakeHistoryBegins(); } // (the worker has told the helper)
inline void ExposureOfFrameIs(uint64_t id, float exposure) { // (the GPU wrote it: pack.s)
	const auto& set = Picture::Gpu::Get(Picture::Gpu::SetId::PssrExposure);
	std::memcpy(ControlPage() + set.at + id % set.count * set.stride, &exposure, 4);
}

// What the frame worker was handed is what was captured of the frame, which is what a case writes down.
inline void HandedOver(const Upscale::OwedFrame& f, const Picture::Adapters::CapturedFrame& s) {
	const auto id     = static_cast<unsigned long long>(s.id);
	const bool packet = s.stage == Picture::Adapters::kPssrStage;
	if (f.id != s.id || f.gated != s.gated || f.compute_ring != s.compute_ring) Die("frame %llu: another gate than the captured frame's", id);
	if (f.pipelining == packet || f.late_reader != (packet && f.gated)) Die("frame %llu: a PSSR packet's frame has no pipelining, and a late reader behind its gate, no other has", id);
	auto n = s.n;
	if (s.gated) { // (the sizes the server gets: the output is at most the image that was laid out for it)
		const auto& out = LayoutOf(NU::g_run.upscaler).region[Picture::Adapters::kOutput];
		n.render        = {s.dims[Picture::Adapters::kColor][0], s.dims[Picture::Adapters::kColor][1]};
		n.output        = {std::min(s.dims[Picture::Adapters::kOutput][0], out.w), std::min(s.dims[Picture::Adapters::kOutput][1], out.h)};
	}
	const auto wanted = Upscale::Encode(s.id, n, Upscale::Kind::Hlx, 0), got = Upscale::Encode(s.id, f.numbers, Upscale::Kind::Hlx, 0);
	if (std::memcmp(&wanted, &got, sizeof(got)) != 0 || f.numbers.output_scale != n.output_scale) Die("frame %llu: other numbers than the captured frame's", id);
	const auto way = [] {
		switch (NU::g_run.choices.Mode()) {
			case Picture::Control::Mode::Hlx: return Upscale::Way::Upscale;
			case Picture::Control::Mode::Roundtrip:
			case Picture::Control::Mode::Passthrough: return Upscale::Way::Copy;
			default: return Upscale::Way::None;
		}
	}();
	if (Way(FlightOf(NU::g_run.frames)) != way) Die("frame %llu: not what the mode wants behind its gate", id);
}

// The frame as the helper will be told of it.
inline void Request(uint64_t id) {
	const auto owed = WorkerOf(NU::g_run.frames).Find(id);
	if (owed == nullptr) return;
	const Picture::Adapters::CapturedFrame& s = InFlight::Captured(*owed);
	HandedOver(*owed, s);
	const auto&         n = s.n;
	auto                f = [](float v) { return static_cast<double>(v); };
	const bool          own_fsr3 = !NU::g_run.title.Profile().taa && s.stage != Picture::Adapters::kPssrStage; // (it has no such number; nobody reads what stands there)
	Line("  frame %llu: route %u, waits at the gate: %s, compute ring: %s, guide set %d, source %llu", static_cast<unsigned long long>(id), s.stage,
	     YesNo(s.gated), YesNo(s.compute_ring), s.fg_set, static_cast<unsigned long long>(s.source_id));
	Line("    render %ux%u, output %ux%u, jitter %.6g %.6g, motion scale %.6g %.6g, %.6g ms, pre-exposure %.6g, new history %u", n.render.w, n.render.h,
	     n.output.w, n.output.h, f(n.jitter[0]), f(n.jitter[1]), f(n.motion_scale[0]), f(n.motion_scale[1]), f(n.frame_ms), f(n.pre_exposure), n.reset);
	Line("    camera near %.6g, far %.6g, fov %.6g, unit %.6g, exposure %.6g", f(n.near_plane), f(n.far_plane), f(n.fov_y), f(n.metres_per_unit),
	     own_fsr3 ? 0.0 : f(n.output_scale));
	if (s.stage == Picture::Adapters::kPssrStage) {
		Line("    flags 0x%x, repairs %u, depth range %.6g %.6g, live fov %.6g", s.pssr_flags, s.pssr_pack, static_cast<double>(s.pssr_range[0]),
		     static_cast<double>(s.pssr_range[1]), static_cast<double>(s.pssr_fov));
	}
	std::string sizes;
	for (unsigned i = 0; i < kResCount; i++) {
		if (s.res[i].present) sizes += " " + std::string(Picture::Adapters::kNames[i]) + " " + std::to_string(s.dims[i][0]) + "x" + std::to_string(s.dims[i][1]);
	}
	Line("    images:%s", sizes.c_str());
}

inline void GuideFrames() {
	std::string sets;
	for (int i = 0; i < Picture::FrameGen::kSets; i++) sets += " " + std::to_string(static_cast<int>(NU::g_run.guides.Images().sets.At(i).state));
	Line("  guide sets (0 free, 1 queued, 2 complete):%s; newest frame with guides %llu, without UI %llu", sets.c_str(),
	     static_cast<unsigned long long>(NU::g_run.guides.Images().sets.Newest()), static_cast<unsigned long long>(NU::g_run.guides.Images().pictures.Last()));
	for (int i = 0; i < Picture::FrameGen::kSets; i++) {
		const auto set = NU::g_run.guides.Images().sets.At(i);
		if (set.state == GuideSets::State::Free) continue;
		const auto& f = set.frame;
		Line("    set %d: frame %llu, depth at 0x%llx %ux%u, motion at 0x%llx, 1/%u of %ux%u, output %ux%u, jitter %.6g %.6g, motion scale %.6g %.6g, "
		     "near %.6g, far %.6g, fov %.6g, %.6g ms, new history %d",
		     i, static_cast<unsigned long long>(f.seq), static_cast<unsigned long long>(f.depth.offset), f.depth.width, f.depth.height,
		     static_cast<unsigned long long>(f.motion.offset), f.factor, f.render_w, f.render_h, f.output_w, f.output_h, static_cast<double>(f.jitter[0]),
		     static_cast<double>(f.jitter[1]), static_cast<double>(f.mv_scale[0]), static_cast<double>(f.mv_scale[1]), static_cast<double>(f.near_plane),
		     static_cast<double>(f.far_plane), static_cast<double>(f.fov_y), static_cast<double>(f.frame_ms), f.reset ? 1 : 0);
	}
}

// What the upscaler remembers after a step.
inline void State() {
	std::string waiting, flying, readers, plain, gates;
	auto        add = [](std::string& to, uint64_t v) { to += " " + std::to_string(v); };
	{
		std::lock_guard lock(MutexOf(NU::g_run.frames));
		for (const auto& s: PendingOf(NU::g_run.frames)) add(waiting, s->id);
		for (uint64_t id = 1; id < 1000; id++) if (WorkerOf(NU::g_run.frames).Find(id) != nullptr) add(flying, id); // (a case has some hundred frames)
		for (uint64_t v: OutputsOf(NU::g_run.frames).ScaledIds()) if (v != 0) add(plain, v);
		for (uint32_t v: WorkerOf(NU::g_run.frames).GateWords()) if (v != 0) add(gates, v);
		for (uint64_t slot = 0; slot < Picture::Gpu::kSlots; slot++) { // (in the order of the slots)
			for (uint64_t id = slot; id < 1000; id += Picture::Gpu::kSlots) if (id != 0 && WorkerOf(NU::g_run.frames).Reads(id)) add(readers, id);
		}
	}
	Line("  helper %d, stop asked %d, game's FSR 3 memory %d, new history next %d, level %d, output %ux%u", HelperState(), StopAsked() ? 1 : 0, GameMemory(),
	     HistoryBegins(NU::g_run.upscaler) ? 1 : 0, NU::g_run.choices.Now().level, NU::g_run.choices.LastOutput().w, NU::g_run.choices.LastOutput().h);
	Line("  frames waiting:%s; in flight:%s; gates open for:%s", waiting.c_str(), flying.c_str(), gates.c_str());
	if (NU::g_run.title.Profile().last_pass && !NU::g_run.title.PssrSession()) {
		Line("  composite: last pass %d, frame without its TAA %llu, early depth and motion of %llu, early mask of %llu, scene resolved %d, refused size %ux%u",
		     static_cast<int>(SeenLastPass(NU::g_run.title)), static_cast<unsigned long long>(HandoverOf(NU::g_run.frames).ArmedId()), static_cast<unsigned long long>(HandoverOf(NU::g_run.frames).GuidesOf()),
		     static_cast<unsigned long long>(HandoverOf(NU::g_run.frames).MaskOf()), HandoverOf(NU::g_run.frames).SceneResolved() ? 1 : 0, NU::g_run.frames.RefusedSize().w,
		     NU::g_run.frames.RefusedSize().h);
	}
	if (NU::g_run.title.PssrMode() != Picture::Adapters::Pssr::Mode::Off) {
		const auto now = NU::g_run.frames.Packets().Now();
		Line("  PSSR: upscaled %llu, plain %llu, unwritten %llu; plain since %lld ms, last reason %s; unwritten for %lld ms; output still read by:%s, plain by:%s",
		     static_cast<unsigned long long>(NU::g_run.frames.Packets().Upscaled().load()), static_cast<unsigned long long>(NU::g_run.frames.Packets().Plain()),
		     static_cast<unsigned long long>(NU::g_run.frames.Packets().Unwritten()), static_cast<long long>(now.plain_since_ms),
		     now.plain_reason != nullptr ? now.plain_reason : "-", static_cast<long long>(now.unwritten_ms), readers.c_str(), plain.c_str());
	}
	if (NU::g_run.upscaler.Fits()) { // (nothing as long as no frame has asked for larger images)
		const auto need = FitOf(NU::g_run.upscaler).Need();
		if (need.inputs.w != 0 || need.output.w != 0 || Misfits(FitOf(NU::g_run.upscaler)) != 0 || FitOf(NU::g_run.upscaler).Grows() != 0) Line("  fitted sizes: inputs wanted 0x%x, output wanted 0x%x, misfits %d, grown %d", need.inputs.w << 16u | need.inputs.h,
		     need.output.w << 16u | need.output.h, Misfits(FitOf(NU::g_run.upscaler)), FitOf(NU::g_run.upscaler).Grows());
	}
	if (NU::g_run.guides.Images().Ready()) GuideFrames();
}

} // namespace Inside

inline bool HelperIsStarting() { return Inside::HelperState() == 1; }
inline bool FramesAreLocked() { return Inside::WorkerWouldWait(); }
inline void NotUnderTheLock(const char* what) {
	if (g_made_up && FramesAreLocked()) Die("under the frames' lock: %s", what);
}

// ---- Guest memory: one block at a fixed address, handed out in order ----
constexpr uint64_t kGuest = 0x2000000000ull, kGuestBytes = 64ull << 20u;
inline uint64_t    g_guest_next = kGuest;
inline void        MapFixed(uint64_t at, uint64_t bytes) {
	void* p = ::mmap(reinterpret_cast<void*>(at), bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
	if (p != reinterpret_cast<void*>(at)) Die("no memory at 0x%llx: %s", static_cast<unsigned long long>(at), std::strerror(errno));
}
inline uint64_t Block(uint64_t bytes = 0x4000) {
	const uint64_t at = g_guest_next;
	g_guest_next += (bytes + 0xffu) & ~0xffull;
	if (g_guest_next > kGuest + kGuestBytes) Die("guest memory is used up");
	return at;
}
template <class T>
void Poke(uint64_t at, const T& v) {
	std::memcpy(reinterpret_cast<void*>(at), &v, sizeof(v));
}
template <class T>
T Peek(uint64_t at) {
	T v;
	std::memcpy(&v, reinterpret_cast<const void*>(at), sizeof(v));
	return v;
}

inline Texture Tex(uint32_t w, uint32_t h, uint32_t format, uint64_t address, uint32_t tile = 27) {
	Texture t {};
	t.fields[0] = static_cast<uint32_t>(address >> 8u);
	t.fields[1] = static_cast<uint32_t>(address >> 40u) | (((w - 1u) & 3u) << 30u) | (format << 20u);
	t.fields[2] = ((w - 1u) >> 2u) | ((h - 1u) << 14u);
	t.fields[3] = (9u << 28u) | (tile << 20u) | 0xfacu; // 2D, X Y Z W in order
	return t;
}

struct UserData {
	uint32_t r[32] {};
	uint32_t have = 0;
	void     Set(unsigned at, const void* p, size_t bytes) {
		std::memcpy(r + at, p, bytes);
		for (size_t i = 0; i < (bytes + 3) / 4; i++) have |= 1u << (at + i);
	}
	// `p` at the end of a profile's path; the tables on the way are made when they are not there yet.
	uint64_t Put(const Path& path, const void* p, size_t bytes) {
		if (path.inline_ud) {
			Set(path.ud, p, bytes);
			return 0;
		}
		if ((have >> path.ud & 3u) != 3u) {
			const uint64_t block = Block();
			Set(path.ud, &block, 8);
		}
		uint64_t at = 0;
		std::memcpy(&at, r + path.ud, 8);
		at &= 0xffffffffffffull;
		for (size_t i = 0; i + 1 < path.offs.size(); i++) {
			uint64_t next = Peek<uint64_t>(at + path.offs[i]) & 0xffffffffffffull;
			if (next == 0) {
				next = Block();
				Poke(at + path.offs[i], next);
			}
			at = next;
		}
		std::memcpy(reinterpret_cast<void*>(at + path.offs.back()), p, bytes);
		return at + path.offs.back();
	}
	void Put(const Path& path, const Texture& t) { Put(path, t.fields, 32); }
	// A constant buffer's descriptor at the end of the path; the buffer's address.
	uint64_t PutBuffer(const Path& path, uint32_t bytes = 0x4000) {
		const uint64_t base  = Block(bytes);
		const uint32_t v[4] = {static_cast<uint32_t>(base), static_cast<uint32_t>(base >> 32u) | (16u << 16u), bytes / 16u, 0x31016facu};
		Put(path, v, 16);
		return base;
	}
};

// ---- Commands and boundaries as text ----
inline std::string Annotation(const uint32_t* p, uint32_t body) {
	const uint32_t op = (p[0] >> 8u) & 0xffu;
	char           b[128] = "";
	auto           own = [](uint64_t va) { return va >= kControlVa && va < kControlVa + Inside::kControlBytes; };
	if (op == 0x76u && body >= 3) {
		const uint64_t va = p[2] | (static_cast<uint64_t>(p[3]) << 32u);
		if (p[1] == 0x20cu) {
			std::snprintf(b, sizeof(b), "shader at control+0x%llx", static_cast<unsigned long long>((va << 8u) - kControlVa));
		} else if ((p[1] == 0x240u || p[1] == 0xcu) && own(va)) {
			std::snprintf(b, sizeof(b), "table at control+0x%llx", static_cast<unsigned long long>(va - kControlVa));
		}
	} else if (op == 0x15u) {
		std::snprintf(b, sizeof(b), "dispatch %ux%ux%u%s", p[1], p[2], p[3], (p[0] & 2u) != 0 ? "" : ", graphics");
	} else if (op == 0x22u && body == 4) {
		const uint64_t va = p[1] | (static_cast<uint64_t>(p[2]) << 32u);
		std::snprintf(b, sizeof(b), "the next %u words only if control+0x%llx is not 0", p[4], static_cast<unsigned long long>(va - kControlVa));
	}
	return b;
}
inline void Commands(const char* name, const std::vector<uint32_t>& ib) {
	Line("  %s: %zu words", name, ib.size());
	for (size_t i = 0; i < ib.size();) {
		const uint32_t body = ((ib[i] >> 16u) & 0x3fffu) + 1u;
		const bool     packet = (ib[i] >> 30u) == 3u && i + 1 + body <= ib.size();
		const size_t   n = packet ? 1 + body : ib.size() - i;
		std::string    line = "   ";
		for (size_t k = 0; k < n; k++) {
			char w[12];
			std::snprintf(w, sizeof(w), " %08x", ib[i + k]);
			line += w;
		}
		if (const std::string note = packet ? Annotation(&ib[i], body) : std::string("not a packet"); !note.empty()) line += "  ; " + note;
		g_text += line + "\n";
		i += n;
	}
}
inline bool Runs(const std::vector<uint32_t>& ib, uint64_t code) {
	for (size_t i = 0; i + 3 < ib.size(); i++) {
		if (ib[i + 1] == 0x20cu && ((ib[i] >> 8u) & 0xffu) == 0x76u && ib[i + 2] == static_cast<uint32_t>((kControlVa + code) >> 8u)) return true;
	}
	return false;
}
inline std::string InControl(uint64_t va) {
	char b[40];
	std::snprintf(b, sizeof(b), va == 0 ? "none" : "control+0x%llx", static_cast<unsigned long long>(va - kControlVa));
	return b;
}
inline void Show(const NU::Boundary& b) {
	const bool  network = b.gate != 0;
	const bool  plain   = !network && Runs(b.before, Inside::kCodeOfPlainScale);
	const bool  exposed = !network && (Runs(b.before, Inside::kCodeOfExposedCopy) || Runs(b.before, Inside::kCodeOfGlintCopy));
	const char* writer  = network ? (b.after.empty() && !b.reads_later ? "the game's pass" : "the work behind the gate") : plain ? "plain scaling" : exposed ? "an exposed copy, the upscaler later" : "the game's pass";
	Line("  the picture comes from: %s; the game's pass is dropped: %s; guides for frame generation: %s", writer, YesNo(b.skip_dispatch),
	     YesNo(Runs(b.before, Inside::kCodeOfGuides)));
	std::string gate = "none";
	if (b.gate != 0) {
		gate = "gates+" + std::to_string(Inside::GateOffset(b.gate));
	}
	Line("  id %llu, gate %s, opens at %u, skip_dispatch %d, reads_later %d, retire_id %llu, reads_images %d, early_copies %llu",
	     static_cast<unsigned long long>(b.id), gate.c_str(), b.gate_ref, b.skip_dispatch ? 1 : 0, b.reads_later ? 1 : 0,
	     static_cast<unsigned long long>(b.retire_id), b.reads_images ? 1 : 0, static_cast<unsigned long long>(b.early_copies));
	if (b.id != 0) Inside::Request(b.id);
	Inside::ImagesAreMarked(b);
	Commands("before the gate", b.before);
	Commands("after the gate", b.after);
}

// ---- Steps ----
inline std::vector<std::string> g_log; // since it was last asked for
inline void                     Said(bool print) {
	for (const auto& line: std::exchange(g_log, {})) {
		if (print) Line("  log: %s", line.c_str());
	}
}
inline void ClearControl() {
	auto* p = reinterpret_cast<uint32_t*>(Inside::ControlPage());
	std::fill(p, p + Inside::kControlBytes / 4u, kUntouched);
}
inline void ControlRows() {
	const auto* p = reinterpret_cast<const uint32_t*>(Inside::ControlPage());
	Line("  control page:");
	for (size_t row = 0; row < Inside::kControlBytes / 64u; row++) {
		const uint32_t* w = p + row * 16u;
		if (std::all_of(w, w + 16, [](uint32_t v) { return v == kUntouched; })) continue;
		std::string line;
		for (unsigned i = 0; i < 16; i++) {
			char word[12];
			std::snprintf(word, sizeof(word), w[i] == kUntouched ? " ........" : " %08x", w[i]);
			line += word;
		}
		Line("    %05zx:%s", row * 64u, line.c_str());
	}
}
// One recorded call or group of calls: what `body` writes down, then the control page's written rows (a word nobody wrote is
// dots), what was asked for, what is remembered and what was logged.
template <class F>
void Step(const std::string& name, F body) {
	ClearControl();
	const int      helper = Inside::HelperState(), memory = Inside::GameMemory();
	const bool     stop = Inside::StopAsked();
	const double   release = Inside::LastRelease();
	const unsigned threads = g_threads;
	g_text += "\n[" + name + "]\n";
	body();
	ControlRows();
	Line("  asked for: start %s, stop %s, the game's FSR 3 memory back %s; the helper's images count as in use from now: %s; threads %u",
	     YesNo(helper == 0 && Inside::HelperState() == 1), YesNo(!stop && Inside::StopAsked()), YesNo(memory == 2 && Inside::GameMemory() == 3),
	     YesNo(Inside::LastRelease() != release), g_threads - threads);
	Inside::State();
	Said(true);
}
inline bool Answer(const char* call, bool v) {
	Line("  %s: %s", call, YesNo(v));
	return v;
}
// Frames that are not written down.
template <class F>
void Unrecorded(F body) {
	std::string text = std::move(g_text);
	body();
	g_text = std::move(text);
	Said(false);
}
constexpr double kFrameMs = 15.625; // (exact in binary)
inline void      NextFrame() { Advance(kFrameMs); }

// The start the upscaler asked for, on this thread: it runs until the helper refuses, then the state is the one of a start that
// succeeded. One without room for it stays refused.
inline void HelperStarts() {
	if (!g_helper_start) Die("no start was asked for");
	g_text += "\n[the helper starts]\n";
	const auto start = std::exchange(g_helper_start, nullptr);
	g_sent.clear();
	g_in_the_start = true;
	start();
	g_in_the_start = false;
	if (g_sent.size() == sizeof(Picture::Upscale::Wire::WireLayout)) {
		Picture::Upscale::Wire::WireLayout l;
		std::memcpy(&l, g_sent.data(), sizeof(l));
		Line("  layout: magic %08x, %u images, 0x%llx bytes, flags 0x%x, pad 0x%x", l.magic, l.count, static_cast<unsigned long long>(l.total), l.flags, l.pad);
		for (const auto& r: l.r) {
			Line("    at 0x%llx, %ux%u, pitch %u, format %u, %u bytes a pixel", static_cast<unsigned long long>(r.offset), r.w, r.h, r.pitch, r.format, r.bpp);
		}
	}
	if (Inside::HelperState() != -1 || !NU::g_run.upscaler.Session().Now().no_room) {
		Inside::HelperIsUp();
		Inside::Regions();
	}
	Said(true);
}
inline void GuidesStart() {
	if (Inside::GuidesState() != 1) Die("no guide buffer was asked for");
	Inside::GuidesAreUp();
	g_text += "\n[the guide buffer]\n";
	Inside::Regions();
	Said(true);
}

// Before a case: what the upscaler finds at its start.
inline void MakeWorld() {
	g_made_up = true;
	std::thread([] { Die("a thread runs"); }).detach();
	if (std::exchange(g_threads, 0) != 1) Die("a thread of this test is not caught");
	if (std::chrono::steady_clock::now().time_since_epoch() != std::chrono::nanoseconds(g_now_ns) || Picture::MonoSec() != static_cast<double>(g_now_ns) / 1e9) {
		Die("a clock of this machine reaches the test");
	}
	Picture::LogSetSink([](const char* line) {
		NotUnderTheLock(line); // (writing it)
		g_log.emplace_back(line);
		std::fprintf(stderr, "%s\n", line); // (shown when the case does not end)
	});
	MapFixed(kGuest, kGuestBytes);
	Poke<uint64_t>(kGuest, 0x1122334455667788ull);
	if (Inside::ReadGuest(kGuest) != 0x1122334455667788ull) Die("this process cannot read its own memory with process_vm_readv: %s", std::strerror(errno));
	Poke<uint64_t>(kGuest, 0);
	Block(0x100); // (address 0 of the block stays free: a path's 0 means "no table yet")
	Inside::WatchReads();
	Inside::OpenControlPage();
	(void)Inside::Profile();
	if (!g_calibration_later) Inside::CalibrationIsRead();
	Said(false);
}

} // namespace Golden

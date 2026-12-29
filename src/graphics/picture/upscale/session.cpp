#include "graphics/picture/upscale/session.h"

#if defined(__linux__)
#include <algorithm>
#include <cerrno>
#include <ctime>
#include <thread>
#include <utility>

#include "graphics/picture/memory/keptForGpu.h"
#include "graphics/picture/memory/systemMemory.h"

namespace Picture::Upscale {
namespace {
// Usual is 0.4 s from the helper's start until it takes the connection. It answers the layout once its device and the images are made; the
// network itself is built for the trial.
constexpr double kConnectSec = 40.0;
constexpr int    kLayoutMs   = 40000;
// What a server gets to end by itself; and one that has closed the connection first, so is ending already, until its end is known.
constexpr double kEndSec   = 5.0;
constexpr int    kEndingMs = 1000;
// The work behind a frame's gate reads the output image. Where nothing says when it has (SharedImages::ProvesUse; KYTY_HLX_DEFER_FREE=0), after a second it long
// has: a guess.
constexpr double kIdleSec = 1.0;
// A frame is owed from its last pass on, and its first ones may have been left out before the server had to go: then nothing but the server makes its picture.
// Each such pass counts as a use (Frames::Decide), and the last one follows within a frame's time.
constexpr double kHalfInSec = 0.25;

const char* RunsName(uint32_t runs) {
	return runs == Wire::kRunsVulkan ? "vulkan" : runs == Wire::kRunsD3d12 ? "d3d12" : "unknown";
}
double Ms(double from, double to) {
	return (to - from) * 1e3;
}
long CameBack(const Memory::SystemMemory& before, const Memory::SystemMemory& after) { // MiB, with what had been swapped out
	return after.available - before.available + std::max(0L, after.swap_free - before.swap_free);
}
} // namespace

// ---- What it is doing ----

Machine Session::Now() const {
	std::lock_guard lock(mutex_);
	return machine_;
}

Session::Runs Session::RunsOn() const {
	std::lock_guard lock(mutex_);
	return runs_;
}

// What the start's thread and the worker report is always about the present run: a stop waits for the end of the start, and for every frame owed.
Act Session::Tell(Event event, Kind kind, std::optional<uint32_t> run) {
	Act act;
	{
		std::lock_guard lock(mutex_);
		act = Step(machine_, event, run.value_or(machine_.generation), kind);
		phase_.store(machine_.phase, std::memory_order_release);
	}
	if (act == Act::Unexpected) LogJson("{\"event\":\"error\",\"what\":\"upscaler session\",\"unexpected\":%d}", static_cast<int>(event));
	return act;
}

void Session::AskStop() {
	(void)Tell(Event::StopAsked);
	parts_.wake_worker();
}

bool Session::GiveWay(uint32_t run) {
	if (Tell(Event::GiveWay, Kind::Game, run) != Act::CloseAdmission) return false;
	parts_.wake_worker();
	return true;
}

bool Session::RoomAgain(uint32_t run) {
	return Tell(Event::RoomAgain, Kind::Game, run) != Act::Ignore;
}

void Session::NewAttempt() {
	(void)Tell(Event::NewAttempt);
}

void Session::RefuseForMemory() {
	(void)Tell(Event::NoRoom);
}

void Session::FrameOk() {
	served_.fetch_add(1);
}

void Session::FrameFailed(bool no_room) {
	const bool ends_it = Tell(Event::FrameFailed) == Act::CloseAdmission; // (not one more of a run that is over)
	if (no_room || (ends_it && ShortLately())) RefuseForMemory();
	served_.store(0);
}

HelperLink* Session::Link() {
	return ImagesThere() && !at_work_.load(std::memory_order_acquire) ? link_.get() : nullptr;
}

// ---- Start ----

bool Session::Start(const std::function<Kind()>& chosen, std::function<bool()> work) {
	const Kind kind = chosen();
	if (Tell(Event::StartAsked, kind) != Act::Start) return false;
	if (kind != Kind::Game && GpuStuckTwice()) { // (before `work`, which takes the game's memory first; it could only fail)
		LogJson("{\"event\":\"hlx_start_failed\",\"why\":\"images_kept\"}");
		(void)Tell(Event::StartFailed);
		return false;
	}
	std::thread([this, work = std::move(work)] { (void)Tell(work() ? Event::StartDone : Event::StartFailed); }).detach();
	if (chosen() != kind) AskStop();
	return true;
}

struct Session::Attempt {
	Kind      kind         = Kind::Game;
	double    began        = 0;
	int64_t   helper_start = 0; // time() just before; 0: not started here
	HelperEnd end;              // when the helper has ended before it took the connection
	int       ends_ms = 0;      // what a server that took the connection gets to end by itself
	bool      reached = false;  // there was a server, or a helper that has ended before

	void Failed(const char* why, int err) const {
		LogJson("{\"event\":\"hlx_start_failed\",\"why\":\"%s\",\"errno\":%d,\"exited\":%d,\"exit_code\":%d,\"signal\":%d,\"ms\":%.0f}", why, err,
		        end.known ? 1 : 0, end.ExitCode(), end.Signal(), Ms(began, MonoSec()));
	}
};

std::optional<SharedImages::Textures> Session::Connect(const StartPlan& plan) {
	Attempt a;
	a.kind      = Now().kind;
	a.began     = MonoSec();
	auto images = TryConnect(plan, a);
	if (!images) Abandon(a);
	return images;
}

bool Session::ConnectInline(uint64_t bytes, std::function<void()> on_free) {
	if (!parts_.images.TrackInline(bytes, std::move(on_free))) return false;
	{
		std::lock_guard lock(mutex_);
		runs_ = {Wire::kRunsUnknown, ""};
	}
	NoteUse();
	LogJson("{\"event\":\"qssr_connected\",\"bytes\":%llu}", static_cast<unsigned long long>(bytes));
	return true;
}

std::optional<SharedImages::Textures> Session::TryConnect(const StartPlan& plan, Attempt& a) {
	OwnedFd socket = Reach(a);
	a.reached      = socket || a.end.known;
	if (!socket) return std::nullopt;
	link_                 = std::make_unique<HelperLink>(std::move(socket), a.kind);
	const uint32_t   flags = plan.create_flags();
	const Pipelining asks  = plan.pipelining && Of(a.kind).server != Server::Here ? pipelining_ : Pipelining {}; // (Kyty's own server knows none of it)

	const double connected = MonoSec();
	LayoutAnswer answer    = link_->Layout(plan.layout, flags, asks, kLayoutMs);
	const double replied   = MonoSec();
	if (answer.end == LayoutEnd::Send || answer.end == LayoutEnd::Receive || answer.end == LayoutEnd::Closed) a.ends_ms = kEndingMs;
	if (answer.NoRoom()) RefuseForMemory();
	if (answer.end == LayoutEnd::Send) {
		a.Failed(Name(answer.end), answer.err);
		return std::nullopt;
	}
	if (answer.end == LayoutEnd::Ok) {
		std::lock_guard lock(mutex_);
		runs_ = {answer.runs, answer.runs_why};
	}
	const auto images = answer.end == LayoutEnd::Ok ? parts_.images.Import(std::move(answer.images), plan.layout, asks.early_release, Of(a.kind).per_size) : std::nullopt;
	if (!images) {
		LogJson("{\"event\":\"hlx_start_failed\",\"why\":\"%s\",\"errno\":%d,\"status\":%d,\"connect_ms\":%.0f,\"layout_ms\":%.0f,\"limit_ms\":%d}",
		        answer.end == LayoutEnd::Ok ? "import" : Name(answer.end), answer.err, answer.status, Ms(a.began, connected), Ms(connected, replied), kLayoutMs);
		return std::nullopt;
	}
	LogJson("{\"event\":\"hlx_connected\",\"process\":\"%s\",\"flags\":\"0x%x\",\"runs\":\"%s\",\"connect_ms\":%.0f,\"layout_ms\":%.0f,\"import_ms\":%.0f}",
	        ProcessName(child_.pid).c_str(), flags, RunsName(answer.runs), Ms(a.began, connected), Ms(connected, replied), Ms(replied, MonoSec()));
	trial_ms_ = plan.trial_ms;
	if (!Now().stop_asked && !TryOut(plan.trial, plan.trial_ms, "hlx_start_failed", &a.ends_ms)) { // (no frame comes to one that is to be stopped)
		(void)parts_.images.Drop();
		return std::nullopt;
	}
	if (Of(a.kind).notes_tier) parts_.tier.Started(a.helper_start, MonoSec()); // (the others have one shader set each)
	NoteUse(); // (copies into the images can be on the GPU before the first frame is owed)
	return images;
}

// The server builds its network for the first frame it gets, and where that is for one size for the first in another. That was one of the game's, which stood still
// meanwhile: 0.2 to 0.4 s, up to 3.9 s in a busy system.
bool Session::TryOut(const FrameNumbers& numbers, int limit_ms, const char* what, int* ends_ms) {
	const Kind        kind = Now().kind;
	const FrameAnswer t    = link_->Trial(numbers, limit_ms);
	if (t.end == FrameEnd::Ok) {
		if (Of(kind).per_size) built_for_.store(NetworkSize {numbers.render, numbers.output}.Packed(), std::memory_order_release);
		LogJson("{\"event\":\"hlx_trial\",\"backend\":%d,\"ms\":%.0f,\"gpu_ms\":%.1f,\"render\":[%u,%u],\"output\":[%u,%u]}", static_cast<int>(Of(kind).backend),
		        t.waited_ms, static_cast<double>(t.gpu_ms), numbers.render.w, numbers.render.h, numbers.output.w, numbers.output.h);
		return true;
	}
	LogJson("{\"event\":\"%s\",\"why\":\"trial_%s\",\"errno\":%d,\"status\":%d,\"ms\":%.0f,\"limit_ms\":%d}", what, Name(t.end), t.err, t.status, t.waited_ms,
	        t.limit_ms);
	if (t.NoRoom()) RefuseForMemory();
	// One that is late gets the time to finish what it builds: HLX FSR 4 leaves out for good the shader set at which it was once killed (hlxSkipNote.h).
	*ends_ms = t.end == FrameEnd::Timeout ? static_cast<int>(kEndSec * 1e3) : kEndingMs;
	return false;
}

// A connection to a server of this kind, started here unless somebody else's is to be used. Empty: the log says why not.
OwnedFd Session::Reach(Attempt& a) {
	if (Of(a.kind).server == Server::Here) {
		OwnedFd socket(parts_.fsr31_start());
		if (!socket) a.Failed("fsr3_start", errno);
		return socket;
	}
	const bool  ours = !parts_.paths.external_socket;
	std::string at   = parts_.paths.external_socket.value_or("");
	if (ours) {
		a.helper_start = static_cast<int64_t>(std::time(nullptr));
		at             = StartHelper(parts_.paths, a.kind, Common::ChildLauncher::Environment(), &child_);
		if (at.empty()) return {};
		child_socket_ = at;
	}
	int     err    = 0;
	OwnedFd socket = ConnectToHelper(at, ours ? &child_ : nullptr, kConnectSec, &err, &a.end);
	if (a.end.known && EndedForMemory(a.end.status)) RefuseForMemory();
	if (!socket) a.Failed(a.end.known ? "exited" : err == ENAMETOOLONG ? "socket_path_too_long" : "connect_timeout", err);
	return socket;
}

// Leaves nothing of a start that failed; of the images there is nothing (SharedImages::Import, or TryConnect).
void Session::Abandon(const Attempt& a) {
	if (a.reached && ShortLately()) RefuseForMemory(); // (what is missing or cannot be started has nothing to do with memory)
	link_.reset();
	built_for_.store(0);
	if (Of(a.kind).server == Server::Here) (void)parts_.fsr31_join(kEndSec);
	NoteEnd(StopHelper(&child_, a.ends_ms), true);
}

// Keeps how the helper has ended: always when something had failed, else only when it did not end in order (exit code 0). When it was the kernel,
// for memory, the player is told so, if it is still about his choice.
void Session::NoteEnd(const HelperEnd& end, bool failed) {
	if (!end.known || (!failed && end.status == 0)) return;
	LogJson("{\"event\":\"hlx_ended\",\"exit_code\":%d,\"signal\":%d}", end.ExitCode(), end.Signal());
	if (EndedForMemory(end.status)) RefuseForMemory();
}

// ---- Another size ----

void Session::AskBuild(const FrameNumbers& numbers) {
	{
		std::lock_guard lock(mutex_);
		if (Step(machine_, Event::BuildAsked) != Act::CloseAdmission) return;
		to_build_ = numbers;
		build_asked_.store(MonoSec());
		phase_.store(machine_.phase, std::memory_order_release);
	}
	parts_.wake_worker();
}

void Session::BuildWhenServed(const std::function<ImageUse()>& use) {
	if (!Builds()) return;
	FrameNumbers numbers;
	bool         stop = false;
	{
		std::lock_guard lock(mutex_);
		if (!to_build_) return; // (a thread is at it)
		numbers = *to_build_;
		stop    = machine_.stop_asked;
	}
	const bool ready = use() != ImageUse::Frames && parts_.images.Idle();
	if (!ready && !stop && BuildsForSec() <= Memory::kMarkSec) return;
	{
		std::lock_guard lock(mutex_);
		to_build_.reset();
	}
	if (stop) {
		(void)Tell(Event::BuildDone); // (the stop follows, and waits for what is owed itself)
	} else if (!ready) {
		LogJson("{\"event\":\"hlx_build_failed\",\"why\":\"a lost end mark\"}");
		(void)Tell(Event::BuildFailed);
	} else {
		at_work_.store(true, std::memory_order_release);
		std::thread([this, numbers] { Build(numbers); }).detach();
	}
}

void Session::Build(const FrameNumbers& numbers) {
	int        ends_ms = 0; // (a stop gives it as long as it can take)
	const bool done    = TryOut(numbers, trial_ms_, "hlx_build_failed", &ends_ms);
	if (done) parts_.network_new();
	if (!done && ShortLately()) RefuseForMemory();
	at_work_.store(false, std::memory_order_release); // (before the word that lets the worker, and the frames, go on)
	(void)Tell(done ? Event::BuildDone : Event::BuildFailed);
}

// ---- Stop ----

void Session::StopWhenDrained(const std::function<ImageUse()>& use) {
	parts_.images.Reap();
	if (phase_.load(std::memory_order_acquire) != Phase::Draining) return;
	const ImageUse now = use();
	if (Now().no_room && !server_gone_) {
		// A server that has not answered the last frame answers none of the others. Without the connection each of them fails at once, and its gate opens: the
		// GPU's work does not stand behind gates while the server is made to end.
		if (ServedInARow() == 0) CloseServer();
		if (now != ImageUse::Frames && (link_ == nullptr || MonoSec() - LastUse() >= kHalfInSec)) EndServer();
	}
	if (now == ImageUse::Frames || now == ImageUse::Read || MonoSec() - LastUse() < (parts_.images.ProvesUse() ? kHalfInSec : kIdleSec)) return;
	(void)Tell(Event::Drained);
	Stop(now == ImageUse::Unknown && !parts_.images.ProvesUse());
}

void Session::CloseServer() { // (Kyty's own ends on it, and a helper begins to)
	if (!before_its_end_) before_its_end_ = Memory::ReadSystemMemory(false);
	link_.reset();
}

// The largest part of an upscaler's memory is its server's own, and it is wanted now. To end in order a helper would first have to read back what the kernel has
// taken from it, and every page of that is missing elsewhere; killed, it gives all back at once. Its network is built by now (TryOut says why that matters).
void Session::EndServer() {
	CloseServer();
	const double began = MonoSec();
	(void)parts_.fsr31_join(kEndSec);
	NoteEnd(StopHelper(&child_, 0), true);
	const auto after = Memory::ReadSystemMemory(false);
	server_gone_     = true;
	server_gave_     = CameBack(*before_its_end_, after);
	LogJson("{\"event\":\"hlx_server_gone\",\"ms\":%.0f,\"available_mib_before\":%ld,\"available_mib_after\":%ld}", Ms(began, MonoSec()),
	        before_its_end_->available, after.available);
}

void Session::Stop(bool keep_images) {
	const auto before    = Memory::ReadSystemMemory(false);
	const bool first     = std::exchange(server_gone_, false);
	const bool inline_up = Of(Now().kind).server == Server::Inline;
	bool       whole     = first || ((link_ != nullptr || inline_up) && ServedInARow() != 0); // (else its server has gone already, or was not whole)
	link_.reset(); // (the server ends on it)
	built_for_.store(0);
	if (keep_images) {
		parts_.images.Keep();
		whole = false;
	} else {
		whole = parts_.images.Drop() && whole;
	}
	parts_.images_gone();
	// Until it has gone, so that the next server never has to share the memory with it.
	const double began = MonoSec();
	(void)parts_.fsr31_join(kEndSec);
	NoteEnd(StopHelper(&child_, static_cast<int>(kEndSec * 1e3)), Now().failed != FailedAt::None);
	if (const std::string socket = std::exchange(child_socket_, {}); !socket.empty()) AwaitHelperGone(socket, began + kEndSec);
	const auto after = Memory::ReadSystemMemory(false);
	if (whole) parts_.memory_back(CameBack(before, after) + (first ? server_gave_ : 0), first);
	parts_.tier.Stopped();
	before_its_end_.reset();
	served_.store(0);
	(void)Tell(Event::StopDone);
	LogJson("{\"event\":\"hlx_stopped\",\"ms\":%.0f,\"available_mib_before\":%ld,\"available_mib_after\":%ld}", Ms(began, MonoSec()), before.available,
	        after.available);
}

} // namespace Picture::Upscale

#endif

// The running upscaler: starts its server, says who may use it, and stops it. One run at a time (sessionState.h).
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

#include "common/childLauncher.h"
#include "graphics/picture/base/base.h"
#include "graphics/picture/memory/systemMemory.h"
#include "graphics/picture/upscale/frame.h"
#include "graphics/picture/upscale/helperLink.h"
#include "graphics/picture/upscale/helperProcess.h"
#include "graphics/picture/upscale/imageLayout.h"
#include "graphics/picture/upscale/networkSize.h"
#include "graphics/picture/upscale/sessionState.h"
#include "graphics/picture/upscale/sharedImages.h"

namespace Picture::Upscale {

struct StartPlan {
	ImageLayout layout;
	// The creation flags of the network (WireLayout::flags). Asked once the server is there: the game may have shown more of its picture by then.
	std::function<uint32_t()> create_flags;
	bool                      pipelining = true; // the frames of this run may use what Pipelining turns on
	// What HelperLink::Trial is told: the game's frame that asked for the start, in the sizes that its first one will have. HLX DLSS builds its network for these.
	FrameNumbers              trial;
	int                       trial_ms = HelperLink::kTrialMs; // (a test has less time)
};

// What the GPU may still do with the shared images once no further frame is let in.
enum class ImageUse : uint8_t {
	Frames,  // a frame is owed
	Read,    // none is, but a picture is still read
	None,
	Unknown, // nothing is waited for any more, but it is not known whether work that was given up gets to them after all: the images may say so in the end
};

// One for the process. It is never destroyed: its threads run until the process has gone.
class Session {
public:
	struct Parts {
		const HelperPaths& paths;
		TierNote&          tier;
		SharedImages&      images;
		// The FSR 3.1 server in this process: Kyty's end of its socket, or -1; and, once that is closed, the wait for its end.
		std::function<int()>               fsr31_start;
		std::function<bool(double seconds)> fsr31_join;
		// The network knows nothing of the game's frames any more: it was built again.
		std::function<void()> network_new;
		// The shared images of the run are no longer there.
		std::function<void()> images_gone;
		// A run has ended whole, one that has served frames or one that was ended for lack of memory: this much came back by that, what of its server had been
		// swapped out included. `short_of_memory`: the latter; the game may have taken some of it in the same moment.
		std::function<void(long mib, bool short_of_memory)> memory_back;
		// There is something to stop: the frame worker, which does it, must run.
		std::function<void()> wake_worker;
		// Whether somebody looks for room for a run that ended for lack of memory (RoomAgain). If not it has failed as any other (Machine::waits).
		bool looks_for_room = true;
	};
	Session(const Parts& parts, const Pipelining& pipelining): parts_(parts), pipelining_(pipelining), machine_ {.waits = parts.looks_for_room} {}

	// ---- Any thread ----
	// Whether a frame may be given to it.
	[[nodiscard]] bool Running() const { return phase_.load(std::memory_order_acquire) == Phase::Running; }
	[[nodiscard]] bool Off() const { return phase_.load(std::memory_order_acquire) == Phase::Off; } // a frame may start one
	[[nodiscard]] bool ImagesThere() const { // the start has laid them out, and no stop has begun to free them
		const Phase phase = phase_.load(std::memory_order_acquire);
		return phase == Phase::Running || phase == Phase::Building || phase == Phase::Draining;
	}
	// What its network is for, which has to be built again for a frame of any other size (AskBuild). Nothing: it takes every size.
	[[nodiscard]] std::optional<NetworkSize> BuiltFor() const {
		const uint64_t built = built_for_.load(std::memory_order_acquire);
		return built != 0 ? std::optional(NetworkSize::Of(built)) : std::nullopt;
	}
	[[nodiscard]] bool   Builds() const { return phase_.load(std::memory_order_acquire) == Phase::Building; }
	[[nodiscard]] double BuildsForSec() const { return Builds() ? MonoSec() - build_asked_.load() : 0; }
	// For the other questions of sessionState.h.
	[[nodiscard]] Machine Now() const;
	// Twice the GPU has not let go of a stopped run's images: no upscaler starts any more until Kyty does.
	[[nodiscard]] bool GpuStuckTwice() const { return parts_.images.Full(); }
	struct Runs {
		uint32_t    on = Wire::kRunsUnknown; // Wire::Runs
		std::string why;                     // when that is not what was asked for
	};
	[[nodiscard]] Runs RunsOn() const;
	// Frames in a row that this run has served, from its last failure or ForgetServed on.
	[[nodiscard]] uint32_t ServedInARow() const { return served_.load(); }
	void                   ForgetServed() { served_.store(0); }

	// The choice, or a size the images were laid out for, has changed.
	void AskStop();
	// The system has too little memory left for `run` (Machine::generation): it is over, and its server goes at once, before the images. False: that run is over
	// already, or has not begun.
	bool GiveWay(uint32_t run);
	// The system has less than the margin at this moment (Memory::Pressure::BelowMargin). What fails within a second of it fails for lack of memory: a server that
	// has just died has given its memory back already, so what there is then says nothing.
	void NoteShort() { short_at_.store(MonoSec()); }
	// There is room again for what `run` has lost, or was refused: a frame may start the next one. False: that is over, by another choice.
	bool RoomAgain(uint32_t run);
	// The player has made another choice, and it is stored: a failure of the former one no longer counts.
	void NewAttempt();
	// GPU work of this moment uses the shared images. A stop waits for a while from the last such moment.
	void                 NoteUse() { last_use_.store(MonoSec()); }
	[[nodiscard]] double LastUse() const { return last_use_.load(); }

	// ---- The thread that translates ----
	// Starts the upscaler that `chosen` names: `work` runs on a thread of its own and answers whether all went well. Never waits. False:
	// something runs already, the last try has failed, or this one does at once (GpuStuckTwice). `chosen` is asked again once the start is on
	// its way: another choice, stored just before that, found nothing to stop, so the stop is asked for here.
	bool Start(const std::function<Kind()>& chosen, std::function<bool()> work);
	// No frame is let in any more until the network has been built for the size of `numbers`, those of a frame that came in it; under the lock under which frames are
	// let in. Never waits. Nothing when it does not run.
	void AskBuild(const FrameNumbers& numbers);

	// ---- Within that work ----
	// Starts the server, sends it the layout, maps its images and lets it make a trial over them. Nothing: that failed; the log says why, and nothing is
	// left of it.
	std::optional<SharedImages::Textures> Connect(const StartPlan& plan);
	// Tracks an inline native upscaler (QSSR) in this session without a socket server or imported DMA-BUFs.
	bool                                  ConnectInline(uint64_t bytes, std::function<void()> on_free);
	void                                  RefuseForMemory(); // there is too little memory for it

	// ---- The frame worker ----
	[[nodiscard]] HelperLink* Link(); // null: there is no server
	[[nodiscard]] int         OutputFile() const { return parts_.images.OutputFile(); }
	void                      FrameOk();
	// No frame is let in any more, and the server goes. During a stop: that goes on. `no_room`: it was for lack of memory.
	void                      FrameFailed(bool no_room = false); // (or so NoteShort says)
	// Between two frames: stops what is to be stopped, once `use` says that no frame uses the images, and the last use is a while ago: a second, or, where the
	// images wait for proof themselves, long enough for a frame whose first passes were left out to come whole. `use` is asked after admission has been closed; it
	// takes the lock under which a frame is let in and registered, so that it sees every one. With Unknown the server goes all the same, and the images as soon as
	// they are proven to be unused (SharedImages::Drop); where they prove nothing they stay for good.
	// Takes seconds when the server does not end by itself; for lack of memory it gets no time for that, and goes as soon as no frame is owed to it, nor half in.
	void StopWhenDrained(const std::function<ImageUse()>& use);
	// Likewise: builds what AskBuild has asked for, on a thread of its own, once no frame is owed and the GPU is through the images of the last one, into which the
	// server draws then. Should that not come about for so long that an end mark must be lost, the run is over.
	void BuildWhenServed(const std::function<ImageUse()>& use);

private:
	struct Attempt;
	std::optional<SharedImages::Textures> TryConnect(const StartPlan& plan, Attempt& a);
	bool                                  TryOut(const FrameNumbers& numbers, int limit_ms, const char* what, int* ends_ms);
	void                                  Build(const FrameNumbers& numbers);
	OwnedFd                               Reach(Attempt& a);
	void                                  Abandon(const Attempt& a);
	void                                  CloseServer();
	void                                  EndServer();
	void                                  Stop(bool keep_images);
	void                                  NoteEnd(const HelperEnd& end, bool failed);
	[[nodiscard]] bool                    ShortLately() const { return MonoSec() - short_at_.load() <= kShortSec; }
	Act                                   Tell(Event event, Kind kind = Kind::Game, std::optional<uint32_t> run = std::nullopt); // the present run

	static constexpr double kShortSec = 1.0; // the longest wait for a frame, 0.5 s, and from one look at the memory to the next, 0.25 s

	const Parts      parts_;
	const Pipelining pipelining_;

	mutable std::mutex mutex_; // for machine_ and runs_
	Machine            machine_;
	Runs               runs_;
	std::atomic<Phase> phase_ {Phase::Off}; // machine_'s, for those who ask at each command. What a phase promises is there before it is set.

	std::optional<FrameNumbers> to_build_;     // under mutex_: asked for, and not begun
	std::atomic<bool>           at_work_ {false}; // a thread builds, and link_ is its own
	std::atomic<uint64_t>       built_for_ {0};   // NetworkSize::Packed; 0: every size
	std::atomic<double>         build_asked_ {0.0};
	int                         trial_ms_ = HelperLink::kTrialMs; // the start's

	std::atomic<uint32_t> served_ {0};
	std::atomic<double>   last_use_ {0.0};
	std::atomic<double>   short_at_ {-1e9}; // MonoSec()

	// The start's thread has these while Starting, the worker from then on, but for link_ while at_work_.
	std::unique_ptr<HelperLink>  link_;
	bool                         server_gone_ = false; // before the images, for lack of memory
	std::optional<Memory::SystemMemory> before_its_end_; // what there was when the server was told to go so
	long                         server_gave_ = 0;       // MiB, by its end
	Common::ChildLauncher::Child child_; // the helper, when this Kyty started it
	std::string                  child_socket_; // and where it listens; empty: none was started since the last stop
};

} // namespace Picture::Upscale

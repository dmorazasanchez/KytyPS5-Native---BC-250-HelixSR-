// The game's frames into commands: a pass or a packet that asks for upscaling is found and read, it is decided who writes the picture, and the work is put
// into the game's commands. One class in seven files, one for each way a game asks: frames.cpp (claim, decide, insert), fsr3Capture.cpp, taaRoute.cpp,
// pssrRoute.cpp, compositeRoute.cpp (the last pass), scanHooks.cpp for command buffers that run as the game wrote them, and takeBack.cpp for translations that
// are thrown away.
//
// The frames' lock, mutex_, guards the frames that wait, their numbers, and the adapters without a lock of their own (Handover, RenderSizeFollower,
// OutputSlots, Fsr3Images, Misfits, GuideCopy, a frame's tables). RECORD has it for each boundary, from the question whether the upscaler takes the frame
// until the frame is owed; the game's threads in CaptureHost, MARK in OutputPassed, the frame worker once a turn to ask what is owed (InFlight).
// It is held for emitting words and for bookkeeping: under it nobody touches a file or waits, but for the reads of a last pass's inputs, which give up after
// some 1.5 ms (Gpu::TryRead). A line of the log that is made under it, here or in whatever is called, is written after it (QuietLock). What takes long
// goes to a thread that is made under it: the upscaler's start, what follows the check of the first frames, the way back of the game's memory.
// Out of the picture path, and to HudPicture, go only these calls under it, each of which stores or reads a few words: of Run::Emulator picture_made,
// pssr_session, pro_mode and mako_variant, and HudPicture::CopyUpscaled and LastPassShows. The golden test ends at most others, and at a line written under the lock.
// It is taken before the locks of Session, FrameWorker, LentMemory, RoleImages and the adapters, never after one of them. Nothing outside this class can
// take it.
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "graphics/picture/adapters/capturedFrame.h"
#include "graphics/picture/adapters/composite/effectsPass.h"
#include "graphics/picture/adapters/composite/handover.h"
#include "graphics/picture/adapters/composite/lastPassDraw.h"
#include "graphics/picture/adapters/composite/otherPass.h"
#include "graphics/picture/adapters/composite/renderSize.h"
#include "graphics/picture/adapters/frameCommands.h"
#include "graphics/picture/adapters/frameFit.h"
#include "graphics/picture/adapters/fsr3Job.h"
#include "graphics/picture/adapters/fsr3Memory.h"
#include "graphics/picture/adapters/missedFrames.h"
#include "graphics/picture/adapters/passFilter.h"
#include "graphics/picture/adapters/pssr/outputSlots.h"
#include "graphics/picture/adapters/pssr/packetRoute.h"
#include "graphics/picture/adapters/pssr/scenePass.h"
#include "graphics/picture/adapters/taa/adapter.h"
#include "graphics/picture/adapters/taa/keepTaa.h"
#include "graphics/picture/adapters/taa/run.h"
#include "graphics/picture/adapters/writerChoice.h"
#include "graphics/picture/base/base.h"
#include "graphics/picture/base/ownedFd.h"
#include "graphics/picture/control/settings.h"
#include "graphics/picture/control/turns.h"
#include "graphics/picture/framegen/stage.h"
#include "graphics/picture/run/answers.h"
#include "graphics/picture/run/choices.h"
#include "graphics/picture/run/dump.h"
#include "graphics/picture/run/emulator.h"
#include "graphics/picture/run/guides.h"
#include "graphics/picture/run/hudPicture.h"
#include "graphics/picture/run/idleTime.h"
#include "graphics/picture/run/inFlight.h"
#include "graphics/picture/run/late.h"
#include "graphics/picture/run/ownPage.h"
#include "graphics/picture/run/title.h"
#include "graphics/picture/run/upscaler.h"
#include "graphics/picture/run/written.h"
#include "graphics/picture/titles/drsWatch.h"
#include "graphics/picture/titles/resolutionTable.h"

namespace Picture::Run {

class Frames {
public:
	// `first_packet`: told on RECORD when the upscaler has taken its first PSSR packet.
	Frames(Title& title, Choices& choices, OwnPage& page, Guides& guides, HudPicture& hud, Upscaler& upscaler, const Emulator& emulator,
	       std::function<void()> first_packet);
	Frames(const Frames&)            = delete;
	Frames& operator=(const Frames&) = delete;

	// Before the first translated stream, for what RECORD must not do: the memory for the work at a packet, the ledger's stamp, the calibration's file.
	void Prepare();

	// ---- RECORD: work goes into the game's commands ----
	// Each says true when `out` holds some. What the arguments are is said in record.h. `written`: where it notes what it has done, for TakeBack.
	bool TakeBoundary(uint64_t packet, uint64_t shader, bool compute_ring, Boundary* out, WrittenNow written);
	bool TakeRasterBoundary(uint64_t packet, uint64_t ps, const uint32_t* ud, uint32_t have, uint64_t output, uint64_t history, Size size, Boundary* out,
	                        WrittenNow written);
	bool TakeComposite(uint64_t packet, uint64_t ps, const uint32_t* ud, uint32_t have, Boundary* out, uint64_t* replacement_ud, WrittenNow written);
	// Whether that draw is given another table: its address, for the pair of registers that the profile names.
	bool TakeEffectsPass(uint64_t ps, const uint32_t* ud, uint32_t have, EffectsDraw* out, WrittenNow written);
	bool TakePacket(uint64_t packet, const uint32_t* body, uint32_t count, const Adapters::Pssr::Place& place, Boundary* out, WrittenNow written);
	bool SkipDispatch(uint64_t packet, WrittenNow written);
	// takeBack.cpp: these commands never go to the GPU; and the buffer they were of is through.
	void TakeBack(Written& written);
	void BufferEnds();

	// ---- RECORD: what is only looked at ----
	[[nodiscard]] bool TaaWanted() const { return title_.Profile().taa && !title_.PssrSession(); } // (the PSSR packets are the route: no TAA work is armed)
	void               TaaDispatch(const Adapters::Taa::Pass& pass, WrittenNow written);
	void               TaaIndirect(uint64_t shader, bool compute_ring);
	bool               IsDrawnTaa(uint64_t shader);  // a TAA that is a draw
	bool               ReadsDrawnTaa(uint64_t shader); // the pass that reads its result
	void               TaaDraw(uint64_t shader, const uint32_t* ud, uint32_t have, uint64_t output);
	void               MayKeepTaa(uint64_t shader, bool dispatch); // Taa::KeepTaa::Saw
	[[nodiscard]] bool DepthTargetWanted() const { return title_.Profile().taa && title_.Profile().taa->images.depth_from_target; }
	void               DepthTarget(uint64_t base, Size size, uint32_t z_info);
	void               PacketDispatch(uint64_t shader, uint64_t table); // it may be the pass with the scene's projection (Pssr::SceneProjection)
	// The ledger's question which dispatches begin an upscale call.
	[[nodiscard]] UpscaleCalls CallsBy();
	bool                       BeginsCall(uint64_t shader);
	uint32_t                   CallPackets(uint64_t* packets, uint32_t room);
	[[nodiscard]] uint32_t     CallCount() const { return calls_.load(std::memory_order_acquire); } // CallPackets may answer something else when it changes

	// ---- RECORD: a command buffer that is only scanned ----
	uint32_t Hooks(); // kPtHook..., all but the display's
	void     DepthNote(bool dispatch, uint64_t shader, const uint32_t* context, const uint32_t* sh);
	uint32_t HookOf(uint64_t shader); // kPtShader...
	bool     WaitsFor(uint64_t packet);

	// ---- The game's threads ----
	void CaptureHost(uint64_t pc, uint64_t host_frame, uint64_t packet);

	// ---- MARK ----
	void InputsPassed(uint64_t id, bool reached) { flight_.Worker().InputsDone(id, reached); }
	void OutputPassed(uint64_t id, bool reached);
	[[nodiscard]] bool StartsEarly() const;
	[[nodiscard]] bool Gated(uint64_t id) const;
	void               Submitted(uint64_t id, OwnedFd fence);
	void               FlipPassed();

	// ---- Where the GPU writes ----
	uint64_t               StallStampAt(uint64_t id, unsigned which) const;

	// ---- Any thread ----
	void                                        StartWorker() { flight_.Worker().Start(); }
	[[nodiscard]] FrameGen::Stage::Facts        StageFacts(); // what frame generation is told of the upscaler and the frames
	[[nodiscard]] const Adapters::Pssr::PacketRoute& Packets() const { return packets_; }
	[[nodiscard]] Size                          RefusedSize() const { return render_size_.RefusedSize(); } // Composite::RenderSizeFollower
	void                                        EndRefusals() { render_size_.EndRefusals(); }
	[[nodiscard]] bool                          Misfit() const { return misfits_.Lasting(); }
	[[nodiscard]] IdleTime::Answer              Idle() const; // of the upscaler. Not on the way of the packets, which tell themselves (Packets)
	[[nodiscard]] bool                          JitterRefused() { return Taa().JitterRefused(); } // for so long that the player is told

private:
	using Frame    = Adapters::CapturedFrame;
	using FramePtr = std::shared_ptr<Frame>;

	// frames.cpp
	template <class F>
	auto Locked(F f) { // for one question; the frame worker's too, which asks from outside a member and holds no lock of its own then
		const QuietLock lock(mutex_);
		return f();
	}
	bool                               OurTurn(); // KYTY_NATIVE_UPSCALER_AB
	[[nodiscard]] Adapters::AdmissionFacts AdmissionNow() const;
	[[nodiscard]] Adapters::AdmissionFacts Unchecked() const; // of a frame that needs no check: a packet, a test mode
	void                               NoteMissed(Size render, Size output);
	[[nodiscard]] Adapters::FitRules   RulesFor(const Frame& s) const;
	[[nodiscard]] Adapters::FrameFit   FitOf(Frame& s) const;
	bool                               FitsRunning(Frame& s);
	[[nodiscard]] bool                 DropsPasses() const;
	bool                               Decide(Frame& s);
	bool                               Takes(Frame& s, Control::Mode mode);
	bool                               InsertStandIn(const FramePtr& s, const Adapters::WriterChoice& choice, Adapters::FrameTables& at, Boundary* out);
	bool                               InsertGuidesOnly(const FramePtr& s, Boundary* out);
	[[nodiscard]] Adapters::SceneFilter FilterOf(const Frame& s) const;
	[[nodiscard]] Adapters::InputPlan  InputsOf(const Frame& s) const;
	[[nodiscard]] Adapters::OutputWay  OutputOf(const Frame& s, const Adapters::FrameFit& fit) const;
	void                               InsertUpscaling(const FramePtr& s, const Adapters::WriterChoice& choice, const Adapters::FrameFit& fit, Adapters::FrameTables& at, Boundary* out);
	Emulator::QssrFrame                BuildQssrFrame(const Frame& s, const Adapters::UpscalerImages& imgs, bool compute_ring) const;
	void                               InsertInline(const FramePtr& s, const Adapters::WriterChoice& choice, const Adapters::FrameFit& fit, Adapters::FrameTables& at, Boundary* out);
	void                               InsertTestMode(const FramePtr& s, Control::Mode mode, Adapters::FrameTables& at, Boundary* out);
	bool                               Insert(const FramePtr& s, bool compute_ring, bool reader, Boundary* out);
	void                               Queue(FramePtr s);
	void                               FramesWait() { // after each change of the three
		waits_.store(!pending_.empty() || consumer_taa_ != nullptr || !strays_.empty(), std::memory_order_release);
	}
	FramePtr                           Claim(uint64_t packet, uint64_t shader, WrittenNow written);
	bool                               Take(uint64_t packet, uint64_t shader, bool compute_ring, bool reader, Boundary* out, WrittenNow written);
	void                               FollowRenderSize(Size render, bool whole);
	bool                               OtherLastPass();
	bool                               LastPassCanTake(const Frame& s);
	Adapters::Composite::Copies        EarlyCopies(const Frame& s, const Adapters::FrameTables& at, Boundary* out);
	std::optional<bool>                HandOver(const std::shared_ptr<const Frame>& taa, bool compute_ring, Boundary* out, WrittenNow written);
	bool                               InsertGuidesAtTaa(const FramePtr& s, bool compute_ring, Boundary* out, WrittenNow written);
	[[nodiscard]] bool                 InputUnusable(); // no frame of this game's, or of this scene's, can be read
	[[nodiscard]] bool                 UpscalerAhead(const Upscale::Machine& run); // its start is ahead or under way: frame generation waits
	// fsr3Capture.cpp
	void CheckCode();
	void FollowGameSize();
	int  BestSizeFound(const Titles::ResolutionTable::Best& best);
	struct ReadJob;
	void        TakeJob(const ReadJob& job);
	[[nodiscard]] bool NotesWorkingMemory() const;
	void        NoteWorkingMemory(const std::vector<Adapters::Fsr3::Bound>& images, bool every);
	void        LogImagesOnce(uint32_t pass, const std::vector<Adapters::Fsr3::Bound>& images);
	std::string Differs(const ReadJob& job, Frame& s) const;
	void        TakeRefusedJob(const ReadJob& job, Frame& s);
	void        NoteStray(uint64_t packet);
	void        ForgetOldStrays();
	bool        IsStray(uint64_t packet, WrittenNow written); // it is, and is taken from the list
	// taaRoute.cpp
	Adapters::Taa::Adapter&      Taa();
	Adapters::Taa::KeepTaa&      KeepTaa();
	void                         FirstTaaRun();
	Adapters::Taa::Adapter::Route TaaRoute() const;
	void                         TakeRun(const Adapters::Taa::Run& run, Frame s, WrittenNow written);
	void                         TakeConverted(const Adapters::Taa::Pass& pass, const Adapters::Resource& image);
	void                         NoteRun(Size render, bool captured, WrittenNow written);
	// pssrRoute.cpp
	bool                         LiveFovWanted();
	Adapters::Pssr::Reason       PacketsClosed() const;
	FramePtr                     FrameOfPacket(const Adapters::Pssr::Arrival& p, uint64_t packet, uint64_t id);
	Adapters::Pssr::Reason       UpscalePacket(const Adapters::Pssr::Arrival& p, const FramePtr& s, Boundary* out);
	void                         InsertPacketGuides(const Adapters::Pssr::Arrival& p, const FramePtr& s, Adapters::FrameTables& at, Boundary* out);
	// compositeRoute.cpp
	void     NoteLastPass(Adapters::Composite::LastPass pass);
	void     NoteStrictFrame(const Frame& s) const;
	void     NoteEffectsPass();
	bool     TakeLastPass(const Adapters::Taa::Pass& draw, Adapters::Composite::LastPass pass, Boundary* out, uint64_t* replacement_ud, WrittenNow written);
	// takeBack.cpp
	class LastPassChange {
	public:
		LastPassChange(Frames& frames, WrittenNow written);
		~LastPassChange();
		LastPassChange(const LastPassChange&)            = delete;
		LastPassChange& operator=(const LastPassChange&) = delete;

	private:
		Frames&          frames_;
		const WrittenNow written_;
	};
	bool CapturedBefore(uint64_t packet, WrittenNow written);
	void TakeBack(Written::Taken& taken);

	Title&                      title_;
	Choices&                    choices_;
	OwnPage&                    page_;
	Guides&                     guides_;
	HudPicture&                 hud_;
	Upscaler&                   upscaler_;
	const Emulator&             emulator_;
	const std::function<void()> first_packet_;

	Adapters::Pssr::PacketRoute             packets_;
	Adapters::Composite::RenderSizeFollower render_size_;
	Adapters::Composite::Handover           handover_;
	Adapters::Composite::OtherPass          other_pass_;
	std::atomic<bool>                       no_last_pass_ {false}; // OtherPass::Missing, for other threads
	Adapters::Composite::LastPassShaders    last_pass_shaders_;
	Adapters::Composite::LastPassReader     last_pass_reader_;
	Adapters::Composite::EffectsPassShader  effects_pass_;
	Adapters::Misfits                       misfits_; // the frames the running upscaler could not take
	Adapters::MissedFrames                  missed_;  // those that it did not get, whoever wanted that
	IdleTime                                idle_;
	bool                                    history_ends_ = false; // frames that the upscaler was to get were thrown away for good
	std::vector<uint64_t>                   withdrawn_;            // or may be: until the buffer is through
	std::atomic<bool>                       taken_back_ {false};   // something waits for another translation of its buffer

	std::mutex                   mutex_;
	std::map<uint64_t, Frame>    building_; // a game's FSR 3 whose jobs come one by one, by its description
	std::deque<FramePtr>         pending_;  // until the pass comes that their work goes before
	std::deque<Stray>            strays_;   // jobs of the game's FSR 3 that belong to no frame: they too must not run without its memory
	Adapters::Pssr::OutputSlots  packet_outputs_;
	uint64_t                     sequence_ = 0;          // the last frame's id
	InFlight                     flight_;
	Adapters::Fsr3Images         fsr3_images_;           // what is known of its memory, until Upscaler::GameMemory is located
	FramePtr                     consumer_taa_;          // the last TAA run, until its converter comes
	std::atomic<bool>            waits_ {false};         // whether pending_, strays_ or consumer_taa_ holds one: asked at every dispatch, and there is one at a few of them
	// Of the TAA runs that a last pass will show. A count apart, for frame generation begins anew when the number of a frame does not follow the last one's;
	// their tables are in sets of their own (FrameTables).
	uint64_t                     deferred_sequence_ = 0;
	std::atomic<bool>            packets_ready_ {false}; // the control page is there
	std::atomic<uint32_t>        calls_ {0};

	// Made from the title's profile
	Late<Adapters::Taa::Adapter>          taa_;
	Late<Adapters::Taa::KeepTaa>          keep_taa_;
	Late<Adapters::Pssr::SceneProjection> scene_projection_;
	Late<const bool>                      live_fov_, hooks_shaders_;
	Late<Adapters::PassFilter>            filter_;

	std::once_flag         code_checked_, taa_seen_;
	Control::Turns         turns_; // under mutex_
	DumpTurns              dumps_; // likewise
	Titles::DrsDiagnostics drs_;   // the game's thread alone
	uint32_t               logged_jobs_ = 0; // under mutex_: KYTY_NATIVE_UPSCALER_FSR3_RESOURCES, a bit a pass

	struct Told { // log lines that could come with every frame
		FirstFew              filter {1}, render_size {3}, early_copies {2}, glints {1}, variant {2}, last_pass {3}, last_pass_missing {3}, no_stand_in {1}, taken_back {8}, effects {2}, effects_refused {4};
		std::atomic<uint64_t> stand_ins {0};
		std::atomic<unsigned> replaced_draws {0}, guides_alone {0}, effects_missed {0};
	};
	Told told_;
};

} // namespace Picture::Run

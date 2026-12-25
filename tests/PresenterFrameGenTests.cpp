// Frame generation in the presenter, driven by a scripted display: a fixed refresh rate or VRR, games of several rates, stalls, changes of the
// player's mind, grants that end. The cases that once went wrong are named below. How even the pictures are: PresenterPaceTests.cpp.
#include "graphics/picture/control/makoVariant.h"
#include "presenterWorld.h"

namespace MakoVariant = Picture::Control::MakoVariant;

namespace {
constexpr PaceSettings kUnpaced {.mode = PaceMode::Off};
void PlayVrr(Side& side, const std::function<double(int)>& interval, int frames, double display_hz = 120) { // (no cap but the display's)
	Game game {.interval = interval, .frames = frames, .rate = -1};
	PlayVrr(side, game, 60, static_cast<uint32_t>(display_hz));
}
void PlayFixed(Side& side, double interval, int frames, uint32_t hz) {
	Game game {.interval = [interval](int) { return interval; }, .frames = frames};
	PlayFixed(side, game, {.vblank_hz = hz, .display_hz = hz});
}
// ---- Whatever happens: every frame of the game is shown once, in order, or was given up; nothing is lost, kept or freed twice ----
// `latency`: of each submission, in seconds; below 0: any, up to a few milliseconds.
void AnyDisplay(int seed, double latency = -1) {
	Begin("AnyDisplay", seed, kChoices[static_cast<size_t>(seed) % std::size(kChoices)]);
	g.latency = latency;
	Side         side({.mode = seed % 7 == 0 ? PaceMode::Off : PaceMode::Midway});
	bool         vrr       = g.Chance(50);
	const int    refreshes = 1 + seed % 3 % 2; // of the display, a vblank
	const double refresh  = 1.0 / std::array {60, 90, 120}[g.random() % 3];
	const double interval = 1.0 / std::array {60, 47, 30, 29, 24, 12}[g.random() % 6];
	const int    rare     = std::array {0, 1, 4}[g.random() % 3]; // percent
	g.refuse              = std::array {0, 5, 100}[g.random() % 3];
	std::deque<Frame*> flips;
	double             next_vblank = g.now + refresh, next_frame = g.now;
	const auto         flip = [&] {
		if (flips.empty()) return;
		side.Flip(*flips.front());
		flips.pop_front();
	};
	for (int step = 0; step < 1500; step++) {
		if (g.Chance(rare)) g.Allow(kChoices[g.random() % std::size(kChoices)]);
		if (g.Chance(rare)) g.now += 0.3; // a stall
		if (g.Chance(rare)) g.ready = !g.ready;
		if (g.Chance(rare)) side.Clear();
		if (g.Chance(rare)) vrr = !vrr; // the display begins to follow the pictures, or stops
		for (; g.now >= next_frame; next_frame = std::max(next_frame + interval, g.now - interval)) {
			if (flips.size() < 2) flips.push_back(&side.NewFrame());
		}
		if (vrr) {
			const double in = side.framegen.PendingIn(1.0 / 120);
			if (in <= 0) {
				(void)side.framegen.ShowPending();
				continue;
			}
			if (g.now >= next_vblank || (!flips.empty() && !side.framegen.Dynamic())) {
				next_vblank = g.now + refresh;
				flip();
				(void)side.framegen.Vblank();
			}
			g.now += std::min({in, std::max(next_vblank - g.now, 1e-4), std::max(next_frame - g.now, 1e-4)});
		} else {
			g.now       = std::max(g.now, next_vblank);
			next_vblank = std::max(next_vblank + refresh, g.now);
			if (!side.framegen.Tick({.refreshes = static_cast<double>(refreshes)})) {
				const bool flips_now = !flips.empty();
				flip();
				if (!side.framegen.Vblank() && !flips_now) (void)side.framegen.ShowPending();
			}
			while (g.now < next_vblank && refreshes > 1) { // pictures between two ticks
				g.now += std::max(std::min(side.framegen.SlotIn(), next_vblank - g.now), 0.0001);
				(void)side.framegen.ShowPending();
			}
		}
	}
	CHECK(g.frames.size() <= 10); // (four that wait or are queued at the dynamic cadence, two flips, the one on screen, what is being made)
	CHECK(g.back == 0); // no picture shows an older moment of the game than the one before
	CHECK(!g.shown.empty() && std::is_sorted(g.shown.begin(), g.shown.end()));
	if (rare == 0 && g.refuse == 0 && g.grant.choice.maker != Maker::None && interval > 1.5 * refresh) CHECK(g.shown_generated > 0);
	// The end: off, and one more frame.
	g.Allow({});
	for (Frame* f: flips) Pool().Release(f);
	side.Flip(side.NewFrame());
	for (int i = 0; i < 12 && !vrr; i++) { // (behind those that still wait for their refresh)
		g.now += refresh;
		if (!side.framegen.Tick({.refreshes = static_cast<double>(refreshes)})) (void)side.framegen.ShowPending();
	}
	CHECK(g.generators == 0 && !g.held && !side.framegen.HoldsReal());
	side.Clear();
	CHECK(g.free.size() == g.frames.size());
}

// ---- A loaded GPU: pictures at the dynamic cadence wait for several vblanks. One of the game's frames waits, a generated picture behind it, and the
// generator stops making them (its program is not ready, the memory for one is gone): the same frame would be due once more. Then all is given back. ----
void FrameThatIsDueAgain() {
	int again = 0;
	for (const Maker maker: {Maker::Fsr3, Maker::Mako, Maker::NativeMotion}) {
		for (int stop = 420; stop < 440; stop++) {
			for (const int more: {1, 2, 3, 4, 5, 6}) {
				Begin("FrameThatIsDueAgain", stop, {maker, true});
				g.latency = 0.09;
				Side side;
				for (int vblank = 0; vblank < stop + more; vblank++) { // on 60 vblanks 60 frames a second less one now and then, so that a picture is seen done, then 12
					g.now += 1.0 / 60;
					if (vblank >= stop) maker == Maker::Mako ? void(g.ready = false) : void(g.no_output = true);
					while (side.framegen.PendingIn(1.0 / 60) <= 0) (void)side.framegen.ShowPending();
					if (vblank < 360 ? vblank % 12 != 0 : vblank % 5 == 0) side.Flip(side.NewFrame());
					const uint64_t shown = g.pictures;
					(void)side.framegen.Vblank();
					again += vblank >= stop && g.pictures == shown ? 1 : 0;
				}
				side.Clear(); // (a frame that is given back twice ends the emulator: FramePool::Release)
				CHECK(g.free.size() == g.frames.size());
			}
		}
	}
	CHECK(again > 0);
}

// ---- A loaded GPU at the dynamic cadence, with a picture every vblank: each takes longer than one, and they are held back until they are done ----
void HeldBackUntilDone() {
	for (const bool vrr: {true, false}) {
		for (int step = 0; step < 16; step++) { // (where between two vblanks the game's frames come: with some every single picture is a generated one)
			Begin("HeldBackUntilDone", step, {Maker::Fsr3, true});
			g.latency = vrr ? 0.025 : 0.04;
			Side side;
			Game game {.interval = [step](int i) { return i == 0 ? 0.001 * step : 1 / 30.0; }, .frames = 120};
			vrr ? PlayVrr(side, game, 60, 60) : PlayFixed(side, game, {.vblank_hz = 60, .display_hz = 60});
			side.Clear();
			int all = 0, done = 0;
			for (const World::Handed& h: g.handed) {
				if (!h.generated || h.at < g.handed.front().at + 2) continue;
				all++;
				done += h.ready < h.at + (vrr ? 0.0006 : 0.0125) ? 1 : 0; // (at a fixed rate: by the next vblank of the display, 12.5 ms later)
			}
			if (std::getenv("TABLE") != nullptr) std::printf("held back, %s %2d: %d of %d done\n", vrr ? "VRR" : "fixed", step, done, all);
			CHECK(all > 50 && done > 0.95 * all);
		}
	}
}

// ---- VRR comes on while pictures wait for refreshes, and a flip is there at once: they are older than its own ----
void VrrComesOnWhileSomeWait() {
	int waited = 0;
	for (const Maker maker: {Maker::Fsr3, Maker::Mako, Maker::NativeMotion}) {
		for (const double fps: {31.0, 26.0, 40.0, 47.0}) {
			for (int step = 0; step < 24; step++) {
				Begin("VrrComesOnWhileSomeWait", step, {maker});
				g.latency = 0.005 + 0.001 * step;
				Side side;
				Game game {.interval = [fps](int) { return 1 / fps; }, .frames = 40 + step};
				PlayFixed(side, game, {.vblank_hz = 60, .display_hz = 120});
				waited += side.framegen.HoldsReal() ? 1 : 0;
				(void)side.framegen.PendingIn(1.0 / 120);
				for (int i = 0; i < 4; i++) {
					side.Flip(side.NewFrame());
					while (side.framegen.PendingIn(1.0 / 120) <= 0) (void)side.framegen.ShowPending();
					g.now += 0.012;
					while (side.framegen.PendingIn(1.0 / 120) <= 0) (void)side.framegen.ShowPending();
				}
				CHECK(g.back == 0);
				side.Clear();
				CHECK(g.free.size() == g.frames.size());
			}
		}
	}
	CHECK(waited > 20);
}

// ---- A real frame that is given up takes its time with it ----
void GivenUpFrameTakesItsTime() {
	Begin("GivenUpFrameTakesItsTime", 0, {Maker::Mako});
	Side side({.lead = false});
	(void)side.framegen.PendingIn(0); // (VRR)
	g.latency = 0.006;
	for (int i = 0; i < 6; i++) {
		g.now += 0.01;
		(void)side.framegen.PendingIn(0);
		g.now += 0.02;
		side.Flip(side.NewFrame());
	}
	CHECK(side.framegen.HoldsReal() && side.framegen.PendingIn(0) < 1); // paced
	side.Clear();
	CHECK(!side.framegen.HoldsReal());
	CHECK(std::isinf(side.framegen.PendingIn(0)));
	g.Allow({Maker::Fsr3}); // the next one is another generator's, and has a time of its own, once its picture is done
	g.now += 0.4;           // after a pause nothing is made between, and the game may not flip again for long: the frame goes out at once
	side.Flip(side.NewFrame());
	CHECK(side.framegen.HoldsReal() && side.framegen.PendingIn(1.0 / 120) < 0.0001);
	g.now += 0.0001;
	CHECK(side.framegen.PendingIn(1.0 / 120) <= 0 && side.framegen.ShowPending() && !side.framegen.HoldsReal());
	for (int i = 0; i < 30; i++) {
		g.now += 0.01;
		(void)side.framegen.PendingIn(0);
		g.now += 0.02;
		side.Flip(side.NewFrame());
	}
	CHECK(side.framegen.PendingIn(0) == 0.0005);
	g.now += 0.007;
	CHECK(std::abs(side.framegen.PendingIn(0) - 0.015) < 0.002);
	side.Clear();
}

// How long the pictures of one kind stood on the screen, the first `skip` pictures left out.
struct Stood {
	double least = kNever, most = 0, sum = 0;
	int    n     = 0;
	void   Add(double s) {
		least = std::min(least, s);
		most  = std::max(most, s);
		sum += s;
		n++;
	}
	[[nodiscard]] double Mean() const { return sum / n; }
};
struct Seen { // (SEEN=1 in the environment prints them)
	Stood  real, generated, lead; // lead: from a real frame's hand-over to the next generated one's
	double rate = 0;              // real frames a second
	double off  = 0;              // the mean of how far a picture's time is from the mean, for both kinds
	int    ahead = 0;
};
Seen Look(size_t skip = 80) {
	Seen  s;
	const auto& h = g.handed;
	CHECK(h.size() > skip + 100);
	Stood all;
	for (size_t i = skip; i + 1 < h.size(); i++) {
		CHECK(h[i].generated != h[i + 1].generated); // in turn
		const double stood = h[i + 1].shown - h[i].shown;
		(h[i].generated ? s.generated : s.real).Add(stood);
		if (!h[i].generated) s.lead.Add(h[i + 1].at - h[i].at);
		s.ahead += h[i].ahead ? 1 : 0;
		all.Add(stood);
	}
	for (size_t i = skip; i + 1 < h.size(); i++) s.off += std::abs(h[i + 1].shown - h[i].shown - all.Mean()) / all.n;
	s.rate = 1 / (2 * all.Mean());
	return s;
}
Seen SeenOnVrr(const char* name, Maker maker, const PaceSettings& pace, const std::function<double(int)>& interval, double latency = 0.005, double hz = 120) {
	Begin(name, 0, {maker});
	g.latency = latency;
	Side side(pace);
	PlayVrr(side, interval, 600, hz);
	const Seen s = Look();
	if (std::getenv("SEEN") != nullptr) {
		std::printf("%-22s %s pace %d: game %5.1f fps; generated %5.2f (%5.2f-%5.2f), real %5.2f (%5.2f-%5.2f) ms, off %.2f; real before next %.2f; ahead %d\n", name,
		            maker == Maker::Mako ? "mako" : maker == Maker::NativeMotion ? "native" : "fsr3", static_cast<int>(pace.mode), s.rate, s.generated.Mean() * 1e3, s.generated.least * 1e3,
		            s.generated.most * 1e3, s.real.Mean() * 1e3, s.real.least * 1e3, s.real.most * 1e3, s.off * 1e3, s.lead.Mean() * 1e3, s.ahead);
	}
	side.Clear();
	return s;
}

// ---- With VRR the real frame stands as long as the generated one, whoever made that; not paced, it goes out right before the next one (I59) ----
void RealFrameMidwayWithVrr() {
	for (const Maker maker: {Maker::Fsr3, Maker::Mako, Maker::NativeMotion}) {
		for (const double fps: {24.0, 30.0, 40.0, 50.0}) {
			for (const double latency: {0.002, 0.005, 0.009}) {
				const auto   interval = [fps](int) { return 1 / fps; };
				const Seen   s        = SeenOnVrr("RealFrameMidwayWithVrr", maker, {}, interval, latency);
				const double half     = 0.5 / fps;
				CHECK(std::abs(s.rate - fps) < 0.02 * fps);
				CHECK(s.real.least > half - 0.0012 && s.real.most < half + 0.0012 && s.generated.least > half - 0.0012 && s.generated.most < half + 0.0012);
				CHECK(s.ahead > 500); // all of them
				const Seen old = SeenOnVrr("RealFrameMidwayWithVrr", maker, kUnpaced, interval, latency);
				CHECK(old.ahead == 0 && old.lead.most < 0.002 && old.off > 2 * s.off);
			}
		}
	}
}

// ---- The real frame stays behind the generated one for the shortest refresh of whichever display it is, and no longer when that is the limit ----
void ShortestRefreshOfAnyDisplay() {
	for (const double hz: {60.0, 90.0, 120.0, 144.0}) {
		for (const Maker maker: {Maker::Fsr3, Maker::Mako, Maker::NativeMotion}) {
			for (const double share: {0.5, 0.4}) { // the game at half the display's rate, and slower
				const Seen s = SeenOnVrr("ShortestRefreshOfAnyDisplay", maker, {}, [&](int) { return 1 / (share * hz); }, 0.004, hz);
				CHECK(std::abs(s.rate - share * hz) < 0.02 * hz && s.generated.least > 1 / hz - 1e-6 && s.real.least > 1 / hz - 1e-6);
				CHECK(s.generated.most < 0.5 / (share * hz) + 0.0012 && s.real.most < 0.5 / (share * hz) + 0.0012);
			}
			Begin("ShortestRefreshOfAnyDisplay", 0, {maker}); // a game a little too fast for it: the wait is that refresh, and 0.1 ms
			g.latency = 0.001;
			Side side({.lead = false});
			(void)side.framegen.PendingIn(1 / hz);
			double in = 0;
			for (int i = 0; i < 4; i++) {
				side.Flip(side.NewFrame());
				g.now += 0.002;
				in = side.framegen.PendingIn(1 / hz);
				CHECK(std::abs(in - (1 / hz + 0.0001)) < 1e-9);
				g.now += in;
				CHECK(side.framegen.PendingIn(1 / hz) <= 0 && side.framegen.ShowPending());
				g.now += 1.92 / hz - 0.002 - in;
			}
			side.Clear();
		}
	}
}

// ---- The main layer gets the waiting real frame from the caller (SetMainLayer): it is his then, and any other waiting one goes back ----
void LeavesTheFrameToTheCaller() {
	for (const bool dynamic: {false, true}) {
		for (const bool same: {false, true}) {
			Begin("LeavesTheFrameToTheCaller", 0, {Maker::Fsr3, dynamic});
			Side side;
			for (int i = 0; i < 4; i++) {
				g.now += 1.0 / 30;
				side.Flip(side.NewFrame());
			}
			Frame* mine = &side.NewFrame();
			if (same) {
				g.now += 1.0 / 30;
				side.Flip(*mine);
			}
			CHECK(side.framegen.HoldsReal());
			side.framegen.Leave(mine);
			CHECK(!side.framegen.HoldsReal() && mine->busy);
			if (g.layers[0].frame != nullptr && g.layers[0].frame != mine) Pool().Release(g.layers[0].frame); // (as SetMainLayer)
			g.layers[0] = {mine, 0, false};
			side.Clear();
			CHECK(g.free.size() == g.frames.size()); // every frame went back, once
		}
	}
}

// ---- Each of the pacing's settings does what it says ----
void EachPaceSettingHolds() {
	const auto   interval = [](int) { return 1.0 / 30; };
	const double half     = 0.5 / 30;
	for (const Maker maker: {Maker::Fsr3, Maker::Mako, Maker::NativeMotion}) {
		const Seen drawn_then = SeenOnVrr("EachPaceSettingHolds", maker, {.draw_ahead = false}, interval);
		CHECK(drawn_then.ahead == 0 && std::abs(drawn_then.real.Mean() - half) < 0.001);
		// What drawing and handing over take is made up for by the lead: half a millisecond of it here.
		const Seen without = SeenOnVrr("EachPaceSettingHolds", maker, {.lead = false, .draw_ahead = false}, interval);
		CHECK(without.generated.Mean() > drawn_then.generated.Mean() + 0.0004 && without.generated.Mean() < drawn_then.generated.Mean() + 0.0008);
	}
	// Generated pictures that take 4 ms and 8 ms in turn: half an interval after each, or the middle between them.
	const auto swings = [&](PaceMode mode) {
		Begin("EachPaceSettingHolds", 0, {Maker::Fsr3});
		g.latency = 0.004;
		g.swing   = 0.004;
		Side side({.mode = mode});
		PlayVrr(side, interval, 400);
		side.Clear();
		return Look();
	};
	const Seen halfway = swings(PaceMode::Halfway), midway = swings(PaceMode::Midway);
	CHECK(halfway.generated.most - halfway.generated.least < 0.001 && halfway.real.most - halfway.real.least > 0.007);
	CHECK(std::abs(midway.generated.most - midway.generated.least - 0.002) < 0.0005 && std::abs(midway.real.most - midway.real.least - 0.006) < 0.0005); // (what cannot be known is what the next one takes)
}

// ---- Pictures that wait for their refresh: one goes out in each, however late they are; when too many wait a generated one goes, not a real one ----
void OnePictureARefresh() {
	Begin("OnePictureARefresh", 0, {Maker::Fsr3});
	Side side;
	int  shown = 0;
	const auto tick = [&] {
		g.now += 1.0 / 60;
		CHECK(!side.framegen.Tick({}));
	};
	for (int i = 0; i < 40; i++) {
		tick();
		if (i % 2 == 0) side.Flip(side.NewFrame());
		(void)side.framegen.ShowPending();
	}
	const size_t before = g.shown.size();
	for (int i = 0; i < 4; i++) side.Flip(side.NewFrame()); // four flips in one refresh (videoOut takes one: the worst there can be)
	for (int i = 0; i < 6; i++) tick(); // refreshes that nobody was awake for: all four are due
	for (int i = 0; i < 12; i++) {
		if (side.framegen.ShowPending()) shown++;
		CHECK(!side.framegen.ShowPending());
		tick();
	}
	CHECK(shown >= 3 && !side.framegen.HoldsReal() && g.shown.size() == before + 4); // the game's frames are all there
	side.Clear();
}

// ---- KYTY_PRESENT_SIG's lines: the pictures in the order and with the time they were handed over, whenever they were drawn ----
void NotedWhenHandedOver() {
	HandedQueue<char>  q;
	uint64_t           done = 0; // the GPU has finished all submissions up to this one
	std::string        lines, dropped;
	std::vector<double> times;
	const auto         collect = [&] {
		q.Collect([&](uint64_t tick) { return tick <= done; },
		          [&](char what, uint64_t serial, double time) {
			          CHECK(serial == static_cast<uint64_t>(what - 'a' + 1));
			          lines += what;
			          times.push_back(time);
		          },
		          [&](char what) { dropped += what; });
	};
	g_case = "NotedWhenHandedOver";
	CHECK(!q.Knows(1));
	q.Drawn(2, 'b'); // a generated picture, handed over, and its real frame (an older number) drawn ahead
	q.Submitted(10);
	q.Handed(2, 5.0);
	q.Handed(2, 5.001); // (shown once more: it keeps its time)
	q.Drawn(1, 'a');
	q.Submitted(11);
	CHECK(q.Knows(1) && q.Knows(2) && !q.Knows(3));
	collect();
	CHECK(lines.empty()); // on the GPU still
	done = 11;
	collect();
	CHECK(lines == "b" && q.Knows(2)); // the real frame waits for its time; the one on screen may be drawn again
	q.Handed(1, 5.016);
	collect();
	CHECK(lines == "ba" && times == (std::vector<double> {5.0, 5.016}) && !q.Knows(2) && q.Knows(1));
	q.Handed(1, 5.02); // shown once more: no line
	q.Drawn(3, 'c');   // drawn ahead for a flip that is never shown
	q.Submitted(12);
	q.Drawn(4, 'd');
	q.Submitted(13);
	q.Handed(4, 5.05);
	q.Handed(9, 5.06); // one that was not noted
	done = 12;
	collect();
	CHECK(dropped == "c" && lines == "ba");
	done = 13;
	collect();
	CHECK(lines == "bad" && times.back() == 5.05);
	q.Drawn(5, 'e'); // handed over before it is known to be submitted: not written
	q.Handed(5, 6.0);
	done = ~uint64_t {0};
	collect();
	CHECK(lines == "bad");
	q.Submitted(14);
	collect();
	CHECK(lines == "bade");
}

// ---- The lines of every 5 seconds tell the one from the other ----
void EvennessIsTold() {
	const std::string path = std::filesystem::temp_directory_path() / ("kyty-told-" + std::to_string(::getpid()));
	double            drawing = 0.0006;
	int               refuse  = 0;
	bool              rushes  = false; // every fifth frame comes long before its time
	const auto        told = [&](const Choice& choice, const PaceSettings& pace, bool vrr) { // the last line of the pacing
		Begin("EvennessIsTold", 0, choice);
		g.latency = 0.005;
		g.drawing = drawing;
		g.refuse  = refuse;
		CHECK(std::freopen(path.c_str(), "w", stderr) != nullptr);
		Side side(pace);
		if (vrr) {
			PlayVrr(side, [&](int i) { return (rushes ? i % 5 == 0 : i == 330 && drawing < 0.001) ? 0.012 : 1.0 / 30; }, rushes ? 600 : 480); // (one frame comes long before its time)
		} else {
			PlayFixed(side, 1.0 / 30, 480, 60);
		}
		side.Clear();
		CHECK(std::freopen("/dev/null", "w", stderr) != nullptr);
		std::ifstream file(path);
		std::string   last;
		for (std::string line; std::getline(file, line);) {
			if (line.starts_with("[frame generation] pacing: ") && line.find("between pictures") != std::string::npos) last = line;
		}
		return last;
	};
	const auto numbers = [](const std::string& line) {
		std::array<double, 3> n {};
		CHECK(std::sscanf(line.c_str(), "[frame generation] pacing: %lf ms between pictures (90 %% within %lf-%lf)", &n[0], &n[1], &n[2]) == 3);
		return n;
	};
	for (const Maker maker: {Maker::Fsr3, Maker::Mako, Maker::NativeMotion}) {
		const std::string line = told({maker}, {}, true), old = told({maker}, kUnpaced, true), fixed = told({maker}, {}, false);
		const auto [mean, low, high] = numbers(line);
		CHECK(std::abs(mean - 16.7) < 0.3 && low > 15.6 && high < 17.8);
		unsigned long long on_time = 0, early = 0, late = 0;
		CHECK(std::sscanf(line.c_str() + line.find("real frames:"), "real frames: %llu at their time, %llu early (the next flip came first), %llu late", &on_time, &early, &late) == 3);
		CHECK(on_time > 140 && early == 1 && late == 0);
		CHECK(numbers(old)[1] < 1 && numbers(old)[2] > 32 && old.find("real frames") == std::string::npos);
		CHECK(numbers(fixed)[1] > 15.9 && numbers(fixed)[2] < 17.5 && fixed.find("real frames") == std::string::npos); // they have no time there
		CHECK(fixed.find("; refreshes held (generated/real): 1/1 100 %") != std::string::npos && line.find("held") == std::string::npos);
	}
	CHECK(!told({Maker::Fsr3, true}, {}, true).empty());
	drawing = 0.0045; // the present thread needs longer than the lead may be, and draws at the frame's time
	const std::string late = told({Maker::Fsr3}, {.draw_ahead = false}, true);
	CHECK(late.find(" 0 at their time, 0 early (the next flip came first), 1") != std::string::npos); // (over a hundred)
	drawing = 0.0006;
	rushes  = true; // what those taught would undo the lead: it makes up for the drawing all the same
	const std::string rushed = told({Maker::Fsr3}, {.draw_ahead = false}, true);
	double            lead   = 0;
	CHECK(std::sscanf(rushed.c_str() + rushed.find("lead "), "lead %lf ms", &lead) == 1 && lead > 0.5 && rushed.find(" 0 early") == std::string::npos);
	rushes = false;
	refuse = 20; // frames that the generator refuses are shown by themselves: the time to them and from them is not frame generation's
	CHECK(numbers(told({Maker::Fsr3}, {}, true))[2] < 25);
	std::filesystem::remove(path);
}

// ---- Not paced, at a fixed refresh rate: the real frame at the tick after its generated one, and the next flip has to wait for it ----
void FixedRefreshUnpaced() {
	for (const uint32_t hz: {60u, 120u}) {
		for (const double fps: {24.0, 30.0, 40.0, 60.0, 120.0}) {
			for (const Maker maker: {Maker::Fsr3, Maker::Mako, Maker::NativeMotion}) {
				Begin("FixedRefreshUnpaced", 0, {maker});
				g.latency          = 0.005;
				const double start = g.now;
				Side         side(kUnpaced);
				PlayFixed(side, 1 / fps, 300, hz);
				side.Clear();
				CHECK(g.handed.size() > 500);
				const auto tick = [&](size_t i) { return std::lround(std::floor((g.handed[i].at - start) * hz)); };
				for (size_t i = 0; i + 1 < g.handed.size(); i++) {
					CHECK(!g.handed[i].generated || (!g.handed[i + 1].generated && tick(i + 1) == tick(i) + 1));
					CHECK(!g.handed[i].ahead);
				}
			}
		}
	}
}

// ---- VRR goes off during play: the pacing ends with it ----
void DisplayThatStopsFollowing() {
	for (const Maker maker: {Maker::Fsr3, Maker::Mako, Maker::NativeMotion}) {
		Begin("DisplayThatStopsFollowing", 0, {maker});
		g.latency = 0.005;
		Side side;
		PlayVrr(side, [](int) { return 1.0 / 30; }, 100);
		CHECK(std::ranges::count_if(g.handed, [](const auto& h) { return h.ahead; }) > 90);
		g.handed.clear();
		g.screen = {};
		PlayFixed(side, 1.0 / 30, 100, 60);
		CHECK(g.handed.size() > 190 && std::ranges::count_if(g.handed, [](const auto& h) { return h.ahead; }) > 90); // (drawn ahead here too)
		for (size_t i = 6; i + 1 < g.handed.size(); i++) {
			CHECK(g.handed[i].generated != g.handed[i + 1].generated && std::abs(g.handed[i + 1].shown - g.handed[i].shown - 1.0 / 60) < 0.006);
		}
		g.handed.clear();
		g.screen = {};
		PlayVrr(side, [](int) { return 1.0 / 30; }, 100); // and on again
		CHECK(std::ranges::count_if(g.handed, [](const auto& h) { return h.ahead; }) > 90);
		side.Clear();
	}
}

// ---- A generator that makes nothing does not keep the game at half the refresh rate ----
void GeneratorThatMakesNothing() {
	for (const Maker maker: {Maker::Fsr3, Maker::Mako, Maker::NativeMotion}) {
		Begin("GeneratorThatMakesNothing", 0, {maker});
		Side       side(kUnpaced); // (else no flip waits for it, at any rate)
		const auto held_back = [&side](bool readable) {
			int held = 0;
			for (int i = 0; i < 200; i++) {
				Frame& f = side.NewFrame();
				if (!readable) f.image.usage = {};
				side.Flip(f);
				held += side.framegen.ShowPending() ? 1 : 0;
			}
			return held;
		};
		CHECK(held_back(false) == 0); // it is not even given these
		g.refuse = 100;
		CHECK(held_back(true) == Picture::FrameGen::DoubleCadence::kHeldBack);
		g.refuse = 0;
		side.Flip(side.NewFrame()); // (the first one it can read begins a history)
		(void)side.framegen.ShowPending();
		side.Flip(side.NewFrame());
		CHECK(side.framegen.ShowPending() && g.shown_generated >= 1);
		side.Clear();
	}
}

// ---- At fixed 2x, a frame that cannot be read (a blank one, at a loading screen): no picture is made between those before and after it ----
void NothingAcrossAGap() {
	for (const Maker maker: {Maker::Fsr3, Maker::Mako, Maker::NativeMotion}) {
		for (const bool blank: {true, false}) {
			Begin("NothingAcrossAGap", blank ? 1 : 0, {maker});
			Side       side;
			const auto made = [&](bool readable) { // for this flip
				const int before = g.shown_generated;
				Frame&    f      = side.NewFrame();
				if (!readable && blank) f.blank = true;
				if (!readable && !blank) f.image.usage = {};
				g.now += 1.0 / 30;
				side.Flip(f);
				for (int i = 0; i < 4; i++) { // (all that waits goes out)
					g.now += 1.0 / 240;
					if (!side.framegen.Tick({})) (void)side.framegen.ShowPending();
				}
				return g.shown_generated - before;
			};
			for (int i = 0; i < 10; i++) (void)made(true);
			CHECK(made(true) == 1);
			CHECK(made(false) == 0 && made(true) == 0 && made(true) == 1);
			side.Clear();
		}
	}
}

// ---- A pair that is not taken keeps no guides ----
void PairThatIsNotTaken() {
	Begin("PairThatIsNotTaken", 0, {Maker::Mako, true});
	Side side;
	g.no_first = true;
	for (int i = 0; i < 40; i++) {
		g.now += 1.0 / 60;
		if (i % 2 == 0) side.Flip(side.NewFrame());
		(void)side.framegen.Vblank();
	}
	CHECK(g.generators == 1 && g.shown_generated == 0);
	g.Allow({});
	side.Flip(side.NewFrame()); // (it checks that no guides are out)
	side.Clear();
}

// ---- A grant that ends: at the next vblank nothing is left, though the game does not flip any more ----
void GrantThatEnds() {
	for (const Choice& choice: kChoices) {
		if (choice.maker == Maker::None) continue;
		Begin("GrantThatEnds", 0, choice);
		Side side;
		for (int i = 0; i < 8; i++) {
			g.now += 1.0 / 30;
			side.Flip(side.NewFrame());
			(void)side.framegen.Vblank();
		}
		CHECK(g.generators == 1 && g.made == 1);
		g.Allow({});
		(void)side.framegen.Vblank();
		CHECK(g.generators == 0 && !g.held && g.spare_frames == 0 && g.sets.empty() && !side.framegen.Dynamic());
		g.Allow(choice); // back: a new generator, and no history of the old one
		const int resets = g.resets;
		for (int i = 0; i < 8; i++) {
			g.now += 1.0 / 30;
			side.Flip(side.NewFrame());
			(void)side.framegen.Vblank();
		}
		CHECK(g.made == 2 && (!choice.dynamic || g.resets == resets + 1));
		g.Allow(choice);
		g.revoked = true; // taken back while the presenter was about to make another: it makes none
		for (int i = 0; i < 4; i++) {
			g.now += 1.0 / 30;
			side.Flip(side.NewFrame());
			(void)side.framegen.Vblank();
		}
		CHECK(g.made == 2 && g.generators == 0 && !g.held);
		g.Allow({});
		side.Clear();
	}
}
// ---- A generator that ends by itself, between two flips or at its start: the stage hears of it once, everything goes, and none is made again ----
void GeneratorThatEnds() {
	for (const Choice& choice: {Choice {Maker::Mako}, Choice {Maker::Mako, true}}) {
		for (const bool flips: {true, false}) {
			for (const bool at_start: {true, false}) {
				Begin("GeneratorThatEnds", 0, choice);
				Side       side;
				const auto step = [&](bool flip) {
					g.now += 1.0 / 30;
					if (flip) side.Flip(side.NewFrame());
					(void)side.framegen.Vblank();
				};
				if (!at_start) {
					for (int i = 0; i < 8; i++) step(true);
					CHECK(g.generators == 1 && g.made == 1);
				}
				g.ended = true;
				step(flips || at_start);
				CHECK(g.losses == 1 && g.generators == 0 && !g.held && g.spare_frames == 0 && g.sets.empty());
				for (int i = 0; i < 8; i++) step(true);
				CHECK(g.losses == 1 && g.made == 1);
				g.ended = false;
				g.Allow(choice); // chosen again
				for (int i = 0; i < 8; i++) step(true);
				CHECK(g.made == 2 && g.generators == 1);
				g.ended = true; // and another choice at the same moment: that one's grant stays
				g.Allow({Maker::Fsr3});
				step(true);
				CHECK(g.losses == 1 && g.made == 3 && g.generators == 1 && g.grant.choice.maker == Maker::Fsr3);
				g.Allow({});
				side.Clear();
			}
		}
	}
}
// ---- A generator that is not there yet: the game's frames are shown as they come, each at its flip, until it is ----
void GeneratorThatStarts() {
	for (const Choice& choice: {Choice {Maker::Mako}, Choice {Maker::Mako, true}}) {
		for (const bool vrr: {false, true}) {
			Begin("GeneratorThatStarts", vrr ? 1 : 0, choice);
			Side       side;
			const auto play = [&](bool ready, int frames) { // 30 frames a second on 60 Hz, or on a screen that follows them; how many pictures were made
				g.ready              = ready;
				const int    before  = g.shown_generated;
				const size_t shown   = g.shown.size();
				if (vrr) {
					PlayVrr(side, [](int) { return 1.0 / 30; }, frames);
				} else {
					PlayFixed(side, 1.0 / 30, frames, 60);
				}
				CHECK(g.shown.size() + 3 >= shown + static_cast<size_t>(frames)); // (the last ones can still wait for their refresh)
				return g.shown_generated - before;
			};
			CHECK(play(false, 100) == 0 && g.generators == 1 && g.made == 1 && g.losses == 0 && g.sets.empty());
			if (!choice.dynamic) CHECK(!side.framegen.HoldsReal()); // none waits for a picture that nobody makes
			CHECK(play(true, 40) >= 30 && g.made == 1);
			CHECK(play(false, 40) <= 2 && g.losses == 0); // it waits for its program
			CHECK(play(true, 40) >= 30 && g.made == 1);
			g.Allow({});
			side.Clear();
		}
	}
}
// ---- MAKO FG's own program makes only the frame halfway: it is not started for the dynamic cadence, and the player reads why nothing comes ----
void ProgramThatIsNotDynamic() {
	Begin("ProgramThatIsNotDynamic", 0, {Maker::Mako, true});
	MakoVariant::SetCurrent(MakoVariant::Kind::Program);
	Side       side;
	const auto flips = [&] {
		for (int i = 0; i < 20; i++) {
			g.now += 1.0 / 30;
			side.Flip(side.NewFrame());
			(void)side.framegen.Vblank();
		}
	};
	flips();
	CHECK(g.made == 0 && !g.held && !g.broke.empty() && g.shown_generated == 0 && g.shown.size() >= 18 && g.sets.empty());
	g.broke.clear();
	g.Allow({Maker::Mako});
	flips();
	CHECK(g.made == 1 && g.broke.empty());
	g.Allow({Maker::Fsr3, true}); // (the variant is of no concern to it)
	flips();
	CHECK(g.made == 2 && g.broke.empty());
	MakoVariant::SetCurrent(MakoVariant::Kind::Flow);
	g.Allow({Maker::Mako, true, 1});
	flips();
	CHECK(g.made == 3 && g.broke.empty());
	g.Allow({});
	side.Clear();
}
// ---- The stage hears of another size before a generator gets a frame of it, and once ----
void FramesOfAnotherSize() {
	for (const Choice& choice: kChoices) {
		if (choice.maker == Maker::None) continue;
		Begin("FramesOfAnotherSize", 0, choice);
		g.largest = {1920, 1080};
		Side       side;
		const auto flips = [&](vk::Extent2D size) {
			side.size = size;
			for (int i = 0; i < 4; i++) {
				g.now += 1.0 / 30;
				side.Flip(side.NewFrame());
				(void)side.framegen.Vblank();
			}
		};
		flips({1280, 720});
		flips({1920, 1080});
		CHECK(g.generators == 1);
		side.size = {3840, 2160};
		side.Flip(side.NewFrame());
		CHECK(g.generators == 0 && g.sizes == (std::vector<Picture::Size> {{1280, 720}, {1920, 1080}, {3840, 2160}}));
		side.Clear();
	}
}

// ---- At fixed 2x with VRR the vblanks follow the game's flips: the dynamic cadence does not take them for its own ----
void VblanksBeforeTheDynamicCadence() {
	const auto phases = [](bool vblanks) {
		Begin("VblanksBeforeTheDynamicCadence", 0, {Maker::Fsr3});
		Side side;
		for (int i = 0; i < 60; i++) {
			g.now += i % 2 == 0 ? 1.0 / 24 : 1.0 / 40;
			side.Flip(side.NewFrame());
			if (vblanks) (void)side.framegen.Vblank();
		}
		g.Allow({Maker::Fsr3, true});
		for (int i = 0; i < 120; i++) { // 30 frames a second on 120 Hz
			g.now += 1.0 / 120;
			if (i % 4 == 0) side.Flip(side.NewFrame());
			(void)side.framegen.Vblank();
		}
		side.Clear();
		return g.phases;
	};
	const auto without = phases(false);
	CHECK(without.size() > 60 && phases(true) == without);
}
} // namespace

int main() {
	Picture::MonoSetSource([] { return g.now; });
	std::freopen("/dev/null", "w", stderr); // (the presenter's own lines)
	for (int seed = 0; seed < 600; seed++) AnyDisplay(seed);
	for (int seed = 0; seed < 600; seed++) AnyDisplay(seed, std::array {0.02, 0.035, 0.06}[seed % 3]); // (a loaded GPU: pictures wait for vblanks)
	FrameThatIsDueAgain();
	HeldBackUntilDone();
	VrrComesOnWhileSomeWait();
	GivenUpFrameTakesItsTime();
	RealFrameMidwayWithVrr();
	ShortestRefreshOfAnyDisplay();
	LeavesTheFrameToTheCaller();
	EachPaceSettingHolds();
	OnePictureARefresh();
	NotedWhenHandedOver();
	EvennessIsTold();
	FixedRefreshUnpaced();
	DisplayThatStopsFollowing();
	GeneratorThatMakesNothing();
	NothingAcrossAGap();
	PairThatIsNotTaken();
	GrantThatEnds();
	GeneratorThatEnds();
	GeneratorThatStarts();
	ProgramThatIsNotDynamic();
	FramesOfAnotherSize();
	VblanksBeforeTheDynamicCadence();
	std::printf("PresenterFrameGenTests: ok\n");
}

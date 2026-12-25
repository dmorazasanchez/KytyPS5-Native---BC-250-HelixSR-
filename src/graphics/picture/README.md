# The path of a picture

From the game's frame to the one on screen: which frame it is, its upscaling, the frames made between, and who may have the memory for it.

| Folder | Holds | Layer |
|---|---|---|
| `base/` | the log line, the clock, sizes | 0 |
| `gpu/` | guest reads, own buffers, the control page with Kyty's programs, command words | 1 |
| `memory/` | what is free, whether something fits, when the system runs short, which stage takes its memory first and which gives it back first, when one that has lost it starts again, memory lent back to the system | 1 |
| `facts/` | what is known of one executable, as plain data | 1 |
| `ledger/` | which frame a flip shows, so whose guides it has, and two checks of it: beside the code before it, and by a number in the picture | 2 |
| `upscale/`, `framegen/` | the two stages; neither knows the other | 3 |
| `adapters/` | how a game asks for upscaling: PSSR, FSR 3, its own TAA; what frame generation takes from its frame: `guideCopy`, `hud/` | 4 |
| `titles/` | reads those facts from their files (`profileReader`), checks the running executable, sets its render size | 5 |
| `control/` | the player's settings, environment switches, status and reasons | 6 |
| `run/` | one game's run: the objects that join the modules (`gameRun.h`), and what the emulator asks of them (five headers) | 7 |

A generator that needs Vulkan or a vendor's SDK is a folder of its own under `framegen/`, as Kyty's own FSR 3.1 is under `upscale/` (`fsr31`), and
`picture_tests` builds only those of its files that need neither. `picture_generator_tests` runs the frame generators whole, with the real SDK
over a made-up Vulkan device and a stand-in for MAKO FG's program (`tests/generators/`).
What an upscaler or a generator is, is said once: `upscale/upscalers.h`, `framegen/generators.h` (below: how to add one).
Frame generation is one object, `framegen/stage`: it owns what it is doing (the table in `stageState.h`, from which the menu's rows, the overlay
and whether frames are copied for it follow), asks for all its memory before any of it is taken, and gives all of it back when it pauses.
When a picture is shown is decided in two places. `shownCounts` and `paceLog` count and log what came of it. (`dumpNumber` and `fidelityFxBytes` serve both
generators.)

- `framegen/` has the rules that need only times and counts: which picture a vblank shows (`dynamicCadence`, `pairs`), when the real frame follows at 2x
  (`realFramePace` with VRR, `slotPace` at a fixed refresh rate, `doubleCadence`), and which frame is late (`lateFrame`).
- `presentation/window/` shows the pictures and has the rules about those that wait. `frameGenPresenter`: which cadence takes the flip. `frameGenDriver`: either
  generator behind one interface. `frameGenSlots`: how many wait at a fixed refresh rate, and which goes when there are too many. `frameGenDynamic`: how long
  the pictures are held back for the GPU, and which is left out. `frameGenFixed`: whether a flip too close to the last gets a generated picture at all. The
  waits for the next vblank, and the order of pictures and flips at one, are in `presentation/presentLoop.h`, which `presentation/videoOut.cpp` and the pacing's
  tests both run.

At 2x a real frame waits for its generated one for half the game's interval at most, and besides for one refresh of the display with VRR, but one *vblank of
the title's* at a fixed refresh rate (16.7 ms at 60 vblanks a second, also on 120 Hz): a flip is taken at a vblank there, so a game that is not even has its
frames up to one vblank from their place, and with a limit of one refresh the pictures would go out as uneven as they came. Both are longer by what the GPU
needs for a generated picture that would miss its refresh.

Where the display's rate is no multiple of the title's vblanks (60 on 90 or 144 Hz) the flips still come at those, but `slotPace` counts the display's own refreshes, if
Kyty can read when they are (`presentation/displayVblank.h`); if not, there is a picture for each of the title's vblanks at most. Steam's frame limit counts as the
display's rate wherever pictures are paced (`presentation/vrr.h`, `PictureHz`). `KYTY_DISPLAY_PACE=0` turns both off (there, `ByDisplay`).

`framegen/native` is native-motion FG: one shader of ours that makes the frame between two from the game's own motion and depth, without optical flow. It
takes its images and guides from `fsr3`'s classes, runs at the output's size, and only at a fixed 2x and in SDR.
`framegen/mako` is MAKO FG by Eugenio Segala: its terms, and what Kyty takes from it, are in `generator.h` there.

An include points to its own or a lower layer. The lower layers know no game, menu, file or setting: what they need arrives as an argument, or through one struct
of functions that `run/` or `native_gpu/nativeUpscaler.cpp` fills before the first packet.

`run/` is one object of objects, `GameRun`, each made with references to those before it: `Title` (what is known of the executable), `Choices` (the player's), `OwnPage`
(the control page), `Guides` and `HudPicture` (what frame generation takes), `Upscaler` (its run, its images, the memory it is lent), `Frames` (the game's passes
into commands; it has the frames' lock) with `InFlight` (the frame worker's), `FlipPairing`, `Changes` (what a change of the choices sets off), `Notices` (what
the player is told) and `MenuRoom` (what memory there is for the menu's options, and the sizes they are counted at; `control/optionRoom` makes the rows' hints of it). The rest of Kyty is reached through `emulator.h` alone, and asks through five headers of plain functions, one a kind of caller:
`record.h` (the translator), `marks.h` (the end marks), `present.h` (VideoOut and the presenter), `desk.h` (the menu), `start.h` (the start and the game's threads).
`native_gpu/nativeUpscaler.cpp` fills the one and answers the others with the one `GameRun` there is; `nativeUpscalerOff.cpp` answers in a build without the
upscaler. `native_gpu/nativeUpscaler.h` is all five under their former name.

Memory refuses the player nothing. An upscaler, a frame generation mode or a size for which there is too little can be chosen; the row says before that it will wait, and,
where that is known, at which size on offer it would fit (`control/optionRoom`, a hint and no rule). What waits begins by itself. An upscaler that ran before is
stopped for the one chosen, and does not come back for it. Frame generation that runs gives way to an upscaler's start only where that makes the room it needs
(`memory/order.h`). `control/stagedRows` applies what is staged together, the render size first.

## The way of one frame

From the game's packet to the screen, with an upscaler and frame generation. Each step has its thread (see Threads) and its files. Paths beside this folder begin
with `native_gpu/`, `guest_gpu/` or `presentation/`.

1. RECORD, `native_gpu/nativePm4.cpp`. The game has submitted a command buffer, and Kyty translates it. At each pass or packet that could matter it asks
   `run/record.h`; `native_gpu/nativeUpscaler.cpp` passes the question to the run's objects. A buffer that runs as the game wrote it is only scanned, and
   `adapters/passFilter` says which passes the scan has to stop at (`run/scanHooks.cpp`).
2. RECORD, `run/taaRoute.cpp` or `run/pssrRoute.cpp`. This is the game's own upscaling: its TAA, or a PSSR packet. `adapters/taa/` or `adapters/pssr/` reads its
   images and numbers into a `CapturedFrame`. A game's own FSR 3 is read before, by the game's thread that submits its jobs (`run/start.h`, `run/fsr3Capture.cpp`).
3. The same thread, `adapters/liveCheck`. The first 60 frames are only compared with the title's profile. Until they have passed the game's picture stays.
4. RECORD, `run/frames.cpp`, the frames' lock held. The commands get to the pass that the frame waits for. `frameFit` says whether its images fit the
   upscaler's, `writerChoice` who writes the picture. An upscaler starts here when there is none, on a thread of its own. Where it works at the game's last pass
   (`adapters/composite/`), the frame is handed on to that pass (`run/compositeRoute.cpp`).
   The game's TAA still runs there where the profile names the pass that puts the scene and its effects together (`adapters/composite/effectsPass`): the
   effects are made from the TAA's result, and that pass gets the raw scene for the upscaler.
5. RECORD, `adapters/frameCommands` and `adapters/guideCopy`. Words go into the game's commands: copies of the images for the upscaler, copies of depth and
   motion for frame generation (the guides), an end mark, a gate, and the copy of the picture back. `run/inFlight.cpp` hands the frame to the frame worker.
   The commands after the gate stay with the CPU until it opens (`native_gpu/nativeShadow.cpp`). A translation that is thrown away, to be made once more or
   not at all, takes its frames back (`run/takeBack.cpp`): what is done for a frame here counts only once its commands go to the GPU.
   The guides do not depend on the upscaler: a frame that it does not take, for it waits for memory, starts, stops or has failed, gives them all the same. On the
   way of a last pass that is at the game's TAA, which runs then; a packet that is scaled plainly has them beside that.
6. MARK, `native_gpu/nativeShadow.cpp`. The GPU has passed the end mark: the copies are made. `run/marks.h` tells the frame worker.
7. The frame worker's thread, `upscale/frameWorker.cpp` with `run/inFlight.cpp`. It says that the frame's guides are made (`framegen/roleImages`). It sends the
   frame's numbers over a socket (`upscale/helperLink`) to the server, a helper program or Kyty's own FSR 3.1 on a thread in this process (`upscale/fsr31/`),
   waits for the answer and opens the gate.
8. The GPU copies the picture to where the game's own upscaler would have written it. If none has come, and the game's pass was dropped, it scales the scene
   there instead: the last frame's picture is never shown again for this one. The game's later passes work on it as always, the HUD among them. RECORD
   can have added a copy of the picture without HUD (`run/hudPicture.cpp`).
9. The flip. RECORD has noted which frame drew each display buffer, MARK which frame came before the flip. `run/flipPairing.cpp` says from both whose picture the
   flip shows; with KYTY_FRAME_LEDGER=2 `ledger/flipLedger` does (`native_gpu/frameLedgerHooks.cpp`).
10. Kyty's own GPU thread, `guest_gpu/graphicsRun.cpp`, asks that in `presentation/videoOut.cpp`. It copies the display buffer into a frame of the presenter's
    and writes the frame's number on it.
11. PRESENT, `presentation/videoOut.cpp`. At a vblank it takes the flip. `presentation/window/frameGenPresenter.cpp` asks the stage (`run/present.h`,
    `framegen/stage`) whether frame generation may run. If not, the frame is shown as it is: step 13. (Without frame generation, at a fixed rate, a
    frame that misses its vblank can go out one refresh before the next one: `presentation/earlyFrame.h`.)
12. PRESENT, `presentation/window/frameGenFixed.cpp` or `frameGenDynamic.cpp`. The generator (`framegen/fsr3/`, `framegen/mako/`) takes the frame's guides and
    makes a picture between it and its neighbour. The pacing (above) gives both their time.
13. PRESENT, `presentation/window/swapchain.cpp`. The filter, the overlay and the menu are drawn over the picture, and it goes to the display.

## Add a game

A game is added with a file of facts and no code. `beta/title-profiles/README.md` names every field, the tools that find them, and what goes without each. What only
code could say of a game is a feature that is missing: other games will need it.

1. `python3 -I tools/upscaler-scan/kyty-upscaler-scan scan <game>` writes the file. For an FSR 3 that it knows the file is complete.
2. A TAA of its own needs these first: `runtime.adapter` `taa_static_v1`; under `runtime.taa` `shader_hash`, `color`, `motion`, `output`; and in
   `constants.buffers` or `constants.tables` where its jitter may be. Leave the rest out: Kyty measures it, and takes the depth the game drew last.
3. Start the game with `KYTY_UPSCALER_PROFILE=<file>`, `KYTY_NATIVE_UPSCALER_LOG=<log>` and an upscaler chosen, and play in 3D. These lines (`"event":`) come in
   this order; the first that is missing says where to look:
   - `profile` with `"usable":1`. A line `profile_fields` before it names fields that nobody understood. With `"usable":0` a field is missing that the table
     calls *needed*; `profile_fields` then also names good ones, for the reading stopped at the missing one.
   - `fingerprint` with `"ok":1`: the TAA, or the game's FSR 3, has run. No such line for a TAA: the hash is not of a pass that runs
     (`KYTY_NATIVE_UPSCALER_LOG_SHADERS=1` logs those that do).
   - `runtime_check` with `"verified":1`, after 60 good frames. `"rejected"` names the image that could not be read, or whose format is not the one in
     `taa.formats`: give those, or a wrong path that leads to some other image passes. For the depth `taa_depth` lists the buffers there were.
   - `taa_calibration` with `"how":"measured"`, for `taa_static_v1`. Until then the game keeps its TAA, though the check has passed.
   - `hlx_first_frame`: the upscaler has made the first picture, whichever it is.
4. Put the file into `beta/title-profiles/`, named `<title id>-<version>-<first 12 digits of the sha256>.json`. `picture_tests` reads every file there: it can be
   used, no field is without effect, its name is right (`tests/picture/shippedProfileTests.cpp`).
5. A way that no shipped title goes yet gets a golden case. Take the one nearest in `tests/PictureGoldenTests.cpp` (`taa_calibrating` for a file as in 2), give it
   the title and the file, run `picture_golden_tests --write <case>` and read what it wrote. The test puts the images where the file says they are: it shows the
   way through Kyty, not that the paths are right. That only the running game shows.

## How to add an upscaler or a frame generator

They are modules, built in, not plug-ins that are loaded. Each has two descriptions under one key: how it runs, in a table here, and what the player reads,
in `beta/image-options.json`. The start, the memory rule, the menu's rows, the messages and the fallbacks read these two. That they hold the same ones in the
same order is checked as Kyty compiles; the catalog's generator says what an entry leaves out, and writes the keys and labels into the run script and the
Decky plugin's backend.

**An upscaler**: three files, with a helper that serves it.

1. `upscale/upscalers.h`: a name in `Kind`, at its place in the menu's row, and its entry in `kUpscalers`.
2. `beta/image-options.json`, then `tools/image-options/gen_image_options.py`: its option in the row `upscaler`, at the same place; its memory at the six sizes, measured,
   or a line in `upscaler_as` that says whose counts for it; if its library can be missing, `missing` and the text of that reason.
3. `SettingsKeysOfOldFiles` in `tests/picture/settingsTests.cpp`: its key once more, by hand, for a key that a menu file holds never changes.

One that runs in the Wine helper has to bring:

- A key that begins with `hlx_`: by that the run script and the plugin know that it needs the helper.
- A library under `KYTY_HLX_HOME/dlls/`, and how it gets there: with the helper, from some releases, or built on this PC (`Library`). To put it there is the
  run script's work. `argument` is its place on the helper's command line; HLX FSR 4's and HLX DLSS's are 0 and 1, and today's helper takes no third: that is checked as Kyty compiles.
- A number in `Wire::Backend` (`upscale/wire.h`) and in the helper's own copies of it, and in the helper the code that serves frames with that number.
- Nothing about the game: every upscaler gets the same six images and numbers (`wire.h`), a render size that can change with each frame up to the size of
  the images, HDR and the depth's kind as FidelityFX's creation flags. What two of them need differently is in the entry: `told_encoded`, `tonemapped`, and `per_size`
  for a network that is built again for each size.
- An answer when memory is short (`kStatusNoRoom`), so that the player reads that and not "it could not start".

One that runs in this process is a folder under `upscale/` with a server for `wire.h`'s messages, as `fsr31/`. There is one, and that part is made for one: another needs its
host in `run/upscaler` and a choice between the two in `Session::Parts`.

**A frame generator**: a folder and a driver of its own, and six files that are there; ten with settings and files of its own.

1. A folder under `framegen/`: the generator, its `settings.h`, and `memoryNeed` with what it will allocate (held against what it does allocate by
   `picture_generator_tests`). The emulator and the tests take their sources from there by themselves. Only one that is built with an SDK that not every build
   has is named in `CMakeLists.txt`, as `fsr3` is, and a source without Vulkan that `picture_tests` is to have in `native_gpu/nativeGpu.cmake`.
2. `framegen/generators.h`: a name in `Maker` with its entry in `kGenerators`, and for each cadence a name in `Mode` with its line in `kModes`.
3. `framegen/memoryNeed.cpp`: its case. If it has settings: a field in `GeneratorAsk`, filled in `Guides::PlanFor` from a reader in `control/`. The log's line `framegen_took`, at the
   end of each run of a generator (`framegen/broughtBack.h`), says what it was counted at and what came back.
4. `presentation/window/frameGen<Name>.cpp`: a `Driver` (`frameGenDriver.h`), its `Make` function declared there and called in `frameGen.cpp`.
5. `beta/image-options.json` as in step 2 above, in the row `framegen`, and `SettingsKeysOfOldFiles` as in step 3.
6. If it needs files that do not come with Kyty: `own_files` in its entry, `missing` in the catalog (neither compiles without the other), and in `V2ImageNow` of
   `presentation/gameMenu.cpp` a line in `files_there` that looks for them. Without that line the menu greys it as missing.

It gets depth, motion, camera and, where the title has one, the picture without the HUD (`guideFrame.h`), all from the title's profile. Pacing, pausing for memory and
the errands' thread are not its business. A frame that it can make nothing from, in a format it does not take or with guides that are none, is no failure of its: it
tells the stage of every one (`unusableFrames.h`) and keeps what it has.

## Rules and threads

Rules, checked by `picture_rules_tests` (what still breaks them is listed in `tests/picture-rules-known.txt`, and that list only shrinks):

1. An include points to its own or a lower layer. What may be had from the rest of the emulator, and by whom, is a short list in the test (`kOutside`).
2. `getenv` only in the source files of `control/`, not in its headers: their code runs wherever they are included.
3. No title id in code (`control/imageOptionsCatalog.h` is generated from data and may hold them). What a title needs is data (`beta/title-profiles/README.md` names every field); what several titles need is a feature.
4. At most 800 lines a file, 120 a function.
5. State lives in an object with an owner: no variable at namespace scope. What a function keeps (`static`) the test does not find, so read for it: the one
   object of its kind, a count that limits or fills lines of the log, or the last number given out, and nothing else; in `run/` not even that. What cannot be
   made with its object is a `Late` member (`run/late.h`).
6. A decision has a test that needs no GPU, no game and no helper program.

Threads. RECORD translates or scans the game's commands; MARK reports the GPU's end marks; PRESENT shows pictures; each stage has one thread of its own.
A start of the upscaler has another, on which its server also builds its network, for a trial frame, and so has a network that is built again because it is for one
size (`upscale/networkSize.h`): no frame of the game's is let in meanwhile, so none stands at its gate for it. A third, the watch (`run/upscaler`), looks every 250 ms while
an upscaler starts, runs, or waits for memory, and sleeps at any other time: whether the system has too little memory left for it, whether there is room again for one that
was lost or refused for that (`memory/returnRule.h`; a frame then starts it as it does the first one), and which shader set HLX FSR 4 has taken.
What RECORD asks at every pass (`run/record.h`) takes no lock and reads nothing of the game's for a pass that nobody wants, and nearly all of a frame's
thousands are such: `picture_cost_tests` counts it, for each way there is.
While the Home menu's options are on the screen another reads once a second what memory there is for them (`run/menuRoom`).
RECORD, MARK and PRESENT never wait, allocate GPU memory, read files or start programs; what a frame generator needs of that is an errand of its stage's
thread (`framegen/errands.h`), and until it is over the game's frames are shown alone. PRESENT has five exceptions, all but the last for frame generation:

- MAKO FG's images and FSR 3's for a smaller working size, and the import of the guide buffer. It makes them at the generator's first frame and once for each change
  of the frames' size or format, or of that buffer, and frees them then; what a generator has it frees at its end. Before that it waits for its last
  submission (FSR 3: for its whole queue), for only that says when they are free. (It also waits for a GPU that is more than three frames behind it.)
  FidelityFX's contexts, whose making compiles all their shaders, and what goes with them are an errand (`framegen/madeAside.h`).
- The answer of MAKO FG's program to each frame: 100 ms at most. After three late ones with no generated frame answered in time between them it asks no
  more (`mako/program.cpp`), nor when the waits, less one refresh of 60 Hz each, came to more than 0.4 s of the last ten (`mako/answerWaits.h`). A frame that the program has promised and never makes holds
  PRESENT's queue for 3.5 s (`mako/programLink.cpp`), and PRESENT with it, for it waits for a GPU that is more than three frames behind.
- When it makes MAKO FG's generator it asks the file system whether the program, or the model, is there (`MakoModel::HostPath`, `ModelFolder`). It opens no file.
- The diagnostics, dumps and the pacing log, write their files on it.
- At a fixed rate it asks the kernel at each vblank when the display had its last one (`presentation/displayVblank.cpp`): one ioctl on a card that is open, which
  waits for nothing, and a second one with frame generation. While no display can be found it opens the cards there are every 300 readings, about five seconds,
  and closes them again. `KYTY_VBLANK_FOLLOW=0` leaves out the first.

The locks, in the order in which they are taken. Whoever holds one takes only locks from further down, and of the last row one at a time:

| | Lock | Taken by | What it covers, and how long |
|---|---|---|---|
| 1 | `Changes::mutex_` (`run/changes.h`) | the menu, the automatic start's thread | a whole change of the player's choices; it can take the time of reading `/proc`. RECORD, MARK and PRESENT never want it |
| 2 | `Frames::mutex_` (`run/frames.h`) | RECORD at each boundary, the game's threads at its FSR 3's jobs, MARK at a packet's end, the frame worker once a turn | the frames that wait, their numbers, and the adapters without a lock; from the question whether the upscaler takes a frame until it is owed. No file, no wait, no line of the log |
| 3 | `Late::mutex_` (`run/late.h`) | whoever asks first | while the value is made, once in a run; from then on nobody takes it |
| 4 | the leaves: `Session`, `FrameWorker` (what is owed; its work), `SharedImages`, `TierNote`, `Upscaler` (the watch's), `Stage` (its state; its waking), `Errands`, `RoleImages` (sets; pictures), `LentMemory`, `ControlPage` (its opening), `FlipPairing`, `PacketRoute`, the TAA's and the last pass's readers, the calibrator, the stores of `control/`, the log | any thread | a few words each; under one nobody calls out of its module, or takes another |

Three stand outside of that order. `Notices::ticks_` is only ever tried, by whoever draws the menu's line: who does not get it leaves. `Fsr31::Host::mutex_` is held
while a server's end is waited for, by the frame worker or a start's thread, neither with a lock then. And the ledger has an order of its own: `FlipLedger`, then
`FrameLedger`; `WriterSearch` is held while it asks what is outside of it, which waits for nothing.

Nobody calls out of a module while holding its lock, or does long work under a lock that one of the three takes. The few calls that go out under the frames'
lock are named in `run/frames.h`. A line of the log that is made under such a lock is written after it: take a `QuietLock`, or make a `LogLater` before
the lock (`base/base.h`). It keeps the lines of everything that is called meanwhile, too. The golden test ends at a line written under the frames' lock.

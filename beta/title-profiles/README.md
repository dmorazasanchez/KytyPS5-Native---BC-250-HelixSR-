# Upscaler profiles

What Kyty has to know of one executable of one game to put its own upscaler and frame generation into it. A profile is data: it holds
addresses, shader hashes and offsets, and decides nothing. A title without one runs as it is, and the menu says that there is no profile.

## Files

| File | What it is | Who uses it |
|---|---|---|
| `<title id>-<version>-<first 12 digits of the executable's SHA-256>.json` | the profile, described below | run script, Decky plugin, Kyty |
| the same with `.calibration.json` | what was measured of the title's TAA, the start of Kyty's own measurement | Kyty (`adapters/calibration`), beside the profile |
| `<name>-render-<preset>.json`, written by the two `*-render-preset.py` | a plan that fixes the render size at the start: bytes in the executable, with `"source_base": "0"`, so that the offsets count from its start and every byte is compared before one is written | run script; the loader applies it |
| `<title id>-<version>.pssr.json` | how the loader opens the game's own PSSR on a base console, described at the end | Kyty (`loader/pssrUnlockFile.h`), run script, Decky plugin |

`tools/upscaler-scan` writes a first version of a profile from the game's files. The rest comes from captures of the running game.

**How one is chosen.** `kytyps5-run.sh` takes the profile whose `game.version` is the game's and whose `game.title_id` or `game.title_ids` has its title
id; of several the one with the executable's hash. It copies the file into `~/.config/KytyPS5-Native/upscaler-profiles/tested` (again when the shipped
one is another; the copy it replaces is kept as `.old`) and names the copy in `KYTY_UPSCALER_PROFILE`; Kyty writes its findings beside it. The shipped
calibration goes there in the same way; `<file>.shipped` notes which one it was, so what Kyty has measured since stays until another one is shipped. A line in
the game's env file wins. Kyty itself reads that one file and knows no title.

**What Kyty checks.** Before anything is replaced: with FSR 3 the `fingerprint`, with a TAA that the pass with the hash runs; then 60 frames whose images
are what the profile says.

**A file from an older Kyty.** `schema_version` says which facts the writer of a file could know. Below 3, the version of this Kyty, a file is used
with what it has; the log has a line `profile_outdated` and the menu's Upscaling page says so, since what is missing may be known by now. So the
emulator, the run script and this folder go to a PC together.

| Version | New in it |
|---|---|
| 3 | `pssr`, `framegen_depth`, `taa.exact_inputs`, `taa.draw_history`, `taa.hudless.ui`, `taa.hudless.hdr_ui_table`: until then Kyty knew these of single titles |
| 1, 2 | the rest |

A new field raises it when a title shipped here would be worse without the field: in all files here, in `kProfileVersion`
(`titles/profileReader.h`) and in the scanner (`SCHEMA_VERSION`). Not for a field that the scripts alone read: they read
the file here, not a copy.

**What has no effect is said.** At the start the log has a line `profile_fields` with every field of `runtime` that nobody knows, that does not hold what is
meant to be there, or that this kind of profile does not use. In the files here there is none, and a test keeps it so (`tests/picture/shippedProfileTests.cpp`);
it also asks that each field has its line below.

## Values

- **path**: `[register, offset, ...]`, how the shader comes to a value. The pair of user data registers holds an address; at each offset but the last a
  pointer is loaded; the value is at the last offset. `[register]` alone: the value is in the registers themselves. At most five offsets.
- **hash**: hex digits in a string; FNV-1a 64 over the first 64 dwords of a shader's code. `KYTY_NATIVE_UPSCALER_LOG_SHADERS=1` logs them.
- **rva**: an offset from where the main executable is mapped. **format**: the number in an image descriptor (71 is RGBA16F, 22 R32F, 29 RG16F, 50
  RGB10A2, 36 RG11B10F). Offsets are in bytes, numbers are decimal.
- Notes for people may stand anywhere: `meaning`, and every name with `note` or `evidence` in it.

## A new title, step by step

1. `python3 -I tools/upscaler-scan/kyty-upscaler-scan scan <game>` writes a file into `~/.config/KytyPS5-Native/upscaler-profiles`. For a game with an
   FSR 3 that the scanner knows it is complete: go on with step 4.
2. A game with a TAA of its own: capture the passes of some frames (`KYTY_PASS_CAPTURE`). `tools/upscaler-scan/taa_detect.py` finds the pass that reads
   its own last output, `isa_paths.py` the paths by which it reads its images.
3. The least that such a profile needs: `game`, `adapter` `taa_static_v1`, `taa.shader_hash`, `taa.color`, `taa.motion`, `taa.output`, and in
   `taa.constants` the buffers that may hold the jitter. Kyty measures the rest in about a minute of play and keeps it beside the profile.
4. Name the file in the game's env file: `KYTY_UPSCALER_PROFILE=<file>`. With `KYTY_NATIVE_UPSCALER_LOG=<file>` the log shows `"event":"profile"` with
   `"usable":1`, or why not; `profile_fields` when a field was not understood; and `runtime_check` with `"verified":1` after 60 frames that are what the
   profile says. Only then is anything replaced; with `taa_static_v1` not before `taa_calibration` says `"how":"measured"` as well.
   (The first of these lines that is missing says where to look: `src/graphics/picture/README.md`, "Add a game".)
5. To ship it: the file name from the table above, `schema_version` of this Kyty, no name of the game, and `picture_tests`, which reads every file here.

"Read by" is Kyty (`src/graphics/picture`) unless it says otherwise.

## Outside `runtime`

| Field | Meaning | Read by |
|---|---|---|
| `schema` | `kyty-upscaler-profile`; without it the file is not looked at | run script, plugin |
| `schema_version` | see above | Kyty |
| `game.title_id`, `game.version` | the title id and version of the executable | run script, plugin, Kyty (for the log) |
| `game.title_ids` | all title ids with this executable, other regions among them | run script, plugin |
| `game.untested_title_ids` | those it was not checked on; the menu marks its options | run script, plugin |
| `game.sha256` | of the executable. A calibration belongs to it and to the TAA's hash | run script, Kyty |
| `capabilities.upscaler.reason` | why there is no `runtime`, in the scanner's words | Kyty, only then |
| all others | what the scanner has seen | nobody |

## `runtime`

`adapter` names the way in, and with it the fields that count:

- `ffx_agc_fsr3upscaler_v1`: the game has FSR 3 of its own.
- `taa_paths_v1`: the game has a TAA of its own, and all of it is known.
- `taa_static_v1`: the same, but only the pass and its images are known. What a run has to show (jitter, motion, exposure, depth) is measured while the
  game runs, or comes from the `.calibration.json`.

| Field | Meaning | Unit, values | Without it |
|---|---|---|---|
| `adapter` | see above | | not usable |
| `pssr.pro_packets` | the PSSR packets the game sends as on a PS5 Pro (`--trinity`) have been checked: Kyty's upscalers may take them | true, false | false |
| `pssr.scene_pass.shader_hash` | a compute pass before PSSR whose constants have the scene's projection; its field of view goes to FSR 3 frame generation | hash | the profile's camera |
| `pssr.scene_pass.constants_pointer` | the pointer to those constants, in the table at registers 0 and 1 | bytes | as without the pass |
| `pssr.scene_pass.projection` | the matrix, in the constants | bytes | as without the pass |
| `framegen_depth.inverted` | the largest depth is the nearest. Only where neither `taa.hlx_flags` nor a calibration says it | true, false | true |
| `framegen_depth.infinite_far` | the projection has no far plane | true, false | false |

### With FSR 3 of its own

Without a field marked *needed* the profile is not usable.

| Field | Meaning | Unit, values | Without it |
|---|---|---|---|
| `module_base` | where Kyty maps the main executable | address | 38654705664 (0x900000000) |
| `executor_return_rvas` | where FSR 3's job executor is returned to from the function that dispatches | rva, 1 to 8 | *needed* |
| `executor_job_slot`, `executor_backend_slot` | the job and the backend in the executor's stack frame | bytes from its frame pointer, below 0 | *needed* |
| `dispatcher_range` | the function that calls the executor | [first rva, end rva] | *needed* |
| `dispatcher_return_rva` | where the executor returns to in it | rva | anywhere in the range |
| `dispatcher_description_slot` | the description of the upscaling in that function's frame | bytes from its frame pointer, below 0 | *needed* |
| `shader_header_range` | the headers of FSR 3's shaders | [first rva, last rva] | *needed* |
| `header_magic` | the first dword of each header | number | 875770417 (0x34333231) |
| `fingerprint` | values in the executable; all are compared | list, not empty | *needed* |
| `fingerprint.rva` | where the value is | rva | the entry is left out |
| `fingerprint.u64_module_rva`, `fingerprint.u32` | what is there: an address in the executable, or a dword | rva, or number | the entry is left out |
| `resolution_controller.kind` | `level_table_override`: the game picks its render size from a table, and Kyty can hold one entry. The menu then offers sizes that change during play. Also read by the run script and the plugin | | the game keeps its sizes |
| `resolution_controller.levels` | the entries of the table | 16 | the same, for each of these fields |
| `resolution_controller.table_rva` | the table: 3840x2160 and down in steps of 128x72, width and height as uint32 | rva | |
| `resolution_controller.renderer_rva` | the renderer's object, which the next three are in | rva | |
| `resolution_controller.override_offset` | the entry that is held, int32; -1: the game chooses | bytes | |
| `resolution_controller.index_offset` | the entry in use, int32 | bytes | |
| `resolution_controller.table_pointer_offset` | the game's pointer to its table | bytes | |
| `resolution_controller.render_size_rva` | the width and height it renders at now | rva | |
| `resolution_controller.scale_pair_rva` | two floats, the bounds of its scale | rva | |

### With a TAA of its own: the pass and its images

| Field | Meaning | Unit, values | Without it |
|---|---|---|---|
| `taa.shader_hash` | the TAA's shader | hash | *needed* |
| `taa.upsampling_shader_hashes` | the same pass while the engine's own TAA upscaling is on; Kyty then turns that on with its upscalers. Also read by the run script and the plugin | hashes, at most 8 | none |
| `taa.color`, `taa.motion`, `taa.output` | the descriptors of its images | paths | *needed* |
| `taa.depth` | the same; null: it reads none | path | see `depth_source` |
| `taa.depth_source` | `depth_target`: the depth image the game drew last, through the descriptor another pass samples it with. `taa_static_v1` does that by itself | | `depth` is needed |
| `taa.formats` (`taa.formats.color`, `taa.formats.depth`, `taa.formats.motion`, `taa.formats.output`) | the formats these images have; a frame with another is refused | format | any |
| `taa.outputs` | for `taa_static_v1`, a TAA that writes two images, the picture and its history, in turn | two paths | `output` alone |
| `taa.history` | with `outputs`: where it reads its history, which shows which of the two that is | paths, the first counts | nothing is replaced |
| `taa.consumer_shader_hash` | the TAA is a draw, and this pass reads its result | hash | it is a dispatch |
| `taa.consumer_shader_hashes` | other passes that read it; only beside the one above | hashes | none |
| `taa.draw_history.view` | where such a draw has the descriptor of its own last picture; it writes the new one as its second target | `[register]`, up to 24 | `[8]` |
| `taa.draw_history.format` | the format of that image; the draw is replaced only when it is this | format | 71 |
| `taa.output_consumer.shader_hash`, `taa.output_consumer.output` | a later dispatch turns the result into the picture the game goes on with, written there: the upscaler takes that pass's place | hash, path | the TAA's place |
| `taa.keep_taa_flag` | a dword that is not 0 while the game needs its own TAA | path | never |
| `taa.exact_inputs.reactive_mask` | the descriptor of an R8 mask the TAA reads, for the upscaler's own. With it an upscaler at the last pass takes only frames whose images have exactly the `formats` (all four needed) and whose jitter was read | path | no mask, looser checks |

### Its numbers

| Field | Meaning | Unit, values | Without it |
|---|---|---|---|
| `taa.jitter.path` | the jitter, two floats | path | *needed* (`taa_static_v1`: measured) |
| `taa.jitter.units` | `uv`: a share of the image; `pixels`: render pixels | | `uv` |
| `taa.jitter.sign` | factors for x and y | two numbers | 1, 1 |
| `taa.motion_vectors` | `uv_current_minus_previous`, `uv_previous_minus_current`, or `ue4_velocity_depth_v1`: moving objects alone, encoded as Unreal Engine 4 does; Kyty fills in the rest from the depth | | *needed* (`taa_static_v1`: measured) |
| `taa.motion_reconstruction.view` | with that kind: the descriptor of the view's constants | path | *needed* with it |
| `taa.motion_reconstruction.clip_to_prev_clip` | the matrix in them | bytes | *needed* with it |
| `taa.motion_reconstruction.velocity_scale`, `taa.motion_reconstruction.velocity_bias` | decode the image: value x scale + bias | numbers | *needed* with it |
| `taa.render_size`, `taa.output_size` | the sizes it works at, two numbers each | paths | the images' sizes |
| `taa.size_units` | `uint32` | | floats |
| `taa.output_scale.path` | the descriptor of a buffer with the exposure the TAA multiplies its result with | path | 1 |
| `taa.output_scale.buffer_offset` | the float in it | bytes | 0 |
| `taa.camera.near`, `taa.camera.far`, `taa.camera.fov` | near and far plane and the vertical field of view, where nothing better is read | world units, radians | 0.1, 10000, 1 |
| `taa.depth_linear` | the depth is a distance; Kyty makes reversed depth of it, with a near plane of 0.1 | true, false | false |
| `taa.hlx_flags` | FidelityFX's creation flags for this input: 1 HDR, 8 inverted depth, 16 no far plane, 32 automatic exposure, 64 dynamic resolution | sum | 89; frame generation: `framegen_depth` |

### What is measured, for `taa_static_v1`

| Field | Meaning | Unit, values | Without it |
|---|---|---|---|
| `taa.constants.buffers` | descriptors of constant buffers that may hold the jitter and the exposure | paths, none in registers | none |
| `taa.constants.tables` | tables that may hold them, by the way to their address | paths | none |
| `taa.constants.buffer_bytes` | how much of each is watched | bytes, 256 to 16384, a multiple of 64 | 2048 |
| `taa.jitter_from_image` | the TAA does not read its jitter: it is the pair of constants that moves with the picture | true, false | false |
| `taa.guide_lines` | the most lines of the copies of depth and motion | 360 to 2160 | 720 |

### The last pass, which scales the picture to the output

With a render size that is fixed at the start, Kyty's upscaler works here: the pass gets the upscaler's picture.

| Field | Meaning | Unit, values | Without it |
|---|---|---|---|
| `taa.upscale_composite.kind` | both read a table and the constants it points to, which begin with the scene's width and height as floats. `scene_ui_bicubic_v1`: the scene's descriptor is in the constants. `table_bicubic_v1`: it is in the table | | no last pass is known |
| `taa.upscale_composite.shader_hash` | the pass, a full-screen draw. Also read by the run script and the plugin: it offers the outputs below 4K | hash | no last pass is known |
| `taa.upscale_composite.scene` | for the first kind, as the next two lines: the scene's descriptor, by way of the constants. So it also says which registers have the table's address and where the pointer to the constants is in it | path of three numbers | no last pass is known |
| `taa.upscale_composite.table_bytes`, `taa.upscale_composite.constants_bytes` | the sizes of the two | bytes, 8 to 64 and 40 to 256 | the same |
| `taa.upscale_composite.inverse_size` | the constants go on with 1 / width and 1 / height | true, false | false |
| `taa.upscale_composite.table_ud` | the pair of registers with the table's address, and this and the next four for the second kind | 0 to 14 | no last pass is known |
| `taa.upscale_composite.table_bytes` | its size | bytes, 40 to 64 | the same |
| `taa.upscale_composite.scene_offset` | the scene's descriptor in it | bytes | the same |
| `taa.upscale_composite.constants_pointer` | the pointer to the constants in it; they begin with the scene's width and height as floats | bytes, a multiple of 8 | the same |
| `taa.upscale_composite.constants_bytes` | their size | bytes, 32 to 256 | the same |
| `taa.upscale_composite.scene_format` | the scene's format | format | 71 |
| `taa.upscale_composite.display_referred` | the scene is encoded for a display: no HDR and no automatic exposure in the upscaler | true, false | false |
| `taa.upscale_composite.draw_counts` | the vertices of the draw | list of 3 to 6 | 4 |
| `taa.upscale_composite.keep_taa_shader_hashes` | passes that need the TAA's result: while one runs the game keeps its TAA (only with `KYTY_UPSCALER_KEEP_TAA_HASHES=1`) | hashes | none |
| `taa.upscale_composite.effects_pass.shader_hash` | the full-screen draw of 3 or 4 vertices before the last pass that puts the scene and the effects made from it (glow, depth of field) together. With it the game's TAA runs, the effects are made from its result, and this draw gets the raw scene for the upscaler (`KYTY_UPSCALER_EFFECTS_FROM_TAA=0`: not). The TAA's colour must have the size of its output, and its format too where the TAA applies no exposure; where it does, the draw gets a copy with the exposure, for which the output must be four half floats (else the upscaler gets the resolved scene). Nothing may be drawn into either between the TAA and this draw: look in a pass capture | hash | the TAA is dropped, and the effects are made from the raw scene: the glow of small lights flickers |
| `taa.upscale_composite.effects_pass.table_ud`, `taa.upscale_composite.effects_pass.table_bytes` | the pair of registers with the address of its table, and all that it reads of that table | 0 to 14; bytes, 32 to 1280 | the pass is not known |
| `taa.upscale_composite.effects_pass.scene_offset` | the scene's descriptor in it: that of the TAA's output | bytes | the same |
| `taa.upscale_composite.effects_pass.scene`, `taa.upscale_composite.effects_pass.root_bytes` | in place of `table_ud` and `scene_offset`, where the registers name a table of pointers and one of them that table: the path to the scene's descriptor (register, pointer, offset), and all that the draw reads of the table of pointers | path of three numbers; bytes, 8 to 64 (`table_bytes` then at most 1216) | the same |
| `taa.upscale_composite.hdr.shader_hash`, `taa.upscale_composite.hdr.scene_format` | the pass the game has instead where it shows HDR, with the same table. Also read by the run script | hash, format | Kyty's upscalers work in SDR only |
| `taa.upscale_composite.hdr.display_referred`, `taa.upscale_composite.hdr.keep_taa_shader_hashes` | as above, for that pass | | false, none |
| `taa.startup_render_presets.patch` | the plans that fix the render size at the start, with `<preset>` in their name; read by the run script and the plugin. Kyty looks whether the object is there | file name | the game keeps its render size |
| `taa.startup_render_presets.game_lines` | the height the game itself renders at with its 4K output, where that is one size. A Scale of the Render resolution is a share of it, and a plan for another output is not larger, since the game plans its memory for it. Read by the run script and the plugin | lines | only a Fixed size becomes a preset |
| `taa.startup_render_presets.generator` | a script in this folder that makes such a plan for an output below 4K (`KYTY_RENDER_PRESET_SCALED=1`): `<preset> <output lines> <file> --version=<game.version>`; it prints the render size. Read by the run script | file name | the plans here, which are for 4K |
| `kind`, `presets`, `render_pair`, `setup` in `taa.startup_render_presets` | the same as numbers in the profile, of which `tools/upscaler-scan/kyty-render-preset` makes a plan; no file here has them | | |

### Frame generation

A frame's picture without its HUD, so that the HUD does not move with the scene. The three ways are described in `adapters/hud/ways.h`.

| Field | Meaning | Unit, values | Without it |
|---|---|---|---|
| `taa.hudless.encoding` | how the last pass gets HUD and scene into the display: `srgb_a2b10g10r10` blends both with sRGB alone; `replay_a2b10g10r10` also maps tones and dithers; `rgba8_composite` draws the scene, and the HUD comes after it | | the HUD moves with the scene |
| `taa.hudless.composite_shader_hash` | that pass | hash | the same |
| `taa.hudless.scene` | where it has the scene's descriptor; with `replay_a2b10g10r10` in registers | path | the same |
| `taa.hudless.ui` | for `replay_a2b10g10r10`: the registers with the HUD's descriptor | `[register]`, up to 24 | `[8]` |
| `taa.hudless.composite_shader_hashes` | for `rgba8_composite`, as all below: the same pass at other output sizes | hashes | none |
| `taa.hudless.hdr_composite_shader_hashes` | the pass where the game shows HDR | hashes | no picture without HUD in HDR |
| `taa.hudless.hdr_ui_blend_shader_hashes` | passes that blend the HUD into the scene before that one | hashes | the HUD comes after it there, too |
| `taa.hudless.hdr_ui_table.bytes` | those passes read through a table at registers 0 and 1: how much of it is read | bytes, 32 to 96 | 96 |
| `taa.hudless.hdr_ui_table.ui_offset` | the HUD's descriptor in it | bytes | 32 |
| `taa.display_mirror_x` | the last pass shows the picture mirrored, left to right: depth and motion are mirrored for frame generation | true, false | false |
| `taa.framegen_cadence` | `dynamic_only`: frame generation works only with the dynamic cadence | | both cadences |

## The game's own PSSR on a base console

`<title id>-<version>.pssr.json` (`"schema": "kyty-pssr-route"`, `"schema_version": 1`) says how one executable is made to send its PSSR packets on a base console
(`KYTY_PSSR_BASE=1`; the method is in `src/loader/pssrUnlock.h`). A title and version have the choice "PSSR" in the menu, the run script and the plugin because
this file is there. Addresses count from the executable's start, as `"0x..."`. All fields are needed but where it says so; a file with one missing or
wrong is not used, and the log names the field (`[pssr-base]`). Before anything is written every byte is compared, and what differs refuses the route.

| Field | What it says |
|---|---|
| `game` | `title_id` and `version`, as in the name. Another region's title id is looked up by the one that `beta/image-options.json` names for it |
| `note` | for people, where the numbers come from. Not needed |
| `without_profile` | no upscaler profile is shipped for the executable: a Kyty upscaler runs on this route or not at all |
| `code_bytes`, `image_bytes` | the size of its first segment, the code, in the file; the size that the image has at least |
| `compares`, `soc` | the `cmp byte [soc], 1` that choose PSSR, and the byte they read; Kyty changes the 1 to 0. Not needed with `patches` |
| `patches` | `at`, and the bytes there `from` and `to`, at most 8, as many as there were. Not needed with `compares` |
| `unchanged` | `at` and `bytes`: code around them that has to be as in the file, or another patch is in the way |
| `render_size` | `"scale_load"`: Kyty sets the render size; `"game"`: the game's dynamic resolution does |
| `scale_load` | with `"scale_load"`: where the PSSR path loads its render scale (`at`), and where Kyty's own load goes on (`resume`) |
| `renderer` | with `"scale_load"`: what the renderer says of itself at each PSSR call. `support` with the bit `support_bit`, `mode` with `mode_value`; width and height of `render`, `post` and `display`; `pool` with `pool_pages` |
| `render_lines` | `min`, `max` and `default` height of the render sizes on this route |
| `output` | width and height of the PSSR context's output |
| `blocks` | how many blocks of 2 MiB the game allocates for the PSSR library (`shared`, `context`), and whether each by itself (`apart`) or in one piece |
| `auto_exposure` | `true`: the packets have no exposure that an upscaler can be told of, so it meters the picture by itself. Not needed |

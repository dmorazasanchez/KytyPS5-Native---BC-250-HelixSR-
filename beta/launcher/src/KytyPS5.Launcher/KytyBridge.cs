// Copyright (C) 2026 SharpEmu Emulator Project; BC-250 frontend adaptation.
// SPDX-License-Identifier: GPL-2.0-or-later
using System.Diagnostics;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Xml;
using System.Xml.Linq;

namespace KytyPS5;

/// <summary>
/// SharpEmu visual frontend -> independently built Kyty native BC-250 emulator.
/// Never mutates SharpEmu's core, the existing Kyty Qt INI, or game files.
/// </summary>
internal static class KytyBridge
{
    internal record Option(string Id, string Label, string Group, string Default, string[]? Choices = null, string? Flag = null, bool Boolean = false)
    {
        public bool IsEnvironment => Id.StartsWith("KYTY_", StringComparison.Ordinal) || Id.StartsWith("ENABLE_LSFGVK", StringComparison.Ordinal);
    }

    public static bool Enabled => true;
    public static string EmulatorPath => Environment.GetEnvironmentVariable("KYTY_SHARP_EMULATOR")
        ?? Path.Combine(AppContext.BaseDirectory, "../emulator/kyty_emulator_native");
    private static string DirectoryRoot => Environment.GetEnvironmentVariable("KYTYPS5_PROFILE_ROOT") ?? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".config", "kyty-sharp-frontend");
    public static IReadOnlyList<Option> Options { get; } = new List<Option>
    {
        new("resolution", "Display / window resolution", "Display", "2560x1440", ["1920x1080","2560x1440","3840x2160","1280x720"]),
        new("fullscreen", "Borderless fullscreen", "Display", "1", ["1","0"], Boolean:true),
        new("hdr", "HDR10 when available", "Display", "auto", ["auto","1","0"]),
        new("KYTY_VRR", "VRR pacing (auto follows Gamescope)", "Display", "auto", ["auto","0","1"]),
        new("KYTY_PRESENT_TILED_IMPORT", "Native tiled display import", "Display", "auto", ["auto","0","1"]),
        new("KYTY_FRAMEGEN_RECONSTRUCT", "PPSA38500 1440p FG edge reconstruction", "Display", "auto", ["auto","0","1"]),
        new("present", "Vulkan present mode", "Display", "Fifo", ["Fifo","Mailbox","Immediate"], "--present-mode"),
        new("vblank", "PS5 virtual refresh (Hz)", "Display", "60", ["30","60","120"], "--vblank-frequency"),
        new("KYTY_FLIP_RATE", "Guest flip divider", "Developer", "auto", ["auto","0","1","2"]),
        new("gpu", "Host GPU index", "Display", "0", ["0","1","2"], "--gpu"),
        new("overlay", "Performance overlay (F2)", "Display", "1", ["1","0"], Boolean:true),
        new("nosplash", "Skip splash and notices", "Display", "1", ["1","0"], Boolean:true),
        new("shaderopt", "Shader optimization", "Display", "Performance", ["Performance","Size","None"], "--shader-optimization-type"),
        new("readbackLinear", "Readback linear images", "Display", "0", ["0","1"], Boolean:true),
        new("readbackTiled", "Readback tiled images", "Display", "0", ["0","1"], Boolean:true),
        new("rawsync", "Synchronize raw image buffers", "Display", "0", ["0","1"], Boolean:true),
        new("tessellation", "Enable tessellation", "Display", "0", ["0","1"], Boolean:true),

        new("nativeRt", "Native ray tracing", "BC-250 Renderer", "0", ["0","1"], Boolean:true),
        new("KYTY_NATIVE_GPU_PM4_MODE", "GPU command translation", "BC-250 Renderer", "upstream", ["fast","upstream"]),
        new("KYTY_NATIVE_GPU_UNRESTRICTED_MEMORY", "GPU memory budget (1=unrestricted)", "BC-250 Renderer", "1", ["1","0"]),
        new("KYTY_NATIVE_GPU_RESIDENCY", "GPU memory residency", "BC-250 Renderer", "partial", ["partial","full"]),
        new("KYTY_NATIVE_GPU_LABEL_WB", "GPU label writebacks (-1=mode default)", "BC-250 Renderer", "-1", ["-1","0","1","2"]),
        new("KYTY_NATIVE_GPU_TABLE_PREFETCH", "PM4 table prefetch (-1=auto)", "BC-250 Renderer", "-1", ["-1","0","1"]),
        new("KYTY_NATIVE_GPU_TABLE_PROMOTE", "Descriptor table promotion (-1=auto)", "BC-250 Renderer", "-1", ["-1","0","1"]),
        new("KYTY_NATIVE_GPU_TABLE_SCAN_DWORDS", "Descriptor scan DWORDs (0=default)", "BC-250 Renderer", "0", ["0","64","96","128"]),
        new("KYTY_NATIVE_GPU_BLOCK_MIB", "GTT block size (MiB)", "BC-250 Renderer", "16", ["16","32","64","128"]),
        new("KYTY_NATIVE_GPU_COHERENT_TYPES", "Coherent memory types", "BC-250 Renderer", "none", ["none","all"]),
        new("KYTY_NATIVE_GPU_GEM", "Native GEM backing", "BC-250 Renderer", "1", ["1","0"]),
        new("KYTY_NATIVE_GPU_PRIMARY", "Native GPU primary renderer", "BC-250 Renderer", "1", ["1","0"]),
        new("KYTY_NATIVE_GPU", "Native GPU override (-1=auto)", "BC-250 Renderer", "-1", ["-1","0","1"]),

        new("KYTY_NATIVE_GPU_KFD_QUEUES", "KFD hardware queues", "GPU / Synchronization", "0", ["0","1"]),
        new("KYTY_NATIVE_GPU_KFD_MEMORY", "KFD memory path", "GPU / Synchronization", "0", ["0","1"]),
        new("KYTY_NATIVE_GPU_KFD_IB", "KFD indirect buffers", "GPU / Synchronization", "0", ["0","1"]),
        new("KYTY_NATIVE_GPU_ACB_RINGS", "ACB rings", "GPU / Synchronization", "0", ["0","1"]),
        new("KYTY_NATIVE_GPU_ACB_DEFER", "Defer ACB", "GPU / Synchronization", "-1", ["-1","0","1"]),
        new("KYTY_NATIVE_GPU_IRQ", "IRQ mode", "GPU / Synchronization", "0", ["0","1"]),
        new("KYTY_NATIVE_GPU_STOCK_IRQ", "Use stock IRQ", "GPU / Synchronization", "0", ["0","1"]),
        new("KYTY_NATIVE_GPU_FLIP_STATS", "Flip diagnostics", "GPU / Synchronization", "1", ["0","1"]),
        new("KYTY_LOD_STATS_MODE", "LOD stats mode", "GPU / Synchronization", "auto", ["auto","banks"]),
        new("KYTY_NATIVE_GPU_SKIP_PS", "Skip Demon's Souls HDR pass (version-specific)", "GPU / Synchronization", "off", ["off","0x208a7ca00","0x208a8e100"]),
        new("KYTY_DEMONS_SCREAM_ASSERT_RECOVERY", "Demon's Souls experimental assert recovery", "GPU / Synchronization", "0", ["0","1"]),
        new("fg_mode", "Lossless Scaling FG (Off / 2x / Adaptive 60 FPS)", "Frame Generation", "off", ["off","fixed","adaptive"]),
        // Native upscaler build: titles whose upscaler interface kyty-upscaler-scan identified (UpscalerProfiles);
        // the runtime selector checks the game's profile, other titles ignore these and keep their own upscaler.
        // "auto": HLX FSR 4 once Kyty has verified the live inputs; frame generation when the title runs below 50 FPS.
        // "hlx_fsr4_full": HLX FSR 4 Full (opt-in; the selector takes HLX FSR 4 when the HelixSR import has no dlls/hlx-full).
        new("upscaler", "Upscaler", "Upscaling", "auto", ["auto","game","qssr","hlx_fsr4","hlx_fsr4_full","hlx_dlss_e"]),
        new("upscale_output", "Upscaled output resolution", "Upscaling", "display", ["display","3840x2160","3200x1800","2560x1440","1920x1080"]),
        new("upscale_preset", "Render resolution preset", "Upscaling", "dynamic",
            ["dynamic","dlaa","ultra_quality","quality","balanced","performance","ultra_performance"]),
        // Kyty's own frame generation (all GTA VI / Yotei / Wolverine backends: FSR 3, Native-motion, MAKO Flow/Game/Dynamic/Program, LSFG).
        new("framegen", "Native frame generation", "Upscaling", "auto",
            ["auto","off","fsr3","native_motion","mako_flow","mako_game","mako_dynamic","mako_program","lsfg"]),
        // GTA VI, Ghost of Yotei, Marvel's Wolverine: "auto" = HelixSR on the game's own PSSR (mfsr2) inputs when available
        // (Marvel's Wolverine: in the tested executable), "taa" = the title's non-PSSR (TAA / FSR 3) inputs, on the TAA core.
        // "auto" is never passed on, so other titles see nothing. "hlx-hdr" asks for PSSR on the base-mode unlock titles.
        new("KYTY_NATIVE_PSSR", "HelixSR inputs", "Upscaling", "auto", ["auto","hlx-hdr","taa"]),

        new("KYTY_BC250_CPU_AFFINITY", "Host CPU affinity", "CPU / Controller", "auto", ["auto","0-3","4-7","0-7"]),
        new("KYTY_BC250_CPU_NICE", "Host CPU nice", "CPU / Controller", "0", ["0","5","10"]),
        new("KYTY_THREAD_LAYOUT", "PS5 CPU thread layout", "CPU / Controller", "1", ["1","host","0"]),
        new("KYTY_THREAD_RT", "Guest real-time thread priorities", "CPU / Controller", "0", ["0","1"]),
        new("KYTY_BC250_AUDIO_TEST", "Demon's Souls audio mix (Original / Dialogue test)", "CPU / Controller", "off", ["off","dialogue"]),
        new("language", "Console language", "CPU / Controller", "1", ["0","1","2","3","4","5"], "--console-language"),
        new("user", "PS5 user name", "CPU / Controller", "Kyty", null, "--user-name"),
        new("userId", "PS5 user ID", "CPU / Controller", "1000", ["1000","1001","1002"], "--user-id"),
        new("volume", "DualSense speaker volume", "CPU / Controller", "50", ["0","25","50","75","100"], "--controller-volume"),
        new("vibration", "DualSense vibration intensity", "CPU / Controller", "100", ["0","25","50","75","100"], "--controller-vibration"),
        new("keyboard", "Keyboard player", "CPU / Controller", "0", ["0","1","2","3","4"], "--keyboard-player"),
        new("mic", "Capture microphone name (optional)", "CPU / Controller", "", null, "--mic"),
        new("lightbar", "DualSense lightbar color (#RRGGBB)", "CPU / Controller", "", null, "--controller-color"),
        new("keymap", "Custom controller mapping (one Control=Input per line)", "CPU / Controller", ""),
        new("amd", "AMD CPU patches", "CPU / Controller", "0", ["0","1"], Boolean:true),

        new("archive_reader", "Archive reader", "Patches / Advanced", "fast", ["fast","compatibility"]),
        new("zswap_shrinker", "Zswap shrinker", "Performance", "auto", ["auto","enabled","disabled"]),
        new("live_graphics", "Live graphics changes (supported games)", "Upscaling", "1", ["1","0"], Boolean:true),
        new("KYTY_NATIVE_GPU_ACB_CUS_PER_SH", "Async compute CUs per shader array (experimental)", "Performance", "0", ["0","2","4","6","8","10","12","14","16"]),
        new("KYTY_APR_DIRECT", "APR direct reads (experimental)", "Performance", "0", ["0","1","2"]),
        new("KYTY_NATIVE_GPU_TRANSLATE_FAST", "Fast PM4 translator (experimental)", "Performance", "0", ["0","1"]),
        new("KYTY_EVENT_FLAG_WAKE_UNLOCKED", "Event flag unlocked wake (experimental)", "Performance", "0", ["0","1"]),
        new("KYTY_SYNC_FASTPATH", "Lockless synchronization (experimental)", "Performance", "0", ["0","1"]),
        new("KYTY_AMM_VA_BATCH", "AMM deferred VA sync batching", "Performance", "1", ["1","0"]),
        new("KYTY_AMM_DEMOTE", "AMM GTT unused block demotion", "Performance", "1", ["1","0"]),
        new("KYTY_AMM_RESIDENT_PACK", "AMM resident packing", "Performance", "1", ["1","0"]),
        new("KYTY_NATIVE_GPU_KEPT_REMAP", "Split 2 MiB kept-part remap", "Performance", "auto", ["auto","1","0"]),
        new("KYTY_VBLANK_LEAD_MS", "Display vblank lead (ms, experimental)", "Performance", "0", ["0","1","2","4","6","8"]),
        new("KYTY_NATIVE_GPU_STREAM_SLICE_DW", "Stream slice dwords (experimental)", "Performance", "0", ["0","10240","20480","40960"]),
        new("KYTY_NATIVE_GPU_STREAM_SLICE_WORK", "Stream slice draw/dispatch work (experimental)", "Performance", "0", ["0","120","240","480"]),
        new("KYTY_NATIVE_GPU_STREAM_SLICE_MS10", "Stream slice tenths of a millisecond (experimental)", "Performance", "0", ["0","20","40","80"]),
        new("KYTY_NATIVE_GPU_STREAM_YIELD", "Yield native stream for presentation (experimental)", "Performance", "0", ["0","1"]),
        new("KYTY_NATIVE_GPU_CTX_PRIORITY", "Native graphics context priority (experimental)", "Performance", "auto", ["auto","normal","low","very_low"]),
        new("patch", "Game patch JSON or XML path (optional)", "Patches / Advanced", ""),
        new("addcont", "DLC directory (optional)", "Patches / Advanced", ""),
        new("shaderlog", "Shader log output", "Patches / Advanced", "Silent", ["Silent","Console","File"], "--shader-log-direction"),
        new("printf", "Guest printf output", "Patches / Advanced", "Silent", ["Silent","Console","File"], "--printf-direction"),
        new("validation", "Vulkan validation (slow)", "Patches / Advanced", "0", ["0","1"], Boolean:true),
        new("shaderValidate", "Shader validation", "Patches / Advanced", "0", ["0","1"], Boolean:true),
        new("gpuAssist", "GPU-assisted validation (very slow)", "Patches / Advanced", "0", ["0","1"], Boolean:true),
        new("commandDump", "GPU command-buffer dumps", "Patches / Advanced", "0", ["0","1"], Boolean:true),
        new("debugDump", "Graphics debug dumps", "Patches / Advanced", "0", ["0","1"], Boolean:true),
        new("profile", "Tracy CPU/GPU profiling", "Patches / Advanced", "0", ["0","1"], Boolean:true),
        new("spirvPrint", "SPIR-V debug printf", "Patches / Advanced", "0", ["0","1"], Boolean:true),
        new("renderdoc", "RenderDoc capture", "Patches / Advanced", "0", ["0","1"], Boolean:true),
        new("network", "Simulated network connected", "Patches / Advanced", "0", ["0","1"], Boolean:true),
        new("playgo", "PlayGo compatibility fallback", "Patches / Advanced", "0", ["0","1"], Boolean:true),
        new("vr", "Virtual-reality headset emulation", "Patches / Advanced", "0", ["0","1"], Boolean:true),
        new("hideCursor", "Hide cursor after inactivity", "Display", "1", ["0","1"], Boolean:true),
        new("noTrophy", "Disable trophy notifications", "Patches / Advanced", "0", ["0","1"], Boolean:true),
        new("trophySeconds", "Trophy notification duration (5–10 s)", "Patches / Advanced", "6", ["5","6","7","8","9","10"], "--trophy-duration"),
        new("shaderFolder", "Shader dump folder", "Patches / Advanced", "", null, "--shader-log-folder"),
        new("bufferFolder", "Command-buffer dump folder", "Patches / Advanced", "", null, "--command-buffer-dump-folder"),
        new("printfFolder", "Guest printf output file", "Patches / Advanced", "", null, "--printf-output-file"),
    }.Concat(ImplementationSettings.Options()).ToArray();

    public static List<string> ImportKytyGameFolders()
    {
        var found = new HashSet<string>(StringComparer.Ordinal);
        var ini = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile),
            ".config", "Kyty", "Kyty.ini");
        if (!File.Exists(ini)) return [];
        var inGames = false;
        foreach (var line in File.ReadLines(ini))
        {
            if (line.StartsWith('[')) { inGames = line.Trim() == "[GameConfigurations]"; continue; }
            if (!inGames) continue;
            var equal = line.IndexOf('=');
            if (equal < 0 || !line[..equal].EndsWith("\\game_path", StringComparison.Ordinal)) continue;
            var directory = line[(equal + 1)..].Trim();
            if ((Directory.Exists(directory) && File.Exists(Path.Combine(directory, "eboot.bin"))) ||
                (GameArchive.IsArchive(directory) && File.Exists(directory)))
                found.Add(directory);
        }
        return found.OrderBy(x => x, StringComparer.Ordinal).ToList();
    }

    public static string ProfileFile(string? titleId, string? ebootPath)
    {
        if (string.IsNullOrWhiteSpace(ebootPath))
            return Path.Combine(DirectoryRoot, "global.json");
        var bytes = SHA256.HashData(Encoding.UTF8.GetBytes(Path.GetFullPath(ebootPath)));
        var tag = Convert.ToHexString(bytes)[..12].ToLowerInvariant();
        var title = string.IsNullOrWhiteSpace(titleId) ? "game" : new string(titleId.Where(char.IsLetterOrDigit).ToArray());
        return Path.Combine(DirectoryRoot, $"{title}-{tag}.json");
    }

    public static Dictionary<string, string> Load(string? titleId, string? gamePath)
    {
        var result = new Dictionary<string, string>(StringComparer.Ordinal);
        foreach (var option in Options) result[option.Id] = option.Default;
        ImportExistingKytyPreferences(result, gamePath);
        // Global settings, then the defaults this package ships for the title (tested settings, read-only), then the
        // user's own choices for this game, which always win.
        var layers = new List<string> { ProfileFile(null, null) };
        var titleDefaults = TitleDefaultsFile(titleId);
        if (titleDefaults is not null && gamePath is not null) layers.Add(titleDefaults);
        var gameProfile = gamePath is null ? null : ProfileFile(titleId, gamePath);
        if (gameProfile is not null) layers.Add(gameProfile);
        foreach (var file in layers.Distinct())
        {
            if (!File.Exists(file)) continue;
            try
            {
                var layer = ParseProfileLayer(File.ReadAllText(file));
                ImplementationSettings.NormalizeLayer(layer);
                if (layer.GetValueOrDefault(ImplementationSettings.DefaultsOnly) == "1")
                    ImplementationSettings.ClearOverrides(result);
                foreach (var (key, value) in layer) result[key] = value;
            }
            catch (Exception error) { Console.Error.WriteLine($"[KytyBridge] Invalid options {file}: {error.Message}"); }
        }
        // A live menu writes only these two values to a per-game sidecar.
        if (gamePath is not null)
        {
            var menu = ProfileFile(titleId, gamePath) + ".menu.json";
            if (File.Exists(menu))
                try
                {
                    var choices = JsonSerializer.Deserialize<Dictionary<string,string>>(File.ReadAllText(menu));
                    if (choices?.TryGetValue("upscaler", out var up) == true && up is "game" or "qssr" or "hlx_fsr4" or "hlx_fsr4_full" or "hlx_dlss_e") result["upscaler"] = up;
                    if (choices?.TryGetValue("framegen", out var fg) == true &&
                        fg is "off" or "fsr3" or "fsr3_dynamic" or "native_motion" or "mako" or "mako_flow" or "mako_game" or "mako_dynamic" or "mako_program" or "lsfg")
                        result["framegen"] = fg;
                }
                catch (Exception error) { Console.Error.WriteLine("[KytyBridge] Invalid menu settings: " + error.Message); }
        }
        // Beta ships opt-in, exact-version cheat plans in a writable per-user directory.
        var bundledPatches = Environment.GetEnvironmentVariable("KYTYPS5_PATCH_ROOT");
        if (string.IsNullOrEmpty(result.GetValueOrDefault("patch")) && gamePath is not null &&
            bundledPatches is not null && Directory.Exists(bundledPatches))
        {
            var match = Directory.EnumerateFiles(bundledPatches, "*.json")
                .FirstOrDefault(p => PatchMatchesGame(p, gamePath, titleId));
            if (match is not null) result["patch"] = match;
        }
        return result;
    }

    private static Dictionary<string, string> ParseProfileLayer(string json)
    {
        var layer = new Dictionary<string, string>(StringComparer.Ordinal);
        using var doc = JsonDocument.Parse(json);
        if (doc.RootElement.ValueKind != JsonValueKind.Object) return layer;
        foreach (var prop in doc.RootElement.EnumerateObject())
        {
            if (prop.Value.ValueKind == JsonValueKind.String)
            {
                layer[prop.Name] = prop.Value.GetString() ?? "";
            }
            else if (prop.Name == "env" && prop.Value.ValueKind == JsonValueKind.Object)
            {
                foreach (var envProp in prop.Value.EnumerateObject())
                    if (envProp.Value.ValueKind == JsonValueKind.String)
                        layer[envProp.Name] = envProp.Value.GetString() ?? "";
            }
        }
        return layer;
    }

    // Read-only compatibility import. The user's Qt profiles and saves are NEVER rewritten.
    private static void ImportExistingKytyPreferences(Dictionary<string, string> output, string? gamePath)
    {
        var config = Environment.GetEnvironmentVariable("XDG_CONFIG_HOME");
        if (string.IsNullOrWhiteSpace(config))
            config = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".config");
        var file = Path.Combine(config, "Kyty", "Kyty.ini");
        if (!File.Exists(file)) return;
        var global = new Dictionary<string, string>();
        var games = new Dictionary<string, Dictionary<string, string>>();
        string section = "";
        foreach (var line in File.ReadLines(file))
        {
            var trimmed = line.Trim();
            if (trimmed.StartsWith('[') && trimmed.EndsWith(']'))
            {
                section = trimmed[1..^1];
                continue;
            }
            var equals = line.IndexOf('=');
            if (equals <= 0) continue;
            var key = line[..equals];
            var value = line[(equals + 1)..];
            if (section == "GlobalConfiguration") global[key] = value;
            if (section != "GameConfigurations") continue;
            var slash = key.IndexOf('\\');
            if (slash < 0) continue;
            var id = key[..slash];
            if (!games.TryGetValue(id, out var entries))
                games[id] = entries = new Dictionary<string, string>();
            entries[key[(slash + 1)..]] = value;
        }
        void Apply(Dictionary<string, string> info)
        {
            string V(string name) => info.GetValueOrDefault(name) ?? "";
            void Set(string name, string key)
            {
                if (info.ContainsKey(name) && output.ContainsKey(key)) output[key] = V(name);
            }
            void Bool(string name, string key)
            {
                if (info.ContainsKey(name)) output[key] = V(name).Equals("true", StringComparison.OrdinalIgnoreCase) ? "1" : "0";
            }
            Set("screen_resolution", "resolution");
            Bool("fullscreen_enabled", "fullscreen");
            Bool("hdr_enabled", "hdr");
            Set("present_mode", "present");
            Set("vblank_frequency", "vblank");
            Set("gpu_index", "gpu");
            Bool("perf_overlay_enabled", "overlay");
            Bool("skip_notice_screen", "nosplash");
            Set("shader_optimization_type", "shaderopt");
            Bool("readback_linear_images", "readbackLinear");
            Bool("readback_tiled_images", "readbackTiled");
            Bool("sync_raw_image_buffers", "rawsync");
            Bool("tessellation_enabled", "tessellation");
            Bool("native_rt", "nativeRt");
            Bool("amd_cpu_enabled", "amd");
            Set("console_language", "language");
            Set("user_name", "user");
            Set("controller_speaker_volume", "volume");
            Set("controller_vibration_intensity", "vibration");
            Set("controller_keyboard_player", "keyboard");
            Set("shader_log_direction", "shaderlog");
            Set("printf_direction", "printf");
            Bool("vulkan_validation_enabled", "validation");
            Set("bc250_cpu_affinity", "KYTY_BC250_CPU_AFFINITY");
            Set("bc250_cpu_nice", "KYTY_BC250_CPU_NICE");
            Set("bc250_residency", "KYTY_NATIVE_GPU_RESIDENCY");
            Set("bc250_label_wb", "KYTY_NATIVE_GPU_LABEL_WB");
            Set("bc250_table_prefetch", "KYTY_NATIVE_GPU_TABLE_PREFETCH");
            Set("bc250_table_promote", "KYTY_NATIVE_GPU_TABLE_PROMOTE");
            Set("bc250_table_scan_dwords", "KYTY_NATIVE_GPU_TABLE_SCAN_DWORDS");
            Set("bc250_block_mib", "KYTY_NATIVE_GPU_BLOCK_MIB");
            Set("bc250_coherent", "KYTY_NATIVE_GPU_COHERENT_TYPES");
            Set("bc250_native_gpu", "KYTY_NATIVE_GPU");
            Set("bc250_kfd_queues", "KYTY_NATIVE_GPU_KFD_QUEUES");
            Set("bc250_acb_rings", "KYTY_NATIVE_GPU_ACB_RINGS");
            Set("bc250_acb_defer", "KYTY_NATIVE_GPU_ACB_DEFER");
            Set("bc250_irq", "KYTY_NATIVE_GPU_IRQ");
            Set("bc250_flip_stats", "KYTY_NATIVE_GPU_FLIP_STATS");
            Set("bc250_lod_stats_mode", "KYTY_LOD_STATS_MODE");
            if (V("bc250_pm4_translation") is "fast" or "upstream-pm4")
                output["KYTY_NATIVE_GPU_PM4_MODE"] = V("bc250_pm4_translation") == "fast" ? "fast" : "upstream";
            if (V("bc250_memory_budget") is "normal" or "unrestricted")
                output["KYTY_NATIVE_GPU_UNRESTRICTED_MEMORY"] = V("bc250_memory_budget") == "normal" ? "0" : "1";
        }
        Apply(global);
        if (gamePath is null) return;
        var folder = Directory.Exists(gamePath) || GameArchive.IsArchive(gamePath) ? gamePath : Path.GetDirectoryName(gamePath);
        if (folder is null) return;
        foreach (var entries in games.Values)
        {
            if (!entries.GetValueOrDefault("game_path", "").Equals(folder, StringComparison.Ordinal)) continue;
            if (entries.GetValueOrDefault("custom_settings", "false") == "true") Apply(entries);
            break;
        }
    }

    // $KYTYPS5_BUNDLE_ROOT/title-defaults/<TITLE ID>.json: the settings this package was tested with for a game.
    public static string? TitleDefaultsFile(string? titleId)
    {
        var bundle = Environment.GetEnvironmentVariable("KYTYPS5_BUNDLE_ROOT");
        if (string.IsNullOrEmpty(bundle) || string.IsNullOrWhiteSpace(titleId) || !titleId.All(char.IsAsciiLetterOrDigit))
            return null;
        var file = Path.Combine(bundle, "title-defaults", titleId + ".json");
        return File.Exists(file) ? file : null;
    }

    public static void Save(string? titleId, string? gamePath, IReadOnlyDictionary<string, string> values, bool clearMenuPreferences = true)
    {
        var file = ProfileFile(titleId, gamePath);
        Directory.CreateDirectory(Path.GetDirectoryName(file)!);
        var temp = file + ".new";
        File.WriteAllText(temp, JsonSerializer.Serialize(values, new JsonSerializerOptions { WriteIndented = true }));
        File.Move(temp, file, overwrite: true);
        if (gamePath is not null && clearMenuPreferences) File.Delete(file + ".menu.json");
    }

    public static Dictionary<string, string> LoadMenuOverrides(string? titleId, string? gamePath)
    {
        var result = new Dictionary<string, string>(StringComparer.Ordinal);
        if (gamePath is null) return result;
        var menu = ProfileFile(titleId, gamePath) + ".menu.json";
        if (!File.Exists(menu)) return result;
        try
        {
            var choices = JsonSerializer.Deserialize<Dictionary<string, string>>(File.ReadAllText(menu));
            if (choices?.TryGetValue("upscaler", out var up) == true && up is "game" or "qssr" or "hlx_fsr4" or "hlx_fsr4_full" or "hlx_dlss_e")
                result["upscaler"] = up;
            if (choices?.TryGetValue("framegen", out var fg) == true &&
                fg is "off" or "fsr3" or "fsr3_dynamic" or "native_motion" or "mako" or "mako_flow" or "mako_game" or "mako_dynamic" or "mako_program" or "lsfg")
                result["framegen"] = fg;
        }
        catch (Exception) { /* Malformed sidecar ignored by Load. */ }
        return result;
    }

    public static bool ClearMenuOverrides(string? titleId, string? gamePath, params string[] keys)
    {
        if (gamePath is null) return false;
        var menu = ProfileFile(titleId, gamePath) + ".menu.json";
        if (!File.Exists(menu)) return false;
        if (keys.Length == 0)
        {
            File.Delete(menu);
            return true;
        }
        try
        {
            var menuValues = JsonSerializer.Deserialize<Dictionary<string, string>>(File.ReadAllText(menu));
            if (menuValues is null) { File.Delete(menu); return true; }
            var removed = false;
            foreach (var k in keys)
                if (menuValues.Remove(k)) removed = true;
            if (!removed) return false;
            if (menuValues.Count == 0)
            {
                File.Delete(menu);
                return true;
            }
            var temp = menu + ".launcher-new";
            File.WriteAllText(temp, JsonSerializer.Serialize(menuValues));
            File.Move(temp, menu, overwrite: true);
            return true;
        }
        catch (JsonException)
        {
            File.Delete(menu);
            return true;
        }
    }

    public static void UpdateProfile(string? titleId, string? gamePath, Action<Dictionary<string, string>> update,
        bool clearMenuPreferences = true, string? menuSetting = null)
    {
        var file = ProfileFile(titleId, gamePath);
        var values = File.Exists(file) ? JsonSerializer.Deserialize<Dictionary<string, string>>(File.ReadAllText(file)) ?? [] : [];
        ImplementationSettings.NormalizeLayer(values);
        update(values);
        Save(titleId, gamePath, values, clearMenuPreferences);
        if (gamePath is not null && menuSetting is not null)
            ClearMenuOverrides(titleId, gamePath, menuSetting);
    }

    internal static XDocument ReadXmlPatch(string path)
    {
        using var reader = XmlReader.Create(path, new XmlReaderSettings { DtdProcessing = DtdProcessing.Prohibit,
            XmlResolver = null, MaxCharactersInDocument = 8*1024*1024 });
        return XDocument.Load(reader);
    }

    public static bool PatchMatchesGame(string patchPath, string gamePath, string? titleId)
    {
        try
        {
            var folder = GameArchive.MetadataFolder(gamePath);
            if (folder is null) return false;
            var paramPath = Path.Combine(folder, "sce_sys", "param.json");
            if (!File.Exists(paramPath)) return false;
            using var param = JsonDocument.Parse(File.ReadAllText(paramPath));
            var actualId = param.RootElement.GetProperty("titleId").GetString();
            var actualVersion = param.RootElement.GetProperty("contentVersion").GetString();
            if (Path.GetExtension(patchPath).Equals(".xml", StringComparison.OrdinalIgnoreCase))
            {
                var xml = ReadXmlPatch(patchPath);
                return titleId is not null && titleId == actualId &&
                    xml.Descendants("ID").Any(x => x.Value.Trim() == actualId) &&
                    xml.Descendants("Metadata").Any(x => (string?)x.Attribute("AppVer") == actualVersion ||
                        (string?)x.Attribute("AppVer") == "mask");
            }
            using var patch = JsonDocument.Parse(File.ReadAllText(patchPath));
            var patchId = patch.RootElement.GetProperty("id").GetString();
            var patchVersion = patch.RootElement.GetProperty("version").GetString();
            return !string.IsNullOrEmpty(titleId) && titleId == actualId &&
                titleId == patchId && actualVersion == patchVersion;
        }
        catch (Exception) { return false; }
    }

    public sealed record Command(string Exe, List<string> Arguments, IReadOnlyDictionary<string, string?> Environment);

    public static async Task<string[]> ListActivitiesAsync(Game game)
    {
        var bundle = Environment.GetEnvironmentVariable("KYTYPS5_BUNDLE_ROOT");
        var backend = bundle is null ? EmulatorPath : Path.Combine(bundle, "emulator", "kyty_emulator_native");
        var info = new ProcessStartInfo(backend) { UseShellExecute = false, RedirectStandardOutput = true };
        info.ArgumentList.Add("--list-activities");
        info.ArgumentList.Add(GameArchive.LaunchPath(game.Path));
        using var process = Process.Start(info) ?? throw new IOException("Could not read the game's activities.");
        var output = await process.StandardOutput.ReadToEndAsync();
        await process.WaitForExitAsync();
        if (process.ExitCode != 0)
            throw new IOException("The native emulator could not read the game's activities.");
        return output.Split('\n', StringSplitOptions.RemoveEmptyEntries);
    }

    public static (int OutputW, int OutputH, int? RenderW, int? RenderH, string Summary) ResolveUpscalingDimensions(
        IReadOnlyDictionary<string, string> values)
    {
        var upOut = values.GetValueOrDefault("upscale_output", "display");
        var disp = values.GetValueOrDefault("resolution", "2560x1440");
        var effectiveOut = upOut == "display" ? disp : upOut;
        var (outW, outH) = effectiveOut switch
        {
            "3840x2160" => (3840, 2160),
            "3200x1800" => (3200, 1800),
            "2560x1440" => (2560, 1440),
            "1920x1080" => (1920, 1080),
            _ => (3840, 2160),
        };
        var preset = values.GetValueOrDefault("upscale_preset", "dynamic");
        double? ratio = preset switch
        {
            "dlaa" => 1.0,
            "ultra_quality" => 1.3,
            "quality" => 1.5,
            "balanced" => 1.7,
            "performance" => 2.0,
            "ultra_performance" => 3.0,
            _ => null,
        };
        if (ratio is null)
            return (outW, outH, null, null, $"Dynamic render  →  {outW} × {outH}");
        // Exact same 128x72 log-scale grid as nativeUpscaler.cpp PresetLevelFor(preset, outH) (levels 0..24)
        var top = (2160 - outH) / 72;
        var best = top;
        var err = 1e9;
        for (var level = top; level <= 24; level++)
        {
            var h = 2160 - 72 * level;
            var e = Math.Abs(Math.Log(((double)outH / h) / ratio.Value));
            if (e < err - 1e-9) { err = e; best = level; }
        }
        var rw = 3840 - 128 * best;
        var rh = 2160 - 72 * best;
        return (outW, outH, rw, rh, $"{rw} × {rh}  →  {outW} × {outH}");
    }

    public static Command Build(string ebootPath, string? titleId, string? activity = null)
    {
        var values = Load(titleId, ebootPath);
        string Value(string id) => values.GetValueOrDefault(id) ?? "";
        // An upstream launch must not inherit the frontend\'s BC-250 experiment defaults.
        var cleanUpstream = Value("KYTY_NATIVE_GPU_PM4_MODE") == "upstream";
        var args = new List<string> { "--game", GameArchive.LaunchPath(ebootPath) };
        var env = new Dictionary<string, string?>(StringComparer.Ordinal)
        {
            ["KYTY_NATIVE_GPU_GEM"] = "1",
            ["KYTY_NATIVE_GPU_PRIMARY"] = "1",
            ["KYTY_NATIVE_GPU_KFD_QUEUES"] = "0",
            ["KYTY_NATIVE_GPU_KFD_MEMORY"] = "0",
            ["KYTY_NATIVE_GPU_KFD_IB"] = "0",
            ["KYTY_NATIVE_GPU_STOCK_IRQ"] = "0",
            ["KYTY_NATIVE_GPU_ACB_RINGS"] = "0",
            ["KYTY_NATIVE_GPU_RESIDENCY"] = "partial",
            ["KYTY_NATIVE_GPU_BLOCK_MIB"] = "16",
            ["KYTY_NATIVE_GPU_COHERENT_TYPES"] = "none",
            ["KYTY_NATIVE_GPU_IRQ"] = "0",
            ["KYTY_NATIVE_GPU_FLIP_STATS"] = "1",
            ["KYTY_LOD_HW_SOCK"] = "/run/kyty-lodhw.sock",
            ["KYTY_NATIVE_GPU_PM4_MODE"] = "fast",
            ["KYTY_NATIVE_GPU_UNRESTRICTED_MEMORY"] = "1",
        };
        foreach (var option in Options)
        {
            var value = Value(option.Id);
            if (option.Id == "KYTY_FLIP_RATE") continue; // Validated below with the opt-in overrides.
            if (option.IsEnvironment)
            {
                // Imported Qt profiles use "auto" and "0" as sentinels. Do not erase
                // BC-250 safety defaults established above: notably RESIDENCY=partial.
                // Removing that value switches GemBacking to eager map-time residency,
                // which can make Demon's Souls 1.007 crash before the renderer starts.
                if (value is "" or "auto" or "-1" or "off" ||
                    (option.Id == "KYTY_NATIVE_GPU_TABLE_SCAN_DWORDS" && value == "0") ||
                    (option.Id == "KYTY_NATIVE_GPU_BLOCK_MIB" && value == "0"))
                    continue;
                env[option.Id] = value;
                continue;
            }
            if (option.Boolean || option.Flag is null) continue;
            if (value.Length > 0) { args.Add(option.Flag); args.Add(value); }
        }

        var resolution = Value("resolution").Split('x', 2);
        if (resolution.Length == 2 &&
            int.TryParse(resolution[0], out var width) && width is >= 640 and <= 7680 &&
            int.TryParse(resolution[1], out var height) && height is >= 480 and <= 4320)
        {
            args.AddRange(["--screen-width", width.ToString(), "--screen-height", height.ToString()]);
        }
        if (Value("fullscreen") == "1") args.Add("--fullscreen");
        env["KYTYPS5_HDR_MODE"] = Value("hdr");
        if (Value("hdr") == "1") args.Add("--hdr");
        if (Value("nativeRt") == "1") args.Add("--native-rt");
        if (activity is not null) args.AddRange(["--launch-activity", activity]);
        if (Value("overlay") == "1") args.Add("--perf-overlay");
        if (Value("nosplash") == "1") args.AddRange(["--no-splash", "--skip-notice-screen"]);
        if (Value("amd") == "1") args.Add("--amd-cpu");
        if (Value("readbackLinear") == "1") args.Add("--readback-linear-images");
        if (Value("readbackTiled") == "1") args.Add("--readback-tiled-images");
        if (Value("rawsync") == "1") args.Add("--sync-raw-image-buffers");
        if (Value("tessellation") == "1") args.Add("--tessellation");
        if (Value("validation") == "1") args.Add("--vulkan-validation");
        foreach (var (id, flag) in new (string, string)[] {
            ("shaderValidate", "--shader-validation"),
            ("gpuAssist", "--gpu-assisted-validation"),
            ("commandDump", "--command-buffer-dump"),
            ("debugDump", "--graphics-debug-dump"),
            ("profile", "--profile"),
            ("spirvPrint", "--spirv-debug-printf"),
            ("renderdoc", "--rd"),
            ("network", "--network-connected"),
            ("playgo", "--playgo-hack"),
            ("vr", "--vr"),
            ("hideCursor", "--hide-cursor"),
            ("noTrophy", "--no-trophy-notifications") })
            if (Value(id) == "1") args.Add(flag);
        foreach (var mapping in Value("keymap").Split('\n', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries))
        {
            if (!mapping.Contains('=') || mapping.Length > 160) continue;
            args.AddRange(["--keymap", mapping]);
        }
        if (File.Exists(Value("patch")) && PatchMatchesGame(Value("patch"), ebootPath, titleId))
            args.AddRange(["--game-patch", Value("patch")]);

        if (!string.IsNullOrWhiteSpace(titleId)) env["KYTY_BC250_TITLE_ID"] = titleId;
        if (Value("KYTY_LOD_STATS_MODE") == "banks") env["KYTY_NATIVE_GPU_LOD_STATS"] = "0";
        // Pass only a narrow presentation-layer choice to the executable selector.
        // Upstream's native GPU flags remain untouched; the selector injects LSFG
        // after filtering all BC-250 experimental renderer overrides.
        var fgMode = Value("fg_mode");
        if (fgMode is not ("off" or "fixed" or "adaptive")) fgMode = "off";
        if (titleId != "PPSA01341")
        {
            env.Remove("KYTY_NATIVE_GPU_SKIP_PS");
            env.Remove("KYTY_DEMONS_SCREAM_ASSERT_RECOVERY");
        }
        // A line = one argument, preserving paths with whitespace without shell evaluation.
        var extraArgs = cleanUpstream ? [] : Value("extraArguments").Split('\n',
            StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries);
        if (!extraArgs.Contains("--addcont-dir"))
        {
            var dlc = Value("addcont");
            if (dlc.Length == 0 && !GameArchive.IsArchive(ebootPath))
                dlc = Path.Combine(GameArchive.MetadataFolder(ebootPath), "addcont");
            if (Directory.Exists(dlc)) args.AddRange(["--addcont-dir", Path.GetFullPath(dlc)]);
        }
        args.AddRange(extraArgs);
        if (!cleanUpstream && values.TryGetValue("extraEnvironment", out var extraEnv))
        {
            foreach (var line in extraEnv.Split('\n', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries))
            {
                var equals = line.IndexOf('=');
                if (equals < 1) continue;
                var key = line[..equals].Trim();
                if (key.All(ch => char.IsAsciiLetterOrDigit(ch) || ch == '_') &&
                    (char.IsAsciiLetter(key[0]) || key[0] == '_'))
                    env[key] = line[(equals + 1)..];
            }
        }

        var root = GameArchive.MetadataFolder(ebootPath);
        var paramFile = root is null ? "" : Path.Combine(root, "sce_sys", "param.json");
        string gameContentVersion = "";
        if ((titleId is "PPSA01341" or GameRuntimeTuning.TitleId) && File.Exists(paramFile))
        {
            try
            {
                using var param = JsonDocument.Parse(File.ReadAllText(paramFile));
                if (param.RootElement.TryGetProperty("contentVersion", out var version) && version.ValueKind == JsonValueKind.String)
                    gameContentVersion = version.GetString() ?? "";
            }
            catch (JsonException) { /* Invalid metadata cannot supply a supported version. */ }
        }
        // Pixel-shader addresses are tied to the exact build. Demon's Souls 1.004's
        // HDR-pass PS (0x208a7ca00) moved in 1.007 to 0x208a8e100.
        if (env.TryGetValue("KYTY_NATIVE_GPU_SKIP_PS", out var skipShader) &&
            !((gameContentVersion == "01.004.000" && skipShader == "0x208a7ca00") ||
              (gameContentVersion == "01.007.000" && skipShader == "0x208a8e100")))
            env.Remove("KYTY_NATIVE_GPU_SKIP_PS");

        if (cleanUpstream)
        {
            // Upstream is an untouched native backend: no overrides, shader skips,
            // KFD=0, GEM changes, workaround toggles, or frame-generation injection.
            foreach (var key in env.Keys.Where(key => key.StartsWith("KYTY_", StringComparison.Ordinal) ||
                key.StartsWith("LSFGVK_", StringComparison.Ordinal) || key == "ENABLE_LSFGVK").ToArray())
                env.Remove(key);
            // Only for the local binary selector; removed BEFORE executing official Kyty.
            env["KYTY_NATIVE_GPU_PM4_MODE"] = "upstream";
        }

        // Only the executable selector sees this recovery toggle. It chooses
        // the separately guarded build; the unmodified upstream ELF never
        // receives any experimental renderer overrides.
        if (titleId == "PPSA01341" && Value("KYTY_DEMONS_SCREAM_ASSERT_RECOVERY") == "1")
        {
            env["KYTY_DEMONS_SCREAM_ASSERT_RECOVERY"] = "1";
            env["KYTY_BC250_TITLE_ID"] = "PPSA01341";
        }
        // Set this AFTER stripping upstream renderer overrides. It is consumed
        // and removed by kyty-conditional-emu.sh before the native ELF starts.
        env["KYTY_SHARP_FG_MODE"] = fgMode;
        env["KYTYPS5_ARCHIVE_READER"] = Value("archive_reader") == "compatibility" ? "compatibility" : "fast";
        env["KYTYPS5_ZSWAP_SHRINKER"] = ZswapShrinker.Normalize(Value("zswap_shrinker"));
        // Explicit Developer overrides for CPU scheduling, VA batching, and memory management survive cleanUpstream.
        env["KYTY_GTA_LIVE_RENDER"] = Value("live_graphics") == "0" ? "0" : "1";
        env["KYTY_YOTEI_LIVE_RENDER"] = env["KYTY_GTA_LIVE_RENDER"];
        var acbCap = Value("KYTY_NATIVE_GPU_ACB_CUS_PER_SH");
        if (acbCap is "2" or "4" or "6" or "8" or "10" or "12" or "14" or "16") env["KYTY_NATIVE_GPU_ACB_CUS_PER_SH"] = acbCap;
        var aprDirect = Value("KYTY_APR_DIRECT");
        if (aprDirect is "1" or "2") env["KYTY_APR_DIRECT"] = aprDirect;
        foreach (var flag in new[] { "KYTY_NATIVE_GPU_TRANSLATE_FAST", "KYTY_EVENT_FLAG_WAKE_UNLOCKED", "KYTY_SYNC_FASTPATH" })
            if (Value(flag) == "1") env[flag] = "1";
        var threadLayout = Value("KYTY_THREAD_LAYOUT");
        if (threadLayout is "host" or "0") env["KYTY_THREAD_LAYOUT"] = threadLayout;
        if (Value("KYTY_THREAD_RT") == "1") env["KYTY_THREAD_RT"] = "1";
        if (Value("KYTY_AMM_VA_BATCH") == "0") env["KYTY_AMM_VA_BATCH"] = "0";
        if (Value("KYTY_AMM_DEMOTE") == "0") env["KYTY_AMM_DEMOTE"] = "0";
        if (Value("KYTY_AMM_RESIDENT_PACK") == "0") env["KYTY_AMM_RESIDENT_PACK"] = "0";
        var keptRemap = Value("KYTY_NATIVE_GPU_KEPT_REMAP");
        if (keptRemap is "0" or "1") env["KYTY_NATIVE_GPU_KEPT_REMAP"] = keptRemap;
        var vblankLead = Value("KYTY_VBLANK_LEAD_MS");
        if (vblankLead is "1" or "2" or "4" or "6" or "8") env["KYTY_VBLANK_LEAD_MS"] = vblankLead;
        var flipRate = Value("KYTY_FLIP_RATE");
        if (flipRate is "0" or "1" or "2") env["KYTY_FLIP_RATE"] = flipRate;
        var sliceDwords = Value("KYTY_NATIVE_GPU_STREAM_SLICE_DW");
        if (sliceDwords is "10240" or "20480" or "40960") env["KYTY_NATIVE_GPU_STREAM_SLICE_DW"] = sliceDwords;
        var sliceWork = Value("KYTY_NATIVE_GPU_STREAM_SLICE_WORK");
        if (sliceWork is "120" or "240" or "480") env["KYTY_NATIVE_GPU_STREAM_SLICE_WORK"] = sliceWork;
        var sliceTime = Value("KYTY_NATIVE_GPU_STREAM_SLICE_MS10");
        if (sliceTime is "20" or "40" or "80") env["KYTY_NATIVE_GPU_STREAM_SLICE_MS10"] = sliceTime;
        if (Value("KYTY_NATIVE_GPU_STREAM_YIELD") == "1") env["KYTY_NATIVE_GPU_STREAM_YIELD"] = "1";
        var contextPriority = Value("KYTY_NATIVE_GPU_CTX_PRIORITY");
        if (contextPriority is "normal" or "low" or "very_low") env["KYTY_NATIVE_GPU_CTX_PRIORITY"] = contextPriority;
        // Narrow title defaults survive the upstream environment reset. The selector checks the title again.
        if (titleId is GameRuntimeTuning.TitleId or "PPSA01547" or "PPSA26344" or "PPSA03671" && Value("KYTY_NATIVE_PSSR") == "taa")
            env["KYTY_NATIVE_PSSR"] = "taa";
        else if (titleId is "PPSA26344" or "PPSA03671" && Value("KYTY_NATIVE_PSSR") == "hlx-hdr")
            env["KYTY_NATIVE_PSSR"] = "hlx-hdr";
        if (titleId is "PPSA12544" or "PPSA36082" && Value("KYTY_NATIVE_GPU_DISPLAY_COPY") is "0" or "1" or "2")
            env["KYTY_NATIVE_GPU_DISPLAY_COPY"] = Value("KYTY_NATIVE_GPU_DISPLAY_COPY");
        if (titleId == "PPSA17599" && Value("KYTY_DIRECT_MEMORY_SHRINK_MB") is "0" or "3072")
            env["KYTY_DIRECT_MEMORY_SHRINK_MB"] = Value("KYTY_DIRECT_MEMORY_SHRINK_MB");
        foreach (var key in new[] { "KYTY_VRR", "KYTY_FRAMEGEN_RECONSTRUCT", "KYTY_PRESENT_TILED_IMPORT", "KYTY_PRESENT_IMPORT_GTT", "KYTY_LIVE_RENDER_SCALE_SYNC", "KYTY_ZAR_DONTNEED" })
            if (Value(key) is "0" or "1") env[key] = Value(key);
        if (Value("KYTY_PRESENT_DCC_IMPORT") is "0" or "1" or "2")
            env["KYTY_PRESENT_DCC_IMPORT"] = Value("KYTY_PRESENT_DCC_IMPORT");
        if (Value("KYTY_PRESENT_DCC_COMPARE") is "0" or "1" or "60" or "600")
            env["KYTY_PRESENT_DCC_COMPARE"] = Value("KYTY_PRESENT_DCC_COMPARE");
        var kfdFlushOnMap = Value("KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP");
        if (kfdFlushOnMap is "0" or "1" or "2" or "3") env["KYTY_NATIVE_GPU_KFD_FLUSH_ON_MAP"] = kfdFlushOnMap;
        var atomicAlign = Value("KYTY_NATIVE_GPU_ATOMIC_ALIGN");
        if (atomicAlign is "0" or "1" or "auto") env["KYTY_NATIVE_GPU_ATOMIC_ALIGN"] = atomicAlign;
        if (Value("KYTY_NATIVE_GPU_MLOCK_EXTERNAL") == "0") env["KYTY_NATIVE_GPU_MLOCK_EXTERNAL"] = "0";
        if (titleId == "PPSA38500" && Value("basic_menu") == "true")
            env["KYTYPS5_BASIC_MENU"] = "1";
        // Experimental PSSR unlock (src/loader/basePssr.h): a private launch environment opts in; the selector and the
        // loader admit only analysed titles and exact executables.
        if (Environment.GetEnvironmentVariable("KYTYPS5_PSSR_UNLOCK") == "1")
            env["KYTYPS5_PSSR_UNLOCK"] = "1";
        // Vice Suite is external and never bundled: the selector checks the title, profile and files again.
        if (titleId == "PPSA38500" && Value("vice_suite") == "true")
        {
            env["KYTYPS5_VICE_SUITE"] = "1";
            var viceDir = Environment.GetEnvironmentVariable("KYTYPS5_VICE_SUITE_DIR");
            if (!string.IsNullOrEmpty(viceDir) && System.IO.Path.IsPathRooted(viceDir))
                env["KYTYPS5_VICE_SUITE_DIR"] = viceDir;
        }
        env["KYTYPS5_MENU_SETTINGS"] = ProfileFile(titleId, ebootPath) + ".menu.json";
        env["KYTYPS5_GRAPHICS_SETTINGS"] = ProfileFile(titleId, ebootPath) + ".graphics.json";
        var hwPrefs = Preferences.Load().Hardware;
        if (hwPrefs.AllowGovernorControl) env["KYTYPS5_GOVERNOR_CONTROL"] = "1";
        if (hwPrefs.FrameGenGpuTiming) env["KYTY_FRAMEGEN_TIMING"] = "1";
        if (hwPrefs.TelemetryLogEnabled)
        {
            var stateRoot = Environment.GetEnvironmentVariable("KYTYPS5_STATE_ROOT")
                ?? System.IO.Path.Combine(
                    Environment.GetEnvironmentVariable("XDG_STATE_HOME")
                        ?? System.IO.Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".local", "state"),
                    "KytyPS5-Beta");
            env["KYTY_TELEMETRY_LOG"] = System.IO.Path.Combine(stateRoot, "logs",
                $"telemetry-{(string.IsNullOrEmpty(titleId) ? "game" : titleId)}-{DateTime.Now:yyyyMMdd-HHmmss}.csv");
        }

        // Upscaling (after the upstream strip, like the FG mode). One unified Render -> Output model:
        // - Effective target output resolution comes from upscale_output (or Display resolution when "display").
        // - Render preset (Native/DLAA, Ultra Quality, Quality, Balanced, Performance, Ultra Performance) is computed
        //   relative to that chosen output resolution, then upscaled directly to it in one HLX pass.
        // - When HLX is active with 3200x1800 or 2560x1440, the PS5 window stays 4K while KYTY_UPSCALE_OUTPUT=1800|1440
        //   runs HLX at the chosen output resolution; for 1920x1080, both window and KYTY_UPSCALE_OUTPUT=1080 are set.
        // - When Upscaler = Game default, the chosen output resolution is applied directly to --screen-width/--screen-height.
        var upscaler = Value("upscaler");
        var preset = Value("upscale_preset");
        var kind = upscaler is "qssr" or "hlx_fsr4" or "hlx_fsr4_full" or "hlx_dlss_e" or "auto" ? upscaler : "game";
        var upscaleOutput = Value("upscale_output");
        var effectiveOutput = upscaleOutput == "display" ? Value("resolution") : upscaleOutput;
        var hlxOutput = kind != "game"
            ? effectiveOutput switch { "3200x1800" => "1800", "2560x1440" => "1440", "1920x1080" => "1080", _ => "" }
            : "";
        if (upscaleOutput is "3840x2160" or "3200x1800" or "2560x1440" or "1920x1080")
        {
            var index = args.IndexOf("--screen-width");
            if (index >= 0 && index + 3 < args.Count) args.RemoveRange(index, 4);
            var keep4kWindow = kind != "game" && upscaleOutput is "3200x1800" or "2560x1440";
            var size = (keep4kWindow ? "3840x2160" : upscaleOutput).Split('x');
            args.AddRange(["--screen-width", size[0], "--screen-height", size[1]]);
        }
        else if (kind != "game" && effectiveOutput is "3200x1800" or "2560x1440")
        {
            var index = args.IndexOf("--screen-width");
            if (index >= 0 && index + 3 < args.Count) args.RemoveRange(index, 4);
            args.AddRange(["--screen-width", "3840", "--screen-height", "2160"]);
        }
        if (upscaler is "qssr" or "hlx_fsr4" or "hlx_fsr4_full" or "hlx_dlss_e" or "auto" || hlxOutput.Length > 0 ||
            preset is "dlaa" or "ultra_quality" or "quality" or "balanced" or "performance" or "ultra_performance")
        {
            env["KYTY_NATIVE_UPSCALER_BUILD"] = "1";
            env["KYTY_UPSCALER"] = kind;
            env["KYTY_UPSCALE_PRESET"] = preset.Length > 0 ? preset : "dynamic";
            if (hlxOutput.Length > 0) env["KYTY_UPSCALE_OUTPUT"] = hlxOutput;
        }
        var framegen = Value("framegen");
        // A 720p display has no PPSA38500 FG mode. Keep an explicit supported HLX target independent of window size.
        if (titleId == GameRuntimeTuning.TitleId && effectiveOutput == "1280x720") framegen = "off";
        if (framegen is "fsr3" or "auto" or "native_motion" or "mako" or "mako_flow" or "mako_game" or "mako_dynamic" or "mako_program" or "lsfg")
        {
            env["KYTY_NATIVE_UPSCALER_BUILD"] = "1";
            env.TryAdd("KYTY_UPSCALER", kind);
            env.TryAdd("KYTY_UPSCALE_PRESET", preset.Length > 0 ? preset : "dynamic");
            switch (framegen)
            {
                case "native_motion":
                    env["KYTY_FRAMEGEN"] = "fsr3";
                    env["KYTY_FRAMEGEN_BACKEND"] = "native-motion";
                    break;
                case "mako":
                case "mako_flow":
                    env["KYTY_FRAMEGEN"] = "mako";
                    env["KYTY_MAKO_FG_VARIANT"] = "flow";
                    break;
                case "mako_game":
                    env["KYTY_FRAMEGEN"] = "mako";
                    env["KYTY_MAKO_FG_VARIANT"] = "game";
                    break;
                case "mako_dynamic":
                    env["KYTY_FRAMEGEN"] = "mako_dynamic";
                    env["KYTY_MAKO_FG_VARIANT"] = "flow";
                    break;
                case "mako_program":
                    env["KYTY_FRAMEGEN"] = "mako";
                    env["KYTY_MAKO_FG_VARIANT"] = "program";
                    break;
                case "lsfg":
                    env["KYTY_FRAMEGEN"] = "lsfg";
                    break;
                default:
                    env["KYTY_FRAMEGEN"] = framegen;
                    break;
            }
        }
        else if (env.ContainsKey("KYTY_NATIVE_UPSCALER_BUILD"))
        {
            env["KYTY_FRAMEGEN"] = "off";
        }

        ImplementationSettings.Apply(values, env, titleId,
            cleanUpstream && GameRuntimeTuning.SupportsVersion(titleId, gameContentVersion));

        var exe = EmulatorPath;
        if (!File.Exists(exe)) throw new FileNotFoundException("BC-250 Kyty emulator executable not found", exe);
        var nice = Value("KYTY_BC250_CPU_NICE");
        var affinity = Value("KYTY_BC250_CPU_AFFINITY");
        if (affinity is "0-3" or "4-7" or "0-7" && File.Exists("/usr/bin/taskset"))
        {
            args.InsertRange(0, ["-c", affinity, exe]);
            exe = "/usr/bin/taskset";
        }
        if (nice is "5" or "10" && File.Exists("/usr/bin/nice"))
        {
            args.InsertRange(0, ["-n", nice, exe]);
            exe = "/usr/bin/nice";
        }
        // The selector needs the title for archived games too, before it strips renderer overrides.
        if (GameArchive.IsArchive(ebootPath) && !string.IsNullOrWhiteSpace(titleId))
            env["KYTY_BC250_TITLE_ID"] = titleId;
        return new Command(exe, args, env);
    }
}

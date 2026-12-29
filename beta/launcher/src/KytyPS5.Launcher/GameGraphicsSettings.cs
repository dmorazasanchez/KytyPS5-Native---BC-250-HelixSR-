using System.Globalization;
using System.Text.Json;
using System.Text.Json.Nodes;
using System.Xml.Linq;

namespace KytyPS5;

internal enum GraphicsApplyMode
{
    Live,
    ReloadRequired,
    RestartRequired,
}

internal enum GraphicsControlKind
{
    Toggle,
    Selector,
    FloatSlider,
    IntSlider,
}

internal sealed record GraphicsSettingDefinition(
    string Id,
    string Category,
    string Label,
    string Description,
    GraphicsControlKind Kind,
    GraphicsApplyMode ApplyMode,
    string[]? Choices = null,
    double MinValue = 0.0,
    double MaxValue = 1.0,
    double Step = 1.0,
    double StepSeed = 0.0,
    string UnitSuffix = "",
    double? VerifiedStaticOriginal = null,
    ulong[]? WatchedRvas = null,
    string[]? ConflictingCheatNames = null);

internal sealed record GameGraphicsProfile(
    string TitleId,
    string Version,
    string GameName,
    string[] Categories,
    IReadOnlyList<GraphicsSettingDefinition> Settings);

internal sealed record GraphicsRuntimeStatusItem(
    bool EffectiveKnown,
    string EffectiveLabel,
    double? EffectiveValue,
    bool OriginalKnown,
    string OriginalLabel,
    double? OriginalValue,
    bool PendingRestart,
    bool Overwritten,
    bool Conflict,
    string ConflictReason);

internal sealed class GraphicsRuntimeStatus
{
    public string ConflictSummary { get; init; } = "";
    public Dictionary<string, GraphicsRuntimeStatusItem> Settings { get; init; } = new(StringComparer.Ordinal);
}

internal sealed record GraphicsConflictReport(
    string Summary,
    Dictionary<string, string> SettingConflicts);

/// <summary>
/// Independent per-game graphics settings definitions, shared persistence (.graphics.json),
/// verified original-value resolution, last-known-working recovery, and cheat conflict detection.
/// </summary>
internal static class GameGraphicsSettings
{
    private static readonly IReadOnlyList<GameGraphicsProfile> Profiles =
    [
        BuildGtaViProfile(),
        BuildGtaViEuProfile(),
        BuildYoteiProfile(),
        BuildDemonsSoulsProfile(),
        BuildAstroBotProfile(),
        BuildWolverineProfile(),
    ];

    public static GameGraphicsProfile? FindProfile(string? titleId, string? version)
    {
        if (string.IsNullOrWhiteSpace(titleId) || string.IsNullOrWhiteSpace(version)) return null;
        return Profiles.FirstOrDefault(p =>
            p.TitleId.Equals(titleId.Trim(), StringComparison.OrdinalIgnoreCase) &&
            p.Version.Equals(version.Trim(), StringComparison.Ordinal));
    }

    public static GameGraphicsProfile? FindProfileForTitle(string? titleId)
    {
        if (string.IsNullOrWhiteSpace(titleId)) return null;
        return Profiles.FirstOrDefault(p =>
            p.TitleId.Equals(titleId.Trim(), StringComparison.OrdinalIgnoreCase));
    }

    public static string ConfigPath(string? titleId, string? gamePath) =>
        KytyBridge.ProfileFile(titleId, gamePath) + ".graphics.json";

    public static string LastWorkingPath(string configPath) => configPath + ".last-working.json";
    public static string StatusPath(string configPath) => configPath + ".status.json";

    public static bool ValuesEqual(GraphicsSettingDefinition def, double a, double b)
    {
        if (def.Kind == GraphicsControlKind.FloatSlider)
            return Math.Abs(a - b) <= Math.Max(1e-3, def.Step * 0.15);
        return Math.Round(a) == Math.Round(b);
    }

    public static double Clamp(GraphicsSettingDefinition def, double value)
    {
        if (def.Kind == GraphicsControlKind.Toggle) return value >= 0.5 ? 1.0 : 0.0;
        if (def.Kind == GraphicsControlKind.Selector)
        {
            var max = Math.Max(0, (def.Choices?.Length ?? 1) - 1);
            return Math.Clamp((int)Math.Round(value), 0, max);
        }
        value = Math.Clamp(value, def.MinValue, def.MaxValue);
        if (def.Kind == GraphicsControlKind.IntSlider) return Math.Round(value);
        if (def.Step > 0.0)
        {
            value = def.MinValue + Math.Round((value - def.MinValue) / def.Step) * def.Step;
            value = Math.Clamp(value, def.MinValue, def.MaxValue);
        }
        return Math.Round(value * 1000.0) / 1000.0;
    }

    public static string FormatRawValue(GraphicsSettingDefinition def, double value)
    {
        return def.Kind switch
        {
            GraphicsControlKind.Toggle => value >= 0.5 ? "On" : "Off",
            GraphicsControlKind.Selector => FormatChoiceRaw(def, (int)Math.Round(value)),
            GraphicsControlKind.IntSlider => ((int)Math.Round(value)).ToString(CultureInfo.InvariantCulture) + def.UnitSuffix,
            GraphicsControlKind.FloatSlider => (def.Step >= 1.0
                ? value.ToString("0", CultureInfo.InvariantCulture)
                : value.ToString("0.00", CultureInfo.InvariantCulture)) + def.UnitSuffix,
            _ => value.ToString(CultureInfo.InvariantCulture),
        };
    }

    private static string FormatChoiceRaw(GraphicsSettingDefinition def, int index)
    {
        if (def.Choices is not null && index >= 0 && index < def.Choices.Length)
            return def.Choices[index];
        return index.ToString(CultureInfo.InvariantCulture);
    }

    /// <summary>
    /// Returns ONLY a verified original value (captured from the running game's active mode on this exact
    /// Title ID + version, or statically verified in the unpatched executable independent of mode).
    /// NEVER guesses or falls back to StepSeed.
    /// </summary>
    public static double? ResolveVerifiedOriginal(GraphicsSettingDefinition def, GraphicsRuntimeStatus? status)
    {
        if (status is not null && status.Settings.TryGetValue(def.Id, out var item) &&
            item.OriginalKnown && item.OriginalValue.HasValue)
        {
            return item.OriginalValue.Value;
        }
        return def.VerifiedStaticOriginal;
    }

    /// <summary>
    /// Formats a Toggle/Selector option with " (Default)" appended strictly to the verified original option,
    /// even when another option is currently selected.
    /// </summary>
    public static string FormatOptionLabel(GraphicsSettingDefinition def, int optionIndex, double? verifiedOriginal)
    {
        var label = def.Kind == GraphicsControlKind.Toggle
            ? (optionIndex == 0 ? "Off" : "On")
            : FormatChoiceRaw(def, optionIndex);
        if (verifiedOriginal.HasValue && ValuesEqual(def, optionIndex, verifiedOriginal.Value))
            return label + " (Default)";
        return label;
    }

    public static string FormatSelectedValue(
        GraphicsSettingDefinition def,
        bool hasOverride,
        double value,
        double? verifiedOriginal)
    {
        if (!hasOverride)
        {
            if (verifiedOriginal.HasValue)
                return FormatRawValue(def, verifiedOriginal.Value) + " (Default)";
            return "Unchanged";
        }
        var raw = FormatRawValue(def, value);
        if (verifiedOriginal.HasValue && ValuesEqual(def, value, verifiedOriginal.Value))
            return raw + " (Default)";
        return raw;
    }

    public static Dictionary<string, double> LoadOverrides(GameGraphicsProfile profile, string configPath)
    {
        var result = new Dictionary<string, double>(StringComparer.Ordinal);
        if (string.IsNullOrWhiteSpace(configPath) || !File.Exists(configPath)) return result;
        try
        {
            using var doc = JsonDocument.Parse(File.ReadAllBytes(configPath));
            var root = doc.RootElement;
            if (root.ValueKind != JsonValueKind.Object) return result;
            if (root.TryGetProperty("title_id", out var tid) && tid.ValueKind == JsonValueKind.String &&
                !profile.TitleId.Equals(tid.GetString(), StringComparison.OrdinalIgnoreCase))
                return result;
            if (root.TryGetProperty("version", out var ver) && ver.ValueKind == JsonValueKind.String &&
                !string.IsNullOrEmpty(ver.GetString()) &&
                !profile.Version.Equals(ver.GetString(), StringComparison.Ordinal))
                return result;
            if (!root.TryGetProperty("values", out var values) || values.ValueKind != JsonValueKind.Object)
                return result;

            var byId = profile.Settings.ToDictionary(s => s.Id, StringComparer.Ordinal);
            foreach (var prop in values.EnumerateObject())
            {
                if (!byId.TryGetValue(prop.Name, out var def)) continue;
                double parsed;
                if (prop.Value.ValueKind == JsonValueKind.True) parsed = 1.0;
                else if (prop.Value.ValueKind == JsonValueKind.False) parsed = 0.0;
                else if (prop.Value.ValueKind == JsonValueKind.Number && prop.Value.TryGetDouble(out var n)) parsed = n;
                else continue;
                result[def.Id] = Clamp(def, parsed);
            }
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or JsonException)
        {
            Console.Error.WriteLine($"[GameGraphicsSettings] Could not read {configPath}: {e.Message}");
        }
        return result;
    }

    public static void SaveOverrides(
        GameGraphicsProfile profile,
        string configPath,
        IReadOnlyDictionary<string, double> overrides,
        bool updateLastWorkingIfMissing = false)
    {
        var dir = Path.GetDirectoryName(configPath);
        if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);

        var valuesNode = new JsonObject();
        foreach (var def in profile.Settings)
        {
            if (!overrides.TryGetValue(def.Id, out var raw)) continue;
            var val = Clamp(def, raw);
            valuesNode[def.Id] = def.Kind switch
            {
                GraphicsControlKind.Toggle => JsonValue.Create(val >= 0.5),
                GraphicsControlKind.Selector or GraphicsControlKind.IntSlider => JsonValue.Create((int)Math.Round(val)),
                GraphicsControlKind.FloatSlider => JsonValue.Create(Math.Round(val * 1000.0) / 1000.0),
                _ => JsonValue.Create(val),
            };
        }

        var root = new JsonObject
        {
            ["schema"] = "kyty-graphics-settings-v1",
            ["title_id"] = profile.TitleId,
            ["version"] = profile.Version,
            ["values"] = valuesNode,
        };
        var text = root.ToJsonString(new JsonSerializerOptions { WriteIndented = true }) + "\n";
        WriteTextAtomic(configPath, text);

        if (updateLastWorkingIfMissing)
        {
            var lw = LastWorkingPath(configPath);
            if (!File.Exists(lw)) WriteTextAtomic(lw, text);
        }
    }

    public static void RestoreDefaults(GameGraphicsProfile profile, string configPath)
    {
        SaveOverrides(profile, configPath, new Dictionary<string, double>(StringComparer.Ordinal), updateLastWorkingIfMissing: false);
    }

    public static bool TryRecoverLastWorking(
        GameGraphicsProfile profile,
        string configPath,
        out Dictionary<string, double> recovered,
        out string message)
    {
        recovered = new Dictionary<string, double>(StringComparer.Ordinal);
        var lw = LastWorkingPath(configPath);
        if (!File.Exists(lw))
        {
            message = "No last-known-working snapshot saved yet for this game.";
            return false;
        }
        try
        {
            using var doc = JsonDocument.Parse(File.ReadAllBytes(lw));
            var root = doc.RootElement;
            if (!root.TryGetProperty("title_id", out var tid) ||
                !profile.TitleId.Equals(tid.GetString(), StringComparison.OrdinalIgnoreCase) ||
                !root.TryGetProperty("version", out var ver) ||
                !profile.Version.Equals(ver.GetString(), StringComparison.Ordinal))
            {
                message = "Last-known-working snapshot does not match this game version.";
                return false;
            }
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or JsonException)
        {
            message = "Could not read last-known-working snapshot: " + e.Message;
            return false;
        }

        recovered = LoadOverrides(profile, lw);
        SaveOverrides(profile, configPath, recovered, updateLastWorkingIfMissing: false);
        message = "Recovered last-known-working configuration.";
        return true;
    }

    public static GraphicsRuntimeStatus? LoadRuntimeStatus(GameGraphicsProfile profile, string configPath)
    {
        var path = StatusPath(configPath);
        if (!File.Exists(path)) return null;
        try
        {
            using var doc = JsonDocument.Parse(File.ReadAllBytes(path));
            var root = doc.RootElement;
            if (root.ValueKind != JsonValueKind.Object) return null;
            if (!root.TryGetProperty("title_id", out var tid) ||
                !profile.TitleId.Equals(tid.GetString(), StringComparison.OrdinalIgnoreCase))
                return null;
            if (!root.TryGetProperty("version", out var ver) ||
                !profile.Version.Equals(ver.GetString(), StringComparison.Ordinal))
                return null;

            var map = new Dictionary<string, GraphicsRuntimeStatusItem>(StringComparer.Ordinal);
            if (root.TryGetProperty("settings", out var settings) && settings.ValueKind == JsonValueKind.Object)
            {
                foreach (var prop in settings.EnumerateObject())
                {
                    var obj = prop.Value;
                    if (obj.ValueKind != JsonValueKind.Object) continue;
                    var effKnown = obj.TryGetProperty("effective_known", out var ek) && ek.ValueKind == JsonValueKind.True;
                    var effStr = obj.TryGetProperty("effective", out var es) && es.ValueKind == JsonValueKind.String ? es.GetString() ?? "" : "";
                    double? effVal = obj.TryGetProperty("effective_value", out var ev) && ev.ValueKind == JsonValueKind.Number && ev.TryGetDouble(out var edn) ? edn : null;
                    if (!effKnown && effStr.Length > 0) effKnown = true;

                    var origKnown = obj.TryGetProperty("original_known", out var ok) && ok.ValueKind == JsonValueKind.True;
                    var origStr = obj.TryGetProperty("original", out var os) && os.ValueKind == JsonValueKind.String ? os.GetString() ?? "" : "";
                    double? origVal = obj.TryGetProperty("original_value", out var ov) && ov.ValueKind == JsonValueKind.Number && ov.TryGetDouble(out var odn) ? odn : null;

                    var pendingRestart = obj.TryGetProperty("pending_restart", out var pr) && pr.ValueKind == JsonValueKind.True;
                    var overwritten = obj.TryGetProperty("overwritten", out var ow) && ow.ValueKind == JsonValueKind.True;
                    var conflict = obj.TryGetProperty("conflict", out var cf) && cf.ValueKind == JsonValueKind.True;
                    var conflictReason = obj.TryGetProperty("conflict_reason", out var cr) && cr.ValueKind == JsonValueKind.String ? cr.GetString() ?? "" : "";

                    map[prop.Name] = new GraphicsRuntimeStatusItem(
                        effKnown, effStr, effVal,
                        origKnown, origStr, origVal,
                        pendingRestart, overwritten, conflict, conflictReason);
                }
            }
            var summary = root.TryGetProperty("conflict_summary", out var cs) && cs.ValueKind == JsonValueKind.String
                ? cs.GetString() ?? ""
                : "";
            return new GraphicsRuntimeStatus { ConflictSummary = summary, Settings = map };
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or JsonException)
        {
            Console.Error.WriteLine($"[GameGraphicsSettings] Invalid status sidecar {path}: {e.Message}");
            return null;
        }
    }

    public static GraphicsConflictReport DetectConflicts(GameGraphicsProfile profile, string? patchPath)
    {
        var conflicts = new Dictionary<string, string>(StringComparer.Ordinal);
        var summaryParts = new List<string>();
        if (string.IsNullOrWhiteSpace(patchPath) || !File.Exists(patchPath))
            return new GraphicsConflictReport("", conflicts);

        var enabledMods = new List<(string Name, List<(ulong Rva, ulong Size)> Ranges)>();
        try
        {
            if (patchPath.EndsWith(".xml", StringComparison.OrdinalIgnoreCase))
            {
                var doc = XDocument.Load(patchPath);
                foreach (var meta in doc.Descendants("Metadata"))
                {
                    var isEnabled = string.Equals((string?)meta.Attribute("isEnabled"), "true", StringComparison.OrdinalIgnoreCase);
                    if (!isEnabled) continue;
                    var name = (string?)meta.Attribute("Name") ?? "XML patch";
                    var ranges = new List<(ulong, ulong)>();
                    foreach (var line in meta.Descendants("Line"))
                    {
                        var addrStr = (string?)line.Attribute("Address");
                        var valStr = (string?)line.Attribute("Value") ?? "";
                        if (TryParseHex(addrStr, out var addr))
                        {
                            var rva = addr >= 0x400000ul ? addr - 0x400000ul : addr;
                            var clean = new string(valStr.Where(Uri.IsHexDigit).ToArray());
                            var size = (ulong)Math.Max(1, clean.Length / 2);
                            ranges.Add((rva, size));
                        }
                    }
                    enabledMods.Add((name, ranges));
                }
            }
            else
            {
                using var doc = JsonDocument.Parse(File.ReadAllBytes(patchPath));
                var root = doc.RootElement;
                ulong sourceBase = 0;
                if (root.TryGetProperty("source_base", out var sb) && sb.ValueKind == JsonValueKind.String)
                    TryParseHex(sb.GetString(), out sourceBase);
                if (root.TryGetProperty("mods", out var mods) && mods.ValueKind == JsonValueKind.Array)
                {
                    foreach (var mod in mods.EnumerateArray())
                    {
                        if (mod.ValueKind != JsonValueKind.Object) continue;
                        var enabled = !mod.TryGetProperty("enabled", out var en) || en.ValueKind == JsonValueKind.True;
                        if (!enabled) continue;
                        var name = mod.TryGetProperty("name", out var nm) && nm.ValueKind == JsonValueKind.String
                            ? nm.GetString() ?? "Cheat"
                            : "Cheat";
                        var ranges = new List<(ulong, ulong)>();
                        if (mod.TryGetProperty("memory", out var mem) && mem.ValueKind == JsonValueKind.Array)
                        {
                            foreach (var entry in mem.EnumerateArray())
                            {
                                if (entry.ValueKind != JsonValueKind.Object) continue;
                                var offStr = entry.TryGetProperty("offset", out var off) ? off.GetString() : null;
                                var onStr = entry.TryGetProperty("on", out var on) ? on.GetString() : "";
                                if (TryParseHex(offStr, out var rawOff))
                                {
                                    var rva = rawOff >= sourceBase ? rawOff - sourceBase : rawOff;
                                    var size = (ulong)Math.Max(1, (onStr?.Length ?? 0) / 2);
                                    ranges.Add((rva, size));
                                }
                            }
                        }
                        enabledMods.Add((name, ranges));
                    }
                }
            }
        }
        catch (Exception e)
        {
            Console.Error.WriteLine($"[GameGraphicsSettings] Could not scan patch {patchPath} for conflicts: {e.Message}");
            return new GraphicsConflictReport("", conflicts);
        }

        if (profile.TitleId.Equals("PPSA38500", StringComparison.OrdinalIgnoreCase) ||
            profile.TitleId.Equals("PPSA01547", StringComparison.OrdinalIgnoreCase))
        {
            var bloomOn = enabledMods.Any(m => m.Name.Equals("No Bloom", StringComparison.OrdinalIgnoreCase));
            var flareOn = enabledMods.Any(m => m.Name.Equals("No lens flare", StringComparison.OrdinalIgnoreCase));
            if (bloomOn && flareOn)
            {
                var sharedRva = profile.TitleId.Equals("PPSA01547", StringComparison.OrdinalIgnoreCase) ? "0x97323f" : "0xa727e9";
                summaryParts.Add($"VI-Patch note: active cheats 'No Bloom' and 'No lens flare' share {sharedRva} (kept separate from Graphics Settings).");
            }
        }

        foreach (var def in profile.Settings)
        {
            string? reason = null;
            if (def.WatchedRvas is { Length: > 0 })
            {
                foreach (var rva in def.WatchedRvas)
                {
                    foreach (var mod in enabledMods)
                    {
                        if (mod.Ranges.Any(r => rva >= r.Rva && rva < r.Rva + r.Size))
                        {
                            reason = $"Overlaps active cheat: {mod.Name}";
                            break;
                        }
                    }
                    if (reason is not null) break;
                }
            }
            if (reason is null && def.ConflictingCheatNames is { Length: > 0 })
            {
                foreach (var cname in def.ConflictingCheatNames)
                {
                    var hit = enabledMods.FirstOrDefault(m => m.Name.Equals(cname, StringComparison.OrdinalIgnoreCase));
                    if (!string.IsNullOrEmpty(hit.Name))
                    {
                        reason = $"Overridden by active cheat: {hit.Name}";
                        break;
                    }
                }
            }
            if (reason is not null) conflicts[def.Id] = reason;
        }

        return new GraphicsConflictReport(string.Join("  ", summaryParts), conflicts);
    }

    private static bool TryParseHex(string? text, out ulong value)
    {
        value = 0;
        if (string.IsNullOrWhiteSpace(text)) return false;
        var s = text.Trim();
        if (s.StartsWith("0x", StringComparison.OrdinalIgnoreCase)) s = s[2..];
        return ulong.TryParse(s, NumberStyles.HexNumber, CultureInfo.InvariantCulture, out value);
    }

    private static void WriteTextAtomic(string path, string content)
    {
        var tmp = path + ".new";
        File.WriteAllText(tmp, content);
        File.Move(tmp, path, overwrite: true);
    }

    private static GameGraphicsProfile BuildGtaViProfile() => BuildGtaViProfileCore(
        "PPSA38500", "01.002.001", "PPSA38500",
        lodScale: "0xd796908", smallCull: "0xa97b700", vehicleBias: "0xb03b7d0",
        lodFade: "0xc684298..0xc6842b0", lightCutoff: "0xb536620 / 0xb536624",
        damageModels: "0xd0b5180",
        texLod: "0xc38ce00", maxTexUpgrades: "0xa97b6fc",
        dirShadow: "0x3f74417", softShadow: "0xbe86d14", whs: "0xbe87758/75c",
        shadowParticle: "0xbe85dec", shadowAlpha: "0xbe85ddd",
        grassShadow: "0xc08bb18 / 0xbe863d8", dsssBase: "0xbe87678",
        reflMap: "0x3f73f1f", reflClip: "0xa921c5c",
        volRaymarch: "0xbe44d68", volLighting: "0xbe44d6c",
        alphaTrans: "0xa919c0e / 0xa919c48", particleQual: "0xa97b704 / 0xe794acc", particleLight: "0xe794ad0",
        waterRefl: "0x386d2ff / 0x386d309", waterLight: "0x386d31b", waterTess: "0x386d334",
        treeTess: "0xc08bb1d", treeQual: "0xbf2b010 / 0xa9200e8", imposterQual: "0xbf2b014 / 0xa9200e0",
        terrain: "0xbe8472c", tessScale: "0xa91d250", deepsurface: "0xa91d24c", sss: "0xbf1fee1",
        pedFur: "0xc036ce0", hairQual: "0x3f74467", hairSim: "0x3f7446d", decal: "0xd3fb78c", ambient: "0xd0b548c",
        bvh: "0x3f7444f", rtDynShadow: "0xbe77800", rtLodShadow: "0x2f2e07d",
        timecycle: "0xd79c65c",
        motionBlur: "0xc62c3ec", motionBlurScale: "0xc62c3f4",
        sharpenEn: "0xbf0e53f", sharpenInt: "0xbf0e548",
        lodLockRvas: [0x623a11b, 0x623a24b, 0x623a25c, 0x623a264, 0x623a289, 0x623a291, 0x623a2b7, 0x623a2d6,
            0x623a2e7, 0x623a306, 0x623a337, 0x623a359, 0x623a367],
        dirShadowRvas: [0x3f74417],
        reflMapRvas: [0x3f73f11, 0x3f73f1f],
        waterReflRvas: [0x386d2ff, 0x386d309],
        waterLightRvas: [0x386d31b],
        waterTessRvas: [0x386d334],
        hairQualRvas: [0x3f74467],
        hairSimRvas: [0x3f7446d],
        giRvas: [0x2998c33, 0x62fee1f, 0x630e948, 0x6326444],
        bvhRvas: [0x3f7444f],
        rtDynShadowRvas: [0x41bc678],
        rtDirRvas: [0x2f2dc61, 0x2f2e066, 0x2f2f0a4, 0x2f2f0bb, 0x2f2fae2, 0x4239630],
        rtLocRvas: [0x2f2fa6b, 0x41bc618, 0x41bc686, 0x4239637],
        rtLodShadowRvas: [0x2f2e07d],
        mbRvas: [0x38ec0ef, 0x38ec232, 0x4067792, 0x64bbf36],
        mbsRvas: [0x38ec0ef, 0x38ec232]);

    private static GameGraphicsProfile BuildGtaViEuProfile() => BuildGtaViProfileCore(
        "PPSA01547", "01.003.001", "PPSA01547",
        lodScale: "0xd6b2348", smallCull: "0xa8d2170", vehicleBias: "0xaf961e0",
        lodFade: "0xc59ea58..0xc59ea70", lightCutoff: "0xb4932e0 / 0xb4932e4",
        damageModels: "0xcfd0ac0",
        texLod: "0xc2f0c20", maxTexUpgrades: "0xa8d216c",
        dirShadow: "0x3d1e2d8", softShadow: "0xbde3ab4", whs: "0xbde44f8/4fc",
        shadowParticle: "0xbde2b8c", shadowAlpha: "0xbde2b7d",
        grassShadow: "0xbfe8ee8 / 0xbde3178", dsssBase: "0xbde4418",
        reflMap: "0x3d1ddd2", reflClip: "0xa87dedc",
        volRaymarch: "0xbda1b18", volLighting: "0xbda1b1c",
        alphaTrans: "0xa875e8e / 0xa875ec8", particleQual: "0xa8d2174 / 0xe6b11ec", particleLight: "0xe6b11f0",
        waterRefl: "0x23d49ef / 0x23d49f9", waterLight: "0x23d4a0b", waterTess: "0x23d4a24",
        treeTess: "0xbfe8eed", treeQual: "0xbe87e90 / 0xa87c368", imposterQual: "0xbe87e94 / 0xa87c360",
        terrain: "0xbde14cc", tessScale: "0xa8794d0", deepsurface: "0xa8794cc", sss: "0xbe7cd61",
        pedFur: "0xbf93c40", hairQual: "0x3d1e328", hairSim: "0x3d1e32e", decal: "0xd3170cc", ambient: "0xcfd0dcc",
        bvh: "0x3d1e310", rtDynShadow: "0xbdd45a0", rtLodShadow: "0x2eaba7d",
        timecycle: "0xd6b813c",
        motionBlur: "0xc546a5c", motionBlurScale: "0xc546a64",
        sharpenEn: "0xbe6b3bf", sharpenInt: "0xbe6b3c8",
        lodLockRvas: [0x61476f8, 0x6147828, 0x6147839, 0x6147841, 0x6147866, 0x614786e, 0x6147894, 0x61478b3,
            0x61478c4, 0x61478e3, 0x6147914, 0x6147936, 0x6147944],
        dirShadowRvas: [0x3d1e2d8],
        reflMapRvas: [0x3d1ddc4, 0x3d1ddd2],
        waterReflRvas: [0x23d49ef, 0x23d49f9],
        waterLightRvas: [0x23d4a0b],
        waterTessRvas: [0x23d4a24],
        hairQualRvas: [0x3d1e328],
        hairSimRvas: [0x3d1e32e],
        giRvas: [0x28821c3, 0x620e6ff, 0x621e228, 0x6235d24],
        bvhRvas: [0x3d1e310],
        rtDynShadowRvas: [0x2238f88],
        rtDirRvas: [0x2eab661, 0x2eaba66, 0x2eacaa4, 0x2eacabb, 0x2ead4e2, 0x40b8957],
        rtLocRvas: [0x2ead46b, 0x2238f28, 0x2238f96, 0x40b895e],
        rtLodShadowRvas: [0x2eaba7d],
        mbRvas: [0x37cf7ef, 0x37cf932, 0x3f53ac2, 0x63d20f6],
        mbsRvas: [0x37cf7ef, 0x37cf932]);

    private static GameGraphicsProfile BuildGtaViProfileCore(
        string titleId, string version, string gameName,
        string lodScale, string smallCull, string vehicleBias,
        string lodFade, string lightCutoff, string damageModels,
        string texLod, string maxTexUpgrades,
        string dirShadow, string softShadow, string whs,
        string shadowParticle, string shadowAlpha,
        string grassShadow, string dsssBase,
        string reflMap, string reflClip,
        string volRaymarch, string volLighting,
        string alphaTrans, string particleQual, string particleLight,
        string waterRefl, string waterLight, string waterTess,
        string treeTess, string treeQual, string imposterQual,
        string terrain, string tessScale, string deepsurface, string sss,
        string pedFur, string hairQual, string hairSim, string decal, string ambient,
        string bvh, string rtDynShadow, string rtLodShadow,
        string timecycle,
        string motionBlur, string motionBlurScale,
        string sharpenEn, string sharpenInt,
        ulong[] lodLockRvas, ulong[] dirShadowRvas, ulong[] reflMapRvas,
        ulong[] waterReflRvas, ulong[] waterLightRvas, ulong[] waterTessRvas,
        ulong[] hairQualRvas, ulong[] hairSimRvas,
        ulong[] giRvas, ulong[] bvhRvas, ulong[] rtDynShadowRvas,
        ulong[] rtDirRvas, ulong[] rtLocRvas,
        ulong[] rtLodShadowRvas, ulong[] mbRvas, ulong[] mbsRvas) => new(
        TitleId: titleId,
        Version: version,
        GameName: gameName,
        Categories:
        [
            "LOD & Draw Distance",
            "Texture Streaming",
            "Shadows",
            "Reflections & Volumetrics",
            "Water",
            "Vegetation, Terrain & Hair",
            "Ray Tracing",
            "Post-Processing",
        ],
        Settings:
        [
            // 1. LOD & Draw Distance
            new("lod_scale", "LOD & Draw Distance", "Geometry LOD Scale",
                $"Scales world geometry LOD switch distance live ({lodScale}). Lower improves CPU/GPU frame time; higher extends detail.",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 0.50, 1.50, 0.05, 1.00, "x"),
            new("small_cull_threshold", "LOD & Draw Distance", "Small Object Cull Threshold",
                $"Screen-size culling threshold for small objects ({smallCull}). Higher culls distant small props sooner.",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 0.50, 3.00, 0.10, 1.00, "x"),
            new("vehicle_lod_bias", "LOD & Draw Distance", "Vehicle LOD Bias",
                $"Bias applied to vehicle mesh LOD selection ({vehicleBias}).",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, -1.00, 2.00, 0.10, 0.00, ""),
            new("lod_fade_distance", "LOD & Draw Distance", "LOD Fade Transition Distance",
                $"Coherently scales all 7 LOD fade bands (HD through SLOD4, {lodFade}).",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 5.0, 40.0, 2.5, 20.0, "m"),
            new("light_cutoff_distance", "LOD & Draw Distance", "Local Light Draw Distance",
                $"Cutoff distance for local lights and light shadows ({lightCutoff}).",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 200.0, 1500.0, 50.0, 1000.0, "m"),
            new("damage_models", "LOD & Draw Distance", "Damage Models",
                $"Enables or disables vehicle & world damage model deformation ({damageModels}).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("lod_lock", "LOD & Draw Distance", "Lock Timecycle LOD Multipliers (1.0x)",
                "Prevents area/timecycle presets from lowering terrain, grass and environment LOD below 1.0x (13 code sites).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.RestartRequired, null, 0.0, 1.0, 1.0, 0.0, "",
                VerifiedStaticOriginal: 0.0,
                WatchedRvas: lodLockRvas),

            // 2. Texture Streaming
            new("tex_lod_scale", "Texture Streaming", "Texture LOD Distance Scale",
                $"Atomically scales all 13 TexLodScale bands (Global through SLOD4, {texLod}) after engine init.",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 0.50, 1.50, 0.10, 1.00, "x"),
            new("max_tex_upgrades", "Texture Streaming", "Max Texture Upgrades / Frame",
                $"Number of streaming texture mip upgrades processed per frame ({maxTexUpgrades}).",
                GraphicsControlKind.IntSlider, GraphicsApplyMode.Live, null, 1.0, 16.0, 1.0, 5.0, ""),
            new("manual_mip_bias", "Texture Streaming", "Manual Mip Bias",
                "GPU texture mip bias override (struct +0xde4). 0.00 = stock/auto; negative values (-0.50 to -1.20) sharpen textures at 1080p->4K.",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, -2.00, 1.00, 0.10, 0.00, ""),

            // 3. Shadows
            new("directional_shadow_map", "Shadows", "Directional Shadow Map Size",
                $"Sets DirectionalShadowQuality tier in ApplySettings ({dirShadow}). Affects shadow map GPU allocation.",
                GraphicsControlKind.Selector, GraphicsApplyMode.RestartRequired,
                ["Low (1280)", "Medium (1536)", "High (2048)", "Ultra (4096)"], 0, 3, 1, 1, "",
                WatchedRvas: dirShadowRvas),
            new("soft_shadow_filter", "Shadows", "Soft Shadow Filter Quality",
                $"Runtime soft-shadow filter kernel ({softShadow}: 2=Low, 7=Med, 11=High, 12=Ultra).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Low (2)", "Medium (7)", "High (11)", "Ultra (12)"], 0, 3, 1, 3, ""),
            new("world_height_shadows", "Shadows", "World Height Shadows",
                $"Coherently updates world height shadow cascade count (1..8) and distance (50..400m) ({whs}).",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 0.0, 1.0, 0.25, 0.0, ""),
            new("shadow_particle", "Shadows", "Particle Shadows",
                $"Enables or disables shadow casting from particles ({shadowParticle}).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("shadow_alpha_tinted", "Shadows", "Alpha-Tinted Shadows",
                $"Enables or disables alpha-tinted shadow rendering ({shadowAlpha}).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("lighting_quality", "Shadows", "Lighting Quality",
                "Direct runtime lighting quality tier (struct +0xc78).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Low", "Medium", "High", "Ultra"], 0, 3, 1, 1, ""),
            new("shadow_grass_shadows", "Shadows", "Grass Shadows",
                $"Grass shadow casting tier ({grassShadow}).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Off", "Medium", "High", "Ultra"], 0, 3, 1, 1, ""),
            new("directional_screen_space_shadows", "Shadows", "Screen-Space Contact Shadows",
                $"Directional screen-space contact shadow cascade quality (struct +0xcd0 / {dsssBase}).",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 0.0, 1.0, 0.25, 0.0, ""),

            // 4. Reflections & Volumetrics
            new("reflection_map_size", "Reflections & Volumetrics", "Environment Reflection Map",
                $"Sets environment reflection cubemap size in ApplySettings ({reflMap}: 128 vs 256).",
                GraphicsControlKind.Selector, GraphicsApplyMode.RestartRequired,
                ["Low (128)", "High (256)"], 0, 1, 1, 1, "",
                WatchedRvas: reflMapRvas),
            new("reflection_tree_clip", "Reflections & Volumetrics", "Reflection Tree Clip Distance",
                $"Distance beyond which trees are clipped in reflections ({reflClip}).",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 0.5, 10.0, 0.5, 2.5, "m"),
            new("volumetrics_raymarch", "Reflections & Volumetrics", "Volumetrics Raymarch Quality",
                $"Runtime volumetric fog & cloud raymarch tier ({volRaymarch}).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Low", "Medium", "High", "Ultra"], 0, 3, 1, 1, ""),
            new("volumetrics_lighting", "Reflections & Volumetrics", "Volumetrics Lighting Quality",
                $"Runtime volumetric lighting tier ({volLighting}).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Low", "Medium", "High", "Ultra"], 0, 3, 1, 1, ""),
            new("alpha_transmission", "Reflections & Volumetrics", "Alpha Transmission",
                $"Enables or disables alpha-blended light transmission pass ({alphaTrans}).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("particle_quality", "Reflections & Volumetrics", "Particle Quality",
                $"Particle simulation and emitter quality tier ({particleQual}).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Low", "Medium", "High", "Ultra"], 0, 3, 1, 1, ""),
            new("particle_lighting_quality", "Reflections & Volumetrics", "Particle Lighting Quality",
                $"Particle lighting resolution tier ({particleLight}).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Low", "Medium", "High", "Ultra"], 0, 3, 1, 1, ""),

            // 5. Water
            new("water_reflection_res", "Water", "Water Reflection Resolution",
                $"Water reflection render target resolution ({waterRefl}).",
                GraphicsControlKind.Selector, GraphicsApplyMode.RestartRequired,
                ["Low (512x256)", "High (1024x512)", "Ultra (2048x1024)"], 0, 2, 1, 1, "",
                WatchedRvas: waterReflRvas),
            new("water_lighting_quality", "Water", "Water Surface Lighting",
                $"Enables or disables water surface lighting pass ({waterLight}).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.RestartRequired, null, 0, 1, 1, 1, "",
                WatchedRvas: waterLightRvas),
            new("water_tessellation_quality", "Water", "Water Tessellation Quality",
                $"Water mesh tessellation detail tier ({waterTess}).",
                GraphicsControlKind.Selector, GraphicsApplyMode.RestartRequired,
                ["Low", "Medium", "High", "Ultra"], 0, 3, 1, 2, "",
                WatchedRvas: waterTessRvas),

            // 6. Vegetation, Terrain & Hair
            new("tree_tessellation", "Vegetation, Terrain & Hair", "Tree Tessellation",
                $"Enables or disables tree trunk/branch tessellation ({treeTess}).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 0, ""),
            new("tree_quality", "Vegetation, Terrain & Hair", "Tree Quality",
                $"Tree canopy LOD & shading tier ({treeQual}).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Low", "Medium", "High", "Ultra"], 0, 3, 1, 1, ""),
            new("imposter_quality", "Vegetation, Terrain & Hair", "Imposter Quality",
                $"Distant tree/building imposter LOD tier ({imposterQual}).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Low / Medium", "High", "Ultra"], 0, 2, 1, 0, ""),
            new("terrain_quality", "Vegetation, Terrain & Hair", "Terrain Quality",
                $"Runtime terrain detail quality tier ({terrain}).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Low", "Medium", "High", "Ultra"], 0, 3, 1, 1, ""),
            new("tessellation_scale", "Vegetation, Terrain & Hair", "Tessellation Scale",
                $"Runtime geometric tessellation scale factor ({tessScale}).",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 0.0, 1.5, 0.25, 1.0, "x"),
            new("deepsurface_quality", "Vegetation, Terrain & Hair", "Deepsurface Deformation Quality",
                $"Mud, sand, and terrain surface deformation quality ({deepsurface}).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Low", "Medium", "High", "Ultra"], 0, 3, 1, 2, ""),
            new("subsurface_scatter", "Vegetation, Terrain & Hair", "Subsurface Scattering",
                $"Character skin/foliage subsurface scattering quality ({sss}).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Reduced", "Full"], 0, 1, 1, 1, ""),
            new("ped_fur_lod_dist", "Vegetation, Terrain & Hair", "Character Fur / Hair LOD Distance",
                $"Distance at which character fur/hair simplifies ({pedFur}).",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 5.0, 40.0, 2.5, 23.0, "m"),
            new("fur_display_quality", "Vegetation, Terrain & Hair", "Fur Display Quality",
                "Character fur shell display quality tier (struct +0xcd8).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Low", "Medium", "High", "Ultra"], 0, 3, 1, 1, ""),
            new("hair_quality", "Vegetation, Terrain & Hair", "Hair Strand Quality",
                $"Sets HairQuality strand rendering pool & detail tier in ApplySettings ({hairQual}).",
                GraphicsControlKind.Selector, GraphicsApplyMode.RestartRequired,
                ["Low", "Medium", "High", "Ultra"], 0, 3, 1, 1, "",
                WatchedRvas: hairQualRvas),
            new("hair_sim_quality", "Vegetation, Terrain & Hair", "Hair Simulation Quality",
                $"Sets HairSimulationQuality iteration tier in ApplySettings ({hairSim}).",
                GraphicsControlKind.Selector, GraphicsApplyMode.RestartRequired,
                ["Low (6/40)", "Medium (7/80)", "High (8/100)", "Ultra (10/120)"], 0, 3, 1, 1, "",
                WatchedRvas: hairSimRvas),
            new("decal_quality", "Vegetation, Terrain & Hair", "Decal Quality",
                $"Runtime surface decal quality tier ({decal}).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Low", "Medium", "High", "Ultra"], 0, 3, 1, 2, ""),
            new("ambient_lighting_quality", "Vegetation, Terrain & Hair", "Ambient Lighting Quality",
                $"Runtime ambient lighting tier ({ambient}).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Low", "Medium", "High", "Ultra"], 0, 3, 1, 1, ""),

            // 7. Ray Tracing
            new("global_illumination_quality", "Ray Tracing", "RT Global Illumination (RTGI)",
                "Ray-traced Global Illumination quality tier across 4 readers. Lowering cuts RT GPU load while keeping water/PSSR intact.",
                GraphicsControlKind.Selector, GraphicsApplyMode.RestartRequired,
                ["Low", "Medium", "High", "Ultra"], 0, 3, 1, 1, "",
                WatchedRvas: giRvas),
            new("bvh_quality", "Ray Tracing", "RT BVH Geometry Quality",
                $"Sets ray-tracing BVH acceleration structure quality tier in ApplySettings ({bvh}). Preserves native RT.",
                GraphicsControlKind.Selector, GraphicsApplyMode.RestartRequired,
                ["Low", "Medium", "High", "Ultra"], 0, 3, 1, 1, "",
                WatchedRvas: bvhRvas),
            new("rt_dynamic_shadows", "Ray Tracing", "RT Dynamic Shadows",
                $"Enables or disables dynamic ray-traced shadows runtime flag ({rtDynShadow}).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, "",
                WatchedRvas: rtDynShadowRvas),
            new("rt_directional_shadows", "Ray Tracing", "RT Directional Shadows",
                "Ray-traced sun/directional shadows tier across 6 reader sites.",
                GraphicsControlKind.Selector, GraphicsApplyMode.RestartRequired,
                ["Off", "Low", "High", "Ultra"], 0, 3, 1, 1, "",
                WatchedRvas: rtDirRvas),
            new("rt_local_shadows", "Ray Tracing", "RT Local Shadows",
                "Ray-traced local light shadows tier across 4 reader sites.",
                GraphicsControlKind.Selector, GraphicsApplyMode.RestartRequired,
                ["Off", "Low", "High", "Ultra"], 0, 3, 1, 1, "",
                WatchedRvas: rtLocRvas),
            new("rt_lod_light_shadows", "Ray Tracing", "RT LOD Light Shadows",
                $"Controls ray-traced shadows on distant LOD lights ({rtLodShadow}).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.RestartRequired, null, 0, 1, 1, 1, "",
                WatchedRvas: rtLodShadowRvas),

            // 8. Post-Processing
            new("timecycle_quality", "Post-Processing", "Timecycle Quality",
                $"Timecycle atmosphere and post-processing quality tier ({timecycle} / struct +0xde0).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Low", "Medium", "High", "Ultra"], 0, 3, 1, 1, ""),
            new("motion_blur", "Post-Processing", "Motion Blur",
                $"Runtime motion blur enable toggle ({motionBlur}). Detects conflict with VI-Patch No Motion Blur.",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, "",
                WatchedRvas: mbRvas,
                ConflictingCheatNames: ["No Motion Blur"]),
            new("motion_blur_scale", "Post-Processing", "Motion Blur Strength",
                $"Runtime motion blur intensity scale ({motionBlurScale}). Detects conflict with VI-Patch No Motion Blur.",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 0.0, 1.5, 0.10, 1.0, "x",
                WatchedRvas: mbsRvas,
                ConflictingCheatNames: ["No Motion Blur"]),
            new("sharpen_enabled", "Post-Processing", "In-Game Sharpening",
                $"Runtime post-process sharpening toggle ({sharpenEn}).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("sharpen_intensity", "Post-Processing", "Sharpening Intensity",
                $"Runtime post-process sharpening strength ({sharpenInt}).",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 0.0, 1.0, 0.05, 0.15, ""),
        ]);

    private static GameGraphicsProfile BuildYoteiProfile() => new(
        TitleId: "PPSA26344",
        Version: "02.002.000",
        GameName: "Ghost of Yōtei",
        Categories:
        [
            "Scalability Ladder",
            "Geometry & LOD",
            "Shadows",
            "Lighting & Ray Tracing",
        ],
        Settings:
        [
            new("ladder_preset", "Scalability Ladder", "Quality Ladder Preset (Safe Rows 0-15)",
                "Updates safe scalability rows 0-15 live in writable .data (0x20382e0). Rows 16-21 excluded to prevent disappearing character geometry.",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["Row 0 - Full", "Row 4 - High", "Row 8 - Medium", "Row 11 - Balanced", "Row 15 - Performance"],
                0, 4, 1, 0, "",
                WatchedRvas: [0x0c47c1b, 0x16278ec, 0x13c2591, 0x13a8aae]),
            new("lod_scale", "Geometry & LOD", "Geometry LOD Scale",
                "Independent geometry LOD multiplier applied live across safe scalability rows (0x20382e0 +0x04).",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 0.10, 1.00, 0.10, 1.00, "x",
                WatchedRvas: [0x16278ec]),
            new("dynamic_detail_reduce", "Geometry & LOD", "Detail Reduction Flag",
                "Engine scalability detail-reduction switch (0x20382e0 +0x00; Off on Row 0, On on Rows 1-15).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 0, "",
                WatchedRvas: [0x12388c7, 0x1636736]),
            new("sun_shadow_views_delta", "Shadows", "Sun Shadow Views",
                "Independent sun shadow cascade/view count reduction (0x20382e0 +0x08 added to base 4 views).",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["4 Views (+0)", "3 Views (-1)", "2 Views (-2)", "1 View (-3)"], 0, 3, 1, 0, "",
                WatchedRvas: [0x13c2591]),
            new("small_caster_cull", "Shadows", "Small Shadow Caster Cull",
                "Independent threshold for culling small shadow casters (0x20382e0 +0x0c; 0.00=Off, 0.20=Performance).",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 0.00, 0.20, 0.05, 0.00, "",
                WatchedRvas: [0x13a8aae]),
            new("rtgi_disable", "Lighting & Ray Tracing", "Force RTGI Off (Avoid 364 MB Arena)",
                "Redirects all 10 verified RTGI flag reads to constant zero (0x1a4e666). Unpatched executable keeps game RTGI behavior.",
                GraphicsControlKind.Toggle, GraphicsApplyMode.RestartRequired, null, 0, 1, 1, 0, "",
                VerifiedStaticOriginal: 0.0,
                WatchedRvas: [0x11062d4, 0x11064ba, 0x11091fa, 0x13eeb8c, 0x0c17bc0, 0x0c18652, 0x0c31e4e, 0x0c36d52, 0x0c36d78, 0x0c36de0]),
        ]);

    private static GameGraphicsProfile BuildDemonsSoulsProfile() => new(
        TitleId: "PPSA01341",
        Version: "01.007.000",
        GameName: "Demon's Souls",
        Categories:
        [
            "Shadows",
            "Atmosphere & Lighting",
            "Post-Processing",
        ],
        Settings:
        [
            new("sun_shadows", "Shadows", "Sun / Cascade Shadows",
                "Direct sun directional cascade shadows (r_enableCascadeShadows).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("contact_shadows", "Shadows", "Contact Shadows",
                "Screen-space contact shadows (r_contactShadowsEnabled).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("torch_shadows", "Shadows", "Torch / Spot Shadows",
                "Local torch and spot-light shadows (r_enableSpotShadows).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("volumetric_fog", "Atmosphere & Lighting", "Volumetric Fog",
                "Volumetric fog pass (fog_enable).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("bloom", "Post-Processing", "Bloom",
                "Post-process HDR bloom (r_bloomEnable).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("depth_of_field", "Post-Processing", "Depth of Field",
                "Camera depth-of-field blur (r_dofEnable).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("film_grain", "Post-Processing", "Film Grain",
                "Post-process film grain overlay (filmGrain_enable).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
        ]);

    private static GameGraphicsProfile BuildAstroBotProfile() => new(
        TitleId: "PPSA21567",
        Version: "01.018.000",
        GameName: "ASTRO BOT",
        Categories:
        [
            "Texture & Shading",
            "Fluids, Water & Particles",
        ],
        Settings:
        [
            new("disable_global_mip_bias", "Texture & Shading", "Disable Global Mip Bias",
                "Disables engine global texture mip LOD bias (0xf372cf8 -> +0x308ad9; consumers 0x7087f1c, 0x739e18e).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 0, ""),
            new("specular_aa", "Texture & Shading", "Specular Anti-Aliasing",
                "Toggles specular anti-aliasing (0xf372cf8 -> +0x308add; consumer 0x73418dc).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("conservative_tonemap_sdr", "Texture & Shading", "Conservative Tonemap (SDR)",
                "Switches SDR tonemapping curve (0xf372cf8 -> +0x308ad4; consumers 0x7371ab5, 0x737e8d4, 0x744da84).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 0, ""),
            new("fluid_rendering", "Fluids, Water & Particles", "Fluid Rendering",
                "Enables or disables dynamic fluid rendering pass (0xf372cf8 -> +0x308acd; 4 renderer consumers).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("fluid_blob_scale", "Fluids, Water & Particles", "Fluid Blob Scale",
                "Scales fluid simulation metaball/blob size (0xf372cf8 -> +0x308aa8; engine bounds 0.01..4.0).",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 0.25, 2.00, 0.05, 0.70, "x"),
            new("particle_rendering", "Fluids, Water & Particles", "Particle Rendering",
                "Enables or disables particle rendering pass (0xf372cf8 -> +0x308ad0; consumer 0x739d4f5).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("water_frustum_cull", "Fluids, Water & Particles", "Water Volume Frustum Culling",
                "Frustum culling for water volumes (0xf372cf8 -> +0x308b08; 3 renderer consumers).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("water_occlusion_query", "Fluids, Water & Particles", "Water Volume Occlusion Query",
                "GPU occlusion queries for water volumes (0xf372cf8 -> +0x308ade; consumer 0x748c721).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
        ]);

    private static GameGraphicsProfile BuildWolverineProfile() => new(
        TitleId: "PPSA03671",
        Version: "01.001.005",
        GameName: "Marvel's Wolverine",
        Categories:
        [
            "Lighting & Reflections",
            "Atmosphere & Fog",
            "Post-Processing",
            "Display & Frame Pacing",
        ],
        Settings:
        [
            // 1. Lighting & Reflections
            new("ambient_occlusion", "Lighting & Reflections", "Ambient Occlusion (SSAO / XeGTAO)",
                "Enables or disables screen-space ambient occlusion (0xbeab6dd disable flag; consumer 0x3ec0973 -> AO/SSAO 0x3cdca4b).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("reflections", "Lighting & Reflections", "Screen-Space & RT Reflections",
                "Enables or disables reflection passes (0xbeab6e1 disable flag; gates SSR 0x3d18672, BlendedRayTracing 0x3d18743, RayTracingReflections 0x3ee83ba).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("rt_reflections", "Lighting & Reflections", "Ray-Traced Reflections (Hardware RT)",
                "Toggles hardware ray-traced reflections flag (0xbeab816; consumers 0x3cc42e7, 0x3ede0fe, 0x3ee4451, 0x3effc25).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("rt_advanced", "Lighting & Reflections", "Advanced Ray Tracing (RT Shadows & AO)",
                "Atomically toggles advanced RT flags (0xbeab848, 0xbeab818, 0xbeab810; PlayerSettingsSystemShared 0x4ace17d..0x4ace216).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 0, ""),

            // 2. Atmosphere & Fog
            new("volumetric_fog", "Atmosphere & Fog", "Volumetric Fog",
                "Enables or disables volumetric fog pass (0xbeab70d disable flag; consumer 0x3ec08c1 -> VolumetricFogInitialize 0x3b2542d).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("atmospheric_fog", "Atmosphere & Fog", "Atmospheric / Distance Fog",
                "Enables or disables global distance & volumetric fog (0xbeab70c disable flag; consumer 0x3ec0898 -> Fog 0x3b27f06).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),

            // 3. Post-Processing
            new("bloom", "Post-Processing", "Bloom",
                "Enables or disables HDR bloom (0xbeab70b -no_bloom flag; consumers 0x3ec020d, 0x3ec0861 -> ToneMap 0x3ecd728).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("depth_of_field", "Post-Processing", "Depth of Field",
                "Enables or disables camera depth-of-field blur (0xbeab719 disable flag; consumers 0x3ec08f9, 0x3fb462b).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("motion_blur_strength", "Post-Processing", "Motion Blur Strength",
                "Scales camera & object motion blur intensity (0xbeab4e0; consumer 0x3ec0ae0 -> [pp+0x308]; 0.00 disables motion blur).",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 0.0, 1.0, 0.10, 1.0, "x"),
            new("film_grain_strength", "Post-Processing", "Film Grain Strength",
                "Scales post-process film grain intensity (0xbeab4ec; consumer 0x3ec0b04 -> ToneMap 0x3ecfca2; 0.00 disables film grain).",
                GraphicsControlKind.FloatSlider, GraphicsApplyMode.Live, null, 0.0, 1.0, 0.10, 1.0, "x"),
            new("chromatic_aberration", "Post-Processing", "Chromatic Aberration",
                "Enables or disables lens chromatic aberration (0xbeab4e9; consumer 0x3ec0b31 -> ToneMap 0x3ecef7d).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),
            new("vignette", "Post-Processing", "Vignette",
                "Enables or disables screen-edge vignette darkening (0xbeab716 disable flag; consumer 0x3ec087b -> ToneMap 0x3ecfd35).",
                GraphicsControlKind.Toggle, GraphicsApplyMode.Live, null, 0, 1, 1, 1, ""),

            // 4. Display & Frame Pacing
            new("fidelity_fps_target", "Display & Frame Pacing", "Fidelity Mode Target FPS",
                "Adjusts Fidelity mode target frame rate in the frame-rate table (0x9b7c0c8; stock 30 FPS). Detects conflict with 60 FPS cheat.",
                GraphicsControlKind.Selector, GraphicsApplyMode.Live,
                ["30 FPS (Stock)", "40 FPS", "60 FPS"], 0, 2, 1, 0, "",
                WatchedRvas: [0x9b7c0c8],
                ConflictingCheatNames: ["60 FPS (60 Hz) (zer0day)"]),
        ]);
}

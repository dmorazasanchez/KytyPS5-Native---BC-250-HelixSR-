using System.Globalization;
using System.Text.Json;

namespace KytyPS5;

internal static class GameRuntimeTuning
{
    public const string TitleId = "PPSA38500";
    public const string Version = "01.002.001";
    public const string Master = "fg_corrections";
    public const string Local = "fg_local";
    public const string Strength = "fg_local_strength";
    public const string Lookahead = "apr_lookahead";
    public const string Advice = "apr_fadvise";
    private const string Edge = "fg_edge";
    private const string Occluder = "fg_pg";
    private const string Steady = "fg_steady";

    public sealed record Option(string Id, string Label, string Description, string Default, string[] Values, string[] Labels);

    private static Option Toggle(string id, string label, string description) =>
        new(id, label, description, "1", ["0", "1"], ["Off", "On"]);

    public static IReadOnlyList<Option> Corrections { get; } =
    [
        Toggle(Master, "Frame generation correction master", "Turn all four corrections on or off together. Your individual settings are kept, and FSR 3.1 frame generation stays available."),
        Toggle(Edge, "Screen-edge correction", "Reduces artifacts at the edges of generated frames."),
        Toggle(Local, "Local shadow and vehicle correction", "Reduces ghosting around moving shadows and vehicles."),
        Toggle(Occluder, "Character and occluder correction", "Reduces ghosting along character silhouettes and other foreground objects."),
        Toggle(Steady, "Temporal shadow stabilization", "Reduces shadow flicker between generated frames."),
    ];

    private static readonly Dictionary<string, Option> Options = Corrections.ToDictionary(o => o.Id, StringComparer.Ordinal);

    public static bool IsSetting(string key) => key is Strength or Lookahead or Advice || Options.ContainsKey(key);

    public static bool SupportsVersion(string? titleId, string? version) => titleId == TitleId && version == Version;

    public static bool SupportsExecutable(Game game, string? scanPath, string? bundle)
    {
        if (!SupportsVersion(game.TitleId, game.Version) || scanPath is null || bundle is null) return false;
        try
        {
            using var scan = JsonDocument.Parse(File.ReadAllBytes(scanPath));
            var actual = scan.RootElement.GetProperty("game");
            if (!SupportsVersion(actual.GetProperty("title_id").GetString(), actual.GetProperty("version").GetString()))
                return false;
            var sha = actual.GetProperty("sha256").GetString();
            if (sha is not { Length: 64 } || !sha.All(Uri.IsHexDigit)) return false;
            var profile = Path.Combine(bundle, "upscalers", "title-profiles", $"{TitleId}-{Version}-{sha[..12]}.json");
            using var tested = JsonDocument.Parse(File.ReadAllBytes(profile));
            var expected = tested.RootElement.GetProperty("game");
            return SupportsVersion(expected.GetProperty("title_id").GetString(), expected.GetProperty("version").GetString()) &&
                expected.GetProperty("sha256").GetString() == sha;
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or JsonException or KeyNotFoundException or InvalidOperationException)
        {
            return false;
        }
    }

    public static string Value(Option option, IReadOnlyDictionary<string, string> values) =>
        values.TryGetValue(option.Id, out var value) && option.Values.Contains(value) ? value : option.Default;

    public static double LocalStrength(IReadOnlyDictionary<string, string> values) =>
        double.TryParse(values.GetValueOrDefault(Strength), NumberStyles.Float, CultureInfo.InvariantCulture, out var value) &&
        double.IsFinite(value) ? Math.Round(Math.Clamp(value, 0, 1), 1) : 0.5;

    public static string FormatStrength(double value) => value.ToString("0.0", CultureInfo.InvariantCulture);

    public static void RestoreCorrections(Dictionary<string, string> values)
    {
        foreach (var option in Corrections) values.Remove(option.Id);
        values.Remove(Strength);
    }

    public static void RestoreDefaults(Dictionary<string, string> values)
    {
        RestoreCorrections(values);
        values.Remove(Lookahead);
        values.Remove(Advice);
    }

    public static void Apply(IReadOnlyDictionary<string, string> values, Dictionary<string, string?> environment)
    {
        string Get(string id) => Value(Options[id], values);
        var enabled = Get(Master) == "1";
        environment["KYTY_FRAMEGEN_EDGE"] = enabled ? Get(Edge) : "0";
        environment["KYTY_FRAMEGEN_LOCAL"] = (enabled && Get(Local) == "1" ? FormatStrength(LocalStrength(values)) : "0") + ",0.10,0.30";
        environment["KYTY_FRAMEGEN_PG"] = enabled ? Get(Occluder) : "0";
        environment["KYTY_FRAMEGEN_STEADY"] = enabled ? Get(Steady) : "0";
        environment["KYTY_APR_LOOKAHEAD"] = values.GetValueOrDefault(Lookahead);
        environment["KYTY_APR_FADVISE"] = values.GetValueOrDefault(Advice);
    }
}

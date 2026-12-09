using System.Text.Json;
using System.Text.Json.Serialization;

namespace KytyPS5;

internal sealed class HandoffRequest
{
    [JsonPropertyName("action"), JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)]
    public string? Action { get; set; }
    [JsonPropertyName("target"), JsonIgnore(Condition = JsonIgnoreCondition.WhenWritingNull)]
    public string? Target { get; set; }
    [JsonPropertyName("exe")] public string Exe { get; set; } = "";
    [JsonPropertyName("args")] public List<string> Args { get; set; } = [];
    [JsonPropertyName("env")] public Dictionary<string, string> Env { get; set; } = [];
    [JsonPropertyName("log_file")] public string LogFile { get; set; } = "";
    [JsonPropertyName("game_name")] public string GameName { get; set; } = "";
    [JsonPropertyName("title_id")] public string TitleId { get; set; } = "";
    [JsonPropertyName("activity")] public string? Activity { get; set; }
}

internal sealed class HandoffResult
{
    [JsonPropertyName("exit_code")] public int ExitCode { get; set; }
    [JsonPropertyName("game_name")] public string GameName { get; set; } = "";
    [JsonPropertyName("title_id")] public string TitleId { get; set; } = "";
    [JsonPropertyName("activity")] public string? Activity { get; set; }
    [JsonPropertyName("log_file")] public string LogFile { get; set; } = "";
}

/// <summary>
/// Allows the Avalonia/.NET launcher process to exit cleanly before a game starts
/// (freeing ~250 MiB RAM + pinned GPU GTT on BC-250) while AppRun stays alive as a ~3 MiB
/// shell supervisor, runs the emulator, and reopens the launcher when the game exits.
/// </summary>
internal static class LauncherHandoff
{
    private static readonly JsonSerializerOptions JsonOptions = new() { WriteIndented = true };

    public static string? HandoffDir =>
        string.IsNullOrWhiteSpace(Environment.GetEnvironmentVariable("KYTYPS5_HANDOFF_DIR"))
            ? null
            : Environment.GetEnvironmentVariable("KYTYPS5_HANDOFF_DIR");

    public static bool Enabled => HandoffDir is not null && Directory.Exists(HandoffDir);

    public static string RequestPath(string dir) => Path.Combine(dir, "handoff.json");
    public static string ResultPath(string dir) => Path.Combine(dir, "result.json");

    public static void WriteRequest(string dir, HandoffRequest request)
    {
        Directory.CreateDirectory(dir);
        var path = RequestPath(dir);
        var temp = path + ".new";
        File.WriteAllText(temp, JsonSerializer.Serialize(request, JsonOptions) + "\n");
        File.Move(temp, path, overwrite: true);
    }

    public static void WriteRelaunchRequest(string dir, string targetPath) =>
        WriteRequest(dir, new HandoffRequest { Action = "relaunch", Target = targetPath });

    public static HandoffResult? TryConsumeResult(string? dir)
    {
        if (string.IsNullOrWhiteSpace(dir)) return null;
        var path = ResultPath(dir);
        if (!File.Exists(path)) return null;
        try
        {
            var result = JsonSerializer.Deserialize<HandoffResult>(File.ReadAllBytes(path));
            File.Delete(path);
            return result;
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or JsonException)
        {
            Console.Error.WriteLine($"[LauncherHandoff] Could not read {path}: {e.Message}");
            try { File.Delete(path); } catch (IOException) { }
            return null;
        }
    }
}

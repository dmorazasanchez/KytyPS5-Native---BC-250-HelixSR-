using System.Text;
using System.Text.Json;

namespace KytyPS5;

internal static class Tributes
{
    internal record Contributor(string Id, string Name, string Title, string File, string Description, string Repository);
    internal record Block(int Heading, string Text);
    private static readonly JsonSerializerOptions ManifestOptions = new() { PropertyNameCaseInsensitive = true };
    internal static string DirectoryPath => Path.Combine(ImplementationSettings.BundleRoot, "tributes");

    public static Contributor[] LoadContributors(string directory)
    {
        try
        {
            return JsonSerializer.Deserialize<Contributor[]>(File.ReadAllText(Path.Combine(directory, "contributors.json")), ManifestOptions)
                ?.Where(item => item is not null && !string.IsNullOrWhiteSpace(item.Id) &&
                    !string.IsNullOrWhiteSpace(item.Name) && !string.IsNullOrWhiteSpace(item.Title) &&
                    item.File is { Length: > 0 } file && Path.GetFileName(file) == file &&
                    Path.GetExtension(file).Equals(".md", StringComparison.OrdinalIgnoreCase)).ToArray() ?? [];
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or JsonException)
        {
            Console.Error.WriteLine("[tributes] " + e.Message);
            return [];
        }
    }

    public static IReadOnlyList<Block>? LoadOde(string directory, Contributor contributor)
    {
        try { return Parse(File.ReadAllText(Path.Combine(directory, contributor.File), new UTF8Encoding(false, true))); }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or DecoderFallbackException)
        {
            Console.Error.WriteLine("[tributes] " + e.Message);
            return null;
        }
    }

    // The local Markdown format supports heading levels, paragraphs, and verse lines.
    public static IReadOnlyList<Block> Parse(string markdown)
    {
        var blocks = new List<Block>();
        var lines = new List<string>();
        void Flush()
        {
            if (lines.Count == 0) return;
            blocks.Add(new(0, string.Join('\n', lines)));
            lines.Clear();
        }
        foreach (var line in markdown.ReplaceLineEndings("\n").Split('\n'))
        {
            var hashes = line.TakeWhile(c => c == '#').Count();
            if (hashes is >= 1 and <= 6 && line.Length > hashes && line[hashes] == ' ')
            {
                Flush();
                blocks.Add(new(hashes, line[(hashes + 1)..].TrimEnd()));
            }
            else if (string.IsNullOrWhiteSpace(line)) Flush();
            else lines.Add(line.EndsWith("  ", StringComparison.Ordinal) ? line[..^2] :
                line.EndsWith('\\') ? line[..^1] : line);
        }
        Flush();
        return blocks;
    }
}

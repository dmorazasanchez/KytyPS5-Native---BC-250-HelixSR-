using System.Text.Json;
using System.Text.Json.Serialization;

namespace KytyPS5;

internal static class ImplementationSettings
{
    internal const string Backend = "runtime_backend";
    internal const string Preset = "runtime_preset";
    internal const string DefaultsOnly = "runtime_use_profile_defaults";
    internal const string LegacyRenderer = "KYTY_NATIVE_GPU_PM4_MODE";
    internal const string Consolidated = "dmoraza";
    internal static string BundleRoot => Environment.GetEnvironmentVariable("KYTYPS5_BUNDLE_ROOT") ?? AppContext.BaseDirectory;

    internal sealed record Alias(string Flag, string Baseline, Dictionary<string, string> Values);

    internal sealed record Flag([property: JsonPropertyName("flag")] string FlagName, string Label, string[] Values, string Description, string[] Backends,
        string Category, string Origins, string Risk, string? Baseline, string? Key, string[]? Labels, string? Kernel, bool Hidden, Dictionary<string, Alias>? ReferenceAliases)
    {
        public string Id => Key ?? "tuning:" + FlagName;
        public bool Supports(string backend) => Backends.Contains(backend) || ReferenceAliases?.ContainsKey(backend) == true;
        public IEnumerable<string> Choices(string backend) => ReferenceAliases?.GetValueOrDefault(backend) is { } alias
            ? alias.Values.Keys : Values;
        public string RuntimeVariable(string backend) => ReferenceAliases?.GetValueOrDefault(backend)?.Flag ?? FlagName;
        public string Display(string? value)
        {
            if (value is null or "inherit") return "Backend default";
            var index = Array.IndexOf(Values, value);
            if (index >= 0 && Labels is not null) return Labels[index];
            if (Values.SequenceEqual(["0", "1"])) return value == "1" ? "Enabled" : "Disabled";
            return value;
        }
    }

    private sealed record Registry(Flag[] Flags, Dictionary<string, Dictionary<string, string>> Presets,
        Dictionary<string, JsonElement> ReferenceEngines, string[] TitleMeasuredMastaG);
    private static readonly Registry Data = Load();
    private static readonly string[] Presets = [Consolidated, "mastag", "superkeka-main", "superkeka-dev", "compatibility", "custom"];
    internal static IReadOnlyList<Flag> Flags => Data.Flags;
    internal static IEnumerable<string> Engines => Data.ReferenceEngines.Keys.Prepend(Consolidated);
    private static readonly IReadOnlyDictionary<string, Flag> RawFlags = Flags.ToDictionary(f => f.FlagName, StringComparer.Ordinal);

    private static Registry Load()
    {
        try
        {
            return JsonSerializer.Deserialize<Registry>(File.ReadAllText(Path.Combine(BundleRoot, "runtime-settings.json")),
                       new JsonSerializerOptions { PropertyNameCaseInsensitive = true })
                   ?? new([], [], [], []);
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or JsonException)
        {
            Console.Error.WriteLine("[implementation registry] " + ex.Message);
            return new([], [], [], []);
        }
    }

    // Old option IDs stay registered for saved profiles and compatibility imports.
    public static IEnumerable<KytyBridge.Option> Options()
    {
        yield return new(Backend, "Emulator backend", "Runtime implementations", Consolidated, Engines.ToArray());
        yield return new(Preset, "Performance profile", "Runtime implementations", Consolidated, Presets);
        foreach (var f in Flags)
            yield return new("tuning:" + f.FlagName, f.Label, "Runtime implementations", "inherit", ["inherit", ..f.Values]);
    }

    internal static string ProfileName(string profile) => profile switch
    {
        "mastag" => "MastaG",
        "superkeka-main" => "Superkeka Main",
        "superkeka-dev" => "Superkeka Dev",
        "compatibility" => "Compatibility",
        "custom" => "Custom",
        _ => "Dmorazasanchez",
    };

    internal static string Base(IReadOnlyDictionary<string, string> values) => NormalizePreset(values.GetValueOrDefault(Preset));
    internal static string NormalizePreset(string? preset) => preset?.ToLowerInvariant() switch
    {
        "superkeka" => "superkeka-main",
        "fast" or "upstream" or null => Consolidated,
        string id when Presets.Contains(id, StringComparer.Ordinal) => id,
        _ => Consolidated,
    };

    internal static bool IsOverride(string key) => key.StartsWith("tuning:", StringComparison.Ordinal) || GameRuntimeTuning.IsSetting(key);

    internal static bool HasOverrides(IReadOnlyDictionary<string, string> values) =>
        values.Any(x => IsOverride(x.Key) && x.Value != "inherit");

    internal static void ClearOverrides(Dictionary<string, string> values)
    {
        foreach (var key in values.Keys.Where(IsOverride).ToArray()) values.Remove(key);
    }

    internal static void NormalizeLayer(Dictionary<string, string> layer)
    {
        if (layer.TryGetValue(Preset, out var saved))
        {
            if (saved.ToLowerInvariant() is "fast" or "upstream") layer.TryAdd(LegacyRenderer, saved.ToLowerInvariant());
            layer[Preset] = NormalizePreset(saved);
        }

        foreach (var f in Flags.Where(f => f.Key is not null))
            Move("tuning:" + f.FlagName, f.Id);
        Move("tuning:KYTY_FRAMEGEN_EDGE", "fg_edge");
        Move("tuning:KYTY_FRAMEGEN_PG", "fg_pg");
        Move("tuning:KYTY_FRAMEGEN_STEADY", "fg_steady");
        if (layer.Remove("tuning:KYTY_FRAMEGEN_LOCAL", out var local) &&
            RawFlags.TryGetValue("KYTY_FRAMEGEN_LOCAL", out var localFlag) && localFlag.Values.Contains(local))
        {
            var strength = local.Split(',')[0];
            layer.TryAdd(GameRuntimeTuning.Local, strength == "0" ? "0" : "1");
            if (strength != "0") layer.TryAdd(GameRuntimeTuning.Strength, strength);
        }
        // Consolidated aliases select constants in the same allocator. Reference aliases are
        // translated back to that reference core’s input at launch.
        if (layer.Remove("tuning:KYTY_AMM_POOL_FIRST_FIT", out var pool) && pool is "0" or "1")
            layer.TryAdd("tuning:KYTY_AMM_POOL_POLICY", pool == "1" ? "superkeka-main" : "mastag");
        if (layer.Remove("tuning:KYTY_AMM_FIRST_FIT", out var first) && first is "0" or "1")
            layer.TryAdd("tuning:KYTY_AMM_POOL_POLICY", first == "1" ? "superkeka-main" : Consolidated);

        void Move(string oldKey, string key)
        {
            if (layer.Remove(oldKey, out var value) && value != "inherit") layer.TryAdd(key, value);
        }
    }

    internal static bool IsTitleMeasured(Flag flag) => Data.TitleMeasuredMastaG.Contains(flag.FlagName);
    internal static string? Plan(Flag flag, string profile) =>
        Data.Presets.GetValueOrDefault(profile)?.GetValueOrDefault(flag.FlagName) ?? flag.Baseline;

    internal static string? Default(Flag flag, string profile, string backend, string? title)
    {
        var preset = Data.Presets.GetValueOrDefault(profile);
        if (preset is not null && preset.TryGetValue(flag.FlagName, out var value) &&
            (profile != "mastag" || title is GameRuntimeTuning.TitleId or null || !Data.TitleMeasuredMastaG.Contains(flag.FlagName)) &&
            flag.Supports(backend) && flag.Choices(backend).Contains(value))
            return value;
        return backend == Consolidated ? flag.Baseline : flag.ReferenceAliases?.GetValueOrDefault(backend)?.Baseline;
    }

    internal static string? Requested(Flag flag, IReadOnlyDictionary<string, string> values, string? title)
    {
        if (values.TryGetValue(flag.Id, out var choice) && flag.Values.Contains(choice)) return choice;
        return Default(flag, Base(values), values.GetValueOrDefault(Backend, Consolidated), title);
    }

    internal static string Status(Flag f, string backend, bool legacy, string? value)
    {
        if (f.Backends.Length == 0) return "Not yet implemented";
        if (!f.Supports(backend))
            return f.Backends.Contains(Consolidated) ? "Unavailable on this reference backend"
                : "Reference backend only · " + string.Join(", ", f.Backends.Select(ProfileName));
        if (legacy && f.FlagName != "KYTYPS5_NO_SWAP") return "Unavailable on the legacy renderer";
        if (f.Kernel is { } parameter && value != "0" && !KernelFlag(parameter))
            return "Unsupported by the current kernel · " + parameter;
        if (f.FlagName == "KYTY_NATIVE_GPU_VA2" && backend == Consolidated && value != "0" &&
            OperatingSystem.IsLinux() && !KernelRelease.StartsWith("7.3.", StringComparison.Ordinal))
            return "Unsupported by the current kernel · this core probes on Linux 7.3";
        if (backend != Consolidated) return "Reference backend only";
        return f.Backends.Contains(Consolidated) ?
            f.Risk == "operational" ? "Integrated and operational" : "Integrated · experimental"
            : "Reference backend only";
    }

    internal static bool Editable(Flag f, string backend, bool legacy, string? value) =>
        f.Supports(backend) && !Status(f, backend, legacy, value).StartsWith("Unsupported", StringComparison.Ordinal) &&
        (!legacy || f.FlagName == "KYTYPS5_NO_SWAP");

    private static string ReadSystem(string path)
    {
        try { return File.ReadAllText(path).Trim(); }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { return ""; }
    }

    internal static string KernelRelease => ReadSystem("/proc/sys/kernel/osrelease");
    internal static string KernelParameter(string name) => ReadSystem("/sys/module/amdgpu/parameters/" + name);
    internal static bool KernelFlag(string name) => KernelParameter(name) is "1" or "Y" or "y";
    public static void Apply(IReadOnlyDictionary<string, string> values, Dictionary<string, string?> env, string? titleId, bool testedVersion)
    {
        var backend = values.GetValueOrDefault(Backend, Consolidated);
        var preset = Base(values);
        var overrides = new Dictionary<string, string>(StringComparer.Ordinal);
        foreach (var f in Flags)
        {
            if (f.Hidden || !values.TryGetValue(f.Id, out var value) || !f.Values.Contains(value)) continue;
            // The matching GTA executable branch injects these from the same authoritative keys.
            if (f.Key is not null && backend == Consolidated && titleId == GameRuntimeTuning.TitleId) continue;
            overrides[f.FlagName] = value;
        }
        if (backend == Consolidated && testedVersion)
        {
            var titleValues = new Dictionary<string, string>(values, StringComparer.Ordinal);
            foreach (var f in Flags.Where(f => f.Key is not null))
                if (Requested(f, values, titleId) is { } choice)
                    titleValues[f.Id] = choice;
            GameRuntimeTuning.Apply(titleValues, env);
            if (preset != Consolidated || overrides.Count > 0) env["KYTYPS5_TITLE_TUNING"] = "1";
        }
        if (backend == Consolidated && preset == Consolidated && overrides.Count == 0) return;
        env["KYTYPS5_RUNTIME_BACKEND"] = backend;
        env["KYTYPS5_RUNTIME_PRESET"] = preset;
        env["KYTYPS5_RUNTIME_OVERRIDES"] = JsonSerializer.Serialize(overrides);
    }
}

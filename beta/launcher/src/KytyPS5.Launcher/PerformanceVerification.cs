namespace KytyPS5;

internal static class PerformanceVerification
{
    internal static void Run(string root, string? bundle, Action<bool, string> check)
    {
        const string gameId = "PPSA61234";
        var first = Path.Combine(root, "first", "eboot.bin");
        var second = Path.Combine(root, "second", "eboot.bin");
        var global = KytyBridge.ProfileFile(null, null);
        var previousGlobal = File.Exists(global) ? File.ReadAllText(global) : null;
        var path = KytyBridge.ProfileFile(gameId, first);
        try
        {
            File.WriteAllText(global, """{"runtime_preset":"mastag","tuning:KYTY_APR_LOOKAHEAD":"1","tuning:KYTY_AMM_RENDERER_BATCH":"0"}""");
            File.WriteAllText(path, """{"runtime_preset":"Superkeka","tuning:KYTY_APR_LOOKAHEAD":"3","apr_lookahead":"0","fg_local":"1","tuning:KYTY_FRAMEGEN_LOCAL":"0.8,0.10,0.30","KYTY_NATIVE_GPU_PM4_MODE":"upstream","unrecognized":"preserve"}""");
            var values = KytyBridge.Load(gameId, first);
            check(ImplementationSettings.Base(values) == "superkeka-main" && values[GameRuntimeTuning.Lookahead] == "0" &&
                  GameRuntimeTuning.LocalStrength(values) == 0.8 && !values.Any(pair =>
                      pair.Value != "inherit" && pair.Key is "tuning:KYTY_APR_LOOKAHEAD" or "tuning:KYTY_FRAMEGEN_LOCAL"),
                "Legacy strategy names and duplicate APR/FG keys load into one authoritative value per control");
            var inherited = KytyBridge.Load(gameId, second);
            check(inherited[GameRuntimeTuning.Lookahead] == "1" && ImplementationSettings.Base(inherited) == "mastag" &&
                  ImplementationSettings.HasOverrides(inherited) && values["tuning:KYTY_AMM_RENDERER_BATCH"] == "0",
                "A game retains its base and overrides while a second install inherits global choices");
            KytyBridge.UpdateProfile(gameId, first, settings =>
            {
                ImplementationSettings.ClearOverrides(settings);
                settings[ImplementationSettings.DefaultsOnly] = "1";
            }, clearMenuPreferences: false);
            var restored = KytyBridge.Load(gameId, first);
            check(ImplementationSettings.Base(restored) == "superkeka-main" && !ImplementationSettings.HasOverrides(restored) &&
                  restored["unrecognized"] == "preserve" && ImplementationSettings.HasOverrides(KytyBridge.Load(gameId, second)),
                "Restoring profile defaults masks inherited overrides in this game only and preserves unrecognized settings");

            var menu = path + ".menu.json";
            File.WriteAllText(menu, """{"upscaler":"hlx_fsr4","framegen":"off"}""");
            KytyBridge.UpdateProfile(gameId, first, settings => settings["upscaler"] = "game",
                clearMenuPreferences: false, menuSetting: "upscaler");
            var menuEdit = KytyBridge.Load(gameId, first);
            check(menuEdit["upscaler"] == "game" && menuEdit["framegen"] == "off",
                "Changing the upscaler preserves the independently saved PS-menu frame generation choice");

            File.WriteAllText(path, """{"runtime_preset":"Fast","tuning:KYTY_AMM_FIRST_FIT":"1"}""");
            values = KytyBridge.Load(gameId, first);
            check(ImplementationSettings.Base(values) == ImplementationSettings.Consolidated &&
                  values[ImplementationSettings.LegacyRenderer] == "fast" &&
                  values["tuning:KYTY_AMM_POOL_POLICY"] == "superkeka-main",
                "Old Fast profiles preserve their legacy route and allocator request without using a primary Fast label");
            var flags = ImplementationSettings.Flags;
            var missing = flags.Single(f => f.FlagName == "KYTY_APR_READAHEAD_MB");
            var reference = flags.Single(f => f.FlagName == "KYTY_NATIVE_GPU_VM_COMPLETION");
            check(!ImplementationSettings.Editable(missing, "dmoraza", false, "0") &&
                  ImplementationSettings.Status(missing, "dmoraza", false, "0") == "Not yet implemented" &&
                  !ImplementationSettings.Editable(reference, "dmoraza", false, "0") &&
                  ImplementationSettings.Editable(reference, "mastag", false, "0"),
                "Unknown implementations remain unavailable and reference-only settings are editable on their own backend");
        }
        finally
        {
            if (previousGlobal is null) File.Delete(global);
            else File.WriteAllText(global, previousGlobal);
        }

        if (bundle is null) return;
        var directory = Path.Combine(bundle, "tributes");
        var contributors = Tributes.LoadContributors(directory);
        check(contributors.Select(c => c.Name).SequenceEqual(["Superkeka", "MastaG", "Lonewolf0622"]),
            "The offline manifest lists the three contributor handles");
        foreach (var contributor in contributors)
        {
            var ode = Tributes.LoadOde(directory, contributor)!;
            check(ode.Count == 5 && ode[0].Heading == 1 && ode.Skip(1).Select(b => b.Text.Split('\n').Length).SequenceEqual([4, 4, 4, 2]),
                contributor.Name + " has the original heading and three quatrains plus a couplet");
        }
        var lonewolf = Tributes.LoadOde(directory, contributors[^1])!;
        check(lonewolf[0].Text == "Lonewolf — The Weaver of Light" &&
              lonewolf[3].Text.Contains("anew—\nA glowing", StringComparison.Ordinal) &&
              lonewolf[^1].Text.EndsWith("The Weaver of the Light outshines the sun.", StringComparison.Ordinal),
            "Lonewolf’s original title, Unicode punctuation and deliberate newlines are retained");
        check(Tributes.Parse("## New heading\r\n\r\nLine one  \r\nLine two\r\n\r\nAnother paragraph")
                .SequenceEqual([new(2, "New heading"), new(0, "Line one\nLine two"), new(0, "Another paragraph")]),
            "Editable tribute Markdown renders heading levels, paragraphs and deliberate line breaks");
        check(Tributes.LoadOde(root, contributors[0]) is null, "A missing ode reports unavailable without losing the contributor");
    }
}

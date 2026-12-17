using Avalonia.Controls;

namespace KytyPS5;

internal sealed partial class ConsoleWindow
{
    private string? _developerCategory;
    private string _developerSearch = "";
    private static readonly (string Category, string[] Options)[] DeveloperGroups =
    [
        ("CPU and scheduling", ["KYTY_THREAD_LAYOUT", "KYTY_THREAD_RT", "KYTY_BC250_CPU_AFFINITY", "KYTY_BC250_CPU_NICE", "amd", "user", "userId"]),
        ("GPU memory management", ["zswap_shrinker", "KYTY_AMM_DEMOTE", "KYTY_AMM_RESIDENT_PACK", "KYTY_NATIVE_GPU_KEPT_REMAP"]),
        ("GPU synchronization", ["KYTY_EVENT_FLAG_WAKE_UNLOCKED", "KYTY_SYNC_FASTPATH"]),
        ("APR and AMM asset streaming", ["KYTY_AMM_VA_BATCH", "KYTY_AMM_U1", "KYTY_APR_DIRECT"]),
        ("Archive processing", ["archive_reader", "playgo"]),
        ("Native rendering", ["gpu", "tessellation", "KYTY_DEMONS_SCREAM_ASSERT_RECOVERY", "KYTY_NATIVE_GPU_SKIP_PS", "KYTY_NATIVE_GPU_ACB_CUS_PER_SH", "KYTY_NATIVE_GPU_TRANSLATE_FAST"]),
        ("Temporal reconstruction", []),
        ("Frame generation", []),
        ("Presentation and frame pacing", ["present", "KYTY_VRR", "KYTY_PRESENT_TILED_IMPORT", "KYTY_FRAMEGEN_RECONSTRUCT", "vblank", "KYTY_FLIP_RATE", "KYTY_VBLANK_LEAD_MS", "nosplash"]),
        ("Diagnostics", ["overlay", "validation", "shaderValidate", "gpuAssist", "shaderlog", "printf", "commandDump", "debugDump"]),
    ];

    private static readonly Dictionary<string, string[]> LegacyOptions = new(StringComparer.Ordinal)
    {
        ["GPU memory management"] = ["KYTY_NATIVE_GPU_UNRESTRICTED_MEMORY", "KYTY_NATIVE_GPU_RESIDENCY",
            "KYTY_NATIVE_GPU_BLOCK_MIB", "KYTY_NATIVE_GPU_COHERENT_TYPES", "KYTY_NATIVE_GPU_GEM"],
        ["GPU synchronization"] = ["KYTY_NATIVE_GPU_KFD_QUEUES", "KYTY_NATIVE_GPU_KFD_MEMORY",
            "KYTY_NATIVE_GPU_KFD_IB", "KYTY_NATIVE_GPU_ACB_RINGS", "KYTY_NATIVE_GPU_ACB_DEFER",
            "KYTY_NATIVE_GPU_IRQ", "KYTY_NATIVE_GPU_STOCK_IRQ"],
        ["Native rendering"] = ["shaderopt", "readbackLinear", "readbackTiled", "rawsync"],
    };

    private void AddDeveloperSettings(StackPanel content)
    {
        var backend = _values.GetValueOrDefault(ImplementationSettings.Backend, ImplementationSettings.Consolidated);
        var legacy = backend == ImplementationSettings.Consolidated && _values.GetValueOrDefault(ImplementationSettings.LegacyRenderer) == "fast";
        var effective = LoadEffectiveSettings();

        if (_developerCategory is null && _developerSearch.Length == 0)
        {
            ActionRow(content, "Search settings", "Search", "Find a developer setting by name or environment variable.",
                EditDeveloperSearch, "DeveloperSearch");
            var engines = ImplementationSettings.Engines
                .Where(e => e == ImplementationSettings.Consolidated ||
                     File.Exists(System.IO.Path.Combine(ImplementationSettings.BundleRoot, "emulator", $"kyty_emulator_{e}_reference")))
                .ToArray();
            var engine = Setting("Emulator backend", EngineName(backend),
                "Reference executables are for comparisons. They use isolated saves and have their own graphics and archive support.");
            engine.Name = "DeveloperBackend";
            engine.Click += (_, _) => ChooseBackend();
            _adjust[engine] = direction => SetBackend(engines[(Math.Max(0, Array.IndexOf(engines, backend)) + direction + engines.Length) % engines.Length]);
            content.Children.Add(engine);
            ActionRow(content, "Kernel capabilities", "View", "GEM_VA2, deferred TLB batching, explicit synchronization and EOP.",
                () => OpenDeveloperGroup("Kernel capabilities"), "KernelCapabilities");
            foreach (var (group, _) in DeveloperGroups)
                ActionRow(content, group, "Open", "", () => OpenDeveloperGroup(group), CategoryControlName(group));
            if (backend == ImplementationSettings.Consolidated)
                ActionRow(content, "Renderer route", legacy ? "Legacy renderer" : "Current renderer",
                    "The legacy route is available for compatibility with earlier saved profiles and diagnostic arguments.",
                    () =>
                    {
                        if (SaveValue(ImplementationSettings.LegacyRenderer, legacy ? "upstream" : "fast"))
                            RefreshSettingsFocus("RendererRoute");
                    }, "RendererRoute");
            if (_settingsGame is not null)
                ActionRow(content, "Reset all launcher overrides for this game", "Reset", "A backup of the current launcher profile is retained.",
                    () => Confirm("Reset game launcher profile?", "The active launcher profile will be backed up and this game will inherit global settings.", "Reset profile", () =>
                    {
                        try
                        {
                            var file = KytyBridge.ProfileFile(_settingsGame.TitleId, _settingsGame.Path);
                            if (File.Exists(file)) File.Move(file, file + ".backup-" + DateTime.Now.ToString("yyyyMMdd-HHmmssfff"));
                            _values = KytyBridge.Load(_settingsGame.TitleId, _settingsGame.Path);
                            RefreshSettingsFocus();
                        }
                        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { Message("Could not reset profile", e.Message); }
                    }));
            return;

            void SetBackend(string id)
            {
                if (SaveValue(ImplementationSettings.Backend, id)) RefreshSettingsFocus("DeveloperBackend");
            }

            void ChooseBackend()
            {
                var modal = BeginModal("Emulator backend", "This setting is independent of the selected performance profile.");
                foreach (var id in engines) ModalButtons(modal, (EngineName(id), () => { CloseModal(); SetBackend(id); }));
                ModalButtons(modal, ("Cancel", CloseModal));
                Focus(_modalRows[0][0]);
            }
        }

        var previousGroup = _developerCategory;
        ActionRow(content, previousGroup ?? $"Search  ·  {_developerSearch}", "Back", "",
            () =>
            {
                _developerCategory = null; _developerSearch = "";
                RefreshSettingsFocus(previousGroup is null ? "DeveloperSearch" :
                    previousGroup == "Kernel capabilities" ? "KernelCapabilities" : CategoryControlName(previousGroup));
            });
        if (_developerSearch.Length > 0) ActionRow(content, "Search settings", "Edit", "Search by setting name or environment variable.", EditDeveloperSearch);
        if (previousGroup == "Kernel capabilities") { AddKernelCapabilities(content, effective); return; }

        var groups = DeveloperGroups.Where(g => previousGroup is null || g.Category == previousGroup);
        var start = content.Children.Count;
        foreach (var (category, options) in groups)
        {
            var flags = ImplementationSettings.Flags
                .Where(f => !f.Hidden && f.Category == category && Matches(f.Label, f.FlagName, f.RuntimeVariable(backend), f.Key ?? ""))
                .ToArray();
            var legacyOptions = legacy ? LegacyOptions.GetValueOrDefault(category) ?? [] : [];
            var named = options.Concat(legacyOptions).Where(id =>
            {
                var option = KytyBridge.Options.First(o => o.Id == id);
                return Matches(option.Label, id, option.Flag ?? "");
            }).ToArray();
            if (previousGroup is null && flags.Length + named.Length > 0)
                content.Children.Add(Text(category, 24, "#C6DFFF"));
            AddOptions(content, named, advanced: true);
            foreach (var flag in flags) AddImplementationFlag(content, flag, backend, legacy, effective);
        }
        if (previousGroup is "Temporal reconstruction" or "Frame generation" ||
            previousGroup is null && Matches("HelixSR Temporal reconstruction Frame generation corrections",
                "KYTY_UPSCALER", "KYTY_FRAMEGEN", "KYTY_FRAMEGEN_EDGE", "KYTY_FRAMEGEN_PG", "KYTY_FRAMEGEN_STEADY", "KYTY_FRAMEGEN_LOCAL"))
            ActionRow(content, "Upscaling & Frame Generation", "Open", "HelixSR, native frame generation and the correction controls for supported games.",
                () => ReturnToSetting("Upscaling"));
        if (previousGroup == "Diagnostics" && legacy)
        {
            foreach (var (id, label) in new[] { ("extraArguments", "Extra command arguments"), ("extraEnvironment", "Extra environment variables") })
                ActionRow(content, label, "Edit", "Legacy renderer only. Enter one argument or KEY=VALUE per line.", () => EditOption(id, label));
        }
        if (content.Children.Count == start) content.Children.Add(Note("No settings match this search."));

        bool Matches(params string[] terms) => _developerSearch.Length == 0 ||
            terms.Any(s => s.Contains(_developerSearch, StringComparison.OrdinalIgnoreCase));
    }

    private static string CategoryControlName(string group) => "Developer" + new string(group.Where(char.IsLetter).ToArray());
    private static string EngineName(string id) => id == ImplementationSettings.Consolidated
        ? "Consolidated emulator" : ImplementationSettings.ProfileName(id) + " reference";

    private void OpenDeveloperGroup(string category)
    {
        _developerCategory = category;
        _developerSearch = "";
        RefreshSettingsFocus();
    }

    private void EditDeveloperSearch() => EditText("Search developer settings", _developerSearch, value =>
    {
        _developerCategory = null;
        _developerSearch = value.Trim();
        RefreshSettingsFocus("DeveloperSearch");
    });

    private void AddImplementationFlag(StackPanel content, ImplementationSettings.Flag flag, string backend, bool legacy,
        EffectiveSettings effective)
    {
        var title = _settingsGame?.TitleId;
        var planned = ImplementationSettings.Default(flag, ImplementationSettings.Base(_values), backend, title);
        var requested = ImplementationSettings.Requested(flag, _values, title);
        var stored = _values.GetValueOrDefault(flag.Id, "inherit");
        var status = ImplementationSettings.Status(flag, backend, legacy, requested);
        var supported = ImplementationSettings.Editable(flag, backend, legacy, requested);
        if (title == GameRuntimeTuning.TitleId && backend == ImplementationSettings.Consolidated && flag.Key is not null &&
            _settingsGame is { } game && !GameRuntimeTuning.SupportsExecutable(game, UpscalerProfiles.Get(game.Path)?.Profile,
                ImplementationSettings.BundleRoot))
        {
            status = "Requires a verified PPSA38500 executable";
            supported = false;
        }
        var variable = flag.RuntimeVariable(backend);
        var detail = $"{flag.Description}\n{variable}   ·   {flag.Origins}\n" +
            $"Profile default  {flag.Display(planned)}   ·   {status}";
        if (effective.Values.TryGetValue(variable, out var launched))
        {
            if (flag.ReferenceAliases?.GetValueOrDefault(backend) is { } alias)
                launched = alias.Values.FirstOrDefault(entry => entry.Value == launched).Key ?? launched;
            detail += (flag.FlagName == "KYTY_NATIVE_GPU_VA_DEFER" && effective.Va2 is not null
                ? "\nLast confirmed runtime value  " : "\nLast value passed to the emulator  ") + flag.Display(launched);
        }
        if (supported)
        {
            var row = Setting(flag.Label, stored == "inherit" ? "Profile default" : flag.Display(stored), detail);
            row.Name = "Setting" + flag.FlagName;
            row.Click += (_, _) =>
            {
                var modal = BeginModal(flag.Label, detail);
                var choices = flag.Choices(backend).Where(v => ImplementationSettings.Editable(flag, backend, legacy, v)).Prepend("inherit").ToArray();
                var buttons = choices.Select(value => (value == "inherit" ? "Use profile default" : flag.Display(value), (Action)(() =>
                {
                    CloseModal();
                    if (UpdatePerformance(values => values[flag.Id] = value)) RefreshSettingsFocus(row.Name);
                }))).ToArray();
                foreach (var pair in buttons.Chunk(2)) ModalButtons(modal, pair);
                ModalButtons(modal, ("Cancel", CloseModal));
                var current = Array.IndexOf(choices, stored);
                Focus(current < 0 ? _modalRows[0][0] : _modalRows[current / 2][current % 2]);
            };
            content.Children.Add(row);
        }
        else
        {
            // Explanations stay in the scroll order even for rows with no editable choice.
            AddReadOnlyRow(content, flag.Label, "Unavailable", detail + (stored == "inherit" ? "" : "\nSaved request  " + flag.Display(stored)));
        }
    }

    private void AddReadOnlyRow(StackPanel content, string label, string value, string description)
    {
        var row = Setting(label, value, description, interactive: false);
        if (row.Tag is TextBlock state) state.Text = value;
        content.Children.Add(row);
    }

    private void AddKernelCapabilities(StackPanel content, EffectiveSettings effective)
    {
        var kernel = ImplementationSettings.KernelRelease;
        var eop = ImplementationSettings.KernelParameter("bc250_gfx_eop_events");
        var deferred = ImplementationSettings.KernelParameter("bc250_va_defer_tlb_flush");
        var hugeRem = ImplementationSettings.KernelParameter("bc250_prt_remainder_huge");
        var zswapProbe = ZswapShrinker.ProbeStatus("auto", _settingsGame?.TitleId);
        var (zswapBadge, zswapDetail) = ZswapShrinker.FormatUiStatus("auto", _settingsGame?.TitleId, zswapProbe);
        content.Children.Add(Note(string.IsNullOrEmpty(kernel) ? "Kernel version unavailable" : "Linux " + kernel));
        AddReadOnlyRow(content, "GEM_VA2", effective.Va2 ?? "Runtime probe pending",
            "The consolidated core probes the AMDGPU ioctl and waits for its timeline fence.");
        AddReadOnlyRow(content, "Deferred TLB batching", deferred is "1" or "y" or "Y" ? "Advertised" :
            string.IsNullOrEmpty(deferred) ? "Kernel support unconfirmed" : "Disabled by kernel",
            "The MastaG reference uses bc250_va_defer_tlb_flush. Timeline-based VA deferral is a separate setting.");
        AddReadOnlyRow(content, "Huge PDE remainder (patch 0040/0039)", hugeRem is "1" or "y" or "Y" ? "Kernel active (no remap needed)" :
            "Absent — emulator kept-remap fallback active",
            "Reads /sys/module/amdgpu/parameters/bc250_prt_remainder_huge. Older kernels safely fall back to Kyty kept-part remap.");
        AddReadOnlyRow(content, "Explicit synchronization", effective.Explicit ?? "Runtime probe pending",
            "The emulator checks AMDGPU_VM_EXPLICIT_SYNC and reports the active path during startup.");
        AddReadOnlyRow(content, "End-of-pipe events (EOP)", effective.Eop ? "EOP log registered" :
            eop is "1" or "2" ? $"Advertised (mode {eop})" : string.IsNullOrEmpty(eop) ? "Kernel support unconfirmed" : "Disabled by kernel",
            "The native core detects patched BC-250 graphics EOP delivery and reports EOP log registration.");
        AddReadOnlyRow(content, "Zswap shrinker", zswapBadge, zswapDetail.Replace('\n', ' '));
    }

    private sealed record EffectiveSettings(Dictionary<string, string> Values, string? Va2, string? Explicit, bool Eop);

    private EffectiveSettings LoadEffectiveSettings()
    {
        var values = new Dictionary<string, string>(StringComparer.Ordinal);
        string? va2 = null, explicitSync = null;
        bool eop = false;
        if (!File.Exists(_logFile) || _settingsGame is { } game && game.Path != _preferences.LastGame)
            return new(values, null, null, false);
        try
        {
            using var log = new StreamReader(_logFile!);
            var buffer = new char[256 * 1024];
            var count = log.ReadBlock(buffer, 0, buffer.Length);
            foreach (var line in new string(buffer, 0, count).Split('\n'))
            {
                const string prefix = "[runtime effective] ";
                if (line.StartsWith(prefix, StringComparison.Ordinal) && line.IndexOf('=', prefix.Length) is var split && split > prefix.Length)
                    values[line[prefix.Length..split]] = line[(split + 1)..].TrimEnd();
                if (line.StartsWith("GemBacking: VA_DEFER requested=", StringComparison.Ordinal))
                {
                    va2 = line.Contains("GEM_VA2=1", StringComparison.Ordinal) ? "Active last launch" : "Inactive last launch";
                    explicitSync = line.Contains("explicit=1", StringComparison.Ordinal) ? "Active last launch" : "Inactive last launch";
                    var token = line.Split(' ').FirstOrDefault(s => s.StartsWith("effective=", StringComparison.Ordinal));
                    if (token is not null) values["KYTY_NATIVE_GPU_VA_DEFER"] = token[10..];
                }
                if (line.StartsWith("KFD_EOP_LOG: registered event ", StringComparison.Ordinal)) eop = true;
            }
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { }
        if (_settingsGame is null) values.Clear();
        return new(values, va2, explicitSync, eop);
    }
}

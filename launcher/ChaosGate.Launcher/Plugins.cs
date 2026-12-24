using System.Globalization;
using System.Text.Json;

namespace ChaosGate.Launcher;

// Read-only: the framework and the plugins own these files.
public static class Plugins
{
    private static string StatePath => Path.Combine(LauncherSettings.HomeDir, "plugins.json");

    private enum Kind { Flag, Choice, Number, Resolution }

    private sealed record Rule(Kind Kind, double Min = 0, double Max = 0, string[]? Choices = null);

    // Client flags a plugin may ask for, with the ranges the client's own help gives.
    private static readonly Dictionary<string, Rule> Allowed = new(StringComparer.Ordinal)
    {
        ["--graphics"] = new(Kind.Choice, Choices: new[] { "original", "enhanced" }),
        ["--ssao"] = new(Kind.Number, 0, 1),
        ["--bloom"] = new(Kind.Number, 0, 1),
        ["--exposure"] = new(Kind.Number, 0.5, 2),
        ["--hdr"] = new(Kind.Flag),
        ["--shadow-distance"] = new(Kind.Number, 0, 24000),
        ["--draw-distance"] = new(Kind.Number, 250, 24000),
        ["--no-distant-lod"] = new(Kind.Flag),
        ["--render-scale"] = new(Kind.Number, 1, 8),
        ["--resolution"] = new(Kind.Resolution),
        ["--presentation-filter"] = new(Kind.Choice, Choices: new[] { "linear", "nearest" }),
        ["--aa"] = new(Kind.Flag),
        ["--fps-cap"] = new(Kind.Number, 0, 1000),
        ["--no-vsync"] = new(Kind.Flag),
        ["--deflicker"] = new(Kind.Flag),
    };

    // The client's console accepts 640x480 through 7680x4320.
    private static bool ValidResolution(string v)
    {
        var parts = v.Split('x');
        return parts.Length == 2
               && int.TryParse(parts[0], NumberStyles.None, CultureInfo.InvariantCulture, out var w)
               && int.TryParse(parts[1], NumberStyles.None, CultureInfo.InvariantCulture, out var h)
               && w >= 640 && w <= 7680 && h >= 480 && h <= 4320;
    }

    public static List<string> Enabled()
    {
        try
        {
            if (!File.Exists(StatePath))
                return new List<string>();
            using var doc = JsonDocument.Parse(File.ReadAllText(StatePath));
            foreach (var p in doc.RootElement.EnumerateObject())
                if (p.Name.Equals("Enabled", StringComparison.OrdinalIgnoreCase) && p.Value.ValueKind == JsonValueKind.Array)
                    return p.Value.EnumerateArray().Where(v => v.ValueKind == JsonValueKind.String).Select(v => v.GetString()!).ToList();
        }
        catch (Exception)
        {
        }
        return new List<string>();
    }

    /// <summary>Hold is set when the framework did not load the plugin on purpose (revoked, paused, waiting for a game version).</summary>
    public sealed record Status(string Name, string? Error, Hold? Hold = null);

    public sealed record Hold(string Badge, string Text);

    /// <summary>Enabled plugins by display name, with the error or hold the framework last recorded for each.</summary>
    /// <summary>The Plugins row: a count that names a single problem, and a tooltip with the problems first, then the other names.</summary>
    public static (string Text, string Detail) Summary(IReadOnlyCollection<Status> enabled)
    {
        var problems = enabled.Where(p => p.Error != null).Concat(enabled.Where(p => p.Error == null && p.Hold != null)).ToList();
        var text = $"{enabled.Count} enabled";
        if (problems.Count == 1)
            text += $", {problems[0].Name} ({(problems[0].Error != null ? "error" : problems[0].Hold!.Badge.ToLowerInvariant())})";
        else if (problems.Count > 1)
            text += $", {problems.Count} with problems";
        var lines = problems.Select(p => $"{p.Name}: {p.Error ?? p.Hold!.Text}").ToList();
        var fine = string.Join(", ", enabled.Except(problems).Select(p => p.Name));
        if (fine.Length > 0)
            lines.Add(fine);
        return (text, string.Join("\n", lines));
    }

    public static List<Status> EnabledStatus()
    {
        var errors = ReadErrors();
        var holds = ReadHolds(Path.Combine(LauncherSettings.HomeDir, "plugin-holds.json"));
        var list = new List<Status>();
        foreach (var id in Enabled())
        {
            if (id.Length == 0 || id.IndexOfAny(Path.GetInvalidFileNameChars()) >= 0)
                continue;
            var name = DisplayName(Path.Combine(LauncherSettings.HomeDir, "plugins", id));
            var error = errors.GetValueOrDefault(id);
            var hold = error == null ? holds.GetValueOrDefault(id) : null;
            list.Add(name == null ? new Status(id, error ?? "not installed") : new Status(name.Length > 0 ? name : id, error, hold));
        }
        return list;
    }

    // Older frameworks do not write it; a missing or unreadable file means no holds.
    public static Dictionary<string, Hold> ReadHolds(string path)
    {
        var result = new Dictionary<string, Hold>(StringComparer.OrdinalIgnoreCase);
        try
        {
            if (!File.Exists(path))
                return result;
            using var doc = JsonDocument.Parse(File.ReadAllText(path));
            if (doc.RootElement.ValueKind != JsonValueKind.Object)
                return result;
            foreach (var p in doc.RootElement.EnumerateObject())
            {
                if (p.Value.ValueKind != JsonValueKind.Object)
                    continue;
                string badge = "", text = "";
                foreach (var f in p.Value.EnumerateObject())
                    if (f.Value.ValueKind == JsonValueKind.String)
                    {
                        if (f.Name.Equals("Badge", StringComparison.OrdinalIgnoreCase))
                            badge = f.Value.GetString()!.Trim();
                        else if (f.Name.Equals("Text", StringComparison.OrdinalIgnoreCase))
                            text = f.Value.GetString()!.Trim();
                    }
                if (text.Length > 0)
                    result[p.Name] = new Hold(badge.Length > 0 ? badge : "HELD", text);
            }
        }
        catch (Exception)
        {
        }
        return result;
    }

    // Null when the plugin folder has no readable plugin.json.
    private static string? DisplayName(string dir)
    {
        try
        {
            var path = Path.Combine(dir, "plugin.json");
            if (!File.Exists(path))
                return null;
            using var doc = JsonDocument.Parse(File.ReadAllText(path), new JsonDocumentOptions { CommentHandling = JsonCommentHandling.Skip, AllowTrailingCommas = true });
            foreach (var p in doc.RootElement.EnumerateObject())
                if (p.Name.Equals("Name", StringComparison.OrdinalIgnoreCase) && p.Value.ValueKind == JsonValueKind.String)
                    return p.Value.GetString()!.Trim();
            return "";
        }
        catch (Exception)
        {
            return null;
        }
    }

    private static Dictionary<string, string> ReadErrors()
    {
        var result = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        try
        {
            var path = Path.Combine(LauncherSettings.HomeDir, "plugin-errors.json");
            if (!File.Exists(path))
                return result;
            using var doc = JsonDocument.Parse(File.ReadAllText(path));
            if (doc.RootElement.ValueKind != JsonValueKind.Object)
                return result;
            foreach (var p in doc.RootElement.EnumerateObject())
                if (p.Value.ValueKind == JsonValueKind.String)
                    result[p.Name] = p.Value.GetString()!;
        }
        catch (Exception)
        {
        }
        return result;
    }

    /// <summary>Allowed client flags requested by enabled plugins in pluginConfigs/NAME/launch.json ({"args": [...]}).</summary>
    public static string LaunchArguments() => string.Join(" ", LaunchArgumentList());

    public static List<string> LaunchArgumentList()
    {
        var perPlugin = new List<IReadOnlyList<string>>();
        foreach (var name in Enabled())
        {
            if (name.IndexOfAny(Path.GetInvalidFileNameChars()) >= 0)
                continue;
            var path = Path.Combine(LauncherSettings.HomeDir, "pluginConfigs", name, "launch.json");
            try
            {
                if (!File.Exists(path))
                    continue;
                using var doc = JsonDocument.Parse(File.ReadAllText(path));
                if (!doc.RootElement.TryGetProperty("args", out var a) || a.ValueKind != JsonValueKind.Array)
                    continue;
                perPlugin.Add(a.EnumerateArray().Where(v => v.ValueKind == JsonValueKind.String).Select(v => v.GetString()!).ToList());
            }
            catch (Exception)
            {
            }
        }
        return FilterArguments(perPlugin);
    }

    /// <summary>The allowed flags with valid values from each plugin's list, in order; the first valid use of a flag wins.</summary>
    public static List<string> FilterArguments(IEnumerable<IReadOnlyList<string>> perPlugin)
    {
        var result = new List<string>();
        var seen = new HashSet<string>(StringComparer.Ordinal);
        foreach (var args in perPlugin)
        {
            for (var i = 0; i < args.Count; i++)
            {
                var flag = args[i];
                if (!Allowed.TryGetValue(flag, out var rule))
                    continue;
                if (rule.Kind == Kind.Flag)
                {
                    if (seen.Add(flag))
                        result.Add(flag);
                    continue;
                }
                // A missing value never takes the next flag in its place.
                if (i + 1 >= args.Count || args[i + 1].StartsWith("--", StringComparison.Ordinal))
                    continue;
                var value = args[++i];
                if (seen.Contains(flag))
                    continue;
                string? accepted = null;
                if (rule.Kind == Kind.Resolution && ValidResolution(value))
                    accepted = value;
                else if (rule.Kind == Kind.Choice && rule.Choices!.Contains(value))
                    accepted = value;
                else if (rule.Kind == Kind.Number
                         && double.TryParse(value, NumberStyles.Float, CultureInfo.InvariantCulture, out var n)
                         && n >= rule.Min && n <= rule.Max)
                    accepted = n.ToString("0.###", CultureInfo.InvariantCulture);
                if (accepted == null)
                    continue;
                seen.Add(flag);
                result.Add(flag + " " + accepted);
            }
        }
        return result;
    }
}

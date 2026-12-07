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

    /// <summary>Allowed client flags requested by enabled plugins in pluginConfigs/NAME/launch.json ({"args": [...]}).</summary>
    public static string LaunchArguments() => string.Join(" ", LaunchArgumentList());

    public static List<string> LaunchArgumentList()
    {
        var result = new List<string>();
        var seen = new HashSet<string>(StringComparer.Ordinal);
        foreach (var name in Enabled())
        {
            if (name.IndexOfAny(Path.GetInvalidFileNameChars()) >= 0)
                continue;
            var path = Path.Combine(LauncherSettings.HomeDir, "pluginConfigs", name, "launch.json");
            List<string> args;
            try
            {
                if (!File.Exists(path))
                    continue;
                using var doc = JsonDocument.Parse(File.ReadAllText(path));
                if (!doc.RootElement.TryGetProperty("args", out var a) || a.ValueKind != JsonValueKind.Array)
                    continue;
                args = a.EnumerateArray().Where(v => v.ValueKind == JsonValueKind.String).Select(v => v.GetString()!).ToList();
            }
            catch (Exception)
            {
                continue;
            }
            for (var i = 0; i < args.Count; i++)
            {
                if (!Allowed.TryGetValue(args[i], out var rule) || !seen.Add(args[i]))
                    continue;
                if (rule.Kind == Kind.Flag)
                {
                    result.Add(args[i]);
                    continue;
                }
                if (i + 1 >= args.Count)
                    break;
                var value = args[++i];
                if (rule.Kind == Kind.Resolution && ValidResolution(value))
                    result.Add(args[i - 1] + " " + value);
                else if (rule.Kind == Kind.Choice && rule.Choices!.Contains(value))
                    result.Add(args[i - 1] + " " + value);
                else if (rule.Kind == Kind.Number
                         && double.TryParse(value, NumberStyles.Float, CultureInfo.InvariantCulture, out var n)
                         && n >= rule.Min && n <= rule.Max)
                    result.Add(args[i - 1] + " " + n.ToString("0.###", CultureInfo.InvariantCulture));
            }
        }
        return result;
    }
}

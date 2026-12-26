using System.ComponentModel;
using System.Diagnostics;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;
using ModelContextProtocol.Server;

namespace Conduit.Tools;

/// <summary>
/// Workshop ("what just happened"): one call that reads the logs of the current or last launch and names what
/// earlier launches did not have. Reads files only: works while the game loads, hangs or is closed.
/// </summary>
[McpServerToolType]
public partial class ReportTools(IPipeClient pipe) : ToolBase(pipe)
{
    private const long MaxLogBytes = 24_000_000;
    private const int KeepSignatures = 40_000;
    private const int SeenScheme = 2;
    private static readonly object SeenLock = new();

    private static string MyGames => Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Personal), "My Games", "Skyrim Special Edition");
    private static string SeenFile => Path.Combine(MyGames, "SKSE", "Vahlok_Conduit_SeenLogLines.json");

    [GeneratedRegex(@"\b(error|warn(ing)?|fail(ed|ure)?|exception|could not|cannot|unable|mismatch(es)?|invalid)\b|\[(E|W|C)\]", RegexOptions.IgnoreCase)]
    private static partial Regex Bad();
    // a count of nothing is not a problem ("MISMATCHES 0", "0 failed", "errors: 0")
    [GeneratedRegex(@"\b(error|warning|fail(ed|ure)?|mismatch(es)?)s?\s*[:=]?\s*0\b|\b0\s+(error|warning|fail(ed|ure)?|mismatch(es)?)s?\b|identityMismatches 0", RegexOptions.IgnoreCase)]
    private static partial Regex Zero();
    [GeneratedRegex(@"^(\s*\[[^\]]*\d[^\]]*\])+\s*|^\s*\d[\d:/.\- ]{6,}\s*")]
    private static partial Regex Stamp();
    // A form id names WHICH thing failed, so it stays: 6 to 8 hex digits with 0x, with a letter and a digit, with a leading 0,
    // or right after "(". Ids made at run time (FF......), addresses, counts and times change every launch and become #.
    [GeneratedRegex(@"(?<id>\b0x(?!ff)[0-9a-f]{6,8}\b|\b(?!ff)(?=[0-9a-f]*[a-f])(?=[0-9a-f]*\d)[0-9a-f]{6,8}\b|\b0\d{7}\b|(?<=\()\d{8}\b)|0x[0-9a-f]+|\b(?=[0-9a-f]*\d)[0-9a-f]{6,16}\b|\d+", RegexOptions.IgnoreCase)]
    private static partial Regex Number();
    [GeneratedRegex(@"\s+")]
    private static partial Regex Blank();
    [GeneratedRegex(@"^(crash-|freezedump|threaddump|Miin_crash)|-previous|\.old", RegexOptions.IgnoreCase)]
    private static partial Regex NotALog();

    internal static string Signature(string file, string line) =>
        file + "|" + Blank().Replace(Number().Replace(Stamp().Replace(line, ""), m => m.Groups["id"].Success ? m.Value.ToLowerInvariant() : "#"), " ").Trim();

    /// <summary>Lines of a log another process may still be writing. Null when it cannot be read.</summary>
    private static List<string>? Lines(string path)
    {
        try
        {
            using var f = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            if (f.Length > MaxLogBytes) f.Seek(-MaxLogBytes, SeekOrigin.End);
            using var r = new StreamReader(f, Encoding.UTF8);
            var text = r.ReadToEnd();
            var all = text.Split('\n').Select(l => l.TrimEnd('\r')).ToList();
            // a last line without its line end is still being written: leave it for the next report
            if (all.Count > 1 && DateTime.UtcNow - File.GetLastWriteTimeUtc(path) < TimeSpan.FromSeconds(5)) all.RemoveAt(all.Count - 1);
            return all;
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException) { return null; }
    }

    private sealed class Seen
    {
        public int Scheme { get; set; }   // how signatures are made; another scheme's lines cannot be compared
        public Dictionary<string, string> Lines { get; set; } = [];   // signature -> launch it was last seen in
    }

    private static Seen LoadSeen(out bool first)
    {
        first = !File.Exists(SeenFile);
        try
        {
            if (!first && JsonSerializer.Deserialize<Seen>(File.ReadAllText(SeenFile)) is { Scheme: SeenScheme } seen) return seen;
        }
        catch (Exception e) when (e is JsonException or IOException) { }
        first = true;
        return new Seen { Scheme = SeenScheme };
    }

    [McpServerTool]
    [Description("What just happened: reads the logs of the current launch (or the last one, when the game is closed) and reports " +
        "problems that no earlier launch had: Papyrus errors and warnings, error and warning lines of every SKSE plugin log, crash " +
        "logs written since that launch began, and load times. Reads files only, so it also answers while the game loads, hangs or is " +
        "closed. The first call ever has nothing to compare with and only learns. A line stays 'new' for the whole launch it first " +
        "appeared in. includeKnown=true also lists what earlier launches had. remember=false leaves the memory of known lines alone.")]
    public Task<object> SessionReport(bool includeKnown = false, bool remember = true, int maxPerLog = 8)
    {
        maxPerLog = Math.Clamp(maxPerLog, 1, 100);
        var skse = Path.Combine(MyGames, "SKSE");
        if (!Directory.Exists(skse)) return Task.FromResult<object>(new { error = "No SKSE log folder at " + skse });

        // The launch: the running game's start, else when skse64.log was created anew (SKSE rewrites it at every start).
        DateTime? began = null;
        var running = false;
        foreach (var p in Process.GetProcessesByName("SkyrimSE"))
            using (p)
                try { running = true; began = p.StartTime.ToUniversalTime(); } catch (Exception e) when (e is System.ComponentModel.Win32Exception or InvalidOperationException) { }
        // The loader's log names the launch the same way while the game runs and after it closed.
        var loader = StartFromLog(Path.Combine(skse, "skse64_loader.log"));
        if (loader is DateTime l0 && (began is null || Math.Abs((l0 - began.Value).TotalSeconds) < 60)) began = l0;
        began ??= File.GetLastWriteTimeUtc(Path.Combine(skse, "skse64.log")).AddMinutes(-2);
        var since = began.Value.AddSeconds(-1);
        var launch = began.Value.ToString("yyyy-MM-dd HH:mm:ss");

        lock (SeenLock)
        {
            var seen = LoadSeen(out var first);
            var logs = new List<object>();
            var unread = new List<string>();
            int newLines = 0, knownLines = 0;
            var files = new DirectoryInfo(skse).EnumerateFiles("*.log").Where(f => !NotALog().IsMatch(f.Name) && f.LastWriteTimeUtc >= since)
                .Select(f => (f.FullName, f.Name)).ToList();
            var papyrus = Path.Combine(MyGames, "Logs", "Script", "Papyrus.0.log");
            if (File.Exists(papyrus) && File.GetLastWriteTimeUtc(papyrus) >= since) files.Insert(0, (papyrus, "Papyrus.0.log"));

            foreach (var (path, name) in files)
            {
                if (Lines(path) is not { } lines) { unread.Add(name); continue; }
                var isPapyrus = name.StartsWith("Papyrus", StringComparison.Ordinal);
                var found = new Dictionary<string, (int count, string sample, bool isNew)>();
                for (var i = 0; i < lines.Count; i++)
                {
                    var line = lines[i];
                    if (line.Length == 0) continue;
                    if (line.Length > 2000) line = line[..2000];
                    // the log's own words: an indented stack line under a Papyrus error is part of that error
                    if (isPapyrus ? !(line.Contains("error:", StringComparison.OrdinalIgnoreCase) || line.Contains("warning:", StringComparison.OrdinalIgnoreCase))
                                  : !Bad().IsMatch(line) || !Bad().IsMatch(Zero().Replace(line, ""))) continue;
                    var text = line.Trim();
                    if (isPapyrus)   // the first script frame says who did it
                        for (var j = i + 1; j < Math.Min(i + 4, lines.Count); j++)
                            if (lines[j].StartsWith("\t[", StringComparison.Ordinal) || lines[j].StartsWith("    [", StringComparison.Ordinal)) { text += "  <- " + lines[j].Trim(); break; }
                    var sig = Signature(name, text);
                    if (found.TryGetValue(sig, out var had)) { found[sig] = had with { count = had.count + 1 }; continue; }
                    var isNew = !first && (!seen.Lines.TryGetValue(sig, out var when) || when == launch + "*");
                    found[sig] = (1, text.Length > 400 ? text[..400] + "..." : text, isNew);
                }
                // a trailing * marks a line first met in this launch: it stays new until the next one
                foreach (var (sig, v) in found) seen.Lines[sig] = v.isNew ? launch + "*" : launch;
                var fresh = found.Values.Where(v => v.isNew).ToArray();
                newLines += fresh.Length;
                knownLines += found.Count - fresh.Length;
                var show = includeKnown ? found.Values.OrderByDescending(v => v.isNew).ToArray() : fresh;
                if (show.Length > 0)
                    logs.Add(new { log = name, newKinds = fresh.Length, knownKinds = found.Count - fresh.Length,
                                   lines = show.Take(maxPerLog).Select(v => new { v.count, isNew = includeKnown ? v.isNew : (bool?)null, text = v.sample }).ToArray(),
                                   notShown = show.Length > maxPerLog ? show.Length - maxPerLog : (int?)null });
            }

            var crashes = new DirectoryInfo(skse).EnumerateFiles("crash-*.log").Where(f => f.LastWriteTimeUtc >= since).OrderBy(f => f.LastWriteTimeUtc)
                .Select(f => new { f.Name, what = f.Length == 0 ? "empty: the game died before the log was written"
                                                                : Lines(f.FullName)?.FirstOrDefault(l => l.StartsWith("Unhandled", StringComparison.Ordinal))?.Trim() })
                // Miin keeps its record under a date from the next launch on; empty means no crash
                .Concat(new DirectoryInfo(skse).EnumerateFiles("Miin_crash*.log").Where(f => f.Length > 0 && f.LastWriteTimeUtc >= since)
                    .Select(f => new { f.Name, what = Lines(f.FullName)?.FirstOrDefault(l => l.StartsWith("code=", StringComparison.Ordinal))?.Trim() })).ToArray();
            var before = Lines(Path.Combine(skse, "CrashLogger.log"))?.FirstOrDefault(l => l.Contains("Previous session", StringComparison.Ordinal));
            if (before != null) before = Stamp().Replace(before, "").Trim();

            string? notRemembered = null;
            if (remember)
            {
                if (seen.Lines.Count > KeepSignatures)
                    seen.Lines = seen.Lines.OrderByDescending(k => k.Value, StringComparer.Ordinal).Take(KeepSignatures).ToDictionary(k => k.Key, k => k.Value);
                try
                {
                    var tmp = SeenFile + ".tmp";
                    File.WriteAllText(tmp, JsonSerializer.Serialize(seen));
                    File.Move(tmp, SeenFile, overwrite: true);
                }
                catch (Exception e) when (e is IOException or UnauthorizedAccessException) { notRemembered = e.Message; }
            }

            return Task.FromResult<object>(new
            {
                launch = began.Value.ToLocalTime().ToString("yyyy-MM-dd HH:mm:ss"),
                gameRunning = running,
                note = first ? "First report: nothing to compare with yet. Every line was learned; the next launch shows what is new." : null,
                crashLogs = crashes.Length > 0 ? crashes : null,
                launchBefore = before,   // CrashLogger's word on how the launch before this one ended
                newKinds = newLines, knownKinds = knownLines, logsRead = files.Count - unread.Count,
                unread = unread.Count > 0 ? unread : null,
                notRemembered,
                logs,
                loads = Loads(Path.Combine(skse, "FasterLoadscreens.log"), since)
            });
        }
    }

    [McpServerTool]
    [Description("Is the game there, and what is it doing right now? Answers during a loading screen and after a crash, when other " +
        "tools cannot: running, uptime, memory, whether its window answers, whether Conduit answers, whether a loading screen is up " +
        "(for how long, going where), and crash logs of the last 10 minutes. It never waits for the game's main thread.")]
    public async Task<object> GameStatus()
    {
        var skse = Path.Combine(MyGames, "SKSE");
        string[]? Crashes() => Directory.Exists(skse) && new DirectoryInfo(skse).EnumerateFiles("*crash*.log")
            .Where(f => (f.Name.StartsWith("crash-", StringComparison.Ordinal) || f.Name.StartsWith("Miin_crash", StringComparison.Ordinal) && f.Length > 0) &&
                        f.LastWriteTimeUtc > DateTime.UtcNow.AddMinutes(-10)).Select(f => f.Name).ToArray() is { Length: > 0 } c ? c : null;
        var games = Process.GetProcessesByName("SkyrimSE");
        try
        {
            if (games.Length == 0)
                return new { state = "closed", recentCrashLogs = Crashes() };
            var g = games[0];
            double? up = null; long? mb = null; bool? answers = null;
            try
            {
                up = Math.Round((DateTime.Now - g.StartTime).TotalSeconds);
                mb = g.PrivateMemorySize64 >> 20;
                // not Process.Responding: that waits up to 5 s for a loading game, and the screen is gone by then
                answers = g.MainWindowHandle == IntPtr.Zero ? null : !IsHungAppWindow(g.MainWindowHandle);
            }
            catch (Exception e) when (e is System.ComponentModel.Win32Exception or InvalidOperationException) { }
            System.Text.Json.Nodes.JsonNode? screen = null;
            string? noAnswer = null;
            try { screen = (await _pipe.SendRequestAsync("ping"))?["screen"]; }
            catch (ModelContextProtocol.McpException e) { noAnswer = e.Message; }
            // the answer can take a while: the game may have closed meanwhile
            try { if (g.HasExited) return new { state = "closed", note = "it closed while being asked", recentCrashLogs = Crashes() }; }
            catch (Exception e) when (e is System.ComponentModel.Win32Exception or InvalidOperationException) { }
            var loading = (bool?)screen?["loading"] == true;
            return new
            {
                state = noAnswer != null ? (up < 120 ? "starting" : "running, Conduit does not answer") : loading ? "loading" : "running",
                note = noAnswer is null && screen is null ? "whether a loading screen is up is unknown: the plugin is older than this server" : null,
                loadingTo = (string?)screen?["to"],
                loadingForSeconds = loading ? Math.Round((double)screen!["forSeconds"]!, 1) : (double?)null,
                upSeconds = up, privateMB = mb, windowAnswers = answers, noAnswer,
                recentCrashLogs = Crashes()
            };
        }
        finally { foreach (var p in games) p.Dispose(); }
    }

    [System.Runtime.InteropServices.DllImport("user32.dll")]
    private static extern bool IsHungAppWindow(IntPtr window);

    private static DateTime? StartFromLog(string path)
    {
        // the loader writes one log per start and is done within a second
        return File.Exists(path) ? File.GetLastWriteTimeUtc(path).AddSeconds(-2) : null;
    }

    [GeneratedRegex(@"Load #\d+ TOTAL: .*= ([\d.]+)s")]
    private static partial Regex LoadTotal();

    /// <summary>Seconds until playable per loading screen; only on a list with Faster Loadscreens.</summary>
    private static object? Loads(string path, DateTime since)
    {
        if (!File.Exists(path) || File.GetLastWriteTimeUtc(path) < since || Lines(path) is not { } lines) return null;
        var t = lines.Select(l => LoadTotal().Match(l)).Where(m => m.Success)
            .Select(m => double.Parse(m.Groups[1].Value, System.Globalization.CultureInfo.InvariantCulture)).ToArray();
        return t.Length == 0 ? null : new { count = t.Length, first = t[0], slowest = t.Max(), last = t.TakeLast(10).ToArray() };
    }
}

namespace Conduit.Tools;

/// <summary>
/// Vahlok merge awareness. A list replaces plugins with ports (`... Port Pnnn.esp`, renamed, ids
/// usually kept) and merges (`... Merge Gnnn.esp`: override-only merges keep ids; own-record merges renumber). A
/// caller asking about an ORIGINAL plugin + id must get the record that ACTUALLY LOADS now.
///
/// Rules:
///   - "loads" = checked in plugins.txt (or implicit: in loadorder.txt and not listed in plugins.txt) AND served by an
///     enabled mod folder or Game Root\Data. An enabled folder alone proves nothing.
///   - a plugin that loads answers for itself: Translate returns null (a restored original beats stale manifests).
///   - edges are kept PER FOLDER (no global dictionary a sibling can overwrite). A folder with VAHLOK_IDMAP.tsv is an
///     EXPLICIT carrier: an id it has no row for is not carried (fail closed). A folder without one keeps ids.
///   - every path from (plugin, id) is followed (breadth-first, visited set, so cycles end) to the first LOADED plugin
///     on it; exactly one distinct answer is returned, several or none give null.
/// Read-only. Reloaded when any manifest or the profile's plugins.txt / loadorder.txt / modlist.txt changes.
/// </summary>
public static class MergeMap
{
    private sealed record Carrier(string Esp, HashSet<string> Members, Dictionary<string, (string plugin, uint id)>? Ids);

    private static readonly object Lock = new();
    private static List<Carrier> _carriers = new();
    private static HashSet<string> _loaded = new(StringComparer.OrdinalIgnoreCase);
    private static string _stamp = "";

    public static string? ModsDir()
    {
        var sp = Environment.GetEnvironmentVariable("SKYRIM_PATH");
        if (string.IsNullOrWhiteSpace(sp)) return null;
        try
        {
            var root = Path.GetDirectoryName(Path.GetFullPath(sp.TrimEnd('\\', '/')));
            var mods = root is null ? null : Path.Combine(root, "mods");
            return mods is not null && Directory.Exists(mods) ? mods : null;
        }
        catch { return null; }
    }

    private static IEnumerable<string> Folders(string mods) =>
        Directory.EnumerateDirectories(mods, "Vahlok - *")
            .Where(d => Path.GetFileName(d).Contains(" Merge G") || Path.GetFileName(d).Contains(" Port P"))
            .OrderBy(d => d, StringComparer.OrdinalIgnoreCase);

    private static string? ProfileDir(string mods)
    {
        var root = Path.GetDirectoryName(mods)!;
        string? prof = null;
        var ini = Path.Combine(root, "ModOrganizer.ini");
        if (File.Exists(ini))
            foreach (var l in File.ReadLines(ini))
                if (l.StartsWith("selected_profile=", StringComparison.OrdinalIgnoreCase))
                {
                    prof = l.Split('=', 2)[1].Trim();
                    if (prof.StartsWith("@ByteArray(") && prof.EndsWith(")")) prof = prof[11..^1];
                }
        var profiles = Path.Combine(root, "profiles");
        if (prof is null && Directory.Exists(profiles) && Directory.GetDirectories(profiles).Length == 1)
            prof = Path.GetFileName(Directory.GetDirectories(profiles)[0]);
        var dir = prof is null ? null : Path.Combine(profiles, prof);
        return dir is not null && Directory.Exists(dir) ? dir : null;
    }

    private static string Stamp(IEnumerable<string> files) =>
        string.Join("|", files.Select(f => f + ":" + (File.Exists(f) ? File.GetLastWriteTimeUtc(f).Ticks : 0)));

    private static void Load()
    {
        var mods = ModsDir();
        if (mods is null) return;
        var prof = ProfileDir(mods);
        var folders = Folders(mods).ToList();
        var watch = folders.SelectMany(d => new[] { Path.Combine(d, "VAHLOK_MERGE.tsv"), Path.Combine(d, "VAHLOK_IDMAP.tsv"),
                                                    Path.Combine(d, "VAHLOK_ALIAS.tsv") })
            .Concat(prof is null ? Array.Empty<string>() :
                new[] { "plugins.txt", "loadorder.txt", "modlist.txt" }.Select(n => Path.Combine(prof, n)));
        var stamp = (prof ?? "?") + "|" + Stamp(watch);
        lock (Lock)
        {
            if (stamp == _stamp) return;
            var carriers = new List<Carrier>();
            foreach (var d in folders)
            {
                var esp = Path.GetFileName(d) + ".esp";
                var members = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
                var mf = Path.Combine(d, "VAHLOK_MERGE.tsv");
                if (File.Exists(mf))
                    foreach (var line in File.ReadLines(mf).Skip(1))
                    {
                        var m = line.Split('\t')[0].Trim();
                        if (m.Length > 0 && !m.Equals(esp, StringComparison.OrdinalIgnoreCase)) members.Add(m);
                    }
                Dictionary<string, (string, uint)>? ids = null;
                var idf = Path.Combine(d, "VAHLOK_IDMAP.tsv");
                if (File.Exists(idf))
                {
                    ids = new Dictionary<string, (string, uint)>(StringComparer.OrdinalIgnoreCase);
                    foreach (var line in File.ReadLines(idf))
                    {
                        var c = line.Split('\t');
                        if (c.Length != 2) continue;
                        var to = c[1].Trim().Split(':', 2);
                        if (to.Length == 2 && uint.TryParse(to[0], System.Globalization.NumberStyles.HexNumber, null, out var nid))
                            ids[c[0].Trim()] = (to[1].Trim(), nid);
                    }
                }
                // a merge rebuilt FROM two deployed merges also carries their ids;
                // VAHLOK_ALIAS.tsv maps each retired parent id (`id:Parent.esp`) to this merge, in the IDMAP row format
                var af = Path.Combine(d, "VAHLOK_ALIAS.tsv");
                if (File.Exists(af) && ids is not null)
                    foreach (var line in File.ReadLines(af))
                    {
                        var c = line.Split('\t');
                        if (c.Length != 2) continue;
                        var from = c[0].Trim().Split(':', 2);
                        var to = c[1].Trim().Split(':', 2);
                        if (from.Length == 2 && to.Length == 2 &&
                            uint.TryParse(to[0], System.Globalization.NumberStyles.HexNumber, null, out var aid))
                        {
                            members.Add(from[1].Trim());
                            ids[c[0].Trim()] = (to[1].Trim(), aid);
                        }
                    }
                if (members.Count > 0) carriers.Add(new Carrier(esp, members, ids));
            }
            var loaded = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            if (prof is not null)
            {
                var pl = Path.Combine(prof, "plugins.txt");
                var lo = Path.Combine(prof, "loadorder.txt");
                var ml = Path.Combine(prof, "modlist.txt");
                var listed = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
                var checkedP = new List<string>();
                if (File.Exists(pl))
                    foreach (var l in File.ReadLines(pl))
                    {
                        var t = l.Trim();
                        if (t.Length == 0 || t.StartsWith("#")) continue;
                        listed.Add(t.TrimStart('*'));
                        if (t.StartsWith("*")) checkedP.Add(t[1..]);
                    }
                if (File.Exists(lo))
                    foreach (var l in File.ReadLines(lo))
                    {
                        var t = l.Trim();
                        if (t.Length > 0 && !t.StartsWith("#") && !listed.Contains(t)) checkedP.Add(t);   // implicit
                    }
                var enabled = File.Exists(ml)
                    ? File.ReadLines(ml).Where(l => l.StartsWith("+")).Select(l => l[1..].Trim()).ToList()
                    : new List<string>();
                var data = Path.Combine(Path.GetDirectoryName(mods)!, "Game Root", "Data");
                var sp = Environment.GetEnvironmentVariable("SKYRIM_PATH");
                var data2 = string.IsNullOrWhiteSpace(sp) ? data : Path.Combine(sp, "Data");
                foreach (var p in checkedP)
                    if (enabled.Any(m => File.Exists(Path.Combine(mods, m, p))) || File.Exists(Path.Combine(data, p))
                        || File.Exists(Path.Combine(data2, p)))
                        loaded.Add(p);
            }
            _carriers = carriers; _loaded = loaded; _stamp = stamp;
        }
    }

    /// <summary>True when the carrier graph reachable from `plugin` (member -> carrier, by name) has a cycle: the
    /// manifests disagree on direction, so no answer is trustworthy even where a loaded plugin is reached first.</summary>
    private static bool ReachesCycle(string plugin)
    {
        var state = new Dictionary<string, int>(StringComparer.OrdinalIgnoreCase);   // 1 on stack, 2 done
        bool Dfs(string n)
        {
            state[n] = 1;
            foreach (var c in _carriers)
            {
                if (!c.Members.Contains(n)) continue;
                state.TryGetValue(c.Esp, out var s);
                if (s == 1 || (s == 0 && Dfs(c.Esp))) return true;
            }
            state[n] = 2;
            return false;
        }
        return Dfs(plugin.Trim());
    }

    /// <summary>Every loaded answer reachable from (plugin, id); id null = follow names only.</summary>
    private static List<(string plugin, uint id)> Resolve(string plugin, uint? id)
    {
        if (ReachesCycle(plugin)) return new List<(string, uint)>();
        var answers = new List<(string, uint)>();
        var start = (plugin.Trim(), id ?? 0u);
        var seen = new HashSet<string>(StringComparer.OrdinalIgnoreCase) { $"{start.Item2:X6}:{start.Item1}" };
        var names = new HashSet<string>(StringComparer.OrdinalIgnoreCase) { start.Item1 };
        var q = new Queue<(string p, uint i)>();
        q.Enqueue(start);
        while (q.Count > 0)
        {
            var (p, i) = q.Dequeue();
            foreach (var c in _carriers)
            {
                if (!c.Members.Contains(p)) continue;
                (string p, uint i) next;
                if (id is not null && c.Ids is not null)
                {
                    if (!c.Ids.TryGetValue($"{i:X6}:{p}", out var hit)) continue;    // explicit map, no row: not carried
                    next = (hit.plugin, hit.id);
                }
                else next = (c.Esp, i);
                // a carrier chain that returns to a plugin already on it is broken provenance (manifests disagree on
                // direction): no answer at all, never a partial one (cycle-from-alias)
                if (names.Contains(next.p)) return new List<(string, uint)>();
                names.Add(next.p);
                if (!seen.Add($"{next.i:X6}:{next.p}")) continue;
                if (_loaded.Contains(next.p))
                {
                    if (!answers.Any(a => a.Item1.Equals(next.p, StringComparison.OrdinalIgnoreCase) && a.Item2 == next.i))
                        answers.Add((next.p, next.i));
                }
                else q.Enqueue(next);
            }
        }
        return answers;
    }

    /// <summary>The loaded plugin that now carries this plugin's records, or null if it loads itself, was never
    /// merged / ported, or reaches several loaded carriers.</summary>
    public static string? MergedInto(string plugin)
    {
        Load();
        lock (Lock)
        {
            if (_loaded.Contains(plugin.Trim())) return null;
            var a = Resolve(plugin, null).Select(x => x.plugin).Distinct(StringComparer.OrdinalIgnoreCase).ToList();
            return a.Count == 1 ? a[0] : null;
        }
    }

    /// <summary>Old plugin + local id -> (loaded plugin, local id, renumbered?), or null if the old plugin loads
    /// itself, the record is not carried, or the answer is ambiguous.</summary>
    public static (string plugin, uint id, bool renumbered)? Translate(string plugin, uint localId)
    {
        Load();
        lock (Lock)
        {
            if (_loaded.Contains(plugin.Trim())) return null;
            // a full RUNTIME id of a light plugin is FE + 12-bit slot + 12-bit local id; of a full
            // plugin, an 8-bit slot + 24-bit id. Either way only the local part names the record.
            var local = (localId >> 24) == 0xFE ? localId & 0xFFF : localId & 0xFFFFFF;
            var a = Resolve(plugin, local);
            return a.Count == 1 ? (a[0].plugin, a[0].id, a[0].id != local) : null;
        }
    }

    public static int Count
    {
        get
        {
            Load();
            lock (Lock)
                return _carriers.SelectMany(c => c.Members).Distinct(StringComparer.OrdinalIgnoreCase)
                    .Count(m => !_loaded.Contains(m) && MergedIntoUnlocked(m) is not null);
        }
    }

    private static string? MergedIntoUnlocked(string plugin)
    {
        var a = Resolve(plugin, null).Select(x => x.plugin).Distinct(StringComparer.OrdinalIgnoreCase).ToList();
        return a.Count == 1 ? a[0] : null;
    }
}

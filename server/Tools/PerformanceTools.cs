using System.ComponentModel;
using System.Text.Json.Nodes;
using ModelContextProtocol.Server;

namespace Conduit.Tools;

/// <summary>Frame rate and what limits it. The plugin does the measuring.</summary>
[McpServerToolType]
public class PerformanceTools : ToolBase
{
    public PerformanceTools(IPipeClient pipe) : base(pipe) { }

    [McpServerTool(Name = "measure_performance")]
    [Description("Frame rate, 1% low, hitches, and what holds the game back (limitedBy: graphics card, processor main thread / another " +
        "thread, monitor = vsync, or unclear when the numbers do not prove it, with the likely answer beside it) and the numbers behind it: the graphics card's and each thread's share of the time, video and " +
        "system memory. action: sample (default; measures `seconds`, 1-60, 10 if not given, and waits), or start / stop to measure while other commands run " +
        "(walking, a teleport; loading screens are left out; it ends by itself after `seconds`, 900 if not given, and stop still gives the result). The scene is reported: only compare samples with the same scene, and set " +
        "hour and weather first. A difference smaller than perSecond.spread is noise; for a before / after take three samples of 15 s " +
        "each. vsync=off shows frames without waiting for the monitor during the sample only: use it to see what something costs (when " +
        "limitedBy is monitor the frame rate hides it); keep (default) is what the player gets. Moving somewhere new? Let it settle " +
        "about 10 s. detail=true: every second's rate and 12 threads.")]
    public async Task<object> MeasurePerformance(string action = "sample", double? seconds = null, string vsync = "keep", bool detail = false) =>
        DeserializeResponse(await _pipe.SendRequestAsync("measure_performance",
            new JsonObject { ["action"] = action, ["seconds"] = seconds ?? (action == "start" ? 900 : 10), ["vsync"] = vsync, ["detail"] = detail },
            20000 + (int)(Math.Clamp(seconds ?? 10, 1, 60) * 1000)));
}

using Microsoft.Extensions.DependencyInjection;
using Microsoft.Extensions.Hosting;
using Microsoft.Extensions.Logging;
using ModelContextProtocol.Server;

namespace Conduit;

class Program
{
    static async Task Main(string[] args)
    {
        var builder = Host.CreateApplicationBuilder(args);

        // Configure logging to stderr (stdout is for MCP protocol)
        builder.Logging.AddConsole(consoleLogOptions =>
        {
            consoleLogOptions.LogToStandardErrorThreshold = LogLevel.Trace;
        });

        // Register pipe client as singleton (concrete + interface)
        builder.Services.AddSingleton<PipeClient>();
        builder.Services.AddSingleton<IPipeClient>(sp => sp.GetRequiredService<PipeClient>());

        // Configure MCP server with stdio transport and auto-discover tools
        var mcp = builder.Services
            .AddMcpServer(options =>
            {
                options.ServerInfo = new()
                {
                    Name = "Conduit",
                    Version = "1.0.0"
                };
            })
            .WithStdioServerTransport();

        // all tools cost ~40 KB (~10k tokens) of schema for a host that loads every schema up front.
        // CONDUIT_TOOL_CLASSES=PlayerTools,WorldTools,... registers only those tool classes (names as in Tools/);
        // unset keeps every tool. An unknown name is an error, not a silent empty server.
        var only = Environment.GetEnvironmentVariable("CONDUIT_TOOL_CLASSES");
        if (string.IsNullOrWhiteSpace(only))
        {
            mcp.WithToolsFromAssembly();
        }
        else
        {
            var all = typeof(Program).Assembly.GetTypes()
                .Where(t => t.GetCustomAttributes(typeof(ModelContextProtocol.Server.McpServerToolTypeAttribute), false).Length > 0)
                .ToDictionary(t => t.Name, StringComparer.OrdinalIgnoreCase);
            var picked = new List<Type>();
            foreach (var name in only.Split(',', StringSplitOptions.RemoveEmptyEntries | StringSplitOptions.TrimEntries))
            {
                if (!all.TryGetValue(name, out var t))
                    throw new InvalidOperationException(
                        $"CONDUIT_TOOL_CLASSES: no tool class '{name}'. Known: {string.Join(", ", all.Keys.OrderBy(k => k))}");
                picked.Add(t);
            }
            if (picked.Count == 0)   // "," passed the blank check and silently served zero tools
                throw new InvalidOperationException(
                    $"CONDUIT_TOOL_CLASSES='{only}' names no tool class. Known: {string.Join(", ", all.Keys.OrderBy(k => k))}");
            // the non-generic WithTools(IEnumerable<Type>) registered NOTHING in SDK 0.4.0-preview.3 (tools/list then
            // answered "method not available"), so call the documented generic WithTools<T>() per class
            var generic = typeof(McpServerBuilderExtensions).GetMethods()
                .First(m => m.Name == "WithTools" && m.IsGenericMethodDefinition && m.GetParameters().Length is 1 or 2
                            && m.GetGenericArguments().Length == 1);
            foreach (var t in picked)
            {
                var callArgs = generic.GetParameters().Length == 1 ? new object?[] { mcp } : new object?[] { mcp, null };
                generic.MakeGenericMethod(t).Invoke(null, callArgs);
            }
        }

        await builder.Build().RunAsync();
    }
}

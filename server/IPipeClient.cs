using System.Text.Json.Nodes;

namespace Conduit;

/// <summary>
/// Interface for named pipe communication with the SKSE plugin
/// </summary>
public interface IPipeClient : IDisposable
{
    bool IsConnected { get; }
    Task<bool> TryConnectAsync();
    Task<JsonNode?> SendRequestAsync(string action, JsonObject? parameters = null);
    // a per-request response timeout (wait_for may legitimately block up to 60 s). Default implementation
    // keeps any other IPipeClient (tests, mocks) working unchanged.
    Task<JsonNode?> SendRequestAsync(string action, JsonObject? parameters, int responseTimeoutMs)
        => SendRequestAsync(action, parameters);
    Task<bool> PingAsync();
}

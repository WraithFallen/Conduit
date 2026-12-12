using System.IO.Pipes;
using System.Text.Json;
using System.Text.Json.Nodes;

namespace Conduit;

/// <summary>
/// Named pipe client that communicates with the SKSE plugin running inside Skyrim
/// </summary>
public class PipeClient : IPipeClient
{
    private const string PipeName = "VahlokConduit";
    private const int ConnectTimeoutMs = 3000;
    private const int ResponseTimeoutMs = 10000;

    private NamedPipeClientStream? _pipe;
    private StreamReader? _reader;
    private StreamWriter? _writer;
    private readonly SemaphoreSlim _sendLock = new(1, 1);

    public bool IsConnected => _pipe?.IsConnected ?? false;

    /// <summary>
    /// Try to connect to the SKSE plugin's named pipe
    /// </summary>
    // with the game closed every tool call used to wait the full ConnectTimeoutMs, so
    // N calls cost N timeouts. WaitNamedPipe answers ERROR_FILE_NOT_FOUND at once when no pipe exists, and unlike
    // opening the pipe it does NOT take the plugin's single instance, so a busy plugin still gets the full wait.
    [System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode,
        SetLastError = true)]
    private static extern bool WaitNamedPipe(string name, uint timeoutMs);
    private const int ErrorFileNotFound = 2;

    private static bool PipeAbsent()
    {
        if (!OperatingSystem.IsWindows()) return false;
        if (WaitNamedPipe(@"\\.\pipe\" + PipeName, 1)) return false;
        return System.Runtime.InteropServices.Marshal.GetLastWin32Error() == ErrorFileNotFound;
    }

    public async Task<bool> TryConnectAsync()
    {
        try
        {
            Disconnect();
            if (PipeAbsent())
            {
                return false;   // the game (or the plugin) is not running: say so now, not after 3 s
            }

            _pipe = new NamedPipeClientStream(".", PipeName, PipeDirection.InOut);
            await _pipe.ConnectAsync(ConnectTimeoutMs);

            _reader = new StreamReader(_pipe);
            _writer = new StreamWriter(_pipe) { AutoFlush = true };

            _refusedAt = null;
            return true;
        }
        catch (UnauthorizedAccessException)
        {
            // SkyLink upstream BUG-150 (MIT): the pipe exists but Windows refused this process. A game started as
            // administrator (or by an elevated MO2) makes a pipe a normal process can't open: not the plugin failing.
            Disconnect();
            _refusedAt = DateTime.UtcNow;
            Console.Error.WriteLine("[Conduit] Connection to the game's pipe refused (access denied): elevation mismatch.");
            return false;
        }
        catch (TimeoutException)
        {
            Disconnect();
            _refusedAt = null;
            return false;
        }
        catch (Exception ex)
        {
            Disconnect();
            _refusedAt = null;
            Console.Error.WriteLine($"[Conduit] Connecting to the game's pipe failed: {ex.GetType().Name}: {ex.Message}");
            return false;
        }
    }

    private static DateTime? _refusedAt;

    /// <summary>True when the last connection attempt, within the last minute, was refused by Windows (access denied).</summary>
    internal static bool AccessRefused => _refusedAt is DateTime at && DateTime.UtcNow - at < TimeSpan.FromMinutes(1);

    internal const string ElevationMismatchNote =
        "Windows refused the connection to the game's pipe (access denied): the game and Conduit run at different " +
        "elevation. Start MO2 and the Claude host both normally (not as administrator), or both as administrator.";

    // Script call targets whose last call timed out, and when (BUG-118 port).
    private static readonly Dictionary<string, DateTime> StuckTargets = [];
    private static readonly TimeSpan StuckFor = TimeSpan.FromSeconds(30);

    private static void NoteStuckScriptTarget(string target)
    {
        lock (StuckTargets) StuckTargets[target] = DateTime.UtcNow;
    }

    /// <summary>Why a script call on this target isn't sent now, or null when it can be.</summary>
    private static string? StuckScriptTarget(string target)
    {
        DateTime when;
        lock (StuckTargets)
        {
            if (!StuckTargets.TryGetValue(target, out when)) return null;
            if (DateTime.UtcNow - when > StuckFor) { StuckTargets.Remove(target); return null; }
        }
        var ago = (int)(DateTime.UtcNow - when).TotalSeconds;
        var wait = Math.Max(1, (int)(StuckFor.TotalSeconds - ago));
        return $"Script calls on {target} aren't being answered: one {ago} s ago timed out and is still queued in the game's " +
               $"script engine, so another would only queue behind it. Not sent; retry in {wait} s. Usually another script holds " +
               "that object (the Papyrus log says 'Waiting on other stack for call'); StackReport shows what the engine is busy with.";
    }

    /// <summary>
    /// Send a request to the SKSE plugin and wait for a response
    /// </summary>
    public Task<JsonNode?> SendRequestAsync(string action, JsonObject? parameters = null)
        => SendRequestAsync(action, parameters, ResponseTimeoutMs);

    public async Task<JsonNode?> SendRequestAsync(string action, JsonObject? parameters, int responseTimeoutMs)
    {
        // SkyLink upstream v1.7.0 BUG-118 (MIT): a script call that timed out stays queued in the game's script engine for
        // good; another call on the same target soon after only queues behind it, so it is refused at once. Conduit's call
        // has no separate target field: the key is the script plus its first argument (the object for a member call).
        string? scriptTarget = null;
        // the key was the class plus the first array argument, but a member call's object is the envelope's
        // "self", so any timeout blocked the whole class. Now only waiting member calls are tracked, keyed by their object
        // (as upstream does by target); static calls and noWait calls are never refused.
        if (action == "call_papyrus_function" && parameters?["args"] is JsonObject env &&
            env["self"]?.ToString() is { Length: > 0 } self &&
            !(env["noWait"] is JsonValue nw && nw.TryGetValue<bool>(out var noWait) && noWait))
        {
            var id = self.Trim();
            if (id.StartsWith("0x", StringComparison.OrdinalIgnoreCase)) id = id[2..];
            scriptTarget = id.TrimStart('0').ToUpperInvariant();
        }
        if (scriptTarget != null && StuckScriptTarget(scriptTarget) is string stuck) throw new ModelContextProtocol.McpException(stuck);
        await _sendLock.WaitAsync();
        try
        {
            var request = new JsonObject
            {
                ["id"] = Guid.NewGuid().ToString(),
                ["action"] = action,
                ["params"] = parameters ?? new JsonObject()
            };
            var requestLine = request.ToJsonString();

            // Ported from SkyLink upstream 1372c5d (v1.1.0): a pipe left over from a previous game
            // session still reports itself connected until written to, so the first call after a restart failed with
            // "Pipe is broken". A failed WRITE never reached the plugin, so reconnect and send it once more; a failure
            // after the write is not retried (the action may have run).
            for (int attempt = 0; ; attempt++)
            {
                if (!IsConnected)
                {
                    bool connected = await TryConnectAsync();
                    if (!connected)
                    {
                        throw new ModelContextProtocol.McpException(
                            "Cannot connect to Skyrim. Make sure the game is running with SKSE and the Vahlok_Conduit is loaded.");
                    }
                }

                try
                {
                    await _writer!.WriteLineAsync(requestLine);
                    await _writer.FlushAsync();
                    break;
                }
                catch (IOException) when (attempt == 0)
                {
                    Disconnect();
                }
            }

            // Read response with timeout
            using var cts = new CancellationTokenSource(responseTimeoutMs);
            var responseLine = await _reader!.ReadLineAsync(cts.Token);

            if (string.IsNullOrEmpty(responseLine))
            {
                Disconnect();
                throw new ModelContextProtocol.McpException("Empty response from SKSE plugin - connection may have been lost");
            }

            // a malformed reply ("{" + newline) leaked a JsonException past the McpException contract
            JsonNode? response;
            try { response = JsonNode.Parse(responseLine); }
            catch (JsonException ex)
            {
                Disconnect();   // the stream is out of step with the plugin; start the next call clean
                throw new ModelContextProtocol.McpException("Malformed response from SKSE plugin: " + ex.Message);
            }
            if (response == null)
            {
                throw new ModelContextProtocol.McpException("Failed to parse response from SKSE plugin");
            }

            var success = response["success"]?.GetValue<bool>() ?? false;
            if (!success)
            {
                var error = response["error"]?.GetValue<string>() ?? "Unknown error from SKSE plugin";
                if (scriptTarget != null && error.StartsWith("Papyrus call timed out", StringComparison.Ordinal)) NoteStuckScriptTarget(scriptTarget);
                // An InvalidOperationException would reach the agent only as "An
                // error occurred invoking '<tool>'", hiding the plugin's own reason ("Object has no lock", "Already
                // unlocked"). The MCP SDK passes an McpException's message through, still as an error result.
                throw new ModelContextProtocol.McpException(error);
            }

            // the plugin puts its clock block beside "data"; keep it visible to tools as "_clock"
            var data = response["data"];
            if (scriptTarget != null) lock (StuckTargets) StuckTargets.Remove(scriptTarget);
            if (data is JsonObject obj && response["clock"] is JsonNode clock)
            {
                obj["_clock"] = clock.DeepClone();
            }
            return data;
        }
        catch (OperationCanceledException)
        {
            Disconnect();
            throw new ModelContextProtocol.McpException("Timed out waiting for response from SKSE plugin - game may be loading or paused");
        }
        catch (IOException)
        {
            Disconnect();
            throw new ModelContextProtocol.McpException("Lost connection to Skyrim - the game may have been closed");
        }
        finally
        {
            _sendLock.Release();
        }
    }

    /// <summary>
    /// Check if the SKSE plugin is reachable
    /// </summary>
    public async Task<bool> PingAsync()
    {
        try
        {
            await SendRequestAsync("ping");
            return true;
        }
        catch
        {
            return false;
        }
    }

    private void Disconnect()
    {
        // Upstream 1372c5d: disposing a writer on a broken pipe flushes and throws, which must not replace the error
        // already being reported.
        try { _writer?.Dispose(); } catch (IOException) { } catch (ObjectDisposedException) { }
        try { _reader?.Dispose(); } catch (IOException) { } catch (ObjectDisposedException) { }
        try { _pipe?.Dispose(); } catch (IOException) { } catch (ObjectDisposedException) { }
        _writer = null;
        _reader = null;
        _pipe = null;
    }

    public void Dispose()
    {
        Disconnect();
        _sendLock.Dispose();
    }
}

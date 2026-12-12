#pragma once

#include <atomic>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <cstdint>

// Forward declare HANDLE as void* to avoid including windows.h in header
// (CommonLibSSE-NG requires its headers before any Windows API includes)
using PipeHandle = void*;

namespace Conduit {

    class PipeServer {
    public:
        PipeServer();
        ~PipeServer();

        void Start();
        void Stop();

    private:
        void ServerLoop();
        void HandleClient(PipeHandle pipe);
        void ReapClients(bool a_all);

        // one thread per connected client. The accept loop used to create the next pipe instance only
        // after HandleClient returned, so a connected .NET MCP server (which keeps its pipe open) locked out
        // oculory_run.py, and a 300 s wait_for held the only thread for its whole wait.
        struct Client {
            PipeHandle pipe = nullptr;
            std::thread thread;
            std::atomic<bool> done{false};
            std::mutex handleMutex;   // Stop's CancelIoEx and the thread's CloseHandle never interleave
            bool closed = false;      // guarded by handleMutex
        };
        std::list<std::unique_ptr<Client>> _clients;
        std::mutex _clientsMutex;

        std::thread _thread;
        std::atomic<bool> _running{false};
        PipeHandle _stopEvent;

        static constexpr const char* PIPE_NAME = "\\\\.\\pipe\\VahlokConduit";
        static constexpr unsigned long BUFFER_SIZE = 65536;
        static constexpr size_t kMaxClients = 8;   // a runaway client loop cannot exhaust threads
        static constexpr int kStopWaitMs = 2000;   // per client, then detach
    };

}

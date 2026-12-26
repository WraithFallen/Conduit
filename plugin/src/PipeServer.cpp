// CommonLibSSE headers MUST come before Windows API
#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

// Now safe to include Windows API
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "PipeServer.h"
#include "Protocol.h"

#include <string>
#include <vector>

namespace Conduit {

    PipeServer::PipeServer() {
        _stopEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    }

    PipeServer::~PipeServer() {
        Stop();
        if (_stopEvent != INVALID_HANDLE_VALUE) {
            CloseHandle(static_cast<HANDLE>(_stopEvent));
        }
    }

    void PipeServer::Start() {
        if (_running.exchange(true)) return;

        ResetEvent(static_cast<HANDLE>(_stopEvent));
        _thread = std::thread(&PipeServer::ServerLoop, this);
    }

    void PipeServer::Stop() {
        if (!_running.exchange(false)) return;

        SetEvent(static_cast<HANDLE>(_stopEvent));

        HANDLE dummy = CreateFileA(
            PIPE_NAME, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
            OPEN_EXISTING, 0, nullptr);
        if (dummy != INVALID_HANDLE_VALUE) {
            CloseHandle(dummy);
        }

        if (_thread.joinable()) {
            _thread.join();
        }
        ReapClients(true);
    }

    // Join finished client threads; with a_all, first cancel the blocking ReadFile of every live one (Stop).
    // a client can be INSIDE a request (a wait_for of up to 300 s) rather than in ReadFile, so a cancel
    // does not reach it and an unbounded join held plugin shutdown -- i.e. game exit -- for the rest of that wait.
    // Stop now waits up to kStopWaitMs per client and then DETACHES it; the Client object is leaked on purpose, since
    // the detached thread still uses it and the process is exiting.
    void PipeServer::ReapClients(bool a_all) {
        std::lock_guard lock(_clientsMutex);
        for (auto it = _clients.begin(); it != _clients.end();) {
            Client& c = **it;
            if (a_all && !c.done) {
                std::lock_guard hl(c.handleMutex);
                if (!c.closed) {
                    CancelIoEx(static_cast<HANDLE>(c.pipe), nullptr);
                }
            }
            if (a_all && !c.done) {
                for (int waited = 0; !c.done && waited < kStopWaitMs; waited += 20) Sleep(20);
            }
            if (c.done || !a_all) {
                if (!c.done) { ++it; continue; }
                if (c.thread.joinable()) c.thread.join();
                it = _clients.erase(it);
            } else {
                SKSE::log::warn("Pipe client still in a request after {} ms at Stop; detaching it", kStopWaitMs);
                if (c.thread.joinable()) c.thread.detach();
                (void)it->release();
                it = _clients.erase(it);
            }
        }
    }

    void PipeServer::ServerLoop() {
        SKSE::log::info("Pipe server thread started");

        while (_running) {
            HANDLE pipe = CreateNamedPipeA(
                PIPE_NAME,
                PIPE_ACCESS_DUPLEX,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                PIPE_UNLIMITED_INSTANCES,
                BUFFER_SIZE,
                BUFFER_SIZE,
                0,
                nullptr);

            if (pipe == INVALID_HANDLE_VALUE) {
                SKSE::log::error("CreateNamedPipe failed: {}", GetLastError());
                Sleep(1000);
                continue;
            }

            SKSE::log::info("Waiting for pipe client connection...");

            BOOL connected = ConnectNamedPipe(pipe, nullptr)
                ? TRUE
                : (GetLastError() == ERROR_PIPE_CONNECTED ? TRUE : FALSE);

            if (!_running) {
                CloseHandle(pipe);
                break;
            }

            if (!connected) {
                CloseHandle(pipe);
                continue;
            }

            ReapClients(false);
            size_t live = 0;
            {
                std::lock_guard lock(_clientsMutex);
                live = _clients.size();
            }
            if (live >= kMaxClients) {
                SKSE::log::warn("Pipe client refused: {} clients already connected", live);
                DisconnectNamedPipe(pipe);
                CloseHandle(pipe);
                continue;
            }

            SKSE::log::info("Client connected to pipe ({} other client(s) live)", live);
            auto client = std::make_unique<Client>();
            Client* c = client.get();
            c->pipe = static_cast<PipeHandle>(pipe);
            {
                std::lock_guard lock(_clientsMutex);
                _clients.push_back(std::move(client));
            }
            // the client thread owns the handle: it disconnects and closes it, then marks itself done for reaping
            try {
                c->thread = std::thread([this, c, pipe]() {
                    HandleClient(c->pipe);
                    {
                        std::lock_guard hl(c->handleMutex);
                        DisconnectNamedPipe(pipe);
                        CloseHandle(pipe);
                        c->closed = true;
                    }
                    SKSE::log::info("Client disconnected");
                    c->done = true;
                });
            } catch (const std::exception& e) {
                // an escaping std::system_error here would terminate the game
                SKSE::log::error("Could not start a pipe client thread: {}", e.what());
                std::lock_guard lock(_clientsMutex);
                _clients.remove_if([c](const std::unique_ptr<Client>& p) { return p.get() == c; });
                DisconnectNamedPipe(pipe);
                CloseHandle(pipe);
            }
        }

        SKSE::log::info("Pipe server thread stopped");
    }

    void PipeServer::HandleClient(PipeHandle pipeHandle) {
        HANDLE pipe = static_cast<HANDLE>(pipeHandle);
        std::vector<char> buffer(BUFFER_SIZE);
        std::string lineBuffer;

        while (_running) {
            DWORD bytesRead = 0;
            BOOL success = ReadFile(pipe, buffer.data(), BUFFER_SIZE - 1, &bytesRead, nullptr);

            if (!success || bytesRead == 0) {
                DWORD err = GetLastError();
                if (err == ERROR_BROKEN_PIPE) {
                    break;
                }
                SKSE::log::error("ReadFile failed: {}", err);
                break;
            }

            lineBuffer.append(buffer.data(), bytesRead);

            size_t pos;
            while ((pos = lineBuffer.find('\n')) != std::string::npos) {
                std::string line = lineBuffer.substr(0, pos);
                lineBuffer.erase(0, pos + 1);

                if (!line.empty() && line.back() == '\r') {
                    line.pop_back();
                }

                if (line.empty()) continue;

                // the WHOLE request and response used to be logged at info with flush_on(info), so a large
                // reply (inventory, search_forms, the Papyrus catalog) was formatted, written and flushed on this
                // thread before it was sent. Info now carries a bounded prefix (it holds the id and action) and the
                // byte counts; the bodies are at debug (VAHLOK_CONDUIT_DEBUG=1).
                SKSE::log::info("Received request ({} B): {}", line.size(), std::string_view(line).substr(0, 160));
                SKSE::log::debug("Request body: {}", line);

                std::string response;
                try {   // nothing may escape a pipe thread: it would terminate the game
                    response = Protocol::HandleRequest(line);
                } catch (const std::exception& e) {
                    SKSE::log::error("Request failed: {}", e.what());
                    response = "{\"id\":\"\",\"success\":false,\"error\":\"internal error handling the request\"}\n";
                }

                SKSE::log::info("Sending response ({} B)", response.size());
                SKSE::log::debug("Response body: {}", response);

                DWORD bytesWritten = 0;
                success = WriteFile(pipe, response.c_str(),
                    static_cast<DWORD>(response.size()), &bytesWritten, nullptr);

                if (!success) {
                    SKSE::log::error("WriteFile failed: {}", GetLastError());
                    return;
                }

                FlushFileBuffers(pipe);
            }
        }
    }

}

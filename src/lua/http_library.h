#pragma once

#include <cinatra/ylt/coro_io/io_context_pool.hpp>

#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "lua_library.h"

namespace cinatra {
class coro_http_client;
}

struct HttpLibraryState {
    coro_io::ExecutorWrapper<>* exec = nullptr;
    std::atomic<bool> shutting_down{false};

    // In-flight clients. Every request / download hop / websocket flow keeps its
    // client here for exactly as long as it may be awaiting I/O, so that
    // HttpLibrary::Close() can abort them all: a run that ends (interrupted,
    // timed out, or simply returned) with a request in flight must not pin its
    // socket and coroutine frame for the life of the process. Before this the
    // frames simply parked on the io_context for good once the engine stopped
    // it (2026-12-01, bw2 3.0.8: each interrupted mid-request run left one
    // socket nothing ever read again; an abandoned 80 MB download kept 7.9 MB
    // in the kernel).
    void Track(const std::shared_ptr<cinatra::coro_http_client>& client);
    void Untrack(const cinatra::coro_http_client* client);
    // Closes every tracked client. The pending I/O then completes with
    // operation_aborted on the io_context's next iterations and the flows
    // unwind — but only if those iterations run: io_context::stop() discards
    // the completions and strands the coroutines again, so the owner of the
    // io_context has to drain them (bernard-engine's HttpContext::Stop does).
    void AbortInFlight();

private:
    // Keyed by client, with a reference count: a websocket's handshake flow,
    // its read pump and its send/close flows all track the SAME client, and
    // the entry has to outlive every one of them.
    std::mutex in_flight_mtx_;
    std::unordered_map<const cinatra::coro_http_client*,
                       std::pair<std::weak_ptr<cinatra::coro_http_client>, size_t>> in_flight_;
};

class HttpLibrary : public LuaLibrary {
public:
    explicit HttpLibrary(coro_io::ExecutorWrapper<>& exec);
    ~HttpLibrary() override;

    std::string name() const override { return "http"; }
    void Open(lua_State* L) override;
    void Close(lua_State* L) override;

private:
    coro_io::ExecutorWrapper<>& exec_;
};

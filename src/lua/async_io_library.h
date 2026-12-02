#pragma once

#include <asio.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "lua_library.h"

struct AsyncIOState {
    std::reference_wrapper<asio::io_context> ioc;
    std::atomic<bool> shutting_down{false};

    // Live handles (files, processes). async.open / async.exec register theirs
    // here and AsyncIOLibrary::Close() abandons every one still alive — the
    // same cleanup as its __gc, done while the io_context still runs.
    // Before this a run that ended with I/O in flight (interrupted during
    // p:read(), a child left running by a script that returned) left the
    // handles to the state's own collection: a child got SIGTERM and a single
    // non-blocking waitpid probe, which never caught the exit, so every
    // abandoned async.exec left a zombie (2026-12-02).
    struct Tracked {
        std::weak_ptr<void> alive;
        std::function<void()> abandon;  // the handle's __gc cleanup
    };
    void Track(std::weak_ptr<void> alive, std::function<void()> abandon);

    std::mutex tracked_mtx;
    std::vector<Tracked> tracked;
};

class AsyncIOLibrary : public LuaLibrary {
public:
    explicit AsyncIOLibrary(asio::io_context& ioc);
    ~AsyncIOLibrary() override;

    std::string name() const override { return "async"; }
    void Open(lua_State* L) override;
    void Close(lua_State* L) override;

private:
    asio::io_context& ioc_;
};

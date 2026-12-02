// A run that ends with http I/O in flight must not pin its connection for the
// life of the process. HttpLibrary::Close() aborts every in-flight client —
// request, download hop, websocket — so the coroutine awaiting it resumes with
// an error on the next io iterations and releases its socket. Those iterations
// have to run: bernard-engine drains the io_context for it (HttpContext::Stop),
// here the fixture's io thread is still running.
//
// Before the fix each run interrupted mid-request left one socket behind that
// nothing ever read again (2026-12-01, bw2 3.0.8 on a Pixel 5: five interrupts,
// four stuck sockets, 7.9 MB of an abandoned download left in the kernel).

#include "http_library.h"
#include "lua_runtime.h"

#include <gtest/gtest.h>

#include <asio.hpp>
#include <async_simple/coro/Lazy.h>
#include <async_simple/coro/SyncAwait.h>

#include <array>
#include <atomic>
#include <chrono>
#include <dirent.h>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unistd.h>

#define AWAIT(lazy) async_simple::coro::syncAwait(lazy)

namespace {

// Open descriptors of this process: /proc/self/fd on Linux, /dev/fd on macOS.
size_t OpenFdCount() {
    const char* dir_path = std::filesystem::exists("/proc/self/fd") ? "/proc/self/fd" : "/dev/fd";
    DIR* dir = opendir(dir_path);
    if (!dir) return 0;
    size_t n = 0;
    while (readdir(dir) != nullptr) ++n;
    closedir(dir);
    return n;
}

// Linux only: where the open descriptors point, for a leak message.
std::string FdTargets() {
#ifdef __linux__
    std::string out;
    if (DIR* dir = opendir("/proc/self/fd")) {
        const int self = dirfd(dir);
        while (auto* e = readdir(dir)) {
            const int fd = atoi(e->d_name);
            if (fd == self) continue;
            char buf[512];
            const ssize_t n = readlink(("/proc/self/fd/" + std::string(e->d_name)).c_str(),
                                       buf, sizeof buf - 1);
            if (n > 0) out += std::to_string(fd) + ":" + std::string(buf, n) + " | ";
        }
        closedir(dir);
    }
    return out;
#else
    return {};
#endif
}

bool WaitUntil(const std::function<bool()>& pred, std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

// Answers every request with `head`, then idles on a read that completes only
// when the peer hangs up — that is the event under test. `connections` counts
// request heads served, `hangups` the clients that went away.
class IdleServer {
public:
    IdleServer(asio::io_context& ioc, std::string head)
        : acceptor_(ioc, asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 0)),
          head_(std::move(head)) {}

    uint16_t port() const { return acceptor_.local_endpoint().port(); }
    int connections() const { return connections_.load(); }
    int hangups() const { return hangups_.load(); }

    void start() { accept(); }

private:
    void accept() {
        auto socket = std::make_shared<asio::ip::tcp::socket>(acceptor_.get_executor());
        acceptor_.async_accept(*socket, [this, socket](std::error_code ec) mutable {
            if (ec) return;
            accept();  // next connection
            auto buf = std::make_shared<asio::streambuf>();
            asio::async_read_until(*socket, *buf, "\r\n\r\n",
                [this, socket, buf](std::error_code ec, size_t) mutable {
                    if (ec) return;
                    asio::async_write(*socket, asio::buffer(head_),
                        [this, socket](std::error_code ec, size_t) mutable {
                            if (ec) return;
                            connections_.fetch_add(1);
                            idle(socket);
                        });
                });
        });
    }

    // Completes with EOF / reset as soon as the client closes its side.
    void idle(const std::shared_ptr<asio::ip::tcp::socket>& socket) {
        auto buf = std::make_shared<std::array<char, 256>>();
        socket->async_read_some(asio::buffer(*buf),
            [this, socket, buf](std::error_code ec, size_t) mutable {
                if (ec) {
                    hangups_.fetch_add(1);
                    std::error_code ignored;
                    socket->close(ignored);
                } else {
                    idle(socket);
                }
            });
    }

    asio::ip::tcp::acceptor acceptor_;
    std::string head_;
    std::atomic<int> connections_{0};
    std::atomic<int> hangups_{0};
};

// A 200 whose body never finishes: the client parks in the body read for good.
constexpr char kStallBody[] =
    "HTTP/1.1 200 OK\r\nContent-Length: 1000000000\r\n\r\n0123456789abcdef";

// Handshake reply for a websocket that then says nothing (same canned accept
// as ws_echo_probe_test).
constexpr char kWs101[] =
    "HTTP/1.1 101 Switching Protocols\r\n"
    "Upgrade: websocket\r\n"
    "Connection: Upgrade\r\n"
    "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
    "\r\n";

class HttpAbortTest : public ::testing::Test {
protected:
    void SetUp() override {
        work = std::make_unique<asio::executor_work_guard<asio::io_context::executor_type>>(
            asio::make_work_guard(ioc));
        exec = std::make_unique<coro_io::ExecutorWrapper<>>(ioc.get_executor());
        io_thread = std::thread([this]() { ioc.run(); });
        rt = LuaRuntime::Builder()
            .RegisterLibrary(std::make_shared<HttpLibrary>(*exec))
            .Create();
        // Warm-up: the runtime creates its executor's descriptors on first use
        // — a baseline taken before that would count them as a leak.
        AWAIT(rt->RunScript("return 1"));
    }

    void TearDown() override {
        rt.reset();
        work.reset();
        ioc.stop();
        if (io_thread.joinable()) io_thread.join();
    }

    // Runs the script on this thread and interrupts the runtime from another
    // one as soon as `connected` turns true — i.e. with the request in flight.
    ScriptResult RunInterrupted(const std::string& script,
                                const std::function<bool()>& connected) {
        std::thread interrupter([this, &connected]() {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (!connected() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            rt->Interrupt();
        });
        ScriptResult r = AWAIT(rt->RunScript(script));
        interrupter.join();
        return r;
    }

    // What bernard-engine's Release() does once a run is over, in its order:
    // arm the gate, then run the hooks — HttpLibrary::Close() aborts the
    // in-flight clients there.
    void TeardownLikeEngine() {
        rt->BeginShutdown();
        rt->RunTeardownHooksSync();
    }

    static std::string WithPort(std::string script, uint16_t port) {
        for (auto pos = script.find("__PORT__"); pos != std::string::npos;
             pos = script.find("__PORT__"))
            script.replace(pos, 8, std::to_string(port));
        return script;
    }

    asio::io_context ioc{1};
    std::unique_ptr<asio::executor_work_guard<asio::io_context::executor_type>> work;
    std::unique_ptr<coro_io::ExecutorWrapper<>> exec;
    std::thread io_thread;
    LuaRuntime::Ptr rt;
};

TEST_F(HttpAbortTest, RequestInterruptedMidBodyHangsUpOnClose) {
    IdleServer server(ioc, kStallBody);
    server.start();
    // After the server is up: starting it initializes the io_context's reactor
    // and opens the listening socket — infrastructure, not part of the count.
    const size_t fds_before = OpenFdCount();

    ScriptResult r = RunInterrupted(
        WithPort(R"(
            local http = require("http")
            local status, body, err = http.request({
                url = "http://127.0.0.1:__PORT__/", timeout = 600000,
            })
            return status
        )", server.port()),
        [&] { return server.connections() == 1; });
    EXPECT_NE(r.status, LUA_OK) << "script should have been interrupted";

    // The run is over but its socket is not — nothing closed it yet.
    EXPECT_EQ(server.hangups(), 0);

    TeardownLikeEngine();
    EXPECT_TRUE(WaitUntil([&] { return server.hangups() == 1; }, std::chrono::seconds(2)))
        << "interrupted request left its connection open";
    EXPECT_EQ(OpenFdCount(), fds_before) << "descriptor left behind by the aborted request\n  " << FdTargets();
}

TEST_F(HttpAbortTest, DownloadInterruptedMidBodyHangsUpOnClose) {
    IdleServer server(ioc, kStallBody);
    server.start();
    const size_t fds_before = OpenFdCount();  // see the request test
    auto dir = std::filesystem::temp_directory_path() /
               ("http_abort_dl_" + std::to_string(::getpid()));
    std::filesystem::remove_all(dir);
    const std::string path = (dir / "out.bin").string();

    std::string script = WithPort(R"(
        local http = require("http")
        local status, p, err = http.download({
            url = "http://127.0.0.1:__PORT__/", path = "__PATH__", timeout = 600000,
        })
        return status
    )", server.port());
    script.replace(script.find("__PATH__"), 8, path);
    ScriptResult r = RunInterrupted(
        script,
        [&] { return server.connections() == 1; });
    (void)r;

    TeardownLikeEngine();
    EXPECT_TRUE(WaitUntil([&] { return server.hangups() == 1; }, std::chrono::seconds(2)))
        << "interrupted download left its connection open";
    EXPECT_FALSE(std::filesystem::exists(path));
    EXPECT_FALSE(std::filesystem::exists(path + ".tmp"));
    EXPECT_EQ(OpenFdCount(), fds_before) << "descriptor left behind by the aborted download\n  " << FdTargets();
    std::filesystem::remove_all(dir);
}

// A websocket left open by a script that finished normally: its read pump is
// I/O in flight like any other, and Close() must take the connection down.
TEST_F(HttpAbortTest, OpenWebsocketHangsUpOnClose) {
    IdleServer server(ioc, kWs101);
    server.start();
    const size_t fds_before = OpenFdCount();  // see the request test

    ScriptResult r = AWAIT(rt->RunScript(WithPort(R"(
        local http = require("http")
        local ws = http.ws_create("ws://127.0.0.1:__PORT__/")
        local ok, err = ws:connect()
        assert(ok, "connect failed: " .. tostring(err))
        return ok
    )", server.port())));
    ASSERT_EQ(r.status, LUA_OK) << r.error;
    ASSERT_EQ(server.connections(), 1);

    TeardownLikeEngine();
    EXPECT_TRUE(WaitUntil([&] { return server.hangups() == 1; }, std::chrono::seconds(2)))
        << "websocket left open by a finished run kept its connection";
    EXPECT_EQ(OpenFdCount(), fds_before) << "descriptor left behind by the aborted websocket\n  " << FdTargets();
}

}  // namespace

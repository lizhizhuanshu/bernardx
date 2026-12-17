// A run that ends with async I/O in flight must not leave anything behind: a
// child the script no longer waits for is terminated and reaped — neither left
// running nor left as a zombie — and p:close() never parks the io thread.
//
// Before 2026-12-02 an abandoned child got SIGTERM and a single non-blocking
// waitpid probe, run before the child had any chance to exit, so every
// async.exec whose handle was collected left a zombie. And p:close() waited
// with a BLOCKING waitpid on the io thread: a run interrupted while waiting on
// a long-lived child parked that thread — and the engine's teardown, which
// joins it — until the child exited.
//
// Linux only: the children are found through /proc.

#include "async_io_library.h"
#include "lua_runtime.h"

#include <gtest/gtest.h>

#include <asio.hpp>

#include <async_simple/coro/Lazy.h>
#include <async_simple/coro/SyncAwait.h>

#include <cerrno>
#include <chrono>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <functional>
#include <future>
#include <memory>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#define AWAIT(lazy) async_simple::coro::syncAwait(lazy)

namespace {

// A long sleep; the odd duration doubles as the marker the child is found by.
#define kSleep "sleep 987.654"
// Ignores SIGTERM: only the SIGKILL after the grace period takes it down. The
// marker sits in an assignment so no grandchild carries it (double quotes:
// the script passes it in a Lua single-quoted string); the loop's sleeps
// die on their own within 200 ms once the shell is gone.
#define kStubborn "M=987.653; trap \"\" TERM; while :; do sleep 0.2; done"
#define kSleepShort "sleep 3.321"

std::string ReadCmdline(pid_t pid) {
    std::ifstream f("/proc/" + std::to_string(pid) + "/cmdline");
    std::string s((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    for (char& c : s) {
        if (c == '\0') c = ' ';
    }
    return s;
}

// Descendants of this process (any thread — async.exec forks from the
// runtime's executor) whose command line carries `marker`. Restricted to the
// family on purpose: an unrelated process with the marker in its own command
// line (the shell that runs the tests, an editor) must not count.
std::vector<pid_t> FindByMarker(const std::string& marker) {
    std::vector<int> family;
    if (DIR* tasks = opendir("/proc/self/task")) {
        while (auto* e = readdir(tasks)) {
            // "." and ".." would read as pid 0 — and everything is a
            // descendant of pid 0.
            if (const int tid = atoi(e->d_name); tid > 0) family.push_back(tid);
        }
        closedir(tasks);
    }
    const auto in_family = [&family](int pid) {
        return std::find(family.begin(), family.end(), pid) != family.end();
    };
    std::vector<std::pair<pid_t, pid_t>> procs;  // (pid, ppid)
    if (DIR* dir = opendir("/proc")) {
        while (auto* e = readdir(dir)) {
            const int pid = atoi(e->d_name);
            if (pid <= 0) continue;
            std::ifstream f("/proc/" + std::to_string(pid) + "/stat");
            std::string line;
            if (!std::getline(f, line)) continue;
            const auto rp = line.rfind(')');
            if (rp == std::string::npos) continue;
            std::istringstream rest(line.substr(rp + 2));
            std::string state;
            int ppid = 0;
            rest >> state >> ppid;
            procs.emplace_back(pid, ppid);
        }
        closedir(dir);
    }
    std::vector<pid_t> out;
    for (bool grew = true; grew;) {
        grew = false;
        for (auto& [pid, ppid] : procs) {
            if (in_family(ppid) && !in_family(pid)) {
                family.push_back(pid);
                grew = true;
            }
        }
    }
    for (int pid : family) {
        if (pid != getpid() && ReadCmdline(pid).find(marker) != std::string::npos) {
            out.push_back(pid);
        }
    }
    return out;
}

size_t OpenFdCount() {
    size_t n = 0;
    if (DIR* dir = opendir("/proc/self/fd")) {
        while (readdir(dir) != nullptr) ++n;
        closedir(dir);
    }
    return n;
}

bool WaitUntil(const std::function<bool()>& pred, std::chrono::milliseconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return pred();
}

class AsyncIOAbortTest : public ::testing::Test {
protected:
    void SetUp() override {
        tmpdir = std::filesystem::temp_directory_path() /
                 ("async_io_abort_" + std::to_string(::getpid()));
        std::filesystem::remove_all(tmpdir);
        std::filesystem::create_directories(tmpdir);

        work = std::make_unique<asio::executor_work_guard<asio::io_context::executor_type>>(
            asio::make_work_guard(ioc));
        io_thread = std::thread([this]() { ioc.run(); });

        rt = LuaRuntime::Builder()
            .RegisterLibrary(std::make_shared<AsyncIOLibrary>(ioc))
            .Create();
    }

    void TearDown() override {
        rt.reset();
        StopIo();
        std::filesystem::remove_all(tmpdir);
    }

    // What bernard-engine's Release() does once a run is over: arm the gate,
    // run the hooks — AsyncIOLibrary::Close() abandons every live handle
    // there — then stop the io_context and join its thread.
    void TeardownLikeEngine() {
        rt->BeginShutdown();
        rt->RunTeardownHooksSync();
    }

    void StopIo() {
        work.reset();
        ioc.stop();
        if (io_thread.joinable()) io_thread.join();
    }

    // Runs the script here and interrupts the runtime from another thread once
    // `in_flight` turns true.
    ScriptResult RunInterrupted(const std::string& script,
                                const std::function<bool()>& in_flight) {
        std::thread interrupter([this, &in_flight]() {
            WaitUntil(in_flight, std::chrono::seconds(10));
            rt->Interrupt();
        });
        ScriptResult r = AWAIT(rt->RunScript(script));
        interrupter.join();
        return r;
    }

    asio::io_context ioc{1};
    std::unique_ptr<asio::executor_work_guard<asio::io_context::executor_type>> work;
    std::thread io_thread;
    LuaRuntime::Ptr rt;
    std::filesystem::path tmpdir;
};

// A script that returned without closing its process: the run is over, the
// child must be gone and reaped once the library closed.
TEST_F(AsyncIOAbortTest, AbandonedChildIsTerminatedAndReaped) {
    auto r = AWAIT(rt->RunScript(std::string("local async = require('async')\n"
                                             "local p = async.exec('" kSleep "')\n"
                                             "return 1\n")));
    ASSERT_EQ(r.status, LUA_OK) << r.error;
    // sh -c forks for the command (dash), so the shell AND the sleep carry the
    // marker: both must go.
    auto kids = FindByMarker("987.654");
    ASSERT_GE(kids.size(), 1u);

    TeardownLikeEngine();

    EXPECT_TRUE(FindByMarker("987.654").empty()) << "child left running by a finished run";
    for (pid_t kid : kids) {
        int status = 0;
        errno = 0;
        // ECHILD: reaped by us. ESRCH: never ours (a grandchild) and gone.
        EXPECT_EQ(waitpid(kid, &status, WNOHANG), -1) << kid;
        EXPECT_TRUE(errno == ECHILD || errno == ESRCH)
            << "child " << kid << " left behind, errno=" << errno;
    }
}

// SIGTERM alone does not end it: the grace period must end in SIGKILL.
TEST_F(AsyncIOAbortTest, AbandonedChildIgnoringSigtermIsKilled) {
    auto r = AWAIT(rt->RunScript(std::string("local async = require('async')\n"
                                             "local p = async.exec('" kStubborn "')\n"
                                             "return 1\n")));
    ASSERT_EQ(r.status, LUA_OK) << r.error;
    auto kids = FindByMarker("987.653");
    ASSERT_GE(kids.size(), 1u);

    const auto t0 = std::chrono::steady_clock::now();
    TeardownLikeEngine();
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    EXPECT_TRUE(FindByMarker("987.653").empty()) << "child ignoring SIGTERM left running";
    for (pid_t kid : kids) {
        int status = 0;
        errno = 0;
        EXPECT_EQ(waitpid(kid, &status, WNOHANG), -1) << kid;
        EXPECT_TRUE(errno == ECHILD || errno == ESRCH)
            << "child " << kid << " left behind, errno=" << errno;
    }
    EXPECT_LT(elapsed, std::chrono::seconds(2)) << "reap took too long";
}

// Interrupted while p:close() waited for a long-lived child: the teardown
// must not sit in that wait (pre-fix the io thread blocked in waitpid until
// the child exited), and the child must not outlive the run.
TEST_F(AsyncIOAbortTest, InterruptedCloseDoesNotParkIoThread) {
    const auto t0 = std::chrono::steady_clock::now();
    ScriptResult r = RunInterrupted(
        std::string("local async = require('async')\n"
                    "local p = async.exec('" kSleepShort "')\n"
                    "return p:close()\n"),
        [] { return !FindByMarker("sleep 3.321").empty(); });
    EXPECT_NE(r.status, LUA_OK) << "script should have been interrupted";

    TeardownLikeEngine();
    StopIo();
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    EXPECT_LT(elapsed, std::chrono::milliseconds(1500))
        << "teardown waited for the child (" << elapsed.count() << " ms)";
    EXPECT_TRUE(FindByMarker("sleep 3.321").empty()) << "child left behind by the interrupted close";
}

// A file whose read is in flight: Close() releases the descriptor right away,
// before the io_context is stopped and before the Lua state is collected.
TEST_F(AsyncIOAbortTest, FileReadInFlightIsReleasedOnClose) {
    const std::string fifo = (tmpdir / "fifo").string();
    ASSERT_EQ(::mkfifo(fifo.c_str(), 0600), 0);
    // A writer keeps the FIFO open so the script's read blocks instead of EOF.
    const int r = ::open(fifo.c_str(), O_RDONLY | O_NONBLOCK);
    ASSERT_GE(r, 0);
    const int w = ::open(fifo.c_str(), O_WRONLY | O_NONBLOCK);
    ASSERT_GE(w, 0);
    ::close(r);
    // The io_context creates its reactor descriptors on the first async
    // operation — get that over with before counting.
    {
        asio::steady_timer warm(ioc);
        warm.expires_after(std::chrono::milliseconds(0));
        auto done = std::make_shared<std::promise<void>>();
        warm.async_wait([done](asio::error_code) { done->set_value(); });
        done->get_future().wait();
    }
    const size_t fds_before = OpenFdCount();

    ScriptResult res = RunInterrupted(
        "local async = require('async')\n"
        "local f = async.open('" + fifo + "', 'r')\n"
        "return f:read('*l')\n",
        [&] { return OpenFdCount() > fds_before; });
    EXPECT_NE(res.status, LUA_OK) << "script should have been interrupted";

    TeardownLikeEngine();
    EXPECT_EQ(OpenFdCount(), fds_before)
        << "descriptor of an interrupted read left open until GC";
    ::close(w);
}

// Normal process handling must be unaffected: a child's exit code still comes
// back through p:close(), read after exit still works.
TEST_F(AsyncIOAbortTest, NormalCloseStillReturnsExitCode) {
    const auto t0 = std::chrono::steady_clock::now();
    auto r = AWAIT(rt->RunScript(R"(
        local async = require('async')
        local p = async.exec("echo out; exit 7")
        local data = p:read('*a')
        local code = p:close()
        assert(data == 'out\n', 'got ' .. tostring(data))
        assert(code == 7, 'got ' .. tostring(code))
    )"));
    EXPECT_EQ(r.status, LUA_OK) << r.error;
    EXPECT_LT(std::chrono::steady_clock::now() - t0, std::chrono::seconds(2));
}

// A finished p:close() must let go of what its exit poll held: the handle, the
// poll timer and the runtime itself. Until 2026-12-17 the poll closure captured
// the shared_ptr that owned it, so the chain never died — every p:close() left
// one handle, one timer, the library state and the runtime behind for the life
// of the process.
TEST_F(AsyncIOAbortTest, FinishedCloseLetsGoOfRuntime) {
    std::weak_ptr<LuaRuntime> alive = rt;
    auto r = AWAIT(rt->RunScript(R"(
        local async = require('async')
        local p = async.exec("exit 7")
        assert(p:close() == 7)
    )"));
    ASSERT_EQ(r.status, LUA_OK) << r.error;

    // The io thread destroys the last poll step's handler once it returns; a
    // round trip through the io_context puts us behind that.
    {
        auto done = std::make_shared<std::promise<void>>();
        asio::post(ioc, [done] { done->set_value(); });
        done->get_future().wait();
    }

    rt.reset();  // closes the state: the userdata goes, and the handle with it

    EXPECT_TRUE(alive.expired()) << "p:close()'s exit poll still holds the runtime";
}

// The same for a close that is interrupted: abandoning the handle takes the pid
// away, the next poll reports that, and the chain must then end on its own —
// nothing of the run may stay pinned until the io_context dies.
TEST_F(AsyncIOAbortTest, InterruptedClosePollEndsAfterAbandon) {
    std::weak_ptr<LuaRuntime> alive = rt;
    ScriptResult r = RunInterrupted(
        std::string("local async = require('async')\n"
                    "local p = async.exec('" kSleepShort "')\n"
                    "return p:close()\n"),
        [] { return !FindByMarker("sleep 3.321").empty(); });
    EXPECT_NE(r.status, LUA_OK) << "script should have been interrupted";

    rt->BeginShutdown();
    rt->RunTeardownHooksSync();  // abandons the handle: its pid is taken away
    rt.reset();

    // The io thread is still running; the pending poll is due within one
    // kClosePollInterval.
    EXPECT_TRUE(WaitUntil([&] { return alive.expired(); }, std::chrono::seconds(2)))
        << "interrupted p:close(): the exit poll outlived the abandoned handle";
    EXPECT_TRUE(FindByMarker("sleep 3.321").empty()) << "child left behind";
}

}  // namespace

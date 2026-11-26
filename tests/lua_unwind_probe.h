// lua_unwind_probe.h
//
// What happens to the locals of a Lua C function when it leaves its frame
// without returning — by yielding, or by raising a Lua error?
//
//   Lua compiled as C++ (BERNARDX_LUA_AS_CXX): both are C++ exceptions, the
//   frames in between unwind, every destructor runs.
//   Lua compiled as C: both are a longjmp past them; nothing is destroyed.
//
// The second line is the leak class behind the 2026-11 SpringBoard jetsam
// incidents: a binding's strings, buffers, closures and runtime handle stayed
// alive for the life of the process, once per call. bernard-engine's
// runtime_recycle_test measures the bytes that leaves behind; this file pins
// the mechanism itself.
//
// Shared by bernardx's gtest (tests/lua_unwind_test.cc) and bernard-engine's
// plain ctest of the same name: the guarantee is a property of how Lua is
// BUILT, so every consumer should guard it. The expectation comes from the
// build option; what is measured here is the behaviour.

#pragma once

#include "lua_runtime.h"
#include "time_utils.h"

#include <async_simple/coro/SyncAwait.h>

extern "C" {
#include <lauxlib.h>
}

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

namespace lua_unwind {

// What a binding owns at the moment it leaves its frame: a C++ object with a
// destructor, carrying a heap string. Each probe also takes the runtime
// handle every binding takes.
struct Tally {
    std::atomic<int> constructed{0};
    std::atomic<int> destroyed{0};
};

struct Local {
    explicit Local(Tally& t) : tally(t) {
        tally.constructed.fetch_add(1, std::memory_order_relaxed);
    }
    ~Local() { tally.destroyed.fetch_add(1, std::memory_order_relaxed); }
    Tally& tally;
    std::string pad = "a local string, long enough to never fit a small-string buffer";
};

// The probes are plain C functions (sol2 cannot bind a capturing lambda as a
// raw C function), so they find the tally through this file-scope pointer.
inline Tally* g_tally = nullptr;

// Yields; the runtime resumes the coroutine on the next timer tick.
inline int ProbeYield(lua_State* L) {
    auto rt = LuaRuntime::FromLuaState(L);
    Local local(*g_tally);
    auto handle = rt->PreYield(L);
    rt->AddSleepTimer(NowMs(), handle);
    return rt->Yield(L);
}

// Yields and stays parked until the run is interrupted.
inline int ProbePark(lua_State* L) {
    auto rt = LuaRuntime::FromLuaState(L);
    Local local(*g_tally);
    auto handle = rt->PreYield(L);
    rt->AddSleepTimer(NowMs() + 600000, handle);
    return rt->Yield(L);
}

// Raises a Lua error with locals alive.
inline int ProbeError(lua_State* L) {
    auto rt = LuaRuntime::FromLuaState(L);
    (void)rt;
    Local local(*g_tally);
    return luaL_error(L, "deliberate error raised with locals alive");
}

// Returns normally: the control. Its locals are destroyed in every build.
inline int ProbeReturn(lua_State* L) {
    auto rt = LuaRuntime::FromLuaState(L);
    (void)rt;
    Local local(*g_tally);
    lua_pushboolean(L, 1);
    return 1;
}

enum class End { kOk, kScriptError, kInterrupted };

struct Case {
    const char* name;
    const char* code;
    End end;        // how the run is expected to end
    int calls;      // how many probe calls the script makes
    // Only a Lua that unwinds C++ frames brings this case out clean. The
    // control case does not need it: it has to pass in every build.
    bool needs_unwind;
};

inline constexpr Case kCases[] = {
    {"C function returns normally",
     "for i = 1, 100 do probe_return() end",
     End::kOk, 100, false},
    {"C function yields, then resumes",
     "for i = 1, 100 do probe_yield() end",
     End::kOk, 100, true},
    {"C function raises a Lua error inside pcall",
     "for i = 1, 100 do pcall(probe_error) end",
     End::kOk, 100, true},
    {"C function yields, then the script errors",
     "probe_yield() error('the script dies afterwards')",
     End::kScriptError, 1, true},
    {"C function parked on a yield, then the run is interrupted",
     "probe_park()",
     End::kInterrupted, 1, true},
};

struct Result {
    int constructed = 0;
    int destroyed = 0;
    long runtime_refs = 0;  // the runtime's use_count once the run is over
    ScriptResult run;
};

// One runtime per case: an interrupt is sticky, and a stranded handle in one
// case must not be attributed to the next.
class Runtime {
public:
    Runtime() {
        rt_ = LuaRuntime::Builder().Create();
        g_tally = &tally_;
        lua_State* L = rt_->main_state();
        lua_pushcfunction(L, ProbeYield);
        lua_setglobal(L, "probe_yield");
        lua_pushcfunction(L, ProbePark);
        lua_setglobal(L, "probe_park");
        lua_pushcfunction(L, ProbeError);
        lua_setglobal(L, "probe_error");
        lua_pushcfunction(L, ProbeReturn);
        lua_setglobal(L, "probe_return");
    }
    ~Runtime() { g_tally = nullptr; }
    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    Result Run(const Case& c) {
        Result r;
        const int constructed = tally_.constructed.load();
        const int destroyed = tally_.destroyed.load();
        if (c.end == End::kInterrupted) {
            // The interrupt arrives from another thread while the run is parked.
            std::thread interrupter([this] {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                rt_->Interrupt();
            });
            r.run = async_simple::coro::syncAwait(rt_->RunScript(c.code));
            interrupter.join();
        } else {
            r.run = async_simple::coro::syncAwait(rt_->RunScript(c.code));
        }
        r.constructed = tally_.constructed.load() - constructed;
        r.destroyed = tally_.destroyed.load() - destroyed;
        // Nobody but this Runtime holds the handle once the run is over.
        r.runtime_refs = static_cast<long>(rt_.use_count());
        return r;
    }

private:
    Tally tally_;
    LuaRuntime::Ptr rt_;
};

struct Verdict {
    bool ok;
    std::string detail;
};

inline Verdict Judge(const Case& c, const Result& r) {
    std::string problems;
    auto fail = [&](const char* what) {
        if (!problems.empty()) problems += "; ";
        problems += what;
    };
    if (r.constructed != c.calls) fail("the probes did not run as often as expected");
    if (r.destroyed != r.constructed) fail("not every local was destroyed");
    if (r.runtime_refs != 1) fail("a runtime handle was stranded");
    switch (c.end) {
    case End::kOk:
        if (r.run.status != LUA_OK) fail("the script did not finish cleanly");
        break;
    case End::kScriptError:
        if (r.run.status == LUA_OK) fail("the script was expected to error");
        break;
    case End::kInterrupted:
        if (r.run.status != LUA_ERRRUN || r.run.error != "interrupted")
            fail("the run did not end as 'interrupted'");
        break;
    }
    char numbers[96];
    std::snprintf(numbers, sizeof numbers, "constructed=%d destroyed=%d runtime_refs=%ld",
                  r.constructed, r.destroyed, r.runtime_refs);
    return {problems.empty(),
            problems.empty() ? std::string(numbers)
                             : std::string(numbers) + " — " + problems};
}

// Runs every case on a fresh runtime and hands (case, result, verdict) to
// `report` in order.
template <class Report>
void RunAll(Report report) {
    for (const Case& c : kCases) {
        Runtime runtime;
        Result r = runtime.Run(c);
        report(c, r, Judge(c, r));
    }
}

}  // namespace lua_unwind

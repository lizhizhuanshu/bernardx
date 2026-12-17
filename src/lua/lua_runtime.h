#pragma once

extern "C" {
#include "lua.h"
#include "lauxlib.h"
}

#include <sol/sol.hpp>

#include <async_simple/Promise.h>
#include <async_simple/coro/FutureAwaiter.h>
#include <async_simple/coro/Lazy.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include "code_provider.h"
#include "coroutine_pool.h"
#include "resource_provider.h"
#include "lua_extension.h"
#include "lua_library.h"
#include "lua_types.h"
#include "timer_manager.h"

// MinGW <winbase.h> defines `Yield()` as an empty macro (a legacy Win16 API).
// asio pulls <windows.h> -> <winbase.h> in, which clobbers the LuaRuntime::Yield
// member. The .cc files that call rt->Yield() include <asio.hpp> at varying
// points (often after this header), so the undef must run AFTER windows.h has
// been pulled in. Including <asio.hpp> here forces that (it is include-guarded,
// so a later include in the TU is a no-op and won't re-define the macro), making
// the undef order-independent for every TU that includes this header.
#ifdef _WIN32
#include <asio.hpp>
#undef Yield
#endif

namespace async_simple {
class Executor;
}  // namespace async_simple

// --- Value types (defined in lua_types.h) ---
// LuaRefBase, LuaRef, LuaValue

// --- Internal request types (used by LuaRuntime internals) ---

struct LoadScript {
    std::string chunk;
    std::string name;
};

struct CallRef {
    int fn_ref;
    std::vector<LuaValue> args;
    bool auto_unref = false;
};

using TaskKind = std::variant<LoadScript, CallRef>;

struct TaskRequest {
    TaskKind kind;
    async_simple::Promise<ScriptResult> promise;
};

// --- LuaRuntime: async Lua runtime with coroutine scheduler ---

class LuaRuntime : public std::enable_shared_from_this<LuaRuntime> {
public:
    using Ptr = std::shared_ptr<LuaRuntime>;

    LuaRuntime(const LuaRuntime&) = delete;
    LuaRuntime& operator=(const LuaRuntime&) = delete;
    LuaRuntime(LuaRuntime&&) = delete;
    LuaRuntime& operator=(LuaRuntime&&) = delete;

    ~LuaRuntime();

    // --- Script API ---

    async_simple::coro::Lazy<ScriptResult> RunScript(const std::string& script);
    async_simple::coro::Lazy<ScriptResult> RunFile(const std::string& filename);
    async_simple::coro::Lazy<ScriptResult> CallFunction(int fn_ref, std::vector<LuaValue> args = {});
    // Executor-thread accessors below (lua(), the timer and coroutine-pool
    // helpers) all dereference core_: valid only while the run is alive, i.e.
    // on the Lua executor or before Release — never on a closed shell.
    sol::state& lua() { return *core_->lua_; }

    // --- Async coroutine API (executor thread only) ---

    // Call a function ref in a new coroutine. Awaits completion (handles yield).
    async_simple::coro::Lazy<ScriptResult> CallAsync(int fn_ref, std::vector<LuaValue> args = {});
    // Load and run a file in a new coroutine. Awaits completion (handles yield).
    async_simple::coro::Lazy<ScriptResult> DoFileAsync(const std::string& path);
    // Load and run a buffer in a new coroutine. Awaits completion (handles yield).
    async_simple::coro::Lazy<ScriptResult> DoBufferAsync(const std::string& chunkname, std::string source);

    // --- Callback-based coroutine call (executor thread only) ---

    // Call a function in a coroutine. The coroutine must have the function and
    // nargs arguments already on its stack. Returns true if the coroutine yielded
    // (callback fires later), false if it completed synchronously (callback already fired).
    bool CallWithCallback(lua_State* co, int nargs, std::function<void(ScriptResult)> on_complete);
    // Cancel a yielded coroutine (removes callback, releases coroutine).
    void CancelCall(lua_State* co);

    // --- Extraspace ---

    static void SetExtraspace(lua_State* L, LuaRuntime* rt);
    static Ptr FromLuaState(lua_State* L);

    // --- Thread-safe submission ---

    void PushResume(AsyncHandle handle, std::vector<LuaValue> args = {});
    // Resume with a custom function that prepares the stack. Runs on the Lua executor.
    // fn receives the coroutine's lua_State and must return the number of values pushed.
    void PushResumeDirect(AsyncHandle handle, std::function<int(lua_State*)> fn);
    void PushRelease(std::vector<int> refs);
    void CallLuaFunction(int fn_ref, std::vector<LuaValue> args);

    // --- LuaRef factory ---

    LuaRef CreateRef(int ref, int type);

    // --- Coroutine pool ---

    [[nodiscard]] lua_State* AcquireCoroutine() { return core_->co_pool_->Acquire(); }
    // Recycle a coroutine to the pool. Coroutine-owned states only: a
    // script-created coroutine (coroutine.create) that used an engine async op
    // also reaches this path — it is left untouched, never reset/pooled.
    void ReleaseCoroutine(lua_State* co);
    void SetCoCompleteCallback(lua_State* co, std::function<void(ScriptResult)> cb);
    void RemoveCoCompleteCallback(lua_State* co);

    // --- Unhandled coroutine errors ---
    //
    // The engine resumes coroutines nobody is awaiting: setTimeout callbacks,
    // script coroutines parked on engine async ops, late completions for
    // coroutines that already died ("cannot resume dead coroutine"). When such
    // a coroutine errors there is no completion handler, so the error used to
    // be dropped on the floor and the run falsely reported success.
    // RecordUnhandledError (executor thread) parks the first such error;
    // TakeUnhandledError (any thread) atomically reads and clears it so the
    // host can fail the run. Both are no-ops on a closed shell.
    void RecordUnhandledError(ScriptErrorDetail detail);
    [[nodiscard]] std::optional<ScriptErrorDetail> TakeUnhandledError();
    // On a closed shell the provider getters return nullptr and the setters
    // are no-ops.
    std::shared_ptr<CodeProvider> shared_code_provider() const { return core_ ? core_->code_provider_ : nullptr; }
    void set_shared_code_provider(std::shared_ptr<CodeProvider> provider) { if (core_) core_->code_provider_ = std::move(provider); }

    std::shared_ptr<ResourceProvider> shared_resource_provider() const { return core_ ? core_->resource_provider_ : nullptr; }
    void set_shared_resource_provider(std::shared_ptr<ResourceProvider> provider) { if (core_) core_->resource_provider_ = std::move(provider); }

    // --- Internal accessors (used by builtin helpers in .cc) ---

    CodeProvider* code_provider() const { return core_ ? core_->code_provider_.get() : nullptr; }
    ResourceProvider* resource_provider() const { return core_ ? core_->resource_provider_.get() : nullptr; }
    async_simple::Executor* executor() const { return executor_; }
    lua_State* main_state() const { return main_L_; }
    std::optional<lua_CFunction> find_c_module(const std::string& name) const;
    std::shared_ptr<LuaLibrary> find_library(const std::string& name) const;

    void PushTask(TaskRequest task);
    void PushRequireRun(AsyncHandle handle, std::string source, std::string module_name);
    void PushLoadFileRun(AsyncHandle handle, std::string source, std::string filename);

    void AddSleepTimer(int64_t deadline_ms, AsyncHandle handle) {
        core_->timer_mgr_->AddSleepTimer(deadline_ms, handle);
    }
    AsyncHandle AddTimeoutTimer(int64_t deadline_ms, int fn_ref) {
        return core_->timer_mgr_->AddTimeoutTimer(deadline_ms, fn_ref);
    }
    void CancelTimer(AsyncHandle handle) {
        core_->timer_mgr_->CancelTimer(handle);
    }

    void Interrupt();

    // Thread-safe shutdown ARM: flips the rejection flag only — no Lua state,
    // no executor hop, callable from any thread (unlike Shutdown(), which is
    // executor-thread-only once concurrent Push* are possible; Shutdown()'s
    // exchange makes the two idempotent together). The engine calls this
    // BEFORE destroying the executor it injected via WithExecutor: every
    // Push* gate checks shutting_down_ first, so a late async completion
    // (backend finds / http / vision, arriving on an asio thread, holding
    // this runtime alive via shared_ptr while its executor reference already
    // dangles) rejects at the gate instead of calling executor_->schedule()
    // on freed memory — the 2026-11-02 SpringBoard PAC crash in
    // PushResumeDirect.
    void BeginShutdown();

    // Extension OnShutdown + library Close, split out of Shutdown() so the
    // recycle path can run them: BernardXEngine::Release() arms
    // BeginShutdown() and ~LuaRuntime's Shutdown() then early-returns, so
    // without this call the per-run teardown side effects never happen on
    // recycle — e.g. a run interrupted while parked on SUI.showDialog(-1)
    // left the app-side dialog window up and the extension's single-thread
    // executor blocked forever. Must be scheduled ON the Lua executor (the
    // Lua C API is executor-thread-only); idempotent.
    void RunTeardownHooks();

    // RunTeardownHooks() hopped onto the Lua executor, blocking until the
    // hooks actually ran. A fire-and-forget schedule() is not enough on the
    // recycle path: the ThreadPool worker's stop path (pop -> _stop ->
    // break) DROPS queued items without running them, so the caller must
    // wait before tearing the executor down. Schedule rejected (executor
    // already stopping) falls back to an inline run — matching the legacy
    // destructor path, where Shutdown()'s hooks ran on the destroying
    // thread; SUI's OnShutdown is pure JNI and thread-safe.
    bool RunTeardownHooksSync();

    // Close the Lua state NOW, whatever the shared_ptr refcount says. With Lua
    // compiled as C (BERNARDX_LUA_AS_CXX=OFF) lua_yield leaves by longjmp, so
    // a `Ptr rt = FromLuaState(L)` local alive at a yield point is never
    // destroyed — one stranded strong ref per async call. The runtime is
    // per-run, not a singleton, so a single stranded ref kept the whole run's
    // Lua heap alive for the life of the process (2026-11-25: SpringBoard at
    // 845MB, jetsam highwater, after 22 debug runs). With Lua compiled as C++
    // (the default) the yield unwinds that frame and `rt` is destroyed. This
    // stays either way: the recycle path must not depend on the refcount —
    // an async chain that is still in flight at Release() holds one, on
    // purpose — so it calls this once the executor is gone. Idempotent.
    // Frees the WHOLE run, not just the Lua heap: Core goes too (libraries,
    // extensions, providers, maps, timers, coroutine pool). In the C build a
    // stranded ref retains the shell alone — the flags and raw pointers
    // declared next to core_ below: 144 B in two blocks on the macOS host
    // build; until the shell/Core split the shell still owned Core, and every
    // run with a single yield stranded 1.3KB in 20 blocks. In the C++ build a
    // run leaves nothing.
    // Same contract as the old destructor: nothing else may be running on the
    // state (an externally injected executor must already be stopped).
    void CloseState();

    // The shared_ptr deleter — Builder::Create installs it on every runtime,
    // so the destructor is only ever reached through here. Plain `delete`,
    // except when the last reference is released on the runtime's own pool
    // thread: the destructor must not run there (see the definition).
    static void RetireShell(LuaRuntime* rt);

    // Count hook armed on the main state in SetupBuiltins (inherited by every
    // Lua thread — lstate.c's lua_newthread copies hook and extraspace). When
    // the runtime is interrupted/shutting down it yields the running coroutine
    // out of ANY pure-Lua loop, freeing the executor so the queued Interrupt()
    // completion pass can run. See the SetupBuiltins comment for why yield and
    // not error (pcall-wrapped loops would swallow an error and keep looping).
    static void InterruptHook(lua_State* L, lua_Debug* ar);

    // Host-driven reset of the sticky interrupt flag, for runtimes kept
    // across runs: after an interrupted run the flag stays set and PushTask
    // keeps rejecting new work ("runtime shutdown") forever, so a reused
    // runtime can never run again. Must be driven via the runtime's
    // executor — syncAwait(rt->ClearInterrupt(), rt->executor()) — so it
    // serializes after any in-flight Interrupt() completion pass before the
    // next PushTask checks the gate.
    async_simple::coro::Lazy<void> ClearInterrupt();

    // Reversible pause: a paused runtime's sleeping coroutines re-arm instead
    // of resuming, and background work should skip until Resume(). Set by the
    // host, not by Lua scripts.
    void Pause();
    void Resume();
    bool paused() const { return paused_.load(std::memory_order_acquire); }

    AsyncHandle PreYield(lua_State* co);
    static int Yield(lua_State* L);

    [[nodiscard]] static std::vector<LuaValue> PeekValues(lua_State* L, int nresults);
    static void PushValues(lua_State* L, const std::vector<LuaValue>& values);

    // --- Builder ---

    class Builder {
        friend class LuaRuntime;
    public:
        Builder& WithCodeProvider(std::shared_ptr<CodeProvider> provider);
        Builder& WithResourceProvider(std::shared_ptr<ResourceProvider> provider);
        Builder& WithExecutor(async_simple::Executor& executor);
        Builder& Register(const std::string& name, lua_CFunction openf);
        Builder& RegisterExtension(std::shared_ptr<LuaExtension> extension);
        Builder& RegisterLibrary(std::shared_ptr<LuaLibrary> library);
        Builder& InheritFrom(LuaRuntime* parent);
        Ptr Create();

    private:
        std::shared_ptr<CodeProvider> code_provider_;
        std::shared_ptr<ResourceProvider> resource_provider_;
        async_simple::Executor* executor_ = nullptr;
        std::unordered_map<std::string, lua_CFunction> c_modules_;
        std::vector<std::shared_ptr<LuaExtension>> extensions_;
        std::unordered_map<std::string, std::shared_ptr<LuaLibrary>> libraries_;
    };

private:
    LuaRuntime();

    using CompletionHandler = std::variant<
        async_simple::Promise<ScriptResult>,
        std::function<void(ScriptResult)>
    >;
    struct ResumeResult { lua_State* co = nullptr; int status = 0; };
    struct PendingEntry { lua_State* co; };

    // Setup / Shutdown
    void Setup(lua_State* main_L);
    void Shutdown();
    void SetupBuiltins(lua_State* main_L);
    void SetupCustomRequire(lua_State* main_L);

    // Configuration setters (used by Builder)
    // Builder-facing setters (Builder::Create only, so Core is alive).
    void SetCodeProvider(std::shared_ptr<CodeProvider> provider) { core_->code_provider_ = std::move(provider); }
    void SetResourceProvider(std::shared_ptr<ResourceProvider> provider) { core_->resource_provider_ = std::move(provider); }
    void SetExecutor(async_simple::Executor* executor) { executor_ = executor; }
    void SetCModules(std::unordered_map<std::string, lua_CFunction> modules) { core_->c_modules_ = std::move(modules); }
    void SetExtensions(std::vector<std::shared_ptr<LuaExtension>> extensions) { core_->extensions_ = std::move(extensions); }
    void SetLibraries(std::unordered_map<std::string, std::shared_ptr<LuaLibrary>> libraries) { core_->libraries_ = std::move(libraries); }

    // Task processing (executor thread only)
    void ProcessTask(TaskRequest task);
    void ProcessRequireRun(std::string source, std::string module_name, AsyncHandle caller_handle);
    void ProcessLoadFileRun(std::string source, std::string filename, AsyncHandle caller_handle);

    // Resume
    ResumeResult DoResume(AsyncHandle handle, std::vector<LuaValue> args);

    // Async coroutine helper (executor thread only)
    async_simple::coro::Lazy<ScriptResult> AwaitCoroutine(lua_State* co, int status, int nresults);

    void MaybeRecycleCo(lua_State* co, int status, int nresults);

    // pending_ pins its parked coroutine by BARE lua_State*, invisible to the
    // GC. A SCRIPT-created coroutine (coroutine.create / coroutine.wrap,
    // fire-and-forget) parked on an engine async op is unreachable from Lua
    // once the script drops its last reference, and Lua 5.4 collects
    // suspended-but-unreachable threads (luaE_freethread) — the late
    // completion then dereferences the freed lua_State (UAF). Pin/Unpin keep
    // the thread reachable via a dedicated registry table keyed by handle
    // (one fixed registry slot, so pinning never disturbs the registry free
    // list that user code observes through luaL_ref slot reuse). Pool
    // coroutines are already pinned by CoroutinePool's own ref; the extra
    // entry is harmless. Every path that erases from pending_ must Unpin.
    void PinPendingCo(AsyncHandle handle, lua_State* co);
    void UnpinPendingCo(AsyncHandle handle);

    // Drop pending_ entries (and their timers) still pointing at a coroutine
    // that just reached a terminal state. Their async completions can never
    // resume it again — leaving them would make a late completion resume a
    // dead or pool-recycled coroutine under the same pointer.
    void CleanupStalePendings(lua_State* co);

    // Log script-created coroutines still parked on an async op at a
    // tear-down pass (Interrupt completion / Shutdown). Async completion
    // resumes a parked coroutine only while the runtime is alive — a script
    // coroutine parked past main-chunk exit dies at task recycle (same
    // end-of-world as native Lua's main chunk return). Pool coroutines are
    // engine business and stay silent; the script's get a WARN with their
    // suspension point so the drop is debuggable instead of never-wakes.
    // Executor-thread only (walks suspended stacks).
    void LogDroppedScriptCos(const char* where);

    // Before resuming a parked coroutine: it must still be suspended
    // (LUA_YIELD). If it finished, errored, or the script resumed/closed it
    // while the async op was in flight, records the condition as an unhandled
    // error (a bare lua_resume would only report "cannot resume dead
    // coroutine" — or corrupt a pool-recycled coroutine reused by another
    // task under the same pointer) and returns false.
    bool CheckResumable(lua_State* co, AsyncHandle handle);

    // --- Members ---
    //
    // Two tiers on purpose. With Lua compiled as C a FromLuaState ref can be
    // stranded at a yield (lua_yield longjmps past its frame), and what such a
    // ref may pin is the SHELL (this object plus its control block), and
    // nothing bigger: all it can do is keep ~LuaRuntime from running, and
    // CloseState() has already done that work by then. Everything a run owns
    // therefore lives in Core, which CloseState() frees whatever the refcount
    // says. With Lua compiled as C++ (the default) no ref is stranded and the
    // shell dies with the last one like any other object; the split stays as
    // the floor for the C build. Keep the shell to flags, raw pointers and the
    // one mutex below — a member here that owns so much as one std::string is
    // a per-run leak again in that build. bernard-engine's runtime_recycle_test
    // fails on that: it counts live operator-new bytes across recycled runs.

    // Raw, non-owning views of the run, kept OUT of Core so that the
    // accessors need no Core dereference: a reader on another thread sees at
    // worst a stale pointer, never freed memory. CloseState() nulls main_L_;
    // executor_ belongs to whoever injected it (owned_executor_ when nobody
    // did) and every path that would use it sits behind a shutting_down_
    // gate.
    lua_State* main_L_ = nullptr;
    async_simple::Executor* executor_ = nullptr;

    // Gate flags. In the shell because every Push* gate reads them BEFORE it
    // touches Core, and `core_ == nullptr` implies shutting_down_ (Shutdown()
    // arms it first), so a straggler that gets past a gate finds a live Core.
    std::atomic<bool> shutting_down_{false};
    std::atomic<bool> teardown_hooks_done_{false};
    std::atomic<bool> interrupted_{false};
    std::atomic<bool> paused_{false};

    // Per-run state. Owned by the shell alone; freed by CloseState().
    struct Core {
        std::unique_ptr<sol::state> lua_;

        std::shared_ptr<CodeProvider> code_provider_;
        std::shared_ptr<ResourceProvider> resource_provider_;
        std::vector<std::shared_ptr<LuaExtension>> extensions_;

        std::unique_ptr<async_simple::Executor> owned_executor_;
        std::unordered_map<std::string, lua_CFunction> c_modules_;
        std::unordered_map<std::string, std::shared_ptr<LuaLibrary>> libraries_;

        std::unordered_map<AsyncHandle, PendingEntry> pending_;
        // Registry slot of the pin table used by PinPendingCo/UnpinPendingCo.
        int pending_co_table_ref_ = LUA_NOREF;

        std::unique_ptr<TimerManager> timer_mgr_;
        std::unique_ptr<CoroutinePool> co_pool_;

        std::unordered_map<lua_State*, CompletionHandler> completions_;

        // See RecordUnhandledError / TakeUnhandledError.
        std::optional<ScriptErrorDetail> unhandled_error_;
    };
    std::unique_ptr<Core> core_;

    // Guards unhandled_error_ (in Core) AND the core_ pointer itself: Take is
    // documented callable from any thread, so it has to stay safe after
    // CloseState() — it takes this lock before it looks at core_, and
    // CloseState() moves core_ out under the same lock. Hence it lives in the
    // shell, the one thing a closed runtime still owns.
    std::mutex unhandled_error_mutex_;
};

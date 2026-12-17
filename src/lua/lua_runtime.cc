#include "lua_runtime.h"

#include <future>

#include <chrono>
#include <cstring>
#include <fstream>

#include <async_simple/executors/SimpleExecutor.h>

#include <spdlog/spdlog.h>

#include "lua_value_utils.h"
#include "time_utils.h"

namespace {
template <class... Ts>
struct overloaded : Ts... {
    using Ts::operator()...;
};
template <class... Ts>
overloaded(Ts...) -> overloaded<Ts...>;

async_simple::coro::Lazy<void> ResumeModuleLoad(
    std::shared_ptr<LuaRuntime> rt,
    AsyncHandle handle,
    std::string module_name) {
    auto source = co_await rt->code_provider()->LoadModule(module_name);
    if (source.has_value()) {
        rt->PushRequireRun(handle, std::move(*source), std::move(module_name));
    } else {
        rt->PushResume(handle, {LuaValue{nullptr}});
    }
}

async_simple::coro::Lazy<void> ResumeFileLoad(
    std::shared_ptr<LuaRuntime> rt,
    AsyncHandle handle,
    std::string file_path) {
    auto source = co_await rt->code_provider()->LoadFile(file_path);
    if (source.has_value()) {
        rt->PushLoadFileRun(handle, std::move(*source), std::move(file_path));
    } else {
        rt->PushResume(handle, {LuaValue{nullptr}});
    }
}

// readfile: loadfile's text twin — same CodeProvider::LoadFile fetch (verbatim
// path, cache + debug-bypass semantics), but the raw text is pushed instead of
// compiled as a Lua chunk. Non-Lua project assets (DSL files, templates) in the
// src/libs tree become readable from Lua with the same locality as require.
async_simple::coro::Lazy<void> ResumeFileRead(
    std::shared_ptr<LuaRuntime> rt,
    AsyncHandle handle,
    std::string file_path) {
    auto source = co_await rt->code_provider()->LoadFile(file_path);
    if (source.has_value()) {
        rt->PushResume(handle, {LuaValue{std::move(*source)}});
    } else {
        rt->PushResume(handle, {LuaValue{nullptr}});
    }
}

// Cache module result: non-nil values cached as-is, nil replaced with true (matches native Lua)
void CacheModuleResult(lua_State* L, const char* name, int result_idx) {
    if (result_idx < 0) result_idx = lua_absindex(L, result_idx);
    lua_getfield(L, LUA_REGISTRYINDEX, LUA_LOADED_TABLE);
    if (lua_isnil(L, result_idx)) {
        lua_pushboolean(L, 1);
    } else {
        lua_pushvalue(L, result_idx);
    }
    lua_setfield(L, -2, name);
    lua_pop(L, 1);
}

void CacheModuleValues(lua_State* L, const char* name, std::vector<LuaValue>& values) {
    if (values.empty()) values.push_back(nullptr);
    lua_getfield(L, LUA_REGISTRYINDEX, LUA_LOADED_TABLE);
    if (std::holds_alternative<std::nullptr_t>(values[0])) {
        lua_pushboolean(L, 1);
    } else {
        LuaRuntime::PushValues(L, values);
    }
    lua_setfield(L, -2, name);
    lua_pop(L, 1);
}

std::string CollectStackTrace(lua_State* L) {
    std::string trace;
    lua_Debug debug;
    // ⚠ 不要用 "Slt":getinfo 的 't'(尾调用信息)只在尾调用帧压一个串,
    // 原实现却每帧无条件 pop(非尾帧误弹栈上别的值)、continue 时又漏弹
    // —— 一次报错会在协程栈上留下残串(如 " (local 'x')"),复用该协程的
    // 下一次 eval 会把它当返回值带出去。这里只需要 source/line,用 "Sl"
    // 零压栈零弹栈。
    for (int level = 0; lua_getstack(L, level, &debug); ++level) {
        lua_getinfo(L, "Sl", &debug);
        const char* source = debug.source ? debug.source : "?";
        // Skip internal C frames and error message frames
        if (source[0] == '=' && debug.currentline < 0) continue;
        if (trace.empty()) {
            trace = std::string(source) + ":" + std::to_string(debug.currentline);
        } else {
            trace += " -> " + std::string(source) + ":" + std::to_string(debug.currentline);
        }
    }
    return trace;
}

// Fill source/line/raised_in_c/stack_trace by walking frames outward from
// level 0. Works both for an errored coroutine (level 0 = the raise site)
// and for a suspended one (level 0 = the C function parked at its yield):
// every engine async op (sleep/http/ws/require/await) yields from a C
// function, whose frame is useless to users; the first Lua frame is the
// actionable line (the call site). Skip C frames by 'what == "C"', NOT by
// source[0] == '=' — a chunk named "=script" also starts with '=' and must
// not be skipped.
void CaptureLuaLocation(lua_State* L, ScriptErrorDetail& detail) {
    lua_Debug debug;
    for (int level = 0; lua_getstack(L, level, &debug); ++level) {
        lua_getinfo(L, "Sl", &debug);
        if (level == 0) {
            detail.raised_in_c = strcmp(debug.what, "C") == 0;
        }
        if (strcmp(debug.what, "C") != 0) {
            detail.source = debug.source ? debug.source : "";
            detail.line = debug.currentline;
            break;
        }
    }
    detail.stack_trace = CollectStackTrace(L);
}

// Strip the "short_src:line: " head that error(msg)/VM runtime errors carry
// (luaL_where). detail already carries source/line/stack_trace separately;
// the prefix in the message text only duplicates them, eats truncation
// budgets upstream (ExecuteResult.error_message caps at 64 bytes), and the
// line number fragments server-side per-error-text tallies. Match the actual
// raising frames like the legacy worker's msgh (error(msg,2) blames the
// caller — Lua prepends THAT frame's position, so walk levels 0..3; frames
// between error() and the raise site are C frames with currentline < 0).
static void StripPositionPrefix(lua_State* L, std::string& msg) {
    for (int level = 0; level <= 3 && !msg.empty(); ++level) {
        lua_Debug debug;
        if (!lua_getstack(L, level, &debug)) break;
        lua_getinfo(L, "Sl", &debug);
        if (debug.currentline <= 0) continue;
        std::string prefix = std::string(debug.short_src) + ":" +
                             std::to_string(debug.currentline) + ": ";
        if (msg.rfind(prefix, 0) == 0) {
            msg.erase(0, prefix.size());
            return;
        }
    }
}

ScriptErrorDetail CaptureErrorDetail(lua_State* L) {
    ScriptErrorDetail detail;
    const char* err = lua_tostring(L, -1);
    if (err) {
        detail.message = err;
    } else {
        // Non-string error object (nil/table/userdata/...): lua_tostring
        // cannot convert it — name the type instead of a generic "unknown".
        detail.message = std::string("error object (") +
                         lua_typename(L, lua_type(L, -1)) + ")";
    }

    CaptureLuaLocation(L, detail);
    StripPositionPrefix(L, detail.message);
    return detail;
}

// Where a coroutine was parked when the runtime settled it without a Lua
// error (interrupt / shutdown). The caller must only pass a SUSPENDED
// coroutine; walking the stack of a running one from another thread would
// race. "Sl" pushes nothing, so the suspended stack is left untouched.
ScriptErrorDetail CaptureSuspensionDetail(lua_State* co, std::string message) {
    ScriptErrorDetail detail;
    detail.message = std::move(message);
    CaptureLuaLocation(co, detail);
    return detail;
}

// --- custom_require continuation ---

int require_continuation(lua_State* L, int status, lua_KContext ctx) {
    const char* name = lua_tostring(L, 1);
    if (lua_isnil(L, 2)) {
        if (lua_isstring(L, 3)) {
            return luaL_error(L, "error loading module '%s':\n\t%s",
                              name, lua_tostring(L, 3));
        }
        return luaL_error(L, "module '%s' not found", name);
    }
    lua_remove(L, 1);
    return 1;
}

// --- custom_loadfile continuation ---

int loadfile_continuation(lua_State* L, int status, lua_KContext ctx) {
    if (lua_isnil(L, 2)) {
        const char* filename = lua_tostring(L, 1);
        lua_pop(L, 1);
        lua_pushnil(L);
        lua_pushfstring(L, "cannot find file '%s' via CodeProvider", filename);
        return 2;
    }
    lua_remove(L, 1);
    return 1;
}

// --- custom_readfile continuation ---

int readfile_continuation(lua_State* L, int status, lua_KContext ctx) {
    if (lua_isnil(L, 2)) {
        const char* filename = lua_tostring(L, 1);
        lua_pop(L, 1);
        lua_pushnil(L);
        lua_pushfstring(L, "cannot read file '%s' via CodeProvider", filename);
        return 2;
    }
    lua_remove(L, 1);
    return 1;
}

// --- Custom require ---

int custom_require(lua_State* L) {
    const char* name = luaL_checkstring(L, 1);

    lua_getfield(L, LUA_REGISTRYINDEX, LUA_LOADED_TABLE);
    lua_getfield(L, -1, name);
    if (lua_toboolean(L, -1)) {
        lua_remove(L, -2);
        return 1;
    }
    lua_pop(L, 2);

    auto rt = LuaRuntime::FromLuaState(L);

    auto openf = rt->find_c_module(name);
    if (openf.has_value()) {
        lua_pushcfunction(L, *openf);
        lua_pushstring(L, name);
        int call_status = lua_pcall(L, 1, 1, 0);
        if (call_status == LUA_YIELD) {
            return luaL_error(L, "C module '%s' attempted to yield during loading", name);
        }
        if (call_status != LUA_OK) {
            return lua_error(L);
        }
        CacheModuleResult(L, name, -1);
        return 1;
    }

    auto lib = rt->find_library(name);
    if (lib) {
        int top = lua_gettop(L);
        lib->Open(L);
        if (lua_gettop(L) != top + 1) {
            return luaL_error(L, "library '%s' Open() must push exactly 1 value", name);
        }
        CacheModuleResult(L, name, -1);
        return 1;
    }

    if (rt->code_provider()) {
        if (!rt->executor()) {
            return luaL_error(L, "module '%s': executor required for CodeProvider", name);
        }

        auto handle = rt->PreYield(L);
        auto* exec = rt->executor();
        ResumeModuleLoad(rt, handle, std::string(name)).via(exec).detach();

        return lua_yieldk(L, 0, 0, require_continuation);
    }

    return luaL_error(L, "module '%s' not found", name);
}

// --- Custom loadfile ---

int custom_loadfile(lua_State* L) {
    const char* filename = luaL_checkstring(L, 1);
    if (filename[0] == '\0') {
        lua_pushnil(L);
        lua_pushliteral(L, "empty filename");
        return 2;
    }

    if (filename[0] == '/') {
        int status = luaL_loadfile(L, filename);
        if (status != LUA_OK) {
            lua_pushnil(L);
            lua_insert(L, -2);
            return 2;
        }
        return 1;
    }

    auto rt = LuaRuntime::FromLuaState(L);
    if (!rt || !rt->code_provider()) {
        lua_pushnil(L);
        lua_pushfstring(L, "cannot load relative file '%s': no CodeProvider", filename);
        return 2;
    }
    if (!rt->executor()) {
        lua_pushnil(L);
        lua_pushfstring(L, "cannot load relative file '%s': no executor", filename);
        return 2;
    }

    auto handle = rt->PreYield(L);
    auto* exec = rt->executor();
    ResumeFileLoad(rt, handle, std::string(filename)).via(exec).detach();

    return lua_yieldk(L, 0, 0, loadfile_continuation);
}

// --- Custom readfile: loadfile's text twin (returns the file content as a
// string instead of a compiled chunk). Absolute paths read the local
// filesystem (loadfile's '/' branch); relative paths go through the
// CodeProvider like require/loadfile — on the worker that is the GetCode RPC
// (verbatim path, any extension, cached, task_id==0 debug bypass).

int custom_readfile(lua_State* L) {
    const char* filename = luaL_checkstring(L, 1);
    if (filename[0] == '\0') {
        lua_pushnil(L);
        lua_pushliteral(L, "empty filename");
        return 2;
    }

    if (filename[0] == '/') {
        std::ifstream ifs(filename, std::ios::in | std::ios::binary);
        if (!ifs.is_open()) {
            lua_pushnil(L);
            lua_pushfstring(L, "cannot open file '%s'", filename);
            return 2;
        }
        std::string content((std::istreambuf_iterator<char>(ifs)),
                            std::istreambuf_iterator<char>());
        lua_pushlstring(L, content.data(), content.size());
        return 1;
    }

    auto rt = LuaRuntime::FromLuaState(L);
    if (!rt || !rt->code_provider()) {
        lua_pushnil(L);
        lua_pushfstring(L, "cannot read relative file '%s': no CodeProvider", filename);
        return 2;
    }
    if (!rt->executor()) {
        lua_pushnil(L);
        lua_pushfstring(L, "cannot read relative file '%s': no executor", filename);
        return 2;
    }

    auto handle = rt->PreYield(L);
    auto* exec = rt->executor();
    ResumeFileRead(rt, handle, std::string(filename)).via(exec).detach();

    return lua_yieldk(L, 0, 0, readfile_continuation);
}

// --- Built-in functions ---

int builtin_now(lua_State* L) {
    lua_pushinteger(L, NowMs());
    return 1;
}

int builtin_sleep(lua_State* L) {
    int ms = static_cast<int>(luaL_checkinteger(L, 1));
    auto rt = LuaRuntime::FromLuaState(L);
    auto handle = rt->PreYield(L);
    rt->AddSleepTimer(NowMs() + ms, handle);
    return LuaRuntime::Yield(L);
}

int builtin_set_timeout(lua_State* L) {
    int ms = static_cast<int>(luaL_checkinteger(L, 1));
    luaL_checktype(L, 2, LUA_TFUNCTION);
    auto rt = LuaRuntime::FromLuaState(L);

    lua_State* main_L = rt->main_state();
    lua_pushvalue(L, 2);
    lua_xmove(L, main_L, 1);
    int fn_ref = luaL_ref(main_L, LUA_REGISTRYINDEX);

    auto handle = rt->AddTimeoutTimer(NowMs() + ms, fn_ref);
    lua_pushinteger(L, static_cast<lua_Integer>(handle));
    return 1;
}

int builtin_clear_timeout(lua_State* L) {
    auto rt = LuaRuntime::FromLuaState(L);
    auto handle = static_cast<AsyncHandle>(luaL_checkinteger(L, 1));
    rt->CancelTimer(handle);
    return 0;
}

// --- await(resolve, reject) ---

enum { UV_CTX_PTR = 1, UV_HANDLE = 2, UV_DONE_TABLE = 3 };

const char* kAwaitCtxMetatable = "await__ctx";

int await_ctx_gc(lua_State* L) {
    auto* ptr = static_cast<std::shared_ptr<LuaRuntime>*>(lua_touserdata(L, 1));
    ptr->~shared_ptr();
    return 0;
}

// Push a shared_ptr<LuaRuntime> as a GC-managed userdata onto the stack.
void push_runtime_ptr(lua_State* L, const LuaRuntime::Ptr& rt) {
    auto* slot = static_cast<std::shared_ptr<LuaRuntime>*>(lua_newuserdatauv(L, sizeof(std::shared_ptr<LuaRuntime>), 0));
    new (slot) std::shared_ptr<LuaRuntime>(rt);
    luaL_setmetatable(L, kAwaitCtxMetatable);
}

std::shared_ptr<LuaRuntime> get_runtime_ptr(lua_State* L, int upvalue_idx) {
    auto* slot = static_cast<std::shared_ptr<LuaRuntime>*>(lua_touserdata(L, lua_upvalueindex(upvalue_idx)));
    return *slot;
}

int builtin_await_resolve(lua_State* L) {
    lua_rawgeti(L, lua_upvalueindex(UV_DONE_TABLE), 1);
    bool done = lua_toboolean(L, -1);
    lua_pop(L, 1);
    if (done) return 0;

    lua_pushboolean(L, 1);
    lua_rawseti(L, lua_upvalueindex(UV_DONE_TABLE), 1);

    auto rt = get_runtime_ptr(L, UV_CTX_PTR);
    auto handle = static_cast<AsyncHandle>(lua_tointeger(L, lua_upvalueindex(UV_HANDLE)));

    int nargs = lua_gettop(L);
    auto values = LuaRuntime::PeekValues(L, nargs);
    rt->PushResume(handle, std::move(values));
    return 0;
}

int builtin_await_reject(lua_State* L) {
    lua_rawgeti(L, lua_upvalueindex(UV_DONE_TABLE), 1);
    bool done = lua_toboolean(L, -1);
    lua_pop(L, 1);
    if (done) return 0;

    lua_pushboolean(L, 1);
    lua_rawseti(L, lua_upvalueindex(UV_DONE_TABLE), 1);

    auto rt = get_runtime_ptr(L, UV_CTX_PTR);
    auto handle = static_cast<AsyncHandle>(lua_tointeger(L, lua_upvalueindex(UV_HANDLE)));

    std::vector<LuaValue> args;
    args.push_back(nullptr);
    if (lua_gettop(L) >= 1 && lua_isstring(L, 1)) {
        size_t len;
        const char* s = lua_tolstring(L, 1, &len);
        args.push_back(std::string(s, len));
    } else {
        args.push_back(std::string("rejected"));
    }
    rt->PushResume(handle, std::move(args));
    return 0;
}

// await body trampoline: calls fn(resolve, reject) protected, so a body that
// raises without rejecting synthesizes reject(err) instead of dying silently.
// Previously the body task carried an empty promise: its error vanished AND
// the awaiter stayed parked forever (the run hung until interrupted).
// pcallk (not pcall) so a body that yields across the protection (sleep,
// await, ...) stays resumable.
enum { UV_AWAIT_FN = 1, UV_AWAIT_RESOLVE = 2, UV_AWAIT_REJECT = 3 };

int finish_await_body(lua_State* L, int status, lua_KContext ctx) {
    // LUA_YIELD is NOT an error here: Lua 5.4 (ldo.c finishCcall) invokes this
    // continuation with LUA_YIELD when the body yielded across the pcallk
    // protection (sleep / ws:send / nested await) and was resumed normally.
    // Treating it as an error used to fire a spurious reject("error object
    // (...)") that raced ahead of the body's own async resolve/reject.
    if (status != LUA_OK && status != LUA_YIELD) {
        // Error object on top (may be non-string — builtin_await_reject only
        // forwards strings, so name the type for those).
        size_t len = 0;
        const char* msg = lua_tolstring(L, -1, &len);
        std::string text = msg ? std::string(msg, len)
                               : std::string("error object (") +
                                     lua_typename(L, lua_type(L, -1)) + ")";
        lua_pop(L, 1);
        lua_pushvalue(L, lua_upvalueindex(UV_AWAIT_REJECT));
        lua_pushlstring(L, text.data(), text.size());
        lua_call(L, 1, 0);  // reject is guarded by the done table (no-op if resolved)
    }
    return 0;
}

int await_body_trampoline(lua_State* L) {
    lua_pushvalue(L, lua_upvalueindex(UV_AWAIT_FN));
    lua_pushvalue(L, lua_upvalueindex(UV_AWAIT_RESOLVE));
    lua_pushvalue(L, lua_upvalueindex(UV_AWAIT_REJECT));
    int status = lua_pcallk(L, 2, 0, 0, 0, finish_await_body);
    return finish_await_body(L, status, 0);
}

int builtin_await(lua_State* L) {
    luaL_checktype(L, 1, LUA_TFUNCTION);
    auto rt = LuaRuntime::FromLuaState(L);

    auto handle = rt->PreYield(L);

    lua_newtable(L);

    push_runtime_ptr(L, rt);
    lua_pushinteger(L, handle);
    lua_pushvalue(L, 2);
    lua_pushcclosure(L, builtin_await_resolve, 3);

    push_runtime_ptr(L, rt);
    lua_pushinteger(L, handle);
    lua_pushvalue(L, 2);
    lua_pushcclosure(L, builtin_await_reject, 3);

    // Trampoline keeps fn/resolve/reject alive as upvalues; no registry refs
    // (or LuaRef args) needed. The task promise stays empty — completion is
    // always driven by resolve/reject.
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 3);
    lua_pushvalue(L, 4);
    lua_pushcclosure(L, await_body_trampoline, 3);
    int tramp_ref = luaL_ref(L, LUA_REGISTRYINDEX);

    async_simple::Promise<ScriptResult> promise;
    rt->PushTask({CallRef{tramp_ref, {}, true}, std::move(promise)});

    return LuaRuntime::Yield(L);
}

}  // namespace

// --- LuaRuntime implementation ---

LuaRuntime::LuaRuntime() : core_(std::make_unique<Core>()) {
    core_->lua_ = std::make_unique<sol::state>();
    main_L_ = core_->lua_->lua_state();
    SetExtraspace(main_L_, this);
    core_->lua_->open_libraries();
}

LuaRuntime::~LuaRuntime() {
    // Hooks + lua_close + Core, then nothing left in the shell to destroy:
    // CloseState already joined a self-owned executor before closing the
    // state (no task can still reach it), and every remaining member is a
    // flag or a raw pointer.
    CloseState();
}

void LuaRuntime::CloseState() {
    if (!core_) return;
    // Hooks + registry unrefs while the state is alive (no-op once armed).
    Shutdown();
    // Join a self-owned executor BEFORE lua_close — the order the old
    // member-destruction sequence had: a task still queued on it may touch
    // the state.
    core_->owned_executor_.reset();
    core_->lua_.reset();  // ~sol::state -> lua_close: frees the whole Lua heap
    main_L_ = nullptr;
    // Then everything else the run owned, refcount be damned: a stranded ref
    // only ever gets to keep the shell (see the members in lua_runtime.h).
    // Detach Core under the unhandled-error lock so a concurrent
    // TakeUnhandledError() — callable from any thread — sees either the whole
    // Core or none, and destroy it once the lock is gone (its destructors
    // run library/extension code of their own).
    std::unique_ptr<Core> dead;
    {
        std::lock_guard lock(unhandled_error_mutex_);
        dead = std::move(core_);
    }
}

void LuaRuntime::RetireShell(LuaRuntime* rt) {
    // Ordinary path — the last reference was released anywhere but the
    // runtime's own pool thread (the owner, an injected executor's thread, a
    // closed shell's straggler): destroy it right there.
    if (!rt->core_ || !rt->core_->owned_executor_ ||
        !rt->core_->owned_executor_->currentThreadInExecutor()) {
        delete rt;
        return;
    }
    // The runtime's own pool thread is releasing the last reference: a task
    // it is running held it (a detached loader's frame, a resume's LuaRef
    // arguments). Plain destruction is ruled out twice over. CloseState()
    // joins the pool before lua_close, and a thread cannot join itself — the
    // throw leaves a noexcept destructor and terminates the process (about
    // one bernardx_test run in two). And the shell must outlive this task:
    // the tasks queued behind it reach it through a raw pointer, and the
    // first thing each does is read shutting_down_. So keep the owner's
    // order, split over two threads. The Lua-side shutdown runs here — this
    // is the Lua thread — and arms the gate every queued task checks. A
    // joiner thread then stops the pool once this task has returned (queued
    // stragglers run against the live, gated shell exactly as they do while
    // the owner joins) and deletes the shell, whose destructor closes the
    // state and frees Core with the executor gone.
    rt->Shutdown();
    // (A failed thread spawn is left fatal: by then the process is out of
    // threads, and no safe way is left to retire this runtime.)
    std::thread([rt, executor = std::unique_ptr<async_simple::Executor>(
                         rt->core_->owned_executor_.release())]() mutable {
        executor.reset();
        delete rt;
    }).detach();
}

// --- LuaRef ---

struct LuaRefImpl : public LuaRefBase {
    ~LuaRefImpl() override {
        auto rt = rt_.lock();
        if (rt && ref != LUA_NOREF) {
            rt->PushRelease({ref});
        }
    }
    lua_State* state() const override {
        auto rt = rt_.lock();
        return rt ? rt->main_state() : nullptr;
    }
private:
    std::weak_ptr<LuaRuntime> rt_;
    LuaRefImpl(int r, int t, std::weak_ptr<LuaRuntime> rt)
        : LuaRefBase(r, t), rt_(std::move(rt)) {}
    friend class LuaRuntime;
};

LuaRef LuaRuntime::CreateRef(int ref, int type) {
    return LuaRef(new LuaRefImpl(ref, type, shared_from_this()));
}

// --- Extraspace ---

void LuaRuntime::SetExtraspace(lua_State* L, LuaRuntime* rt) {
    std::memcpy(lua_getextraspace(L), &rt, sizeof(LuaRuntime*));
}

// Count hook armed in SetupBuiltins: breaks pure-Lua loops on interrupt /
// shutdown. Runs on the executor thread between VM instructions only, so the
// raw extraspace read is safe (the runtime outlives every Lua thread).
void LuaRuntime::InterruptHook(lua_State* L, lua_Debug* /*ar*/) {
    auto** rt_ptr = reinterpret_cast<LuaRuntime**>(lua_getextraspace(L));
    if (!rt_ptr || !*rt_ptr) return;
    LuaRuntime* rt = *rt_ptr;
    if (rt->shutting_down_.load(std::memory_order_relaxed) ||
        rt->interrupted_.load(std::memory_order_relaxed)) {
        lua_yield(L, 0);
    }
}

LuaRuntime::Ptr LuaRuntime::FromLuaState(lua_State* L) {
    auto** rt_ptr = reinterpret_cast<LuaRuntime**>(lua_getextraspace(L));
    return rt_ptr && *rt_ptr ? (*rt_ptr)->shared_from_this() : nullptr;
}

// --- Configuration accessors ---
// Closed shell: nothing registered is left, so every lookup misses.

std::optional<lua_CFunction> LuaRuntime::find_c_module(const std::string& name) const {
    if (!core_) return std::nullopt;
    auto it = core_->c_modules_.find(name);
    return it != core_->c_modules_.end() ? std::optional(it->second) : std::nullopt;
}

std::shared_ptr<LuaLibrary> LuaRuntime::find_library(const std::string& name) const {
    if (!core_) return nullptr;
    auto it = core_->libraries_.find(name);
    return it != core_->libraries_.end() ? it->second : nullptr;
}

// --- Setup ---

void LuaRuntime::Setup(lua_State* main_L) {
    // Pin table for parked pending_ coroutines (see PinPendingCo). One
    // registry slot, allocated before any script runs, so pinning never
    // disturbs the registry free list that user code observes through
    // luaL_ref slot reuse (see ReleaseRefsBatch).
    lua_newtable(main_L);
    core_->pending_co_table_ref_ = luaL_ref(main_L, LUA_REGISTRYINDEX);

    SetupBuiltins(main_L);

    for (size_t i = 0; i < core_->extensions_.size(); ++i) {
        try {
            core_->extensions_[i]->OnInit(main_L);
        } catch (...) {
            for (size_t j = 0; j < i; ++j) {
                try {
                    core_->extensions_[j]->OnShutdown(main_L);
                } catch (...) {
                }
            }
            throw;
        }
    }

    SetupCustomRequire(main_L);
}

void LuaRuntime::SetupBuiltins(lua_State* main_L) {
    // Register metatable for await context userdata (shared_ptr<LuaRuntime> with __gc)
    luaL_newmetatable(main_L, kAwaitCtxMetatable);
    lua_pushcfunction(main_L, await_ctx_gc);
    lua_setfield(main_L, -2, "__gc");
    lua_pop(main_L, 1);

    // Interrupt hook (count). Interrupt() only schedules a completion pass on
    // the executor, so a pure-Lua loop with no engine yield point (no sleep/
    // await/async op) occupies the single executor thread forever and the pass
    // never runs — interrupt becomes a no-op and the whole runtime freezes
    // (timers, http completions, cleanup all queue behind the loop). This hook
    // gives every Lua thread a yield point: lua_newthread copies both the hook
    // and the extraspace (lstate.c), so the hook reaches pool AND script
    // coroutines, and FromLuaState works inside it.
    //
    // Disposition is YIELD, not error: scripts pcall-wrap loops (guards,
    // await bodies), and an error would be caught and the loop would continue.
    // lua_yield from a hook takes Lua 5.4's dedicated hook path (lua_yieldk's
    // isLua(ci) branch → returns to traceexec → luaD_throw(LUA_YIELD)), the
    // resume returns LUA_YIELD, the coroutine is parked-and-abandoned — the
    // same disposition the interrupt pass gives parked coroutines — and the
    // executor is free to run the queued completion pass. Yields cross script
    // pcall fine (luaB_pcall is pcallk-based in 5.4); the abandoned coroutine
    // is never resumed, so the pcall never has to continue.
    //
    // 2000 instructions ≈ sub-millisecond response, one relaxed atomic load
    // otherwise — negligible next to the VM loop itself.
    lua_sethook(main_L, InterruptHook, LUA_MASKCOUNT, 2000);

    lua_pushcfunction(main_L, builtin_now);
    lua_setglobal(main_L, "now");

    lua_pushcfunction(main_L, builtin_sleep);
    lua_setglobal(main_L, "sleep");

    lua_pushcfunction(main_L, builtin_set_timeout);
    lua_setglobal(main_L, "setTimeout");

    lua_pushcfunction(main_L, builtin_clear_timeout);
    lua_setglobal(main_L, "clearTimeout");

    lua_pushcfunction(main_L, builtin_await);
    lua_setglobal(main_L, "await");
}

void LuaRuntime::SetupCustomRequire(lua_State* main_L) {
    if (!core_->code_provider_ && core_->c_modules_.empty() && core_->libraries_.empty()) return;

    lua_getglobal(main_L, "package");
    lua_newtable(main_L);
    lua_setfield(main_L, -2, "searchers");
    lua_pop(main_L, 1);

    lua_pushcfunction(main_L, custom_require);
    lua_setglobal(main_L, "require");

    if (core_->code_provider_) {
        lua_pushcfunction(main_L, custom_loadfile);
        lua_setglobal(main_L, "loadfile");
        lua_pushcfunction(main_L, custom_readfile);
        lua_setglobal(main_L, "readfile");
    }
}

// --- Thread-safe submission via executor ---

void LuaRuntime::PushTask(TaskRequest task) {
    if (shutting_down_.load(std::memory_order_acquire) || interrupted_.load(std::memory_order_acquire)) {
        task.promise.setValue(ScriptResult{LUA_ERRRUN, {}, "runtime shutdown"});
        return;
    }
    auto* self = this;
    executor_->schedule([self, task = std::move(task)]() mutable {
        if (self->shutting_down_.load(std::memory_order_acquire) || self->interrupted_.load(std::memory_order_acquire)) {
            task.promise.setValue(ScriptResult{LUA_ERRRUN, {}, "runtime shutdown"});
            return;
        }
        self->ProcessTask(std::move(task));
    });
}

// Resumes (PushResume/PushResumeDirect) are NOT gated on interrupted_:
// the Interrupt() completion pass clears pending_ and cancels timers, so a
// stale completion for a pre-interrupt op already fails the pending_ lookup
// in DoResume. Gating here would instead strand any coroutine that parks
// AFTER the pass — e.g. post-run cleanup coroutines (engine addCleanup)
// whose async op (input/node query/http) completes on another thread —
// their resume would be dropped silently and the awaiting host would hang.
// New TASKS stay rejected until ClearInterrupt()/recycle; only already
// started work is allowed to finish its async ops.
void LuaRuntime::PushResume(AsyncHandle handle, std::vector<LuaValue> args) {
    if (shutting_down_.load(std::memory_order_acquire)) return;
    auto* self = this;
    executor_->schedule([self, handle, args = std::move(args)]() mutable {
        if (self->shutting_down_.load(std::memory_order_acquire)) return;
        self->DoResume(handle, std::move(args));
    });
}

void LuaRuntime::PushResumeDirect(AsyncHandle handle, std::function<int(lua_State*)> fn) {
    if (shutting_down_.load(std::memory_order_acquire)) return;
    auto* self = this;
    executor_->schedule([self, handle, fn = std::move(fn)]() mutable {
        if (self->shutting_down_.load(std::memory_order_acquire)) return;
        auto it = self->core_->pending_.find(handle);
        if (it == self->core_->pending_.end()) return;
        auto* co = it->second.co;
        self->UnpinPendingCo(handle);
        self->core_->pending_.erase(it);
        if (!self->CheckResumable(co, handle)) return;
        int nresults = fn(co);
        int actual_nresults = 0;
        int status = lua_resume(co, self->main_L_, nresults, &actual_nresults);
        spdlog::debug("PushResumeDirect handle={}: lua_resume status={}", handle, status);
        self->MaybeRecycleCo(co, status, actual_nresults);
    });
}

void LuaRuntime::PushRelease(std::vector<int> refs) {
    if (shutting_down_.load(std::memory_order_acquire)) return;
    auto* self = this;
    executor_->schedule([self, refs = std::move(refs)]() {
        for (int ref : refs) {
            luaL_unref(self->main_L_, LUA_REGISTRYINDEX, ref);
        }
    });
}

void LuaRuntime::PushRequireRun(AsyncHandle handle, std::string source, std::string module_name) {
    if (shutting_down_.load(std::memory_order_acquire) || interrupted_.load(std::memory_order_acquire)) return;
    auto* self = this;
    executor_->schedule([self, handle, source = std::move(source), module_name = std::move(module_name)]() mutable {
        if (self->shutting_down_.load(std::memory_order_acquire) || self->interrupted_.load(std::memory_order_acquire)) return;
        self->ProcessRequireRun(std::move(source), std::move(module_name), handle);
    });
}

void LuaRuntime::PushLoadFileRun(AsyncHandle handle, std::string source, std::string filename) {
    if (shutting_down_.load(std::memory_order_acquire) || interrupted_.load(std::memory_order_acquire)) return;
    auto* self = this;
    executor_->schedule([self, handle, source = std::move(source), filename = std::move(filename)]() mutable {
        if (self->shutting_down_.load(std::memory_order_acquire) || self->interrupted_.load(std::memory_order_acquire)) return;
        self->ProcessLoadFileRun(std::move(source), std::move(filename), handle);
    });
}

void LuaRuntime::CallLuaFunction(int fn_ref, std::vector<LuaValue> args) {
    PushTask({CallRef{fn_ref, std::move(args), false}, {}});
}

// --- Task processing (executor thread only) ---

void LuaRuntime::ProcessTask(TaskRequest task) {
    lua_State* co = AcquireCoroutine();
    int nargs = 0;

    std::visit(overloaded{
                   [&](const LoadScript& s) {
                       int load_result;
                       if (s.chunk.empty()) {
                           load_result = luaL_loadfile(co, s.name.c_str());
                       } else {
                           load_result = luaL_loadbuffer(co, s.chunk.c_str(), s.chunk.size(), s.name.c_str());
                       }
                       if (load_result != LUA_OK) {
                           auto detail = CaptureErrorDetail(co);
                           spdlog::error("LuaRuntime: {}", detail.message);
                           lua_pop(co, 1);
                           ReleaseCoroutine(co);
                           ScriptResult result;
                           result.status = load_result;
                           result.error_detail = std::move(detail);
                           result.error = result.error_detail.message;
                           task.promise.setValue(std::move(result));
                           co = nullptr;
                       }
                   },
                   [&](const CallRef& c) {
                       lua_rawgeti(co, LUA_REGISTRYINDEX, c.fn_ref);
                       if (c.auto_unref) {
                           luaL_unref(main_L_, LUA_REGISTRYINDEX, c.fn_ref);
                       }
                       PushValues(co, c.args);
                       nargs = static_cast<int>(c.args.size());
                   }},
               task.kind);

    if (!co) return;

    int nresults = 0;
    int status = lua_resume(co, main_L_, nargs, &nresults);

    core_->completions_[co] = std::move(task.promise);

    if (status != LUA_YIELD) {
        MaybeRecycleCo(co, status, nresults);
    }
}

void LuaRuntime::ProcessRequireRun(std::string source, std::string module_name, AsyncHandle caller_handle) {
    lua_State* co = AcquireCoroutine();

    std::string chunkname = module_name;
    int load_status = luaL_loadbuffer(co, source.c_str(), source.size(), chunkname.c_str());
    if (load_status != LUA_OK) {
        const char* err = lua_tostring(co, -1);
        std::string errmsg = err ? err : "unknown error";
        spdlog::error("RequireRun: {}", errmsg);
        lua_pop(co, 1);
        ReleaseCoroutine(co);
        PushResume(caller_handle, {LuaValue{nullptr}, LuaValue{std::move(errmsg)}});
        return;
    }

    lua_pushstring(co, module_name.c_str());
    int nresults = 0;
    int status = lua_resume(co, main_L_, 1, &nresults);

    if (status == LUA_OK) {
        auto values = PeekValues(co, nresults);
        if (values.empty() || std::holds_alternative<std::nullptr_t>(values[0])) {
            values = {LuaValue{true}};
        }
        CacheModuleValues(main_L_, module_name.c_str(), values);
        PushResume(caller_handle, std::move(values));
        ReleaseCoroutine(co);
    } else if (status == LUA_YIELD) {
        auto handle = caller_handle;
        auto mod_name = module_name;
        auto self = shared_from_this();
        SetCoCompleteCallback(co,
            [self, handle, mod_name](ScriptResult result) {
                if (result.status == LUA_OK) {
                    auto& vals = result.values;
                    if (vals.empty() || std::holds_alternative<std::nullptr_t>(vals[0])) {
                        vals = {LuaValue{true}};
                    }
                    CacheModuleValues(self->main_state(), mod_name.c_str(), vals);
                    self->PushResume(handle, std::move(vals));
                } else {
                    auto err = result.error.empty()
                        ? "unknown error" : std::move(result.error);
                    self->PushResume(handle,
                        {LuaValue{nullptr}, LuaValue{std::move(err)}});
                }
            });
    } else {
        const char* err = lua_tostring(co, -1);
        std::string errmsg = err ? err : "unknown error";
        spdlog::error("RequireRun: {}", errmsg);
        lua_pop(co, 1);
        PushResume(caller_handle,
            {LuaValue{nullptr}, LuaValue{std::move(errmsg)}});
        ReleaseCoroutine(co);
    }
}

void LuaRuntime::ProcessLoadFileRun(std::string source, std::string filename, AsyncHandle caller_handle) {
    lua_State* co = AcquireCoroutine();

    std::string chunkname = filename;
    int load_status = luaL_loadbuffer(co, source.c_str(), source.size(), chunkname.c_str());
    if (load_status != LUA_OK) {
        const char* err = lua_tostring(co, -1);
        spdlog::error("LoadFileRun: {}", err ? err : "unknown error");
        lua_pop(co, 1);
        ReleaseCoroutine(co);
        PushResume(caller_handle, {LuaValue{nullptr}});
        return;
    }

    lua_pushvalue(co, -1);
    int ref = luaL_ref(co, LUA_REGISTRYINDEX);
    int type = lua_type(co, -1);
    PushResume(caller_handle, {CreateRef(ref, type)});
    ReleaseCoroutine(co);
}

// --- Yield support ---

AsyncHandle LuaRuntime::PreYield(lua_State* co) {
    auto handle = core_->timer_mgr_->NextHandle();
    PinPendingCo(handle, co);
    core_->pending_[handle] = {co};
    return handle;
}

void LuaRuntime::PinPendingCo(AsyncHandle handle, lua_State* co) {
    // Runs on the coroutine's own stack, before the yield: lua_yieldk keeps
    // whatever is below, and the pushes here are balanced, so the suspended
    // stack is unchanged.
    lua_rawgeti(co, LUA_REGISTRYINDEX, core_->pending_co_table_ref_);
    lua_pushthread(co);
    lua_rawseti(co, -2, static_cast<lua_Integer>(handle));
    lua_pop(co, 1);
}

void LuaRuntime::UnpinPendingCo(AsyncHandle handle) {
    lua_rawgeti(main_L_, LUA_REGISTRYINDEX, core_->pending_co_table_ref_);
    lua_pushnil(main_L_);
    lua_rawseti(main_L_, -2, static_cast<lua_Integer>(handle));
    lua_pop(main_L_, 1);
}

int LuaRuntime::Yield(lua_State* L) {
    return lua_yield(L, 0);
}

// --- Value marshalling ---

std::vector<LuaValue> LuaRuntime::PeekValues(lua_State* L, int nresults) {
    std::vector<LuaValue> result;
    result.reserve(nresults);
    for (int i = -nresults; i < 0; ++i) {
        result.push_back(LuaValueFromStack(L, i));
    }
    return result;
}

void LuaRuntime::PushValues(lua_State* L, const std::vector<LuaValue>& values) {
    for (const auto& v : values) {
        std::visit(
            [L](const auto& val) {
                using T = std::decay_t<decltype(val)>;
                if constexpr (std::is_same_v<T, std::nullptr_t>) {
                    lua_pushnil(L);
                } else if constexpr (std::is_same_v<T, bool>) {
                    lua_pushboolean(L, val ? 1 : 0);
                } else if constexpr (std::is_same_v<T, int64_t>) {
                    lua_pushinteger(L, static_cast<lua_Integer>(val));
                } else if constexpr (std::is_same_v<T, double>) {
                    lua_pushnumber(L, static_cast<lua_Number>(val));
                } else if constexpr (std::is_same_v<T, std::string>) {
                    lua_pushlstring(L, val.c_str(), val.size());
                } else if constexpr (std::is_same_v<T, LuaRef>) {
                    lua_rawgeti(L, LUA_REGISTRYINDEX, val->ref);
                }
            },
            v);
    }
}

// --- Interrupt ---

void LuaRuntime::Interrupt() {
    if (shutting_down_.load(std::memory_order_acquire)) return;
    if (interrupted_.exchange(true, std::memory_order_acq_rel)) return;
    auto* self = this;
    executor_->schedule([self]() {
        if (self->shutting_down_.load(std::memory_order_acquire)) return;

        decltype(self->core_->completions_) saved;
        std::swap(self->core_->completions_, saved);
        self->LogDroppedScriptCos("interrupt");
        for (auto& [handle, entry] : self->core_->pending_) {
            self->UnpinPendingCo(handle);
        }
        self->core_->pending_.clear();

        self->core_->timer_mgr_->CancelAll(self->main_L_);

        // Capture every suspension point BEFORE releasing or settling: the
        // executor is single-threaded, so every co in completions_ is
        // suspended at a yield here — report the sleep/async call line it was
        // interrupted on. Releasing below recycles coroutines into the pool,
        // and a settle handler that resumes host code inline may acquire a
        // recycled coroutine under the same pointer — the detail walk must
        // happen while the abandoned stacks are still intact.
        std::vector<ScriptResult> results;
        results.reserve(saved.size());
        for (auto& [co, handler] : saved) {
            ScriptResult result{LUA_ERRRUN, {}, "interrupted"};
            result.error_detail = CaptureSuspensionDetail(co, result.error);
            results.push_back(std::move(result));
        }

        // Every pool coroutine checked out at this instant is abandoned: the
        // ones in `saved`, hook-yielded ones, and pool coroutines nobody
        // tracks (a setTimeout callback body parked on sleep, a require
        // continuation, ...). Release them all back to the pool — until now
        // they stayed checked out forever with their registry refs (and with
        // each ref the coroutine's whole stack: locals, upvalues, error
        // objects) pinned until Shutdown(), so every park->interrupt->
        // ClearInterrupt cycle on a reused runtime (engine kAutoRecycle off)
        // grew the Lua heap monotonically. The executor is single-threaded,
        // so nothing pool-owned is running or mid-acquire here; coroutines
        // that park only AFTER this pass (post-ClearInterrupt cleanups) are
        // untouched and keep their pending_ resumes.
        self->core_->co_pool_->ReleaseAll();

        // Complete BOTH handler kinds: a dropped std::function handler
        // (CallAsync/CallWithCallback completions) destroys an unfulfilled
        // Promise captured inside it, whose destructor throws — on this
        // executor thread that terminated the process.
        size_t i = 0;
        for (auto& [co, handler] : saved) {
            std::visit(overloaded{
                [&](async_simple::Promise<ScriptResult>& p) { p.setValue(std::move(results[i])); },
                [&](std::function<void(ScriptResult)>& cb) { cb(std::move(results[i])); }
            }, handler);
            ++i;
        }
    });
}

void LuaRuntime::Pause() {
    paused_.store(true, std::memory_order_release);
}

async_simple::coro::Lazy<void> LuaRuntime::ClearInterrupt() {
    // Runs via the runtime executor (see header): executor serialization
    // orders this after any in-flight Interrupt() completion pass, so the
    // next PushTask is not rejected by a stale flag.
    interrupted_.store(false, std::memory_order_release);
    co_return;
}

void LuaRuntime::Resume() {
    paused_.store(false, std::memory_order_release);
}

// --- Shutdown ---

void LuaRuntime::BeginShutdown() {
    // Flag-only twin of Shutdown(): arms every Push* gate (they all lead with
    // a shutting_down_ load) without touching the Lua state, so it is safe to
    // call from the actor thread while the executor is still live. Shutdown()
    // later finds the flag already set and early-returns — its completion
    // drain is unnecessary here because the caller (BernardXEngine::Release)
    // runs Interrupt() first, whose pass already resolved completions_.
    shutting_down_.store(true, std::memory_order_release);
}

void LuaRuntime::RunTeardownHooks() {
    // Idempotent guard shared with Shutdown(): the recycle path schedules
    // this while the executor lives, and the destructor's Shutdown() (if it
    // ever runs the body) must not fire the hooks a second time. A closed
    // shell has no hooks left to run either way.
    if (!core_) return;
    bool expected = false;
    if (!teardown_hooks_done_.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel)) {
        return;
    }
    for (auto& ext : core_->extensions_) {
        ext->OnShutdown(main_L_);
    }
    for (auto& [name, lib] : core_->libraries_) {
        lib->Close(main_L_);
    }
}

bool LuaRuntime::RunTeardownHooksSync() {
    if (!core_ || teardown_hooks_done_.load(std::memory_order_acquire)) return true;
    std::promise<void> done;
    auto fut = done.get_future();
    bool scheduled = executor_->schedule([this, &done]() {
        RunTeardownHooks();
        done.set_value();
    });
    if (!scheduled) {
        RunTeardownHooks();
        return true;
    }
    fut.get();
    return true;
}

void LuaRuntime::Shutdown() {
    if (shutting_down_.exchange(true, std::memory_order_acq_rel)) return;

    decltype(core_->completions_) saved;
    std::swap(core_->completions_, saved);
    // Reached with pending_ intact only on the direct teardown path (no
    // preceding Interrupt pass — e.g. raw runtime destruction); the task
    // recycle path logs in Interrupt's completion pass instead.
    LogDroppedScriptCos("shutdown");
    for (auto& [handle, entry] : core_->pending_) {
        UnpinPendingCo(handle);
    }
    core_->pending_.clear();
    if (core_->pending_co_table_ref_ != LUA_NOREF) {
        luaL_unref(main_L_, LUA_REGISTRYINDEX, core_->pending_co_table_ref_);
        core_->pending_co_table_ref_ = LUA_NOREF;
    }

    RunTeardownHooks();

    for (auto& [co, handler] : saved) {
        ScriptResult result{LUA_ERRRUN, {}, "runtime shutdown"};
        result.error_detail = CaptureSuspensionDetail(co, result.error);
        // Both handler kinds, same as Interrupt(): dropping a std::function
        // completion would destroy an unfulfilled Promise and throw.
        std::visit(overloaded{
            [&](async_simple::Promise<ScriptResult>& p) { p.setValue(std::move(result)); },
            [&](std::function<void(ScriptResult)>& cb) { cb(std::move(result)); }
        }, handler);
    }

    if (core_->timer_mgr_) {
        core_->timer_mgr_->CancelAll(main_L_);
    }
    if (core_->co_pool_) {
        core_->co_pool_->Shutdown(main_L_);
    }
    SetExtraspace(main_L_, nullptr);
}

// --- Callback-based coroutine call ---

bool LuaRuntime::CallWithCallback(lua_State* co, int nargs, std::function<void(ScriptResult)> on_complete) {
    int nresults = 0;
    int status = lua_resume(co, main_L_, nargs, &nresults);

    if (status == LUA_YIELD) {
        core_->completions_[co] = std::move(on_complete);
        return true;
    }

    // Synchronous completion (OK or error)
    CleanupStalePendings(co);
    ScriptResult result;
    result.status = status;
    if (status != LUA_OK) {
        auto detail = CaptureErrorDetail(co);
        spdlog::error("LuaRuntime::CallWithCallback: {}", detail.message);
        result.error_detail = std::move(detail);
        result.error = result.error_detail.message;
        lua_pop(co, 1);
    }
    if (status == LUA_OK) {
        result.values = PeekValues(co, nresults);
    }
    ReleaseCoroutine(co);

    on_complete(std::move(result));
    return false;
}

void LuaRuntime::CancelCall(lua_State* co) {
    core_->completions_.erase(co);
    // Drop any pending async entry that references this coroutine. Otherwise a
    // late completion (e.g. a WDA call that already fired) would DoResume a
    // coroutine that has been released and possibly reused by another node,
    // corrupting that node's Enter/Tick state.
    for (auto it = core_->pending_.begin(); it != core_->pending_.end(); ) {
        if (it->second.co == co) {
            // Also cancel a pending sleep timer owned by this coroutine:
            // otherwise the stale timer fires later, misses in pending_,
            // and logs a misleading "invalid handle" error.
            core_->timer_mgr_->CancelTimer(it->first);
            UnpinPendingCo(it->first);
            it = core_->pending_.erase(it);
        } else {
            ++it;
        }
    }
    ReleaseCoroutine(co);
}

// --- Unhandled coroutine errors / stale pending cleanup ---

void LuaRuntime::ReleaseCoroutine(lua_State* co) {
    // Pool guards ownership: script-created coroutines pass through untouched.
    core_->co_pool_->Release(co);
}

void LuaRuntime::RecordUnhandledError(ScriptErrorDetail detail) {
    spdlog::error("LuaRuntime: unhandled coroutine error: {} (at {}:{})",
                  detail.message, detail.source, detail.line);
    std::lock_guard lock(unhandled_error_mutex_);
    if (!core_) return;  // closed: nobody can take it any more
    if (!core_->unhandled_error_.has_value()) {
        core_->unhandled_error_ = std::move(detail);
    }
}

std::optional<ScriptErrorDetail> LuaRuntime::TakeUnhandledError() {
    std::lock_guard lock(unhandled_error_mutex_);
    if (!core_) return std::nullopt;
    auto detail = std::move(core_->unhandled_error_);
    core_->unhandled_error_.reset();
    return detail;
}

void LuaRuntime::CleanupStalePendings(lua_State* co) {
    for (auto it = core_->pending_.begin(); it != core_->pending_.end();) {
        if (it->second.co == co) {
            core_->timer_mgr_->CancelTimer(it->first);
            UnpinPendingCo(it->first);
            it = core_->pending_.erase(it);
        } else {
            ++it;
        }
    }
}

void LuaRuntime::LogDroppedScriptCos(const char* where) {
    size_t dropped = 0;
    for (auto& [handle, entry] : core_->pending_) {
        // Same suspension-point contract as the Interrupt detail walk: the
        // executor is single-threaded, so every parked co here is suspended
        // at a yield and its stack is intact. Skip non-yielding entries (the
        // script resumed/closed it out from under the pending op).
        if (!core_->co_pool_ || core_->co_pool_->Owns(entry.co) ||
            lua_status(entry.co) != LUA_YIELD) {
            continue;
        }
        auto detail = CaptureSuspensionDetail(entry.co, where);
        spdlog::warn(
            "LuaRuntime: dropping parked script coroutine @ {}:{} "
            "(async op pending at {}; script coroutines resume only while "
            "the main flow keeps the runtime alive)",
            detail.source, detail.line, where);
        ++dropped;
    }
    if (dropped > 0) {
        spdlog::warn(
            "LuaRuntime: {} parked script coroutine(s) dropped ({})", dropped,
            where);
    }
}

bool LuaRuntime::CheckResumable(lua_State* co, AsyncHandle handle) {
    int co_status = lua_status(co);
    if (co_status == LUA_YIELD) return true;

    ScriptErrorDetail detail;
    detail.message =
        "async completion for handle " + std::to_string(handle) +
        " found its coroutine no longer suspended (status " +
        std::to_string(co_status) +
        "); the coroutine finished, errored, or was resumed/closed by the "
        "script while the operation was pending";
    RecordUnhandledError(std::move(detail));
    CleanupStalePendings(co);
    ReleaseCoroutine(co);
    return false;
}

// --- Coroutine completion callback ---

void LuaRuntime::SetCoCompleteCallback(lua_State* co, std::function<void(ScriptResult)> cb) {
    core_->completions_[co] = std::move(cb);
}

void LuaRuntime::RemoveCoCompleteCallback(lua_State* co) {
    core_->completions_.erase(co);
}

void LuaRuntime::MaybeRecycleCo(lua_State* co, int status, int nresults) {
    if (status != LUA_OK && status != LUA_YIELD) {
        auto detail = CaptureErrorDetail(co);
        spdlog::error("LuaRuntime: {}", detail.message);
        lua_pop(co, 1);

        // Terminal state: no async completion can ever resume this coroutine
        // again. Purge leftover pending_ entries so a late completion does not
        // resume a dead (or pool-recycled) coroutine under the same pointer.
        CleanupStalePendings(co);

        auto it = core_->completions_.find(co);
        if (it != core_->completions_.end()) {
            ScriptResult result;
            result.status = status;
            result.error_detail = detail;
            result.error = detail.message;
            auto handler = std::move(it->second);
            core_->completions_.erase(it);
            ReleaseCoroutine(co);
            std::visit(overloaded{
                [&](async_simple::Promise<ScriptResult>& p) { p.setValue(std::move(result)); },
                [&](std::function<void(ScriptResult)>& cb) { cb(std::move(result)); }
            }, handler);
        } else {
            // Nobody awaits this coroutine (setTimeout callback body, a script
            // coroutine parked on an engine async op, ...). Surface the error
            // instead of dropping it — the run must not report success.
            ReleaseCoroutine(co);
            RecordUnhandledError(std::move(detail));
        }
        return;
    }
    if (status != LUA_YIELD) {
        CleanupStalePendings(co);

        ScriptResult result;
        result.status = status;
        if (status == LUA_OK) {
            result.values = PeekValues(co, nresults);
        }

        auto it = core_->completions_.find(co);
        if (it != core_->completions_.end()) {
            auto handler = std::move(it->second);
            core_->completions_.erase(it);
            ReleaseCoroutine(co);
            std::visit(overloaded{
                [&](async_simple::Promise<ScriptResult>& p) { p.setValue(std::move(result)); },
                [&](std::function<void(ScriptResult)>& cb) { cb(std::move(result)); }
            }, handler);
        } else {
            ReleaseCoroutine(co);
        }
    }
}

LuaRuntime::ResumeResult LuaRuntime::DoResume(AsyncHandle handle, std::vector<LuaValue> args) {
    lua_State* co = nullptr;
    auto it = core_->pending_.find(handle);
    if (it == core_->pending_.end()) {
        spdlog::error("LuaRuntime::DoResume: invalid handle {}", handle);
        return {nullptr, LUA_ERRRUN};
    }
    co = it->second.co;
    UnpinPendingCo(handle);
    core_->pending_.erase(it);

    if (!CheckResumable(co, handle)) {
        return {co, LUA_ERRRUN};
    }

    PushValues(co, args);
    int nresults = 0;
    int status = lua_resume(co, main_L_, static_cast<int>(args.size()), &nresults);
    spdlog::debug("DoResume handle={}: lua_resume status={}", handle, status);
    MaybeRecycleCo(co, status, nresults);
    return {co, status};
}

// --- Public script API ---

async_simple::coro::Lazy<ScriptResult> LuaRuntime::RunScript(const std::string& script) {
    async_simple::Promise<ScriptResult> promise;
    auto future = promise.getFuture();
    PushTask({LoadScript{script, "=script"}, std::move(promise)});
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<ScriptResult> LuaRuntime::RunFile(const std::string& filename) {
    async_simple::Promise<ScriptResult> promise;
    auto future = promise.getFuture();
    PushTask({LoadScript{"", filename}, std::move(promise)});
    co_return co_await std::move(future);
}

async_simple::coro::Lazy<ScriptResult> LuaRuntime::CallFunction(int fn_ref, std::vector<LuaValue> args) {
    async_simple::Promise<ScriptResult> promise;
    auto future = promise.getFuture();
    PushTask({CallRef{fn_ref, std::move(args), false}, std::move(promise)});
    co_return co_await std::move(future);
}

// --- Async coroutine API (executor thread only) ---

async_simple::coro::Lazy<ScriptResult> LuaRuntime::AwaitCoroutine(lua_State* co, int status, int nresults) {
    if (status == LUA_OK) {
        CleanupStalePendings(co);
        auto values = PeekValues(co, nresults);
        ReleaseCoroutine(co);
        co_return ScriptResult{LUA_OK, std::move(values)};
    }

    if (status == LUA_YIELD) {
        async_simple::Promise<ScriptResult> promise;
        auto future = promise.getFuture();

        SetCoCompleteCallback(co, [p = std::move(promise)](ScriptResult result) mutable {
            p.setValue(std::move(result));
        });

        co_return co_await std::move(future);
    }

    // Error
    CleanupStalePendings(co);
    auto detail = CaptureErrorDetail(co);
    spdlog::error("LuaRuntime: {}", detail.message);
    lua_pop(co, 1);
    ReleaseCoroutine(co);
    ScriptResult result;
    result.status = status;
    result.error_detail = std::move(detail);
    result.error = result.error_detail.message;
    co_return result;
}

async_simple::coro::Lazy<ScriptResult> LuaRuntime::CallAsync(int fn_ref, std::vector<LuaValue> args) {
    lua_State* co = AcquireCoroutine();

    lua_rawgeti(co, LUA_REGISTRYINDEX, fn_ref);
    PushValues(co, args);
    int nargs = static_cast<int>(args.size());

    int nresults = 0;
    int status = lua_resume(co, main_L_, nargs, &nresults);

    co_return co_await AwaitCoroutine(co, status, nresults);
}

async_simple::coro::Lazy<ScriptResult> LuaRuntime::DoFileAsync(const std::string& path) {
    lua_State* co = AcquireCoroutine();

    int load_status = luaL_loadfile(co, path.c_str());
    if (load_status != LUA_OK) {
        auto detail = CaptureErrorDetail(co);
        spdlog::error("LuaRuntime::DoFileAsync: {}", detail.message);
        lua_pop(co, 1);
        ReleaseCoroutine(co);
        ScriptResult result;
        result.status = load_status;
        result.error_detail = std::move(detail);
        result.error = result.error_detail.message;
        co_return result;
    }

    int nresults = 0;
    int status = lua_resume(co, main_L_, 0, &nresults);

    co_return co_await AwaitCoroutine(co, status, nresults);
}

async_simple::coro::Lazy<ScriptResult> LuaRuntime::DoBufferAsync(const std::string& chunkname, std::string source) {
    lua_State* co = AcquireCoroutine();

    int load_status = luaL_loadbuffer(co, source.c_str(), source.size(), chunkname.c_str());
    if (load_status != LUA_OK) {
        const char* err = lua_tostring(co, -1);
        std::string errmsg = err ? err : "unknown error";
        spdlog::error("LuaRuntime::DoBufferAsync: {}", errmsg);
        lua_pop(co, 1);
        ReleaseCoroutine(co);
        co_return ScriptResult{load_status, {}, std::move(errmsg)};
    }

    int nresults = 0;
    int status = lua_resume(co, main_L_, 0, &nresults);

    co_return co_await AwaitCoroutine(co, status, nresults);
}

// --- LuaRuntime::Builder ---

LuaRuntime::Builder& LuaRuntime::Builder::WithCodeProvider(std::shared_ptr<CodeProvider> provider) {
    code_provider_ = std::move(provider);
    return *this;
}

LuaRuntime::Builder& LuaRuntime::Builder::WithResourceProvider(std::shared_ptr<ResourceProvider> provider) {
    resource_provider_ = std::move(provider);
    return *this;
}

LuaRuntime::Builder& LuaRuntime::Builder::WithExecutor(async_simple::Executor& executor) {
    executor_ = &executor;
    return *this;
}

LuaRuntime::Builder& LuaRuntime::Builder::Register(const std::string& name, lua_CFunction openf) {
    c_modules_[name] = openf;
    return *this;
}

LuaRuntime::Builder& LuaRuntime::Builder::RegisterExtension(std::shared_ptr<LuaExtension> extension) {
    extensions_.push_back(std::move(extension));
    return *this;
}

LuaRuntime::Builder& LuaRuntime::Builder::RegisterLibrary(std::shared_ptr<LuaLibrary> library) {
    libraries_[library->name()] = std::move(library);
    return *this;
}

LuaRuntime::Builder& LuaRuntime::Builder::InheritFrom(LuaRuntime* parent) {
    // A closed parent (CloseState ran) has nothing left to hand down.
    if (!parent || !parent->core_) return *this;
    for (auto& [name, openf] : parent->core_->c_modules_) {
        c_modules_[name] = openf;
    }
    for (auto& [name, lib] : parent->core_->libraries_) {
        libraries_[name] = lib;  // shared_ptr copy — shared ownership
    }
    for (auto& ext : parent->core_->extensions_) {
        extensions_.push_back(ext);  // shared ownership
    }
    return *this;
}

LuaRuntime::Ptr LuaRuntime::Builder::Create() {
    // The deleter is RetireShell, not plain delete: a last reference released
    // on the runtime's own pool thread must not destroy it there.
    auto rt = LuaRuntime::Ptr(new LuaRuntime(), [](LuaRuntime* shell) { RetireShell(shell); });

    if (!executor_) {
        rt->core_->owned_executor_ = std::make_unique<async_simple::executors::SimpleExecutor>(1);
        rt->executor_ = rt->core_->owned_executor_.get();
    } else {
        rt->executor_ = executor_;
    }

    auto* self = rt.get();
    rt->core_->co_pool_ = std::make_unique<CoroutinePool>(rt->main_L_,
        [self](lua_State* co) { LuaRuntime::SetExtraspace(co, self); });
    rt->core_->timer_mgr_ = std::make_unique<TimerManager>(
        rt->executor_,
        [self](AsyncHandle handle) {
            if (self->paused_.load(std::memory_order_acquire)) {
                // Paused: a sleeping coroutine must NOT resume until the
                // runtime resumes. Re-arm a short retry instead of resuming.
                self->core_->timer_mgr_->AddSleepTimer(NowMs() + 20, handle);
            } else {
                self->DoResume(handle, {});
            }
        },
        [self](int fn_ref) {
            lua_State* co = self->AcquireCoroutine();
            lua_rawgeti(co, LUA_REGISTRYINDEX, fn_ref);
            luaL_unref(self->main_L_, LUA_REGISTRYINDEX, fn_ref);
            int nresults = 0;
            int status = lua_resume(co, self->main_L_, 0, &nresults);
            if (status != LUA_YIELD) {
                self->MaybeRecycleCo(co, status, nresults);
            }
        },
        [self](int fn_ref) {
            luaL_unref(self->main_L_, LUA_REGISTRYINDEX, fn_ref);
        });

    rt->SetCodeProvider(code_provider_);
    rt->SetResourceProvider(resource_provider_);
    rt->SetExecutor(rt->executor_);
    rt->SetCModules(c_modules_);
    rt->SetLibraries(libraries_);
    rt->SetExtensions(extensions_);

    rt->Setup(rt->main_L_);
    return rt;
}

// What happens to the locals of a Lua C function when it yields or raises a
// Lua error — see lua_unwind_probe.h. Guards bernardx's own build default:
// with BERNARDX_LUA_AS_CXX ON (the default) a Lua accidentally compiled as C
// fails here at once. With the option OFF the build has chosen the longjmp
// regime on purpose, and the yield/error test is reported as skipped.

#include "lua_unwind_probe.h"

#include <gtest/gtest.h>

// Must hold in every build.
TEST(LuaUnwind, LocalsAreDestroyedWhenACFunctionReturns) {
    lua_unwind::RunAll([](const lua_unwind::Case& c, const lua_unwind::Result&,
                          const lua_unwind::Verdict& v) {
        if (c.needs_unwind) return;
        EXPECT_TRUE(v.ok) << "[" << c.name << "] " << v.detail;
    });
}

TEST(LuaUnwind, LocalsAreDestroyedWhenACFunctionYieldsOrRaises) {
#if !BERNARDX_LUA_AS_CXX
    GTEST_SKIP() << "Lua is compiled as C (BERNARDX_LUA_AS_CXX=OFF): yields and "
                    "errors longjmp past C++ frames";
#else
    lua_unwind::RunAll([](const lua_unwind::Case& c, const lua_unwind::Result&,
                          const lua_unwind::Verdict& v) {
        if (!c.needs_unwind) return;
        EXPECT_TRUE(v.ok) << "[" << c.name << "] " << v.detail;
    });
#endif
}

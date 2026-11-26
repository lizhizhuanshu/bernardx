// lua_as_cxx.h — force-included (-include) into every Lua source when
// BERNARDX_LUA_AS_CXX is ON. Not part of the library's public headers.
//
// Compiled as C++, Lua handles errors with exceptions (ldo.c: "By default, Lua
// handles errors with exceptions when compiling as C++ code"), and lua_yieldk
// raises LUA_YIELD through the same throw. The throw unwinds every C++ frame
// between the yield and lua_resume's protection, so the destructors of locals
// in bindings run: the frame-abandonment leak class cannot happen.
//
// One thing has to be preserved by hand. Lua's public headers carry no linkage
// specification, and every consumer of this library includes them inside
// extern "C" (this tree has no lua.hpp). Parsed as plain C++ they would give
// the API C++ linkage and nothing would link. Including the three public
// headers here — first, and inside extern "C" — makes their declarations
// C-linked in every Lua translation unit; the internal headers parsed later
// keep C++ linkage, the same in all of them. The matching defines
// (LUA_CORE / LUA_LIB) are passed by CMakeLists.txt, because luaconf.h keys
// its internal macros on them and the including file defines them later than
// this header runs.
//
// The C standard headers those headers pull in are pre-included outside the
// linkage spec, so that the C++ wrappers of libc++ / libstdc++ are parsed in
// ordinary C++ context.

#include <assert.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

extern "C" {
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"
}

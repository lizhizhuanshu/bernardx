# LuaRuntime

基于 Lua 5.4 + async_simple 的异步 Lua 运行时，提供协程调度、HTTP/WebSocket 网络和 UE4/5 风格行为树。

## 项目结构

```
src/
├── lua/          # Lua 运行时核心（LuaContext, LuaRuntime, HttpLibrary）
└── bt/           # 行为树引擎（节点, 解析器, 黑板, BT Library）
tests/            # Google Test 测试
docs/             # 文档
```

## 文档

- [使用说明](docs/usage.md) — 构建、安装、运行、项目结构、Lua API 概览、依赖列表
- [Lua API 参考](docs/lua_api.md) — 全局函数、http 模块、bt 模块、require/loadfile
- [Lua Library 开发规范](docs/lua_library_guide.md) — 基类接口、Open/Close 模式、异步 yield/resume、metatable/userdata、命名约定
- [行为树](docs/bt.md) — bt.init/bt.exec 生命周期（root 为 JSON **或 .bt DSL** 文件路径，`res://`资源或绝对路径；Subtree 按 path 加载）、节点类型、装饰器、完整示例
- [BT DSL (.bt)](docs/bt_dsl.md) — 文本 DSL 语法、registry 词表模型、golden 差分测试与再生
- [运行时核心架构](docs/architecture.md) — 组件关系、require 模块解析、异步加载时序（mermaid）

## 构建

```bash
cmake -B build
cmake --build build
```

Lua 默认按 C++ 编译（选项 `BERNARDX_LUA_AS_CXX`，ON）：`lua_yield` 和
`luaL_error` 变成 C++ 异常，yield 时中间的 C++ 帧正常展开、析构都跑，绑定里
不需要为 yield 做特殊处理。公开 API 保持 C 链接（`cmake/lua_as_cxx.h`）。
要守的三条规则见 [Lua Library 开发规范 §4.4](docs/lua_library_guide.md)。
`-DBERNARDX_LUA_AS_CXX=OFF` 把 Lua 编回 C99（longjmp，yield 弃帧）。

## 运行测试

```bash
cmake -B build_test -DBERNARDX_BUILD_EXECUTABLE=ON -DBERNARDX_BUILD_TESTS=ON
cmake --build build_test -j
./build_test/bernardx_test
```

（测试块在 `BERNARDX_BUILD_EXECUTABLE` 与 `BERNARDX_BUILD_TESTS` 双开关之后，两个都要给。）

`.bt` DSL 的 golden 基线改动时（先改 agent2 侧 dsl.py）：

```bash
python3 tools/gen_bt_dsl_goldens.py --agent2 /path/to/bernard-agent2
```

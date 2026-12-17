# http 模块

通过 `require('http')` 加载。

```lua
local http = require('http')
```

## HTTP 请求

`http.request` 是**协程异步**的——调用时会 yield 挂起，请求完成后自动恢复。

### http.request(options)

发送一次 HTTP 请求，所有参数通过 `options` 表传入。

```lua
local status, body, err, headers = http.request({
    url = "https://example.com/api",
    method = "POST",            -- 可选，默认 "GET"
    body = '{"name":"test"}',   -- 可选，默认 ""
    headers = {                 -- 可选
        ["Authorization"] = "Bearer xxx",
    },
    content_type = "json",      -- 可选
    timeout = 5000,             -- 可选，毫秒，不传或 <=0 用默认 60s
    proxy = "http://127.0.0.1:7890",  -- 可选，经代理服务器访问
})
```

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| url | string | 是 | 请求 URL |
| method | string | 否 | HTTP 方法，大小写不敏感；支持 `"GET"` / `"HEAD"` / `"POST"` / `"PUT"` / `"DELETE"` / `"PATCH"` / `"OPTIONS"`，默认 `"GET"`；其他值抛 Lua 错误（不再悄悄当成 GET） |
| body | string | 否 | 请求体（默认 `""`）；GET / HEAD 不带请求体 |
| headers | table | 否 | 请求头 `{["Key"] = "Value"}`。Key 必须是 string（数字等其他类型的 Key 直接跳过），Value 为 string 或 number；Key 只能是合法的 header 名字符，Value 不能含换行等控制字节，否则抛 Lua 错误、不发请求 |
| content_type | string | 否 | 内容类型（见下表） |
| timeout | integer | 否 | 请求超时（毫秒），超时后返回 `err`；不传或 `<= 0` 时使用默认 60s |
| proxy | string | 否 | HTTP 代理服务器，格式 `"http://[user:pass@]host[:port]"`（也可省略 `http://` 前缀）；端口缺省 `8080`；仅支持 HTTP 代理（不支持 socks） |
| files | table | 否 | 文件路径数组 `{path1, path2, ...}`：出现即改为 **multipart/form-data POST**（见下方 multipart 说明） |
| data | table | 否 | multipart 的文本字段 `{key = value}`，只在与 `files` 同传时生效 |

**返回值：** `status, body, err, headers`

| 返回值 | 类型 | 说明 |
|--------|------|------|
| status | integer | HTTP 状态码（200, 404 等），失败时为 0 |
| body | string/nil | 响应体，失败时为 nil；HEAD 为空串 |
| err | string/nil | 错误信息，成功时为 nil |
| headers | table | 响应头，Key 为小写的字段名（如 `headers["content-type"]`、`headers["location"]`）；同名字段出现多次时（如 `Set-Cookie`）值是按线上顺序排列的数组；没有拿到响应（网络失败）时是空表 |

**content_type 可选值：**

| 值 | 说明 |
|---|------|
| `"json"` | application/json |
| `"text"` | text/plain |
| `"html"` | text/html |
| `"xml"` | application/xml |
| `"form"` | application/x-www-form-urlencoded |
| `"octet"` | application/octet-stream |
| 含 `/` 的字符串（如 `"multipart/form-data; boundary=…"`） | 原样作为 Content-Type 发出（不能含换行等控制字节） |
| 不传 / 其他 | 不设置 Content-Type |

`headers` 里自己给了 `Content-Type`（大小写任意）时以 `headers` 为准，线上只会有这一行。

**示例：**

```lua
local http = require('http')

-- GET 请求
local status, body, err = http.request({url = "https://httpbin.org/get"})
if err then
    print("error:", err)
else
    print("status:", status, "body:", body)
end

-- POST JSON
local s, b, e = http.request({
    url = "https://httpbin.org/post",
    method = "POST",
    body = '{"key":"value"}',
    content_type = "json",
})
print(s, b)

-- 带自定义 header
local s, b, e = http.request({
    url = "https://api.example.com/data",
    headers = {
        ["Accept"] = "application/json",
        ["X-Token"] = "abc123",
    },
})

-- 经代理服务器访问
local s, b, e = http.request({
    url = "https://httpbin.org/get",
    proxy = "http://127.0.0.1:7890",
})

-- 经需要 Basic 认证的代理访问
local s, b, e = http.request({
    url = "http://httpbin.org/get",
    proxy = "http://user:password@127.0.0.1:7890",
})

-- multipart 上传：两张截图 + 两个文本字段
local s, b, e = http.request({
    url = "https://api.example.com/upload",
    files = {"/sdcard/shot1.png", "/sdcard/shot2.jpg"},
    data = {task = "1234", note = "done"},
})

-- HEAD：只要状态和响应头，不下载正文
local s, _, e, h = http.request({url = "http://example.com/big.bin", method = "HEAD"})
print(s, h["content-length"])

-- 读响应头：跳转地址、Cookie（同名字段出现多次时是数组）
local s, b, e, h = http.request({
    url = "http://example.com/login",
    method = "POST",
    body = "user=a&pass=b",
    content_type = "form",
})
if h["location"] then print("next:", h["location"]) end
if type(h["set-cookie"]) == "table" then
    for _, c in ipairs(h["set-cookie"]) do print("cookie:", c) end
elseif h["set-cookie"] then
    print("cookie:", h["set-cookie"])
end

-- 自己拼 multipart（部件名、顺序都要自己定的时候）：body 是二进制安全的，
-- content_type 直接给完整的 MIME 类型
local boundary = "----bernardx9d2f"
local part = function(name, value)
    return "--" .. boundary .. '\r\nContent-Disposition: form-data; name="' .. name
           .. '"\r\n\r\n' .. value .. "\r\n"
end
local s, b, e = http.request({
    url = "http://example.com/upload",
    method = "POST",
    body = part("token", "abc") .. part("file", file_bytes) .. "--" .. boundary .. "--\r\n",
    content_type = "multipart/form-data; boundary=" .. boundary,
})
```

**multipart 说明（`files` / `data`）：**

- 传了 `files`（空表也算）的请求是 `multipart/form-data` 的 **POST**，`method` / `body` / `content_type` 不参与；`timeout` / `proxy` 照常生效，`headers` 生效但其中的 `Content-Type` 被忽略（boundary 由引擎生成，`Content-Type` 必须和它一致）。要自己定部件名或顺序，不用 `files`，照上面「自己拼 multipart」的写法
- `files` 的每一项都是一个名为 `files` 的文件 part，文件名取路径的 basename；part 的 Content-Type 按扩展名给：`.jpg` / `.jpeg` → image/jpeg，`.png` → image/png，`.gif` → image/gif，`.mp4` → video/mp4，其余 application/octet-stream
- `data` 的每一对是名为 `key` 的文本 part，顺序不保证；key 和 value 须是 string 或 number
- 文件打不开时直接返回 `-1, nil, "cannot open file '...'"`，不发请求；`files` 里的数字会转成路径字符串（与旧引擎一致），其余非字符串项（boolean / table 等）抛 Lua 错误
- 请求体在内存里拼好后一次发出（与 `http.request` 同模型），超大文件请评估设备内存

**代理说明：**

- `proxy` 仅对该次请求生效（无全局默认），不传则直连
- 明文 `http://` 目标：请求以绝对形式 URI 发给代理
- `https://` 目标：自动先与代理建立 CONNECT 隧道，再进行 TLS 握手
- URL 中内嵌 `user:pass@` 会作为代理的 Basic 认证（`Proxy-Authorization` 头）
- 仅支持 HTTP 正向代理；`socks5://` 等其他 scheme 会抛出 Lua 错误

---

## 下载

### http.download(options)

下载 URL 内容并**原子写入本地文件**。协程异步——调用时 yield 挂起，下载完成后恢复。先写 `<path>.tmp` 再 rename，失败时目标路径上的既有文件不受影响，也不会残留 `.tmp`。

```lua
local status, path, err = http.download({
    url = "https://example.com/file.bin",
    path = "/data/downloads/file.bin",
    timeout = 600000,           -- 可选，毫秒，每跳截止；默认 300s
    headers = { ... },          -- 可选，同 http.request
    proxy = "http://127.0.0.1:7890",  -- 可选，同 http.request
})
```

| 字段 | 类型 | 必填 | 说明 |
|------|------|------|------|
| url | string | 是 | 下载 URL |
| path | string | 是 | 保存路径（父目录不存在时自动创建） |
| timeout | integer | 否 | 每个重定向跳的截止时间（毫秒），不传或 `<= 0` 用默认 300s |
| headers | table | 否 | 请求头 `{["Key"] = "Value"}`（见下方跨主机规则） |
| proxy | string | 否 | HTTP 代理，格式同 `http.request` 的 `proxy` 字段 |

**返回值：** `status, path, err`

| 返回值 | 类型 | 说明 |
|--------|------|------|
| status | integer | HTTP 状态码（200, 404 等），网络失败为 0 |
| path | string/nil | 成功时为保存路径，失败为 nil |
| err | string/nil | 错误信息，成功时为 nil |

**行为细节：**

- 只有 **2xx** 算成功；非 2xx（含重定向耗尽）不产生文件，`err` 形如 `"HTTP status 404"`。需要错误响应体时请用 `http.request`
- **自动跟随重定向**（301/302/303/307/308，最多 5 跳），`Location` 支持绝对 URL、`//host/path`、`/path` 根相对与路径相对形式
- **跨主机跳转丢弃自定义 headers**（防 Authorization/Cookie 泄漏到其他源），同主机跳转保留；`proxy` 对每一跳都生效
- 传 `headers = {["Range"] = "bytes=100-"}` 即可断点续传（206 属 2xx，成功落盘）
- 响应体全量读入内存后落盘（与 `http.request` 同模型），超大文件请评估设备内存

**示例：**

```lua
local http = require('http')

local status, path, err = http.download({
    url = "https://example.com/app-v1.2.3.apk",
    path = "/data/downloads/app.apk",
})
if err then
    print("download failed:", status, err)
else
    print("saved to", path)
end

-- 带 Range 断点续传 + 认证头
local status, path, err = http.download({
    url = "https://example.com/big-model.bin",
    path = "/data/model.bin",
    headers = {
        ["Authorization"] = "Bearer xxx",
        ["Range"] = "bytes=1048576-",
    },
})
```

---

## WebSocket

### http.ws_create(url [, options])

创建 WebSocket 连接对象。

```lua
local ws = http.ws_create("ws://localhost:8080/ws")
local ws = http.ws_create("ws://localhost:8080/ws", {proxy = "http://127.0.0.1:7890"})
local ws = http.ws_create("ws://localhost:8080/ws", {connect_timeout = 5000, idle_timeout = 30000})
```

| 参数 | 类型 | 必填 | 说明 |
|------|------|------|------|
| url | string | 是 | WebSocket URL（`ws://` 或 `wss://`） |
| options | table | 否 | 见下表 |

**options 字段：**

| 字段 | 类型 | 说明 |
|------|------|------|
| proxy | string | `"http://[user:pass@]host[:port]"` — 经 HTTP 代理建立 WebSocket 连接（格式同 `http.request` 的 `proxy` 字段；`wss://` 目标走 CONNECT 隧道） |
| connect_timeout | integer | 建连+握手超时（毫秒）。超时后 `ws:connect()` 返回 `false, "connect timeout"`；不传或 `<= 0` 用默认 30s |
| idle_timeout | integer | 读空闲超时（毫秒）：连接建立后连续这么长时间未收到任何消息，连接将被断开并触发 `onerror`（未设置则触发 `onclose`）。需要长时间静默的连接请调大该值；不传或 `<= 0` 用默认 60s |

超时参数只在 `ws_create` 时设置，对整个连接生效；`send`/`close` 目前没有超时。

**返回：** WebSocket 对象

### ws:connect()

连接到 WebSocket 服务器。协程异步，连接完成后恢复。建连+握手阶段受创建时 `options.connect_timeout` 约束，超时返回 `false, "connect timeout"`。

```lua
local ok, err = ws:connect()
if not ok then
    print("connect failed:", err)
end
```

**返回：** `boolean, string|nil` — 是否成功 + 错误信息

### ws:send(msg [, mode])

发送消息。协程异步。

```lua
local ok, err = ws:send("hello")
local ok, err = ws:send(binary_data, "binary")
```

| 参数 | 类型 | 必填 | 说明 |
|------|------|------|------|
| msg | string | 是 | 消息内容 |
| mode | string | 否 | `"text"`（默认）或 `"binary"` |

**返回：** `boolean, string|nil` — 是否成功 + 错误信息

### ws:close()

关闭 WebSocket 连接。协程异步。

```lua
ws:close()
```

**返回：** `boolean, string|nil`

### 回调属性

通过赋值设置回调函数：

```lua
ws.onmessage = function(msg)
    print("received:", msg)
end

ws.onclose = function()
    print("connection closed")
end

ws.onerror = function(err)
    print("error:", err)
end
```

| 属性 | 类型 | 说明 |
|------|------|------|
| `onmessage` | function(msg: string) | 收到消息时触发 |
| `onclose` | function() | 连接关闭时触发 |
| `onerror` | function(err: string) | 发生错误时触发（含 `idle_timeout` 空闲超时断开） |

**完整 WebSocket 示例：**

```lua
local http = require('http')

local ws = http.ws_create("ws://localhost:8080/echo")

ws.onmessage = function(msg)
    print("echo:", msg)
end

ws.onclose = function()
    print("disconnected")
end

local ok, err = ws:connect()
if not ok then
    print("connect failed:", err)
    return
end

ws:send("hello world")
sleep(1000)
ws:close()
```

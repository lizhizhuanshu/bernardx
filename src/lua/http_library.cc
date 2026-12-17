#include "http_library.h"

extern "C" {
#include "lauxlib.h"
#include "lua.h"
}

#include "library_state.h"
#include "lua_runtime.h"

#include <asio.hpp>
#include <cinatra/coro_http_client.hpp>

#include <async_simple/coro/Lazy.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

// --- In-flight registry (see HttpLibraryState) ---

void HttpLibraryState::Track(const std::shared_ptr<cinatra::coro_http_client>& client) {
    std::lock_guard<std::mutex> lock(in_flight_mtx_);
    auto& slot = in_flight_[client.get()];
    slot.first = client;
    ++slot.second;
}

void HttpLibraryState::Untrack(const cinatra::coro_http_client* client) {
    std::lock_guard<std::mutex> lock(in_flight_mtx_);
    auto it = in_flight_.find(client);
    if (it == in_flight_.end()) return;
    if (--it->second.second == 0) in_flight_.erase(it);
}

void HttpLibraryState::AbortInFlight() {
    std::vector<std::shared_ptr<cinatra::coro_http_client>> live;
    {
        std::lock_guard<std::mutex> lock(in_flight_mtx_);
        live.reserve(in_flight_.size());
        for (auto& [_, slot] : in_flight_) {
            if (auto strong = slot.first.lock()) live.push_back(std::move(strong));
        }
    }
    for (auto& client : live) client->close();
}

// --- Helpers ---

namespace {

LibraryState<HttpLibraryState> g_http_state{"http__state"};

// RAII: a flow declares one of these right after creating its client and the
// registry knows about the client for exactly the flow's lifetime. close()
// cancels the client's pending I/O; the flow resumes with an error on a later
// io iteration, finishes, and the frame (with its socket) goes away. The frame
// keeps its own shared_ptr, so an abort never races the client's destruction.
class InFlightClient {
public:
    InFlightClient(std::shared_ptr<HttpLibraryState> state,
                   std::shared_ptr<cinatra::coro_http_client> client)
        : state_(std::move(state)), client_(std::move(client)) {
        if (state_) state_->Track(client_);
    }
    InFlightClient(const InFlightClient&) = delete;
    InFlightClient& operator=(const InFlightClient&) = delete;
    ~InFlightClient() {
        if (state_) state_->Untrack(client_.get());
    }

private:
    std::shared_ptr<HttpLibraryState> state_;
    std::shared_ptr<cinatra::coro_http_client> client_;
};

static std::string to_lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// RFC 9110 field-name: tchar only.
static bool is_token_char(unsigned char c) {
    if (c == 0) return false;  // strchr would match the terminator otherwise
    return std::isalnum(c) != 0 || std::strchr("!#$%&'*+-.^_`|~", c) != nullptr;
}

// CR or LF (or any other control byte but HTAB) in a header line would let a
// script splice further header lines — or a second request — into whatever it
// interpolated there.
static bool has_control_byte(const char* s, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if ((c < 0x20 && c != '\t') || c == 0x7f) return true;
    }
    return false;
}

static std::unordered_map<std::string, std::string> parse_headers(lua_State* L, int idx) {
    std::unordered_map<std::string, std::string> headers;
    if (lua_isnil(L, idx) || !lua_istable(L, idx)) {
        return headers;
    }
    lua_pushnil(L);
    while (lua_next(L, idx) != 0) {
        // String keys only: lua_tolstring rewrites a number key in place and
        // lua_next then loses its place in the table. A number value is fair
        // game (converting it leaves the key untouched), so it still goes.
        if (lua_type(L, -2) == LUA_TSTRING && lua_isstring(L, -1)) {
            size_t name_len = 0;
            size_t value_len = 0;
            const char* name = lua_tolstring(L, -2, &name_len);
            const char* value = lua_tolstring(L, -1, &value_len);
            const std::string name_s(name, name_len);
            const std::string value_s(value, value_len);
            const bool name_ok =
                name_len > 0 &&
                std::all_of(name_s.begin(), name_s.end(),
                            [](char c) { return is_token_char(static_cast<unsigned char>(c)); });
            if (!name_ok || has_control_byte(value, value_len)) {
                // The key/value stay on the stack: the error unwinds the
                // coroutine and resets it (same as every luaL_error here).
                const std::string why =
                    name_ok ? "control byte in value of '" : "invalid name '";
                luaL_error(L, "http.request headers: %s%s'", why.c_str(), name_s.c_str());
                return headers;  // unreachable (luaL_error raises)
            }
            headers.emplace(name_s, value_s);
        }
        lua_pop(L, 1);
    }
    return headers;
}

// cinatra keys its header map by exact spelling, and only skips its own
// default Content-Type when it finds exactly "Content-Type" — a caller's
// lower-case spelling would go out next to that default, twice on the wire.
// So that one name is canonicalised on the way in. `drop_content_type` is for
// the flows that own their Content-Type (multipart: it carries the boundary).
static void add_headers(cinatra::coro_http_client& client,
                        const std::unordered_map<std::string, std::string>& headers,
                        bool drop_content_type = false) {
    for (const auto& [k, v] : headers) {
        const bool is_content_type = to_lower(k) == "content-type";
        if (drop_content_type && is_content_type) continue;
        client.add_header(is_content_type ? std::string("Content-Type") : k, v);
    }
}

// A keyword picks cinatra's fixed type (`raw` stays empty). Anything else
// that looks like a MIME type — it has a "/" — is sent verbatim instead
// (`raw`), e.g. "multipart/form-data; boundary=…": such a string used to
// fall through to "none", and the request went out with no Content-Type.
// Other strings still mean "no Content-Type", as before.
static cinatra::req_content_type parse_content_type(lua_State* L, const char* s, std::string& raw) {
    raw.clear();
    if (!s) return cinatra::req_content_type::none;
    if (strcmp(s, "json") == 0) return cinatra::req_content_type::json;
    if (strcmp(s, "text") == 0) return cinatra::req_content_type::text;
    if (strcmp(s, "html") == 0) return cinatra::req_content_type::html;
    if (strcmp(s, "xml") == 0) return cinatra::req_content_type::xml;
    if (strcmp(s, "form") == 0) return cinatra::req_content_type::form_url_encode;
    if (strcmp(s, "octet") == 0) return cinatra::req_content_type::octet_stream;
    if (std::strchr(s, '/') != nullptr) {
        // It becomes a header line: same rule as a header given via `headers`.
        if (has_control_byte(s, std::strlen(s))) {
            luaL_error(L, "http.request content_type: control byte in '%s'", s);
            return cinatra::req_content_type::none;  // unreachable (luaL_error raises)
        }
        raw = s;
    }
    return cinatra::req_content_type::none;
}

// Response headers handed to Lua: (field name as on the wire, value).
using ResponseHeaders = std::vector<std::pair<std::string, std::string>>;

// Pushes `headers` as a table keyed by lower-cased field name, for
// case-insensitive lookup. A name that occurs once is a string; one that
// repeats (Set-Cookie …) is an array holding every occurrence in wire order.
//
// Runs inside PushResumeDirect, i.e. with no protected call around it: a Lua
// API error here (a rawget on something that is not a table) is a crash, not
// a Lua error. Hence the absolute indices — the table stays at `tbl` for the
// whole loop whatever is pushed on top of it.
static void PushResponseHeaders(lua_State* L, const ResponseHeaders& headers) {
    std::unordered_map<std::string, size_t> occurrences;
    std::vector<std::string> names(headers.size());
    for (size_t i = 0; i < headers.size(); ++i) {
        names[i] = to_lower(headers[i].first);
        ++occurrences[names[i]];
    }
    lua_createtable(L, 0, static_cast<int>(occurrences.size()));
    const int tbl = lua_gettop(L);
    for (size_t i = 0; i < headers.size(); ++i) {
        const std::string& name = names[i];
        const std::string& value = headers[i].second;
        lua_pushlstring(L, name.data(), name.size());              // tbl name
        if (occurrences[name] == 1) {
            lua_pushlstring(L, value.data(), value.size());        // tbl name value
            lua_rawset(L, tbl);                                    // tbl
            continue;
        }
        // A repeated name: tbl[name] is (or becomes) the array of its values.
        // rawget takes its key off the stack, hence the second copy of the
        // name; the first stays for the rawset at the end.
        lua_pushlstring(L, name.data(), name.size());              // tbl name name
        lua_rawget(L, tbl);                                        // tbl name nil|arr
        if (lua_isnil(L, -1)) {
            lua_pop(L, 1);                                         // tbl name
            lua_createtable(L, static_cast<int>(occurrences[name]), 0);  // tbl name arr
        }
        lua_pushlstring(L, value.data(), value.size());            // tbl name arr value
        lua_rawseti(L, tbl + 2, static_cast<lua_Integer>(lua_rawlen(L, tbl + 2)) + 1);
        lua_rawset(L, tbl);                                        // tbl
    }
}

// --- Proxy ---

struct ProxyConfig {
    std::string host;
    std::string port;
    std::string username;
    std::string password;

    bool enabled() const { return !host.empty(); }
};

static void apply_proxy(cinatra::coro_http_client& client, const ProxyConfig& proxy) {
    if (!proxy.enabled()) return;
    client.set_proxy(proxy.host, proxy.port);
    if (!proxy.username.empty()) {
        client.set_proxy_basic_auth(proxy.username, proxy.password);
    }
}

// Parses "http://[user:pass@]host[:port]" or scheme-less "[user:pass@]host[:port]".
// Port defaults to 8080. Raises a Lua error (synchronous, before yield) on bad input.
static ProxyConfig parse_proxy(lua_State* L, const char* s) {
    ProxyConfig proxy;
    std::string_view sv(s);
    if (sv.empty()) {
        luaL_error(L, "http proxy must be a non-empty string");
        return proxy;  // unreachable (luaL_error longjmps)
    }

    // Optional scheme: only "http://" (or none). Anything else (socks5://, https://...)
    // is rejected — the underlying client speaks plain HTTP forward proxy only.
    auto scheme_end = sv.find("://");
    if (scheme_end != std::string_view::npos) {
        std::string_view scheme = sv.substr(0, scheme_end);
        if (scheme != "http") {
            // luaL_error's formatter only supports plain %s, not %.*s.
            luaL_error(L, "http proxy does not support scheme '%s' (only http)",
                       std::string(scheme).c_str());
            return proxy;
        }
        sv.remove_prefix(scheme_end + 3);
    }

    // Optional userinfo: everything before the last '@' is "user[:pass]".
    if (auto at = sv.rfind('@'); at != std::string_view::npos) {
        std::string_view userinfo = sv.substr(0, at);
        auto colon = userinfo.find(':');
        if (colon != std::string_view::npos) {
            proxy.username = std::string(userinfo.substr(0, colon));
            proxy.password = std::string(userinfo.substr(colon + 1));
        } else {
            proxy.username = std::string(userinfo);
        }
        sv.remove_prefix(at + 1);
    }

    // host[:port]; IPv6 literal hosts are bracketed ([::1]:8080).
    if (sv.starts_with('[')) {
        auto close = sv.find(']');
        if (close == std::string_view::npos) {
            luaL_error(L, "http proxy has unterminated IPv6 host in '%s'", s);
            return proxy;
        }
        proxy.host = std::string(sv.substr(1, close - 1));
        sv.remove_prefix(close + 1);
    } else {
        auto colon = sv.find(':');
        if (colon != std::string_view::npos) {
            proxy.host = std::string(sv.substr(0, colon));
            sv.remove_prefix(colon);
        } else {
            proxy.host = std::string(sv);
            sv = {};
        }
    }

    // Remaining ":port" (empty means default).
    if (!sv.empty()) {
        if (!sv.starts_with(':')) {
            luaL_error(L, "http proxy has invalid host/port in '%s'", s);
            return proxy;
        }
        sv.remove_prefix(1);
        if (!sv.empty() && sv.find_first_not_of("0123456789") == std::string_view::npos) {
            uint64_t port_val = 0;
            for (char c : sv) port_val = port_val * 10 + static_cast<uint64_t>(c - '0');
            if (port_val == 0 || port_val > 65535) {
                luaL_error(L, "http proxy port out of range in '%s'", s);
                return proxy;
            }
            proxy.port = std::string(sv);
        } else {
            luaL_error(L, "http proxy has invalid port in '%s'", s);
            return proxy;
        }
    }
    if (proxy.port.empty()) proxy.port = "8080";
    if (proxy.host.empty() || proxy.host.find('/') != std::string::npos) {
        luaL_error(L, "http proxy is missing or has invalid host in '%s'", s);
        return proxy;
    }
    return proxy;
}

// --- URL normalization ---
//
// cinatra's uri_t::parse_from validates path/query against the RFC 3986
// whitelist and rejects the whole URL on any illegal byte (space, non-ASCII,
// a bare '%' …): "?city=LAS VEGAS" fails locally with a synthetic 404 +
// protocol_error, nothing leaves the machine. Scripts assemble query strings
// from device data (city names, app labels …), so URLs are normalized before
// being handed to cinatra: illegal bytes in the path/query get
// percent-encoded, while structure delimiters and valid %XX escapes are kept
// intact (no double encoding). The authority (host:port, userinfo) and the
// fragment are passed through verbatim — '#' splits off the fragment, which
// never goes on the wire anyway.

static bool is_hex_digit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// Path-legal: unreserved | sub-delims | ':' '@' '/'; the query additionally
// allows '?'. Everything else (space, non-ASCII, control, '"<>\[]^`{}|' …)
// gets percent-encoded.
static bool is_url_component_char_legal(unsigned char c, bool in_query) {
    if (c == 0) return false;  // strchr would match the terminator otherwise
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
    if (c == '-' || c == '.' || c == '_' || c == '~') return true;
    if (strchr("!$&'()*+,;=", c) != nullptr) return true;  // sub-delims
    if (c == ':' || c == '@' || c == '/') return true;
    return in_query && c == '?';
}

static void append_url_component(std::string& out, const std::string& url,
                                 size_t begin, size_t end, bool in_query) {
    static const char kHex[] = "0123456789ABCDEF";
    for (size_t i = begin; i < end; ++i) {
        unsigned char c = static_cast<unsigned char>(url[i]);
        if (c == '%') {
            if (i + 2 < end && is_hex_digit(url[i + 1]) && is_hex_digit(url[i + 2])) {
                out.append(url, i, 3);  // valid escape: pass through verbatim
                i += 2;
            } else {
                out += "%25";  // bare '%': encode it
            }
        } else if (is_url_component_char_legal(c, in_query)) {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += kHex[c >> 4];
            out += kHex[c & 0xf];
        }
    }
}

static std::string normalize_url(const std::string& url) {
    // scheme://authority[path][?query][#fragment]; only path/query encode.
    size_t auth = url.find("://");
    auth = (auth == std::string::npos) ? 0 : auth + 3;
    size_t comp = url.find_first_of("/?#", auth);
    if (comp == std::string::npos) return url;  // authority only — cinatra's job

    size_t frag = url.find('#', comp);
    size_t end = (frag == std::string::npos) ? url.size() : frag;
    size_t qmark = url.find('?', comp);
    if (qmark > end) qmark = std::string::npos;  // '?' only inside the fragment

    std::string out;
    out.reserve(url.size() + 16);
    out.append(url, 0, comp);  // scheme + authority, verbatim
    append_url_component(out, url, comp, qmark == std::string::npos ? end : qmark,
                         /*in_query=*/false);
    if (qmark != std::string::npos) {
        out += '?';
        append_url_component(out, url, qmark + 1, end, /*in_query=*/true);
    }
    if (frag != std::string::npos) {
        out.append(url, frag, url.size() - frag);  // fragment verbatim
    }
    return out;
}

// --- HTTP Lua C function ---

static int http_request(lua_State* L);

// --- Core HTTP request helper ---

// Resumes the request's coroutine with (status, body, err, headers). LuaValue
// has no table type, so the table is built on the Lua thread; with no
// response to read (network error) it is simply empty.
static void ResumeRequest(LuaRuntime::Ptr rt, AsyncHandle handle, std::vector<LuaValue> values,
                          ResponseHeaders headers) {
    rt->PushResumeDirect(
        handle,
        [values = std::move(values), headers = std::move(headers)](lua_State* co) mutable {
            LuaRuntime::PushValues(co, values);
            PushResponseHeaders(co, headers);
            return static_cast<int>(values.size()) + 1;
        });
}

// Runs the request Lazy built by `make_lazy` and resumes the yielded Lua
// coroutine with (status, body, err, headers). The frame holds `state`,
// keeping the executor valid for the whole request.
template <typename F>
static async_simple::coro::Lazy<void> HttpRequestFlow(
    std::shared_ptr<HttpLibraryState> state, LuaRuntime::Ptr rt, AsyncHandle handle,
    F make_lazy) {
    auto client = std::make_shared<cinatra::coro_http_client>(state->exec);
    InFlightClient in_flight(state, client);  // Close() can abort this request

    auto result = co_await make_lazy(*client).coAwaitTry();
    if (result.hasError()) {
        ResumeRequest(rt, handle, {LuaValue{(int64_t)0}, LuaValue{nullptr},
                                   LuaValue{std::string("internal error")}},
                      {});
        co_return;
    }
    auto& resp = result.value();
    std::vector<LuaValue> values;
    values.emplace_back(static_cast<int64_t>(resp.status));
    if (resp.net_err) {
        values.emplace_back(nullptr);
        values.emplace_back(std::string(resp.net_err.message()));
        ResumeRequest(rt, handle, std::move(values), {});
        co_return;
    }
    values.emplace_back(std::string(resp.resp_body));
    values.emplace_back(nullptr);
    // The views point into the client's receive buffer. cinatra copies the
    // body out of it (or reads it elsewhere), so they are still good right
    // here, with the client alive and unused — and only here: copy them.
    ResponseHeaders headers;
    headers.reserve(resp.resp_headers.size());
    for (const auto& h : resp.resp_headers) {
        headers.emplace_back(std::string(h.name), std::string(h.value));
    }
    ResumeRequest(rt, handle, std::move(values), std::move(headers));
}

template <typename F>
static int do_request(lua_State* L, F&& make_lazy) {
    auto state = g_http_state.Get(L);
    if (!state || state->shutting_down.load() || !state->exec) {
        return luaL_error(L, "http library is shutting down");
    }
    auto rt = LuaRuntime::FromLuaState(L);
    auto handle = rt->PreYield(L);
    auto* exec = state->exec;

    HttpRequestFlow(std::move(state), rt, handle, std::forward<F>(make_lazy))
        .via(exec)
        .detach();

    return rt->Yield(L);
}

enum class HttpMethod { kGet, kHead, kPost, kPut, kDelete, kPatch, kOptions };

// Case-insensitive; nil / empty / "GET" → GET. Anything else is a script bug
// and raises. It used to fall back to a silent GET: method = "HEAD" on a big
// file downloaded the whole of it, and "PATCH" read instead of writing.
static HttpMethod parse_method(lua_State* L, const char* s) {
    if (!s || !*s) return HttpMethod::kGet;
    std::string m(s);
    for (auto& c : m) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (m == "GET") return HttpMethod::kGet;
    if (m == "HEAD") return HttpMethod::kHead;
    if (m == "POST") return HttpMethod::kPost;
    if (m == "PUT") return HttpMethod::kPut;
    if (m == "DELETE") return HttpMethod::kDelete;
    if (m == "PATCH") return HttpMethod::kPatch;
    if (m == "OPTIONS") return HttpMethod::kOptions;
    luaL_error(L, "http.request: unsupported method '%s'", s);
    return HttpMethod::kGet;  // unreachable (luaL_error raises)
}

// --- Multipart (http.request files= / data=) ---
//
// The legacy worker's upload shape: every entry of `files` is a file part
// named "files" (filename = basename), `data` holds the text parts, and the
// request is a POST whatever `method` says. The body is assembled here and
// posted as one buffer — cinatra's own multipart helper keys its parts by
// name, so it cannot express several files under one field name.

struct MultipartRequest {
    std::string url;
    std::string boundary;
    std::vector<std::string> file_paths;  // one "files" part each
    std::vector<std::pair<std::string, std::string>> fields;  // data = {k = v}
    std::unordered_map<std::string, std::string> headers;
    ProxyConfig proxy;
    std::chrono::milliseconds timeout{0};
};

// Content-Type of a file part by extension (the legacy worker's table).
static std::string file_media_type(const std::string& path) {
    auto ends_with = [&](const char* ext) {
        const size_t n = std::strlen(ext);
        if (path.size() < n) return false;
        for (size_t i = 0; i < n; ++i) {
            const char c = static_cast<char>(std::tolower(
                static_cast<unsigned char>(path[path.size() - n + i])));
            if (c != ext[i]) return false;
        }
        return true;
    };
    if (ends_with(".jpg") || ends_with(".jpeg")) return "image/jpeg";
    if (ends_with(".png")) return "image/png";
    if (ends_with(".gif")) return "image/gif";
    if (ends_with(".mp4")) return "video/mp4";
    return "application/octet-stream";
}

static std::string basename_of(const std::string& path) {
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

// RFC 7578 quoting the way OkHttp does it: CR, LF and the quote never appear
// raw inside a quoted-string.
static std::string quote_header_param(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '"': out += "%22"; break;
            case '\r': out += "%0D"; break;
            case '\n': out += "%0A"; break;
            default: out += c;
        }
    }
    return out;
}

static std::string random_boundary() {
    // 64 random bits as hex: unpredictable per request, and never a substring
    // of any uploaded file in practice.
    static std::atomic<uint64_t> counter{0};
    std::random_device rd;
    std::mt19937_64 gen((static_cast<uint64_t>(rd()) << 32) ^ rd() ^
                        counter.fetch_add(1));
    static const char kHex[] = "0123456789abcdef";
    std::string boundary = "bernardx";
    for (int i = 0; i < 16; ++i) boundary += kHex[gen() & 0xf];
    return boundary;
}

// Assembles the multipart body. Empty return = ok; otherwise the failure text
// (a file that vanished or changed between the caller's check and the read).
static std::string build_multipart_body(const MultipartRequest& req, std::string& out) {
    auto part_head = [&](const std::string& disposition, const char* content_type) {
        out += "--";
        out += req.boundary;
        out += "\r\nContent-Disposition: form-data; ";
        out += disposition;
        out += "\r\n";
        if (content_type) {
            out += "Content-Type: ";
            out += content_type;
            out += "\r\n";
        }
        out += "\r\n";
    };
    for (const auto& path : req.file_paths) {
        std::ifstream f(path, std::ios::binary);
        if (!f) return "cannot open file '" + path + "'";
        f.seekg(0, std::ios::end);
        const std::streamoff size = f.tellg();
        f.seekg(0, std::ios::beg);
        if (size < 0) return "cannot size file '" + path + "'";
        const std::string media_type = file_media_type(path);
        part_head("name=\"files\"; filename=\"" +
                      quote_header_param(basename_of(path)) + "\"",
                  media_type.c_str());
        const size_t start = out.size();
        out.resize(start + static_cast<size_t>(size));
        f.read(out.data() + start, size);
        if (f.gcount() != size) return "cannot read file '" + path + "'";
        out += "\r\n";
    }
    for (const auto& [key, value] : req.fields) {
        part_head("name=\"" + quote_header_param(key) + "\"", nullptr);
        out += value;
        out += "\r\n";
    }
    out += "--";
    out += req.boundary;
    out += "--\r\n";
    return {};
}

// Runs on the http io thread (HttpRequestFlow): the files are read here, off
// the Lua thread. A read failure answers with cinatra's local-error shape
// (status 404 + net_err), the same as its own missing-upload-file case.
static async_simple::coro::Lazy<cinatra::resp_data> multipart_post(
    cinatra::coro_http_client& client, MultipartRequest req) {
    std::string body;
    const std::string err = build_multipart_body(req, body);
    if (!err.empty()) {
        spdlog::error("http multipart: {}", err);
        co_return cinatra::resp_data{std::make_error_code(std::errc::io_error), 404};
    }
    if (req.timeout.count() > 0) {
        client.set_req_timeout(req.timeout);
    }
    apply_proxy(client, req.proxy);
    // The boundary is ours, so the Content-Type header is too: cinatra only
    // sets its own when the caller gave none, and one from `headers` would
    // drop the boundary. So a caller's Content-Type — any spelling — is the
    // one that gives way here, unlike the plain request.
    add_headers(client, req.headers, /*drop_content_type=*/true);
    client.add_header("Content-Type",
                      "multipart/form-data; boundary=" + req.boundary);
    co_return co_await client.async_post(req.url, std::move(body),
                                         cinatra::req_content_type::none);
}

// http.request({url=, files={path, ...}, data={k = v, ...},
//               headers=, timeout=, proxy=}) -> status, body, err, headers
// multipart/form-data POST. `method`, `body` and `content_type` are not
// consulted, exactly as in the legacy worker. A file that cannot be opened
// answers (-1, nil, message) without a request — the legacy OkHttp failure.
static int http_multipart_request(lua_State* L) {
    MultipartRequest req;
    lua_getfield(L, 1, "url");
    size_t url_len = 0;
    const char* url_ptr = lua_isstring(L, -1) ? lua_tolstring(L, -1, &url_len) : nullptr;
    if (!url_ptr) {
        return luaL_error(L, "http.request requires a string 'url'");
    }
    req.url = normalize_url(std::string(url_ptr, url_len));
    lua_pop(L, 1);

    lua_getfield(L, 1, "files");
    const size_t file_count = lua_rawlen(L, -1);  // array part, in order
    req.file_paths.reserve(file_count);
    for (size_t i = 1; i <= file_count; ++i) {
        lua_rawgeti(L, -1, static_cast<lua_Integer>(i));
        size_t len = 0;
        const char* path = lua_tolstring(L, -1, &len);
        if (!path) {
            return luaL_error(L, "http.request files[%d] must be a file path",
                              static_cast<int>(i));
        }
        req.file_paths.emplace_back(path, len);
        lua_pop(L, 1);
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "data");
    if (lua_istable(L, -1)) {
        lua_pushnil(L);
        while (lua_next(L, -2) != 0) {
            const int key_type = lua_type(L, -2);
            const int value_type = lua_type(L, -1);
            if ((key_type == LUA_TSTRING || key_type == LUA_TNUMBER) &&
                (value_type == LUA_TSTRING || value_type == LUA_TNUMBER)) {
                // lua_tolstring rewrites a number in place — harmless for the
                // value, fatal for the key (lua_next would lose its place),
                // so a numeric key is formatted without touching the stack.
                std::string key;
                if (key_type == LUA_TSTRING) {
                    key = lua_tostring(L, -2);
                } else if (lua_isinteger(L, -2)) {
                    key = std::to_string(lua_tointeger(L, -2));
                } else {
                    key = std::to_string(lua_tonumber(L, -2));
                }
                size_t len = 0;
                const char* value = lua_tolstring(L, -1, &len);
                req.fields.emplace_back(std::move(key), std::string(value, len));
            }
            lua_pop(L, 1);
        }
    }
    lua_pop(L, 1);

    lua_getfield(L, 1, "timeout");
    const int64_t timeout_ms =
        (lua_type(L, -1) == LUA_TNUMBER) ? lua_tointeger(L, -1) : 0;
    lua_pop(L, 1);
    req.timeout = std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 0);

    lua_getfield(L, 1, "headers");
    req.headers = parse_headers(L, lua_absindex(L, -1));
    lua_pop(L, 1);

    lua_getfield(L, 1, "proxy");
    if (const char* proxy_str = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr) {
        req.proxy = parse_proxy(L, proxy_str);
    }
    lua_pop(L, 1);
    req.boundary = random_boundary();

    for (const auto& path : req.file_paths) {
        if (!std::ifstream(path, std::ios::binary)) {
            lua_pushinteger(L, -1);
            lua_pushnil(L);
            lua_pushfstring(L, "cannot open file '%s'", path.c_str());
            return 3;
        }
    }

    return do_request(L, [req = std::move(req)](cinatra::coro_http_client& client) mutable {
        return multipart_post(client, std::move(req));
    });
}

// http.request({url=, method=, body=, headers=, content_type=, timeout=, proxy=})
// -> status, body, err, headers (the response's, lower-cased names). A
// `files` table switches the request to the multipart form
// (http_multipart_request above).
static int http_request(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);

    lua_getfield(L, 1, "files");
    const bool multipart = lua_istable(L, -1);
    lua_pop(L, 1);
    if (multipart) return http_multipart_request(L);

    lua_getfield(L, 1, "url");
    size_t url_len = 0;
    const char* url_ptr = lua_isstring(L, -1) ? lua_tolstring(L, -1, &url_len) : nullptr;
    if (!url_ptr) {
        return luaL_error(L, "http.request requires a string 'url'");
    }
    std::string url_str = normalize_url(std::string(url_ptr, url_len));
    lua_pop(L, 1);

    lua_getfield(L, 1, "method");
    const char* method = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
    HttpMethod http_method = parse_method(L, method);
    lua_pop(L, 1);

    lua_getfield(L, 1, "body");
    // Binary-safe: Lua strings may contain embedded NULs (file uploads —
    // MinIO/S3 PUT bodies, screenshots); constructing from lua_tostring's
    // const char* alone would truncate at the first one. Same pattern as
    // ws_send's luaL_checklstring + std::string(ptr, len).
    size_t body_len = 0;
    const char* body_ptr = lua_isstring(L, -1) ? lua_tolstring(L, -1, &body_len) : nullptr;
    std::string body = body_ptr ? std::string(body_ptr, body_len) : "";
    lua_pop(L, 1);

    lua_getfield(L, 1, "content_type");
    const char* ct = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr;
    std::string raw_content_type;
    cinatra::req_content_type content_type = parse_content_type(L, ct, raw_content_type);
    lua_pop(L, 1);

    // timeout (optional, milliseconds; <= 0 leaves cinatra's 60s default)
    lua_getfield(L, 1, "timeout");
    int64_t timeout_ms = (lua_type(L, -1) == LUA_TNUMBER) ? lua_tointeger(L, -1) : 0;
    lua_pop(L, 1);

    lua_getfield(L, 1, "headers");
    int headers_idx = lua_absindex(L, -1);
    auto headers = parse_headers(L, headers_idx);
    lua_pop(L, 1);

    // proxy (optional, "http://[user:pass@]host[:port]"; port defaults to 8080)
    lua_getfield(L, 1, "proxy");
    ProxyConfig proxy;
    if (const char* proxy_str = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr) {
        proxy = parse_proxy(L, proxy_str);
    }
    lua_pop(L, 1);

    return do_request(L, [url = std::move(url_str), body = std::move(body), content_type,
                          raw_content_type = std::move(raw_content_type),
                          headers = std::move(headers), http_method,
                          timeout_ms, proxy](cinatra::coro_http_client& client) mutable {
        if (timeout_ms > 0) {
            client.set_req_timeout(std::chrono::milliseconds(timeout_ms));
        }
        apply_proxy(client, proxy);
        // A raw MIME type is just a Content-Type header to cinatra (it adds
        // none of its own once one is set); the keyword types stay with
        // cinatra. Either way a Content-Type of the caller's own wins.
        if (!raw_content_type.empty()) {
            client.add_header("Content-Type", raw_content_type);
        }
        add_headers(client, headers);
        switch (http_method) {
            case HttpMethod::kPost:
                return client.async_post(url, std::move(body), content_type);
            case HttpMethod::kPut:
                return client.async_put(url, std::move(body), content_type);
            case HttpMethod::kDelete:
                return client.async_delete(url, std::move(body), content_type);
            case HttpMethod::kHead:
                return client.async_head(url);
            case HttpMethod::kPatch:
            case HttpMethod::kOptions:
                // No verb shortcut in cinatra for these; the generic form
                // takes the same (content type, content) pair as async_post.
                return client.async_request(
                    url,
                    http_method == HttpMethod::kPatch ? cinatra::http_method::PATCH
                                                      : cinatra::http_method::OPTIONS,
                    cinatra::req_context<>{content_type, "", std::move(body)});
            case HttpMethod::kGet:
            default:
                return client.async_get(url);
        }
    });
}

// --- Download ---
//
// cinatra's own async_download is not used: its file plumbing only engages
// when the response carries an Accept-Ranges header or is chunked — a plain
// Content-Length 200 buffers the body and never writes the file (empty file,
// no error), Range responses buffer the whole body in memory anyway, it adds
// a meaningless request "Transfer-Encoding: chunked" header, and it never
// follows redirects (302 → CDN is the norm for downloads). Instead each hop
// is a regular async_request with the body in memory — the same buffering
// model as http.request — and the final 2xx body is committed to disk by
// tmp+rename, so a partial file is never visible under the target name and
// a failed download never disturbs a previous one there.

// scheme://authority[path]... — the authority (host[:port]); "" when the URL
// has no scheme. Redirect hops compare authorities to decide whether custom
// headers may follow to the next hop.
static std::string url_authority(const std::string& url) {
    size_t auth = url.find("://");
    if (auth == std::string::npos) return "";
    auth += 3;
    size_t end = url.find_first_of("/?#", auth);
    return (end == std::string::npos) ? url.substr(auth) : url.substr(auth, end - auth);
}

// Resolves a redirect Location against the URL it came from: absolute
// http(s) URLs pass through; "//host/path" inherits the scheme; "/path"
// re-anchors on the current authority; anything else is resolved against
// the current path's directory. Other schemes (ftp:// …) and unusable
// locations resolve to "".
static std::string resolve_location(const std::string& url, const std::string& location) {
    if (location.empty()) return "";
    auto scheme_end = location.find("://");
    if (scheme_end != std::string::npos) {
        std::string_view scheme(location.data(), scheme_end);
        if (scheme == "http" || scheme == "https") return location;
        return "";
    }

    size_t auth = url.find("://");
    if (auth == std::string::npos) return "";
    std::string scheme = url.substr(0, auth);
    auth += 3;
    size_t path_start = url.find_first_of("/?#", auth);
    std::string authority = (path_start == std::string::npos)
                                ? url.substr(auth)
                                : url.substr(auth, path_start - auth);

    if (location.starts_with("//")) return scheme + ":" + location;
    if (location.starts_with('/')) return scheme + "://" + authority + location;

    // path-relative: replace the last segment of the current path
    std::string base = (path_start == std::string::npos) ? "/" : url.substr(path_start);
    size_t cut = base.find_first_of("?#");
    std::string base_path = (cut == std::string::npos) ? base : base.substr(0, cut);
    size_t slash = base_path.rfind('/');
    std::string dir = (slash == std::string::npos) ? "" : base_path.substr(0, slash + 1);
    return scheme + "://" + authority + dir + location;
}

// http.download flow — walks the redirect chain (a fresh client per hop: a
// keep-alive connection to hop N's host must not carry hop N+1's request),
// then commits the final 2xx body to `path` via tmp+rename. Any failure
// leaves an already-existing `path` untouched and no .tmp behind; Lua is
// resumed exactly once with (status, path|nil, err|nil).
static async_simple::coro::Lazy<void> HttpDownloadFlow(
    std::shared_ptr<HttpLibraryState> state, LuaRuntime::Ptr rt, AsyncHandle handle,
    std::string url, std::string path,
    std::unordered_map<std::string, std::string> headers, ProxyConfig proxy,
    std::chrono::milliseconds timeout) {
    // (status, nil, err) — mirrors http.request's net-error shape.
    auto fail = [&](int64_t status, std::string err) {
        rt->PushResume(handle,
                       {LuaValue{status}, LuaValue{nullptr}, LuaValue{std::move(err)}});
    };

    std::string authority = url_authority(url);
    constexpr int kMaxRedirects = 5;
    for (int hop = 0;; ++hop) {
        auto client = std::make_shared<cinatra::coro_http_client>(state->exec);
        InFlightClient in_flight(state, client);  // Close() can abort this hop
        client->set_req_timeout(timeout);
        apply_proxy(*client, proxy);
        add_headers(*client, headers);

        auto result = co_await client->async_request(url, cinatra::http_method::GET,
                                                     cinatra::req_context<>{})
                           .coAwaitTry();
        if (result.hasError()) {
            fail(0, "internal error");
            co_return;
        }
        auto& resp = result.value();
        if (resp.net_err) {
            fail(0, std::string(resp.net_err.message()));
            co_return;
        }

        // 3xx (except 304 Not Modified, which is not a redirect) with a
        // usable Location → next hop. Fresh client per hop, so
        // get_redirect_uri() can only be this response's Location.
        int status = resp.status;
        if (status >= 300 && status <= 399 && status != 304) {
            std::string next =
                normalize_url(resolve_location(url, client->get_redirect_uri()));
            if (next.empty()) {
                fail(status, "redirect without usable Location");
                co_return;
            }
            if (hop + 1 >= kMaxRedirects) {
                fail(status, "too many redirects");
                co_return;
            }
            // Reaching another origin: drop custom headers (Authorization,
            // Cookie …) instead of leaking them off-host; the proxy stays.
            std::string next_authority = url_authority(next);
            if (!next_authority.empty() && next_authority != authority) {
                headers.clear();
            }
            authority = std::move(next_authority);
            url = std::move(next);
            continue;
        }

        if (status < 200 || status > 299) {
            fail(status, "HTTP status " + std::to_string(status));
            co_return;
        }

        // 2xx — commit atomically: write path.tmp, rename over path. No
        // fsync: rename gives all-or-nothing visibility; crash durability
        // is the same trade as the async file writes.
        std::string tmp = path + ".tmp";
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            f.write(resp.resp_body.data(),
                    static_cast<std::streamsize>(resp.resp_body.size()));
            f.flush();
            if (!f) {
                f.close();
                std::error_code rm_ec;
                std::filesystem::remove(tmp, rm_ec);
                fail(0, "cannot write file '" + tmp + "'");
                co_return;
            }
        }
        std::error_code ec;
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
            std::error_code rm_ec;
            std::filesystem::remove(tmp, rm_ec);
            fail(0, "cannot write file '" + path + "': " + ec.message());
            co_return;
        }
        spdlog::info("http.download saved: url={} path={} bytes={}", url, path,
                     resp.resp_body.size());
        rt->PushResume(handle, {LuaValue{static_cast<int64_t>(status)},
                                LuaValue{std::move(path)}, LuaValue{nullptr}});
        co_return;
    }
}

// http.download({url=, path=, timeout=, headers=, proxy=}) -> status, path, err
static int http_download(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);

    lua_getfield(L, 1, "url");
    size_t url_len = 0;
    const char* url_ptr = lua_isstring(L, -1) ? lua_tolstring(L, -1, &url_len) : nullptr;
    if (!url_ptr) {
        return luaL_error(L, "http.download requires a string 'url'");
    }
    std::string url_str = normalize_url(std::string(url_ptr, url_len));
    lua_pop(L, 1);

    lua_getfield(L, 1, "path");
    size_t path_len = 0;
    const char* path_ptr = lua_isstring(L, -1) ? lua_tolstring(L, -1, &path_len) : nullptr;
    if (!path_ptr || path_len == 0) {
        return luaL_error(L, "http.download requires a non-empty string 'path'");
    }
    std::string path_str = std::string(path_ptr, path_len);
    lua_pop(L, 1);

    // timeout (optional, milliseconds; per redirect hop). A file can be tens
    // of MB over slow wifi — default 300s per hop (Guardian.upgradeEngine's
    // download precedent), not http.request's 60s.
    lua_getfield(L, 1, "timeout");
    int64_t timeout_ms = (lua_type(L, -1) == LUA_TNUMBER) ? lua_tointeger(L, -1) : 0;
    lua_pop(L, 1);
    std::chrono::milliseconds timeout =
        timeout_ms > 0 ? std::chrono::milliseconds(timeout_ms)
                       : std::chrono::milliseconds(300000);

    lua_getfield(L, 1, "headers");
    int headers_idx = lua_absindex(L, -1);
    auto headers = parse_headers(L, headers_idx);
    lua_pop(L, 1);

    // proxy (optional, "http://[user:pass@]host[:port]"; port defaults to 8080)
    lua_getfield(L, 1, "proxy");
    ProxyConfig proxy;
    if (const char* proxy_str = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr) {
        proxy = parse_proxy(L, proxy_str);
    }
    lua_pop(L, 1);

    // Parent directory up front, failing fast before the yield — no pending
    // resume handle exists yet, so the failure returns synchronously.
    {
        std::filesystem::path parent = std::filesystem::path(path_str).parent_path();
        if (!parent.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(parent, ec);
            if (ec) {
                lua_pushinteger(L, 0);
                lua_pushnil(L);
                lua_pushfstring(L, "cannot create directory '%s': %s",
                                parent.string().c_str(), ec.message().c_str());
                return 3;
            }
        }
    }

    auto state = g_http_state.Get(L);
    if (!state || state->shutting_down.load() || !state->exec) {
        return luaL_error(L, "http library is shutting down");
    }
    auto rt = LuaRuntime::FromLuaState(L);
    auto handle = rt->PreYield(L);
    auto* exec = state->exec;

    HttpDownloadFlow(std::move(state), rt, handle, std::move(url_str), std::move(path_str),
                     std::move(headers), std::move(proxy), std::move(timeout))
        .via(exec)
        .detach();

    return rt->Yield(L);
}

// --- WebSocket ---
//
// WsConn is shared_ptr-managed so its lifetime extends beyond Lua userdata GC.
// The Lua userdata holds a shared_ptr via uservalue; the coroutine flows below
// capture the shared_ptr in their frames, ensuring the WsConn outlives any
// pending I/O.

static const char* kWsMetatable = "http__ws";

struct WsConn {
    std::shared_ptr<cinatra::coro_http_client> client;
    std::shared_ptr<HttpLibraryState> state;
    LuaRuntime::Ptr rt;
    std::string url;
    ProxyConfig proxy;
    std::atomic<bool> closed{false};

    // Timeout knobs (parsed on the Lua thread in ws_create, read on the io
    // thread). 0 keeps the engine default (30s handshake, 60s idle read).
    std::chrono::milliseconds connect_timeout{0};
    std::chrono::milliseconds idle_timeout{0};

    // Lua callback registry refs (accessed from Lua thread only)
    int on_message_ref = LUA_NOREF;
    int on_close_ref = LUA_NOREF;
    int on_error_ref = LUA_NOREF;

    // Unref all callback refs on the given state (Lua thread only)
    void UnrefCallbacks(lua_State* L) {
        if (on_message_ref != LUA_NOREF) { luaL_unref(L, LUA_REGISTRYINDEX, on_message_ref); on_message_ref = LUA_NOREF; }
        if (on_close_ref != LUA_NOREF) { luaL_unref(L, LUA_REGISTRYINDEX, on_close_ref); on_close_ref = LUA_NOREF; }
        if (on_error_ref != LUA_NOREF) { luaL_unref(L, LUA_REGISTRYINDEX, on_error_ref); on_error_ref = LUA_NOREF; }
    }
};

// The userdata stores a shared_ptr<WsConn> directly.
static std::shared_ptr<WsConn> ws_get_conn(lua_State* L, int idx) {
    auto* ptr = static_cast<std::shared_ptr<WsConn>*>(luaL_testudata(L, idx, kWsMetatable));
    return ptr ? *ptr : nullptr;
}

static WsConn* ws_check(lua_State* L, int idx) {
    auto conn = ws_get_conn(L, idx);
    if (!conn) luaL_error(L, "invalid websocket");
    return conn.get();
}

// Defers dropping a coro_http_client reference: cinatra coroutine frames keep
// touching the client while they unwind after the completion callback returns
// (timer_guard destructors call timer_.cancel()), and coroutines aborted by
// close() resume on later io iterations. Releasing the last reference on the
// current stack corrupts the heap; posting the release lets every frame finish
// first.
static void defer_client_release(coro_io::ExecutorWrapper<>& exec,
                                 std::shared_ptr<cinatra::coro_http_client> client) {
    asio::post(exec.context(), [client = std::move(client)]() {});
}

// --- Coroutine flows ---
//
// Every ws Lua method yields, then drives a Lazy<void> flow on the io
// executor (`.via(exec).detach()`); the flow co_awaits cinatra client
// coroutines and resumes the Lua coroutine exactly once via PushResume.

// Resumes a yielded Lua coroutine with (ok, err); an empty err pushes nil.
static void WsResume(LuaRuntime::Ptr rt, AsyncHandle handle, bool ok,
                     std::string err = {}) {
    if (err.empty()) {
        rt->PushResume(handle, {LuaValue{ok}, LuaValue{nullptr}});
    } else {
        rt->PushResume(handle, {LuaValue{ok}, LuaValue{std::move(err)}});
    }
}

// Best-effort close-frame write (gc path). The frame holds the last client
// reference for the duration of the write — the write coroutine keeps only a
// raw `this` into the client.
static async_simple::coro::Lazy<void> WsCloseFrameFlow(
    std::shared_ptr<cinatra::coro_http_client> client, std::string reason) {
    co_await client->write_websocket_close(std::move(reason)).coAwaitTry();
}

// Unref callbacks on a specific lua_State.
// Called from the Lua event loop thread when the shared_ptr ref count drops.
static int ws_gc(lua_State* L) {
    auto* slot = static_cast<std::shared_ptr<WsConn>*>(luaL_testudata(L, 1, kWsMetatable));
    if (slot && *slot) {
        auto& conn = *slot;
        conn->UnrefCallbacks(L);
        auto client = std::move(conn->client);
        if (client && !conn->closed.exchange(true)) {
            auto state = conn->state;
            if (state && !state->shutting_down.load() && state->exec) {
                WsCloseFrameFlow(std::move(client), "gc").via(state->exec).detach();
            }
        }
        slot->reset();  // release shared_ptr (WsConn lives on if async callbacks still hold refs)
    }
    return 0;
}

// Optional integer field (table at `tbl`) in milliseconds; absent, non-number
// or <= 0 → 0, meaning "keep the engine default".
static std::chrono::milliseconds opt_timeout_ms(lua_State* L, int tbl, const char* field) {
    lua_getfield(L, tbl, field);
    lua_Integer v = (lua_type(L, -1) == LUA_TNUMBER) ? lua_tointeger(L, -1) : 0;
    lua_pop(L, 1);
    return std::chrono::milliseconds(v > 0 ? v : 0);
}

// http.ws_create(url [, options]) -> ws
// options.proxy: "http://[user:pass@]host[:port]" — route the websocket through a proxy.
// options.connect_timeout: handshake timeout in ms (0/absent → engine default 30s).
// options.idle_timeout: max silent time between inbound messages in ms (0/absent → default 60s).
static int ws_create(lua_State* L) {
    size_t url_len = 0;
    const char* url = luaL_checklstring(L, 1, &url_len);
    ProxyConfig proxy;
    std::chrono::milliseconds connect_timeout{0};
    std::chrono::milliseconds idle_timeout{0};
    if (!lua_isnoneornil(L, 2)) {
        luaL_checktype(L, 2, LUA_TTABLE);
        lua_getfield(L, 2, "proxy");
        if (const char* proxy_str = lua_isstring(L, -1) ? lua_tostring(L, -1) : nullptr) {
            proxy = parse_proxy(L, proxy_str);
        }
        lua_pop(L, 1);
        connect_timeout = opt_timeout_ms(L, 2, "connect_timeout");
        idle_timeout = opt_timeout_ms(L, 2, "idle_timeout");
    }
    auto state = g_http_state.Get(L);
    if (!state || state->shutting_down.load() || !state->exec) {
        return luaL_error(L, "http library is shutting down");
    }
    auto rt = LuaRuntime::FromLuaState(L);

    auto* slot = static_cast<std::shared_ptr<WsConn>*>(lua_newuserdatauv(L, sizeof(std::shared_ptr<WsConn>), 0));
    auto conn = std::make_shared<WsConn>();
    conn->state = std::move(state);
    conn->rt = rt;
    conn->url = normalize_url(std::string(url, url_len));
    conn->proxy = std::move(proxy);
    conn->connect_timeout = connect_timeout;
    conn->idle_timeout = idle_timeout;
    new (slot) std::shared_ptr<WsConn>(std::move(conn));
    luaL_setmetatable(L, kWsMetatable);

    return 1;
}

// ws.onmessage = fn / ws.onclose = fn / ws.onerror = fn
static int ws_newindex(lua_State* L) {
    auto* conn = ws_check(L, 1);
    const char* key = luaL_checkstring(L, 2);
    luaL_checktype(L, 3, LUA_TFUNCTION);

    int* slot = nullptr;
    if (strcmp(key, "onmessage") == 0) slot = &conn->on_message_ref;
    else if (strcmp(key, "onclose") == 0) slot = &conn->on_close_ref;
    else if (strcmp(key, "onerror") == 0) slot = &conn->on_error_ref;
    else luaL_error(L, "ws has no writable property '%s'", key);

    lua_pushvalue(L, 3);
    int old = *slot;
    *slot = luaL_ref(L, LUA_REGISTRYINDEX);
    if (old != LUA_NOREF) luaL_unref(L, LUA_REGISTRYINDEX, old);
    return 0;
}

// ws.onmessage (read back)
static int ws_index(lua_State* L) {
    auto* conn = ws_check(L, 1);
    const char* key = lua_tostring(L, 2);

    if (key) {
        int ref = LUA_NOREF;
        if (strcmp(key, "onmessage") == 0) ref = conn->on_message_ref;
        else if (strcmp(key, "onclose") == 0) ref = conn->on_close_ref;
        else if (strcmp(key, "onerror") == 0) ref = conn->on_error_ref;

        if (ref != LUA_NOREF) {
            lua_geti(L, LUA_REGISTRYINDEX, ref);
            return 1;
        }
    }

    // Fall through to method table
    luaL_getmetatable(L, kWsMetatable);
    lua_getfield(L, -1, "__methods");
    lua_pushvalue(L, 2);
    lua_gettable(L, -2);
    return 1;
}

// --- ws flows ---

// Callbacks are for a live run: once the library is closing — the run is over
// and Close() has aborted the connection — a flow reports nothing back into Lua.
static bool WsDispatchAllowed(const WsConn& conn) {
    return conn.state && !conn.state->shutting_down.load();
}

// Background read pump. Dispatches onmessage/onclose/onerror until the
// connection drops or Lua closes it. The frame holds `conn`, which keeps the
// client alive for exactly as long as a read is pending.
static async_simple::coro::Lazy<void> WsReadLoop(std::shared_ptr<WsConn> conn) {
    auto* exec = conn->state->exec;
    auto& rt = conn->rt;
    InFlightClient in_flight(conn->state, conn->client);  // Close() can abort the pending read
    spdlog::debug("http.ws read loop started: url={}", conn->url);
    while (!conn->closed.load()) {
        auto result = co_await conn->client->read_websocket().coAwaitTry();

        if (conn->closed.load()) {
            // Dropped by ws:close()/gc; the closer owns the client's teardown.
            // Hand off a reference (not the member) — a close flow racing us
            // still needs conn->client for its close-frame write.
            spdlog::debug("http.ws read loop stopped: closed by ws:close()/gc, url={}", conn->url);
            defer_client_release(*exec, conn->client);
            break;
        }

        auto& resp = result.value();
        if (result.hasError() || resp.net_err || resp.eof || resp.status != 200) {
            conn->closed.store(true);
            defer_client_release(*exec, std::move(conn->client));
            std::string err_msg = "connection closed";
            if (result.hasError()) {
                err_msg = "read failed";
            } else if (resp.net_err) {
                err_msg = std::string(resp.net_err.message());
            }
            spdlog::warn("http.ws read loop ended: url={} reason={} eof={} status={}",
                         conn->url, err_msg, resp.eof, resp.status);
            if (WsDispatchAllowed(*conn)) {
                if (conn->on_error_ref != LUA_NOREF) {
                    rt->CallLuaFunction(conn->on_error_ref, {std::move(err_msg)});
                } else if (conn->on_close_ref != LUA_NOREF) {
                    rt->CallLuaFunction(conn->on_close_ref, {});
                }
            }
            break;
        }

        // debug: carries a payload preview — debug builds only (release keeps
        // info-level lifecycle logs without message contents).
        spdlog::debug("http.ws recv: url={} bytes={} body={:.64}{}", conn->url,
                      resp.resp_body.size(), resp.resp_body,
                      conn->on_message_ref == LUA_NOREF ? " (no onmessage handler, dropped)" : "");
        if (conn->on_message_ref != LUA_NOREF && WsDispatchAllowed(*conn)) {
            rt->CallLuaFunction(conn->on_message_ref, {std::string(resp.resp_body)});
        }
    }
}

// ws:connect flow — performs the handshake, then spawns the read pump.
static async_simple::coro::Lazy<void> WsConnectFlow(std::shared_ptr<WsConn> conn,
                                                    LuaRuntime::Ptr rt, AsyncHandle handle) {
    auto* exec = conn->state->exec;
    auto client = std::make_shared<cinatra::coro_http_client>(exec);
    conn->client = client;
    InFlightClient in_flight(conn->state, client);  // Close() can abort the handshake
    apply_proxy(*client, conn->proxy);
    spdlog::debug("http.ws connect: url={} proxy={} connect_timeout={}ms idle_timeout={}ms",
                  conn->url, conn->proxy.host, conn->connect_timeout.count(),
                  conn->idle_timeout.count());

    // cinatra serializes every timer_guard onto the client's single timer, so
    // the handshake's inner "request timer" (60s default) silently overrides
    // the outer connect timer. Pin both to connect_timeout to bound the whole
    // handshake (TCP connect + upgrade); 0 keeps the engine defaults (30s/60s).
    if (conn->connect_timeout > std::chrono::milliseconds::zero()) {
        client->set_conn_timeout(conn->connect_timeout);
        client->set_req_timeout(conn->connect_timeout);
    }

    auto result = co_await client->connect(conn->url).coAwaitTry();

    if (conn->closed.load()) {
        // Aborted by ws:close()/gc while the handshake was in flight; the
        // closer already resumed Lua. Hand off a reference — a racing close
        // flow still needs conn->client.
        spdlog::debug("http.ws connect aborted by close during handshake: url={}", conn->url);
        defer_client_release(*exec, conn->client);
        co_return;
    }
    if (result.hasError() || result.value().net_err) {
        conn->closed.store(true);
        defer_client_release(*exec, std::move(conn->client));
        // Normalize the timeout error: errc::timed_out's message ("Connection
        // timed out") doesn't contain "timeout", which scripts match on.
        std::string msg = "connect failed";
        if (!result.hasError() && result.value().net_err == std::errc::timed_out) {
            msg = "connect timeout";
        } else if (!result.hasError()) {
            msg = std::string(result.value().net_err.message());
        }
        spdlog::warn("http.ws connect failed: url={} err={}", conn->url, msg);
        if (conn->on_error_ref != LUA_NOREF && WsDispatchAllowed(*conn)) {
            rt->CallLuaFunction(conn->on_error_ref, {msg});
        }
        WsResume(rt, handle, false, std::move(msg));
        co_return;
    }
    spdlog::info("http.ws connected: url={}", conn->url);

    // Re-pin the read pump's idle bound after the handshake (cinatra re-arms
    // the same timer per read_websocket call). Restore the 60s engine default
    // when the handshake shortened req_timeout and no idle_timeout was given.
    if (conn->idle_timeout > std::chrono::milliseconds::zero()) {
        client->set_req_timeout(conn->idle_timeout);
    } else if (conn->connect_timeout > std::chrono::milliseconds::zero()) {
        client->set_req_timeout(std::chrono::seconds(60));
    }

    WsReadLoop(conn).via(exec).detach();

    WsResume(rt, handle, true);
}

// ws:send flow.
static async_simple::coro::Lazy<void> WsSendFlow(std::shared_ptr<WsConn> conn, LuaRuntime::Ptr rt,
                                                 AsyncHandle handle, std::string msg,
                                                 cinatra::opcode op) {
    if (!conn->client || conn->closed.load()) {
        auto reason = conn->client ? "closed" : "not connected";
        spdlog::debug("http.ws send rejected: url={} bytes={} reason={}",
                      conn->url, msg.size(), reason);
        WsResume(rt, handle, false, reason);
        co_return;
    }
    // The frame holds a client reference for the duration of the write.
    auto client = conn->client;
    InFlightClient in_flight(conn->state, client);  // Close() can abort the write
    auto result = co_await client->write_websocket(msg, op).coAwaitTry();
    bool ok = !result.hasError() && !result.value().net_err;
    if (!ok) {
        spdlog::warn("http.ws send failed: url={} bytes={} err={}", conn->url, msg.size(),
                     result.hasError() ? "write coroutine failed"
                                       : result.value().net_err.message());
    }
    WsResume(rt, handle, ok, ok ? std::string{} : std::string{"send failed"});
}

// ws:close flow — writes the close frame, then resumes.
static async_simple::coro::Lazy<void> WsCloseFlow(std::shared_ptr<WsConn> conn, LuaRuntime::Ptr rt,
                                                  AsyncHandle handle) {
    if (conn->client) {
        // The frame holds `conn`, keeping the client alive for the write.
        spdlog::debug("http.ws close: url={}", conn->url);
        InFlightClient in_flight(conn->state, conn->client);  // Close() can abort the write
        auto result = co_await conn->client->write_websocket_close("bye").coAwaitTry();
        if (result.hasError() || result.value().net_err) {
            spdlog::warn("http.ws close frame write failed: url={} err={}", conn->url,
                         result.hasError() ? "write coroutine failed"
                                           : result.value().net_err.message());
        }
    }
    WsResume(rt, handle, true);
}

// --- ws Lua entry points ---

// ws:connect() -> ok, err  (yields until handshake done)
static int ws_connect_method(lua_State* L) {
    auto* conn = ws_check(L, 1);
    if (conn->closed.load()) {
        lua_pushboolean(L, 0);
        lua_pushstring(L, "closed");
        return 2;
    }
    if (!conn->state || conn->state->shutting_down.load() || !conn->state->exec) {
        lua_pushboolean(L, 0);
        lua_pushstring(L, "http library is shutting down");
        return 2;
    }

    auto rt = LuaRuntime::FromLuaState(L);
    auto handle = rt->PreYield(L);
    WsConnectFlow(ws_get_conn(L, 1), rt, handle).via(conn->state->exec).detach();

    return rt->Yield(L);
}

// ws:send(msg [, "binary"]) -> true, err
static int ws_send(lua_State* L) {
    auto* conn = ws_check(L, 1);
    if (conn->closed.load()) {
        lua_pushboolean(L, 0);
        lua_pushstring(L, "closed");
        return 2;
    }
    if (!conn->state || conn->state->shutting_down.load() || !conn->state->exec) {
        lua_pushboolean(L, 0);
        lua_pushstring(L, "http library is shutting down");
        return 2;
    }
    size_t len;
    const char* msg = luaL_checklstring(L, 2, &len);
    const char* mode = lua_isstring(L, 3) ? lua_tostring(L, 3) : "text";
    auto op = (mode && mode[0] == 'b') ? cinatra::opcode::binary : cinatra::opcode::text;

    auto rt = LuaRuntime::FromLuaState(L);
    auto handle = rt->PreYield(L);
    WsSendFlow(ws_get_conn(L, 1), rt, handle, std::string(msg, len), op)
        .via(conn->state->exec)
        .detach();

    return rt->Yield(L);
}

// ws:close() -> ok, err
static int ws_close(lua_State* L) {
    auto* conn = ws_check(L, 1);
    if (conn->closed.exchange(true)) {
        lua_pushboolean(L, 1);
        return 1;
    }
    if (!conn->state || conn->state->shutting_down.load() || !conn->state->exec) {
        lua_pushboolean(L, 1);
        return 1;
    }

    auto rt = LuaRuntime::FromLuaState(L);
    auto handle = rt->PreYield(L);
    WsCloseFlow(ws_get_conn(L, 1), rt, handle).via(conn->state->exec).detach();

    return rt->Yield(L);
}

static const luaL_Reg ws_methods[] = {
    {"connect", ws_connect_method},
    {"send", ws_send},
    {"close", ws_close},
    {nullptr, nullptr}
};

}  // namespace

// --- HttpLibrary ---

HttpLibrary::HttpLibrary(coro_io::ExecutorWrapper<>& exec) : exec_(exec) {}

HttpLibrary::~HttpLibrary() {
    Close(nullptr);
}

void HttpLibrary::Open(lua_State* L) {
    // Register ws metatable (idempotent)
    if (luaL_newmetatable(L, kWsMetatable)) {
        lua_pushcfunction(L, ws_gc);
        lua_setfield(L, -2, "__gc");
        lua_pushcfunction(L, ws_newindex);
        lua_setfield(L, -2, "__newindex");
        lua_pushcfunction(L, ws_index);
        lua_setfield(L, -2, "__index");
        luaL_newlib(L, ws_methods);
        lua_setfield(L, -2, "__methods");
    }
    lua_pop(L, 1);

    // Create http table
    lua_newtable(L);
    luaL_Reg funcs[] = {
        {"request", http_request},
        {"download", http_download},
        {"ws_create", ws_create},
        {nullptr, nullptr}
    };
    auto state = std::make_shared<HttpLibraryState>();
    state->exec = &exec_;
    g_http_state.Set(L, std::move(state));
    luaL_setfuncs(L, funcs, 0);
}

void HttpLibrary::Close(lua_State* L) {
    if (!L) return;
    auto state = g_http_state.Get(L);
    if (!state || state->shutting_down.exchange(true)) return;
    // The run is over: whatever is still in flight (a request interrupted
    // mid-body, a download cut short, a websocket left open) would otherwise
    // park on the io_context for good once the engine stops it — and its
    // frame owns the socket. Abort it here; the engine then drains the
    // io_context so the aborted flows unwind (see HttpLibraryState).
    state->AbortInFlight();
}

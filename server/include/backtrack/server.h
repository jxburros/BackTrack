// Shared HTTP layer for the BackTrack apps: Song Deck's bridge conventions
// (packages/ai/src/contracts.ts in Song Deck) implemented once, in the same
// shape as Song Deck's own Python bridges (bridges/songdeck_bridge/server.py).
//
// - JSON in and out; errors are {"error": "..."} with 400/401/403/404/409/413/503.
// - Bound to 127.0.0.1 by default. DNS-rebinding protection: without an API
//   key, requests whose Host is not one of this machine's names or addresses
//   (loopback names, the bound address, the host name, the interfaces'
//   addresses, --allow-host) get 403, wherever it is bound. With a key and a
//   non-loopback bind, any Host is accepted (the key protects it).
// - Optional bearer token, checked in constant time, on everything except
//   GET /health and the page's files (GET / and the files beside it).
// - CORS only for the Song Deck origins (or --allow-origin), plus the page's
//   own origin when its Host is one of the names above.
// - Long jobs run one at a time, first come first served, with a small
//   queue (409 beyond it, answered before the body is read); they stop when
//   the client disconnects or on POST /cancel, and report progress in
//   GET /health.
#pragma once

#include "backtrack/common.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace backtrack::http {

using Json = nlohmann::json;

struct HttpError : std::runtime_error {
    int status;
    HttpError(int s, const std::string & message) : std::runtime_error(message), status(s) {}
};

// Song Deck's studio dev server (5173, Vite's default port) and local server (7788).
std::vector<std::string> default_cors_origins();

// One file of the page (ui/ in the repository), served at GET /<path>.
struct PageFile {
    std::string path;                          // "index.html", "fonts/vt323-400.woff2"
    std::string type;                          // Content-Type
    std::string body;
};

struct ServerOptions {
    std::string host = "127.0.0.1";
    int port = 0;
    std::string token;                         // empty: no auth
    std::vector<std::string> cors_origins = default_cors_origins();  // "*" allows any
    std::vector<std::string> allow_hosts;      // extra Host names accepted without a key
    size_t max_body_bytes = size_t(512) << 20;
    int max_queue = 4;                         // jobs waiting behind the running one
    std::string name;                          // "BackTrack Surveil"
    std::string app;                           // "surveil"
    std::string role;                          // Song Deck bridge role: "transcription"
    std::string version;
    std::vector<PageFile> page;                // index.html is also served at GET /
    // The page's look (design/AGENT-SPEC.md): data-theme="xerox-riot" and data-app="" on
    // index.html's <html> tag are replaced with these, so the page opens in the app's theme.
    std::string theme;                         // "wiretap"
    bool quiet = false;                        // no per-request log lines
    bool watch_stdin = false;                  // stop when standard input closes (--watch-stdin)
    std::function<void(int port)> on_listening; // called once the port is bound, before serving
};

struct JobContext {
    std::string id;
    Progress progress;                         // reports into /health, cancels on disconnect or /cancel
};

class BridgeServer {
public:
    explicit BridgeServer(ServerOptions options);
    ~BridgeServer();

    // A quick GET endpoint.
    void get(const std::string & path, std::function<Json()> handler);

    // A long-running POST endpoint. prepare() validates the request body and
    // throws BadInput/NotFound/HttpError before the job is queued; the work
    // function it returns runs in the job slot. prepare() may move large
    // fields out of the body (take_string): the request body and its JSON are
    // freed once prepare() returns, so only what the work function holds
    // stays in memory while the job waits and runs.
    using Work = std::function<Json(JobContext &)>;
    void job(const std::string & path, std::function<Work(Json & body)> prepare);

    // While loading, /health says "loading" and jobs answer 503.
    void set_loading(bool loading);

    // Blocks until stop() or request_stop(); false if the port cannot be bound.
    bool listen();
    void stop();                               // not from a signal handler: use request_stop()
    int bound_port() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Stopping from a signal handler or another thread: request_stop() only
// sets a flag (async-signal-safe); a running listen() notices it within
// 50 ms and stops the server from its own thread. install_stop_signals()
// routes SIGINT and SIGTERM to request_stop().
void request_stop() noexcept;
bool stop_requested() noexcept;
void install_stop_signals();

// Helpers for prepare() functions: typed access to optional request fields,
// with 400s that name the field.
const Json * field(const Json & body, const char * name);       // nullptr when absent or null
std::string req_string(const Json & body, const char * name, bool required = false, const std::string & fallback = "");
// The same, moving the string out of the body (no copy of a large field).
std::string take_string(Json & body, const char * name, bool required = false, const std::string & fallback = "");
bool req_bool(const Json & body, const char * name, bool fallback = false);
double req_number(const Json & body, const char * name, double fallback);

} // namespace backtrack::http

#include "backtrack/server.h"

#include "httplib.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <thread>

#ifndef _WIN32
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace backtrack::http {

std::vector<std::string> default_cors_origins() {
    return {"http://localhost:5173", "http://127.0.0.1:5173", "http://localhost:7788", "http://127.0.0.1:7788"};
}

namespace {

using Clock = std::chrono::steady_clock;

void replace_first(std::string & s, const std::string & from, const std::string & to) {
    size_t at = s.find(from);
    if (at != std::string::npos) s.replace(at, from.size(), to);
}

std::string lower(std::string s) {
    for (char & c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string strip_slash(std::string s) {
    while (!s.empty() && s.back() == '/') s.pop_back();
    return lower(s);
}

// Host header to bare host name: "127.0.0.1:8826" -> "127.0.0.1", "[::1]:8826" -> "::1".
std::string host_name(const std::string & header) {
    if (!header.empty() && header[0] == '[') {
        size_t end = header.find(']');
        return lower(header.substr(1, end == std::string::npos ? std::string::npos : end - 1));
    }
    size_t colon = header.find(':');
    return lower(header.substr(0, colon));
}

bool is_loopback(const std::string & host) {
    std::string h = lower(host);
    return h == "127.0.0.1" || h == "localhost" || h == "::1" || h.rfind("127.", 0) == 0;
}

bool is_wildcard(const std::string & host) {
    return host.empty() || host == "0.0.0.0" || host == "::" || host == "*";
}

std::string address_text(const sockaddr * sa) {
    char buf[INET6_ADDRSTRLEN] = {0};
    if (sa->sa_family == AF_INET) {
        if (!inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in *>(sa)->sin_addr, buf, sizeof buf)) return "";
    } else if (sa->sa_family == AF_INET6) {
        if (!inet_ntop(AF_INET6, &reinterpret_cast<const sockaddr_in6 *>(sa)->sin6_addr, buf, sizeof buf)) return "";
    } else {
        return "";
    }
    return lower(buf);
}

// The Host names this machine answers to: loopback names, the bound address,
// the host name (and name.local), and the addresses of its interfaces (or,
// on Windows, those the host name resolves to). A page reached under any of
// these is this machine's own; anything else may be a DNS-rebinding attack.
std::set<std::string> own_host_names(const std::string & bound) {
    std::set<std::string> names = {"localhost", "127.0.0.1", "::1", "localhost.localdomain"};
    if (!is_wildcard(bound)) names.insert(lower(bound));
    char host[256] = {0};
    if (gethostname(host, sizeof host - 1) == 0 && host[0]) {
        std::string h = lower(host);
        names.insert(h);
        if (h.find('.') == std::string::npos) names.insert(h + ".local");
#ifdef _WIN32
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_UNSPEC;
        if (getaddrinfo(host, nullptr, &hints, &res) == 0) {
            for (addrinfo * a = res; a; a = a->ai_next)
                if (a->ai_addr) names.insert(address_text(a->ai_addr));
            freeaddrinfo(res);
        }
#endif
    }
#ifndef _WIN32
    ifaddrs * list = nullptr;
    if (getifaddrs(&list) == 0) {
        for (ifaddrs * i = list; i; i = i->ifa_next)
            if (i->ifa_addr) names.insert(address_text(i->ifa_addr));
        freeifaddrs(list);
    }
#endif
    names.erase("");
    return names;
}

// Set by request_stop() (signal handlers, the stdin watcher); read by listen().
std::atomic<bool> g_stop_requested{false};
static_assert(std::atomic<bool>::is_always_lock_free, "request_stop() must be async-signal-safe");

extern "C" void on_stop_signal(int) { g_stop_requested.store(true); }

// Blocks until standard input reaches end of file (or fails). Reads the file descriptor or
// handle, not stdin's FILE: a thread blocked in fgetc() holds stdin's lock, and exit() would
// wait for it forever while flushing streams.
void wait_for_stdin_eof() {
    char buf[256];
#ifdef _WIN32
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD got = 0;
    while (in != INVALID_HANDLE_VALUE && in != nullptr && ReadFile(in, buf, sizeof buf, &got, nullptr) && got > 0) {}
#else
    for (;;) {
        ssize_t got = ::read(0, buf, sizeof buf);
        if (got > 0 || (got < 0 && errno == EINTR)) continue;
        return;
    }
#endif
}

bool constant_time_equal(const std::string & a, const std::string & b) {
    unsigned char diff = a.size() == b.size() ? 0 : 1;
    for (size_t i = 0; i < std::max(a.size(), b.size()); i++) {
        unsigned char x = i < a.size() ? uint8_t(a[i]) : 0, y = i < b.size() ? uint8_t(b[i]) : 0;
        diff |= x ^ y;
    }
    return diff == 0;
}

std::string random_id() {
    static std::mt19937_64 rng{std::random_device{}()};
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    char buf[17];
    std::snprintf(buf, sizeof buf, "%012llx", static_cast<unsigned long long>(rng() & 0xffffffffffffULL));
    return buf;
}

bool valid_job_id(const std::string & id) {
    if (id.empty() || id.size() > 64) return false;
    return std::all_of(id.begin(), id.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.'; });
}

// Json::dump() grows its string by doubling, which for a large response (Explode's stems
// as base64: a gigabyte for ten minutes of float32) briefly needs up to twice the text.
// Counting the characters first and writing into a string reserved to that size keeps the
// peak at the JSON plus one copy of its text.
struct CountingOutput : nlohmann::detail::output_adapter_protocol<char> {
    size_t n = 0;
    void write_character(char) override { n++; }
    void write_characters(const char *, std::size_t length) override { n += length; }
};

std::string dump_reserved(const Json & body) {
    auto counter = std::make_shared<CountingOutput>();
    nlohmann::detail::serializer<Json>(counter, ' ').dump(body, false, false, 0);
    std::string text;
    text.reserve(counter->n);
    nlohmann::detail::serializer<Json>(nlohmann::detail::output_adapter<char>(text), ' ').dump(body, false, false, 0);
    return text;
}

// The JSON is freed once its text is written (a large response is not held twice).
void send_json(httplib::Response & res, int status, Json && body) {
    res.status = status;
    std::string text = dump_reserved(body);
    Json().swap(body);
    res.set_content(std::move(text), "application/json");
}

void send_error(httplib::Response & res, int status, const std::string & message) {
    send_json(res, status, Json{{"error", message}});
}

} // namespace

struct Job {
    std::string id, path;
    std::string state = "queued";              // queued | running
    std::string stage;
    double fraction = 0;
    Clock::time_point created = Clock::now();
    std::atomic<bool> cancelled{false};
    std::string reason;
};

struct BridgeServer::Impl {
    ServerOptions opt;
    httplib::Server svr;
    Clock::time_point started = Clock::now();
    std::mutex mu;
    std::condition_variable cv;
    std::map<std::string, std::shared_ptr<Job>> jobs;   // running and waiting
    std::deque<std::shared_ptr<Job>> waiting;           // first come, first served
    int running = 0;
    long completed = 0, failed = 0, cancelled = 0, rejected = 0;
    std::atomic<bool> loading{false};
    std::atomic<bool> stopping{false};
    std::vector<std::string> origins;
    std::set<std::string> own_names;                    // Host names that are this machine (own_host_names)
    std::map<std::string, std::string> page_types;   // "/path" -> Content-Type
    int port = 0;

    // Host is one of this machine's names or an --allow-host name.
    bool known_host(const std::string & header) const {
        std::string name = host_name(header);
        if (own_names.count(name)) return true;
        for (const std::string & h : opt.allow_hosts)
            if (lower(h) == name) return true;
        return false;
    }

    bool host_allowed(const std::string & header) const {
        if (known_host(header)) return true;
        // Bound to a public interface with a key: the key protects it, whatever the name.
        return !opt.token.empty() && !is_loopback(opt.host);
    }

    bool origin_allowed(const std::string & origin, const httplib::Request & req) const {
        std::string o = strip_slash(origin);
        for (const std::string & a : origins)
            if (a == "*" || a == o) return true;
        // The page this binary serves calls its own API from its own origin, but only under one
        // of this machine's names: with the Host check relaxed (a key, a public bind), any Host
        // gets here, and its "own" origin would be the attacker's.
        std::string host = req.get_header_value("Host");
        if (host.empty() || !known_host(host)) return false;
        return o == "http://" + lower(host) || o == "https://" + lower(host);
    }

    bool authorized(const httplib::Request & req) const {
        if (opt.token.empty()) return true;
        std::string auth = req.get_header_value("Authorization");
        const std::string prefix = "Bearer ";
        if (auth.size() <= prefix.size() || lower(auth.substr(0, prefix.size())) != "bearer ") return false;
        return constant_time_equal(auth.substr(prefix.size()), opt.token);
    }

    // Running plus waiting jobs have filled the slot and the queue (with mu held).
    bool full() const { return jobs.size() >= size_t(1) + size_t(std::max(0, opt.max_queue)); }

    std::string busy_message() const {
        return "busy: " + std::to_string(running) + " job running, " + std::to_string(waiting.size()) + " queued (queue limit " +
               std::to_string(opt.max_queue) + "); retry later";
    }

    Json health() {
        std::lock_guard<std::mutex> lock(mu);
        Json active = Json::array();
        auto now = Clock::now();
        for (auto & [id, j] : jobs) {
            active.push_back({{"id", j->id}, {"path", j->path}, {"state", j->state}, {"stage", j->stage},
                              {"progress", std::round(j->fraction * 1000) / 1000},
                              {"seconds", std::round(std::chrono::duration<double>(now - j->created).count() * 100) / 100}});
        }
        std::string status = stopping ? "shutting-down" : loading ? "loading" : "ok";
        return {{"status", status},
                {"name", opt.name},
                {"app", opt.app},
                {"version", opt.version},
                {"role", opt.role},
                {"uptime_seconds", std::round(std::chrono::duration<double>(now - started).count() * 10) / 10},
                {"auth_required", !opt.token.empty()},
                {"jobs", {{"running", running}, {"queued", waiting.size()}, {"max_jobs", 1}, {"max_queue", opt.max_queue},
                          {"completed", completed}, {"failed", failed}, {"cancelled", cancelled}, {"rejected", rejected}}},
                {"active_jobs", active}};
    }

    int cancel_jobs(const std::string & id, const std::string & reason) {
        std::lock_guard<std::mutex> lock(mu);
        int n = 0;
        for (auto & [jid, j] : jobs) {
            if (!id.empty() && jid != id) continue;
            if (!j->cancelled.exchange(true)) {
                j->reason = reason;
                n++;
            }
        }
        cv.notify_all();
        return n;
    }
};

BridgeServer::BridgeServer(ServerOptions options) : impl_(new Impl()) {
    Impl & s = *impl_;
    s.opt = std::move(options);
    if (s.opt.max_queue < 0) throw BadInput("the queue limit must not be negative");
    s.own_names = own_host_names(lower(s.opt.host));
    for (const std::string & o : s.opt.cors_origins)
        if (!o.empty()) s.origins.push_back(strip_slash(o));

    s.svr.set_payload_max_length(s.opt.max_body_bytes);

    s.svr.set_pre_routing_handler([this](const httplib::Request & req, httplib::Response & res) {
        Impl & s = *impl_;
        if (!s.host_allowed(req.get_header_value("Host"))) {
            send_error(res, 403, "Host header not allowed (DNS-rebinding protection); start with --allow-host <name> if you use "
                                 "another host name, or with --api-key");
            return httplib::Server::HandlerResponse::Handled;
        }
        std::string origin = req.get_header_value("Origin");
        if (!origin.empty()) {
            if (!s.origin_allowed(origin, req)) {
                send_error(res, 403, "origin " + origin + " is not allowed; start with --allow-origin " + origin + " to permit it");
                return httplib::Server::HandlerResponse::Handled;
            }
            res.set_header("Access-Control-Allow-Origin", origin);
            res.set_header("Vary", "Origin");
            res.set_header("Access-Control-Expose-Headers", "X-Job-Id, X-Cancelled-Jobs, Retry-After");
        }
        if (req.method == "OPTIONS") {
            res.status = 204;
            res.set_header("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
            res.set_header("Access-Control-Allow-Headers", "Authorization, Content-Type, Accept, X-Job-Id");
            res.set_header("Access-Control-Max-Age", "600");
            if (lower(req.get_header_value("Access-Control-Request-Private-Network")) == "true")
                res.set_header("Access-Control-Allow-Private-Network", "true");
            return httplib::Server::HandlerResponse::Handled;
        }
        bool open = (req.method == "GET" || req.method == "HEAD") &&
                    (req.path == "/health" || req.path == "/" || req.path == "/favicon.ico" || s.page_types.count(req.path));
        if (!open && !s.authorized(req)) {
            res.set_header("WWW-Authenticate", "Bearer realm=\"backtrack\"");
            send_error(res, 401, "missing or invalid bearer token (Authorization: Bearer <token>)");
            return httplib::Server::HandlerResponse::Handled;
        }
        res.set_header("Cache-Control", "no-store");
        res.set_header("X-Content-Type-Options", "nosniff");
        return httplib::Server::HandlerResponse::Unhandled;
    });

    s.svr.set_error_handler([](const httplib::Request & req, httplib::Response & res) {
        if (!res.body.empty()) return;
        if (res.status == 404) send_error(res, 404, "unknown endpoint " + req.method + " " + req.path);
        else if (res.status == 413) send_error(res, 413, "the request body is too large (start with a larger --max-body-mb)");
        else send_error(res, res.status, httplib::status_message(res.status));
    });

    s.svr.set_exception_handler([](const httplib::Request &, httplib::Response & res, std::exception_ptr ep) {
        try {
            std::rethrow_exception(ep);
        } catch (const std::exception & e) {
            std::fprintf(stderr, "error: unhandled exception: %s\n", e.what());
        } catch (...) {
        }
        send_error(res, 500, "internal error; see the server log for details");
    });

    s.svr.set_logger([this](const httplib::Request & req, const httplib::Response & res) {
        if (impl_->opt.quiet || (req.path == "/health" && res.status == 200)) return;
        std::fprintf(stderr, "%s \"%s %s\" %d %zu B\n", req.remote_addr.c_str(), req.method.c_str(), req.path.c_str(),
                     res.status, res.body.size());
    });

    s.svr.Get("/health", [this](const httplib::Request &, httplib::Response & res) { send_json(res, 200, impl_->health()); });

    s.svr.Post("/cancel", [this](const httplib::Request & req, httplib::Response & res) {
        std::string id;
        if (!req.body.empty()) {
            Json body = Json::parse(req.body, nullptr, false);
            if (body.is_discarded() || !body.is_object()) return send_error(res, 400, "the request body is not a JSON object");
            if (body.contains("job_id") && body["job_id"].is_string()) id = body["job_id"].get<std::string>();
        }
        int n = impl_->cancel_jobs(id, "cancelled via POST /cancel");
        res.status = 204;
        res.set_header("X-Cancelled-Jobs", std::to_string(n));
    });

    for (PageFile & f : s.opt.page) {
        if (f.path == "index.html") {
            replace_first(f.body, "data-theme=\"xerox-riot\"", "data-theme=\"" + (s.opt.theme.empty() ? "xerox-riot" : s.opt.theme) + "\"");
            replace_first(f.body, "data-app=\"\"", "data-app=\"" + s.opt.app + "\"");
        }
        s.page_types["/" + f.path] = f.type;
    }
    for (const PageFile & f : s.opt.page) {
        auto serve = [&f](const httplib::Request &, httplib::Response & res) {
            if (f.path == "index.html")
                res.set_header("Content-Security-Policy",
                               "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
                               "img-src 'self' data: blob:; media-src 'self' blob:; connect-src 'self'");
            res.set_content(f.body, f.type);
        };
        s.svr.Get("/" + f.path, serve);
        if (f.path == "index.html") s.svr.Get("/", serve);
    }
    s.svr.Get("/favicon.ico", [](const httplib::Request &, httplib::Response & res) { res.status = 204; });
}

BridgeServer::~BridgeServer() { stop(); }

void BridgeServer::get(const std::string & path, std::function<Json()> handler) {
    impl_->svr.Get(path, [handler](const httplib::Request &, httplib::Response & res) {
        try {
            send_json(res, 200, handler());
        } catch (const HttpError & e) {
            send_error(res, e.status, e.what());
        }
    });
}

void BridgeServer::job(const std::string & path, std::function<Work(Json &)> prepare) {
    impl_->svr.Post(path, [this, path, prepare](const httplib::Request & req, httplib::Response & res,
                                                const httplib::ContentReader & content_reader) {
        Impl & s = *impl_;
        // Refusals before the body is read close the connection, so the body is never received.
        auto refuse = [&](int status, const std::string & message) {
            res.set_header("Connection", "close");
            if (status == 409 || status == 503) res.set_header("Retry-After", "5");
            send_error(res, status, message);
        };
        if (s.stopping) return refuse(503, "the server is shutting down");
        if (s.loading) return refuse(503, "the model is still loading");
        {
            std::lock_guard<std::mutex> lock(s.mu);
            if (s.full()) {
                s.rejected++;
                return refuse(409, s.busy_message());
            }
        }
        auto reject = [&](int status, const std::string & message) {
            {
                std::lock_guard<std::mutex> lock(s.mu);
                s.rejected++;
            }
            send_error(res, status, message);
        };

        // The body, parsed, then freed: from here on only what prepare() keeps stays alive.
        Work work;
        {
            Json body;
            {
                std::string text;
                const size_t declared = size_t(std::strtoull(req.get_header_value("Content-Length").c_str(), nullptr, 10));
                text.reserve(std::min(declared, s.opt.max_body_bytes));
                if (!content_reader([&text](const char * data, size_t n) {
                        text.append(data, n);
                        return true;
                    })) {
                    if (res.status != 413) reject(400, "could not read the request body");
                    return;  // 413: httplib answers it (the error handler words it)
                }
                body = Json::parse(text, nullptr, false);
            }
            if (body.is_discarded() || !body.is_object()) return reject(400, "the request body is not a JSON object");
            try {
                work = prepare(body);
            } catch (const HttpError & e) {
                return reject(e.status, e.what());
            } catch (const BadInput & e) {
                return reject(400, e.what());
            } catch (const NotFound & e) {
                return reject(404, e.what());
            }
        }

        auto job = std::make_shared<Job>();
        std::string requested = req.get_header_value("X-Job-Id");
        job->id = valid_job_id(requested) ? requested : random_id();
        job->path = path;
        {
            // Admission and queueing in one step: the queue limit holds however requests interleave.
            std::lock_guard<std::mutex> lock(s.mu);
            if (s.stopping) {
                s.rejected++;
                res.set_header("Retry-After", "5");
                return send_error(res, 503, "the server is shutting down");
            }
            if (s.full()) {
                s.rejected++;
                res.set_header("Retry-After", "5");
                return send_error(res, 409, s.busy_message());
            }
            if (s.jobs.count(job->id)) job->id += "-" + random_id().substr(0, 4);
            s.jobs[job->id] = job;
            s.waiting.push_back(job);
        }
        res.set_header("X-Job-Id", job->id);

        auto gone = [&req, job]() { return job->cancelled.load() || req.is_connection_closed(); };
        auto cancelled_message = [&job]() {
            return "job cancelled (" + (job->reason.empty() ? std::string("client disconnected") : job->reason) + ")";
        };

        // Wait for the slot in arrival order, still noticing cancellation and disconnects
        // (a disconnect has no event: look every 100 ms).
        {
            std::unique_lock<std::mutex> lock(s.mu);
            while (!gone() && !(s.running == 0 && s.waiting.front() == job)) s.cv.wait_for(lock, std::chrono::milliseconds(100));
            s.waiting.erase(std::find(s.waiting.begin(), s.waiting.end(), job));
            if (gone()) {
                s.jobs.erase(job->id);
                s.cancelled++;
                s.cv.notify_all();
                lock.unlock();
                return send_error(res, 409, cancelled_message());
            }
            s.running++;
            job->state = "running";
        }

        JobContext ctx;
        ctx.id = job->id;
        ctx.progress.cancelled = gone;
        ctx.progress.report = [&s, job](const char * stage, double fraction) {
            std::lock_guard<std::mutex> lock(s.mu);
            job->stage = stage;
            job->fraction = std::max(0.0, std::min(1.0, fraction));
        };

        // Frees the slot and counts the outcome in one step.
        auto finish = [&](long Impl::*counter) {
            std::lock_guard<std::mutex> lock(s.mu);
            s.running--;
            (s.*counter)++;
            s.jobs.erase(job->id);
            s.cv.notify_all();
        };
        try {
            Json out = work(ctx);
            work = nullptr;  // what the job held (the audio) goes before the response is built
            finish(&Impl::completed);
            send_json(res, 200, std::move(out));
        } catch (const Cancelled &) {
            finish(&Impl::cancelled);
            send_error(res, 409, cancelled_message());
        } catch (const BadInput & e) {
            finish(&Impl::rejected);
            send_error(res, 400, e.what());
        } catch (const NotFound & e) {
            finish(&Impl::rejected);
            send_error(res, 404, e.what());
        } catch (const HttpError & e) {
            finish(e.status >= 500 ? &Impl::failed : &Impl::rejected);
            send_error(res, e.status, e.what());
        } catch (const std::exception & e) {
            finish(&Impl::failed);
            std::fprintf(stderr, "error: job %s failed: %s\n", job->id.c_str(), e.what());
            send_error(res, 500, std::string("job failed: ") + e.what());
        }
    });
}

void BridgeServer::set_loading(bool loading) { impl_->loading = loading; }

bool BridgeServer::listen() {
    Impl & s = *impl_;
    if (s.opt.port == 0) {
        s.port = s.svr.bind_to_any_port(s.opt.host);
        if (s.port <= 0) return false;
    } else {
        if (!s.svr.bind_to_port(s.opt.host, s.opt.port)) return false;
        s.port = s.opt.port;
    }
    if (s.opt.on_listening) s.opt.on_listening(s.port);
    // The desktop apps hold a pipe to our stdin; when they go, so do we (even if they crash).
    if (s.opt.watch_stdin) std::thread([] { wait_for_stdin_eof(); request_stop(); }).detach();
    // request_stop() only sets a flag; this thread turns it into stop() (a stop() that lands
    // before the accept loop starts closes the socket, and listen_after_bind() returns at once).
    std::atomic<bool> done{false};
    std::thread watcher([this, &done] {
        while (!done.load()) {
            if (stop_requested()) {
                stop();
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    });
    bool ok = stop_requested() || s.svr.listen_after_bind();
    done = true;
    watcher.join();
    return ok || stop_requested();
}

void BridgeServer::stop() {
    if (!impl_) return;
    impl_->stopping = true;
    impl_->cancel_jobs("", "the server is shutting down");
    impl_->svr.stop();
}

int BridgeServer::bound_port() const { return impl_->port; }

const Json * field(const Json & body, const char * name) {
    auto it = body.find(name);
    if (it == body.end() || it->is_null()) return nullptr;
    return &*it;
}

void request_stop() noexcept { g_stop_requested.store(true); }

bool stop_requested() noexcept { return g_stop_requested.load(); }

void install_stop_signals() {
    std::signal(SIGINT, on_stop_signal);
    std::signal(SIGTERM, on_stop_signal);
}

std::string take_string(Json & body, const char * name, bool required, const std::string & fallback) {
    auto it = body.find(name);
    if (it == body.end() || it->is_null()) {
        if (required) throw BadInput(std::string("'") + name + "' is required");
        return fallback;
    }
    if (!it->is_string()) throw BadInput(std::string("'") + name + "' must be a string");
    std::string out = std::move(it->get_ref<std::string &>());
    *it = nullptr;
    return out;
}

std::string req_string(const Json & body, const char * name, bool required, const std::string & fallback) {
    const Json * v = field(body, name);
    if (!v) {
        if (required) throw BadInput(std::string("'") + name + "' is required");
        return fallback;
    }
    if (!v->is_string()) throw BadInput(std::string("'") + name + "' must be a string");
    return v->get<std::string>();
}

bool req_bool(const Json & body, const char * name, bool fallback) {
    const Json * v = field(body, name);
    if (!v) return fallback;
    if (!v->is_boolean()) throw BadInput(std::string("'") + name + "' must be true or false");
    return v->get<bool>();
}

double req_number(const Json & body, const char * name, double fallback) {
    const Json * v = field(body, name);
    if (!v) return fallback;
    if (!v->is_number()) throw BadInput(std::string("'") + name + "' must be a number");
    double d = v->get<double>();
    if (!std::isfinite(d)) throw BadInput(std::string("'") + name + "' must be finite");
    return d;
}

} // namespace backtrack::http

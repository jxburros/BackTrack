// backtrack-explode: the BackTrack stem separator's command line and server.
#include "explode.h"

#include "cli.h"

#include "backtrack/base64.h"
#include "backtrack/server.h"
#include "backtrack/version.h"
#include "backtrack_page.h"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <thread>

namespace fs = std::filesystem;
using backtrack::BadInput;
using backtrack::cli::Args;
using backtrack::cli::to_number;
using nlohmann::json;

namespace {

const char * kUsage = R"(BackTrack Explode - split a song into stems

usage:
  backtrack-explode INPUT [options]            separate a file (WAV, FLAC or MP3)
  backtrack-explode serve [options]            run the HTTP server and page (port 8827)
  backtrack-explode models [--json]            list models
  backtrack-explode --version | --help

separate:
  --stems A,B,...       stems to write (default: the model's, vocals,drums,bass,other).
                        "other" or "instrumental" (on request) holds what the others don't;
                        "instrumental" never holds the vocals (alone it is the mix minus the
                        vocals), and "other" alone is the model's own other stem
  --augment             average two passes (plain, then polarity-flipped and channel-swapped)
  --passes N            1-4 passes, averaged: plain, flip + swap, flip, swap (default 1). The
                        placeholder's masks ignore polarity and channel order, so it computes one
  --format F            pcm16 | pcm24 | float32 (default pcm24). pcm clips stems past full
                        scale (reported); float32 keeps them unclipped
  -o, --output DIR      folder for the stems, DIR/<stem>.wav (default: INPUT's name with -stems);
                        files of the same names are replaced
  --json FILE           also write the bridge response, without the audio ("-" for stdout)

separate and serve:
  --model ID            model id from `models` (default: the first)
  --chunk SECONDS       chunk length, 2-60 (default: the model's, 20)
  --overlap SECONDS     chunk overlap, 0.1 to half the chunk (default: the model's, 1)
  --threads N           chunks separated at once (default: up to 4, one per CPU); each 20 s
                        chunk in flight needs about 200 MB
  --max-seconds S       longest input accepted (default 3600)

serve:
  --host H              bind address (default 127.0.0.1)
  --port N              port (default 8827)
  --api-key KEY         require "Authorization: Bearer KEY" (default: $BACKTRACK_API_KEY)
  --allow-origin URL    CORS origin, repeatable, replaces the Song Deck defaults; "*" = any
  --allow-host NAME     extra Host header name accepted without --api-key (DNS-rebinding
                        protection; this machine's names and addresses are always accepted)
  --max-body-mb N       largest request body (default 512)
  --max-queue N         jobs that may wait behind the running one (default 4)
  --quiet               no per-request log lines
  --watch-stdin         stop when standard input closes (for an app that starts the server)

Stems are 44.1 kHz stereo and sum to the input (as 44.1 kHz stereo; 3-8 channels are folded
down, LFE left out), except when a request leaves stems out ("instrumental" without "vocals",
"other" alone).
)";

std::atomic<bool> g_interrupted{false};

// Only flags: a signal handler may not lock or call into the server (the
// server's own thread notices request_stop() and stops it).
extern "C" void on_signal(int) {
    g_interrupted = true;
    backtrack::http::request_stop();
}

const std::vector<std::string> kFlags = {"--augment", "--quiet", "--help", "--version", "--watch-stdin"};
// Every option that takes a value (`models --json` is a flag there, a file elsewhere); any
// other option is an error.
const std::vector<std::string> kOptions = {"--stems", "--passes", "--format", "--output", "--json", "--chunk", "--overlap",
                                           "--threads", "--max-seconds", "--model", "--host", "--port", "--api-key",
                                           "--allow-origin", "--allow-host", "--max-body-mb", "--max-queue"};

double max_seconds(const Args & a) {
    if (!a.opts.count("--max-seconds")) return backtrack::kDefaultMaxSeconds;
    double v = to_number(a.get("--max-seconds"), "--max-seconds");
    if (!(v > 0) || v > 86400) throw BadInput("--max-seconds must be more than 0 and at most 86400 (24 hours)");
    return v;
}

backtrack::WavFormat parse_format(const std::string & f) {
    if (f == "pcm16" || f == "16") return backtrack::WavFormat::pcm16;
    if (f == "pcm24" || f == "24") return backtrack::WavFormat::pcm24;
    if (f == "float32" || f == "32f" || f == "float") return backtrack::WavFormat::float32;
    throw BadInput("unknown format '" + f + "' (pcm16, pcm24 or float32)");
}

const char * format_name(backtrack::WavFormat f) {
    return f == backtrack::WavFormat::pcm16 ? "pcm16" : f == backtrack::WavFormat::pcm24 ? "pcm24" : "float32";
}

int parse_passes(double v) {
    if (v != std::floor(v) || v < 1 || v > 4) throw BadInput("passes must be a whole number from 1 to 4");
    return int(v);
}

std::vector<std::string> split_list(const std::string & s) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    std::string part;
    while (std::getline(ss, part, ','))
        if (!part.empty()) out.push_back(part);  // plan_stems trims the names
    return out;
}

// --chunk, --overlap and --threads (separate and serve), checked before any audio is read.
double positive_seconds(double v, const char * what) {
    if (!(v > 0)) throw BadInput(std::string(what) + " must be a positive number of seconds");
    return v;
}

void read_chunking(const Args & a, explode::Options & opt) {
    if (a.opts.count("--chunk")) opt.chunk_seconds = positive_seconds(to_number(a.get("--chunk"), "--chunk"), "--chunk");
    if (a.opts.count("--overlap")) opt.overlap_seconds = positive_seconds(to_number(a.get("--overlap"), "--overlap"), "--overlap");
    if (a.opts.count("--threads")) {
        const double t = to_number(a.get("--threads"), "--threads");
        if (t != std::floor(t) || t < 1 || t > explode::kMaxThreads)
            throw BadInput("--threads must be a whole number from 1 to " + std::to_string(explode::kMaxThreads));
        opt.threads = int(t);
    }
}

json model_json(const explode::ModelInfo & m) {
    return {{"id", m.id},           {"name", m.name},       {"stems", m.stems}, {"on_request_stems", m.on_request_stems},
            {"placeholder", m.placeholder}, {"license", m.license}, {"version", m.version}};
}

// The stems past full scale in `format` (pcm clamps them, so they no longer sum to the mix).
std::vector<std::string> clipped_stems(const explode::Summary & r, backtrack::WavFormat format) {
    std::vector<std::string> out;
    for (size_t i = 0; i < r.names.size(); i++)
        if (explode::clips(r.peaks[i], format)) out.push_back(r.names[i]);
    return out;
}

// The bridge response's fields other than the audio. `names` is the stems in the order asked
// for (the `stems` object's keys come out sorted).
json result_meta(const explode::Summary & r, backtrack::WavFormat format) {
    json peaks = json::object();
    for (size_t i = 0; i < r.names.size(); i++) peaks[r.names[i]] = r.peaks[i];
    return {{"model", r.model},
            {"passes", r.passes},
            {"passes_computed", r.passes_computed},
            {"placeholder", r.placeholder},
            {"sample_rate", explode::kSampleRate},
            {"seconds", r.seconds},
            {"chunks", r.chunks},
            {"names", r.names},
            {"peaks", peaks},
            {"mix_peak", r.mix_peak},
            {"clipped", !clipped_stems(r, format).empty()}};
}

backtrack::Progress terminal_progress(int & last) {
    backtrack::Progress progress;
    progress.cancelled = [] { return g_interrupted.load(); };
    if (backtrack::cli::stderr_is_terminal()) progress.report = [&last](const char * stage, double f) {
        int pct = int(f * 100);
        if (pct == last) return;
        last = pct;
        std::fprintf(stderr, "\r%-24s %3d%%", stage, pct);
        std::fflush(stderr);
    };
    return progress;
}

// The stems' files, written as the stems are finished: DIR/<stem>.wav.part, renamed when all
// are complete and removed if anything fails.
struct StemFiles {
    std::vector<fs::path> paths;
    std::vector<std::ofstream> files;
    bool done = false;

    StemFiles(const fs::path & dir, const std::vector<std::string> & names, size_t frames, backtrack::WavFormat format) {
        const std::vector<uint8_t> header = explode::wav_header(frames, format);
        for (const std::string & n : names) {
            paths.push_back(dir / (n + ".wav"));
            files.emplace_back(part(paths.back()), std::ios::binary);
            if (!files.back()) throw BadInput("cannot write " + part(paths.back()).string());
            write(files.size() - 1, header);
        }
    }
    ~StemFiles() {
        if (done) return;
        files.clear();
        std::error_code ec;
        for (const auto & p : paths) fs::remove(part(p), ec);
    }
    static fs::path part(const fs::path & p) { return fs::path(p.string() + ".part"); }
    void write(size_t i, const std::vector<uint8_t> & bytes) {
        files[i].write(reinterpret_cast<const char *>(bytes.data()), std::streamsize(bytes.size()));
        if (!files[i]) throw BadInput("cannot write " + part(paths[i]).string());
    }
    void finish() {
        for (size_t i = 0; i < files.size(); i++) {
            files[i].close();
            if (!files[i]) throw BadInput("cannot write " + part(paths[i]).string());
        }
        for (const auto & p : paths) {
            std::error_code ec;
            fs::rename(part(p), p, ec);
            if (ec) {  // Windows will not rename over an existing file
                fs::remove(p, ec);
                fs::rename(part(p), p, ec);
            }
            if (ec) throw BadInput("cannot write " + p.string() + ": " + ec.message());
        }
        done = true;
    }
};

int cmd_separate(const Args & a) {
    if (a.positional.size() != 1) throw BadInput("give exactly one input file (see --help)");
    const std::string input = a.positional[0];
    explode::Registry registry;
    const explode::Model & model = registry.get(a.get("--model"));
    const explode::ModelInfo & info = model.info();
    explode::Options opt;
    opt.stems = split_list(a.get("--stems"));
    opt.passes = a.flag("--augment") ? explode::kAugmentPasses : 1;
    if (a.opts.count("--passes")) opt.passes = parse_passes(to_number(a.get("--passes"), "--passes"));
    read_chunking(a, opt);
    const backtrack::WavFormat format = parse_format(a.get("--format", "pcm24"));
    // Bad options fail before the audio is read.
    const std::vector<std::string> names = explode::plan_stems(info, opt.stems).outputs;
    explode::resolve_options(info, opt);

    fs::path dir = a.get("--output");
    if (dir.empty()) dir = fs::path(input).parent_path() / (fs::path(input).stem().string() + "-stems");

    int last = -1;
    backtrack::Progress progress = terminal_progress(last);
    const explode::Stereo mix = explode::to_stereo_44k(backtrack::load_audio_file(input, max_seconds(a)), progress);

    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) throw BadInput("cannot create " + dir.string() + ": " + ec.message());
    StemFiles files(dir, names, mix.frames(), format);
    std::vector<uint8_t> bytes;
    const explode::Summary r = explode::separate_stream(
        mix, model, opt,
        [&](size_t, size_t count, const std::vector<std::vector<float>> & stems) {
            for (size_t o = 0; o < stems.size(); o++) {
                bytes.clear();
                explode::wav_append(bytes, stems[o].data(), 2 * count, format);
                files.write(o, bytes);
            }
        },
        progress);
    files.finish();
    if (backtrack::cli::stderr_is_terminal()) std::fprintf(stderr, "\r%-32s\r", "");

    const std::string json_out = a.get("--json");
    if (!json_out.empty()) {
        json meta = result_meta(r, format);
        meta["stems"] = r.names;
        const std::string body = meta.dump(2);
        if (json_out == "-") std::cout << body << "\n";
        else backtrack::cli::write_file(json_out, std::vector<uint8_t>(body.begin(), body.end()));
    }
    std::string list;
    for (const auto & n : r.names) list += (list.empty() ? "" : ", ") + n;
    std::fprintf(stderr, "%zu stems (%s) from %.1f s in %d chunks, %d pass%s on %d thread%s (model %s, %s)\nwrote %s\n",
                 r.names.size(), list.c_str(), r.seconds, r.chunks, r.passes, r.passes == 1 ? "" : "es", r.threads,
                 r.threads == 1 ? "" : "s", r.model.c_str(), r.placeholder ? "built in" : "GGUF", dir.string().c_str());
    if (r.passes_computed != r.passes)
        std::fprintf(stderr, "note: the model ignores polarity and channel order, so %d passes give the same stems as one; "
                             "one was computed\n", r.passes);

    const std::vector<std::string> clipped = clipped_stems(r, format);
    if (!clipped.empty()) {
        float peak = 0;
        std::string which;
        for (const auto & n : clipped) {
            which += (which.empty() ? "" : ", ") + n;
            peak = std::max(peak, r.peaks[size_t(std::find(r.names.begin(), r.names.end(), n) - r.names.begin())]);
        }
        std::fprintf(stderr, "warning: %s go%s past full scale (peak %+.1f dBFS) and %s clips %s, so the stems no longer sum "
                             "exactly to the mix; use --format float32 to keep them exact\n",
                     which.c_str(), clipped.size() == 1 ? "es" : "", 20.0 * std::log10(double(peak)),
                     format_name(format), clipped.size() == 1 ? "it" : "them");
    }
    // Stems an earlier run left in the folder are not part of this result.
    std::vector<std::string> known = info.stems;
    known.insert(known.end(), info.on_request_stems.begin(), info.on_request_stems.end());
    known.push_back("other");
    std::string stale;
    for (const std::string & n : known) {
        if (std::find(r.names.begin(), r.names.end(), n) != r.names.end() || stale.find(" " + n + ".wav") != std::string::npos) continue;
        if (fs::exists(dir / (n + ".wav"), ec)) stale += " " + n + ".wav";
    }
    if (!stale.empty())
        std::fprintf(stderr, "note: %s also holds%s from an earlier run; they are not part of these stems\n", dir.string().c_str(),
                     stale.c_str());
    return 0;
}

int cmd_models(const Args & a) {
    explode::Registry registry;
    if (a.flag("--json")) {
        json list = json::array();
        for (const auto & m : registry.models()) list.push_back(model_json(m->info()));
        std::cout << list.dump(2) << "\n";
        return 0;
    }
    for (const auto & m : registry.models()) {
        const auto & i = m->info();
        std::string stems;
        for (const auto & s : i.stems) stems += (stems.empty() ? "" : ",") + s;
        for (const auto & s : i.on_request_stems) stems += ",(" + s + ")";
        std::printf("%-14s %-40s built in%s\n", i.id.c_str(), stems.c_str(), i.placeholder ? " (placeholder)" : "");
    }
    return 0;
}

// V8's longest string (2^29 - 24 characters): a browser's res.json() fails on a longer response.
constexpr double kBrowserMaxChars = 536870888.0;

// Base64 text built in pieces: whole 3-byte groups are encoded as they come.
class Base64Writer {
public:
    void reserve(size_t bytes) { text_.reserve((bytes + 2) / 3 * 4); }
    void add(const std::vector<uint8_t> & b) {
        size_t i = 0;
        while (pending_.size() % 3 && i < b.size()) pending_.push_back(b[i++]);
        if (pending_.size() == 3) {
            text_ += backtrack::base64_encode(pending_);
            pending_.clear();
        }
        const size_t whole = (b.size() - i) / 3 * 3;
        if (whole) text_ += backtrack::base64_encode(b.data() + i, whole);
        pending_.insert(pending_.end(), b.begin() + std::ptrdiff_t(i + whole), b.end());
    }
    std::string finish() {
        if (!pending_.empty()) text_ += backtrack::base64_encode(pending_);
        pending_.clear();
        return std::move(text_);
    }

private:
    std::string text_;
    std::vector<uint8_t> pending_;
};

int cmd_serve(const Args & a, bool open_page = false) {
    auto registry = std::make_shared<explode::Registry>();
    const std::string default_model = a.get("--model");
    registry->get(default_model);  // fail fast on a bad --model
    explode::Options defaults;     // --chunk, --overlap, --threads for every job
    read_chunking(a, defaults);
    explode::resolve_options(registry->get(default_model).info(), defaults);

    backtrack::http::ServerOptions so;
    so.host = a.get("--host", "127.0.0.1");
    so.port = int(backtrack::cli::to_count(a.get("--port", std::to_string(explode::kDefaultPort)), "--port", 0, 65535));
    so.token = a.get("--api-key");
    if (so.token.empty())
        if (const char * env = std::getenv("BACKTRACK_API_KEY")) so.token = env;
    if (a.opts.count("--allow-origin")) so.cors_origins = a.all("--allow-origin");
    so.allow_hosts = a.all("--allow-host");
    if (a.opts.count("--max-body-mb"))
        so.max_body_bytes = size_t(backtrack::cli::to_count(a.get("--max-body-mb"), "--max-body-mb", 1, 1 << 20)) << 20;
    if (a.opts.count("--max-queue")) so.max_queue = int(backtrack::cli::to_count(a.get("--max-queue"), "--max-queue", 0, 1000));
    const double limit_seconds = max_seconds(a);
    so.name = explode::kAppName;
    so.app = "explode";
    so.role = "separation";
    so.version = backtrack::version();
    for (const backtrack::EmbeddedFile & f : backtrack::kPageFiles)
        so.page.push_back({f.path, f.type, std::string(reinterpret_cast<const char *>(f.data), f.size)});
    so.theme = "blast-zone";
    so.quiet = a.flag("--quiet");
    so.watch_stdin = a.flag("--watch-stdin");  // the server's own watcher: reads fd 0, not stdin's FILE
    const std::string shown_host = so.host.find(':') != std::string::npos ? "[" + so.host + "]" : so.host;
    so.on_listening = [open_page, shown_host, models = registry->models().size(), token = !so.token.empty()](int port) {
        std::fprintf(stderr, "%s %s on http://%s:%d (%zu models)%s\n", explode::kAppName, backtrack::version(),
                     shown_host.c_str(), port, models, token ? ", API key required" : "");
        if (open_page) backtrack::cli::open_in_browser("http://127.0.0.1:" + std::to_string(port) + "/");
    };
    bool loopback = so.host == "127.0.0.1" || so.host == "localhost" || so.host == "::1";
    if (!loopback && so.token.empty())
        std::fprintf(stderr, "warning: listening on %s without --api-key; anyone who can reach it can use it\n", so.host.c_str());

    backtrack::http::BridgeServer server(so);

    server.get("/info", [registry, default_model, limit_seconds]() {
        json models = json::array();
        for (const auto & m : registry->models()) models.push_back(model_json(m->info()));
        const explode::ModelInfo & def = registry->get(default_model).info();
        // The response carries every stem as base64 WAV in one JSON text, which a browser's
        // res.json() cannot hold past about 2^29 characters (V8's string limit).
        json per_second = json::object(), hint = json::object();
        for (const auto & [name, bytes] : {std::pair<const char *, int>{"pcm16", 2}, {"pcm24", 3}, {"float32", 4}}) {
            const double chars = std::ceil(explode::kSampleRate * 2.0 * bytes / 3.0) * 4.0;  // base64 per stem-second
            per_second[name] = chars;
            hint[name] = std::floor(kBrowserMaxChars / (chars * double(std::max<size_t>(1, def.stems.size()))));
        }
        return json{{"name", explode::kAppName},
                    {"app", "explode"},
                    {"version", backtrack::version()},
                    {"role", "separation"},
                    {"models", models},
                    {"model", def.id},
                    {"stems", def.stems},
                    {"on_request_stems", def.on_request_stems},
                    {"sample_rate", explode::kSampleRate},
                    {"device", "CPU"},
                    {"augment", true},
                    {"max_passes", 4},
                    {"formats", {"pcm16", "pcm24", "float32"}},
                    {"chunk_seconds", {explode::kMinChunkSeconds, explode::kMaxChunkSeconds}},
                    {"response_chars_per_stem_second", per_second},
                    {"max_response_seconds_hint", hint},
                    {"max_seconds", limit_seconds},
                    {"capabilities", {"SOURCE_SEPARATION", "VOCAL_ISOLATION", "STEM_OUTPUT"}}};
    });

    server.job("/separate", [registry, default_model, defaults, limit_seconds](json & body) -> backtrack::http::BridgeServer::Work {
        using namespace backtrack::http;
        // The base64 is moved out of the body (no copy); it is decoded once the other fields check out.
        std::string audio_text = take_string(body, "audio_base64", true);
        const explode::Model & model = registry->get(req_string(body, "model", false, default_model));
        explode::Options opt = defaults;
        if (const json * s = field(body, "stems")) {
            if (!s->is_array()) throw BadInput("'stems' must be an array of stem names");
            for (const json & v : *s) {
                if (!v.is_string()) throw BadInput("'stems' must be an array of stem names");
                opt.stems.push_back(v.get<std::string>());
            }
        }
        opt.passes = req_bool(body, "augment", false) ? explode::kAugmentPasses : 1;
        if (field(body, "passes")) opt.passes = parse_passes(req_number(body, "passes", 1));
        if (field(body, "chunk")) opt.chunk_seconds = positive_seconds(req_number(body, "chunk", 0), "'chunk'");
        if (field(body, "overlap")) opt.overlap_seconds = positive_seconds(req_number(body, "overlap", 0), "'overlap'");
        const backtrack::WavFormat format = parse_format(req_string(body, "format", false, "pcm16"));
        const size_t outputs = explode::plan_stems(model.info(), opt.stems).outputs.size();  // 400 before queueing
        explode::resolve_options(model.info(), opt);
        // Decoded now (a 400 for bad base64), and held instead of the text: 3/4 of its size.
        std::vector<uint8_t> bytes = backtrack::base64_decode(audio_text);
        std::string().swap(audio_text);
        if (bytes.empty()) throw BadInput("'audio_base64' is empty");
        return [&model, opt, format, outputs, limit_seconds, bytes = std::move(bytes)](JobContext & job) mutable {
            job.progress.step("decode", 0.0);
            backtrack::Audio audio = backtrack::decode_audio(bytes.data(), bytes.size(), limit_seconds);
            std::vector<uint8_t>().swap(bytes);
            const explode::Stereo mix = explode::to_stereo_44k(std::move(audio), job.progress);
            // Each stem goes straight from the pipeline into its base64 WAV, so no stem is
            // held as samples.
            std::vector<Base64Writer> wav(outputs);
            const std::vector<uint8_t> header = explode::wav_header(mix.frames(), format);
            for (Base64Writer & w : wav) {
                w.reserve(explode::wav_size(mix.frames(), format));
                w.add(header);
            }
            std::vector<uint8_t> block;
            const explode::Summary r = explode::separate_stream(
                mix, model, opt,
                [&](size_t, size_t count, const std::vector<std::vector<float>> & stems) {
                    for (size_t o = 0; o < stems.size(); o++) {
                        block.clear();
                        explode::wav_append(block, stems[o].data(), 2 * count, format);
                        wav[o].add(block);
                    }
                },
                job.progress);
            job.progress.step("encode", 0.97);
            json out = result_meta(r, format);
            json stems = json::object();
            for (size_t i = 0; i < r.names.size(); i++) stems[r.names[i]] = wav[i].finish();
            out["stems"] = std::move(stems);
            return out;
        };
    });

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    bool ok = server.listen();
    if (!ok && !g_interrupted) {
        std::fprintf(stderr, "error: cannot listen on %s:%d\n", so.host.c_str(), so.port);
        return 1;
    }
    return 0;
}

} // namespace

int run(int argc, char ** argv, bool double_click) {
    try {
        if (double_click) {
            std::fprintf(stderr, "Opening the Explode page in your browser. Keep this window open while you use it;\n"
                                 "close it to stop. For the command line, run backtrack-explode --help in a terminal.\n\n");
            return cmd_serve(Args{}, true);
        }
        std::string cmd = argc > 1 ? argv[1] : "";
        if (cmd.empty() || cmd == "--help" || cmd == "-h" || cmd == "help") {
            std::fputs(kUsage, stdout);
            return cmd.empty() ? 1 : 0;
        }
        if (cmd == "--version") {
            std::printf("backtrack-explode %s\n", backtrack::version());
            return 0;
        }
        const bool sub = cmd == "serve" || cmd == "models" || cmd == "separate";
        Args a = backtrack::cli::parse_args(argc, argv, sub ? 2 : 1, kFlags, kOptions);
        if (a.flag("--help")) {
            std::fputs(kUsage, stdout);
            return 0;
        }
        for (const std::string & f : a.flags) {
            bool known = std::find(kFlags.begin(), kFlags.end(), f) != kFlags.end() || (cmd == "models" && f == "--json");
            if (!known) throw BadInput(f + " needs a value");
        }
        if (cmd == "serve") return cmd_serve(a);
        if (cmd == "models") return cmd_models(a);
        std::signal(SIGINT, on_signal);
        return cmd_separate(a);
    } catch (const backtrack::Cancelled &) {
        std::fprintf(stderr, "\ncancelled\n");
        return 130;
    } catch (const std::exception & e) {
        std::fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}

int main(int argc, char ** argv) {
    backtrack::cli::require_cpu_features();
    const bool double_click = argc == 1 && backtrack::cli::started_by_double_click();
    int rc = run(argc, argv, double_click);
    if (double_click && rc != 0) {
        std::fputs("\npress Enter to close this window\n", stderr);
        std::getchar();
    }
    return rc;
}

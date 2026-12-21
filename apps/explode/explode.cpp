#include "explode.h"

#include "backtrack/version.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <exception>
#include <mutex>
#include <thread>

#if defined(__GLIBC__)
#include <malloc.h>
#elif defined(__APPLE__)
#include <malloc/malloc.h>
#endif

namespace explode {

using backtrack::Audio;
using backtrack::BadInput;
using backtrack::Progress;
using backtrack::Spectrum;
using cf = std::complex<float>;

// ---------------------------------------------------------------------------
// The placeholder model
// ---------------------------------------------------------------------------

namespace {

constexpr int kMedianFrames = 17;  // harmonic: median across time (about 0.2 s at hop 512)
constexpr int kMedianBins = 17;    // percussive: median across frequency (about 370 Hz)

float median_of(std::vector<float> & v) {
    auto mid = v.begin() + std::ptrdiff_t(v.size() / 2);
    std::nth_element(v.begin(), mid, v.end());
    return *mid;
}

class Placeholder final : public Model {
public:
    Placeholder() {
        info_.id = "placeholder";
        info_.name = "Explode placeholder (masks, no training)";
        info_.version = backtrack::version();
        info_.stems = {"vocals", "drums", "bass", "other"};
        info_.on_request_stems = {"instrumental"};
        info_.placeholder = true;
        info_.equivariant = true;  // the masks see only magnitudes and how alike the channels are
    }
    const ModelInfo & info() const override { return info_; }

    void separate(const Spectrum & in_l, const Spectrum & in_r, int frames, int bins, std::vector<Spectrum> & out_l,
                  std::vector<Spectrum> & out_r, const Progress & progress) const override {
        const size_t cells = size_t(frames) * size_t(bins);
        std::vector<float> mag(cells), centre(cells);
        for (size_t i = 0; i < cells; i++) {
            const float l = std::abs(in_l[i]), r = std::abs(in_r[i]);
            mag[i] = 0.5f * (l + r);
            const float e = l * l + r * r;
            // 1 when both channels agree (centre), 0.5 for unrelated channels, 0 in anti-phase.
            centre[i] = e > 1e-20f ? std::norm(in_l[i] + in_r[i]) / (2.f * e) : 0.f;
        }
        progress.check();
        // Harmonic: median across time per bin; percussive: median across frequency per frame.
        std::vector<float> harm(cells), perc(cells), win;
        win.reserve(std::max(kMedianFrames, kMedianBins));
        for (int k = 0; k < bins; k++) {
            for (int t = 0; t < frames; t++) {
                win.clear();
                for (int d = -kMedianFrames / 2; d <= kMedianFrames / 2; d++) {
                    const int u = std::min(frames - 1, std::max(0, t + d));
                    win.push_back(mag[size_t(u) * size_t(bins) + size_t(k)]);
                }
                harm[size_t(t) * size_t(bins) + size_t(k)] = median_of(win);
            }
        }
        progress.check();
        for (int t = 0; t < frames; t++) {
            const float * row = mag.data() + size_t(t) * size_t(bins);
            for (int k = 0; k < bins; k++) {
                win.clear();
                for (int d = -kMedianBins / 2; d <= kMedianBins / 2; d++) win.push_back(row[std::min(bins - 1, std::max(0, k + d))]);
                perc[size_t(t) * size_t(bins) + size_t(k)] = median_of(win);
            }
        }
        progress.check();

        // Per-bin weights of frequency.
        std::vector<float> low(static_cast<size_t>(bins)), band(static_cast<size_t>(bins));
        for (int k = 0; k < bins; k++) {
            const double f = double(k) * kSampleRate / info_.n_fft;
            low[size_t(k)] = float(1.0 / (1.0 + std::pow(f / 150.0, 4)));
            const double hp = 1.0 / (1.0 + std::pow(120.0 / std::max(f, 1.0), 4)), lp = 1.0 / (1.0 + std::pow(f / 8000.0, 4));
            band[size_t(k)] = float(hp * lp);
        }

        out_l.assign(4, Spectrum(cells));
        out_r.assign(4, Spectrum(cells));
        for (int t = 0; t < frames; t++) {
            for (int k = 0; k < bins; k++) {
                const size_t i = size_t(t) * size_t(bins) + size_t(k);
                const float h2 = harm[i] * harm[i], p2 = perc[i] * perc[i];
                const float drums = h2 + p2 > 1e-20f ? p2 / (h2 + p2) : 0.f;
                const float harmonic = 1.f - drums;
                const float bass = harmonic * low[size_t(k)];
                const float c = std::min(1.f, std::max(0.f, 2.f * centre[i] - 1.f));
                const float vocals = harmonic * (1.f - low[size_t(k)]) * band[size_t(k)] * c * c;
                const float other = std::max(0.f, 1.f - drums - bass - vocals);
                const float masks[4] = {vocals, drums, bass, other};
                for (int s = 0; s < 4; s++) {
                    out_l[size_t(s)][i] = masks[s] * in_l[i];
                    out_r[size_t(s)][i] = masks[s] * in_r[i];
                }
            }
        }
    }

private:
    ModelInfo info_;
};

} // namespace

std::unique_ptr<Model> make_placeholder() { return std::make_unique<Placeholder>(); }

Registry::Registry() { models_.push_back(make_placeholder()); }

const Model & Registry::get(const std::string & id) const {
    if (id.empty()) return *models_.front();
    for (const auto & m : models_)
        if (m->info().id == id) return *m;
    std::string ids;
    for (const auto & m : models_) ids += (ids.empty() ? "" : ", ") + m->info().id;
    throw backtrack::NotFound("unknown model '" + id + "' (models: " + ids + ")");
}

// ---------------------------------------------------------------------------
// Options and the stems asked for
// ---------------------------------------------------------------------------

const char * pass_name(int pass) {
    static const char * kNames[] = {"plain", "flip + swap", "flip", "swap"};
    return pass >= 0 && pass < 4 ? kNames[pass] : "?";
}

Settings resolve_options(const ModelInfo & info, const Options & opt) {
    if (opt.passes < 1 || opt.passes > 4) throw BadInput("passes must be 1-4");
    Settings s;
    s.chunk_seconds = opt.chunk_seconds == 0 ? info.chunk_seconds : opt.chunk_seconds;
    s.overlap_seconds = opt.overlap_seconds == 0 ? info.overlap_seconds : opt.overlap_seconds;
    char msg[160];
    if (!(s.chunk_seconds >= kMinChunkSeconds && s.chunk_seconds <= kMaxChunkSeconds)) {
        std::snprintf(msg, sizeof msg, "chunk must be %g-%g seconds (got %g)", kMinChunkSeconds, kMaxChunkSeconds, s.chunk_seconds);
        throw BadInput(msg);
    }
    if (!(s.overlap_seconds >= kMinOverlapSeconds && s.overlap_seconds * 2 <= s.chunk_seconds)) {
        std::snprintf(msg, sizeof msg, "overlap must be %g s to half the chunk, %g s (got %g)", kMinOverlapSeconds,
                      s.chunk_seconds / 2, s.overlap_seconds);
        throw BadInput(msg);
    }
    if (opt.threads < 0 || opt.threads > kMaxThreads)
        throw BadInput("threads must be 0 (automatic) to " + std::to_string(kMaxThreads));
    s.passes = opt.passes;
    s.passes_computed = info.equivariant ? 1 : opt.passes;
    const int cpus = int(std::max(1u, std::thread::hardware_concurrency()));
    s.threads = opt.threads ? opt.threads : std::min(kDefaultThreads, cpus);
    if (info.max_parallel > 0) s.threads = std::min(s.threads, info.max_parallel);
    return s;
}

namespace {

std::string trim(const std::string & s) {
    const char * ws = " \t\r\n\f\v";
    const size_t a = s.find_first_not_of(ws);
    if (a == std::string::npos) return "";
    return s.substr(a, s.find_last_not_of(ws) - a + 1);
}

} // namespace

StemPlan plan_stems(const ModelInfo & model, const std::vector<std::string> & requested) {
    auto has = [](const std::vector<std::string> & v, const std::string & s) { return std::find(v.begin(), v.end(), s) != v.end(); };
    std::vector<std::string> want;
    for (const std::string & raw : requested) {
        const std::string s = trim(raw);
        if (s.empty()) continue;
        if (!has(model.stems, s) && !has(model.on_request_stems, s)) {
            std::string list;
            for (const auto & v : model.stems) list += (list.empty() ? "" : ", ") + v;
            for (const auto & v : model.on_request_stems) list += ", " + v;
            throw BadInput("model " + model.id + " cannot make the stem '" + s + "' (it makes " + list + ")");
        }
        if (!has(want, s)) want.push_back(s);
    }
    if (want.empty()) want = model.stems;
    if (has(want, "other") && has(want, "instrumental"))
        throw BadInput("ask for 'other' or 'instrumental', not both: either one holds the rest");

    StemPlan plan;
    plan.outputs = want;
    int rest = -1;
    for (size_t i = 0; i < want.size(); i++)
        if (want[i] == "other" || want[i] == "instrumental") rest = int(i);
    const bool instrumental = rest >= 0 && want[size_t(rest)] == "instrumental";
    const bool other_alone = want.size() == 1 && want[0] == "other" && has(model.stems, "other");
    for (const std::string & s : model.stems) {
        auto it = std::find(want.begin(), want.end(), s);
        if (it != want.end() && s != "other") {
            plan.target.push_back(int(it - want.begin()));
        } else if (other_alone) {
            plan.target.push_back(s == "other" ? 0 : -1);  // the model's own "other", not the whole mix
        } else if (instrumental && s == "vocals") {
            plan.target.push_back(-1);                     // instrumental is the mix without the vocals
        } else {
            if (rest < 0) {  // nothing asked for can hold this stem: keep it as "other", so the stems still sum to the mix
                plan.outputs.push_back("other");
                rest = int(plan.outputs.size() - 1);
            }
            plan.target.push_back(rest);
        }
    }
    return plan;
}

// ---------------------------------------------------------------------------
// The mix
// ---------------------------------------------------------------------------

namespace {

// Fold-down gains for the standard layouts (WAVE_FORMAT_EXTENSIBLE default order, as FLAC
// defines them). false for layouts it does not know.
bool downmix_gains(int channels, std::vector<float> & gl, std::vector<float> & gr) {
    const float k = 0.70710678f;  // -3 dB
    enum Sp { FL, FR, FC, LFE, BL, BR, BC, SL, SR };
    static const std::vector<std::vector<Sp>> kLayouts = {
        {FL, FR, FC},                          // 3: L R C
        {FL, FR, BL, BR},                      // 4: quad
        {FL, FR, FC, BL, BR},                  // 5: 5.0
        {FL, FR, FC, LFE, BL, BR},             // 6: 5.1
        {FL, FR, FC, LFE, BC, SL, SR},         // 7: 6.1
        {FL, FR, FC, LFE, BL, BR, SL, SR},     // 8: 7.1
    };
    if (channels < 3 || channels > 8) return false;
    gl.assign(size_t(channels), 0.f);
    gr.assign(size_t(channels), 0.f);
    const auto & layout = kLayouts[size_t(channels - 3)];
    for (size_t c = 0; c < layout.size(); c++) {
        switch (layout[c]) {
        case FL: gl[c] = 1.f; break;
        case FR: gr[c] = 1.f; break;
        case FC: gl[c] = gr[c] = k; break;
        case LFE: break;  // left out, as in the ITU downmix
        case BL: case SL: gl[c] = k; break;
        case BR: case SR: gr[c] = k; break;
        case BC: gl[c] = gr[c] = 0.5f; break;
        }
    }
    float sl = 0, sr = 0;
    for (size_t c = 0; c < layout.size(); c++) { sl += gl[c]; sr += gr[c]; }
    for (size_t c = 0; c < layout.size(); c++) { gl[c] /= sl; gr[c] /= sr; }
    return true;
}

} // namespace

namespace {

// Folds interleaved audio of any channel count to stereo as it arrives (mono to both sides, 3-8
// channels by a standard downmix, unknown layouts even channels left and odd right), then
// resamples to 44.1 kHz. Used whole (to_stereo_44k) or block by block from the decoder
// (decode_stereo_44k, load_stereo_44k), so the song need not exist interleaved first.
class StereoFold final : public backtrack::AudioSink {
public:
    void start(int channels, int sample_rate, uint64_t expected_frames) override {
        c_ = channels;
        rate_ = sample_rate;
        if (c_ < 1) throw BadInput("the audio is empty");
        if (c_ > 2 && !downmix_gains(c_, gl_, gr_)) {
            gl_.assign(size_t(c_), 0.f);
            gr_.assign(size_t(c_), 0.f);
            const int nl = (c_ + 1) / 2, nr = c_ / 2;
            for (int ch = 0; ch < c_; ch++) (ch % 2 ? gr_ : gl_)[size_t(ch)] = 1.f / float(ch % 2 ? nr : nl);
        }
        // One block past the hint: the decoder's last read asks for a whole block.
        const size_t reserve = size_t(expected_frames) + (size_t(1) << 16);
        s_.l.reserve(reserve);
        s_.r.reserve(reserve);
    }
    void block(const float * x, size_t n) override {
        const size_t at = s_.l.size();
        s_.l.resize(at + n);
        s_.r.resize(at + n);
        float * l = s_.l.data() + at, * r = s_.r.data() + at;
        if (c_ == 1) {
            for (size_t i = 0; i < n; i++) l[i] = r[i] = x[i];
        } else if (c_ == 2) {
            for (size_t i = 0; i < n; i++) {
                l[i] = x[2 * i];
                r[i] = x[2 * i + 1];
            }
        } else {
            const size_t c = size_t(c_);
            for (size_t i = 0; i < n; i++) {
                float a = 0, b = 0;
                for (size_t ch = 0; ch < c; ch++) {
                    const float v = x[i * c + ch];
                    a += gl_[ch] * v;
                    b += gr_[ch] * v;
                }
                l[i] = a;
                r[i] = b;
            }
        }
    }
    Stereo finish(const Progress & progress) {
        if (s_.l.empty()) throw BadInput("the audio is empty");
        if (rate_ != kSampleRate) {
            progress.step("resample", 0.02);
            s_.l = backtrack::resample(s_.l, rate_, kSampleRate, progress);
            s_.r = backtrack::resample(s_.r, rate_, kSampleRate, progress);
        } else if (s_.l.capacity() > s_.l.size() + (size_t(1) << 20) && s_.l.capacity() > 2 * s_.l.size()) {
            s_.l.shrink_to_fit();  // the decoder's hint was far too big
            s_.r.shrink_to_fit();
        }
        if (s_.l.empty()) throw BadInput("the audio is too short: less than one sample at 44.1 kHz");
        return std::move(s_);
    }

private:
    int c_ = 0, rate_ = 0;
    std::vector<float> gl_, gr_;
    Stereo s_;
};

} // namespace

Stereo to_stereo_44k(Audio a, const Progress & progress) {
    const size_t n = a.frames();
    if (a.channels < 1 || !n) throw BadInput("the audio is empty");
    StereoFold fold;
    fold.start(a.channels, a.sample_rate, n);
    fold.block(a.samples.data(), n);
    a = Audio();  // the input is read: free it before resampling
    return fold.finish(progress);
}

Stereo decode_stereo_44k(const uint8_t * data, size_t size, double max_seconds, const Progress & progress) {
    StereoFold fold;
    backtrack::decode_audio(data, size, fold, max_seconds);
    return fold.finish(progress);
}

Stereo load_stereo_44k(const std::string & path, double max_seconds, const Progress & progress) {
    StereoFold fold;
    backtrack::load_audio_file(path, fold, max_seconds);
    return fold.finish(progress);
}

std::vector<Chunk> chunk_layout(size_t n, size_t chunk, size_t overlap) {
    if (chunk <= overlap) throw BadInput("the chunk must be longer than the overlap");
    if (n <= chunk) return {{0, n}};
    // The fewest chunks of `chunk` samples that cover n with overlaps of at least `overlap`,
    // spread evenly from 0 to n - chunk.
    const size_t step = chunk - overlap, count = (n - overlap + step - 1) / step, span = n - chunk;
    const size_t q = span / (count - 1), rem = span % (count - 1);
    std::vector<Chunk> out(count);
    for (size_t k = 0; k < count; k++) {
        out[k].start = k * q + k * rem / (count - 1);
        out[k].end = out[k].start + chunk;
    }
    return out;
}

// ---------------------------------------------------------------------------
// The pipeline
// ---------------------------------------------------------------------------

namespace {

// One pass over one chunk: each output stem's samples, which together sum to the chunk.
void run_chunk(const Model & model, const backtrack::Stft & stft, const StemPlan & plan, const std::vector<float> & l,
               const std::vector<float> & r, std::vector<std::vector<float>> & out_l, std::vector<std::vector<float>> & out_r,
               const Progress & progress) {
    const size_t n = l.size();
    const int frames = stft.frames(n), bins = stft.bins();
    const size_t cells = size_t(frames) * size_t(bins);
    Spectrum xl, xr;
    stft.forward(l.data(), r.data(), n, xl, xr);
    std::vector<Spectrum> sl, sr;
    model.separate(xl, xr, frames, bins, sl, sr, progress);
    const size_t ns = model.info().stems.size();
    if (sl.size() != ns || sr.size() != ns) throw std::runtime_error("the model returned the wrong number of stems");
    for (size_t s = 0; s < ns; s++)
        if (sl[s].size() != cells || sr[s].size() != cells) throw std::runtime_error("the model returned a spectrum of the wrong size");

    // Share out the residual (mix - sum of the stems) by each stem's power in the bin, in place,
    // so the stems sum to the mix exactly.
    std::vector<float> pow_l(ns), pow_r(ns);
    for (size_t i = 0; i < cells; i++) {
        cf res_l = xl[i], res_r = xr[i];
        float tl = 0, tr = 0;
        for (size_t s = 0; s < ns; s++) {
            res_l -= sl[s][i];
            res_r -= sr[s][i];
            pow_l[s] = std::norm(sl[s][i]);
            pow_r[s] = std::norm(sr[s][i]);
            tl += pow_l[s];
            tr += pow_r[s];
        }
        for (size_t s = 0; s < ns; s++) {
            const float wl = tl > 1e-30f ? pow_l[s] / tl : 1.f / float(ns), wr = tr > 1e-30f ? pow_r[s] / tr : 1.f / float(ns);
            sl[s][i] += wl * res_l;
            sr[s][i] += wr * res_r;
        }
    }
    Spectrum().swap(xl);
    Spectrum().swap(xr);

    // Add each model stem into the first one going to the same output stem (freeing the rest),
    // then one inverse STFT per output stem.
    const size_t no = plan.outputs.size();
    std::vector<int> first(no, -1);
    for (size_t s = 0; s < ns; s++) {
        const int o = plan.target[s];
        if (o >= 0 && first[size_t(o)] < 0) {
            first[size_t(o)] = int(s);
            continue;
        }
        if (o >= 0) {
            Spectrum & dl = sl[size_t(first[size_t(o)])], & dr = sr[size_t(first[size_t(o)])];
            for (size_t i = 0; i < cells; i++) {
                dl[i] += sl[s][i];
                dr[i] += sr[s][i];
            }
        }
        Spectrum().swap(sl[s]);
        Spectrum().swap(sr[s]);
    }
    out_l.resize(no);
    out_r.resize(no);
    for (size_t o = 0; o < no; o++) {
        out_l[o].assign(n, 0.f);
        out_r[o].assign(n, 0.f);
        if (first[o] < 0) continue;
        const size_t f = size_t(first[o]);
        stft.inverse(sl[f], sr[f], n, out_l[o].data(), out_r[o].data());
        Spectrum().swap(sl[f]);
        Spectrum().swap(sr[f]);
    }
}

} // namespace

namespace {

// Hands the memory the chunks' threads freed back to the system: glibc keeps it in per-thread
// arenas otherwise, and a server's resident size would stay at its peak.
void release_free_memory() {
#if defined(__GLIBC__)
    malloc_trim(0);
#elif defined(__APPLE__)
    malloc_zone_pressure_relief(nullptr, 0);
#endif
}

// Before the chunks start, and after each one: hands freed memory back to the system. Freed
// just before the workers start are the file's bytes and the interleaved decoded samples, both
// as long as the song; an allocator that keeps freed pages resident (macOS's, until the system
// needs them) would otherwise carry them into the peak, which then grew with the song (the CI
// smoke test on macOS: 467 MB for 30 s, 834 MB for 4 minutes). Checked on Linux with glibc
// told to keep freed memory (MALLOC_MMAP_THRESHOLD_ and MALLOC_TRIM_THRESHOLD_ at 4 GB): growth
// from 30 s to 4 minutes 283 MB without this, 130 MB with it; 157 and 124 MB with glibc's
// defaults. A trim per chunk (20 s of audio) costs next to nothing.
void relieve_memory_pressure() {
#if defined(__GLIBC__)
    malloc_trim(0);
#elif defined(__APPLE__)
    malloc_zone_pressure_relief(nullptr, 0);
#endif
}

Summary run_pipeline(const Stereo & mix, const Model & model, const Options & opt, const StemSink & sink,
                     const Progress & progress) {
    const ModelInfo & info = model.info();
    const Settings set = resolve_options(info, opt);
    const StemPlan plan = plan_stems(info, opt.stems);
    const size_t n = mix.frames();
    if (!n || mix.r.size() != n) throw BadInput("the audio is empty");

    const backtrack::Stft stft(info.n_fft, info.hop);
    const size_t chunk = size_t(std::llround(set.chunk_seconds * kSampleRate));
    const size_t overlap = size_t(std::llround(set.overlap_seconds * kSampleRate));
    const std::vector<Chunk> chunks = chunk_layout(n, chunk, overlap);
    const size_t nc = chunks.size(), no = plan.outputs.size();
    const int passes = set.passes_computed;

    Summary sum;
    sum.names = plan.outputs;
    sum.model = info.id;
    sum.placeholder = info.placeholder;
    sum.passes = set.passes;
    sum.passes_computed = passes;
    sum.chunks = int(nc);
    sum.threads = int(std::min(size_t(set.threads), nc));
    sum.frames = n;
    sum.seconds = double(n) / kSampleRate;
    sum.peaks.assign(no, 0.f);
    for (size_t i = 0; i < n; i++) sum.mix_peak = std::max(sum.mix_peak, std::max(std::fabs(mix.l[i]), std::fabs(mix.r[i])));

    // Workers take chunks in order, at most `window` ahead of the one being written out, and
    // leave each chunk's stems (interleaved, averaged over the passes) in `done`.
    std::mutex mu;
    std::condition_variable cv;
    // done[c]: chunk c's result. The worker that takes chunk c asks this thread (the writer) for
    // it and waits; the writer allocates it, zeroed, the worker fills it, and the writer frees it
    // once written. Allocated and freed on one thread, its memory is reused at once by any
    // allocator, and it exists only while it is needed. When the workers allocated results that
    // the writer freed, an allocator that keeps freed blocks for the thread that freed them (as
    // macOS's appears to) never gave that memory back to the workers, and the footprint grew with
    // the number of chunks; allocating ahead instead left a result idle until a worker was free.
    std::vector<std::vector<std::vector<float>>> done(nc);
    std::vector<size_t> requests;  // chunks whose worker waits for its result
    std::vector<char> ready(nc, 0);
    std::vector<int> passes_done(nc, 0);
    size_t next = 0, consumed = 0, units = 0;
    std::atomic<bool> abort{false};
    std::exception_ptr error;
    const size_t window = size_t(sum.threads) + 1;
    Progress worker_progress;
    worker_progress.cancelled = [&abort] { return abort.load(); };

    auto make_result = [&](size_t c) {
        return std::vector<std::vector<float>>(no, std::vector<float>(2 * (chunks[c].end - chunks[c].start), 0.f));
    };
    // The writer allocates the results the workers ask for (called with `mu` held).
    auto serve = [&](std::unique_lock<std::mutex> & lock) {
        while (!requests.empty()) {
            const size_t k = requests.back();
            requests.pop_back();
            lock.unlock();
            std::vector<std::vector<float>> fresh = make_result(k);
            lock.lock();
            done[k] = std::move(fresh);
            cv.notify_all();
        }
    };
    auto separate_chunk = [&](size_t c, std::vector<std::vector<float>> & y) {
        const Chunk ch = chunks[c];
        const size_t len = ch.end - ch.start;
        std::vector<float> l(len), r(len);
        std::vector<std::vector<float>> yl, yr;
        for (int p = 0; p < passes; p++) {
            // flip: polarity inverted; swap: left and right exchanged. Both are undone on the way out.
            const bool flip = p == 1 || p == 2, swap = p == 1 || p == 3;
            const float sign = flip ? -1.f : 1.f;
            const float * a = (swap ? mix.r : mix.l).data() + ch.start, * b = (swap ? mix.l : mix.r).data() + ch.start;
            for (size_t i = 0; i < len; i++) {
                l[i] = sign * a[i];
                r[i] = sign * b[i];
            }
            run_chunk(model, stft, plan, l, r, yl, yr, worker_progress);
            const float w = sign / float(passes);
            for (size_t o = 0; o < no; o++) {
                const std::vector<float> & ol = swap ? yr[o] : yl[o], & orr = swap ? yl[o] : yr[o];
                float * d = y[o].data();
                for (size_t i = 0; i < len; i++) {
                    d[2 * i] += w * ol[i];
                    d[2 * i + 1] += w * orr[i];
                }
            }
            std::lock_guard<std::mutex> lock(mu);
            passes_done[c]++;
            units++;
        }
    };
    auto worker = [&] {
        while (true) {
            size_t c;
            std::vector<std::vector<float>> y;
            {
                std::unique_lock<std::mutex> lock(mu);
                cv.wait(lock, [&] { return abort.load() || next >= nc || next < consumed + window; });
                if (abort || next >= nc) return;
                c = next++;
                requests.push_back(c);
                cv.notify_all();
                cv.wait(lock, [&] { return abort.load() || !done[c].empty(); });
                if (abort) return;
                y = std::move(done[c]);
            }
            try {
                separate_chunk(c, y);
                std::lock_guard<std::mutex> lock(mu);
                done[c] = std::move(y);
                ready[c] = 1;
                cv.notify_all();
            } catch (...) {
                std::lock_guard<std::mutex> lock(mu);
                if (!error) error = std::current_exception();
                abort = true;
                cv.notify_all();
                return;
            }
        }
    };
    std::vector<std::thread> pool;
    struct Joiner {
        std::mutex & mu;
        std::condition_variable & cv;
        std::atomic<bool> & abort;
        std::vector<std::thread> & pool;
        ~Joiner() {
            {
                std::lock_guard<std::mutex> lock(mu);
                abort = true;
                cv.notify_all();
            }
            for (auto & t : pool) t.join();
        }
    } joiner{mu, cv, abort, pool};
    for (int t = 0; t < sum.threads; t++) pool.emplace_back(worker);

    // Crossfade weights: a linear ramp over the overlap at each inner chunk edge. They are
    // normalised by their sum, so the stems sum to the mix wherever the chunks overlap.
    const double ramp = double(overlap);
    auto weight = [&](size_t c, size_t i, size_t len) {
        double w = 1.0;
        if (c > 0) w = std::min(w, (double(i) + 0.5) / ramp);
        if (c + 1 < nc) w = std::min(w, (double(len - i) - 0.5) / ramp);
        return float(w);
    };
    std::vector<std::vector<float>> acc(no), out(no);  // acc: interleaved, from frame `base`
    std::vector<float> wsum;
    size_t base = 0;
    char stage[64];
    int last_c = -1, last_p = -1;
    auto report = [&](size_t c) {
        int p;
        size_t u;
        {
            std::lock_guard<std::mutex> lock(mu);
            p = std::min(passes_done[c], passes - 1);
            u = units;
        }
        progress.check();
        if (int(c) == last_c && p == last_p) return;
        last_c = int(c);
        last_p = p;
        std::snprintf(stage, sizeof stage, "chunk %zu/%zu, pass %d/%d", c + 1, nc, p + 1, passes);
        progress.set(stage, 0.05 + 0.9 * double(u) / double(nc * size_t(passes)));
    };

    for (size_t c = 0; c < nc; c++) {
        report(c);
        std::vector<std::vector<float>> y;
        {
            std::unique_lock<std::mutex> lock(mu);
            while (!ready[c] && !error) {
                serve(lock);
                if (ready[c] || error) break;
                cv.wait_for(lock, std::chrono::milliseconds(50));
                serve(lock);
                if (ready[c] || error) break;
                lock.unlock();
                report(c);
                lock.lock();
            }
            if (error) std::rethrow_exception(error);
            y = std::move(done[c]);
        }
        {
            std::lock_guard<std::mutex> lock(mu);
            consumed = c + 1;
            cv.notify_all();
        }
        const Chunk ch = chunks[c];
        const size_t len = ch.end - ch.start, off = ch.start - base;
        if (wsum.size() < off + len) {
            wsum.resize(off + len, 0.f);
            for (auto & v : acc) v.resize(2 * (off + len), 0.f);
        }
        for (size_t i = 0; i < len; i++) {
            const float w = weight(c, i, len);
            wsum[off + i] += w;
            for (size_t o = 0; o < no; o++) {
                acc[o][2 * (off + i)] += w * y[o][2 * i];
                acc[o][2 * (off + i) + 1] += w * y[o][2 * i + 1];
            }
        }
        y.clear();  // freed on the thread that allocated it
        // Everything before the next chunk's start is final.
        const size_t until = c + 1 < nc ? chunks[c + 1].start : n, count = until - base;
        for (size_t o = 0; o < no; o++) {
            out[o].resize(2 * count);
            float peak = sum.peaks[o];
            for (size_t k = 0; k < count; k++) {
                const float a = acc[o][2 * k] / wsum[k], b = acc[o][2 * k + 1] / wsum[k];
                out[o][2 * k] = a;
                out[o][2 * k + 1] = b;
                peak = std::max(peak, std::max(std::fabs(a), std::fabs(b)));
            }
            sum.peaks[o] = peak;
            acc[o].erase(acc[o].begin(), acc[o].begin() + std::ptrdiff_t(2 * count));
        }
        wsum.erase(wsum.begin(), wsum.begin() + std::ptrdiff_t(count));
        if (sink) sink(base, count, out);
        base = until;
        relieve_memory_pressure();
    }
    return sum;
}

} // namespace

Summary separate_stream(const Stereo & mix, const Model & model, const Options & opt, const StemSink & sink,
                        const Progress & progress) {
    relieve_memory_pressure();  // what decoding the song freed, before the workers allocate
    try {
        Summary sum = run_pipeline(mix, model, opt, sink, progress);
        release_free_memory();
        return sum;
    } catch (...) {
        release_free_memory();
        throw;
    }
}

Result separate(const Audio & audio, const Model & model, const Options & opt, const Progress & progress) {
    const size_t no = plan_stems(model.info(), opt.stems).outputs.size();
    const Stereo mix = to_stereo_44k(audio, progress);
    const size_t n = mix.frames();
    Result res;
    res.stems.resize(no);
    for (Audio & s : res.stems) {
        s.sample_rate = kSampleRate;
        s.channels = 2;
        s.samples.assign(2 * n, 0.f);
    }
    static_cast<Summary &>(res) = separate_stream(
        mix, model, opt,
        [&](size_t start, size_t count, const std::vector<std::vector<float>> & stems) {
            for (size_t o = 0; o < no; o++) std::copy(stems[o].begin(), stems[o].begin() + std::ptrdiff_t(2 * count), res.stems[o].samples.begin() + std::ptrdiff_t(2 * start));
        },
        progress);
    res.mix.sample_rate = kSampleRate;
    res.mix.channels = 2;
    res.mix.samples.resize(2 * n);
    for (size_t i = 0; i < n; i++) {
        res.mix.samples[2 * i] = mix.l[i];
        res.mix.samples[2 * i + 1] = mix.r[i];
    }
    return res;
}

// ---------------------------------------------------------------------------
// WAV in pieces
// ---------------------------------------------------------------------------

namespace {

int bytes_per_sample(backtrack::WavFormat f) {
    return f == backtrack::WavFormat::pcm16 ? 2 : f == backtrack::WavFormat::pcm24 ? 3 : 4;
}

void put_u16(std::vector<uint8_t> & b, uint32_t v) {
    b.push_back(uint8_t(v));
    b.push_back(uint8_t(v >> 8));
}

void put_u32(std::vector<uint8_t> & b, uint32_t v) {
    put_u16(b, v & 0xffff);
    put_u16(b, v >> 16);
}

} // namespace

std::vector<uint8_t> wav_header(size_t frames, backtrack::WavFormat format) {
    const uint32_t bps = uint32_t(bytes_per_sample(format)), channels = 2;
    if (frames > (0xffffffffull - 36) / (channels * bps)) throw BadInput("the stems are too long for a WAV file");
    const uint32_t data_bytes = uint32_t(frames * channels * bps);
    std::vector<uint8_t> b;
    b.insert(b.end(), {'R', 'I', 'F', 'F'});
    put_u32(b, 36 + data_bytes);
    b.insert(b.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    put_u32(b, 16);
    put_u16(b, format == backtrack::WavFormat::float32 ? 3 : 1);
    put_u16(b, channels);
    put_u32(b, uint32_t(kSampleRate));
    put_u32(b, uint32_t(kSampleRate) * channels * bps);
    put_u16(b, channels * bps);
    put_u16(b, bps * 8);
    b.insert(b.end(), {'d', 'a', 't', 'a'});
    put_u32(b, data_bytes);
    return b;
}

size_t wav_size(size_t frames, backtrack::WavFormat format) { return 44 + frames * 2 * size_t(bytes_per_sample(format)); }

void wav_append(std::vector<uint8_t> & b, const float * x, size_t count, backtrack::WavFormat format) {
    const size_t at = b.size();
    b.resize(at + count * size_t(bytes_per_sample(format)));
    uint8_t * p = b.data() + at;
    for (size_t i = 0; i < count; i++) {
        if (format == backtrack::WavFormat::float32) {
            uint32_t v;
            std::memcpy(&v, &x[i], 4);
            for (int k = 0; k < 4; k++) *p++ = uint8_t(v >> (8 * k));
            continue;
        }
        const double c = std::max(-1.0, std::min(1.0, double(x[i])));
        if (format == backtrack::WavFormat::pcm16) {
            const uint16_t v = uint16_t(int16_t(std::lrint(c * 32767.0)));
            *p++ = uint8_t(v);
            *p++ = uint8_t(v >> 8);
        } else {
            const int32_t v = int32_t(std::lrint(c * 8388607.0));
            *p++ = uint8_t(v);
            *p++ = uint8_t(v >> 8);
            *p++ = uint8_t(v >> 16);
        }
    }
}

bool clips(float peak, backtrack::WavFormat format) { return format != backtrack::WavFormat::float32 && peak > 1.f; }

} // namespace explode

// Unit tests for Explode's pipeline (apps/explode): the stem plan, chunking, passes, threads,
// the fold-down, clipping and streaming WAV. Run with ctest or ./build/backtrack-explode-tests.
#include "explode.h"

#include "backtrack/audio.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <limits>
#include <random>
#include <string>
#include <vector>

namespace {

int g_failed = 0, g_passed = 0;

void check(bool ok, const std::string & what) {
    if (ok) g_passed++;
    else {
        g_failed++;
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    }
}

template <class E = std::exception, class F> void expect_throw(F && f, const std::string & what) {
    try {
        f();
        check(false, what + " (no exception)");
    } catch (const E &) {
        check(true, what);
    } catch (const std::exception & e) {
        check(false, what + " (wrong exception: " + e.what() + ")");
    }
}

constexpr double kPi = 3.14159265358979323846;
using backtrack::Spectrum;
using explode::Stereo;

// A stereo test signal: different tones left and right, some noise.
Stereo test_mix(double seconds, unsigned seed = 1, float amp = 0.3f) {
    std::mt19937 rng(seed);
    std::uniform_real_distribution<float> u(-0.1f, 0.1f);
    Stereo m;
    const size_t n = size_t(seconds * explode::kSampleRate);
    m.l.resize(n);
    m.r.resize(n);
    for (size_t i = 0; i < n; i++) {
        const double t = double(i) / explode::kSampleRate;
        m.l[i] = amp * float(std::sin(2 * kPi * 220 * t)) + u(rng);
        m.r[i] = amp * float(std::sin(2 * kPi * 330 * t + 1.0)) + u(rng);
    }
    return m;
}

backtrack::Audio to_audio(const Stereo & m) {
    backtrack::Audio a;
    a.sample_rate = explode::kSampleRate;
    a.channels = 2;
    a.samples.resize(2 * m.frames());
    for (size_t i = 0; i < m.frames(); i++) {
        a.samples[2 * i] = m.l[i];
        a.samples[2 * i + 1] = m.r[i];
    }
    return a;
}

// The stems of a run, kept in memory (interleaved), checking the sink's calls on the way.
struct Collected {
    std::vector<std::vector<float>> stems;
    explode::Summary summary;
    bool in_order = true;
};

Collected run(const Stereo & mix, const explode::Model & model, explode::Options opt, const backtrack::Progress & progress = {}) {
    Collected c;
    size_t expect = 0;
    c.summary = explode::separate_stream(
        mix, model, opt,
        [&](size_t start, size_t count, const std::vector<std::vector<float>> & stems) {
            if (start != expect) c.in_order = false;
            expect = start + count;
            c.stems.resize(stems.size());
            for (size_t o = 0; o < stems.size(); o++) {
                if (stems[o].size() < 2 * count) c.in_order = false;
                c.stems[o].insert(c.stems[o].end(), stems[o].begin(), stems[o].begin() + std::ptrdiff_t(2 * count));
            }
        },
        progress);
    if (expect != mix.frames()) c.in_order = false;
    return c;
}

const std::vector<float> & stem(const Collected & c, const char * name) {
    return c.stems[size_t(std::find(c.summary.names.begin(), c.summary.names.end(), name) - c.summary.names.begin())];
}

// Largest |sum of the stems - mix|.
float sum_error(const Collected & c, const Stereo & mix) {
    float err = 0;
    for (size_t i = 0; i < mix.frames(); i++) {
        float l = 0, r = 0;
        for (const auto & s : c.stems) {
            l += s[2 * i];
            r += s[2 * i + 1];
        }
        err = std::max(err, std::max(std::fabs(l - mix.l[i]), std::fabs(r - mix.r[i])));
    }
    return err;
}

float max_diff(const std::vector<float> & a, const std::vector<float> & b) {
    if (a.size() != b.size()) return std::numeric_limits<float>::infinity();
    float d = 0;
    for (size_t i = 0; i < a.size(); i++) d = std::max(d, std::fabs(a[i] - b[i]));
    return d;
}

// A linear test model with two stems. kMidSide: vocals = the mid (L+R)/2 in both channels,
// other = the side; it treats the channels alike, so every pass gives the same stems. kLeft:
// vocals = the left channel only, other = the right; a channel swap moves the vocals right.
class MockModel final : public explode::Model {
public:
    enum Kind { kMidSide, kLeft };
    explicit MockModel(Kind kind, int fail_on_call = -1) : kind_(kind), fail_on_call_(fail_on_call) {
        info_.id = "mock";
        info_.stems = {"vocals", "other"};
        info_.chunk_seconds = 2.0;
        info_.overlap_seconds = 0.5;
    }
    const explode::ModelInfo & info() const override { return info_; }
    void separate(const Spectrum & in_l, const Spectrum & in_r, int frames, int bins, std::vector<Spectrum> & out_l,
                  std::vector<Spectrum> & out_r, const backtrack::Progress & progress) const override {
        if (calls_++ == fail_on_call_) throw std::runtime_error("mock model failure");
        progress.check();
        const size_t cells = size_t(frames) * size_t(bins);
        out_l.assign(2, Spectrum(cells));
        out_r.assign(2, Spectrum(cells));
        for (size_t i = 0; i < cells; i++) {
            if (kind_ == kMidSide) {
                const auto mid = 0.5f * (in_l[i] + in_r[i]), side = 0.5f * (in_l[i] - in_r[i]);
                out_l[0][i] = mid;
                out_r[0][i] = mid;
                out_l[1][i] = side;
                out_r[1][i] = -side;
            } else {
                out_l[0][i] = in_l[i];
                out_r[1][i] = in_r[i];
            }
        }
    }

private:
    explode::ModelInfo info_;
    Kind kind_;
    int fail_on_call_;
    mutable std::atomic<int> calls_{0};
};

// The placeholder without its equivariant flag, so every pass is computed.
class AllPasses final : public explode::Model {
public:
    AllPasses() : inner_(explode::make_placeholder()), info_(inner_->info()) { info_.equivariant = false; }
    const explode::ModelInfo & info() const override { return info_; }
    void separate(const Spectrum & in_l, const Spectrum & in_r, int frames, int bins, std::vector<Spectrum> & out_l,
                  std::vector<Spectrum> & out_r, const backtrack::Progress & progress) const override {
        inner_->separate(in_l, in_r, frames, bins, out_l, out_r, progress);
    }

private:
    std::unique_ptr<explode::Model> inner_;
    explode::ModelInfo info_;
};

void test_passes() {
    const Stereo mix = test_mix(5.0);
    {
        MockModel model(MockModel::kMidSide);
        explode::Options opt;
        opt.passes = 1;
        const Collected one = run(mix, model, opt);
        opt.passes = 4;
        const Collected four = run(mix, model, opt);
        check(four.summary.passes == 4 && four.summary.passes_computed == 4, "a model that is not equivariant computes every pass");
        check(max_diff(one.stems[0], four.stems[0]) < 1e-5f && max_diff(one.stems[1], four.stems[1]) < 1e-5f,
              "mid/side model: 1 and 4 passes (flip, swap) agree");
        float err = 0;
        const auto & v = stem(four, "vocals");
        for (size_t i = 0; i < mix.frames(); i++) {
            const float mid = 0.5f * (mix.l[i] + mix.r[i]);
            err = std::max(err, std::max(std::fabs(v[2 * i] - mid), std::fabs(v[2 * i + 1] - mid)));
        }
        check(err < 1e-5f, "mid/side model: the vocals are the mid, in both channels, after flip and swap are undone");
        check(sum_error(four, mix) < 1e-5f && four.in_order, "mid/side model: stems sum to the mix");
    }
    {
        MockModel model(MockModel::kLeft);
        explode::Options opt;
        opt.passes = 1;
        const Collected one = run(mix, model, opt);
        float e1 = 0;
        for (size_t i = 0; i < mix.frames(); i++)
            e1 = std::max(e1, std::max(std::fabs(stem(one, "vocals")[2 * i] - mix.l[i]), std::fabs(stem(one, "vocals")[2 * i + 1])));
        check(e1 < 1e-5f, "left model, one pass: the vocals are the left channel, in the left channel");
        for (int passes : {2, 4}) {
            opt.passes = passes;
            const Collected c = run(mix, model, opt);
            // Half the passes are swapped: their vocals are the right channel, put back on the right.
            float e = 0;
            for (size_t i = 0; i < mix.frames(); i++)
                e = std::max(e, std::max(std::fabs(stem(c, "vocals")[2 * i] - 0.5f * mix.l[i]),
                                         std::fabs(stem(c, "vocals")[2 * i + 1] - 0.5f * mix.r[i])));
            check(e < 1e-5f, "left model, " + std::to_string(passes) + " passes: swapped passes' stems land back in the right channel");
            check(sum_error(c, mix) < 1e-5f, "left model, " + std::to_string(passes) + " passes: stems sum to the mix");
        }
    }
    {   // The placeholder ignores polarity and channel order, which is why it computes one pass.
        AllPasses all;
        explode::Options opt;
        opt.passes = 1;
        opt.chunk_seconds = 2.5;
        const Collected one = run(mix, all, opt);
        opt.passes = 4;
        const Collected four = run(mix, all, opt);
        float d = 0;
        for (size_t o = 0; o < one.stems.size(); o++) d = std::max(d, max_diff(one.stems[o], four.stems[o]));
        check(d < 1e-6f, "placeholder: 4 passes give the stems of 1 (difference " + std::to_string(d) + ")");
        const auto placeholder = explode::make_placeholder();
        const Collected skipped = run(mix, *placeholder, opt);
        check(skipped.summary.passes == 4 && skipped.summary.passes_computed == 1, "placeholder: 4 passes asked, 1 computed");
        float d2 = 0;
        for (size_t o = 0; o < one.stems.size(); o++) d2 = std::max(d2, max_diff(one.stems[o], skipped.stems[o]));
        check(d2 == 0.f, "placeholder: the skipped passes change nothing");
    }
}

void test_stem_plan() {
    const auto placeholder = explode::make_placeholder();
    const explode::ModelInfo & info = placeholder->info();
    auto plan = explode::plan_stems(info, {" vocals", "drums ", "\tbass"});
    check(plan.outputs == std::vector<std::string>({"vocals", "drums", "bass", "other"}), "stem names are trimmed");
    plan = explode::plan_stems(info, {"instrumental"});
    check(plan.outputs == std::vector<std::string>({"instrumental"}) && plan.target == std::vector<int>({-1, 0, 0, 0}),
          "instrumental alone: the vocals are computed and left out");
    plan = explode::plan_stems(info, {"drums", "instrumental"});
    check(plan.outputs == std::vector<std::string>({"drums", "instrumental"}) && plan.target == std::vector<int>({-1, 0, 1, 1}),
          "drums + instrumental: instrumental holds bass and other, never the vocals");
    plan = explode::plan_stems(info, {"other"});
    check(plan.outputs == std::vector<std::string>({"other"}) && plan.target == std::vector<int>({-1, -1, -1, 0}),
          "other alone is the model's own other");
    plan = explode::plan_stems(info, {"vocals", "other"});
    check(plan.target == std::vector<int>({0, 1, 1, 1}), "vocals + other: other holds the rest");
    plan = explode::plan_stems(info, {"bass", "vocals"});
    check(plan.outputs == std::vector<std::string>({"bass", "vocals", "other"}), "the order asked for is kept");
    plan = explode::plan_stems(info, {" ", ""});
    check(plan.outputs == info.stems, "blank names: the default stems");

    // Against the full split: instrumental alone is the mix minus the vocals; other alone is other.
    const Stereo mix = test_mix(3.0, 3);
    explode::Options opt;
    const Collected all = run(mix, *placeholder, opt);
    opt.stems = {"instrumental"};
    const Collected inst = run(mix, *placeholder, opt);
    std::vector<float> minus_vocals(2 * mix.frames());
    for (size_t i = 0; i < mix.frames(); i++) {
        minus_vocals[2 * i] = mix.l[i] - stem(all, "vocals")[2 * i];
        minus_vocals[2 * i + 1] = mix.r[i] - stem(all, "vocals")[2 * i + 1];
    }
    check(inst.summary.names == std::vector<std::string>({"instrumental"}) && max_diff(inst.stems[0], minus_vocals) < 1e-5f,
          "instrumental alone = mix - vocals");
    float vocal_energy = 0;
    for (float v : stem(all, "vocals")) vocal_energy += v * v;
    check(vocal_energy > 1.f, "the test mix has vocals to leave out");
    opt.stems = {"other"};
    const Collected other = run(mix, *placeholder, opt);
    check(other.summary.names == std::vector<std::string>({"other"}) && max_diff(other.stems[0], stem(all, "other")) < 1e-5f,
          "other alone = the full split's other");
}

void test_options_and_chunks() {
    const auto placeholder = explode::make_placeholder();
    const explode::ModelInfo & info = placeholder->info();
    auto bad = [&](explode::Options o, const std::string & what) {
        expect_throw<backtrack::BadInput>([&] { explode::resolve_options(info, o); }, what);
    };
    explode::Options o;
    o.chunk_seconds = 1e15;
    bad(o, "--chunk 1e15 is refused (it overflowed and corrupted the heap)");
    o.chunk_seconds = 61;
    bad(o, "chunk over 60 s is refused");
    o.chunk_seconds = 1.9;
    bad(o, "chunk under 2 s is refused");
    o.chunk_seconds = -5;
    bad(o, "a negative chunk is refused");
    o.chunk_seconds = std::nan("");
    bad(o, "a NaN chunk is refused");
    o = {};
    o.overlap_seconds = 0.05;
    bad(o, "overlap under 0.1 s is refused");
    o.overlap_seconds = 10.5;
    bad(o, "overlap over half the chunk is refused");
    o = {};
    o.threads = -1;
    bad(o, "negative threads are refused");
    o.threads = explode::kMaxThreads + 1;
    bad(o, "too many threads are refused");
    o = {};
    o.passes = 5;
    bad(o, "5 passes are refused");
    const explode::Settings s = explode::resolve_options(info, {});
    check(s.chunk_seconds == info.chunk_seconds && s.overlap_seconds == info.overlap_seconds && s.threads >= 1,
          "chunking defaults come from the model");
    MockModel mock(MockModel::kMidSide);
    const explode::Settings ms = explode::resolve_options(mock.info(), {});
    check(ms.chunk_seconds == 2.0 && ms.overlap_seconds == 0.5, "a model's own chunk and overlap are used");

    // Layout: full-length chunks from 0 to the end, overlapping by at least the overlap.
    struct L { size_t n, chunk, overlap; };
    bool all_ok = true;
    for (const L & c : {L{1000, 300, 50}, L{301, 300, 50}, L{551, 300, 50}, L{549, 300, 50}, L{300, 300, 50}, L{10, 300, 50},
                        L{882000 * 3 + 17, 882000, 44100}, L{44100 * 600, 882000, 44100}}) {
        const auto ch = explode::chunk_layout(c.n, c.chunk, c.overlap);
        bool ok = ch.front().start == 0 && ch.back().end == c.n;
        for (size_t k = 0; k < ch.size(); k++) {
            ok = ok && ch[k].end - ch[k].start == std::min(c.n, c.chunk);
            if (k) ok = ok && ch[k].start > ch[k - 1].start && ch[k - 1].end >= ch[k].start + c.overlap;
        }
        if (c.n > c.chunk) ok = ok && ch.size() == (c.n - c.overlap + c.chunk - c.overlap - 1) / (c.chunk - c.overlap);
        if (!ok) std::fprintf(stderr, "  layout n=%zu chunk=%zu overlap=%zu\n", c.n, c.chunk, c.overlap);
        all_ok = all_ok && ok;
    }
    check(all_ok, "chunk layout: every chunk full length, the last ends at the song's end, overlaps >= the overlap");

    // Sums hold for awkward lengths, where the even spread makes overlaps longer than the ramp.
    for (double seconds : {2.01, 3.3, 7.77}) {
        const Stereo mix = test_mix(seconds, 5);
        explode::Options opt;
        opt.chunk_seconds = 2.0;
        opt.overlap_seconds = 0.3;
        opt.passes = 2;
        const Collected c = run(mix, *placeholder, opt);
        const float err = sum_error(c, mix);
        check(c.in_order && err < 1e-5f, "stems sum to the mix, " + std::to_string(seconds) + " s in " +
                                             std::to_string(c.summary.chunks) + " chunks (error " + std::to_string(err) + ")");
    }
}

void test_threads() {
    const auto placeholder = explode::make_placeholder();
    const Stereo mix = test_mix(9.0, 9);
    explode::Options opt;
    opt.chunk_seconds = 2.0;
    opt.overlap_seconds = 0.25;
    opt.threads = 1;
    const Collected one = run(mix, *placeholder, opt);
    opt.threads = 3;
    const Collected three = run(mix, *placeholder, opt);
    bool same = one.stems.size() == three.stems.size() && three.summary.threads == 3 && one.summary.threads == 1;
    for (size_t o = 0; same && o < one.stems.size(); o++) same = one.stems[o] == three.stems[o];
    check(same && three.in_order, "1 and 3 threads give identical stems");

    // A failing chunk stops the job with its error; cancelling stops it too, with no thread left behind.
    MockModel failing(MockModel::kMidSide, 2);
    opt.threads = 2;
    expect_throw<std::runtime_error>([&] { run(mix, failing, opt); }, "a model's error on one chunk ends the job");
    MockModel slow(MockModel::kMidSide);
    int checks = 0;
    backtrack::Progress cancel;
    cancel.cancelled = [&checks] { return ++checks > 3; };
    expect_throw<backtrack::Cancelled>([&] { run(mix, slow, opt, cancel); }, "cancelling stops a threaded job");
}

void test_mix_and_wav() {
    {   // 5.1: FL FR FC LFE BL BR.
        backtrack::Audio a;
        a.sample_rate = explode::kSampleRate;
        a.channels = 6;
        a.samples.assign(6 * 100, 0.f);
        auto fold = [&](int ch) {
            std::fill(a.samples.begin(), a.samples.end(), 0.f);
            for (size_t i = 0; i < 100; i++) a.samples[6 * i + size_t(ch)] = 1.f;
            const Stereo s = explode::to_stereo_44k(a);
            return std::make_pair(s.l[50], s.r[50]);
        };
        const auto c = fold(2), lfe = fold(3), fl = fold(0), br = fold(5);
        check(c.first > 0.2f && std::fabs(c.first - c.second) < 1e-6f, "5.1: the centre goes to both sides equally");
        check(lfe.first == 0.f && lfe.second == 0.f, "5.1: the LFE is left out");
        check(fl.first > 0.3f && fl.second == 0.f, "5.1: front left goes left only");
        check(br.second > 0.1f && br.first == 0.f && br.second < fl.first, "5.1: back right goes right, lower");
        std::fill(a.samples.begin(), a.samples.end(), 0.5f);
        a.samples[3] = 0.f;  // all but the LFE at 0.5 in the first frame: equal content keeps its level
        for (size_t i = 0; i < 100; i++) a.samples[6 * i + 3] = 0.f;
        const Stereo s = explode::to_stereo_44k(a);
        check(std::fabs(s.l[10] - 0.5f) < 1e-6f && std::fabs(s.r[10] - 0.5f) < 1e-6f, "5.1: the fold-down is normalised (no gain)");
    }
    {   // 3 channels: L R C.
        backtrack::Audio a;
        a.sample_rate = explode::kSampleRate;
        a.channels = 3;
        a.samples = {0.f, 0.f, 1.f};
        const Stereo s = explode::to_stereo_44k(a);
        check(s.frames() == 1 && s.l[0] == s.r[0] && s.l[0] > 0.f, "3 channels: the third is the centre");
    }
    {
        backtrack::Audio a;
        a.sample_rate = 96000;
        a.channels = 1;
        a.samples = {0.5f};
        expect_throw<backtrack::BadInput>([&] { explode::to_stereo_44k(a); }, "audio too short for one 44.1 kHz sample is refused");
    }
    {   // Clipping: stems past full scale are reported.
        const auto placeholder = explode::make_placeholder();
        const Stereo loud = test_mix(2.0, 4, 1.4f);
        const Collected c = run(loud, *placeholder, {});
        const float peak = *std::max_element(c.summary.peaks.begin(), c.summary.peaks.end());
        check(c.summary.mix_peak > 1.f && peak > 1.f, "a loud mix's peaks are reported past full scale");
        check(explode::clips(peak, backtrack::WavFormat::pcm16) && explode::clips(peak, backtrack::WavFormat::pcm24) &&
                  !explode::clips(peak, backtrack::WavFormat::float32) && !explode::clips(1.f, backtrack::WavFormat::pcm16),
              "pcm clips past full scale, float32 does not");
        const Collected quiet = run(test_mix(2.0, 4, 0.3f), *placeholder, {});
        check(*std::max_element(quiet.summary.peaks.begin(), quiet.summary.peaks.end()) < 1.f, "a quiet mix does not clip");
    }
    {   // Streaming WAV matches encode_wav byte for byte.
        backtrack::Audio a;
        a.sample_rate = explode::kSampleRate;
        a.channels = 2;
        a.samples = {0.f, 0.5f, -0.5f, 1.f, -1.f, 1.5f, -2.f, 0.25f, 1e-6f, -0.999f};
        bool same = true;
        for (auto f : {backtrack::WavFormat::pcm16, backtrack::WavFormat::pcm24, backtrack::WavFormat::float32}) {
            std::vector<uint8_t> b = explode::wav_header(a.frames(), f);
            explode::wav_append(b, a.samples.data(), 4, f);
            explode::wav_append(b, a.samples.data() + 4, a.samples.size() - 4, f);
            same = same && b == backtrack::encode_wav(a, f) && b.size() == explode::wav_size(a.frames(), f);
        }
        check(same, "WAV written in pieces matches encode_wav (pcm16, pcm24, float32)");
    }
    {   // The in-memory result matches the stream.
        const auto placeholder = explode::make_placeholder();
        const Stereo mix = test_mix(2.5, 6);
        explode::Options opt;
        opt.stems = {"vocals", "instrumental"};
        const explode::Result r = explode::separate(to_audio(mix), *placeholder, opt);
        const Collected c = run(mix, *placeholder, opt);
        check(r.names == c.summary.names && r.stems.size() == 2 && r.stems[0].samples == c.stems[0] && r.stems[1].samples == c.stems[1] &&
                  r.mix.samples == to_audio(mix).samples,
              "separate() in memory matches separate_stream()");
    }
}

} // namespace

int main() {
    test_passes();
    test_stem_plan();
    test_options_and_chunks();
    test_threads();
    test_mix_and_wav();
    std::printf("explode tests passed: %d, failed: %d\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

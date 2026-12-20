// Unit tests for the parts that are easy to get silently wrong: file
// formats, the front end's bin placement, music parsing, and the placeholder
// pipeline end to end. Run with ctest or ./build/backtrack-tests.
#include "cli.h"
#include "explode.h"
#include "surveil.h"

#include "backtrack/audio.h"
#include "backtrack/base64.h"
#include "backtrack/fft.h"
#include "backtrack/ggml_util.h"
#include "backtrack/hcqt.h"
#include "backtrack/midi.h"
#include "backtrack/music.h"
#include "backtrack/stft.h"

#include "ggml-backend.h"
#include "ggml.h"
#include "gguf.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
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

template <class F> void expect_throw(F && f, const std::string & what) {
    try {
        f();
        check(false, what + " (no exception)");
    } catch (const std::exception &) {
        check(true, what);
    }
}

constexpr double kPi = 3.14159265358979323846;

std::vector<float> sine(double freq, double seconds, int rate, double amp = 0.5) {
    std::vector<float> x(size_t(seconds * rate));
    for (size_t i = 0; i < x.size(); i++) x[i] = float(amp * std::sin(2 * kPi * freq * double(i) / rate));
    return x;
}

// A harmonic tone (four partials) with a 10 ms attack.
void add_tone(std::vector<float> & x, int pitch, double start, double dur, int rate) {
    double f0 = 440.0 * std::pow(2.0, (pitch - 69) / 12.0);
    size_t i0 = size_t(start * rate), n = size_t(dur * rate);
    if (x.size() < i0 + n) x.resize(i0 + n);
    const double amps[] = {1.0, 0.5, 0.3, 0.2};
    for (size_t i = 0; i < n; i++) {
        double t = double(i) / rate, env = std::min(1.0, t / 0.01) * std::min(1.0, double(n - i) / (0.03 * rate)), s = 0;
        for (int k = 0; k < 4; k++) s += amps[k] * std::sin(2 * kPi * f0 * (k + 1) * t);
        x[i0 + i] += float(0.25 * env * s);
    }
}

void test_base64() {
    std::vector<uint8_t> data;
    for (int i = 0; i < 300; i++) data.push_back(uint8_t(i * 37));
    for (size_t n : {size_t(0), size_t(1), size_t(2), size_t(3), size_t(299)}) {
        std::vector<uint8_t> part(data.begin(), data.begin() + long(n));
        check(backtrack::base64_decode(backtrack::base64_encode(part)) == part, "base64 round trip " + std::to_string(n));
    }
    check(backtrack::base64_encode(std::vector<uint8_t>{'M', 'a'}) == "TWE=", "base64 padding");
    check(backtrack::base64_decode("data:audio/wav;base64,TWE=") == std::vector<uint8_t>{'M', 'a'}, "base64 data URI");
    expect_throw([] { backtrack::base64_decode("TW*E"); }, "base64 rejects bad characters");
}

void test_wav_and_resample() {
    backtrack::Audio a;
    a.sample_rate = 44100;
    a.channels = 2;
    std::vector<float> s = sine(440, 0.5, 44100);
    for (float v : s) { a.samples.push_back(v); a.samples.push_back(-v); }
    for (auto fmt : {backtrack::WavFormat::pcm16, backtrack::WavFormat::pcm24, backtrack::WavFormat::float32}) {
        std::vector<uint8_t> wav = backtrack::encode_wav(a, fmt);
        backtrack::Audio b = backtrack::decode_audio(wav.data(), wav.size());
        double err = 0;
        for (size_t i = 0; i < a.samples.size(); i++) err = std::max(err, double(std::fabs(a.samples[i] - b.samples[i])));
        check(b.sample_rate == 44100 && b.channels == 2 && b.frames() == a.frames() && err < 1e-4, "WAV round trip");
        std::vector<float> mono = backtrack::to_mono(b);
        check(std::fabs(mono[1000]) < 1e-4, "mono mix-down");
    }
    expect_throw([] { uint8_t junk[16] = {1, 2, 3}; backtrack::decode_audio(junk, sizeof junk); }, "unknown format rejected");

    // 1 kHz at 44.1 kHz -> 22.05 kHz keeps its frequency and level.
    std::vector<float> y = backtrack::resample(sine(1000, 1.0, 44100), 44100, 22050);
    check(y.size() == 22050, "resampled length");
    int crossings = 0;
    double peak = 0;
    for (size_t i = 2000; i + 1 < 20000; i++) {
        if ((y[i] < 0) != (y[i + 1] < 0)) crossings++;
        peak = std::max(peak, double(std::fabs(y[i])));
    }
    double freq = crossings / 2.0 / (18000.0 / 22050);
    check(std::fabs(freq - 1000) < 5, "resampled frequency " + std::to_string(freq));
    check(std::fabs(peak - 0.5) < 0.01, "resampled level " + std::to_string(peak));
    // Content above the new Nyquist is removed.
    std::vector<float> hi = backtrack::resample(sine(15000, 1.0, 44100), 44100, 22050);
    double rms = 0;
    for (size_t i = 2000; i < 20000; i++) rms += double(hi[i]) * hi[i];
    check(std::sqrt(rms / 18000) < 0.005, "anti-aliasing");
}

void test_hcqt() {
    backtrack::HcqtConfig cfg;
    check(std::fabs(cfg.bin_frequency(1) - 27.5) < 1e-9, "bin 1 is A0");
    check(std::fabs(cfg.bin_frequency(3 * 48 + 1) - 440) < 1e-6, "A4 bin");
    backtrack::Hcqt h = backtrack::compute_hcqt(sine(440, 2.0, 22050), cfg);
    check(h.n_frames == int(2.0 * 22050) / 256 + 1 && h.n_bins == 264 && h.n_harmonics == 8, "HCQT shape");
    const int t = h.n_frames / 2;
    auto argmax = [&](int ch) {
        int best = 0;
        for (int k = 0; k < h.n_bins; k++)
            if (h.at(ch, t, k) > h.at(ch, t, best)) best = k;
        return best;
    };
    const int a4 = 3 * (69 - 21) + 1;
    check(argmax(1) == a4, "harmonic 1 peaks at A4 (got bin " + std::to_string(argmax(1)) + ")");
    check(argmax(2) == a4 - 36, "harmonic 2 peaks an octave below (got " + std::to_string(argmax(2)) + ")");
    check(argmax(0) == a4 + 36, "harmonic 0.5 peaks an octave above (got " + std::to_string(argmax(0)) + ")");
    check(std::fabs(h.at(1, t, a4) - backtrack::normalise_magnitude(0.25f)) < 0.02, "full-level magnitude");
    check(h.at(1, t, a4 - 6) < h.at(1, t, a4) - 0.3f, "two semitones away is well down");
    // A low note, to exercise the decimated octaves.
    backtrack::Hcqt low = backtrack::compute_hcqt(sine(55, 3.0, 22050), cfg);
    int best = 0, tl = low.n_frames / 2;
    for (int k = 0; k < low.n_bins; k++)
        if (low.at(1, tl, k) > low.at(1, tl, best)) best = k;
    check(best == 3 * (33 - 21) + 1, "A1 lands in its bin (got " + std::to_string(best) + ")");
}

void test_music() {
    auto k = backtrack::parse_key("F# minor");
    check(k && k->tonic == 6 && k->minor() && k->sharps() == 3 && k->name() == "F# minor", "F# minor");
    auto bb = backtrack::parse_key("Bb");
    check(bb && bb->sharps() == -2 && bb->scale[3] && !bb->scale[4], "Bb major");
    check(backtrack::parse_key("Ebm") && backtrack::parse_key("Ebm")->name() == "Eb minor", "Ebm");
    check(backtrack::parse_key("D dorian") && backtrack::parse_key("D dorian")->sharps() == 0, "D dorian");
    check(!backtrack::parse_key("H major") && !backtrack::parse_key("C blues"), "bad keys rejected");
    auto c = backtrack::parse_chord("Am7/G");
    check(c && c->root == 9 && c->tones[9] && c->tones[0] && c->tones[4] && c->tones[7] && !c->tones[11], "Am7/G");
    check(!backtrack::parse_chord("N"), "N is no chord");
    std::vector<double> onsets;
    for (int i = 0; i < 16; i++) onsets.push_back(i * 0.5);
    auto tempo = backtrack::estimate_tempo(onsets);
    check(tempo && std::fabs(*tempo - 120) < 1, "tempo of a 120 BPM pulse");
    std::vector<backtrack::TimedNote> notes;
    for (int p : {57, 59, 60, 62, 64, 65, 67, 57, 60, 64}) notes.push_back({p, 0, 1});
    auto key = backtrack::estimate_key(notes);
    check(key && (*key == "A minor" || *key == "C major"), "key estimate " + key.value_or("none"));
}

void test_midi() {
    backtrack::MidiPart part;
    part.name = "bass";
    part.program = 33;
    part.notes = {{40, 0.0, 0.5, 100, {}}, {45, 0.5, 1.0, 90, {{0.0, 0.0}, {1.0, 100.0}}}};
    backtrack::MidiOptions mo;
    mo.tempo_bpm = 120;
    mo.key = "E minor";
    std::vector<uint8_t> m = backtrack::write_midi({part}, mo);
    check(m.size() > 14 && std::string(m.begin(), m.begin() + 4) == "MThd" && m[9] == 1 && m[11] == 2, "SMF header, 2 tracks");
    // Walk the second track's events.
    size_t pos = 14;
    auto be32 = [&](size_t p) { return uint32_t(m[p]) << 24 | uint32_t(m[p + 1]) << 16 | uint32_t(m[p + 2]) << 8 | m[p + 3]; };
    pos += 8 + be32(pos + 4);  // skip the conductor track
    check(std::string(m.begin() + long(pos), m.begin() + long(pos) + 4) == "MTrk", "note track");
    size_t end = pos + 8 + be32(pos + 4);
    pos += 8;
    long tick = 0;
    int ons = 0, offs = 0, program = -1, bends = 0;
    long first_off = -1;
    while (pos < end) {
        uint32_t delta = 0;
        while (m[pos] & 0x80) delta = (delta << 7) | (m[pos++] & 0x7f);
        delta = (delta << 7) | m[pos++];
        tick += long(delta);
        uint8_t st = m[pos];
        if (st == 0xff) { pos += 3 + m[pos + 2]; continue; }
        if ((st & 0xf0) == 0x90) { ons++; pos += 3; }
        else if ((st & 0xf0) == 0x80) { if (first_off < 0) first_off = tick; offs++; pos += 3; }
        else if ((st & 0xf0) == 0xc0) { program = m[pos + 1]; pos += 2; }
        else if ((st & 0xf0) == 0xe0) { bends++; pos += 3; }
        else pos += 3;
    }
    check(ons == 2 && offs == 2 && program == 33, "notes and program");
    check(first_off == 480, "0.5 s at 120 BPM is 480 ticks");
    check(bends == 3, "bend points plus reset");
}

void test_placeholder_pipeline() {
    std::string dev;
    ggml_backend_t backend = backtrack::init_backend("CPU", 2, &dev);
    auto model = surveil::Model::load(surveil::make_placeholder("pitched", "wired", 0), "placeholder", backend);
    check(model->spec().kind == "pitched" && model->spec().n_outputs == 88 && model->spec().placeholder, "placeholder spec");

    // C4 E4 G4 C5 at 44.1 kHz.
    backtrack::Audio audio;
    audio.sample_rate = 44100;
    audio.channels = 1;
    const int pitches[] = {60, 64, 67, 72};
    for (int i = 0; i < 4; i++) add_tone(audio.samples, pitches[i], 0.6 * i, 0.5, 44100);
    audio.samples.resize(audio.samples.size() + 44100 / 3);
    surveil::PickOptions opt;
    opt.source = "piano";
    surveil::Result r = surveil::transcribe(audio, *model, opt);
    bool ok = r.notes.size() == 4;
    for (size_t i = 0; ok && i < 4; i++)
        ok = r.notes[i].pitch == pitches[i] && std::fabs(r.notes[i].start - 0.6 * double(i)) < 0.05 &&
             std::fabs(r.notes[i].end - (0.6 * double(i) + 0.5)) < 0.08 && r.notes[i].confidence > 0.5;
    check(ok, "placeholder transcribes C4 E4 G4 C5 (" + std::to_string(r.notes.size()) + " notes)");
    nlohmann::json j = surveil::result_json(r, false);
    check(j["notes"].size() == r.notes.size() && j["notes"][0]["program"] == 0 && j["key"] == "C major", "response JSON");

    // Monophonic best path and the bass range.
    opt.source = "bass";
    backtrack::Audio bass;
    bass.sample_rate = 22050;
    bass.channels = 1;
    add_tone(bass.samples, 40, 0.0, 0.8, 22050);
    add_tone(bass.samples, 47, 0.8, 0.8, 22050);
    surveil::Result rb = surveil::transcribe(bass, *model, opt);
    check(rb.notes.size() == 2 && rb.notes[0].pitch == 40 && rb.notes[1].pitch == 47 && rb.notes[0].program == 33,
          "monophonic bass (" + std::to_string(rb.notes.size()) + " notes)");

    // The GGUF round trip gives the same model.
    std::string path = (std::filesystem::temp_directory_path() / "backtrack-test-placeholder.gguf").string();
    check(surveil::make_placeholder("pitched", "random", 7)->save(path), "save GGUF");
    auto saved = surveil::Model::load(backtrack::GgufFile::open(path), "file", backend);
    auto again = surveil::Model::load(surveil::make_placeholder("pitched", "random", 7), "mem", backend);
    backtrack::Hcqt h = backtrack::compute_hcqt(sine(220, 1.0, 22050), saved->spec().front);
    surveil::Activations a1 = saved->run(h, {}, 0, 1), a2 = again->run(h, {}, 0, 1);
    check(a1.note == a2.note && a1.contour == a2.contour, "GGUF round trip is exact");
    std::filesystem::remove(path);

    // Cancellation stops the run.
    backtrack::Progress cancel;
    cancel.cancelled = [] { return true; };
    expect_throw([&] { saved->run(h, cancel, 0, 1); }, "cancellation");

    auto drums = surveil::Model::load(surveil::make_placeholder("drums", "wired", 0), "placeholder-drums", backend);
    check(drums->spec().n_outputs == 7 && drums->spec().class_notes[0] == 36, "drum placeholder");
    model.reset();
    saved.reset();
    again.reset();
    drums.reset();
    ggml_backend_free(backend);
}

// A copy of a model with extra tensors (zeros), for the graph's shape checks.
std::unique_ptr<backtrack::GgufFile> with_tensors(const backtrack::GgufFile & src,
                                                   const std::vector<std::pair<std::string, std::vector<int64_t>>> & extra) {
    ggml_init_params p{size_t(32) << 20, nullptr, false};
    ggml_context * ctx = ggml_init(p);
    gguf_context * g = gguf_init_empty();
    gguf_set_kv(g, src.gguf());
    for (int64_t i = 0; i < gguf_get_n_tensors(src.gguf()); i++) {
        ggml_tensor * s = ggml_get_tensor(src.tensors(), gguf_get_tensor_name(src.gguf(), i));
        ggml_tensor * t = ggml_dup_tensor(ctx, s);
        ggml_set_name(t, ggml_get_name(s));
        std::memcpy(t->data, s->data, ggml_nbytes(s));
        gguf_add_tensor(g, t);
    }
    for (auto & [name, ne] : extra) {
        ggml_tensor * t = ggml_new_tensor(ctx, GGML_TYPE_F32, int(ne.size()), ne.data());
        ggml_set_name(t, name.c_str());
        std::memset(t->data, 0, ggml_nbytes(t));
        gguf_add_tensor(g, t);
    }
    return backtrack::GgufFile::adopt(g, ctx, "test");
}

void test_drum_layouts() {
    ggml_backend_t backend = backtrack::init_backend("CPU", 2, nullptr);
    auto shared = surveil::Model::load(surveil::make_placeholder("drums", "random", 1), "shared", backend);
    check(shared->spec().receptive_radius == 3, "T0 drum head: receptive radius 3");
    auto temporal_file = [] { return surveil::make_placeholder("drums", "random", 1, "temporal"); };
    auto temporal = surveil::Model::load(temporal_file(), "temporal", backend);
    check(temporal->spec().receptive_radius == 12 && temporal->spec().n_outputs == 7, "temporal drum head: radius 12");
    expect_throw([&] { surveil::make_placeholder("pitched", "random", 1, "temporal"); }, "temporal head is drums only");

    // Optional layers: a third temporal conv loads and widens the radius;
    // a gap in the trunk, a wrong channel count or a missing bias does not.
    auto deeper = surveil::Model::load(with_tensors(*temporal_file(), {{"tconv3.weight", {1, 9, 32, 32}}, {"tconv3.bias", {32}}}),
                                       "deeper", backend);
    check(deeper->spec().receptive_radius == 16, "tconv3 adds its radius");
    expect_throw([&] { surveil::Model::load(with_tensors(*temporal_file(), {{"conv4.weight", {3, 3, 8, 8}}, {"conv4.bias", {8}}}), "x", backend); },
                 "a trunk layer after a gap is rejected");
    expect_throw([&] { surveil::Model::load(with_tensors(*temporal_file(), {{"tconv3.weight", {1, 9, 16, 32}}, {"tconv3.bias", {32}}}), "x", backend); },
                 "tconv3 reading the wrong channel count is rejected");
    expect_throw([&] { surveil::Model::load(with_tensors(*temporal_file(), {{"tconv3.weight", {1, 9, 32, 32}}}), "x", backend); },
                 "tconv3 without a bias is rejected");
    expect_throw([&] { surveil::Model::load(with_tensors(*temporal_file(), {{"tconv3.weight", {3, 9, 32, 32}}, {"tconv3.bias", {32}}}), "x", backend); },
                 "a temporal conv wider than one bin is rejected");

    // Chunking: frames away from the clip edges do not depend on where the
    // 512-frame chunks fall, so the context covers the receptive field.
    backtrack::Hcqt x;
    x.n_frames = 700;
    x.n_bins = 264;
    x.n_harmonics = 8;
    x.data.resize(size_t(8) * 700 * 264);
    std::mt19937 rng(3);
    std::uniform_real_distribution<float> u(0.0f, 1.0f);
    for (float & v : x.data) v = u(rng);
    backtrack::Hcqt tail = x;
    const int shift = 100, T2 = 600;
    tail.n_frames = T2;
    tail.data.resize(size_t(8) * T2 * 264);
    for (int h = 0; h < 8; h++)
        std::copy_n(&x.data[(size_t(h) * 700 + shift) * 264], size_t(T2) * 264, &tail.data[size_t(h) * T2 * 264]);
    surveil::Activations full = deeper->run(x, {}, 0, 1), part = deeper->run(tail, {}, 0, 1);
    const int r = deeper->spec().receptive_radius;
    bool same = true;
    for (int t = r; t < T2 - r && same; t++)
        for (int c = 0; c < 7; c++) same = same && part.onset[size_t(t) * 7 + c] == full.onset[size_t(t + shift) * 7 + c];
    check(same, "likelihoods do not depend on the chunk boundaries");

    // The training code's outputs: activations JSON and the HCQT as .npy.
    nlohmann::json j = surveil::activations_json(full, deeper->spec());
    check(j["kind"] == "drums" && j["frames"] == 700 && j["onset"].size() == 700 && j["onset"][0].size() == 7 &&
              j["receptive_radius"] == 16 && j["class_notes"][0] == 36 && !j.contains("note"),
          "activations JSON (drums)");
    check(j["onset"][5][2].get<float>() == full.onset[5 * 7 + 2], "activations JSON keeps float values exactly");
    std::vector<uint8_t> npy = surveil::hcqt_npy(x);
    std::string head(npy.begin() + 10, npy.begin() + 10 + (npy[8] | npy[9] << 8));
    check(npy[0] == 0x93 && head.find("'shape': (8, 700, 264)") != std::string::npos && (10 + head.size()) % 64 == 0 &&
              npy.size() == 10 + head.size() + x.data.size() * 4,
          "HCQT .npy header and size");
    float v0;
    std::memcpy(&v0, &npy[10 + head.size()], 4);
    check(v0 == x.data[0], "HCQT .npy data");

    shared.reset();
    temporal.reset();
    deeper.reset();
    ggml_backend_free(backend);
}

void test_context() {
    nlohmann::json ctx = {{"key", "A minor"}, {"tempo", 96}, {"chords", {{{"symbol", "Am"}, {"start", 0}, {"end", 2}}}}, {"program", 5}};
    surveil::SongContext c = surveil::parse_context(ctx);
    check(c.key && c.key->name() == "A minor" && c.tempo && *c.tempo == 96 && c.chords.size() == 1 && c.program == 5, "context parsed");
    expect_throw([] { surveil::parse_context({{"key", "Q"}}); }, "bad key is a 400");
    expect_throw([] { surveil::parse_context({{"tempo", -1}}); }, "bad tempo is a 400");
    expect_throw([] { surveil::parse_context({{"program", 300}}); }, "bad program is a 400");
    surveil::SongContext r = surveil::parse_context({{"pitch_range", {40, 64}}, {"monophonic", false}});
    check(r.pitch_range && r.pitch_range->first == 40 && r.pitch_range->second == 64 && r.monophonic == false,
          "pitch range and monophonic parsed");
    expect_throw([] { surveil::parse_context({{"pitch_range", {64, 40}}}); }, "reversed pitch range is a 400");
    expect_throw([] { surveil::parse_context({{"monophonic", "yes"}}); }, "non-boolean monophonic is a 400");
}

// The STFT gives the signal back, and Explode's stems sum to the mix whatever the input's
// rate, channel count and length, over chunk boundaries and averaged passes.
void test_stft_and_explode() {
    std::mt19937 rng(7);
    std::uniform_real_distribution<float> u(-0.5f, 0.5f);
    for (size_t len : {size_t(1), size_t(700), size_t(44100)}) {
        std::vector<float> l(len), r(len), bl(len), br(len);
        for (size_t i = 0; i < len; i++) { l[i] = u(rng); r[i] = u(rng); }
        backtrack::Stft stft(2048, 512);
        backtrack::Spectrum sl, sr;
        stft.forward(l.data(), r.data(), len, sl, sr);
        stft.inverse(sl, sr, len, bl.data(), br.data());
        float err = 0;
        for (size_t i = 0; i < len; i++) err = std::max(err, std::max(std::fabs(bl[i] - l[i]), std::fabs(br[i] - r[i])));
        check(err < 1e-5f, "STFT round trip, " + std::to_string(len) + " samples (error " + std::to_string(err) + ")");
    }
    {   // A real sine lands in its bin, in the left channel only.
        const size_t len = 8192;
        std::vector<float> l(len), r(len, 0.f);
        for (size_t i = 0; i < len; i++) l[i] = std::sin(2.0 * 3.14159265358979 * 64 * i / 2048.0);
        backtrack::Stft stft(2048, 512);
        backtrack::Spectrum sl, sr;
        stft.forward(l.data(), r.data(), len, sl, sr);
        const size_t mid = size_t(stft.frames(len) / 2) * size_t(stft.bins());
        int peak = 0;
        for (int k = 1; k < stft.bins(); k++) if (std::abs(sl[mid + k]) > std::abs(sl[mid + peak])) peak = k;
        float right = 0;
        for (int k = 0; k < stft.bins(); k++) right = std::max(right, std::abs(sr[mid + k]));
        check(peak == 64 && right < 1e-3f, "STFT: a sine in its bin, the other channel silent");
    }

    explode::Registry reg;
    const explode::Model & model = reg.get("");
    const explode::ModelInfo & info = model.info();
    auto plan = explode::plan_stems(info, {});
    check(plan.outputs == info.stems, "default stems are the model's");
    plan = explode::plan_stems(info, {"vocals", "instrumental"});
    check(plan.outputs == std::vector<std::string>({"vocals", "instrumental"}) && plan.target == std::vector<int>({0, 1, 1, 1}),
          "vocals + instrumental: everything else is instrumental");
    plan = explode::plan_stems(info, {"drums", "drums"});
    check(plan.outputs == std::vector<std::string>({"drums", "other"}), "a stem asked for alone gets an 'other' with the rest");
    expect_throw([&] { explode::plan_stems(info, {"other", "instrumental"}); }, "other and instrumental together are a 400");
    expect_throw([&] { explode::plan_stems(info, {"kazoo"}); }, "an unknown stem is a 400");
    expect_throw([&] { reg.get("nope"); }, "an unknown model is a 404");

    struct Case { int rate, channels; double seconds; int passes; std::vector<std::string> stems; };
    for (const Case & c : {Case{44100, 2, 5.5, 2, {}}, Case{22050, 1, 3.0, 1, {"vocals", "instrumental"}},
                           Case{48000, 3, 1.0, 4, {"bass"}}, Case{44100, 2, 0.01, 1, {}}}) {
        backtrack::Audio a;
        a.sample_rate = c.rate;
        a.channels = c.channels;
        a.samples.resize(size_t(c.seconds * c.rate) * size_t(c.channels));
        for (size_t i = 0; i < a.samples.size(); i++) {
            const double t = double(i / size_t(c.channels)) / c.rate;
            a.samples[i] = 0.3f * float(std::sin(2 * 3.14159265358979 * (110 + 220 * (i % size_t(c.channels))) * t)) + 0.1f * u(rng);
        }
        explode::Options opt;
        opt.stems = c.stems;
        opt.passes = c.passes;
        opt.chunk_seconds = 2.0;  // several chunks, so the crossfades are tested
        opt.overlap_seconds = 0.5;
        explode::Result res = explode::separate(a, model, opt);
        float err = 0, energy = 0;
        bool shaped = res.mix.sample_rate == explode::kSampleRate && res.mix.channels == 2;
        for (const auto & s : res.stems) shaped = shaped && s.samples.size() == res.mix.samples.size() && s.channels == 2;
        for (size_t i = 0; shaped && i < res.mix.samples.size(); i++) {
            float sum = 0;
            for (const auto & s : res.stems) sum += s.samples[i];
            err = std::max(err, std::fabs(sum - res.mix.samples[i]));
            energy += res.mix.samples[i] * res.mix.samples[i];
        }
        const std::string what = std::to_string(c.rate) + " Hz x" + std::to_string(c.channels) + ", " + std::to_string(c.seconds) +
                                 " s, " + std::to_string(c.passes) + " passes, " + std::to_string(res.chunks) + " chunks";
        check(shaped && res.names.size() == res.stems.size(), "Explode stems are 44.1 kHz stereo, as long as the mix: " + what);
        check(shaped && err < 1e-4f, "Explode stems sum to the mix: " + what + " (error " + std::to_string(err) + ")");
        check(res.passes == c.passes && res.model == "placeholder" && energy > 0, "Explode result: " + what);
    }
    {   // A centred tone is mostly vocals; a low tone mostly bass.
        backtrack::Audio a;
        a.sample_rate = 44100;
        a.channels = 2;
        a.samples.resize(44100 * 2 * 2);
        for (size_t i = 0; i < a.samples.size() / 2; i++) {
            const double t = double(i) / 44100;
            const float v = 0.2f * float(std::sin(2 * 3.14159265358979 * 440 * t)), b = 0.2f * float(std::sin(2 * 3.14159265358979 * 55 * t));
            a.samples[2 * i] = v + b;
            a.samples[2 * i + 1] = v + b;
        }
        explode::Result res = explode::separate(a, model, {});
        auto energy = [&](const std::string & n) {
            const auto & s = res.stems[size_t(std::find(res.names.begin(), res.names.end(), n) - res.names.begin())].samples;
            double e = 0;
            for (float v : s) e += double(v) * v;
            return e;
        };
        const double total = energy("vocals") + energy("drums") + energy("bass") + energy("other");
        check(energy("vocals") > 0.3 * total && energy("bass") > 0.3 * total && energy("drums") < 0.1 * total,
              "Explode placeholder: a centred 440 Hz tone goes to vocals and 55 Hz to bass");
    }
}

// ---------------------------------------------------------------------------
// Hostile and odd input: audio headers that lie, malformed GGUF metadata,
// overlapping notes, command-line typos.
// ---------------------------------------------------------------------------

void put_le(std::vector<uint8_t> & b, uint64_t v, int bytes) {
    for (int i = 0; i < bytes; i++) b.push_back(uint8_t(v >> (8 * i)));
}

// An RF64 file whose ds64 chunk claims `claimed` stereo 16-bit frames at 384 kHz (about an
// hour) while the data chunk holds `present_bytes` of silence.
std::vector<uint8_t> rf64_bomb(uint64_t claimed, size_t present_bytes) {
    std::vector<uint8_t> b = {'R', 'F', '6', '4'};
    put_le(b, 0xffffffffu, 4);
    b.insert(b.end(), {'W', 'A', 'V', 'E', 'd', 's', '6', '4'});
    put_le(b, 28, 4);
    put_le(b, 0xffffffffffffull, 8);   // RIFF size
    put_le(b, claimed * 4, 8);         // data size
    put_le(b, claimed, 8);             // sample count
    put_le(b, 0, 4);                   // table length
    b.insert(b.end(), {'f', 'm', 't', ' '});
    put_le(b, 16, 4);
    put_le(b, 1, 2);                   // PCM
    put_le(b, 2, 2);                   // stereo
    put_le(b, 384000, 4);
    put_le(b, 384000 * 4, 4);
    put_le(b, 4, 2);
    put_le(b, 16, 2);
    b.insert(b.end(), {'d', 'a', 't', 'a'});
    put_le(b, 0xffffffffu, 4);         // "see ds64"
    b.resize(b.size() + present_bytes, 0);
    return b;
}

// A FLAC stream of CONSTANT subframes (mono, 16-bit, 44.1 kHz, 4096-sample blocks): a few
// bytes per block, so a tiny file can decode to any length. STREAMINFO's total is `declared`
// (0: unknown).
std::vector<uint8_t> constant_flac(int blocks, int16_t value, uint64_t declared) {
    struct Bits {
        std::vector<uint8_t> out;
        int used = 0;
        void put(uint64_t v, int n) {
            for (int i = n - 1; i >= 0; i--) {
                if (used == 0) out.push_back(0);
                out.back() |= uint8_t(((v >> i) & 1) << (7 - used));
                used = (used + 1) & 7;
            }
        }
    };
    auto crc8 = [](const uint8_t * d, size_t n) {
        uint8_t c = 0;
        for (size_t i = 0; i < n; i++) {
            c ^= d[i];
            for (int k = 0; k < 8; k++) c = uint8_t(c & 0x80 ? (c << 1) ^ 0x07 : c << 1);
        }
        return c;
    };
    auto crc16 = [](const uint8_t * d, size_t n) {
        uint16_t c = 0;
        for (size_t i = 0; i < n; i++) {
            c ^= uint16_t(d[i] << 8);
            for (int k = 0; k < 8; k++) c = uint16_t(c & 0x8000 ? (c << 1) ^ 0x8005 : c << 1);
        }
        return c;
    };
    Bits s;
    s.out = {'f', 'L', 'a', 'C', 0x80, 0, 0, 34};  // last metadata block: STREAMINFO, 34 bytes
    s.put(4096, 16);
    s.put(4096, 16);
    s.put(0, 24);
    s.put(0, 24);
    s.put(44100, 20);
    s.put(0, 3);   // channels - 1
    s.put(15, 5);  // bits per sample - 1
    s.put(declared, 36);
    for (int i = 0; i < 16; i++) s.put(0, 8);  // MD5 unknown
    for (int f = 0; f < blocks; f++) {
        Bits h;
        h.put(0x3ffe, 14);
        h.put(0, 2);    // reserved, fixed block size
        h.put(12, 4);   // 4096 samples
        h.put(9, 4);    // 44.1 kHz
        h.put(0, 4);    // mono
        h.put(4, 3);    // 16 bits
        h.put(0, 1);
        if (f < 0x80) h.put(uint64_t(f), 8);  // frame number, UTF-8 style
        else if (f < 0x800) { h.put(0xc0 | (f >> 6), 8); h.put(0x80 | (f & 0x3f), 8); }
        else { h.put(0xe0 | (f >> 12), 8); h.put(0x80 | ((f >> 6) & 0x3f), 8); h.put(0x80 | (f & 0x3f), 8); }
        h.put(crc8(h.out.data(), h.out.size()), 8);
        h.put(0, 8);    // subframe: CONSTANT, no wasted bits
        h.put(uint16_t(value), 16);
        uint16_t c = crc16(h.out.data(), h.out.size());
        h.put(c, 16);
        s.out.insert(s.out.end(), h.out.begin(), h.out.end());
    }
    return s.out;
}

void test_hostile_audio() {
    using clock = std::chrono::steady_clock;
    // The audit's 88-byte RF64 bomb: about an hour claimed, 8 bytes present. It used to
    // allocate the claimed 11 GB; now it is read for what it holds (too short) at once.
    std::vector<uint8_t> bomb = rf64_bomb(1380000000ull, 8);
    check(bomb.size() == 88, "RF64 bomb is 88 bytes");
    auto t0 = clock::now();
    expect_throw([&] { backtrack::decode_audio(bomb.data(), bomb.size()); }, "RF64 bomb rejected");
    check(std::chrono::duration<double>(clock::now() - t0).count() < 1.0, "RF64 bomb rejected quickly");
    // With real data behind the lie, only that data is decoded and reserved.
    std::vector<uint8_t> big = rf64_bomb(1380000000ull, 40000);
    backtrack::Audio a = backtrack::decode_audio(big.data(), big.size());
    check(a.frames() == 10000 && a.samples.capacity() <= (size_t(1) << 21), "RF64 claim: memory follows the data present");

    // Truncated, empty, header-only and one-sample WAVs.
    backtrack::Audio src;
    src.sample_rate = 22050;
    src.channels = 1;
    src.samples = sine(440, 1.0, 22050);
    std::vector<uint8_t> wav = backtrack::encode_wav(src);
    std::vector<uint8_t> cut(wav.begin(), wav.begin() + long(wav.size() / 2));
    backtrack::Audio half = backtrack::decode_audio(cut.data(), cut.size());
    check(half.frames() > 10000 && half.frames() < 12000, "truncated WAV decodes what is there");
    expect_throw([] { backtrack::decode_audio(nullptr, 0); }, "empty input rejected");
    expect_throw([&] { backtrack::decode_audio(wav.data(), 44); }, "header-only WAV rejected");
    backtrack::Audio one = src;
    one.samples.resize(1);
    std::vector<uint8_t> one_wav = backtrack::encode_wav(one);
    expect_throw([&] { backtrack::decode_audio(one_wav.data(), one_wav.size()); }, "one-sample WAV rejected (too short)");
    backtrack::Audio zero_rate = src;
    zero_rate.sample_rate = 0;
    std::vector<uint8_t> zr = backtrack::encode_wav(zero_rate);
    expect_throw([&] { backtrack::decode_audio(zr.data(), zr.size()); }, "sample rate 0 rejected");

    // The duration limit.
    expect_throw([&] { backtrack::decode_audio(wav.data(), wav.size(), 0.5); }, "WAV over the limit rejected");
    check(backtrack::decode_audio(wav.data(), wav.size(), 1.5).frames() == 22050, "WAV under the limit decodes");

    // FLAC: a real stream decodes; one longer than the limit is stopped at the limit (with or
    // without STREAMINFO saying so), not decoded to the end first.
    std::vector<uint8_t> flac = constant_flac(4, 8192, 4 * 4096);
    backtrack::Audio fa = backtrack::decode_audio(flac.data(), flac.size());
    check(fa.sample_rate == 44100 && fa.channels == 1 && fa.frames() == 4 * 4096 && std::fabs(fa.samples[100] - 0.25f) < 1e-6,
          "FLAC decodes (" + std::to_string(fa.frames()) + " frames)");
    std::vector<uint8_t> long_flac = constant_flac(30, 100, 0);  // 2.8 s, length not declared
    expect_throw([&] { backtrack::decode_audio(long_flac.data(), long_flac.size(), 1.0); }, "undeclared FLAC over the limit rejected");
    check(backtrack::decode_audio(long_flac.data(), long_flac.size(), 3.0).frames() == 30 * 4096, "undeclared FLAC under the limit decodes");
    std::vector<uint8_t> lying_flac = constant_flac(2, 100, 44100ull * 7200);  // claims two hours
    expect_throw([&] { backtrack::decode_audio(lying_flac.data(), lying_flac.size()); }, "FLAC declaring more than the limit rejected");
    expect_throw([] { std::vector<uint8_t> b = {'f', 'L', 'a', 'C', 0, 0}; backtrack::decode_audio(b.data(), b.size()); },
                 "truncated FLAC rejected");
    expect_throw([] { std::vector<uint8_t> b = {'I', 'D', '3', 0, 0, 0, 0, 0}; backtrack::decode_audio(b.data(), b.size()); },
                 "empty MP3 rejected");

    expect_throw([] { backtrack::next_pow2(std::numeric_limits<int>::max()); }, "next_pow2 refuses to overflow");
    check(backtrack::next_pow2(1000) == 1024 && backtrack::next_pow2(1) == 1, "next_pow2");
}

// A malformed GGUF fails to load with BadInput: never an abort, a hang or a huge allocation.
void test_malformed_gguf() {
    ggml_backend_t backend = backtrack::init_backend("CPU", 1);
    auto bad = [&](const std::string & kind, const std::string & what, const std::function<void(gguf_context *)> & edit) {
        auto f = surveil::make_placeholder(kind, "wired", 0);
        edit(f->gguf());
        try {
            surveil::Model::load(std::move(f), "bad", backend);
            check(false, what + " (loaded)");
        } catch (const backtrack::BadInput &) {
            check(true, what);
        }
    };
    const char * words[] = {"one", "two"};
    bad("pitched", "string array for audio.harmonics", [&](gguf_context * g) { gguf_set_arr_str(g, "audio.harmonics", words, 2); });
    bad("drums", "string array for audio.class_notes", [&](gguf_context * g) { gguf_set_arr_str(g, "audio.class_notes", words, 2); });
    bad("pitched", "audio.top_fraction near 0", [](gguf_context * g) { gguf_set_val_f32(g, "audio.top_fraction", 1e-30f); });
    bad("pitched", "negative audio.pitch_min", [](gguf_context * g) { gguf_set_val_i32(g, "audio.pitch_min", -5); });
    bad("pitched", "audio.pitch_min past MIDI", [](gguf_context * g) { gguf_set_val_i32(g, "audio.pitch_min", 100); });
    bad("pitched", "audio.sample_rate 0", [](gguf_context * g) { gguf_set_val_u32(g, "audio.sample_rate", 0); });
    bad("pitched", "huge audio.hop", [](gguf_context * g) { gguf_set_val_u32(g, "audio.hop", 4000000000u); });
    bad("pitched", "negative audio.fmin", [](gguf_context * g) { gguf_set_val_f32(g, "audio.fmin", -1.0f); });
    bad("pitched", "NaN audio.filter_scale", [](gguf_context * g) { gguf_set_val_f32(g, "audio.filter_scale", std::nanf("")); });
    bad("pitched", "string audio.hop", [](gguf_context * g) { gguf_set_val_str(g, "audio.hop", "256"); });
    bad("pitched", "huge audio.harmonics", [](gguf_context * g) {
        float h[] = {1.0f, 1e30f};
        gguf_set_arr_data(g, "audio.harmonics", GGUF_TYPE_FLOAT32, h, 2);
    });
    bad("drums", "audio.class_notes past 127", [](gguf_context * g) {
        int32_t n[] = {36, 38, 45, 42, 46, 49, 300};
        gguf_set_arr_data(g, "audio.class_notes", GGUF_TYPE_INT32, n, 7);
    });
    // GgufFile::numbers() reads numbers only.
    auto f = surveil::make_placeholder("pitched", "wired", 0);
    gguf_set_arr_str(f->gguf(), "audio.harmonics", words, 2);
    check(f->numbers("audio.harmonics").empty() && f->strings("audio.harmonics").size() == 2, "numbers() of a string array is empty");

    // Unreadable files.
    const std::filesystem::path dir = std::filesystem::temp_directory_path();
    const std::string empty = (dir / "backtrack-test-empty.gguf").string(), junk = (dir / "backtrack-test-junk.gguf").string();
    { std::ofstream(empty, std::ios::binary); }
    { std::ofstream(junk, std::ios::binary) << "GGUF" << std::string(64, '\x7f'); }
    expect_throw([&] { backtrack::GgufFile::open(empty, true); }, "empty GGUF rejected");
    expect_throw([&] { backtrack::GgufFile::open(junk, false); }, "junk GGUF rejected");
    std::filesystem::remove(empty);
    std::filesystem::remove(junk);
    ggml_backend_free(backend);
}

// Grid snapping never pulls a note into the previous note of the same pitch, chord spans are
// clamped, and the MIDI writer never sounds one pitch twice at once.
void test_note_overlaps() {
    surveil::ModelSpec spec;
    spec.kind = "pitched";
    spec.pitch_min = 60;
    surveil::Activations a;
    a.frames = 200;
    a.outputs = 1;
    a.bins = 3;
    a.frame_rate = 100;
    a.note.assign(200, 0.0f);
    a.onset.assign(200, 0.0f);
    a.offset.assign(200, 0.0f);
    for (int t = 0; t < 100; t++) a.note[size_t(t)] = 0.9f;
    a.onset[0] = a.onset[52] = 0.9f;  // a re-attack at 0.52 s, 20 ms after the 0.5 s grid line
    surveil::PickOptions opt;
    opt.source = "piano";
    opt.context.tempo = 120;
    std::vector<surveil::Note> notes = surveil::pick_notes(a, spec, opt);
    bool apart = notes.size() == 2;
    for (size_t i = 1; apart && i < notes.size(); i++) apart = notes[i].start >= notes[i - 1].end - 1e-9;
    check(apart, "grid snapping keeps same-pitch notes apart (" + std::to_string(notes.size()) + " notes)");

    // Chord spans far outside the audio, and cancellation during the priors.
    surveil::ChordSpan c;
    c.symbol = "C";
    c.chord = *backtrack::parse_chord("C");
    c.start = -1e300;
    c.end = 1e300;
    opt.context.chords = {c, c};
    check(surveil::pick_notes(a, spec, opt).size() == 2, "huge chord spans are clamped");
    backtrack::Progress stop;
    stop.cancelled = [] { return true; };
    expect_throw([&] { surveil::pick_notes(a, spec, opt, stop); }, "chord priors check for cancellation");

    // The writer, given overlapping notes of one pitch: no note-on while that pitch sounds.
    backtrack::MidiPart part;
    part.notes = {{60, 0.0, 0.6, 100, {}}, {60, 0.5, 1.0, 100, {}}, {60, 1.2, 1.5, 100, {}}, {60, 1.2, 1.4, 90, {}}};
    std::vector<uint8_t> m = backtrack::write_midi({part}, {});
    auto be32 = [&](size_t p) { return uint32_t(m[p]) << 24 | uint32_t(m[p + 1]) << 16 | uint32_t(m[p + 2]) << 8 | m[p + 3]; };
    size_t pos = 14;
    pos += 8 + be32(pos + 4);
    size_t end = pos + 8 + be32(pos + 4);
    pos += 8;
    bool sounding = false, valid = true;
    int ons = 0;
    while (pos < end) {
        while (m[pos] & 0x80) pos++;
        pos++;
        uint8_t st = m[pos];
        if (st == 0xff) { pos += 3 + m[pos + 2]; continue; }
        if ((st & 0xf0) == 0x90) { valid = valid && !sounding; sounding = true; ons++; }
        else if ((st & 0xf0) == 0x80) { valid = valid && sounding; sounding = false; }
        pos += (st & 0xf0) == 0xc0 ? 2 : 3;
    }
    check(valid && ons == 3 && !sounding, "MIDI writer keeps one pitch's notes apart (" + std::to_string(ons) + " note-ons)");
}

void test_cli_args() {
    std::vector<std::string> flags = {"--quiet", "--help"}, options = {"--format", "--output"};
    auto parse = [&](std::vector<std::string> words) {
        std::vector<char *> argv;
        for (std::string & w : words) argv.push_back(&w[0]);
        return backtrack::cli::parse_args(int(argv.size()), argv.data(), 1, flags, options);
    };
    backtrack::cli::Args a = parse({"app", "in.wav", "--format", "float32", "-o", "out", "--quiet"});
    check(a.positional == std::vector<std::string>{"in.wav"} && a.get("--format") == "float32" && a.get("--output") == "out" &&
              a.flag("--quiet"),
          "known options parse");
    expect_throw([&] { parse({"app", "in.wav", "--fromat", "float32"}); }, "unknown option is an error");
    expect_throw([&] { parse({"app", "in.wav", "--fromat=float32"}); }, "unknown --option=value is an error");
    expect_throw([&] { parse({"app", "-x", "in.wav"}); }, "unknown short option is an error");
    expect_throw([] { backtrack::cli::to_count("-1", "--max-queue", 0, 10); }, "negative count rejected");
    expect_throw([] { backtrack::cli::to_count("2.5", "--max-queue", 0, 10); }, "fractional count rejected");
    check(backtrack::cli::to_count("7", "--max-queue", 0, 10) == 7, "count parsed");
}

// Inputs fuzz/ found (fuzz/README.md): each one used to reach undefined behaviour or abort.
void test_fuzz_regressions() {
    // A float WAV may carry NaN and infinity: they decode as silence (they would spread through
    // the resampler and front end, and PCM output would convert NaN to an integer).
    backtrack::Audio f;
    f.sample_rate = 22050;
    f.channels = 1;
    f.samples = sine(440, 0.1, 22050);
    f.samples[10] = std::nanf("");
    f.samples[20] = std::numeric_limits<float>::infinity();
    f.samples[30] = -std::numeric_limits<float>::infinity();
    std::vector<uint8_t> fw = backtrack::encode_wav(f, backtrack::WavFormat::float32);
    backtrack::Audio fd = backtrack::decode_audio(fw.data(), fw.size());
    bool finite = true;
    for (float v : fd.samples) finite = finite && std::isfinite(v);
    check(finite && fd.samples[10] == 0 && fd.samples[20] == 0 && fd.samples[30] == 0 && fd.samples[11] == f.samples[11],
          "NaN and infinity in a float WAV decode as silence");

    // MS-ADPCM whose delta grows until nibble * delta overflowed 32 bits in dr_wav (patched,
    // third_party/dr_libs/README.md). The sanitizer build is what sees the overflow; here, the
    // samples stay in range.
    static const uint8_t adpcm[] = {
        0x52, 0x49, 0x46, 0x46, 0x74, 0x24, 0x00, 0x00, 0x57, 0x41, 0x56, 0x45, 0x66, 0x6d, 0x74, 0x20,
        0x32, 0x00, 0x00, 0x00, 0x02, 0x00, 0x02, 0x00, 0x44, 0xac, 0x00, 0x00, 0x80, 0x3e, 0x00, 0x00,
        0x00, 0x04, 0x04, 0x00, 0x20, 0x00, 0xf4, 0x03, 0x07, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x02,
        0x00, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x4c, 0x61, 0x76, 0x66, 0x36, 0x30, 0x2e, 0x31,
        0x36, 0x2e, 0x31, 0x30, 0x30, 0x00, 0x64, 0x61, 0x74, 0x61, 0x00, 0x24, 0x01, 0x00, 0x00, 0x00,
        0x10, 0x77, 0x08, 0x52, 0x61, 0x76, 0xc2, 0x4e, 0x4d, 0xa3, 0x11, 0xd9, 0x96, 0x08, 0xc8, 0x99,
        0x26, 0xfa, 0xaa, 0x6a, 0xd7, 0xe8, 0xac, 0x4a, 0x19, 0x0c
    };
    try {
        backtrack::Audio a = backtrack::decode_audio(adpcm, sizeof adpcm);
        bool in_range = true;
        for (float v : a.samples) in_range = in_range && v >= -1.0f && v <= 1.0f;
        check(in_range, "MS-ADPCM with a runaway delta decodes in range");
    } catch (const backtrack::BadInput &) {
        check(true, "MS-ADPCM with a runaway delta is refused");
    }

    // A GGUF header declaring a 4 TB tensor with no data behind it: ggml's reader would size an
    // allocation from the claim and abort when it failed. Both loaders refuse it first.
    ggml_init_params ip{};
    ip.mem_size = 4 * ggml_tensor_overhead();
    ip.no_alloc = true;
    ggml_context * tctx = ggml_init(ip);
    ggml_tensor * t = ggml_new_tensor_1d(tctx, GGML_TYPE_F32, int64_t(1) << 40);
    ggml_set_name(t, "w");
    gguf_context * g = gguf_init_empty();
    gguf_set_val_str(g, "general.architecture", "surveil-cnn");
    gguf_add_tensor(g, t);
    std::vector<uint8_t> head(gguf_get_meta_size(g));
    gguf_get_meta_data(g, head.data());
    head.resize(head.size() + 64, 0);
    gguf_free(g);
    ggml_free(tctx);
    expect_throw([&] { backtrack::GgufFile::open_memory(head.data(), head.size(), "huge.gguf"); },
                 "GGUF claiming a 4 TB tensor refused (memory)");
    const std::string path = (std::filesystem::temp_directory_path() / "backtrack-test-huge.gguf").string();
    { std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char *>(head.data()), std::streamsize(head.size())); }
    expect_throw([&] { backtrack::GgufFile::open(path, false); }, "GGUF claiming a 4 TB tensor refused (file)");
    check(backtrack::GgufFile::open(path, true) != nullptr, "its metadata alone still reads");
    std::filesystem::remove(path);

    // A tensor of shape (2^48 + 1, 0, 11010056): no elements, so ggml's reader accepts it, but
    // ggml_new_tensor skips the 0 when checking for overflow and asserts. Written by hand, since
    // ggml cannot make such a tensor.
    std::vector<uint8_t> zero = {'G', 'G', 'U', 'F'};
    put_le(zero, 3, 4);                       // version
    put_le(zero, 1, 8);                       // tensors
    put_le(zero, 0, 8);                       // key-value pairs
    put_le(zero, 1, 8);
    zero.push_back('w');                      // name "w"
    put_le(zero, 3, 4);                       // dimensions
    put_le(zero, (uint64_t(1) << 48) + 1, 8);
    put_le(zero, 0, 8);
    put_le(zero, 11010056, 8);
    put_le(zero, 0, 4);                       // F32
    put_le(zero, 0, 8);                       // offset
    zero.resize((zero.size() + 31) / 32 * 32, 0);
    expect_throw([&] { backtrack::GgufFile::open_memory(zero.data(), zero.size(), "zero.gguf"); },
                 "GGUF with a 0-dimension tensor ggml would overflow on refused");
    // Listing a models folder reads without the data, which still makes the tensors.
    const std::string zpath = (std::filesystem::temp_directory_path() / "backtrack-test-zero.gguf").string();
    { std::ofstream(zpath, std::ios::binary).write(reinterpret_cast<const char *>(zero.data()), std::streamsize(zero.size())); }
    expect_throw([&] { backtrack::GgufFile::open(zpath, true); }, "... and refused when only its metadata is read");
    std::filesystem::remove(zpath);
}

} // namespace

int main() {
    test_base64();
    test_wav_and_resample();
    test_hcqt();
    test_music();
    test_midi();
    test_context();
    test_placeholder_pipeline();
    test_drum_layouts();
    test_stft_and_explode();
    test_hostile_audio();
    test_malformed_gguf();
    test_note_overlaps();
    test_cli_args();
    test_fuzz_regressions();
    std::printf("passed: %d, failed: %d\n", g_passed, g_failed);
    return g_failed ? 1 : 0;
}

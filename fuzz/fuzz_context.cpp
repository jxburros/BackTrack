// libFuzzer harness: the song context of POST /transcribe, and everything it
// steers. Input: one byte choosing the source (and pitch bends), then the
// "context" JSON text ({"key", "tempo", "chords", "program", ...}).
//
// A context that parse_context() accepts drives note picking (key and chord
// priors, grid snapping to the tempo) over fixed activations with notes at
// several pitches, repeated ones close together among them; then the JSON
// and MIDI the server would send are built.

#include "model.h"
#include "notes.h"
#include "surveil.h"

#include "backtrack/hcqt.h"

#include "ggml-backend.h"
#include "ggml-cpu.h"
#include "ggml.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <memory>
#include <string>

namespace {

void quiet(ggml_log_level, const char *, void *) {}

// The placeholder models' specs: the shapes real models have.
const surveil::ModelSpec & spec_of(const std::string & kind) {
    static ggml_backend_t backend = [] {
        ggml_log_set(quiet, nullptr);
        return ggml_backend_cpu_init();
    }();
    static std::unique_ptr<surveil::Model> pitched =
        surveil::Model::load(surveil::make_placeholder("pitched", "wired", 0), "placeholder", backend);
    static std::unique_ptr<surveil::Model> drums =
        surveil::Model::load(surveil::make_placeholder("drums", "wired", 0), "placeholder-drums", backend);
    return kind == "drums" ? drums->spec() : pitched->spec();
}

// About 4.6 s of likelihoods: notes on a pattern of pitches (or drum
// classes), some starting just after the previous one on the same output.
surveil::Activations activations_for(const surveil::ModelSpec & spec) {
    surveil::Activations a;
    a.frames = 400;
    a.outputs = spec.n_outputs;
    a.bins = spec.front.n_bins;
    a.frame_rate = spec.frame_rate();
    const size_t n = size_t(a.frames) * size_t(a.outputs);
    a.onset.assign(n, 0.02f);
    a.note.assign(n, 0.02f);
    a.offset.assign(n, 0.02f);
    a.contour.assign(size_t(a.frames) * size_t(a.bins), 0.0f);
    int start = 3;
    for (int k = 0; start + 12 < a.frames; k++) {
        const int out = (k * 7 + (k % 3 == 0 ? 0 : 5)) % a.outputs;
        const int len = 6 + (k * 5) % 30;
        a.onset[size_t(start) * a.outputs + out] = 0.95f;
        for (int t = start; t < std::min(a.frames, start + len); t++) {
            a.note[size_t(t) * a.outputs + out] = 0.9f;
            const int bin = out * spec.front.bins_per_semitone + 1;
            if (bin < a.bins) a.contour[size_t(t) * a.bins + bin] = 0.8f;
        }
        if (start + len < a.frames) a.offset[size_t(start + len) * a.outputs + out] = 0.9f;
        start += (k % 4 == 3) ? len + 1 : len / 2 + 2;  // every fourth note follows right on
    }
    return a;
}

const surveil::Activations & activations(const std::string & kind) {
    static const surveil::Activations pitched = activations_for(spec_of("pitched"));
    static const surveil::Activations drums = activations_for(spec_of("drums"));
    return kind == "drums" ? drums : pitched;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t * data, size_t size) {
    if (size < 1) return 0;
    const std::vector<std::string> & sources = surveil::known_sources();
    const std::string source = sources[data[0] % sources.size()];
    const bool bends = (data[0] & 0x80) != 0;

    const nlohmann::json ctx = nlohmann::json::parse(data + 1, data + size, nullptr, false);
    if (ctx.is_discarded()) return 0;

    surveil::PickOptions options;
    try {
        options.context = surveil::parse_context(ctx);
    } catch (const std::exception &) {
        return 0;  // a 400 naming the field
    }
    options.source = source;
    options.pitch_bends = bends;

    const std::string kind = source == "drums" ? "drums" : "pitched";
    const surveil::ModelSpec & spec = spec_of(kind);
    const surveil::Activations & act = activations(kind);
    try {
        surveil::Result r;
        r.notes = surveil::pick_notes(act, spec, options);
        // Notes of one pitch never overlap, and every note lies in the audio.
        const double length = act.frames / act.frame_rate;
        for (size_t i = 0; i < r.notes.size(); i++) {
            const surveil::Note & a = r.notes[i];
            if (!(a.start >= 0 && a.end > a.start && a.end <= length + 1e-6)) std::abort();
            for (size_t j = i + 1; j < r.notes.size(); j++) {
                const surveil::Note & b = r.notes[j];
                if (a.pitch == b.pitch && a.start < b.end && b.start < a.end) std::abort();
            }
        }
        r.tempo = options.context.tempo;
        if (options.context.key) r.key = options.context.key->name();
        r.kind = spec.kind;
        r.source = source;
        r.model = "fuzz";
        r.seconds = length;
        surveil::result_json(r, bends).dump();
        surveil::result_midi(r, options);
    } catch (const std::exception &) {
    }
    return 0;
}

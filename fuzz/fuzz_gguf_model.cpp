// libFuzzer harness: model files. Input: the bytes of a .gguf file, as a
// models folder or Song Deck's model plugin (the WebAssembly build) supplies
// it. Surveil loads models lazily, so a bad file reaches the server on the
// first request that names it.
//
// GgufFile::open_memory reads the metadata and tensors (ggml's gguf reader);
// Model::load checks the metadata and every tensor's shape against the spec.
// Models that load are not run: one inference pass is a full chunk of
// convolutions (tens of seconds under the sanitizers), and running loaded
// models is what the unit tests and the training parity check cover.

#include "backtrack/ggml_util.h"
#include "model.h"

#include "ggml-backend.h"
#include "ggml-cpu.h"
#include "ggml.h"

#include <cstdint>
#include <cstdlib>
#include <exception>
#include <memory>

namespace {
void quiet(ggml_log_level, const char *, void *) {}

ggml_backend_t backend() {
    static ggml_backend_t b = [] {
        ggml_log_set(quiet, nullptr);  // gguf's reader reports every bad file on stderr
        return ggml_backend_cpu_init();
    }();
    return b;
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t * data, size_t size) {
    try {
        std::unique_ptr<backtrack::GgufFile> file = backtrack::GgufFile::open_memory(data, size, "fuzz.gguf");
        // The typed accessors on keys that hold anything (each checks the type first).
        file->numbers("audio.harmonics");
        file->numbers("audio.class_notes");
        file->strings("audio.stems");
        file->number("audio.sample_rate");
        file->str("general.architecture");
        file->flag("audio.placeholder");

        std::unique_ptr<surveil::Model> model = surveil::Model::load(std::move(file), "fuzz", backend());
        // What the server reads from a loaded model's spec.
        const surveil::ModelSpec & spec = model->spec();
        if (spec.n_outputs <= 0 || spec.front.n_bins <= 0 || spec.front.harmonics.empty() || spec.frame_rate() <= 0)
            std::abort();
    } catch (const std::exception &) {
    }
    return 0;
}

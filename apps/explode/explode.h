// BackTrack Explode: the stem separator's pipeline (docs/plans/explode.md).
//
//   decode -> 44.1 kHz stereo -> chunks with overlap -> per chunk and pass:
//   STFT -> model (a spectrum per stem) -> residual shared out -> grouped into the requested stems
//   -> inverse STFT -> crossfaded into the output, which is handed on as it is finished.
//
// The stems sum to the 44.1 kHz stereo mix (to float precision, within about 1e-6): the residual
// a model leaves is shared out bin by bin by the stems' power there, the STFT reconstructs
// exactly, and the chunks' crossfade weights are normalised to sum to one. The one exception is
// a request that leaves stems out on purpose (`instrumental` without `vocals`, `other` alone;
// see plan_stems).
#pragma once

#include "backtrack/audio.h"
#include "backtrack/common.h"
#include "backtrack/stft.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace explode {

inline constexpr int kDefaultPort = 8827;
inline constexpr const char * kAppName = "BackTrack Explode";
inline constexpr int kSampleRate = 44100;

// Chunking limits. A chunk's working memory grows with its length (about 200 MB per 20 s chunk
// in flight with the placeholder), so very long chunks are refused.
inline constexpr double kMinChunkSeconds = 2.0, kMaxChunkSeconds = 60.0, kMinOverlapSeconds = 0.1;
inline constexpr int kMaxThreads = 64;
inline constexpr int kDefaultThreads = 4;  // chunks in flight when Options::threads is 0 (at most the CPU count)

struct ModelInfo {
    std::string id, name, version, license = "MIT";
    std::vector<std::string> stems;            // what it makes by default, in the design's order
    std::vector<std::string> on_request_stems; // made only when asked for
    bool placeholder = false;
    // The settings it was made for (a GGUF model's metadata); Options can override the chunking.
    int n_fft = 2048, hop = 512;
    double chunk_seconds = 20.0, overlap_seconds = 1.0;
    // True when flipping the input's polarity or swapping its channels only flips or swaps the
    // stems (the placeholder's masks): extra passes would give the same stems, so one is computed.
    bool equivariant = false;
    // Chunks it may separate at once on separate threads; 0: any. A model that runs its own
    // threads (ggml) sets 1.
    int max_parallel = 0;
};

// A separation model: from one chunk's stereo spectrogram, an estimate of each stem's. The
// estimates need not add up; the pipeline shares out what they miss. separate() may be called
// from several threads at once (up to info().max_parallel).
class Model {
public:
    virtual ~Model() = default;
    virtual const ModelInfo & info() const = 0;
    // in_l/in_r: frames * bins (backtrack::Spectrum layout). Fill out_l/out_r with one spectrum
    // per info().stems entry, same layout. Call progress.check() between long steps.
    virtual void separate(const backtrack::Spectrum & in_l, const backtrack::Spectrum & in_r, int frames, int bins,
                          std::vector<backtrack::Spectrum> & out_l, std::vector<backtrack::Spectrum> & out_r,
                          const backtrack::Progress & progress) const = 0;
};

// The built-in placeholder (no training): soft masks from harmonic/percussive separation
// (median filters across time and frequency), the low band and how centred a bin is in the
// stereo field. Drums: percussive. Bass: harmonic, low. Vocals: harmonic, centred, 120 Hz-8 kHz.
// Other: the rest. Rough, but real stems that sum to the mix.
std::unique_ptr<Model> make_placeholder();

// The models Explode knows. S0 has only the built-in placeholder; trained GGUF separators
// (audio.task = separate) come with S2.
class Registry {
public:
    Registry();
    const std::vector<std::unique_ptr<Model>> & models() const { return models_; }
    // "" picks the default model; otherwise an id from models(). Throws NotFound.
    const Model & get(const std::string & id) const;

private:
    std::vector<std::unique_ptr<Model>> models_;
};

struct Options {
    std::vector<std::string> stems;            // empty: the model's default stems
    int passes = 1;                            // 1-4: plain, then flip + swap, flip, swap (averaged)
    double chunk_seconds = 0;                  // 0: the model's (20 s for the placeholder); else 2-60
    double overlap_seconds = 0;                // 0: the model's (1 s); else 0.1 s to half the chunk
    int threads = 0;                           // chunks separated at once; 0: up to kDefaultThreads
};

// Passes for Song Deck's `augment` flag.
inline constexpr int kAugmentPasses = 2;

// What each pass does to the input (and undoes on the output).
const char * pass_name(int pass);  // 0-based: "plain", "flip + swap", "flip", "swap"

// Options with the model's defaults filled in, checked (BadInput on anything out of range).
struct Settings {
    double chunk_seconds, overlap_seconds;
    int passes;                                // as asked (reported back)
    int passes_computed;                       // 1 for an equivariant model, else `passes`
    int threads;                               // the most chunks in flight
};
Settings resolve_options(const ModelInfo & model, const Options & options);

// The output stems for a request: the requested ones (names trimmed, checked against the
// model), in the order asked. The rest of the mix:
// - `other` or `instrumental` asked for with other stems holds the model stems not asked for;
//   asking for both is an error.
// - `instrumental` never holds the vocals: asked for without `vocals` (alone, say), the vocals
//   are computed and left out, so it is the mix minus the vocals.
// - `other` alone is the model's own `other` (the mix minus its vocals, drums and bass).
// - Otherwise, when nothing asked for can hold the rest, `other` is added with it, so the stems
//   still sum to the mix.
// Throws BadInput.
struct StemPlan {
    std::vector<std::string> outputs;
    std::vector<int> target;                   // per model stem: index into outputs, or -1 (left out)
};
StemPlan plan_stems(const ModelInfo & model, const std::vector<std::string> & requested);

// The input at 44.1 kHz stereo, one vector per channel. Mono is doubled. 3-8 channels are folded
// down from the standard WAV/FLAC layouts (L R C; FL FR BL BR; FL FR FC BL BR; 5.1; 6.1; 7.1):
// centre to both sides at -3 dB, surrounds to their side at -3 dB (a back centre to both at
// -6 dB), LFE left out, each side normalised by its gains so the fold cannot clip. More channels:
// even ones left, odd ones right, averaged. Takes the input by value so it is freed as soon as
// it is read. Throws BadInput on empty audio or audio too short to give one sample at 44.1 kHz.
struct Stereo {
    std::vector<float> l, r;
    size_t frames() const { return l.size(); }
};
Stereo to_stereo_44k(backtrack::Audio audio, const backtrack::Progress & progress = {});
// The same straight from the encoded bytes or a file: each decoded block is folded to stereo as
// it comes, so the song never exists interleaved (one copy of it in memory, not two).
Stereo decode_stereo_44k(const uint8_t * data, size_t size, double max_seconds,
                         const backtrack::Progress & progress = {});
Stereo load_stereo_44k(const std::string & path, double max_seconds, const backtrack::Progress & progress = {});

// The chunks a song of `frames` samples is cut into: `chunk` samples each (the whole song when
// shorter), overlapping by at least `overlap`, spread evenly so the first starts at 0 and the
// last ends at the song's end (no short last chunk).
struct Chunk {
    size_t start, end;
};
std::vector<Chunk> chunk_layout(size_t frames, size_t chunk, size_t overlap);

struct Summary {
    std::vector<std::string> names;            // the output stems, in order
    std::string model;
    bool placeholder = false;
    int passes = 1, passes_computed = 1, chunks = 0, threads = 1;
    size_t frames = 0;                         // per stem, as long as the mix
    double seconds = 0;
    std::vector<float> peaks;                  // per output stem: the largest |sample|
    float mix_peak = 0;                        // of the 44.1 kHz stereo mix
};

// Receives the stems as they are finished, in order and on the calling thread: frames
// [start, start + count) of every output stem, each interleaved stereo (2 * count floats).
using StemSink = std::function<void(size_t start, size_t count, const std::vector<std::vector<float>> & stems)>;

// The pipeline, streaming: memory is bounded by the chunks in flight, not the song's length
// (beyond the mix itself). Chunks are separated on up to Settings::threads threads; the result
// does not depend on the thread count.
Summary separate_stream(const Stereo & mix, const Model & model, const Options & options, const StemSink & sink,
                        const backtrack::Progress & progress = {});

// Everything in memory, for tests and small inputs.
struct Result : Summary {
    std::vector<backtrack::Audio> stems;       // 44.1 kHz stereo each, same length as `mix`
    backtrack::Audio mix;                      // the input as separated: 44.1 kHz stereo
};
Result separate(const backtrack::Audio & audio, const Model & model, const Options & options,
                const backtrack::Progress & progress = {});

// WAV written in pieces (44.1 kHz stereo): the header for a known length, then the samples,
// quantised exactly as backtrack::encode_wav does (pcm clamps to full scale).
std::vector<uint8_t> wav_header(size_t frames, backtrack::WavFormat format);
size_t wav_size(size_t frames, backtrack::WavFormat format);  // header and samples
void wav_append(std::vector<uint8_t> & out, const float * samples, size_t count, backtrack::WavFormat format);
// True when `peak` is past what the format can hold (pcm16/pcm24 clamp at full scale).
bool clips(float peak, backtrack::WavFormat format);

} // namespace explode

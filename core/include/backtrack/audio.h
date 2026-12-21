// Audio in and out: decode WAV, FLAC and MP3 from memory or a file, mix
// down, resample, and write WAV.
#pragma once

#include "backtrack/common.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace backtrack {

struct Audio {
    int sample_rate = 0;
    int channels = 0;
    std::vector<float> samples;  // interleaved, nominally -1..1

    size_t frames() const { return channels ? samples.size() / size_t(channels) : 0; }
    double seconds() const { return sample_rate ? double(frames()) / sample_rate : 0.0; }
};

// The default limit on input length (the apps' --max-seconds).
constexpr double kDefaultMaxSeconds = 3600.0;

// Format detected from the bytes (RIFF/RF64/W64 WAV, fLaC, or MP3 with or
// without an ID3 tag), not from a file name. Throws BadInput on anything it
// cannot decode, on empty audio (or under 10 ms) and on files longer than
// max_seconds.
// Decodes block by block: memory follows the audio actually present (and
// max_seconds), never the length a header claims.
Audio decode_audio(const uint8_t * data, size_t size, double max_seconds = kDefaultMaxSeconds);
Audio load_audio_file(const std::string & path, double max_seconds = kDefaultMaxSeconds);

// The same, handing the audio over block by block instead of collecting it, for a caller that
// keeps it in another shape (Explode folds each block to stereo as it comes, so the whole song
// never exists interleaved). start() comes once, before any block, with the expected frame
// count (bounded by the input's size, possibly 0 or more than arrives: a hint for reserving).
// Blocks are interleaved, NaN and infinity already made silence. The checks are the same.
struct AudioSink {
    virtual ~AudioSink() = default;
    virtual void start(int channels, int sample_rate, uint64_t expected_frames) = 0;
    virtual void block(const float * interleaved, size_t frames) = 0;
};
void decode_audio(const uint8_t * data, size_t size, AudioSink & sink, double max_seconds = kDefaultMaxSeconds);
void load_audio_file(const std::string & path, AudioSink & sink, double max_seconds = kDefaultMaxSeconds);

// Average of all channels. The second form takes the samples over (no
// copy for mono) and leaves `audio` empty.
std::vector<float> to_mono(const Audio & audio);
std::vector<float> to_mono(Audio && audio);

// Band-limited resampling (Kaiser-windowed sinc, 32 zero crossings at the
// lower of the two rates). Returns the input unchanged when the rates match.
// Checks progress for cancellation every 64k output samples.
std::vector<float> resample(const std::vector<float> & x, int rate_in, int rate_out, const Progress & progress = {});

enum class WavFormat { pcm16, pcm24, float32 };
std::vector<uint8_t> encode_wav(const Audio & audio, WavFormat format = WavFormat::pcm16);

} // namespace backtrack

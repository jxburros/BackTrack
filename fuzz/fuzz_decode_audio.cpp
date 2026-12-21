// libFuzzer harness: audio decoding (WAV, FLAC, MP3) and what both apps do
// right after it. Input: the bytes of an uploaded file, as /transcribe and
// /separate receive them (after base64).
//
// Checks beyond "no crash": decoding stays within its length limit and its
// result is well formed; then Surveil's mixdown and resampling to the front
// end's rate, and Explode's fold-down to 44.1 kHz stereo, run on short
// results (long ones only cost time).

#include "backtrack/audio.h"
#include "explode.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <exception>

namespace {
constexpr double kMaxSeconds = 30.0;  // the servers' limit is an hour; a small one keeps runs fast

void require(bool ok) {
    if (!ok) std::abort();
}
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t * data, size_t size) {
    backtrack::Audio audio;
    try {
        audio = backtrack::decode_audio(data, size, kMaxSeconds);
    } catch (const std::exception &) {
        return 0;  // refused with an error: fine
    }
    require(audio.channels > 0 && audio.sample_rate > 0);
    require(audio.samples.size() % size_t(audio.channels) == 0);
    require(audio.frames() > 0);
    require(audio.seconds() <= kMaxSeconds + 1.0);
    for (float s : audio.samples) require(std::isfinite(s));

    if (audio.seconds() > 2.0) return 0;
    try {
        std::vector<float> mono = backtrack::to_mono(audio);
        require(mono.size() == audio.frames());
        backtrack::resample(mono, audio.sample_rate, 22050);  // Surveil's front end
        explode::Stereo stereo = explode::to_stereo_44k(std::move(audio));  // Explode
        (void)stereo;
    } catch (const std::exception &) {
    }
    return 0;
}

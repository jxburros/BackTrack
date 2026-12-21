#include "backtrack/audio.h"

#include "backtrack/common.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <numeric>

#if (defined(__unix__) || defined(__APPLE__)) && !defined(__EMSCRIPTEN__)
#define BACKTRACK_MAP_FILES 1
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define DR_WAV_IMPLEMENTATION
#define DR_WAV_NO_STDIO
#include "dr_wav.h"
#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_STDIO
#define DR_FLAC_NO_OGG
#include "dr_flac.h"
#define DR_MP3_IMPLEMENTATION
#define DR_MP3_NO_STDIO
#include "dr_mp3.h"

namespace backtrack {

namespace {

bool starts_with(const uint8_t * d, size_t n, const char * magic) {
    size_t m = std::strlen(magic);
    return n >= m && std::memcmp(d, magic, m) == 0;
}

constexpr long kMinRate = 4000, kMaxRate = 384000;
constexpr double kMinSeconds = 0.01;

bool looks_like_mp3(const uint8_t * d, size_t n) {
    if (starts_with(d, n, "ID3")) return true;
    // MPEG audio frame sync: 11 set bits, a valid layer.
    return n >= 2 && d[0] == 0xff && (d[1] & 0xe0) == 0xe0 && (d[1] & 0x06) != 0;
}

void check_rate(long rate, long channels, int max_channels) {
    if (channels <= 0 || channels > max_channels) throw BadInput("unsupported channel count " + std::to_string(channels));
    if (rate < kMinRate || rate > kMaxRate) throw BadInput("unsupported sample rate " + std::to_string(rate));
}

std::string too_long(double max_seconds) {
    return "the audio is longer than the " + std::to_string(long(std::floor(max_seconds))) + " s limit";
}

// The most frames max_seconds allows at this rate.
uint64_t frame_limit(double max_seconds, int rate) {
    if (!(max_seconds > 0)) throw BadInput("the duration limit must be positive");
    return uint64_t(std::min(max_seconds, 1e7) * rate);
}

// Decodes block by block into the sink, up to `limit` frames: nothing is sized from what a header
// claims (an RF64 ds64 chunk, a FLAC STREAMINFO or an MP3 Xing tag can claim anything), only
// `hint`, the expected frame count already bounded by the input's size, which the sink may
// reserve once. NaN and infinity (a float WAV can carry them) become silence: downstream one
// would spread through the resampler and the front end, and writing it as PCM converts NaN to
// an integer (undefined). Returns the frames read; throws when there is more than `limit`.
template <class Read>
uint64_t read_blocks(AudioSink & sink, int channels, int rate, uint64_t hint, uint64_t limit, double max_seconds, Read read) {
    const size_t ch = size_t(channels);
    constexpr uint64_t kBlock = 1 << 16;
    sink.start(channels, rate, std::min(hint, limit + 1));
    std::vector<float> buf(size_t(kBlock) * ch);
    uint64_t total = 0;
    for (;;) {
        const uint64_t want = std::min(kBlock, limit + 1 - total);
        if (want == 0) break;
        const uint64_t got = std::min<uint64_t>(want, read(want, buf.data()));
        if (got) {
            if (total + got > limit) throw BadInput(too_long(max_seconds));
            for (size_t i = 0, k = size_t(got) * ch; i < k; i++)
                if (!std::isfinite(buf[i])) buf[i] = 0.0f;
            sink.block(buf.data(), size_t(got));
            total += got;
        }
        if (got < want) break;
    }
    if (total > limit) throw BadInput(too_long(max_seconds));
    return total;
}

// Collects the blocks into an Audio, reserving the expected length plus one block (the last
// read asks for a whole block) so the buffer is not reallocated as it fills.
struct Collect final : AudioSink {
    Audio & a;
    explicit Collect(Audio & out) : a(out) {}
    void start(int channels, int sample_rate, uint64_t expected_frames) override {
        a.channels = channels;
        a.sample_rate = sample_rate;
        a.samples.reserve(size_t(expected_frames + (1 << 16)) * size_t(channels));
    }
    void block(const float * interleaved, size_t frames) override {
        a.samples.insert(a.samples.end(), interleaved, interleaved + frames * size_t(a.channels));
    }
};

} // namespace

void decode_audio(const uint8_t * data, size_t size, AudioSink & sink, double max_seconds) {
    if (!data || size < 4) throw BadInput("the audio is empty");
    uint64_t total = 0;
    int rate = 0;
    if (starts_with(data, size, "RIFF") || starts_with(data, size, "RF64") || starts_with(data, size, "riff")) {
        drwav wav;
        if (!drwav_init_memory(&wav, data, size, nullptr)) throw BadInput("unreadable WAV file");
        try {
            check_rate(long(wav.sampleRate), long(wav.channels), 64);
            rate = int(wav.sampleRate);
            const uint64_t limit = frame_limit(max_seconds, rate);
            // The frames the data chunk can hold, from the bytes actually present (at the
            // format's bits per sample; ADPCM's 4 bits included): the header's own count can
            // be anything.
            const uint64_t pos = wav.dataChunkDataPos;
            const uint64_t present = pos < size ? std::min<uint64_t>(wav.dataChunkDataSize, size - pos) : 0;
            const uint64_t bits = std::max<uint64_t>(1, wav.bitsPerSample) * wav.channels;
            const uint64_t frames = std::min<uint64_t>(wav.totalPCMFrameCount, present * 8 / bits);
            if (frames > limit) throw BadInput(too_long(max_seconds));
            total = read_blocks(sink, int(wav.channels), rate, frames, limit, max_seconds,
                                [&](uint64_t n, float * out) { return drwav_read_pcm_frames_f32(&wav, n, out); });
        } catch (...) {
            drwav_uninit(&wav);
            throw;
        }
        drwav_uninit(&wav);
    } else if (starts_with(data, size, "fLaC")) {
        drflac * flac = drflac_open_memory(data, size, nullptr);
        if (!flac) throw BadInput("unreadable FLAC file");
        try {
            check_rate(long(flac->sampleRate), long(flac->channels), 8);
            rate = int(flac->sampleRate);
            const uint64_t limit = frame_limit(max_seconds, rate);
            // STREAMINFO's total (0 when unknown) says how long the file claims to be.
            if (flac->totalPCMFrameCount > limit) throw BadInput(too_long(max_seconds));
            const uint64_t hint = std::min<uint64_t>(flac->totalPCMFrameCount, uint64_t(size) * 4);
            total = read_blocks(sink, int(flac->channels), rate, hint, limit, max_seconds,
                                [&](uint64_t n, float * out) { return drflac_read_pcm_frames_f32(flac, n, out); });
        } catch (...) {
            drflac_close(flac);
            throw;
        }
        drflac_close(flac);
    } else if (looks_like_mp3(data, size)) {
        // drmp3 is large (it holds a frame of samples); keep it off the stack.
        auto mp3 = std::make_unique<drmp3>();
        if (!drmp3_init_memory(mp3.get(), data, size, nullptr)) throw BadInput("unreadable MP3 file");
        try {
            check_rate(long(mp3->sampleRate), long(mp3->channels), 2);
            rate = int(mp3->sampleRate);
            const uint64_t limit = frame_limit(max_seconds, rate);
            // A Xing/Info tag's frame count, if any, is only a hint: it is not checked against the data.
            const uint64_t hint = mp3->totalPCMFrameCount == DRMP3_UINT64_MAX ? 0 : std::min<uint64_t>(mp3->totalPCMFrameCount, uint64_t(size) * 8);
            total = read_blocks(sink, int(mp3->channels), rate, hint, limit, max_seconds,
                                [&](uint64_t n, float * out) { return drmp3_read_pcm_frames_f32(mp3.get(), n, out); });
        } catch (...) {
            drmp3_uninit(mp3.get());
            throw;
        }
        drmp3_uninit(mp3.get());
    } else {
        throw BadInput("unrecognised audio format (expected WAV, FLAC or MP3)");
    }
    if (total == 0) throw BadInput("the audio contains no samples");
    if (double(total) / rate < kMinSeconds) throw BadInput("the audio is too short (under 10 ms)");
}

Audio decode_audio(const uint8_t * data, size_t size, double max_seconds) {
    Audio a;
    Collect sink(a);
    decode_audio(data, size, sink, max_seconds);
    if (a.samples.capacity() > a.samples.size() + (size_t(1) << 20) && a.samples.capacity() > 2 * a.samples.size())
        a.samples.shrink_to_fit();  // the hint was far too big
    return a;
}

void load_audio_file(const std::string & path, AudioSink & sink, double max_seconds) {
    {
        std::error_code ec;
        if (std::filesystem::is_directory(path, ec)) throw BadInput("cannot read " + path + ": it is a folder");
    }
#ifdef BACKTRACK_MAP_FILES
    // A regular file is mapped, not read into memory: its pages are the file's (the system
    // drops them when it needs to) and go with the mapping, so the encoded song never sits on
    // the heap beside the decoded one, and no freed copy as long as the file is left behind
    // (which an allocator that keeps freed blocks, as macOS's does, carries into the peak).
    {
        const int fd = ::open(path.c_str(), O_RDONLY);
        if (fd < 0) throw BadInput("cannot open " + path);
        struct stat st {};
        if (::fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
            void * map = ::mmap(nullptr, size_t(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
            ::close(fd);
            if (map != MAP_FAILED) {
                struct Unmap {
                    void * p;
                    size_t n;
                    ~Unmap() { ::munmap(p, n); }
                } unmap{map, size_t(st.st_size)};
                decode_audio(static_cast<const uint8_t *>(map), size_t(st.st_size), sink, max_seconds);
                return;
            }
        } else {
            ::close(fd);
        }
    }
#endif
    std::ifstream f(path, std::ios::binary);
    if (!f) throw BadInput("cannot open " + path);
    f.seekg(0, std::ios::end);
    // Read at the file's size in one go: building the vector from a stream iterator doubles it
    // as it grows, leaving freed copies as long as the file behind (which an allocator that
    // keeps freed pages resident, as macOS's does, carries into the peak).
    std::vector<uint8_t> bytes;
    const std::streamoff size = f.tellg();
    if (size > 0) {
        bytes.resize(size_t(size));
        f.seekg(0);
        if (!f.read(reinterpret_cast<char *>(bytes.data()), size)) throw BadInput("cannot read " + path);
    } else {  // empty, or not seekable (a pipe: the seek failed, so it is still at its start)
        f.clear();
        bytes.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    decode_audio(bytes.data(), bytes.size(), sink, max_seconds);
}

Audio load_audio_file(const std::string & path, double max_seconds) {
    Audio a;
    Collect sink(a);
    load_audio_file(path, sink, max_seconds);
    if (a.samples.capacity() > a.samples.size() + (size_t(1) << 20) && a.samples.capacity() > 2 * a.samples.size())
        a.samples.shrink_to_fit();
    return a;
}

std::vector<float> to_mono(const Audio & a) {
    size_t n = a.frames();
    std::vector<float> out(n);
    if (a.channels == 1) {
        std::copy(a.samples.begin(), a.samples.begin() + n, out.begin());
        return out;
    }
    float scale = 1.0f / float(a.channels);
    for (size_t i = 0; i < n; i++) {
        float s = 0;
        for (int c = 0; c < a.channels; c++) s += a.samples[i * a.channels + c];
        out[i] = s * scale;
    }
    return out;
}

std::vector<float> to_mono(Audio && a) {
    std::vector<float> out;
    if (a.channels == 1) out = std::move(a.samples);
    else out = to_mono(static_cast<const Audio &>(a));
    a.samples = std::vector<float>();
    return out;
}

// ---------------------------------------------------------------------------
// Resampling: for each output sample, a Kaiser-windowed sinc centred on its
// position in the input. The kernel is tabulated at kTableRes points per zero
// crossing and linearly interpolated, which keeps the error well below
// 16-bit noise.
// ---------------------------------------------------------------------------

namespace {

double bessel_i0(double x) {
    double sum = 1, term = 1, q = x * x / 4;
    for (int k = 1; k < 50; k++) {
        term *= q / (double(k) * k);
        sum += term;
        if (term < 1e-12 * sum) break;
    }
    return sum;
}

constexpr double kPi = 3.14159265358979323846;
constexpr int kZeroCrossings = 32;
constexpr int kTableRes = 512;
constexpr double kBeta = 9.0;

const std::vector<float> & sinc_table() {
    static const std::vector<float> table = [] {
        std::vector<float> t(kZeroCrossings * kTableRes + 2);
        double i0b = bessel_i0(kBeta);
        for (size_t i = 0; i < t.size(); i++) {
            double x = double(i) / kTableRes;  // in zero crossings
            if (x >= kZeroCrossings) { t[i] = 0; continue; }
            double sinc = x == 0 ? 1.0 : std::sin(kPi * x) / (kPi * x);
            double r = x / kZeroCrossings;
            double w = bessel_i0(kBeta * std::sqrt(std::max(0.0, 1 - r * r))) / i0b;
            t[i] = float(sinc * w);
        }
        return t;
    }();
    return table;
}

} // namespace

std::vector<float> resample(const std::vector<float> & x, int rate_in, int rate_out, const Progress & progress) {
    if (rate_in == rate_out || x.empty()) return x;
    const std::vector<float> & table = sinc_table();
    const double ratio = double(rate_out) / rate_in;
    const double cutoff = std::min(1.0, ratio);         // fraction of the input Nyquist
    const double span = kZeroCrossings / cutoff;        // half-width in input samples
    const size_t n_out = size_t(std::floor(double(x.size()) * ratio));
    std::vector<float> y(n_out);
    const long n_in = long(x.size());
    auto weight = [&](double distance) {
        double pos = std::fabs(distance) * cutoff * kTableRes;
        size_t k = size_t(pos);
        double frac = pos - double(k);
        return table[k] + (table[k + 1] - table[k]) * frac;
    };

    // Common rates (44.1 or 48 kHz to 22.05 kHz) repeat after a few output
    // samples: output j sits at input base + phase / L, so the kernel of each
    // phase is computed once (the same weights, several times faster).
    const long g = std::gcd(long(rate_in), long(rate_out));
    const long L = rate_out / g, M = rate_in / g;
    if (L <= 1024) {
        std::vector<long> first(static_cast<size_t>(L), 0);
        std::vector<std::vector<double>> kernel(static_cast<size_t>(L));
        for (long p = 0; p < L; p++) {
            double c = double(p) / double(L);
            long lo = long(std::ceil(c - span)), hi = long(std::floor(c + span));
            first[size_t(p)] = lo;
            for (long o = lo; o <= hi; o++) kernel[size_t(p)].push_back(weight(double(o) - c));
        }
        for (size_t j = 0; j < n_out; j++) {
            if ((j & 0xffff) == 0) progress.check();
            const long base = long(j / size_t(L)) * M + long(j % size_t(L)) * M / L;
            const long p = long((j % size_t(L)) * size_t(M) % size_t(L));
            const std::vector<double> & k = kernel[size_t(p)];
            const long i0 = base + first[size_t(p)];
            const long a = std::max(0L, -i0), b = std::min(long(k.size()), n_in - i0);
            double acc = 0;
            for (long t = a; t < b; t++) acc += k[size_t(t)] * x[size_t(i0 + t)];
            y[j] = float(acc * cutoff);
        }
        return y;
    }

    for (size_t j = 0; j < n_out; j++) {
        if ((j & 0xffff) == 0) progress.check();
        double centre = double(j) / ratio;
        long lo = long(std::ceil(centre - span));
        long hi = long(std::floor(centre + span));
        double acc = 0;
        for (long i = std::max(lo, 0L); i <= std::min(hi, n_in - 1); i++) acc += weight(double(i) - centre) * x[size_t(i)];
        y[j] = float(acc * cutoff);
    }
    return y;
}

// ---------------------------------------------------------------------------
// WAV writing
// ---------------------------------------------------------------------------

namespace {
void put_u16(std::vector<uint8_t> & b, uint32_t v) { b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8)); }
void put_u32(std::vector<uint8_t> & b, uint32_t v) { put_u16(b, v & 0xffff); put_u16(b, v >> 16); }
} // namespace

std::vector<uint8_t> encode_wav(const Audio & a, WavFormat format) {
    const int bytes_per_sample = format == WavFormat::pcm16 ? 2 : format == WavFormat::pcm24 ? 3 : 4;
    const uint32_t data_bytes = uint32_t(a.samples.size() * bytes_per_sample);
    std::vector<uint8_t> b;
    b.reserve(44 + data_bytes);
    b.insert(b.end(), {'R', 'I', 'F', 'F'});
    put_u32(b, 36 + data_bytes);
    b.insert(b.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    put_u32(b, 16);
    put_u16(b, format == WavFormat::float32 ? 3 : 1);
    put_u16(b, uint32_t(a.channels));
    put_u32(b, uint32_t(a.sample_rate));
    put_u32(b, uint32_t(a.sample_rate * a.channels * bytes_per_sample));
    put_u16(b, uint32_t(a.channels * bytes_per_sample));
    put_u16(b, uint32_t(bytes_per_sample * 8));
    b.insert(b.end(), {'d', 'a', 't', 'a'});
    put_u32(b, data_bytes);
    for (float s : a.samples) {
        if (format == WavFormat::float32) {
            uint32_t v;
            std::memcpy(&v, &s, 4);
            put_u32(b, v);
            continue;
        }
        double c = std::max(-1.0, std::min(1.0, double(s)));
        if (format == WavFormat::pcm16) {
            put_u16(b, uint32_t(uint16_t(int16_t(std::lrint(c * 32767.0)))));
        } else {
            int32_t v = int32_t(std::lrint(c * 8388607.0));
            b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8)); b.push_back(uint8_t(v >> 16));
        }
    }
    return b;
}

} // namespace backtrack

#!/usr/bin/env python3
"""Write the fuzzers' seed corpora into fuzz/corpus/<target>/ (fuzz/README.md).

    python3 fuzz/make_corpus.py BACKTRACK_SURVEIL

BACKTRACK_SURVEIL is a built backtrack-surveil; it writes the placeholder models that seed the
model fuzzer. The WAV seeds use the standard library only; the FLAC, MP3 and MS-ADPCM seeds need
ffmpeg on the PATH and are skipped without it. The seeds are small (a fraction of a second of
audio): the fuzzer mutates them, so what matters is that each format and header shape is there.
The corpus is checked in; run this again only to change it. Files named regression-* are inputs
that once crashed a target (fuzz/README.md): they are kept, not rewritten.
"""

import json
import math
import shutil
import struct
import subprocess
import sys
import tempfile
import wave
from pathlib import Path

ROOT = Path(__file__).resolve().parent / "corpus"


def tone(rate, seconds, channels, freq=440.0):
    """Interleaved floats in -0.5..0.5: a harmonic tone, a little different per channel."""
    n = int(rate * seconds)
    out = []
    for i in range(n):
        t = i / rate
        for c in range(channels):
            f = freq * (1 + 0.25 * c)
            out.append(0.3 * math.sin(2 * math.pi * f * t) + 0.15 * math.sin(4 * math.pi * f * t))
    return out


def pcm(samples, width):
    if width == 1:
        return bytes(max(0, min(255, int(128 + s * 127))) for s in samples)
    if width == 2:
        return struct.pack("<%dh" % len(samples), *(int(s * 32767) for s in samples))
    if width == 3:
        return b"".join(struct.pack("<i", int(s * 8388607))[:3] for s in samples)
    raise ValueError(width)


def wav(path, rate, channels, width, seconds=0.1):
    with wave.open(str(path), "wb") as w:
        w.setnchannels(channels)
        w.setsampwidth(width)
        w.setframerate(rate)
        w.writeframes(pcm(tone(rate, seconds, channels), width))


def chunk(tag, body):
    return tag + struct.pack("<I", len(body)) + body + (b"\0" if len(body) % 2 else b"")


def float_wav(path, rate, channels, seconds=0.1):
    data = struct.pack("<%df" % (int(rate * seconds) * channels), *tone(rate, seconds, channels))
    fmt = struct.pack("<HHIIHH", 3, channels, rate, rate * channels * 4, channels * 4, 32)
    body = b"WAVE" + chunk(b"fmt ", fmt) + chunk(b"fact", struct.pack("<I", len(data) // (4 * channels))) + chunk(b"data", data)
    path.write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)


def extensible_wav(path, rate, channels, seconds=0.1):
    """WAVE_FORMAT_EXTENSIBLE, 5.1 layout (FL FR FC LFE BL BR), 16-bit."""
    data = pcm(tone(rate, seconds, channels), 2)
    guid_pcm = bytes.fromhex("0100000000001000800000aa00389b71")
    fmt = struct.pack("<HHIIHHHHI", 0xFFFE, channels, rate, rate * channels * 2, channels * 2, 16, 22, 16, 0x3F) + guid_pcm
    body = b"WAVE" + chunk(b"fmt ", fmt) + chunk(b"LIST", b"INFOISFT" + struct.pack("<I", 4) + b"seed") + chunk(b"data", data)
    path.write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)


def rf64_wav(path, rate, channels, seconds=0.1):
    """RF64: the 32-bit sizes are 0xFFFFFFFF and the real ones are in ds64."""
    data = pcm(tone(rate, seconds, channels), 2)
    fmt = struct.pack("<HHIIHH", 1, channels, rate, rate * channels * 2, channels * 2, 16)
    frames = len(data) // (2 * channels)
    rest = chunk(b"fmt ", fmt) + b"data" + struct.pack("<I", 0xFFFFFFFF) + data
    ds64 = struct.pack("<QQQI", 4 + 36 + 8 + len(rest), len(data), frames, 0)
    path.write_bytes(b"RF64" + struct.pack("<I", 0xFFFFFFFF) + b"WAVE" + chunk(b"ds64", ds64) + rest)


def ffmpeg(src, dst, *args):
    subprocess.run(["ffmpeg", "-v", "error", "-y", "-i", str(src), *args, str(dst)], check=True)


def audio(out):
    wav(out / "pcm16-mono-22k.wav", 22050, 1, 2)
    wav(out / "pcm16-stereo-44k.wav", 44100, 2, 2)
    wav(out / "pcm8-mono-8k.wav", 8000, 1, 1)
    wav(out / "pcm24-stereo-48k.wav", 48000, 2, 3, seconds=0.05)
    wav(out / "pcm16-mono-96k.wav", 96000, 1, 2, seconds=0.05)
    float_wav(out / "float32-stereo-44k.wav", 44100, 2, seconds=0.05)
    extensible_wav(out / "ext-5.1-48k.wav", 48000, 6, seconds=0.03)
    rf64_wav(out / "rf64-mono-44k.wav", 44100, 1)
    if not shutil.which("ffmpeg"):
        print("ffmpeg not found: FLAC, MP3 and ADPCM seeds skipped", file=sys.stderr)
        return
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / "src.wav"
        wav(src, 44100, 2, 2, seconds=0.2)
        ffmpeg(src, out / "stereo-44k.flac", "-c:a", "flac", "-compression_level", "5")
        ffmpeg(src, out / "mono-22k.flac", "-ac", "1", "-ar", "22050", "-c:a", "flac", "-sample_fmt", "s16")
        ffmpeg(src, out / "stereo-44k-128k.mp3", "-c:a", "libmp3lame", "-b:a", "128k")
        ffmpeg(src, out / "mono-22k-vbr.mp3", "-ac", "1", "-ar", "22050", "-c:a", "libmp3lame", "-q:a", "6")
        ffmpeg(src, out / "adpcm-ms-stereo.wav", "-c:a", "adpcm_ms")


def base64(out):
    seeds = {
        "plain": "UklGRiQAAABXQVZFZm10IBAAAAABAAEAIlYAAESsAAACABAAZGF0YQAAAAA=",
        "url-safe": "-_-_AAEC",
        "data-uri": "data:audio/wav;base64,UklGRg==",
        "whitespace": "UklG\nRg==\r\n",
        "no-padding": "QUJD",
        "bad-char": "QUJ*",
        "after-padding": "QQ==QQ",
    }
    for name, text in seeds.items():
        (out / name).write_text(text)


def models(out, surveil):
    for name, args in [("pitched", ["--kind", "pitched"]), ("drums", ["--kind", "drums"])]:
        subprocess.run([surveil, "make-placeholder", "-o", str(out / f"placeholder-{name}.gguf"), *args],
                       check=True, capture_output=True)


def contexts(out):
    # The first byte picks the source (modulo the known sources; bit 7: pitch bends).
    seeds = {
        "empty": (0, {}),
        "key-tempo": (1, {"key": "A minor", "tempo": 120}),
        "chords": (2, {"key": "C", "chords": [{"symbol": "Am", "start": 0, "end": 2},
                                               {"symbol": "F/C", "start": 2, "end": 4.5}]}),
        "bends": (0x83, {"key": "Eb dorian", "tempo": 97.5, "program": 33}),
        "drums": (3, {"tempo": 174}),
        "range": (4, {"pitch_range": [40, 64], "monophonic": True, "chords": []}),
        "huge-times": (5, {"chords": [{"symbol": "G7", "start": -1e300, "end": 1e300}]}),
    }
    for name, (selector, ctx) in seeds.items():
        (out / name).write_bytes(bytes([selector]) + json.dumps(ctx).encode())


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    targets = {"decode-audio": audio, "base64": base64, "context": contexts,
               "gguf-model": lambda out: models(out, sys.argv[1])}
    for name, make in targets.items():
        out = ROOT / name
        out.mkdir(parents=True, exist_ok=True)
        for old in out.iterdir():
            if not old.name.startswith("regression-"):
                old.unlink()
        make(out)
        files = sorted(out.iterdir())
        print(f"{name}: {len(files)} seeds, {sum(f.stat().st_size for f in files)} bytes")


if __name__ == "__main__":
    main()

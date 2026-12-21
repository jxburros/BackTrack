#!/usr/bin/env python3
"""End-to-end smoke test for backtrack-explode (standard library only).

    scripts/smoke-test-explode.py [path/to/backtrack-explode]

Runs the CLI, then starts the server and calls it the way Song Deck's separation adapter does
(packages/ai/src/adapters/separation-http.ts): GET /info for the stems, then POST /separate with
base64 audio. Checks that the stems sum back to the mix, the stem rules, chunking limits, clipping
reports and that memory doesn't grow with the song. Also runs Explode's unit tests
(backtrack-explode-tests) when they were built next to the binary. The shared server rules (auth,
CORS, Host checks) are covered by smoke-test.py with Surveil.
"""

import base64
import math
import os
import platform
import struct
import subprocess
import sys
import tempfile
import threading
import time
import wave
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from importlib import import_module

smoke = import_module("smoke-test")  # free_port, request, as_json
ROOT = Path(__file__).resolve().parent.parent
BIN = Path(sys.argv[1] if len(sys.argv) > 1 else ROOT / "build" / "backtrack-explode").resolve()
if not BIN.exists() and BIN.with_name(BIN.name + ".exe").exists():
    BIN = BIN.with_name(BIN.name + ".exe")
passed = failed = 0


def ok(cond, what):
    global passed, failed
    if cond:
        passed += 1
        print("ok   -", what)
    else:
        failed += 1
        print("FAIL -", what)


def write_mix(path, seconds, rate=44100):
    """Stereo: a centred voice-like tone, a low bass tone and a click on every beat."""
    frames = []
    for i in range(int(seconds * rate)):
        t = i / rate
        beat = t % 0.5
        voice = 0.2 * math.sin(2 * math.pi * 440 * t + 2 * math.sin(2 * math.pi * 5 * t))
        bass = 0.25 * math.sin(2 * math.pi * 55 * t)
        click = 0.5 * math.exp(-beat * 60) * math.sin(2 * math.pi * 80 * beat)
        l, r = voice + bass + click, voice + bass + click + 0.05 * math.sin(2 * math.pi * 660 * t)
        frames.append(struct.pack("<hh", int(max(-1, min(1, l)) * 32767), int(max(-1, min(1, r)) * 32767)))
    with wave.open(str(path), "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(b"".join(frames))


def write_float_wav(path, left, right, rate=44100):
    """A 32-bit float stereo WAV (it can go past full scale, as a mastered mix's inter-sample peaks do)."""
    data = struct.pack(f"<{2 * len(left)}f", *[v for pair in zip(left, right) for v in pair])
    fmt = struct.pack("<HHIIHH", 3, 2, rate, rate * 8, 8, 32)
    path.write_bytes(b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVEfmt " + struct.pack("<I", 16) + fmt
                     + b"data" + struct.pack("<I", len(data)) + data)


def write_long_mix(path, seconds):
    """A long 16-bit stereo WAV, quickly: one second of write_mix repeated."""
    write_mix(path, 1.0)
    one = path.read_bytes()[44:]
    data = one * int(seconds)
    with wave.open(str(path), "wb") as w:
        w.setnchannels(2)
        w.setsampwidth(2)
        w.setframerate(44100)
        w.writeframes(data)


def peak_rss_mb(args):
    """(return code, peak resident MB) of a command, run from a fresh Python so earlier children don't count."""
    probe = ("import resource, subprocess, sys; r = subprocess.run(sys.argv[1:], capture_output=True).returncode; "
             "print(r, resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss)")
    out = subprocess.run([sys.executable, "-c", probe, *args], capture_output=True, text=True).stdout.split()
    scale = 1024 * 1024 if platform.system() == "Darwin" else 1024  # bytes on macOS, KB on Linux
    return int(out[0]), int(out[1]) / scale


def peak_memory_mb(args):
    """(return code, peak MB, what was measured) of a command. On macOS the peak memory footprint
    from /usr/bin/time -l: the system's own count of memory in use (what Activity Monitor shows).
    Its resident size also counts pages of freed blocks the allocator keeps until the system needs
    them, so it grows with whatever a program has freed. Elsewhere, the peak resident size."""
    if platform.system() == "Darwin" and Path("/usr/bin/time").exists():
        r = subprocess.run(["/usr/bin/time", "-l", *args], capture_output=True, text=True)
        stats = {}
        for line in r.stderr.splitlines():
            parts = line.strip().split(None, 1)
            if len(parts) == 2 and parts[0].isdigit():
                stats[parts[1]] = int(parts[0])
        if "peak memory footprint" in stats:
            rss = stats.get("maximum resident set size", 0) / (1024 * 1024)
            return r.returncode, stats["peak memory footprint"] / (1024 * 1024), f"footprint; resident {rss:.0f} MB"
    rc, mb = peak_rss_mb(args)
    return rc, mb, "resident"


def read_wav(data):
    """(rate, channels, samples as floats) for 16- and 24-bit PCM and 32-bit float WAV bytes."""
    pos, fmt, raw = 12, None, b""
    while pos + 8 <= len(data):
        cid, n = data[pos:pos + 4], struct.unpack("<I", data[pos + 4:pos + 8])[0]
        if cid == b"fmt ":
            fmt = struct.unpack("<HHIIHH", data[pos + 8:pos + 24])
        elif cid == b"data":
            raw = data[pos + 8:pos + 8 + n]
        pos += 8 + n + (n & 1)
    tag, ch, rate, bits = fmt[0], fmt[1], fmt[2], fmt[5]
    if tag == 3:
        return rate, ch, list(struct.unpack(f"<{len(raw) // 4}f", raw))
    if bits == 24:
        return rate, ch, [int.from_bytes(raw[i:i + 3], "little", signed=True) / 8388607 for i in range(0, len(raw) - 2, 3)]
    return rate, ch, [v / 32768 for v in struct.unpack(f"<{len(raw) // 2}h", raw)]


def sum_error(mix, stems):
    """Largest |sum of the stems - mix| over all samples."""
    return max(abs(sum(s[i] for s in stems) - mix[i]) for i in range(len(mix)))


def main():
    if not BIN.exists():
        sys.exit(f"binary not found: {BIN} (build first)")
    tmp = Path(tempfile.mkdtemp(prefix="backtrack-explode-smoke-"))
    write_mix(tmp / "mix.wav", 3.0)
    _, _, mix = read_wav((tmp / "mix.wav").read_bytes())

    unit = BIN.with_name("backtrack-explode-tests" + BIN.suffix)
    if unit.exists():
        print("== unit tests")
        u = subprocess.run([str(unit)], capture_output=True, text=True)
        ok(u.returncode == 0, "backtrack-explode-tests: " + (u.stdout.strip().splitlines() or ["no output"])[-1])
        if u.returncode:
            print(u.stderr)

    print("== CLI")
    v = subprocess.run([str(BIN), "--version"], capture_output=True, text=True)
    ok(v.returncode == 0 and v.stdout.startswith("backtrack-explode "), "--version")
    r = subprocess.run([str(BIN), str(tmp / "mix.wav"), "--format", "float32", "-o", str(tmp / "out"), "--json", "-"],
                       capture_output=True, text=True)
    meta = smoke.as_json(r.stdout)
    ok(r.returncode == 0 and meta and meta["stems"] == ["vocals", "drums", "bass", "other"], "separate writes the four default stems")
    stems = [read_wav((tmp / "out" / f"{n}.wav").read_bytes())[2] for n in ["vocals", "drums", "bass", "other"]]
    ok(all(len(s) == len(mix) for s in stems) and sum_error(mix, stems) < 1e-5, "CLI stems (float32) sum to the mix")
    r = subprocess.run([str(BIN), str(tmp / "mix.wav"), "--stems", "vocals,instrumental", "--augment", "-o", str(tmp / "two"),
                        "--json", "-"], capture_output=True, text=True)
    meta = smoke.as_json(r.stdout)
    ok(r.returncode == 0 and meta["stems"] == ["vocals", "instrumental"] and meta["passes"] == 2, "vocals + instrumental, two passes")
    r = subprocess.run([str(BIN), str(tmp / "mix.wav"), "--stems", "kazoo"], capture_output=True, text=True)
    ok(r.returncode == 1 and "cannot make the stem 'kazoo'" in r.stderr, "an unknown stem is an error")
    r = subprocess.run([str(BIN), "models", "--json"], capture_output=True, text=True)
    models = smoke.as_json(r.stdout) or []
    ok(models and models[0]["id"] == "placeholder" and models[0]["on_request_stems"] == ["instrumental"], "models --json")

    # pcm24 is the CLI's default format: each stem is rounded to 1/8388607 on its own.
    r = subprocess.run([str(BIN), str(tmp / "mix.wav"), "-o", str(tmp / "p24"), "--json", "-"], capture_output=True, text=True)
    p24 = {n: read_wav((tmp / "p24" / f"{n}.wav").read_bytes()) for n in ["vocals", "drums", "bass", "other"]}
    ok(r.returncode == 0 and all(len(d[2]) == len(mix) for d in p24.values())
       and sum_error(mix, [d[2] for d in p24.values()]) < 1e-5, "CLI default pcm24 stems sum to the mix")
    ok(not list((tmp / "p24").glob("*.part")) and "built in" in r.stderr and "placeholder, placeholder" not in r.stderr,
       "no partial files left; the summary names the model once")
    r = subprocess.run([str(BIN), str(tmp / "mix.wav"), "--stems", "vocals, drums", "-o", str(tmp / "p24"), "--json", "-"],
                       capture_output=True, text=True)
    ok(r.returncode == 0 and smoke.as_json(r.stdout)["stems"] == ["vocals", "drums", "other"], "--stems 'vocals, drums' (spaces trimmed)")
    ok("bass.wav" in r.stderr and "earlier run" in r.stderr, "stems left from an earlier run are pointed out")
    r = subprocess.run([str(BIN), str(tmp / "mix.wav"), "--stems", "instrumental", "--format", "float32", "-o", str(tmp / "inst"),
                        "--json", "-"], capture_output=True, text=True)
    inst = read_wav((tmp / "inst" / "instrumental.wav").read_bytes())[2]
    voc = read_wav((tmp / "out" / "vocals.wav").read_bytes())[2]
    ok(r.returncode == 0 and smoke.as_json(r.stdout)["stems"] == ["instrumental"]
       and max(abs(inst[i] - (mix[i] - voc[i])) for i in range(len(mix))) < 1e-5, "--stems instrumental alone is the mix minus the vocals")
    r = subprocess.run([str(BIN), str(tmp / "mix.wav"), "--stems", "other", "--format", "float32", "-o", str(tmp / "oth")],
                       capture_output=True, text=True)
    oth = read_wav((tmp / "oth" / "other.wav").read_bytes())[2]
    full_other = read_wav((tmp / "out" / "other.wav").read_bytes())[2]
    ok(r.returncode == 0 and max(abs(a - b) for a, b in zip(oth, full_other)) < 1e-5, "--stems other alone is the model's other")
    for bad in (["--chunk", "1e15"], ["--chunk", "61"], ["--chunk", "0"], ["--overlap", "15"], ["--threads", "0"]):
        r = subprocess.run([str(BIN), str(tmp / "mix.wav"), "-o", str(tmp / "bad"), *bad], capture_output=True, text=True)
        ok(r.returncode == 1 and "error:" in r.stderr and not (tmp / "bad").exists(), f"{' '.join(bad)} is refused before any work")
    r = subprocess.run([str(BIN), str(tmp / "mix.wav"), "--chunk", "2", "--overlap", "0.5", "--threads", "3", "--format", "float32",
                        "-o", str(tmp / "small"), "--json", "-"], capture_output=True, text=True)
    meta = smoke.as_json(r.stdout)
    small = [read_wav((tmp / "small" / f"{n}.wav").read_bytes())[2] for n in ["vocals", "drums", "bass", "other"]]
    ok(r.returncode == 0 and meta["chunks"] == 2 and sum_error(mix, small) < 1e-5, "--chunk 2 --overlap 0.5 --threads 3")
    # Past full scale: pcm clips, which is reported; float32 keeps the sum.
    n = 44100
    loud_l = [1.4 * math.sin(2 * math.pi * 220 * i / n) for i in range(n)]
    loud_r = [1.4 * math.sin(2 * math.pi * 330 * i / n) for i in range(n)]
    write_float_wav(tmp / "loud.wav", loud_l, loud_r)
    r = subprocess.run([str(BIN), str(tmp / "loud.wav"), "--format", "pcm16", "-o", str(tmp / "loud"), "--json", "-"],
                       capture_output=True, text=True)
    meta = smoke.as_json(r.stdout)
    ok(r.returncode == 0 and meta["clipped"] is True and meta["mix_peak"] > 1.3 and "past full scale" in r.stderr
       and "float32" in r.stderr, "clipping in pcm16 is reported (JSON and a warning)")
    r = subprocess.run([str(BIN), str(tmp / "loud.wav"), "--format", "float32", "-o", str(tmp / "loudf"), "--json", "-"],
                       capture_output=True, text=True)
    ok(r.returncode == 0 and smoke.as_json(r.stdout)["clipped"] is False and "past full scale" not in r.stderr,
       "float32 does not clip")

    # Memory does not grow with the song: 4 minutes needs little more than 30 s (the mix itself).
    if platform.system() in ("Linux", "Darwin"):
        write_long_mix(tmp / "short.wav", 30)
        write_long_mix(tmp / "long4.wav", 240)
        rc1, short_mb, how1 = peak_memory_mb([str(BIN), str(tmp / "short.wav"), "-o", str(tmp / "mem"), "--threads", "2"])
        rc2, long_mb, how2 = peak_memory_mb([str(BIN), str(tmp / "long4.wav"), "-o", str(tmp / "mem"), "--threads", "2"])
        bounded = rc1 == 0 and rc2 == 0 and long_mb - short_mb < 250
        ok(bounded, f"memory is bounded by the chunks, not the song (30 s: {short_mb:.0f} MB ({how1}), 240 s: {long_mb:.0f} MB ({how2}))")
        if not bounded:  # what the growth follows: the length, the output written, or the workers
            write_long_mix(tmp / "mid.wav", 120)
            for label, wav, extra in [("120 s", "mid.wav", []), ("240 s, pcm16", "long4.wav", ["--format", "pcm16"]),
                                      ("240 s, float32", "long4.wav", ["--format", "float32"]),
                                      ("240 s, 1 thread", "long4.wav", ["--threads", "1"]),
                                      ("30 s, 1 thread", "short.wav", ["--threads", "1"])]:
                threads = [] if "--threads" in extra else ["--threads", "2"]
                args = [str(BIN), str(tmp / wav), "-o", str(tmp / "mem"), *threads, *extra]
                rc, mb, how = peak_memory_mb(args)
                print(f"       {label}: {mb:.0f} MB ({how}), exit {rc}")

    print("== server")
    port = smoke.free_port()
    base = f"http://127.0.0.1:{port}"
    env = dict(os.environ, BACKTRACK_API_KEY="")
    srv = subprocess.Popen([str(BIN), "serve", "--port", str(port), "--quiet"], env=env, stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True)
    try:
        for _ in range(100):
            try:
                if smoke.request(base + "/health", timeout=1)[0] == 200:
                    break
            except OSError:
                time.sleep(0.1)
        st, _, raw = smoke.request(base + "/health")
        ok(st == 200 and smoke.as_json(raw)["app"] == "explode", "GET /health")
        st, _, raw = smoke.request(base + "/info")
        info = smoke.as_json(raw)
        ok(st == 200 and info["role"] == "separation" and info["stems"] == ["vocals", "drums", "bass", "other"]
           and info["on_request_stems"] == ["instrumental"], "GET /info: stems and on_request_stems, as Song Deck reads them")
        hint = info.get("max_response_seconds_hint", {})
        ok(500 < hint.get("pcm16", 0) < 600 and hint["pcm16"] > hint["pcm24"] > hint["float32"]
           and info["response_chars_per_stem_second"]["pcm16"] == 235200, "GET /info: the response length limit per format")
        st, _, raw = smoke.request(base + "/")
        ok(st == 200 and b'data-app="explode" data-theme="blast-zone"' in raw, "the page opens in Explode's theme (blast-zone)")

        audio = base64.b64encode((tmp / "mix.wav").read_bytes()).decode()

        def separate(**extra):
            return smoke.request(base + "/separate", {"audio_base64": audio, **extra})

        st, hdr, raw = separate(stems=["drums", "bass", "vocals", "other"])
        res = smoke.as_json(raw)
        ok(st == 200 and sorted(res["stems"]) == ["bass", "drums", "other", "vocals"] and res["model"] == "placeholder"
           and res["passes"] == 1, "POST /separate with Song Deck's default stems")
        ok(res["names"] == ["drums", "bass", "vocals", "other"], "'names' gives the stems in the order asked for")
        ok(res["clipped"] is False and set(res["peaks"]) == set(res["stems"]) and 0 < res["mix_peak"] <= 1, "peaks reported")
        ok(bool(hdr.get("X-Job-Id")), "X-Job-Id header")
        decoded = {k: read_wav(base64.b64decode(v)) for k, v in res["stems"].items()}
        ok(all(d[0] == 44100 and d[1] == 2 and len(d[2]) == len(mix) for d in decoded.values()), "stems are 44.1 kHz stereo WAV")
        # 16-bit stems: each is rounded on its own, so allow a few steps of 1/32768.
        ok(sum_error(mix, [d[2] for d in decoded.values()]) < 4e-4, "stems sum to the mix (16-bit)")
        st, _, raw = separate(stems=["vocals", "instrumental"], augment=True, format="float32")
        res = smoke.as_json(raw)
        ok(st == 200 and sorted(res["stems"]) == ["instrumental", "vocals"] and res["passes"] == 2, "vocals/instrumental with augment")
        ok(sum_error(mix, [read_wav(base64.b64decode(v))[2] for v in res["stems"].values()]) < 1e-5, "float32 stems sum to the mix")
        st, _, raw = separate(stems=["vocals"])
        ok(st == 200 and sorted(smoke.as_json(raw)["stems"]) == ["other", "vocals"], "a lone stem comes with 'other' holding the rest")
        st, _, raw = separate(passes=3)
        res = smoke.as_json(raw)
        ok(st == 200 and res["passes"] == 3 and res["passes_computed"] == 1, "passes 3 (the placeholder computes one)")
        st, _, raw = separate(stems=[" instrumental "], format="float32")
        res = smoke.as_json(raw)
        inst = read_wav(base64.b64decode(res["stems"]["instrumental"]))[2] if st == 200 else []
        ok(st == 200 and res["names"] == ["instrumental"] and len(inst) == len(mix)
           and max(abs(inst[i] - (mix[i] - voc[i])) for i in range(len(mix))) < 1e-5, "instrumental alone is the mix minus the vocals")
        st, _, raw = separate(stems=["bass", "vocals"], chunk=2, overlap=0.5)
        res = smoke.as_json(raw)
        ok(st == 200 and res["names"] == ["bass", "vocals", "other"] and res["chunks"] == 2, "chunk and overlap in the request")
        st, _, raw = separate(chunk=1e15)
        ok(st == 400 and "chunk" in smoke.as_json(raw)["error"], "a huge chunk is 400")
        st, _, raw = separate(overlap=-1)
        ok(st == 400, "a negative overlap is 400")
        loud = base64.b64encode((tmp / "loud.wav").read_bytes()).decode()
        st, _, raw = smoke.request(base + "/separate", {"audio_base64": loud, "format": "pcm24"})
        ok(st == 200 and smoke.as_json(raw)["clipped"] is True, "clipping is reported over HTTP")

        st, _, raw = separate(stems=["kazoo"])
        ok(st == 400 and "kazoo" in smoke.as_json(raw)["error"], "an unknown stem is 400")
        st, _, raw = separate(stems=["other", "instrumental"])
        ok(st == 400, "other and instrumental together are 400")
        st, _, raw = separate(stems="vocals")
        ok(st == 400, "stems that are not an array are 400")
        st, _, raw = separate(model="htdemucs")
        ok(st == 404, "an unknown model is 404")
        st, _, raw = separate(passes=9)
        ok(st == 400, "passes out of range is 400")
        st, _, raw = smoke.request(base + "/separate", {"stems": ["vocals"]})
        ok(st == 400 and "audio_base64" in smoke.as_json(raw)["error"], "missing audio is 400")
        st, _, raw = smoke.request(base + "/separate", {"audio_base64": base64.b64encode(b"not audio").decode()})
        ok(st == 400, "undecodable audio is 400")

        # A long song, cancelled mid-job: the job answers 409 and the server stays healthy.
        write_mix(tmp / "long.wav", 60.0, rate=22050)
        long_audio = base64.b64encode((tmp / "long.wav").read_bytes()).decode()
        holder = {}
        t = threading.Thread(target=lambda: holder.setdefault(
            "r", smoke.request(base + "/separate", {"audio_base64": long_audio, "augment": True}, timeout=300)))
        t.start()
        stage, deadline = "", time.time() + 120
        while not stage.startswith("chunk") and time.time() < deadline:
            jobs = smoke.as_json(smoke.request(base + "/health")[2])["active_jobs"]
            stage = next((j.get("stage", "") for j in jobs if j["state"] == "running"), "")
            time.sleep(0.02)
        smoke.request(base + "/cancel", {})
        t.join(300)
        st = holder.get("r", (0,))[0]
        ok(stage.startswith("chunk") and ", pass " in stage, f"/health reports the chunk and pass ({stage!r})")
        ok(st == 409, f"POST /cancel stops a running job ({st})")
        ok(smoke.as_json(smoke.request(base + "/health")[2])["jobs"]["running"] == 0, "server healthy after cancel")
    finally:
        srv.terminate()
        try:
            srv.wait(10)
        except subprocess.TimeoutExpired:
            srv.kill()

    print(f"\npassed: {passed}, failed: {failed}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()

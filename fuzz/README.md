# Fuzzing

libFuzzer harnesses for everything the servers read from outside. Each runs under AddressSanitizer
and UndefinedBehaviorSanitizer, with coverage instrumentation in every target, ggml included.
Building and running them is in [docs/building.md](../docs/building.md#fuzzing). CI runs each one
for a minute from the seeds here (`.github/workflows/ci.yml`, the `fuzz` job).

| Target | Input | Dictionary | `-max_len` | What it checks besides "no crash" |
| --- | --- | --- | --- | --- |
| `fuzz-decode-audio` | an uploaded file's bytes (WAV, FLAC, MP3) | `audio.dict` | 65536 | Decoding stays within its length limit (30 s here), and its result is well formed and finite. Results up to 2 s then go through Surveil's mixdown and resampling and Explode's fold-down to 44.1 kHz stereo. |
| `fuzz-base64` | the text of `audio_base64` | none | 4096 | What decodes re-encodes to text that decodes to the same bytes, and any bytes survive encode then decode. |
| `fuzz-gguf-model` | a `.gguf` model file | `gguf.dict` | 131072 | ggml's GGUF reader, the typed metadata accessors and `Model::load`'s checks; a model that loads has a usable spec. Loaded models are not run (one pass is a full chunk of convolutions, tens of seconds under the sanitizers). |
| `fuzz-context` | one byte choosing the source (bit 7: pitch bends), then the `context` JSON | `context.dict` | 4096 | An accepted context drives note picking (key and chord priors, grid snapping) over fixed activations. The notes of one pitch never overlap and lie within the audio, and the JSON and MIDI responses are built. |

`corpus/<target>/` holds the seeds, and `make_corpus.py` writes them. Every WAV shape is there
(8-, 16- and 24-bit, float, extensible 5.1, RF64), plus FLAC, MP3 and MS-ADPCM from ffmpeg, the
two placeholder models, base64 variants and contexts. Files named `regression-*` are inputs that
once crashed a target; `make_corpus.py` keeps them. Run it again only to change the seeds:

```bash
python3 fuzz/make_corpus.py build/backtrack-surveil
```

## Running one

Give libFuzzer a working folder first: it adds the inputs it finds there and only reads the seeds.
Inside the build folder, it stays out of git.

```bash
mkdir -p build-fuzz/work/audio
./build-fuzz/fuzz-decode-audio build-fuzz/work/audio fuzz/corpus/decode-audio -dict=fuzz/audio.dict \
  -max_len=65536 -max_total_time=600 -artifact_prefix=build-fuzz/work/
```

libFuzzer's default limits stay on: 2 GB of memory, which includes any single allocation that
large, and 20 minutes for one input (`-timeout=` changes it). A header that makes a decoder
allocate gigabytes counts as a crash.

## A crash

libFuzzer writes the input as `crash-<sha1>` (or `oom-`, `timeout-`, `leak-`) under
`-artifact_prefix`. CI uploads them as the `fuzz-artifacts` artifact. To reproduce it, run the
target on that file:

```bash
./build-fuzz/fuzz-decode-audio crash-0123abcd
```

Shrink it first with `-minimize_crash=1 -exact_artifact_path=min`. Then fix the bug and add a
regression test to `tests/core_tests.cpp`. Finally, copy the input to
`corpus/<target>/regression-<what>` so every later run starts from it.

## Not reported

Two of Clang's checks are off in ggml's own code: the `ggml-base` and `ggml-cpu` targets
(`CMakeLists.txt`). BackTrack's code keeps every check.

- `function`: ggml's CPU backend calls its fp32-to-fp16 converters through a table of `void *`
  function pointers (`ggml-cpu.c`, `from_float`). That happens on every model run, whatever the
  input, and is the same on every real ABI.
- `enum`: ggml's GGUF reader loads a file's type number into its `gguf_type` enum before checking
  it (`gguf.cpp`), then refuses the file if the number is out of range.

Both are upstream code at the pinned commit. GCC's UndefinedBehaviorSanitizer, which the
`sanitizers` job uses, has no `function` check. It does check `enum`, but that job's tests never
give the reader a bad type number.

# Building

![BUILD IT. Three lines: npm ci, cmake -B build, cmake --build build -j](images/banner-building.jpg)

Needs CMake 3.16+, a C++17 compiler, Git, and Node.js/npm (only to fetch ggml). Python 3 runs
the smoke tests.

```bash
npm ci                      # fetches and verifies the pinned ggml (scripts/install-vendor.js)
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build      # unit tests
python3 scripts/smoke-test.py   # CLI and HTTP server, end to end
python3 scripts/smoke-test-explode.py   # the same for backtrack-explode
```

## ggml

Both apps run on standalone [ggml](https://github.com/ggml-org/ggml), pinned in
`packaging/vendor/ggml.conf` to `f1aa6a3` (ggml 0.27.0): the revision Onyx Engine's llama.cpp pin last
synced, so a ggml fix or a new GPU backend reaches Onyx Engine and BackTrack together. The
vendoring scripts are Onyx Engine's, copied unchanged (`packaging/make-vendor-package.sh`,
`packaging/vendor/lib.sh`, `scripts/vendor.sh`, `scripts/install-vendor.js`); only the spec file
is ours. See Onyx Engine's `docs/building.md` for how specs work.

CMake looks for the source in this order:

1. `-DBACKTRACK_GGML_DIR=<path>`
2. `node_modules/@jxburros/ggml-source` (what `npm ci` installs; its commit stamp must match the pin)
3. `vendor/ggml` (a tree you placed by hand, for offline work)

`npm run vendor` (or `npm run vendor -- /path/to/ggml-checkout`) stages a pruned tarball and
installs it instead.

When Onyx Engine moves its llama.cpp pin, move this one with it: from an Onyx Engine checkout,
`scripts/check-ggml-pin.sh ../BackTrack/packaging/vendor/ggml.conf` prints the commit to use.

## GPU backends

Same switches as Onyx Engine, forwarded to ggml:

```bash
cmake -B build -DBACKTRACK_VULKAN=ON     # or BACKTRACK_CUDA, BACKTRACK_METAL, BACKTRACK_HIP, BACKTRACK_BLAS
```

`backtrack-surveil devices` lists what a build can use; `--device NAME` picks one (the default
is the best available).

For a portable CPU build (CI, releases) add `-DGGML_NATIVE=OFF`.

## CPU features

A default build (`GGML_NATIVE=ON`) uses every instruction the building machine has, so it runs
there but maybe not on an older computer. The release archives and the desktop installers for
x64 (Windows, Linux, Intel macOS) are built with `-DGGML_NATIVE=OFF -DGGML_AVX=ON -DGGML_AVX2=ON
-DGGML_FMA=ON -DGGML_F16C=ON` (`release.yml`, `desktop.yml`), so they need AVX2, FMA and F16C:
Intel Core from Haswell (2013) on, AMD from Excavator (2015) and Zen (2017) on. There is no
fallback at run time; on a CPU without them the binary stops with an error at start-up. The
Apple Silicon build has no such requirement.

For an older x64 CPU, build from source on that machine (the default `GGML_NATIVE=ON` picks what
it has), or build a portable binary without those instructions:

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release -DGGML_NATIVE=OFF \
  -DGGML_AVX2=OFF -DGGML_FMA=OFF -DGGML_F16C=OFF    # AVX only (Sandy Bridge, 2011, and later)
# add -DGGML_AVX=OFF for SSE only (any x64 CPU); slower, the notes are the same
```

## Sanitizers

CI also builds on Linux with AddressSanitizer and UndefinedBehaviorSanitizer and runs the unit
tests and both smoke tests (`ci.yml`, the `sanitizers` job). To do the same:

```bash
flags="-fsanitize=address,undefined -fno-omit-frame-pointer"
cmake -B build-asan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DGGML_NATIVE=OFF -DGGML_CCACHE=OFF \
  -DCMAKE_C_FLAGS="$flags" -DCMAKE_CXX_FLAGS="$flags" \
  -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined"
cmake --build build-asan -j
export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
./build-asan/backtrack-tests
ASAN_OPTIONS=detect_leaks=0 python3 scripts/smoke-test.py build-asan/backtrack-surveil
ASAN_OPTIONS=detect_leaks=0 python3 scripts/smoke-test-explode.py build-asan/backtrack-explode
```

Leak detection is on for the unit tests and off for the smoke tests, whose servers are stopped
from outside mid-life (a leak report at that point says little); they pass with it on too, as of
0.7.0.

## Fuzzing

`fuzz/` holds libFuzzer harnesses for what the servers read from outside: uploaded audio (WAV,
FLAC, MP3, and what both apps do right after decoding), base64, model files and the
transcription context (with the note picking it steers). CI runs each for a minute (`ci.yml`, the
`fuzz` job). They need Clang with its fuzzer runtime (on Ubuntu, `clang` and
`libclang-rt-18-dev`):

```bash
cmake -B build-fuzz -DBACKTRACK_FUZZ=ON -DBACKTRACK_BUILD_TESTS=OFF -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DGGML_NATIVE=OFF -DGGML_CCACHE=OFF
cmake --build build-fuzz -j --target fuzz-decode-audio fuzz-base64 fuzz-gguf-model fuzz-context
mkdir -p build-fuzz/work && ./build-fuzz/fuzz-decode-audio build-fuzz/work fuzz/corpus/decode-audio \
  -dict=fuzz/audio.dict -max_total_time=300
```

[fuzz/README.md](../fuzz/README.md) has each target's input, dictionary and settings, and what to
do with a crash.

## WebAssembly

Surveil also builds with Emscripten, for Song Deck's page; see [wasm/README.md](../wasm/README.md):

```bash
bash scripts/install-emsdk.sh ~/emsdk && source ~/emsdk/emsdk_env.sh
emcmake cmake -B build-wasm -DCMAKE_BUILD_TYPE=Release && cmake --build build-wasm -j
```

## Layout

![How it fits: core/, the two apps, and the three ways in (CLI, page, Song Deck)](images/architecture.jpg)


```
core/            audio decode (WAV/FLAC/MP3 via dr_libs), resampling, FFT, harmonic CQT,
                 music theory, MIDI writer, ggml/GGUF helpers, progress and cancellation
server/          shared HTTP layer (bridge rules, /health /cancel, auth, CORS, job queue)
ui/              the page both binaries serve, with its CSS, scripts and fonts (embedded at configure
                 time by cmake/EmbedPage.cmake; the look is design/AGENT-SPEC.md)
apps/surveil     transcriber: model graph, placeholder models, note picking, CLI and server
apps/explode     separator (S0)
wasm/            the WebAssembly build of Surveil and its JS wrapper (T4)
training/        training code (T1)
third_party/     cpp-httplib, nlohmann/json, dr_libs
tests/           unit tests
scripts/         vendoring, test audio, smoke test
design/          the design language: boards, tokens, the reference CSS, and the scripts that
                 draw the boards and these docs' pictures (design/source/, with Vixl)
```

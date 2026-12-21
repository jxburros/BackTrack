# dr_libs (vendored)

`dr_wav.h`, `dr_flac.h` and `dr_mp3.h` from [mackron/dr_libs], commit
`dfe8377631000664666519fdb83da193fd8037f4`, copied verbatim except for one local patch (below). Each is
available as public domain (Unlicense) or MIT No Attribution, at our choice;
`LICENSE` is the MIT-0 text from the headers.

They decode WAV (PCM 8–32 bit, IEEE float, A-law, µ-law, ADPCM), FLAC and
MP3 for `core/src/audio.cpp`. The implementations are compiled once, in that
file.

[mackron/dr_libs]: https://github.com/mackron/dr_libs

## Local patch

`dr_wav.h`, MS-ADPCM decoding (four lines, marked `BackTrack:`): `nibble * delta` was computed
in 32 bits, and `delta` may grow to `0x7FFFFFFF`, so a crafted file overflowed a signed integer
(undefined behaviour; found by `fuzz/`, the `fuzz-decode-audio` target). The sum is now taken
in 64 bits and saturated to the 16-bit sample range, which the next line clamped it to anyway.
Files that never overflowed decode exactly as before. Keep the patch when updating dr_libs,
unless upstream has fixed it.

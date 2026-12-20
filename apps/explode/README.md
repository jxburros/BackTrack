# BackTrack Explode

The stem separator. Its plan is [docs/plans/explode.md](../../docs/plans/explode.md); the HTTP
API is in [docs/http-api.md](../../docs/http-api.md#backtrack-explode).

**Milestone S0 is built:** the app runs end to end on the shared core with a placeholder model.
Song Deck can use it as a separator and gets stems that sum to the mix. Its stems are rough: the
first trained model is S2 (vocals and instrumental), after S1's training data.

| File          | What it is                                                                         |
| ------------- | ---------------------------------------------------------------------------------- |
| `explode.h`   | The pipeline's interface: models, the stem plan, options and the result            |
| `explode.cpp` | Chunking with crossfades, averaging passes, residual share-out, the placeholder    |
| `main.cpp`    | The command line and the server (`POST /separate`, `GET /info`, port 8827)         |

It reuses from M2: `core/` (decoding, resampling, `encode_wav`, `Progress` for per-chunk progress
and cancellation, and the new `Stft` in `core/include/backtrack/stft.h`), `server/`'s
`BridgeServer`, the page in `ui/` (an `explode` view in the `blast-zone` theme) and the command-line
helpers in `apps/common/cli.h`, shared with Surveil.

## How a song is separated

1. Decode, then resample to 44.1 kHz stereo (`to_stereo_44k`). Mono is doubled; 3-8 channels are
   folded down from the standard WAV/FLAC layouts (L R C, quad, 5.0, 5.1, 6.1, 7.1): centre to
   both sides at -3 dB, surrounds to their side at -3 dB, a back centre to both at -6 dB, LFE left
   out, each side normalised by its gains so the fold can't clip. Other channel counts: even
   channels left, odd right, averaged. That is the mix the stems add up to. Input that gives no
   44.1 kHz sample at all is an error.
2. Cut into chunks (`chunk_layout`): 20 s with at least 1 s of overlap by default, or the model's
   own `chunk_seconds` and `overlap_seconds`; `--chunk` (2-60 s) and `--overlap` (0.1 s to half
   the chunk) override them. Every chunk is full length: they are spread evenly from the start to
   the end, so the last one isn't a short scrap with little context.
3. Chunks are separated on several threads (`--threads`; by default one per CPU, at most 4),
   never more than threads + 1 chunks ahead of the one being written out. Per chunk and pass: the STFT (the
   model's `n_fft` and `hop`: 2048-point periodic Hann, hop 512, centred frames), then the model,
   which returns an estimate of each of its stems' spectrograms.
4. The residual, the mix minus the sum of the estimates, is shared out bin by bin by each stem's
   power there (as Song Deck's `reconcileParts` does), so the stems' spectra sum to the mix's.
5. The model's stems are added into the stems asked for (`plan_stems`, below), and the inverse
   STFT gives them back as audio. The STFT reconstructs exactly, so the stems sum to the chunk.
6. Chunks are crossfaded with linear ramps over the overlap; the weights are normalised by their
   sum, so the stems sum to the whole mix (to within about 1e-6 in float32) whatever the overlap.
7. Passes (`--augment` is 2; `--passes` up to 4): plain, polarity flipped and channels swapped,
   flipped only, swapped only. Each pass's transform is undone on its stems and the passes are
   averaged, which keeps the sum. A model whose output only flips or swaps with its input
   (`ModelInfo::equivariant`, true for the placeholder) would give the same stems from every
   pass, so one is computed and `passes` is still reported as asked (with `passes_computed`).
8. Finished samples are handed on as soon as no later chunk overlaps them (`separate_stream`):
   the command line writes them straight into `DIR/<stem>.wav` (as `.part` files, renamed at the
   end), the server straight into each stem's base64 WAV. Memory is the mix plus the chunks in
   flight (about 200 MB per 20 s chunk with the placeholder), not a multiple of the song: a
   10-minute song peaks at about 0.5 GB on one thread and 1.2 GB on four (it was 2.2 GB).

Results don't depend on the thread count. The output is the same whether a chunk is separated
first or last.

### Which stems come back

The stems asked for, in that order (names are trimmed). The rest of the mix:

- `other` or `instrumental` asked for with other stems holds the model's stems not asked for
  (`vocals,instrumental` is a two-stem split). Asking for both is an error.
- `instrumental` never holds the vocals: asked for without `vocals` (alone, say), the vocals are
  computed and left out, so it is the mix minus the vocals.
- `other` alone is the model's own `other`: the mix minus its vocals, drums and bass.
- Otherwise, when nothing asked for can hold the rest, `other` is added with it: `vocals` gives
  `vocals` and `other`.

The stems sum to the mix except where a request leaves stems out (the two cases above).

### Clipping

`pcm16` and `pcm24` can't hold samples past full scale, so a stem that goes past it is clipped
and the stems no longer sum exactly to the mix. Explode reports it: a warning on the command line
and `"clipped": true` with each stem's `peaks` in the JSON. `float32` keeps every stem exact.

## The placeholder model

No training and no weights: soft masks from three cues, the same for both channels.

- **Percussive or harmonic:** median filters over the magnitude, across 17 frames (harmonic
  sounds are steady in time) and across 17 bins (hits are spread across frequency).
  Percussive share = P² / (H² + P²). That share is **drums**.
- **Low:** of the harmonic part, the share below about 150 Hz (a fourth-order roll-off) is
  **bass**.
- **Centred:** of the harmonic part above that, how alike the two channels are in a bin, and a
  120 Hz-8 kHz band, give **vocals**. Anything centred (a mono synth, a centred guitar) lands
  there too.
- **Other** is the rest.

The masks see only magnitudes and how alike the two channels are, so flipping the polarity or
swapping the channels gives the same stems (within about 1e-7): `--augment` and `--passes` don't
change its output, and it computes one pass.

On a synthetic mix (a vibrato voice, a bass line, kick and noise hits, a wide pad) it reaches SDR
of about 15 dB on the voice, 9 dB on the bass and 2 dB on the drums. Real songs are much harder:
use it to try the app and the wiring, and Demucs or a RoFormer model for real stems.

## A trained model (S2)

A trained model implements `explode::Model` (`separate()` returns per-stem spectra for a chunk)
and loads from GGUF with `audio.task = separate`, its stems and its STFT and chunk settings
([GGUF metadata](../../docs/gguf-metadata.md)) into `ModelInfo` (`n_fft`, `hop`,
`chunk_seconds`, `overlap_seconds`), which the pipeline already uses. `Registry` lists it next to
the placeholder. A model that runs its own ggml threads sets `max_parallel = 1`, so chunks are not
separated at once on top of them; `separate()` must otherwise be safe to call from several
threads. Everything around it, chunking, passes, the share-out, the server and the page, is
already here.

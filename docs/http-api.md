# HTTP API

![THE WIRE: POST /transcribe, GET /health, GET /info, POST /cancel on 127.0.0.1:8826](images/banner-http.jpg)

Both apps serve Song Deck's bridge contracts (`packages/ai/src/contracts.ts` in Song Deck; Song
Deck owns them) through the shared layer in `server/`, which follows the same rules as Song
Deck's own Python bridges (`bridges/songdeck_bridge/server.py`). This page covers BackTrack
Surveil, then [BackTrack Explode](#backtrack-explode) (`POST /separate`, port 8827).

```
backtrack-surveil serve              # http://127.0.0.1:8826, page at /
```

## One job, start to finish

This is what the page does, and what Song Deck's adapter does without the polling.

![Sequence: GET /info; POST /transcribe with X-Job-Id; GET /health every 400 ms reports the stage and fraction; POST /cancel answers the job with 409; otherwise 200 with notes, key, tempo and midi_base64](images/http-lifecycle.jpg)

## Rules common to both apps

| Rule              | Behaviour                                                                                                                                                                                         |
| ----------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Bind address      | `127.0.0.1` unless `--host` says otherwise. Bound anywhere else without `--api-key`, the server warns that anyone who can reach it can use it.                                                     |
| Host check        | DNS-rebinding protection. Without an API key, a request's `Host` must be one of this machine's own names: `localhost`, `127.0.0.1`, `::1`, the bound address, the host name (and `name.local`) and the addresses of its network interfaces, plus any `--allow-host NAME` (repeatable). Anything else gets 403, wherever the server is bound. With an API key and a non-loopback `--host`, any `Host` is accepted (behind a reverse proxy, say): the key protects it. |
| Auth              | Off by default. `--api-key KEY` (or `$BACKTRACK_API_KEY`) requires `Authorization: Bearer KEY` on everything except `GET /health` and the page (`GET /` and its files: CSS, scripts, fonts). Compared in constant time. 401 otherwise. |
| CORS              | Allowed origins are Song Deck's studio and local server (`http://localhost:5173`, `http://127.0.0.1:5173`, `http://localhost:7788`, `http://127.0.0.1:7788`) plus the page's own origin. 5173 is the port of the studio's development server, which is Vite's default port: any Vite dev server on this machine at that port is allowed too, so pass `--allow-origin` if that matters to you. The page's own origin (`http://<Host>`) counts only when the `Host` is one of the names in the Host check above. `--allow-origin URL` (repeatable) replaces the list; `*` allows any. Other origins get 403. Preflights (including Private Network Access) answer 204. Responses expose `X-Job-Id`, `X-Cancelled-Jobs` and `Retry-After` to scripts. |
| Errors            | Non-2xx with `{"error": "<message>"}`: 400 invalid input, 401 auth, 403 origin or host, 404 unknown model or endpoint, 409 busy or cancelled, 413 body too large, 503 shutting down or loading.     |
| Jobs              | One job runs at a time; up to `--max-queue` (default 4, 0 to 1000) wait behind it, in arrival order, and more get 409 `busy: ...` with `Retry-After: 5`. A full queue is answered before the request body is read or parsed. A job stops when its client disconnects or on `POST /cancel`. `X-Job-Id` (request or generated) comes back on the response. |
| Body size         | 512 MB by default (`--max-body-mb`, 1 or more); a larger body gets 413. Base64 makes the body about 4/3 the size of the audio file. While a job waits and runs, the server keeps only the decoded audio bytes, not the request body or its JSON. |
| Input length      | 3600 s (one hour) by default; longer audio is a 400 (`the audio is longer than the 3600 s limit`). `--max-seconds S` (up to 86400) changes it; `GET /info` reports it as `max_seconds`. Audio under 10 ms is a 400 too. Lengths a file's header claims (an RF64 `ds64` chunk, FLAC `STREAMINFO`, an MP3 Xing tag) are not trusted: decoding reads what is actually there and stops at the limit. |
| Memory            | Surveil's peak is set by the front end's output (8 harmonics × 264 bins × 86 frames a second): about 60 MB per minute of audio, so about 3.5 GB for an hour-long input, plus the request while it is read. Lower `--max-seconds` on a small machine. |

## `POST /transcribe`

Song Deck's `TranscriptionBridgeRequest`, plus the optional `context` the plan adds, plus
`include_midi` for the page.

```jsonc
{
  "audio_base64": "<WAV, FLAC or MP3 bytes, base64>",
  "source": "bass",            // mix | vocals | bass | drums | piano | guitar | melody | other (default mix)
  "pitch_bends": true,         // optional: notes[].bend
  "model": "placeholder",      // optional: a model id from /info, or a stem name ("drums")
  "context": {                 // optional, every field optional
    "key": "E minor",          // lowers out-of-key pitches; returned as "key", normalised (below)
    "tempo": 100,              // BPM; pulls note starts to the 16th-note grid; echoed as "tempo"
    "chords": [{ "symbol": "Em", "start": 0, "end": 2.4 }],  // lowers non-chord tones in each span
    "program": 34,             // General MIDI program reported on each note
    "pitch_range": [28, 67],   // lowest and highest MIDI note of the part (else the stem's range)
    "monophonic": true         // one note at a time (else bass, vocals and melody are)
  },
  "include_midi": false        // optional: also return "midi_base64" (a Standard MIDI File)
}
```

The contract says WAV; the server sniffs the bytes, so FLAC and MP3 work too.

`context.key` accepts names like `"A minor"`, `"Am"`, `"Eb"`, `"C# major"`, `"f# min"` or
`"D dorian"`, and comes back in the response's `key` (and the MIDI file's key signature) in
BackTrack's own spelling: one fixed name per tonic, then the mode. So `"C# major"` comes back as
`"Db major"`, `"Gb"` as `"F# major"`, `"A# minor"` as `"Bb minor"` and `"Am"` as `"A minor"`;
it is the same key, not an echo of the string sent.

Response, Song Deck's `TranscriptionBridgeResponse` plus `model`:

```jsonc
{
  "notes": [
    {
      "pitch": 40, "start": 0.0116, "end": 0.6734,   // MIDI note, seconds
      "velocity": 113,                              // 1..127
      "confidence": 0.892,                          // the model's mean likelihood over the note, 0..1
      "bend": [[0.0, -4.3], [0.5, 2.1]],            // with pitch_bends: [position 0..1, cents]
      "program": 33                                 // context.program, or the stem's default
    }
  ],
  "tempo": 100,          // context.tempo, else estimated from the onsets (omitted below six notes)
  "key": "E minor",      // context.key (normalised), else estimated (pitched models only)
  "model": "placeholder"
}
```

Drum notes use General MIDI drum numbers (kick 36, snare 38, toms 45, closed hi-hat 42, open
hi-hat 46, crash 49, ride 51), last 0.1 s and carry no `program`.

Which model runs: `model` if given (an id, or a stem name, which picks the model for that
stem); else the server's default model, `serve --model X`, if X's `audio.stems` includes
`source`; else the first model whose `audio.stems` includes `source`, trained models before
placeholders. So `serve --model my-bass` makes `my-bass` the default for bass requests, while
drums still go to a drum model.

**Contract note.** `context` is optional and every field in it is optional. Song Deck adopted it
in `TranscriptionBridgeRequest` as:

```ts
context?: {
  key?: string;
  tempo?: number;
  chords?: { symbol: string; start: number; end: number }[];
  program?: number;
  pitch_range?: [number, number];
  monophonic?: boolean;
};
```

## `GET /info`

```jsonc
{
  "name": "BackTrack Surveil", "app": "surveil", "version": "0.0.1", "role": "transcription",
  "models": [
    { "id": "placeholder", "name": "Surveil placeholder (pitched)", "kind": "pitched",
      "stems": ["mix", "vocals", "bass", "piano", "guitar", "melody", "other"],
      "placeholder": true, "license": "MIT", "version": "0.0.1" },
    { "id": "placeholder-drums", "kind": "drums", "stems": ["drums"], "...": "..." }
  ],
  "sources": ["mix", "vocals", "bass", "drums", "piano", "guitar", "melody", "other"],
  "device": "CPU",
  "pitch_bends": true,
  "max_seconds": 3600,             // the input length limit (--max-seconds)
  "context": ["key", "tempo", "chords", "program", "pitch_range", "monophonic"],
  "capabilities": ["AUDIO_TRANSCRIPTION", "AUDIO_TO_MIDI"]
}
```

## `GET /health`

No auth. The page polls it for progress. While Surveil works, `stage` moves through `decode`,
`resample`, `front end`, `model` and `notes`; `progress` is the fraction done, and most of the
wait is the front end and the model:

![Surveil's six stages and where each sits on the progress bar: decode 0%, resample 2%, front end 5-45%, model 45-90%, notes 92%, out 100%](images/surveil-pipeline.jpg)

```jsonc
{
  "status": "ok",                 // ok | loading | shutting-down
  "name": "BackTrack Surveil", "app": "surveil", "version": "0.0.1", "role": "transcription",
  "uptime_seconds": 12.3, "auth_required": false,
  "jobs": { "running": 1, "queued": 0, "max_jobs": 1, "max_queue": 4,
            "completed": 3, "failed": 0, "cancelled": 1, "rejected": 2 },
  "active_jobs": [ { "id": "a1b2c3", "path": "/transcribe", "state": "running",
                     "stage": "model", "progress": 0.62, "seconds": 1.4 } ]
}
```

## `POST /cancel`

`{"job_id"?: "..."}` cancels that job, or every running and queued job. Answers 204 with
`X-Cancelled-Jobs: <n>`. The cancelled request answers 409 `job cancelled (...)`.

## Stopping the server

Ctrl-C or SIGTERM stops it (jobs in progress answer 409 `job cancelled (the server is shutting
down)`). `serve --watch-stdin` also stops it when standard input closes: the desktop apps start
the server with a pipe to its stdin, so it goes when they do, even if they crash.

## Using it from Song Deck

Song Deck's transcription adapter (`packages/ai/src/adapters/transcription-http.ts`) works as
is: add a transcription provider with base URL `http://127.0.0.1:8826`. A one-click preset is
milestone T3.

## BackTrack Explode

```
backtrack-explode serve              # http://127.0.0.1:8827, page at /
```

The rules above apply unchanged (bind address, auth, CORS, errors, jobs, body size).

### `POST /separate`

Song Deck's `SeparationBridgeRequest`, plus `passes`, `format`, `chunk` and `overlap`:

```jsonc
{
  "audio_base64": "<WAV, FLAC or MP3 bytes, base64>",
  "stems": ["drums", "bass", "vocals", "other"],  // optional: default GET /info's "stems"
  "model": "placeholder",      // optional: a model id from /info
  "augment": true,             // optional: average 2 passes (plain, then flipped and swapped)
  "passes": 3,                 // optional, 1-4, overrides augment: plain, flip + swap, flip, swap
  "format": "pcm16",           // optional: pcm16 (default), pcm24 or float32
  "chunk": 20,                 // optional: chunk seconds, 2-60 (default: the model's, 20)
  "overlap": 1                 // optional: overlap seconds, 0.1 to half the chunk (default 1)
}
```

Response, Song Deck's `SeparationBridgeResponse` plus details:

```jsonc
{
  "stems": { "bass": "<WAV base64>", "drums": "...", "other": "...", "vocals": "..." },
  "names": ["drums", "bass", "vocals", "other"],   // the stems in the order asked for
  "model": "placeholder",
  "passes": 2,                 // as asked
  "passes_computed": 1,        // fewer when extra passes can't change the stems (the placeholder)
  "placeholder": true,
  "sample_rate": 44100,        // every stem: 44.1 kHz stereo, as long as the input
  "seconds": 221.4,
  "chunks": 12,
  "peaks": { "bass": 0.41, "drums": 0.87, "other": 0.33, "vocals": 0.52 },  // largest |sample|
  "mix_peak": 0.98,            // of the 44.1 kHz stereo mix
  "clipped": false             // true when a stem went past full scale in pcm16/pcm24
}
```

`stems` is an object keyed by name, and JSON objects have no order (the server writes the keys
sorted); `names` keeps the order asked for.

Which stems come back:

- The ones asked for (names are trimmed: `" vocals"` is `vocals`), listed in that order in
  `names`. A stem the model can't make is a 400 that lists what it can make (Song Deck's adapter
  drops those before asking, from `/info`).
- `other` or `instrumental` asked for with other stems holds the model's stems not asked for, so
  `["vocals", "instrumental"]` is a two-stem split. Asking for both is a 400.
- `instrumental` never holds the vocals: `["instrumental"]` alone is the mix minus the vocals
  (they are computed and left out), and `["drums", "instrumental"]` is drums and bass + other.
- `["other"]` alone is the model's own `other`: the mix minus its vocals, drums and bass.
- Otherwise, when nothing asked for can hold the rest, `other` is added with it, so the stems
  sum to the mix: `["vocals"]` gives `vocals` and `other`.

The stems sum to the input resampled to 44.1 kHz stereo, except where a request leaves stems
out (the two cases above). Mono is doubled; 3-8 channels are folded down from the standard WAV
and FLAC layouts (centre to both sides at -3 dB, surrounds to their side at -3 dB, LFE left
out, normalised so the fold can't clip); more channels go even left, odd right. In `float32`
the sum holds to within about 1e-6 (float rounding); in `pcm16` and `pcm24`, to within the
rounding of each stem, unless a stem goes past full scale: pcm clips it, which `clipped` and
`peaks` report. Use `float32` for loud masters.

`augment` and `passes` average passes with the input's polarity flipped and channels swapped.
The placeholder's masks ignore both, so extra passes can't change its stems: it computes one
(`passes_computed`) and reports `passes` as asked.

While a job runs, `GET /health` reports its `stage` as `decode`, `resample`, then
`chunk 3/12, pass 1/2` per chunk and pass, then `encode`.

**Length limit.** The response is one JSON text with every stem as base64 WAV: 235,200
characters per stem and second in `pcm16` (352,800 in `pcm24`, 470,400 in `float32`). A
browser's `res.json()` can't take a text longer than V8's string limit, 2^29 - 24 (about
537 million) characters, so the practical limits are:

| Stems | `pcm16`           | `pcm24`           | `float32`         |
| ----- | ----------------- | ----------------- | ----------------- |
| 2     | 1141 s (19.0 min) | 760 s (12.7 min)  | 570 s (9.5 min)   |
| 4     | 570 s (9.5 min)   | 380 s (6.3 min)   | 285 s (4.75 min)  |

`/info` gives `response_chars_per_stem_second` and `max_response_seconds_hint` (for its default
stems) so a client can check before sending. A client that parses the response without holding
it in one JavaScript string is limited only by memory. The server holds the encoded stems and
then the response text: two to three times the response size at its peak (about 3 GB for 10
minutes of four `float32` stems). Per-stem downloads or a zip would remove the limit, but change
the contract and need Song Deck to follow.

### Using it from Song Deck

Song Deck's separation adapter (`packages/ai/src/adapters/separation-http.ts`) works as is: add
a separation provider with base URL `http://127.0.0.1:8827`. It reads `stems` and
`on_request_stems` from `/info`, so asking for guitar gets the other stems with guitar left in
`other`. A one-click preset is milestone S3, with the first release.

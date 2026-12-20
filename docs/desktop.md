# The desktop apps

Each BackTrack app also comes as a desktop app: an installer, a Start-menu or Applications entry,
and its own window. There is a third app, **BackTrack**, that holds the others: it finds the ones
you have installed and shows them side by side.

| App | What it is | Installer |
| --- | --- | --- |
| BackTrack Surveil | Surveil's page in its own window, with its models built in (drums, bass and melody: `weights/surveil-*.gguf`) | `BackTrack-Surveil-<version>-<platform>` |
| BackTrack Explode | The same for Explode | not released yet: Explode's desktop app comes with its first release (S3 in the [roadmap](../ROADMAP.md)); until then use `backtrack-explode serve` |
| BackTrack | The hub: drop a track, pick an app; each installed app is a tab | `BackTrack-<version>-<platform>` |

Everything still runs on your machine. The window shows the same page `backtrack-surveil serve`
serves; the app starts that server itself, out of sight, and stops it when you close the window.

## Installing

Download from the [releases page](https://github.com/jxburros/BackTrack/releases). Install
BackTrack Surveil first; install BackTrack too if you want the hub.

**Windows:** run `BackTrack-Surveil-<version>-win32-x64-setup.exe`. It installs for your user
only and needs no administrator rights. The installers are not code-signed yet, so Windows
SmartScreen may say it "protected your PC": click *More info*, then *Run anyway*. The app uses
Microsoft Edge WebView2, which Windows 10 and 11 already have; the installer fetches it if not.

**macOS:** open the `.dmg` (`darwin-arm64` for Apple silicon, `darwin-x64` for Intel) and drag
the app to Applications. The apps are not notarized yet, so the first time macOS says it can't
check the app: open *System Settings → Privacy & Security* and click *Open Anyway* next to the
app's name (or right-click the app, choose *Open*, then *Open*). macOS 11 or later.

**Linux:** `sudo apt install ./BackTrack-Surveil-<version>-linux-x64.deb` on Debian or Ubuntu
(22.04 or later), or make the `.AppImage` executable and run it. The `.deb` also puts
`backtrack-surveil` on your `PATH`.

## Using it

- **BackTrack Surveil** opens on Surveil's page; see [the page](page.md). Drop a track, tap the
  line, export. EXPORT .MID and EXPORT .JSON ask where to save.
- **BackTrack** opens on the hub. Drop a track (or click the drop zone, or tab to it and press
  Enter, to pick one), then click an app's tile: the app opens with the track loaded. The track
  goes to the first app you pick; pick or drop it again to send it to another. HUB, SURVEIL and
  TRAIN in the top bar switch between them; each app keeps its place while you look at another.
  An app that isn't installed says so on its tile, with where to get it; Explode's tile says
  *not released yet* (the hub still runs a `backtrack-explode` it finds, for example one named
  by `BACKTRACK_EXPLODE_BIN`). A file dropped outside the drop zone is ignored, in every window.
- **Song Deck** finds the app as usual: BackTrack Surveil serves on its usual port (8826) when
  it's free. If Song Deck (or another window) already runs Surveil there, the app uses that
  server instead of starting a second one. Each window watches the server it shows: when that
  one stops (you closed the window that started it, or it crashed), the window starts its own
  within a few seconds, on 8826 when it's free, and the page reconnects. The hub's tiles follow
  (STARTING, then READY again). Two windows opened at the same moment don't fight over the port:
  the second uses the first's server.
- **More models:** put `.gguf` files in the shared models folder and reopen the app. It is
  `%LOCALAPPDATA%\BackTrack\models` on Windows, `~/Library/Application Support/BackTrack/models`
  on macOS and `~/.local/share/BackTrack/models` on Linux.

- **Train** (the hub only): trains Surveil's models on your machine, the same pipeline as
  [training at home](training-at-home.md) (which explains each setting).
  - **What to train**: the **drum**, **bass** or **melody** model. Each keeps its own songs and
    runs in the training data folder, and its own **model version** (written into the model and
    its file name; it starts at the next version after the released model and stays put between
    runs until you change it).
  - **Song Deck folder** and, for more realistic audio, **ACE-Step 1.5 folder**: found by
    themselves the first time (the hub looks through your home, Documents, Downloads and Desktop
    once); choose them if it found the wrong ones. **Python** is found too, or choose one.
  - **Also train on**: outside datasets (E-GMD, Groove MIDI, Slakh2100, BabySlakh), downloaded
    once into the data folder.
  - **Worse recordings**: degraded copies of the training songs (room, noise, mic, compression,
    clipping, tape wobble, low-bitrate codecs; optionally your own noise recordings), so the
    model also works on phone, live and tape recordings. Off when nothing is ticked.
  - **Check setup** lists what's missing (BackTrack Surveil, Python with PyTorch, Node.js, Song
    Deck and its sound bank, ACE-Step and uv, ffmpeg for the codec copies, the model version) and
    fixes what it can: Song Deck's dependencies, its sound bank, uv, and a Python 3.12 with
    PyTorch of its own (in `<training data folder>/venv`; Install only ever replaces a `venv` it
    made itself, never one of yours).
  - **Start training** runs one model; **One after another** trains the ticked models in turn,
    now or from a set time (**Start at**), and **Resume the queue** carries on a stopped one.
    Each run shows its steps, the output, **Stop** and **Resume last run**, and the report.
  - **Use it in Song Deck**: **Install in Song Deck** copies the best model so far into Song
    Deck's plugins folder (`~/.songdeck/plugins`).

  Settings are kept in `<local data>/BackTrack/training/settings.json`, runs in the training
  data folder you chose. Keep the hub open while it trains: quitting stops the run (it gets two
  seconds to record where it stopped), and **Resume** picks it up.

If an app can't start its server, its window says why (for example, a damaged install) and what
to do.

## How it's built

`desktop/` is one small [Tauri 2](https://tauri.app) program, built once per product. The bundle
identifier in the build's config decides which product it is:

| Config | Identifier | Product |
| --- | --- | --- |
| `src-tauri/tauri.conf.json` | `com.jxburros.backtrack.hub` | BackTrack (the hub) |
| `src-tauri/tauri.surveil.conf.json` (merged over it) | `com.jxburros.backtrack.surveil` | BackTrack Surveil |

```
desktop/
  frontend/          the shell's own pages: start.html (an app starting) and hub.html
  prepare.mjs        copies the pages, ui/backtrack.css and ui/fonts into dist/, and the training
                     code (training/*.py, weights/*.gguf) into src-tauri/trainer/ for the hub;
                     with a binary, also the sidecar (src-tauri/binaries/) and that app's own
                     models (weights/<app>-*.gguf, e.g. surveil-*.gguf) into src-tauri/models/
  collect.mjs        renames the installers for the release
  src-tauri/src/
    main.rs          the window, the hub's tabs, the save dialog for downloads, watching each
                     server (and starting one when it goes away), where a window may navigate
    server.rs        starts `<binary> serve --watch-stdin` on the app's port (or reuses a server
                     already there) and waits for GET /health
  src-tauri/capabilities/
    hub.json         the hub's pages may call the app's commands (status, train_*)
    app.json         an app's start page may call `status` only
    apps.rs          the apps the shell knows, and how the hub finds them
    train.rs         the hub's TRAIN view: settings, the setup check, running the pipeline
```

- **An app** bundles its command-line binary as a Tauri sidecar and its models as resources.
  Its window shows `start.html` while the server comes up, then moves to `http://127.0.0.1:<port>/`.
  The server is started with `--watch-stdin`, so it stops when the app does, even if the app
  crashes.
- **The hub** finds each app from the record the app writes when it starts
  (`<local data>/BackTrack/apps/<id>.json`), then from the installers' default locations, so an
  app installed but never opened is found too. An app run from an AppImage records the AppImage
  (`$APPIMAGE`), which the hub runs as `<AppImage> --backtrack-cli serve …` to reach the binary
  inside; a macOS app run from where macOS put it before it was moved to Applications (App
  Translocation) records nothing, since that copy goes away. It starts each app's server the same way and
  shows each page in a frame. A track picked on the hub, and each download from an app's page,
  passes between the hub and the frame with `postMessage` (`ui/app.js` accepts only the desktop
  shell's origins).
- **Downloads** from the pages go to a temporary file, then a save dialog moves them.
- The apps' pages, served from 127.0.0.1, get no access to Tauri's API. `build.rs` declares the
  app's commands, so each needs a permission; `capabilities/hub.json` grants them to the hub's
  own pages and `capabilities/app.json` grants an app's start page `status` only (each product's
  config enables its one capability). Neither names a remote URL, so the 127.0.0.1 pages,
  in the hub's frames or an app's window, can call nothing.
- A window only goes to the shell's own pages and the apps' servers on 127.0.0.1; anything
  else (a file dropped outside a drop zone, a link) is refused.

### Building locally

Needs Node 20+, Rust (stable) and, on Linux, the WebKitGTK packages (`libwebkit2gtk-4.1-dev
libayatana-appindicator3-dev librsvg2-dev patchelf`). Build `backtrack-surveil` first
([building](building.md)), then:

```bash
cd desktop
npm ci                                              # the Tauri CLI

node prepare.mjs ../build/backtrack-surveil        # Windows: ../build/Release/backtrack-surveil.exe
npx tauri build --config src-tauri/tauri.surveil.conf.json   # BackTrack Surveil

node prepare.mjs
npx tauri build                                     # BackTrack (the hub)
```

Installers land in `src-tauri/target/release/bundle/`. Add `--debug --no-bundle` for a quick
build to run from `src-tauri/target/debug/`. To point the hub at a development binary, set
`BACKTRACK_SURVEIL_BIN=/path/to/backtrack-surveil` (or `BACKTRACK_EXPLODE_BIN`).

CI (`.github/workflows/desktop.yml`) builds all four platforms' installers whenever `desktop/`
or `ui/` changes, and `release.yml` attaches them to each release.

### Adding Explode

`apps.rs` already knows Explode (`backtrack-explode`, port 8827, theme `blast-zone` on the start
page), and Explode's view in `ui/app.js` already does the hand-off with the hub (the same
`backtrack-ready` / `backtrack-file` / `backtrack-download` messages as Surveil's view). It is
deliberately not packaged until Explode's first release (S3). Then: add
`tauri.explode.conf.json` (copy the Surveil one: product name, `mainBinaryName`, identifier
`com.jxburros.backtrack.explode`, sidecar, `"capabilities": ["app"]`, icons in
`icons/explode/`), a build step for it in `desktop.yml` (`prepare.mjs` then bundles
`weights/explode-*.gguf`), and set `released: true` for Explode in `apps.rs` so the hub's tile
points to the installer.

### Not done yet

- **Code signing and notarization** (Windows Authenticode, Apple Developer ID) are an open
  decision in the [overall plan](plans/overall.md); until then the first-run warnings above
  apply.
- **Automatic updates.** Install a newer version over the old one.
- **GPU builds.** The apps carry the CPU build, as the release archives do.

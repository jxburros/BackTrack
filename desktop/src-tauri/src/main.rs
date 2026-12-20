// BackTrack desktop: a native window around a BackTrack app's page, or the hub that holds them all.
//
// One program, built once per product. The bundle identifier decides which it is:
//   com.jxburros.backtrack.surveil   BackTrack Surveil: runs its bundled backtrack-surveil
//   com.jxburros.backtrack.explode   BackTrack Explode: the same, for backtrack-explode
//   com.jxburros.backtrack.hub       BackTrack: finds the installed apps and shows them as tabs
// An app's window starts on start.html while its server comes up, then moves to the server's page.

#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod apps;
mod server;
mod train;

use apps::{AppSpec, Install, APPS};
use serde::Serialize;
use std::path::PathBuf;
use std::process::Child;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::Mutex;
use std::time::Duration;
use tauri::webview::DownloadEvent;
use tauri::{AppHandle, Manager, RunEvent, Url, WebviewUrl, WebviewWindowBuilder};
use tauri_plugin_dialog::DialogExt;

const HUB_ID: &str = "hub";

#[derive(Clone, Serialize)]
struct AppStatus {
    id: &'static str,
    name: &'static str,
    line: &'static str,
    released: bool, // has a desktop installer (apps.rs)
    state: &'static str, // missing | starting | ready | failed
    url: String,
    error: String,
}

#[derive(Default)]
struct Shared {
    apps: Mutex<Vec<AppStatus>>,
    children: Mutex<Vec<Child>>,
    downloads: Mutex<Vec<(String, String, PathBuf)>>, // (blob URL, file name, temporary file)
}

/// Which product this build is: an app's id, or "hub".
fn mode(app: &AppHandle) -> String {
    let id = &app.config().identifier;
    id.rsplit('.').next().unwrap_or(HUB_ID).to_string()
}

#[tauri::command]
fn status(state: tauri::State<'_, Shared>) -> Vec<AppStatus> {
    state.apps.lock().unwrap().clone()
}

fn set_status(app: &AppHandle, id: &str, state: &'static str, url: String, error: String) {
    let shared = app.state::<Shared>();
    let mut apps = shared.apps.lock().unwrap();
    if let Some(a) = apps.iter_mut().find(|a| a.id == id) {
        a.state = state;
        a.url = url;
        a.error = error;
    }
}

fn status_for(spec: &'static AppSpec, state: &'static str) -> AppStatus {
    AppStatus {
        id: spec.id,
        name: spec.name,
        line: spec.line,
        released: spec.released,
        state,
        url: String::new(),
        error: String::new(),
    }
}

/// Set once the program is quitting: from then on a server that goes away isn't restarted.
static EXITING: AtomicBool = AtomicBool::new(false);

/// Starts the app's server on a thread; `then` runs with its URL once it answers, and again
/// whenever the server it shows has to be replaced by one on another port.
///
/// The thread then watches that server. One this program started dies with it; one it found
/// already running (another BackTrack window's, or Song Deck's) can go away while this window
/// still shows it, when that window closes. Either way, once it stops answering, this program
/// starts its own and takes it over.
fn launch(
    app: &AppHandle,
    spec: &'static AppSpec,
    install: Install,
    then: impl Fn(&AppHandle, &str) + Send + 'static,
) {
    let app = app.clone();
    std::thread::spawn(move || {
        let extra = app
            .path()
            .local_data_dir()
            .map(|d| vec![apps::user_models_dir(&d)])
            .unwrap_or_default();
        for dir in &extra {
            let _ = std::fs::create_dir_all(dir);
        }
        let mut shown: Option<String> = None;
        let mut failures = 0;
        loop {
            if EXITING.load(Ordering::SeqCst) {
                return;
            }
            let running = match server::start(spec, &install, &extra) {
                Ok(running) => running,
                Err(e) => {
                    set_status(&app, spec.id, "failed", String::new(), e);
                    // A server that ran before is tried again a few times; a first start that
                    // fails says why and stops there.
                    failures += 1;
                    if shown.is_none() || failures >= 3 {
                        return;
                    }
                    std::thread::sleep(Duration::from_secs(5));
                    continue;
                }
            };
            failures = 0;
            if let Some(child) = running.child {
                if EXITING.load(Ordering::SeqCst) {
                    drop(child); // its stdin closes: --watch-stdin stops it
                    return;
                }
                app.state::<Shared>().children.lock().unwrap().push(child);
            }
            set_status(&app, spec.id, "ready", running.url.clone(), String::new());
            if shown.as_deref() != Some(running.url.as_str()) {
                then(&app, &running.url);
                shown = Some(running.url.clone());
            }
            // Watch it: three missed health checks in a row (a busy server still answers).
            let mut misses = 0;
            while misses < 3 {
                std::thread::sleep(Duration::from_secs(2));
                if EXITING.load(Ordering::SeqCst) {
                    return;
                }
                misses = if server::alive(spec, running.port) { 0 } else { misses + 1 };
            }
            set_status(&app, spec.id, "starting", String::new(), String::new());
        }
    });
}

/// The app's own binary sits next to this program (Contents/MacOS on macOS, /usr/bin from the
/// .deb) and its bundled models are in the resource folder.
fn own_install(app: &AppHandle, spec: &AppSpec) -> Install {
    let exe_dir = std::env::current_exe()
        .ok()
        .and_then(|p| p.parent().map(PathBuf::from))
        .unwrap_or_default();
    let mut models = vec![exe_dir.join("models")];
    if let Ok(res) = app.path().resource_dir() {
        if res != exe_dir {
            models.insert(0, res.join("models"));
        }
    }
    Install {
        binary: exe_dir.join(apps::exe_name(spec.binary)),
        models,
        version: app.package_info().version.to_string(),
        args: Vec::new(),
    }
}

/// What the hub should record for this app, so it finds it later: the install, or for an
/// AppImage the AppImage itself (its insides are a mount that goes away when it exits), run with
/// CLI_ARG. Nothing when the app runs from somewhere that won't last (macOS App Translocation).
fn record_of(install: &Install) -> Option<Install> {
    if cfg!(target_os = "linux") {
        if let Some(image) = std::env::var_os("APPIMAGE").map(PathBuf::from) {
            return image.is_file().then(|| Install {
                binary: image,
                models: Vec::new(), // the bundled ones are added inside (cli_main)
                version: install.version.clone(),
                args: vec![apps::CLI_ARG.into()],
            });
        }
    }
    apps::lasting(&install.binary).then(|| install.clone())
}

/// `<this program> --backtrack-cli <args>`: runs the app's bundled command-line binary with
/// <args> (and, for `serve`, the bundled models), in place of opening a window. The hub starts
/// an AppImage'd app's server this way. None when this isn't such a call.
fn cli_main(config: &tauri::Config) -> Option<i32> {
    let mut args = std::env::args_os().skip(1);
    if args.next()? != apps::CLI_ARG {
        return None;
    }
    let args: Vec<std::ffi::OsString> = args.collect();
    let which = config.identifier.rsplit('.').next().unwrap_or_default();
    let Some(spec) = apps::spec(which) else {
        eprintln!("error: this program has no command-line binary ({which}).");
        return Some(2);
    };
    let exe_dir = std::env::current_exe()
        .ok()
        .and_then(|p| p.parent().map(PathBuf::from))
        .unwrap_or_default();
    let mut cmd = std::process::Command::new(exe_dir.join(apps::exe_name(spec.binary)));
    cmd.args(&args);
    if args.first().is_some_and(|a| a == "serve") {
        // Where the bundle keeps its resources: <usr>/lib/<product> (Linux), Resources (macOS).
        let product = config.product_name.clone().unwrap_or_else(|| spec.name.into());
        for dir in [
            exe_dir.join("..").join("lib").join(&product).join("models"),
            exe_dir.join("..").join("Resources").join("models"),
            exe_dir.join("models"),
        ] {
            if dir.is_dir() {
                cmd.arg("--models-dir").arg(dir);
            }
        }
    }
    #[cfg(unix)]
    {
        use std::os::unix::process::CommandExt;
        let e = cmd.exec(); // only returns on failure
        eprintln!("error: couldn't run {}: {e}", spec.binary);
        Some(1)
    }
    #[cfg(not(unix))]
    {
        match cmd.status() {
            Ok(st) => Some(st.code().unwrap_or(1)),
            Err(e) => {
                eprintln!("error: couldn't run {}: {e}", spec.binary);
                Some(1)
            }
        }
    }
}

static DOWNLOADS: AtomicUsize = AtomicUsize::new(0);

fn download_temp_dir() -> PathBuf {
    std::env::temp_dir().join(format!("backtrack-{}", std::process::id()))
}

/// Downloads from the pages (EXPORT .MID, the JSON) go to a temporary file first, then a save
/// dialog moves them where you choose. (A dialog can't open inside the download callback itself:
/// it would block the webview that is waiting for the answer.)
fn on_download(webview: tauri::Webview, event: DownloadEvent<'_>) -> bool {
    let app = webview.app_handle().clone();
    match event {
        DownloadEvent::Requested { url, destination } => {
            let name = destination
                .file_name()
                .map(|n| n.to_string_lossy().into_owned())
                .filter(|n| !n.is_empty())
                .unwrap_or_else(|| "download".into());
            let dir = download_temp_dir();
            let _ = std::fs::create_dir_all(&dir);
            let n = DOWNLOADS.fetch_add(1, Ordering::Relaxed);
            let temp = dir.join(format!("{n}-{name}"));
            *destination = temp.clone();
            app.state::<Shared>()
                .downloads
                .lock()
                .unwrap()
                .push((url.to_string(), name, temp));
            true
        }
        DownloadEvent::Finished { url, success, .. } => {
            let entry = {
                let shared = app.state::<Shared>();
                let mut list = shared.downloads.lock().unwrap();
                list.iter()
                    .position(|d| d.0 == url.as_str())
                    .map(|i| list.remove(i))
            };
            let Some((_, name, temp)) = entry else {
                return true;
            };
            if !success {
                let _ = std::fs::remove_file(&temp);
                return true;
            }
            let mut dialog = app
                .dialog()
                .file()
                .set_file_name(&name)
                .set_parent(&webview.window());
            if let Ok(dir) = app.path().download_dir() {
                dialog = dialog.set_directory(dir);
            }
            dialog.save_file(move |chosen| {
                if let Some(path) = chosen.and_then(|p| p.into_path().ok()) {
                    // rename fails across drives; copy then.
                    if std::fs::rename(&temp, &path).is_err() && std::fs::copy(&temp, &path).is_ok()
                    {
                        let _ = std::fs::remove_file(&temp);
                    }
                } else {
                    let _ = std::fs::remove_file(&temp);
                }
            });
            true
        }
        _ => true,
    }
}

/// Where a window may go: the shell's own pages, and the apps' servers on 127.0.0.1 (the ports
/// they run on, and their usual ones). Anything else (a file dropped outside a drop zone, a link)
/// stays where it is.
fn allowed(app: &AppHandle, url: &Url) -> bool {
    match url.scheme() {
        "tauri" => url.host_str() == Some("localhost"),
        "http" | "https" if url.host_str() == Some("tauri.localhost") => true,
        "http" if url.host_str() == Some("127.0.0.1") => {
            let Some(port) = url.port() else { return false };
            APPS.iter().any(|a| a.port == port)
                || app
                    .state::<Shared>()
                    .apps
                    .lock()
                    .unwrap()
                    .iter()
                    .any(|a| Url::parse(&a.url).ok().and_then(|u| u.port()) == Some(port))
        }
        "about" | "blob" => true,
        _ => false,
    }
}

fn open_window(app: &AppHandle, title: &str, page: &str) -> tauri::Result<tauri::WebviewWindow> {
    let handle = app.clone();
    WebviewWindowBuilder::new(app, "main", WebviewUrl::App(page.into()))
        .title(title)
        .inner_size(1280.0, 900.0)
        .min_inner_size(720.0, 560.0)
        .disable_drag_drop_handler() // the pages take dropped files themselves
        .on_navigation(move |url| allowed(&handle, url))
        .on_download(on_download)
        .build()
}

fn setup(app: &AppHandle) -> Result<(), Box<dyn std::error::Error>> {
    let local_data = app.path().local_data_dir()?;
    let which = mode(app);
    if which == HUB_ID {
        let mut list = Vec::new();
        let mut found = Vec::new();
        for spec in APPS.iter() {
            match apps::find(spec, &local_data) {
                Some(install) => {
                    list.push(status_for(spec, "starting"));
                    found.push((spec, install));
                }
                None => list.push(status_for(spec, "missing")),
            }
        }
        *app.state::<Shared>().apps.lock().unwrap() = list;
        open_window(app, "BackTrack", "hub.html")?;
        for (spec, install) in found {
            launch(app, spec, install, |_, _| {});
        }
    } else {
        let spec = apps::spec(&which)
            .ok_or_else(|| format!("unknown app '{which}' in the bundle identifier"))?;
        let install = own_install(app, spec);
        if let Some(record) = record_of(&install) {
            apps::write_record(&local_data, spec.id, &record);
        }
        *app.state::<Shared>().apps.lock().unwrap() = vec![status_for(spec, "starting")];
        open_window(app, spec.name, "start.html")?;
        launch(app, spec, install, |app, url| {
            if let (Some(w), Ok(u)) = (app.get_webview_window("main"), url.parse::<Url>()) {
                let _ = w.navigate(u);
            }
        });
    }
    Ok(())
}

fn main() {
    let context = tauri::generate_context!();
    if let Some(code) = cli_main(context.config()) {
        std::process::exit(code);
    }
    tauri::Builder::default()
        .plugin(tauri_plugin_single_instance::init(|app, _args, _cwd| {
            if let Some(w) = app.get_webview_window("main") {
                let _ = w.unminimize();
                let _ = w.set_focus();
            }
        }))
        .plugin(tauri_plugin_dialog::init())
        .manage(Shared::default())
        .manage(train::Trainer::default())
        .invoke_handler(tauri::generate_handler![
            status,
            train::train_settings,
            train::train_save,
            train::train_versions,
            train::train_pick,
            train::train_check,
            train::train_start,
            train::train_start_queue,
            train::train_fix,
            train::train_stop,
            train::train_poll,
            train::train_install
        ])
        .setup(|app| setup(app.handle()))
        .build(context)
        .expect("error while starting BackTrack")
        .run(|app, event| {
            if let RunEvent::Exit = event {
                EXITING.store(true, Ordering::SeqCst);
                // A short wait for a training run to record where it stopped, then it is ended:
                // quitting never hangs on it.
                train::stop(&app.state::<train::Trainer>(), Duration::from_secs(2));
                for mut child in app.state::<Shared>().children.lock().unwrap().drain(..) {
                    let _ = child.kill();
                    let _ = child.wait();
                }
                let _ = std::fs::remove_dir_all(download_temp_dir());
            }
        });
}

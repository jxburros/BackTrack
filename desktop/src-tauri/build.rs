// The app's own commands are declared here, so each one needs a permission: the capabilities
// (capabilities/*.json) grant them per product, and only to the shell's own pages.
const COMMANDS: &[&str] = &[
    "status",
    "train_settings",
    "train_save",
    "train_versions",
    "train_pick",
    "train_check",
    "train_start",
    "train_start_queue",
    "train_fix",
    "train_stop",
    "train_poll",
    "train_install",
];

fn main() {
    tauri_build::try_build(
        tauri_build::Attributes::new()
            .app_manifest(tauri_build::AppManifest::new().commands(COMMANDS)),
    )
    .expect("failed to run tauri-build");
}

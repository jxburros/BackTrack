# Release integration

The workflow and toolkit checkout are pinned to infrastructure commit `d7f42f9910c075ef34915fa2b95cf28dd2be534a`. Keep those pins equal when upgrading. The local build/package/signing steps remain responsible for application-specific smoke tests and existing updater signatures. The shared final stage runs only pinned toolkit code with repository write permissions.

`release.json` is authoritative; `.release/config.json` lists embedded version fields, app scopes, required platform deliverables, bounded package variants, release notes, checksum naming, and the executable security profile. Exact required assets must all exist. Any optional filename rule has explicit bounds and does not exempt a required platform.

The initial migration uses the shared **standard** inventory profile while retaining existing app/updater/OS signing checks. The optional strict Ed25519 inventory is implemented in the shared engine but has not been provisioned here; this migration does not claim strict inventory signing. To elevate it, check in a reviewed per-app PEM public key, set security/publicKey in the config, provision its matching environment secret, and validate a signed dry run. Do not generate or replace updater trust roots as a shortcut.

Before a live release, verify actual environment reviewers/branch restrictions, required checks, signing secrets, registry publisher identities, and native package/install/update smoke results. Names in YAML do not prove these settings exist. This GitHub connection cannot read or administer secrets or repository environment protections. Keep release/signing runners disposable and separate from persistent QA runners.

Existing checksum filenames and the primary stable latest-release alias are retained explicitly for installed clients. Auxiliary app releases never take over that alias. Where existing detached GPG checksum signatures are enabled, the shared publisher validates the final coverage and preserves the signed bytes. Required updater signatures remain fail-closed.

To bump locally, obtain the pinned toolkit at `.toolkit`, run `node .toolkit/src/release.mjs bump --app APP_ID`, regenerate any application-specific resources/generated bundles, update the version-specific notes file, and run the repository's checks. All meaningful main changes require at least one advance; shared source/workflow changes require every affected app to advance.

Validation for this migration: shared engine syntax/test suite and workflow lint; manifest/embedded-version validation was run against the prepared changes. No release/tag was created by the migration itself.

Publication through this workflow: v0.6.1 was published with it (stable channel, 2026-10-24: plan, the four native builds, the WebAssembly build, the desktop installers, then the shared sign, verify and publish stages). No preview-channel release has been made yet; the WebAssembly packaging step accepts a SemVer pre-release suffix on the tag (`v0.8.0-preview.1`) so one can be.

Embedded versions: `versionFiles` covers the root and `desktop/` `package.json` / `package-lock.json` (the desktop apps take their version from the root `package.json` through `tauri.conf.json`, and CMake reads it too, in `.release/version.cmake`). `desktop/src-tauri/Cargo.toml` and `Cargo.lock` also carry the version (the Rust crate's own, not shown to users); they are not listed because only the `json` format is known to be supported by the pinned toolkit, so bump them by hand with each release (`cargo update -p backtrack-desktop` refreshes the lock entry).

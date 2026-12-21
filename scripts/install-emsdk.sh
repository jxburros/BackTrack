#!/usr/bin/env bash
# Installs the pinned Emscripten SDK for the WebAssembly build (wasm/README.md).
#   scripts/install-emsdk.sh DIR      then: source DIR/emsdk_env.sh
#
# emsdk itself is cloned at the tag of the same version (emsdk tags each SDK release), not
# its moving main branch, so the installer that runs is the one that shipped with the SDK.
set -euo pipefail
EMSDK_VERSION=6.0.13
dir="${1:?usage: scripts/install-emsdk.sh DIR}"
if [ -d "$dir/.git" ]; then
  if [ "$(git -C "$dir" describe --tags --exact-match 2>/dev/null || true)" != "$EMSDK_VERSION" ]; then
    git -C "$dir" fetch --depth 1 origin "refs/tags/$EMSDK_VERSION:refs/tags/$EMSDK_VERSION"
    git -C "$dir" -c advice.detachedHead=false checkout "$EMSDK_VERSION"
  fi
else
  git -c advice.detachedHead=false clone --depth 1 --branch "$EMSDK_VERSION" https://github.com/emscripten-core/emsdk.git "$dir"
fi
"$dir/emsdk" install "$EMSDK_VERSION"
"$dir/emsdk" activate "$EMSDK_VERSION"

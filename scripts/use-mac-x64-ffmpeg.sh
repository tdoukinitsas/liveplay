#!/usr/bin/env bash
# =============================================================================
# scripts/use-mac-x64-ffmpeg.sh
# -----------------------------------------------------------------------------
# CI only. The Intel Mac app is built on an Apple Silicon machine, and npm
# installs ffmpeg and ffprobe for the machine it runs on. Every Intel build so
# far therefore carried arm64 copies that an Intel Mac can't run.
#
# Swaps them for the x64 packages, at the versions and checksums that
# package-lock.json already names.
# =============================================================================
set -euo pipefail
cd "$(dirname "$0")/.."

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

for scope in @ffmpeg-installer @ffprobe-installer; do
  dir="node_modules/$scope/darwin-x64"
  read -r url want < <(node -p "
    const p = require('./package-lock.json').packages['$dir']; p.resolved + ' ' + p.integrity")
  curl -fsSL --retry 5 --retry-all-errors "$url" -o "$tmp/pkg.tgz"
  got="sha512-$(openssl dgst -sha512 -binary "$tmp/pkg.tgz" | openssl base64 -A)"
  if [ "$got" != "$want" ]; then
    echo "::error::checksum of $url is $got, package-lock.json says $want"
    exit 1
  fi
  rm -rf "$dir" "node_modules/$scope/darwin-arm64"
  mkdir -p "$dir"
  tar xzf "$tmp/pkg.tgz" -C "$dir" --strip-components=1
  chmod 755 "$dir"/ff*
  echo "$dir: $(file -b "$dir"/ff*[a-z])"
done

# npm's own record of what is installed, which electron-builder would otherwise
# be told instead of what is really there. npm rebuilds it.
rm -f node_modules/.package-lock.json

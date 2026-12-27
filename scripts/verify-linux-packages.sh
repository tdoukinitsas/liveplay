#!/usr/bin/env bash
# Check what the .deb, .rpm and AppImage in a folder would actually install.
#
#   scripts/verify-linux-packages.sh client/dist-electron
#
# Issue #98: .liveplay and .lpa files showed the office suite's icon, because
# electron-builder's own MIME file names x-office-document and no icons for the
# types were installed. The packages looked fine from the build log.
set -euo pipefail

dir="${1:?usage: verify-linux-packages.sh <folder with the packages>}"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

fail() { echo "::error::$1"; exit 1; }

one() {  # the single file matching a pattern
  local found=("$dir"/$1)
  [ "${#found[@]}" -eq 1 ] && [ -f "${found[0]}" ] || fail "expected one $1 in $dir"
  realpath "${found[0]}"
}

check_mime() {  # <label> <root holding usr/share>
  local xml="$2/usr/share/mime/packages/liveplay.xml" type
  [ -f "$xml" ] || fail "$1: no MIME file"
  if grep -q 'name="x-office-document"' "$xml"; then
    fail "$1: the MIME file points at the office suite's icon"
  fi
  for type in application-x-liveplay application-x-liveplay-archive; do
    grep -q "<icon name=\"$type\"/>" "$xml" || fail "$1: no icon named for $type"
  done
  # What a theme without LivePlay's icons falls back to.
  [ "$(grep -c '<generic-icon ' "$xml")" -eq 2 ] || fail "$1: a type has no generic icon"
}

check_desktop() {  # <label> <.desktop file>
  local type
  for type in application/x-liveplay application/x-liveplay-archive; do
    grep -E '^MimeType=' "$2" | grep -qE "[=;]$type;" || fail "$1: $type is not opened by LivePlay"
  done
}

check_package() {  # <label> <root of the unpacked package>
  local size type
  check_mime "$1" "$2"
  check_desktop "$1" "$2/usr/share/applications/liveplay.desktop"
  for size in 16 24 32 48 64 128 256 512; do
    [ -f "$2/usr/share/icons/hicolor/${size}x${size}/apps/liveplay.png" ] || fail "$1: no ${size}px app icon"
    for type in application-x-liveplay application-x-liveplay-archive; do
      [ -f "$2/usr/share/icons/hicolor/${size}x${size}/mimetypes/$type.png" ] || fail "$1: no ${size}px icon for $type"
    done
  done
  [ -x "$2/opt/LivePlay/resources/server-bin/liveplay-server" ] || fail "$1: the server is missing or not executable"
  echo "ok  $1"
}

deb="$(one '*.deb')"; rpm="$(one '*.rpm')"; appimage="$(one '*.AppImage')"
mkdir "$tmp/deb" "$tmp/rpm" "$tmp/appimage"
dpkg-deb -x "$deb" "$tmp/deb"
(cd "$tmp/rpm" && rpm2cpio "$rpm" | cpio -idm --quiet)
chmod +x "$appimage"
(cd "$tmp/appimage" && "$appimage" --appimage-extract >/dev/null)

check_package deb "$tmp/deb"
check_package rpm "$tmp/rpm"
check_mime AppImage "$tmp/appimage/squashfs-root"
check_desktop AppImage "$tmp/appimage/squashfs-root/liveplay.desktop"
[ -x "$tmp/appimage/squashfs-root/resources/server-bin/liveplay-server" ] || fail "AppImage: the server is missing or not executable"
echo "ok  AppImage"

#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
# Copyright (C) 2026 Björn Þór Jónsson
#
# Sign (and optionally notarise) the macOS Standalone app and zip it for the download page.
#
#   scripts/package-standalone-mac.sh [--notarize] [--build-dir=DIR] [--profile=NAME]
#
# The Standalone target must already be built (cmake --build DIR --target
# KromosynthPlugin_Standalone). The build only ad-hoc signs it: the project's own signing
# covers the AU and VST3, so this script signs the app with the Developer ID Application
# certificate, the hardened runtime, a secure timestamp and resources/standalone.entitlements.
# Output: build/package/Synth.is-<version>-macos-standalone.zip (ditto zip), with its SHA-256.
# Notarising needs the keychain profile scripts/notarize.sh documents ("kromosynth").

set -euo pipefail
cd "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

BUILD_DIR="build/package"; PROFILE="kromosynth"; NOTARIZE=0
for arg in "$@"; do
  case "$arg" in
    --notarize) NOTARIZE=1 ;;
    --build-dir=*) BUILD_DIR="${arg#*=}" ;;
    --profile=*) PROFILE="${arg#*=}" ;;
    *) echo "unknown option: $arg" >&2; exit 2 ;;
  esac
done
fail() { printf 'FAIL  %s\n' "$*" >&2; exit 1; }

APP_CERT="$(security find-identity -v -p codesigning 2>/dev/null | grep -o 'Developer ID Application: [^"]*' | head -1 || true)"
[ -n "$APP_CERT" ] || fail "no Developer ID Application certificate in the keychain"
VERSION="$(grep -m1 -oE 'project\(KromosynthPlugin VERSION [0-9.]+' CMakeLists.txt | grep -oE '[0-9.]+$')"
SRC="$BUILD_DIR/src/KromosynthPlugin_artefacts/Release/Standalone/Synth.is.app"
[ -d "$SRC" ] || fail "no standalone app at $SRC (build the KromosynthPlugin_Standalone target first)"

OUT="build/package/standalone"; rm -rf "$OUT"; mkdir -p "$OUT"
ditto "$SRC" "$OUT/Synth.is.app"
APP="$OUT/Synth.is.app"
# The oldest macOS the binary targets (the same 11.0 as the installer), stated for Launch Services.
/usr/libexec/PlistBuddy -c 'Add :LSMinimumSystemVersion string 11.0' "$APP/Contents/Info.plist" 2>/dev/null || true

codesign --force --options runtime --timestamp --entitlements resources/standalone.entitlements \
         --sign "$APP_CERT" "$APP"
codesign --verify --deep --strict "$APP" || fail "signature does not verify"
echo "ok    signed: $APP_CERT"

ZIP="build/package/Synth.is-$VERSION-macos-standalone.zip"
if [ "$NOTARIZE" = 1 ]; then
  SUBMIT="$OUT/submit.zip"; ditto -c -k --keepParent "$APP" "$SUBMIT"
  xcrun notarytool submit "$SUBMIT" --keychain-profile "$PROFILE" --wait \
    || fail "notarisation was rejected or failed; see: xcrun notarytool log <id> --keychain-profile $PROFILE"
  xcrun stapler staple "$APP" || fail "stapling failed"
  spctl --assess --type execute --verbose=2 "$APP" || fail "Gatekeeper does not accept the app"
  echo "ok    notarised and stapled"
else
  echo "NOTE  not notarised: Gatekeeper will block a downloaded copy. Use --notarize for a release."
fi
rm -f "$ZIP"; ditto -c -k --keepParent "$APP" "$ZIP"
echo "ok    $ZIP  $(stat -f %z "$ZIP") bytes"; shasum -a 256 "$ZIP"

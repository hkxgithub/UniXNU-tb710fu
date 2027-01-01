#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build, sign & optionally deploy OPDUnlock (OPDUnlockPlugin.bundle + opd-unlockd + opd-unlock-ctl).
#
# Usage:
#   bash tools/tablet/OPDUnlock/build_and_install.sh [--deploy] [out_dir]

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
DEPLOY=0
OUT_DIR=""

for arg in "$@"; do
  case "$arg" in
    --deploy) DEPLOY=1 ;;
    *) OUT_DIR="$arg" ;;
  esac
done
[ -z "$OUT_DIR" ] && OUT_DIR="$REPO_ROOT/out/OPDUnlock"

BUNDLE="$OUT_DIR/OPDUnlockPlugin.bundle"

unset SDKROOT
if [ -z "${DEVELOPER_DIR:-}" ] && [ -d "/Applications/Xcode.app/Contents/Developer" ]; then
  export DEVELOPER_DIR="/Applications/Xcode.app/Contents/Developer"
fi
SDK="$(xcrun --sdk macosx --show-sdk-path)"
TOOLCHAIN="${DEVELOPER_DIR:-/Applications/Xcode.app/Contents/Developer}/Toolchains/XcodeDefault.xctoolchain"
PLATFORM_PLUGINS="$(cd "$(dirname "$SDK")/../usr/lib/swift/host/plugins" 2>/dev/null && pwd || true)"
PLUGIN_ARGS=()
if [ -n "$PLATFORM_PLUGINS" ] && [ -d "$PLATFORM_PLUGINS" ] && [ -x "$TOOLCHAIN/usr/bin/swift-plugin-server" ]; then
  PLUGIN_ARGS=(-external-plugin-path "$PLATFORM_PLUGINS#$TOOLCHAIN/usr/bin/swift-plugin-server")
fi

mkdir -p "$OUT_DIR"
rm -rf "$BUNDLE"
mkdir -p "$BUNDLE/Contents/MacOS" "$BUNDLE/Contents/Resources"

echo "==> [1/4] Compiling opd-unlock-ctl & opd-unlockd..."
clang++ -arch arm64 -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror \
  -I"$REPO_ROOT/package/Tb710fuInput" -I"$SCRIPT_DIR" \
  "$SCRIPT_DIR/opd-unlock-ctl.mm" \
  -framework Foundation -framework ApplicationServices -framework OpenDirectory -framework Security -framework IOKit \
  -o "$OUT_DIR/opd-unlock-ctl"

clang++ -arch arm64 -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror \
  -I"$REPO_ROOT/package/Tb710fuInput" -I"$SCRIPT_DIR" \
  "$SCRIPT_DIR/opd-unlockd.mm" \
  -framework Foundation -framework OpenDirectory -framework Security -framework IOKit \
  -o "$OUT_DIR/opd-unlockd"

echo "==> [2/4] Compiling OPDUnlockPlugin (ObjC++ mechanism + Liquid Glass PIN/Pattern SwiftUI)..."
clang++ -arch arm64 -mmacosx-version-min=26.0 -isysroot "$SDK" \
  -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror \
  -I"$REPO_ROOT/package/Tb710fuInput" -I"$SCRIPT_DIR" -I"$SCRIPT_DIR/Plugin" \
  -c "$SCRIPT_DIR/Plugin/OPDUnlockMechanism.mm" \
  -o "$OUT_DIR/OPDUnlockMechanism.o"

swiftc -parse-as-library -whole-module-optimization -target arm64-apple-macos26.0 -sdk "$SDK" "${PLUGIN_ARGS[@]}" -O \
  -module-name OPDUnlockPlugin \
  -emit-object \
  "$SCRIPT_DIR/../OPDPatternGeometry.swift" \
  "$SCRIPT_DIR/../OPDLockLayout.swift" \
  "$SCRIPT_DIR/../OPDLockFace.swift" \
  "$SCRIPT_DIR/../OPDPinSurface.swift" \
  "$SCRIPT_DIR/Plugin/OPDPatternGridView.swift" \
  "$SCRIPT_DIR/Plugin/OPDPinPadView.swift" \
  -o "$OUT_DIR/OPDUnlockSwiftUI.o"

echo "==> [3/4] Linking OPDUnlockPlugin.bundle..."
swiftc -target arm64-apple-macos26.0 -sdk "$SDK" \
  -Xlinker -bundle \
  "$OUT_DIR/OPDUnlockMechanism.o" "$OUT_DIR/OPDUnlockSwiftUI.o" \
  -framework Cocoa -framework SwiftUI -framework Combine -framework ImageIO -framework Accelerate \
  -framework Security -framework IOKit -framework CoreFoundation \
  -Xlinker -lc++ \
  -o "$BUNDLE/Contents/MacOS/OPDUnlockPlugin"

cat > "$BUNDLE/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>zh_CN</string>
    <key>CFBundleExecutable</key>
    <string>OPDUnlockPlugin</string>
    <key>CFBundleIdentifier</key>
    <string>org.unixnu.OPDUnlockPlugin</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>OPDUnlockPlugin</string>
    <key>CFBundlePackageType</key>
    <string>BNDL</string>
    <key>CFBundleShortVersionString</key>
    <string>1.0</string>
    <key>CFBundleVersion</key>
    <string>1</string>
    <key>LSMinimumSystemVersion</key>
    <string>26.0</string>
</dict>
</plist>
PLIST

echo "==> [4/4] Signing binaries & AuthorizationPlugin bundle..."
cp "$SCRIPT_DIR/../LICENSE.OPPO" "$BUNDLE/Contents/Resources/"
SIGN_ID="${OPD_CODESIGN_ID:-}"
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Developer ID Application:/ { print $2; exit }')"
fi
if [ -z "$SIGN_ID" ]; then
  SIGN_ID="$(security find-identity -v -p codesigning 2>/dev/null | awk -F'"' '/Apple Development:/ { print $2; exit }')"
fi
[ -z "$SIGN_ID" ] && SIGN_ID="-"
echo "    Signing identity: $SIGN_ID"

codesign --force --sign "$SIGN_ID" "$OUT_DIR/opd-unlock-ctl"
codesign --force --sign "$SIGN_ID" "$OUT_DIR/opd-unlockd"
codesign --force --sign "$SIGN_ID" "$BUNDLE"

cp "$SCRIPT_DIR/org.unixnu.opd-unlockd.plist" "$OUT_DIR/"
cp "$SCRIPT_DIR/install.sh" "$OUT_DIR/"
cp "$SCRIPT_DIR/restore_authdb.sh" "$OUT_DIR/"
cp "$SCRIPT_DIR/../LICENSE.OPPO" "$OUT_DIR/"
chmod 0755 "$OUT_DIR/install.sh" "$OUT_DIR/restore_authdb.sh"

echo "PASS: Built OPDUnlockPlugin.bundle ($(du -sh "$BUNDLE" | awk '{print $1}')), opd-unlockd, opd-unlock-ctl"

if [ "$DEPLOY" -eq 1 ]; then
  echo "NOTE: Transfer $OUT_DIR to the tablet and run: sudo bash install.sh" >&2
  exit 2
fi

#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu

if [ "$(uname -s)" != Darwin ] || ! xcrun --sdk macosx --find clang >/dev/null 2>&1; then
    printf '%s\n' 'The brightness panel build requires macOS and the macOS SDK.' >&2
    exit 1
fi

root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
app="$root/build/tb710fu-brightness/TB710FU Brightness.app"
mkdir -p "$app/Contents/MacOS"

xcrun --sdk macosx clang -arch arm64 -fobjc-arc -Wall -Wextra -Werror \
    -framework AppKit "$root/package/Tb710fuInput/BrightnessPanel.m" \
    -o "$app/Contents/MacOS/TB710FUBrightness"

cat > "$app/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleExecutable</key>
    <string>TB710FUBrightness</string>
    <key>CFBundleIdentifier</key>
    <string>org.unixnu.tb710fu.brightness</string>
    <key>CFBundleName</key>
    <string>TB710FU Brightness</string>
    <key>CFBundlePackageType</key>
    <string>APPL</string>
    <key>CFBundleVersion</key>
    <string>1</string>
    <key>CFBundleShortVersionString</key>
    <string>1.0</string>
    <key>NSHighResolutionCapable</key>
    <true/>
</dict>
</plist>
PLIST

/usr/bin/codesign --force --sign - "$app"
printf '%s\n' "$app"

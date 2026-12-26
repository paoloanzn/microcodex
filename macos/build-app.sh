#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
set -eu
cd "$(dirname "$0")"
app="$PWD/.build/MicroCodex.app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources" .build/AppIcon.iconset
swiftc -parse-as-library -DEXPORT_ICON Sources/MicroCodex/Mark.swift -o .build/render-icon
.build/render-icon .build/AppIcon.iconset
iconutil --convert icns .build/AppIcon.iconset --output "$app/Contents/Resources/AppIcon.icns"
# Keep the deployment target separate from the SDK. With some Command Line
# Tools, SwiftPM links as SDK 15, opting the whole window out of Liquid Glass.
xcrun swiftc -swift-version 6 -O -whole-module-optimization -parse-as-library \
    -target "$(uname -m)-apple-macos15.0" -sdk "$(xcrun --show-sdk-path)" \
    Sources/MicroCodex/*.swift -o "$app/Contents/MacOS/MicroCodex"
cat > "$app/Contents/Info.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
    <key>CFBundleExecutable</key><string>MicroCodex</string>
    <key>CFBundleIdentifier</key><string>com.microcodex.desktop</string>
    <key>CFBundleIconFile</key><string>AppIcon</string>
    <key>CFBundleName</key><string>MicroCodex</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleShortVersionString</key><string>0.1</string>
    <key>CFBundleVersion</key><string>1</string>
    <key>LSMinimumSystemVersion</key><string>15.0</string>
    <key>NSHighResolutionCapable</key><true/>
</dict></plist>
PLIST
codesign --force --sign - "$app"
printf '%s\n' "$app"

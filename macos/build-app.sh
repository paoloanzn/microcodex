#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
set -eu
cd "$(dirname "$0")"
mkdir -p .build
stage=$(mktemp -d "$PWD/.build/app.XXXXXXXX")
trap 'rm -rf "$stage"' EXIT
app="$stage/MicroCodex.app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources" .build/AppIcon.iconset
swiftc -parse-as-library -DEXPORT_ICON Sources/MicroCodex/Mark.swift -o .build/render-icon
.build/render-icon .build/AppIcon.iconset
iconutil --convert icns .build/AppIcon.iconset --output "$app/Contents/Resources/AppIcon.icns"
# Keep the deployment target separate from the SDK. With some Command Line
# Tools, SwiftPM links as SDK 15, opting the whole window out of Liquid Glass.
compile() {
    xcrun swiftc -swift-version 6 -O -whole-module-optimization -parse-as-library \
        -target "$1-apple-macos15.0" -sdk "$(xcrun --show-sdk-path)" \
        Sources/MicroCodex/*.swift -o "$2"
}
binary="$app/Contents/MacOS/MicroCodex"
if [ "${UNIVERSAL:-0}" = 1 ]; then
    compile arm64 "$stage/arm64"
    compile x86_64 "$stage/x86_64"
    xcrun lipo -create "$stage/arm64" "$stage/x86_64" -output "$binary"
    xcrun lipo "$binary" -verify_arch arm64
    xcrun lipo "$binary" -verify_arch x86_64
else
    compile "$(uname -m)" "$binary"
fi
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
plist="$app/Contents/Info.plist"
plutil -replace CFBundleShortVersionString -string "${APP_VERSION:-0.1.0}" "$plist"
plutil -replace CFBundleVersion -string "${APP_BUILD:-1}" "$plist"
codesign --force --sign - "$app"
codesign --verify --strict "$app"
# Replace the bundle, never the executable mapped by a running app.
destination="$PWD/.build/MicroCodex.app"
if [ -e "$destination" ]; then
    test ! -L "$destination"
    test "$(plutil -extract CFBundleIdentifier raw "$destination/Contents/Info.plist")" = com.microcodex.desktop
    mv "$destination" "$stage/previous"
fi
mv "$app" "$destination" || {
    if [ -d "$stage/previous" ]; then mv "$stage/previous" "$destination"; fi
    exit 1
}
printf '%s\n' "$destination"

#!/bin/bash
# build.sh: builds Crispy.app (the GUI for crispy.sh) and installs it to ~/Applications.
#   ./build.sh            build and install
#   ./build.sh --no-install
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
build="$here/build"
app="$build/Crispy.app"

rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"

xcrun swiftc -O -parse-as-library -target arm64-apple-macos14.0 \
  -framework SwiftUI -framework AppKit -framework UniformTypeIdentifiers \
  "$here"/Sources/*.swift -o "$app/Contents/MacOS/Crispy"

# Game profiles (data files), read from Contents/Resources/profiles
cp -R "$here/Resources/profiles" "$app/Contents/Resources/profiles"

xcrun swift "$here/make-icon.swift" "$build/AppIcon.iconset"
iconutil -c icns "$build/AppIcon.iconset" -o "$app/Contents/Resources/AppIcon.icns"

cat > "$app/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleName</key><string>Crispy</string>
	<key>CFBundleDisplayName</key><string>Crispy</string>
	<key>CFBundleIdentifier</key><string>org.crispier.crispy</string>
	<key>CFBundleExecutable</key><string>Crispy</string>
	<key>CFBundleIconFile</key><string>AppIcon</string>
	<key>CFBundlePackageType</key><string>APPL</string>
	<key>CFBundleShortVersionString</key><string>1.0</string>
	<key>CFBundleVersion</key><string>1</string>
	<key>LSMinimumSystemVersion</key><string>26.0</string>
	<key>LSApplicationCategoryType</key><string>public.app-category.games</string>
	<key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
EOF

codesign -f -s - "$app" >/dev/null 2>&1
echo "built $app"

if [ "${1:-}" != "--no-install" ]; then
  mkdir -p "$HOME/Applications"
  rm -rf "$HOME/Applications/Crispy.app"
  cp -R "$app" "$HOME/Applications/"
  echo "installed $HOME/Applications/Crispy.app"
fi

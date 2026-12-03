#!/bin/sh
# Builds xbox-clone-init and installs it as a per-user LaunchAgent (no root needed).
set -eu

LABEL="local.xbox-clone-init"
ROOT="$(cd "$(dirname "$0")" && pwd)"
DEST="$HOME/Library/Application Support/xbox-clone-init"
PLIST="$HOME/Library/LaunchAgents/$LABEL.plist"
LOG="$HOME/Library/Logs/xbox-clone-init.log"
DOMAIN="gui/$(id -u)"

if ! command -v swiftc >/dev/null 2>&1; then
    echo "swiftc not found. Install the Xcode Command Line Tools first:  xcode-select --install"
    exit 1
fi

mkdir -p "$DEST" "$HOME/Library/LaunchAgents" "$HOME/Library/Logs"

echo "Building..."
swiftc -O "$ROOT/src/main.swift" -o "$DEST/xbox-clone-init"

echo "Writing $PLIST"
cat > "$PLIST" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>$LABEL</string>
    <key>ProgramArguments</key>
    <array>
        <string>$DEST/xbox-clone-init</string>
    </array>
    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <true/>
    <key>StandardOutPath</key>
    <string>$LOG</string>
    <key>StandardErrorPath</key>
    <string>$LOG</string>
</dict>
</plist>
EOF
plutil -lint "$PLIST" >/dev/null

# Replace a running copy, if any.
launchctl bootout "$DOMAIN/$LABEL" 2>/dev/null || true
for _ in 1 2 3 4 5; do
    if launchctl bootstrap "$DOMAIN" "$PLIST" 2>/dev/null; then
        echo "Installed and running. Log: $LOG"
        echo "Unplug the controller and plug it back in; its light should turn on within ~2 seconds."
        exit 0
    fi
    sleep 1
done
echo "launchctl bootstrap failed; try: launchctl bootstrap $DOMAIN \"$PLIST\""
exit 1

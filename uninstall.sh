#!/bin/sh
# Stops and removes the xbox-clone-init LaunchAgent and its binary.
set -eu

LABEL="local.xbox-clone-init"
launchctl bootout "gui/$(id -u)/$LABEL" 2>/dev/null || true
rm -f "$HOME/Library/LaunchAgents/$LABEL.plist"
rm -rf "$HOME/Library/Application Support/xbox-clone-init"
echo "Removed. (Log kept at ~/Library/Logs/xbox-clone-init.log; delete it if you like.)"

#!/bin/sh
set -eu
directory=$(mktemp -d "${TMPDIR:-/tmp}/hyprworks-portal.XXXXXX")
mkdir -p "$directory/data/applications" "$directory/config"
cat >"$directory/data/applications/hyprworks-test-mail.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=Portal mail fixture
Exec=/usr/bin/true %u
MimeType=x-scheme-handler/mailto;
EOF
cat >"$directory/config/mimeapps.list" <<'EOF'
[Default Applications]
x-scheme-handler/mailto=hyprworks-test-mail.desktop;
EOF
GIO_USE_VFS=local XDG_DATA_HOME="$directory/data" XDG_CONFIG_HOME="$directory/config" HYPRWORKS_TEST_SCREENSHOTS="$directory/screenshots" "$1" --no-watch --entry portal_service.lua &
service=$!
document="$directory/document"
printf '%%PDF-1.7\nportal descriptor fixture\n' >"$document"
trap 'kill "$service" 2>/dev/null || :; wait "$service" || :; rm -rf "$directory"' EXIT
gdbus wait --session --timeout 5 org.freedesktop.impl.portal.desktop.hyprworks
HYPRWORKS_PIPEWIRE_CHECK="$2" "$1" --headless --no-watch --entry portal_client.lua
"$1" --no-watch --entry portal_dialogs.lua <"$document"

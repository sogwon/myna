#!/bin/sh
# Make an app the default for opening .myn files on Linux (freedesktop desktops: GNOME, KDE, Xfce, ...).
# Usage: sh open-myn-with.sh [app.desktop]     default: code.desktop (Visual Studio Code)
# It registers the type text/x-mynah for *.myn for the current user, then sets the app for that type.
set -e

app="${1:-code.desktop}"
data="${XDG_DATA_HOME:-$HOME/.local/share}"

for tool in xdg-mime update-mime-database; do
  if ! command -v "$tool" >/dev/null 2>&1; then
    echo "Missing command: $tool (install xdg-utils and shared-mime-info)"
    exit 1
  fi
done

found=""
for dir in "$data/applications" /usr/local/share/applications /usr/share/applications \
           /var/lib/flatpak/exports/share/applications /var/lib/snapd/desktop/applications; do
  if [ -f "$dir/$app" ]; then found="$dir/$app"; break; fi
done
if [ -z "$found" ]; then
  echo "App not found: $app (give the name of a .desktop file, for example code.desktop)"
  exit 1
fi

mkdir -p "$data/mime/packages"
cat > "$data/mime/packages/mynah.xml" <<'XML'
<?xml version="1.0" encoding="UTF-8"?>
<mime-info xmlns="http://www.freedesktop.org/standards/shared-mime-info">
  <mime-type type="text/x-mynah">
    <comment>Mynah script</comment>
    <sub-class-of type="text/plain"/>
    <glob pattern="*.myn"/>
  </mime-type>
</mime-info>
XML
update-mime-database "$data/mime" >/dev/null

xdg-mime default "$app" text/x-mynah

now="$(xdg-mime query default text/x-mynah 2>/dev/null || true)"
if [ "$now" != "$app" ]; then
  # Outside a desktop session xdg-mime cannot read the setting back; look at the file it wrote.
  config="${XDG_CONFIG_HOME:-$HOME/.config}"
  if grep -q "^text/x-mynah=$app;\{0,1\}\$" "$config/mimeapps.list" 2>/dev/null; then now="$app"; fi
fi
echo ".myn files now open with: $now"
[ "$now" = "$app" ]

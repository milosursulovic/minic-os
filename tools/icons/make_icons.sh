#!/usr/bin/env bash
# Regenerates assets/icons/*.png - the system icon set embedded in
# kernel.elf (kernel/gfx/icons/icons_blob.s).
#
# App and file icons come from the Papirus icon theme (GPL-3.0,
# https://github.com/PapirusDevelopmentTeam/papirus-icon-theme - see
# assets/icons/papirus-LICENSE.txt), rendered from its 48x48 SVGs to
# 48x48 RGBA PNGs with rsvg-convert. The start button's logo is cut out
# of this project's own assets/icon.png by make_logo.py.
#
# usage: tools/icons/make_icons.sh <papirus checkout> [rsvg-convert]
set -euo pipefail

PAPIRUS="$1/Papirus/48x48"
RSVG="${2:-rsvg-convert}"
OUT="$(dirname "$0")/../../assets/icons"
mkdir -p "$OUT"

# output name : Papirus icon (the kernel's icon ids follow this order -
# see kernel/gfx/icons/icons.h).
ICONS="
terminal:apps/utilities-terminal
files:apps/system-file-manager
settings:apps/preferences-system
devices:apps/jockey
services:apps/preferences-system-services
wifi:apps/wicd
editor:apps/accessories-text-editor
calculator:apps/accessories-calculator
taskmgr:apps/htop
sysmon:apps/utilities-system-monitor
folder:places/folder
file:mimetypes/text-x-generic
image:mimetypes/image-x-generic
app:mimetypes/application-x-executable
power:apps/system-shutdown
user:apps/system-users
network:apps/preferences-system-network
archive:apps/ark
software:apps/system-software-install
player:apps/audio-player
audio:mimetypes/audio-x-generic
browser:apps/web-browser
"

for entry in $ICONS; do
    name="${entry%%:*}"
    src="$PAPIRUS/${entry#*:}.svg"
    "$RSVG" -w 48 -h 48 "$src" -o "$OUT/$name.png"
done

python3 "$(dirname "$0")/make_logo.py" "$(dirname "$0")/../../assets/icon.png" "$OUT/logo.png"

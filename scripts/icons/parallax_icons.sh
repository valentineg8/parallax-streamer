#!/bin/bash
# Parallax Streamer: makes the program's, the tray's and the web UI's icons from the Parallax app icon.
# Author: Lorenzo Araujo
# Created: 2026-11-19
#
# Usage: scripts/icons/parallax_icons.sh <app-icon.png>
#   <app-icon.png>: the Parallax app icon, a rounded square on a black background (any size, square).
# Needs ImageMagick 7 (`magick`), e.g. MSYS2's mingw-w64-ucrt-x86_64-imagemagick. Run from the repository root.
#
# Writes, from one 1024 x 1024 master:
#   apollo.png, apollo.ico, apollo.svg (the root files the build embeds or packages; names kept from upstream)
#   src_assets/common/assets/web/public/images/parallax-streamer.ico, logo-parallax-streamer{.svg,-16.png,-45.png}
#   and the tray states parallax-streamer-{playing,pausing,locked}{.png,.ico,.svg,-16.png,-45.png}:
#   the app icon with a round badge (green play, blue pause, red lock) in the lower right corner.
# The app icon is a raster picture with glows and gradients, not a vector drawing, so each .svg holds a 256 x 256
# PNG of the icon (an <image> element) instead of paths.

set -euo pipefail

src="${1:?usage: $0 <app-icon.png>}"
images="src_assets/common/assets/web/public/images"
[ -d "${images}" ] || { echo "run from the repository root" >&2; exit 1; }
command -v magick > /dev/null || { echo "ImageMagick 7 (magick) not found" >&2; exit 1; }

work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

# 1. Master: the rounded square cut out of its black background, transparent outside, 1024 x 1024.
box="$(magick "${src}" -fuzz 6% -format '%@' info:)"   # WxH+X+Y of everything that isn't black
w="${box%%x*}"; rest="${box#*x}"; h="${rest%%+*}"
radius=$(( w * 23 / 100 ))
side=$(( w > h ? w : h ))
magick "${src}" -alpha off -crop "${box}" +repage \
  \( -size "${w}x${h}" xc:black -fill white -draw "roundrectangle 0,0 $((w - 1)),$((h - 1)) ${radius},${radius}" \) \
  -compose CopyOpacity -composite -compose Over \
  -background none -gravity center -extent "${side}x${side}" \
  -filter Lanczos -resize 1024x1024 "${work}/base.png"

# 2. Tray states: a badge (white ring, coloured disc, white symbol) centred at 744,744.
badge() {  # $1 = output, $2 = disc colour, $3... = draw arguments for the symbol
  local out="$1" colour="$2"; shift 2
  magick "${work}/base.png" \
    -fill white -draw "circle 744,744 744,482" \
    -fill "${colour}" -draw "circle 744,744 744,518" \
    "$@" "${out}"
}
badge "${work}/playing.png" "rgb(46,202,51)" \
  -fill white -draw "polygon 690,624 690,864 898,744"
badge "${work}/pausing.png" "rgb(51,170,255)" \
  -fill white -draw "rectangle 662,634 718,854" -draw "rectangle 770,634 826,854"
badge "${work}/locked.png" "rgb(229,57,53)" \
  -fill none -stroke white -strokewidth 34 -draw "arc 686,610 802,740 180,360" \
  -draw "line 686,675 686,735" -draw "line 802,675 802,735" \
  -stroke none -fill white -draw "roundrectangle 652,720 836,880 24,24" \
  -fill "rgb(229,57,53)" -draw "circle 744,786 744,804" -draw "rectangle 736,790 752,840"

ico() {  # $1 = master png, $2 = output .ico (16 to 256 px, as upstream's)
  magick "$1" -define icon:auto-resize=256,128,64,48,32,24,16 "$2"
}
png() {  # $1 = master png, $2 = size, $3 = output
  magick "$1" -filter Lanczos -resize "$2x$2" -strip "$3"
}
svg() {  # $1 = master png, $2 = output .svg (a 256 px PNG inside)
  local data
  data="$(magick "$1" -filter Lanczos -resize 256x256 -strip png:- | base64 -w 0)"
  {
    echo '<?xml version="1.0" encoding="UTF-8" standalone="no"?>'
    echo '<!-- Parallax Streamer icon: a raster picture, embedded as PNG (scripts/icons/parallax_icons.sh) -->'
    echo '<svg width="100%" height="100%" viewBox="0 0 256 256" version="1.1" xmlns="http://www.w3.org/2000/svg" xmlns:xlink="http://www.w3.org/1999/xlink">'
    echo "    <image width=\"256\" height=\"256\" xlink:href=\"data:image/png;base64,${data}\"/>"
    echo '</svg>'
  } > "$2"
}

# 3. Root files (names kept: the build embeds apollo.ico in the program; CPack and Linux packaging read the others).
png "${work}/base.png" 1024 apollo.png
ico "${work}/base.png" apollo.ico
svg "${work}/base.png" apollo.svg

# 4. Web UI and tray images.
ico "${work}/base.png" "${images}/parallax-streamer.ico"
svg "${work}/base.png" "${images}/logo-parallax-streamer.svg"
png "${work}/base.png" 16 "${images}/logo-parallax-streamer-16.png"
png "${work}/base.png" 45 "${images}/logo-parallax-streamer-45.png"
for state in playing pausing locked; do
  png "${work}/${state}.png" 1024 "${images}/parallax-streamer-${state}.png"
  ico "${work}/${state}.png" "${images}/parallax-streamer-${state}.ico"
  svg "${work}/${state}.png" "${images}/parallax-streamer-${state}.svg"
  png "${work}/${state}.png" 16 "${images}/parallax-streamer-${state}-16.png"
  png "${work}/${state}.png" 45 "${images}/parallax-streamer-${state}-45.png"
done

echo "icons written from ${src} (box ${box}, corner radius ${radius})"

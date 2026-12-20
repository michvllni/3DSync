#!/bin/sh
# Builds the Dropbox App Console icons, meta/dropbox_icon_64.png and
# meta/dropbox_icon_256.png, from the logo's vector source: the cloud of
# logo-on-navy.svg, wordmark and arrows, centred on a navy square.  Needs ImageMagick 7 (magick)
# with an SVG delegate.  Run from anywhere; the PNGs are committed.
set -eu
cd "$(dirname "$0")"
for size in 64 256; do
    # Rendered large, its navy margin trimmed, then scaled down to fill
    # most of the square: crisp edges at both sizes.
    magick -background '#0F1B2D' -density 300 svg:logo-on-navy.svg -trim +repage \
        -resize "$((size * 15 / 16))x$((size * 15 / 16))" \
        -gravity center -extent "${size}x${size}" \
        -strip PNG24:"dropbox_icon_${size}.png"
done

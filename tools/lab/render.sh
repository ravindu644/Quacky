#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Draws the speed poster from results.csv into docs/assets/poster-{light,dark}.webp.
# Needs Chromium, ImageMagick and the network (the fonts come from Google Fonts).
set -e
LAB=$(cd "$(dirname "$0")" && pwd)
OUT=$LAB/run/poster
mkdir -p "$OUT"
python3 -I "$LAB/summary.py" "$LAB/results.csv" > "$OUT/summary.json"
python3 -I -c 'import sys; h = open(sys.argv[1]).read(); open(sys.argv[3], "w").write(h.replace("/*DATA*/null", open(sys.argv[2]).read()))' \
    "$LAB/poster.html" "$OUT/summary.json" "$OUT/poster.html"
# 1.5x makes the 1200px page 1800px, the width the README shows at 900, and keeps
# the LCD grid on whole device pixels (poster.html draws it at two thirds of a px)
C="chromium-browser --headless=new --hide-scrollbars --force-device-scale-factor=1.5 --virtual-time-budget=5000"
H=$($C --window-size=1200,4000 --dump-dom "file://$OUT/poster.html" 2>/dev/null |
    python3 -I -c 'import re, sys; print(re.search(r"data-h=\"(\d+)\"", sys.stdin.read()).group(1))')
for t in light dark; do
    hash=amber; [ $t = dark ] && hash=night
    $C --window-size=1200,"$H" --screenshot="$OUT/$t.png" "file://$OUT/poster.html#$hash" 2>/dev/null
    magick "$OUT/$t.png" -define webp:lossless=true -define webp:method=6 "$LAB/../../docs/assets/poster-$t.webp"
done
echo "poster: 1800x$((H * 3 / 2)), docs/assets/poster-light.webp and poster-dark.webp"

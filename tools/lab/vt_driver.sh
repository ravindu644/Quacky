#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Runs as root on a fresh VT (openvt -s). Reads commands from $L/fifo:
#   say TEXT          print TEXT for the person at the screen
#   run NAME FILE     one qtype --bench capture of FILE into raw/NAME.txt
#   quit              switch back to VT $BACK and exit
L=$1 BACK=$2
clear
echo "Quacky speed lab. Leave the keyboard and mouse alone; watch this screen."
echo ready > "$L/ready"
while :; do
    read -r cmd rest < "$L/fifo" || continue
    case $cmd in
    say) printf '\n>>> %s\n' "$rest" ;;
    run)
        set -- $rest
        # drop anything that reached the console between runs, so it cannot count
        python3 -c 'import termios; termios.tcflush(0, termios.TCIFLUSH)'
        printf '%-28s ' "$1"
        timeout --foreground 120 "$L/qtype" --bench "$2" > "$L/raw/$1.txt" 2>&1
        grep -E 'net  WPM|too fast|aborted' "$L/raw/$1.txt" | tr -s ' ' | head -1
        echo "$1" >> "$L/done"
        ;;
    quit) break ;;
    esac
done
printf '\nDone. Switching back.\n'; sleep 2
chvt "$BACK"

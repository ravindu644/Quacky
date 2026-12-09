#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Quacky speed lab: types each text over USB HID from the phone into qtype on a
# text console of this host, at each poll interval, and keeps qtype's verdicts.
#
#   tools/lab/lab.sh [1 2 3 4 pace]     # the batches to run; all of them by default
#
# Then, as root on the host, start the console side it prints. Environment:
#   PHONE           a label for the run names and the CSV (default a16)
#   QUACKY          the phone's binary (default output/quacky-aarch64, `make all-build`)
#   UA              usb-arsenal on the phone (default the module's copy)
#   ANDROID_SERIAL  which phone, when adb sees more than one
#   VT              the console the driver runs on (default tty8)
set -u
LAB=$(cd "$(dirname "$0")" && pwd)
RUN=$LAB/run
PHONE=${PHONE:-a16}
QUACKY=${QUACKY:-$LAB/../../output/quacky-aarch64}
UA=${UA:-/data/adb/modules/usb-arsenal/system/bin/usb-arsenal}
VT=${VT:-tty8}
Q=/data/local/tmp/quacky

log() { printf '%s %s\n' "$(date +%T)" "$*" | tee -a "$RUN/lab.log"; }
# The driver reopens the fifo per line; a write that lands while it is between
# reads gets EPIPE, so retry, and leave it time to reopen before the next one.
trap '' PIPE
send() { until printf '%s\n' "$*" 2>/dev/null > "$RUN/fifo"; do sleep 0.1; done; sleep 0.3; }
wait_for() { # file, pattern, seconds
    local t=0
    while ! grep -qE "$2" "$1" 2>/dev/null; do
        sleep 0.1; t=$((t + 1)); [ $t -ge $(($3 * 10)) ] && return 1
    done
    return 0
}
# The keyboard's interval exponent and node as the phone reports them. 0 is the
# kernel's default, bInterval 4 (1 ms) at high speed.
phone_kbd() {
    adb shell -- su -c "'$UA status --json'" 2>/dev/null | python3 -I -c 'import json, sys
for h in json.load(sys.stdin)["hid"]:
    if h["function"] == "keyboard": print(h["interval"] or 4, h["node"])'
}
# What the host was told to poll at: the truth, whatever the phone believes. The
# f_hid patch keeps a stale value when 0 is written, so the two can disagree.
host_binterval() {
    lsusb -v -d 1d6b:0104 2>/dev/null | awk '/Keyboard/ { k = 1 } k && /bInterval/ { print $2; exit }'
}

run_one() { # name, text, quacky arguments...
    local name=$1 text=$2; shift 2
    grep -qx "$name" "$RUN/done" 2>/dev/null && return   # measured already: resume
    send "run $name $LAB/$text.txt"
    wait_for "$RUN/raw/$name.txt" 'waiting for input' 10 || { log "FAIL $name: qtype never started"; return; }
    sleep 0.3
    # never type unless the driver's console is the one on screen: anything else
    # (a login screen, the desktop) would receive the keystrokes instead
    if [ "$(cat /sys/class/tty/tty0/active)" != "$VT" ]; then
        log "ABORT $name: the active console is $(cat /sys/class/tty/tty0/active), not $VT"
        send quit; exit 1
    fi
    adb shell -- su -c "'$Q $* --quiet --hid $NODE /data/local/tmp/lab/$text.qk'" >> "$RUN/lab.log" 2>&1 ||
        log "FAIL $name: quacky exited $?"
    wait_for "$RUN/done" "^$name\$" 130 || log "FAIL $name: no result"
}

batch() { # interval exponent: 1 2 3 4 is 125 us, 250 us, 500 us, 1 ms
    local n=$1 us=$((125 << ($1 - 1))) cur t=0
    read -r cur NODE < <(phone_kbd)
    if [ "$cur" != "$n" ]; then
        send "say Set the keyboard interval to $n ($us us) on the phone. Waiting..."
        log "waiting for interval $n"
        until read -r cur NODE < <(phone_kbd) && [ "$cur" = "$n" ]; do
            sleep 2; t=$((t + 2)); [ $t -ge 900 ] && { log "gave up waiting for interval $n"; return 1; }
        done
        sleep 5   # the replug: let the host bind the new keyboard
    fi
    if [ "$(host_binterval)" != "$n" ]; then
        log "SKIP interval $n: the host sees bInterval $(host_binterval). Write $n explicitly: $UA setup set hid_interval=$n && $UA hid apply"
        send "say The host is not polling at $us us; skipping it."
        return 0
    fi
    log "interval $n ($us us) on $NODE, confirmed by the host"
    send "say Interval $n ($us us) confirmed, running."
    for text in real best; do for mode in plain fast ultra; do for r in 1 2 3; do
        f=""; [ $mode = fast ] && f=--fast; [ $mode = ultra ] && f=--ultra
        run_one "${PHONE}_i${n}_${text}_${mode}_r$r" $text -d 0 $f
    done; done; done
}

pacing() { # pacing is the interpreter's clock, not the poll: any interval will do
    local n
    read -r _ NODE < <(phone_kbd)
    n=$(host_binterval)
    [ -n "$n" ] || { log "SKIP pacing: the host's descriptor gave no keyboard bInterval"; return; }
    for d in 5 20 50 100; do for r in 1 2 3; do
        run_one "${PHONE}_i${n}_pace_d${d}_r$r" pace -d $d
    done; done
}

mkdir -p "$RUN/raw"
[ -p "$RUN/fifo" ] || mkfifo "$RUN/fifo"
rm -f "$RUN/ready"
cc -O2 -Wall -Wextra -o "$RUN/qtype" "$LAB/../qtype.c" || exit 1
[ -x "$QUACKY" ] || { echo "no phone binary at $QUACKY (make all-build, or set QUACKY)"; exit 1; }
for text in real best pace; do printf 'type %s\\c\n' "$(cat "$LAB/$text.txt")" > "$RUN/$text.qk"; done
adb shell mkdir -p /data/local/tmp/lab && adb push "$QUACKY" $Q >/dev/null &&
    adb push "$RUN"/real.qk "$RUN"/best.qk "$RUN"/pace.qk /data/local/tmp/lab/ >/dev/null &&
    adb shell chmod 755 $Q || exit 1

echo "Now, as root: openvt -c ${VT#tty} -s -- $LAB/vt_driver.sh $RUN $(cat /sys/class/tty/tty0/active | tr -dc 0-9)"
wait_for "$RUN/ready" ready 600 || { log "the driver never came up"; exit 1; }
log "driver up"
# start only once the person has switched to the driver's console
until [ "$(cat /sys/class/tty/tty0/active)" = "$VT" ]; do sleep 0.5; done
sleep 2
for b in ${@:-1 2 3 4 pace}; do
    if [ "$b" = pace ]; then pacing; else batch "$b" || break; fi
done
send "say Finished."
sleep 3; send quit
python3 -I "$LAB/collect.py" "$RUN/raw" "$LAB/results.csv"
log "lab done"

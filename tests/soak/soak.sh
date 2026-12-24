#!/bin/bash
# NexusOS desktop soak driver (stab3, wave 3): the Aurora session program of tests/test_x64_soak.py.
#   soak.sh HOURS [CYCLE_MINUTES]
# Cycles until HOURS are over; each cycle opens and closes the real applications of the desktop disk and loads the
# kernel's subsystems:
#   Chrome (fresh throwaway profile each cycle) with 3 local pages: a WebM recorded from a canvas and played back in a
#   loop (VP8 encode + decode, WebAudio tone), a canvas/DOM churn page, an IndexedDB + fetch page; Firefox (fresh
#   profile) on the same pages; Wine Notepad; a Files-like copy loop (32 MiB copied 3 times, verified with sha256sum, deleted);
#   a "terminal build" (bash + coreutils over 600 generated source files: sed, sort, sha256sum, cat, rm); aurora-app
#   open/close loops; memory pressure (a third of MemAvailable touched by dd into /dev/shm, then freed);
#   (the host adds a system sleep through Aurora's sleep key every 30 minutes and takes the network down and up).
# Console lines: "SOAK ALIVE t=... <meminfo>" every minute (the host's heartbeat check), "SOAK CYCLE n ...",
# "SOAK STEP name ok|FAIL ...", "SOAK MEM quiet ..." after each cycle with every application closed, "SOAK DONE".
HOURS=${1:-8}; CYCLE_MIN=${2:-15}
END=$((SECONDS + $(awk -v h="$HOURS" 'BEGIN { printf "%d", h * 3600 }')))   # stab3 r2: fractional HOURS (0.67) - bash arithmetic is integer only
CHROME=/home/nexus/Applications/chrome/opt/google/chrome/chrome
FIREFOX=/opt/firefox/firefox-bin
PAGES=/nexus/soak
WORK=/tmp/soak; mkdir -p $WORK
meminfo() { local out=""; while read -r k v _; do case $k in MemFree:|MemAvailable:|Cached:|Shmem:|Slab:|PageTables:|KernelStack:|SwapFree:|SwapTotal:) out="$out ${k%:}=$v";; esac; done < /proc/meminfo; echo "$out"; }
log() { echo "SOAK $*"; }
( while :; do echo "SOAK ALIVE t=$SECONDS$(meminfo)"; sleep 60; done ) &
HEARTBEAT=$!
step() {   # step NAME SECONDS COMMAND...: run in the background for SECONDS, then TERM, KILL; ok unless it crashed early
    local name=$1 secs=$2; shift 2
    "$@" > $WORK/$name.out 2>&1 &
    local pid=$! t=0
    while [ $t -lt $secs ]; do sleep 5; t=$((t + 5)); kill -0 $pid 2>/dev/null || break; done
    if kill -0 $pid 2>/dev/null; then kill -TERM $pid 2>/dev/null; sleep 5; kill -KILL $pid 2>/dev/null; wait $pid 2>/dev/null; log "STEP $name ok ran ${secs}s"
    else wait $pid; local rc=$?; if [ $rc -ge 128 ]; then log "STEP $name FAIL signal $((rc - 128)) after ${t}s"; else log "STEP $name ok exited $rc after ${t}s"; fi; fi
}
chrome() {
    local profile=$WORK/chrome-$1; rm -rf $profile
    step chrome $((CYCLE_MIN * 60 / 3)) $CHROME --ozone-platform=wayland --disable-gpu --no-first-run --no-default-browser-check \
        --disable-sync --disable-background-networking --autoplay-policy=no-user-gesture-required --ipc-connection-timeout=120 \
        --user-data-dir=$profile file://$PAGES/video.html file://$PAGES/canvas.html file://$PAGES/storage.html
    pkill -KILL -f "user-data-dir=$profile" 2>/dev/null; sleep 2; rm -rf $profile
}
firefox() {
    local profile=$WORK/firefox-$1; rm -rf $profile; mkdir -p $profile
    printf 'user_pref("media.autoplay.default", 0);\nuser_pref("browser.shell.checkDefaultBrowser", false);\n' > $profile/user.js
    MOZ_ENABLE_WAYLAND=1 MOZ_CRASHREPORTER_DISABLE=1 step firefox $((CYCLE_MIN * 60 / 5)) $FIREFOX --profile $profile --no-remote \
        file://$PAGES/canvas.html file://$PAGES/storage.html
    pkill -KILL -f "profile $profile" 2>/dev/null; sleep 2; rm -rf $profile
}
copies() {
    dd if=/dev/urandom of=$WORK/big.bin bs=1M count=32 status=none
    local want; want=$(sha256sum < $WORK/big.bin)
    for i in 1 2 3; do
        cp $WORK/big.bin /home/nexus/soak-copy-$i.bin && [ "$(sha256sum < /home/nexus/soak-copy-$i.bin)" = "$want" ] || { log "STEP copy FAIL verify $i"; return; }
        mv /home/nexus/soak-copy-$i.bin $WORK/moved-$i.bin && rm -f $WORK/moved-$i.bin
    done
    rm -f $WORK/big.bin; log "STEP copy ok 3x32MiB verified"
}
build() {
    local d=$WORK/build; rm -rf $d; mkdir -p $d/src $d/obj
    for i in $(seq 1 600); do printf '#include "h%d.h"\nint f%d(int x) { return x * %d + %d; }\n' $i $i $i $((i * 7)) > $d/src/f$i.c; done
    for f in $d/src/*.c; do b=${f##*/}; sed -e 's/int/long/g' "$f" | sort > $d/obj/${b%.c}.o; done
    cat $d/obj/*.o | sha256sum > $d/link.sum; local n; n=$(ls $d/obj | wc -l)
    rm -rf $d; [ "$n" = 600 ] && log "STEP build ok 600 units" || log "STEP build FAIL units=$n"
}
apps() {
    for i in $(seq 1 8); do for app in settings files notifications; do
        /bin/aurora-app $app > /dev/null 2>&1 & local p=$!; sleep 3; kill $p 2>/dev/null; wait $p 2>/dev/null
    done; done; log "STEP apps ok 24 open/close"
}
pressure() {
    local avail; avail=$(awk '/^MemAvailable:/{print int($2/1024/3)}' /proc/meminfo)
    [ -d /dev/shm ] || { log "STEP pressure skipped (no /dev/shm)"; return; }
    dd if=/dev/zero of=/dev/shm/soak-pressure bs=1M count=$avail status=none && sleep 20; rm -f /dev/shm/soak-pressure
    log "STEP pressure ok ${avail}MiB in /dev/shm"
}
wine_notepad() { WINEDEBUG=-all step notepad 60 /usr/bin/wine notepad; }
n=0
while [ $SECONDS -lt $END ]; do
    n=$((n + 1)); log "CYCLE $n t=$SECONDS"
    chrome $n; firefox $n; wine_notepad; copies; build; apps; pressure
    sleep 20; log "MEM quiet t=$SECONDS$(meminfo)"
done
kill $HEARTBEAT 2>/dev/null
log "DONE cycles=$n t=$SECONDS"

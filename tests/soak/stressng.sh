#!/bin/bash
# stress-ng SMP soak (stab3, wave 3): the Aurora session program of tests/test_x64_soak.py --program stressng.
#   stressng.sh HOURS [SECONDS_PER_STRESSOR] [INSTANCES]
# Runs every stressor of each class in turn (stress-ng --class C --seq INSTANCES --timeout S --verify) until HOURS are
# over, cycling through the classes. Console: "SOAK ALIVE ..." heartbeat, "STRESS CLASS c rc=N passed=... failed=...",
# "SOAK MEM quiet ..." between classes, "SOAK DONE". stress-ng runs as the session user.
HOURS=${1:-3}; T=${2:-20}; N=${3:-4}
END=$((SECONDS + $(awk -v h="$HOURS" 'BEGIN { printf "%d", h * 3600 }')))   # stab3 r2: fractional HOURS (0.67) - bash arithmetic is integer only
STRESS=/usr/bin/stress-ng
CLASSES="cpu cpu-cache memory vm io filesystem scheduler pipe ipc interrupt os network signal"
WORK=/tmp/stress; mkdir -p $WORK; cd $WORK || exit 1
meminfo() { local out=""; while read -r k v _; do case $k in MemFree:|MemAvailable:|Cached:|Shmem:|Slab:|PageTables:|KernelStack:|SwapFree:) out="$out ${k%:}=$v";; esac; done < /proc/meminfo; echo "$out"; }
( while :; do echo "SOAK ALIVE t=$SECONDS$(meminfo)"; sleep 60; done ) &
HEARTBEAT=$!
n=0
while [ $SECONDS -lt $END ]; do
    for class in $CLASSES; do
        [ $SECONDS -lt $END ] || break
        n=$((n + 1)); echo "SOAK CYCLE $n class=$class t=$SECONDS"
        # sysinval is a trinity-like random-syscall stressor (covered by the fuzz campaign); the rest of each class runs
        timeout $((T * 120 + 600)) $STRESS --class $class --seq $N --timeout ${T}s --verify --metrics-brief --log-brief \
            --exclude sysinval --temp-path $WORK > $WORK/$class.log 2>&1
        rc=$?
        passed=$(grep -c ' passed' $WORK/$class.log); failed=$(grep -ci 'fail' $WORK/$class.log)
        echo "STRESS CLASS $class rc=$rc lines_passed=$passed lines_fail=$failed"
        grep -i 'fail\|error' $WORK/$class.log | head -5 | sed 's/^/STRESS NOTE /'
        rm -rf $WORK/tmp-stress-ng-* 2>/dev/null
        sleep 10; echo "SOAK MEM quiet t=$SECONDS$(meminfo)"
    done
done
kill $HEARTBEAT 2>/dev/null
echo "SOAK DONE cycles=$n t=$SECONDS"

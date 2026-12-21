# tests/test_x64_android.py --actions T:sh:jank.sh (as root inside the container): how smoothly an app draws while
# it scrolls, from Android's own frame statistics (dumpsys gfxinfo: frames, janky frames, frame-time percentiles).
# The run_inside limit is 30 s, so this stays short: Settings, 4 swipes down and 4 up.
pkg=com.android.settings
size=$(wm size | sed -n 's/.*: *\([0-9]*\)x\([0-9]*\).*/\1 \2/p' | tail -1)
w=${size% *}; h=${size#* }; [ -n "$w" ] || { w=1280; h=800; }
x=$((w / 2)); top=$((h / 4)); bottom=$((h * 3 / 4))
echo "== display ${w}x${h}, HWUI renderer: $(getprop debug.hwui.renderer)"
am force-stop $pkg
am start -W -n $pkg/.Settings 2>&1 | grep -E "Status|TotalTime|WaitTime"
sleep 2
dumpsys gfxinfo $pkg reset >/dev/null
for i in 1 2 3 4; do input swipe $x $bottom $x $top 250; done
for i in 1 2 3 4; do input swipe $x $top $x $bottom 250; done
sleep 1
dumpsys gfxinfo $pkg | grep -E "Pipeline=|Total frames rendered|Janky frames|percentile|Number Missed Vsync|Number Slow UI thread|Number Slow bitmap|Number Slow issue draw|Number Frame deadline missed" | head -15

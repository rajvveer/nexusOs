# tests/test_x64_android.py --actions T:sh:jankvk.sh: jank.sh with HWUI's Skia on Vulkan (SwiftShader) instead of on GL
# (ANGLE, itself on SwiftShader Vulkan), for comparison. Measured smoother (Settings at 1080p: 99th-percentile frames
# 48-53 ms instead of 113-129), but WebView aborts in this mode (SIGILL: Chromium's Vulkan interop needs what SwiftShader
# lacks, e.g. sync-fd semaphores), so the image keeps GL. The property applies to processes started after it.
setprop debug.hwui.renderer skiavk
sh /data/nexus/jank.sh
setprop debug.hwui.renderer ''

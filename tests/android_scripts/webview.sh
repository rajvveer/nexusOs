# tests/test_x64_android.py --actions T:sh:webview.sh (as root inside the container): a web page in Jelly, LineageOS's
# WebView browser, with the HWUI renderer in use (take a --shots screenshot a few seconds later to see the page).
echo "== HWUI renderer: $(getprop debug.hwui.renderer) (ro.hwui.use_vulkan=$(getprop ro.hwui.use_vulkan))"
am force-stop org.lineageos.jelly
am start -W -a android.intent.action.VIEW -d https://example.com/ -n org.lineageos.jelly/.MainActivity 2>&1 | grep -E "Status|TotalTime"
sleep 8
dumpsys gfxinfo org.lineageos.jelly | grep -E "Pipeline=|Total frames rendered|Janky frames:" | head -3

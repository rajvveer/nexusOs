/* Screenshot (aurora_screenshot.c), the macOS-style screen capture tool of Aurora:
 *   aurora-app screenshot                       the Screenshot panel (Shift+Super+5): capture the screen, a window or a
 *                                               portion, record the screen; save to ~/Pictures or copy to the clipboard
 *   aurora-app screenshot --screen [--clipboard]   the whole display at once (Print Screen; Ctrl+Print: clipboard)
 *   aurora-app screenshot --region [--clipboard]   drag a portion of the frozen screen (Shift+Print; Space: window mode)
 *   (not macOS's Shift+Super+3/4: Aurora's Shift+Super+1..4 move the window to a workspace, aurora_wm.c)
 *   aurora-app screenshot --window [--clipboard]   click a window: its own pixels, even where it is covered
 *   aurora-app screenshot --record [SECONDS]       the screen as an animated PNG (10 frames/s) until the menu-bar
 *                                                  indicator is clicked, Esc, or SECONDS (default 300)
 *   [--output PATH] instead of "~/Pictures/Screenshot YYYY-MM-DD at HH.MM.SS.png" (".apng" for recordings)
 * Pictures come from Aurora's ext-image-copy-capture-v1 (aurora_screencopy.h), which gives this tool one when the user
 * asked for it: with the Print key or in the panel. Started by any other program it asks first ("Take a picture of the
 * screen?"), in a window of the same process; "Deny" is exit 1. PNG through zlib. --clipboard offers image/png (the tool keeps serving it until something else is copied).
 * Exit 0 saved/copied, 1 cancelled, 2 failure. "[64] AURORA SCREENSHOT ..." lines for tests. */
#ifndef AURORA_SCREENSHOT_H
#define AURORA_SCREENSHOT_H
#define AURORA_ACTION_SCREENSHOT 150   /* desktop action: the panel (Launchpad, Spotlight, Shift+Super+5) */
#define AURORA_SCREENSHOT_ASK (-2)   /* aurora_screenshot_main(): the user has to be asked, with aurora_screenshot_open() */
int aurora_screenshot_main(int argc, char** argv);   /* the capture modes (their own Wayland connection) */
int aurora_screenshot_open(int argc, char** argv);   /* the panel, or the question for these arguments: a window of aurora-app's toolkit */
#endif

# Aurora multitouch on x86-64

Aurora recognizes up to five contacts on USB HID digitizers. Each Finger collection needs Tip Switch, Contact Identifier and absolute X and Y. A parallel device can send two to five collections per report. A counted device can send one or more collections per report. For split scans, Contact Count gives the total number of records in the first packet and zero in subsequent packets with the same report ID. The full scan must arrive within 50 ms. The device must already be in a supported reporting mode.

| Movement | Result |
| --- | --- |
| Move one finger | Move the cursor relatively on touchpads. A touchscreen positions the cursor on the first display. |
| Tap and lift within 260 ms | Click the left mouse button. |
| Tap with two fingers on a touchpad | Right-click at the cursor. Place the fingers within 120 ms of each other and lift both within 260 ms of first contact. |
| Slide two fingers | Scroll vertically or horizontally in the dominant direction. Content follows the fingers. Holding Super uses Aurora’s existing workspace wheel shortcut. |
| Spread two fingers or pinch them together | Increase or decrease the desktop accessibility magnifier in steps. Aurora saves the setting. Use Super and minus to reduce it. |
| Swipe three fingers left or right | Move to the next or previous workspace, once per gesture. The ends do not wrap. |
| Swipe three fingers up or down | Open or dismiss the workspace overview. |
| Swipe four fingers left or right | Switch windows on this workspace in Alt+Tab or reverse Alt+Tab order. Each swipe switches once. |
| Swipe four fingers down | Show the desktop on this workspace. |
| Swipe four fingers up | Restore windows hidden by Show Desktop. Manually minimized windows stay minimized. |

Lift all fingers before beginning another gesture. Scroll and pinch use separate thresholds and remain distinct until release. A fifth finger cancels recognition until all fingers lift. For three- and four-finger swipes, every finger must move in the same direction. When the device reports HID Confidence, an active contact with Confidence cleared cancels the scan. A lost input frame, malformed scan or unplug cancels a pending tap. After a lost scan, the first complete touch may be ignored to avoid an accidental click. Lock, game input capture, mouse-button holds and window moves inhibit the recognizer.

## How to check support

The kernel logs `multitouch ready (parallel or counted HID contacts)` for a matching pointer descriptor. The decoder in `usbhid.c` and `usbhid_touch.h` maps IDs to stable slots on the shared pointer node `/dev/input/event1`. Starting with the first contact, `input.c` exposes type-B slot, tracking ID and position data through the evdev event stream, axis queries and `EVIOCGMTSLOTS`. Positions use the inclusive 0–32767 range. Aurora processes each completed frame in `desktop.c` and `aurora_gesture.h`.

One digitizer can own an active gesture at a time. The compositor sends mouse clicks and discrete wheel events to clients. Pinch changes the system magnifier. Native Wayland `wl_touch` and client pinch protocols, I²C HID, Bluetooth digitizers, vendor-specific mode switching, uncounted serial reports and software palm classification are outside this implementation. A conventional QEMU USB tablet only supplies one position.

Run `python tests/test_aurora_gestures.py` from the repository root on Windows. This builds the production HID decoder, input queue and gesture recognizer with undefined-behavior checks, feeds synthetic parallel and split packets, and checks contact reordering, slot queries, motion, taps, scrolling, zoom, workspace changes, overview, window switching, desktop reveal, duplicate IDs, timeouts and interruption. This test does not exercise the xHCI controller, a physical digitizer or a live graphical session.

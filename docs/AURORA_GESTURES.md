# Aurora multitouch on x86-64

Aurora recognizes gestures on USB HID digitizers that send **two to five Finger collections in one report**. The controller must already be in parallel reporting mode. Each finger needs Tip Switch, Contact Identifier and absolute X and Y. If present, Contact Count must fit in that packet. Devices with separate mouse reports can still send conventional pointer events.

| Movement | Result |
| --- | --- |
| Move one finger | Move the cursor relatively on touchpads. A touchscreen positions the cursor on the first display. |
| Tap and lift within 260 ms | Click the left mouse button. |
| Slide two fingers | Scroll vertically or horizontally in the dominant direction. Content follows the fingers. Holding Super uses Aurora’s existing workspace wheel shortcut. |
| Spread two fingers or pinch them together | Increase or decrease the desktop accessibility magnifier in steps. Aurora saves the setting. Use Super and minus to reduce it. |
| Swipe three fingers left or right | Move to the next or previous workspace, once per gesture. The ends do not wrap. |
| Swipe three fingers up or down | Open or dismiss the workspace overview. |

Lift all fingers before beginning another gesture. Scroll and pinch use separate thresholds and remain distinct until release. A fourth or fifth finger cancels recognition until all fingers lift. A lost input frame, malformed scan or unplug cancels a pending tap. After a lost scan, the first complete touch may be ignored to avoid an accidental click. Lock, game input capture, mouse-button holds and window moves inhibit the recognizer.

## How to check support

The kernel logs `multitouch ready (parallel HID contacts)` for a matching pointer descriptor. The decoder in `usbhid.c` and `usbhid_touch.h` maps IDs to stable slots on the shared pointer node `/dev/input/event1`. Starting with the first contact, `input.c` exposes type-B slot, tracking ID and position data through the evdev event stream, axis queries and `EVIOCGMTSLOTS`. Positions use the inclusive 0–32767 range. Aurora processes each completed frame in `desktop.c` and `aurora_gesture.h`.

One digitizer can own an active gesture at a time. The compositor sends mouse clicks and discrete wheel events to clients. Pinch changes the system magnifier. Native Wayland `wl_touch` and client pinch protocols, I²C HID, Bluetooth digitizers, vendor-specific mode switching, serial or hybrid contact reports and palm classification are outside this implementation. A conventional QEMU USB tablet only supplies one position.

Run `python tests/test_aurora_gestures.py` from the repository root on Windows. This builds the production HID decoder, input queue and gesture recognizer with undefined-behavior checks, feeds synthetic packets, and checks contact reordering, slot queries, motion, taps, scrolling, zoom, workspace changes, overview and interruption. This test does not exercise the xHCI controller, a physical digitizer or a live graphical session.

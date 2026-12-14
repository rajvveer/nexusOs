/* NexusOS games round (io): game controllers through the three Windows APIs games use.
 *
 *   wipad.exe TEST [args]           (x86_64-windows-gnu and x86-windows-gnu, zig cc; console program)
 *     xinput                        every XInput DLL (xinput1_4, xinput1_3, xinput9_1_0, xinput1_2, xinput1_1, xinputuap):
 *                                   XInputGetState of the four slots, XInputGetCapabilities of slot 0
 *     xwatch DLL SECONDS            poll slot 0 every 4 ms and print every change ("WI INFO pad: x t=1.234 buttons=0x1000
 *                                   lx=32767 ly=0 rx=0 ry=0 lt=0 rt=0"), then the union of what was seen
 *     xrumble DLL                   XInputSetState(0, left=40000, right=20000) for 600 ms, then zero
 *     dinput SECONDS                DirectInput8: list the attached game controllers, open the first as c_dfDIJoystick2,
 *                                   capabilities, print every change ("WI INFO pad: d t=.. buttons=... x= y= z= rx= ry= rz= pov=")
 *     dirumble                      DirectInput force feedback on the first controller: a constant force for 600 ms
 *     wgi SECONDS                   Windows.Gaming.Input: Gamepad.Gamepads, GetCurrentReading changes, put_Vibration
 *     hotplug SECONDS               watch the four XInput slots (xinput1_4), DirectInput's attached list and
 *                                   Windows.Gaming.Input for SECONDS: "WI INFO pad: plug t=.. api=xinput slot=0 connected=1"
 * The host test (tests/test_wine_io_pad.py) plays a known pattern on the pad (the kernel's vpad or a uinput pad made by
 * arch/x86_64/gameio_pad_user.c) and compares. */
#define DIRECTINPUT_VERSION 0x0800
#include <initguid.h>
#include "wi_common.h"
#include <objbase.h>
#include <dinput.h>
#include <xinput.h>

static double t0;
static double since(void) { return wi_now() - t0; }

/* ---------------------------------------------------------------- XInput */
typedef DWORD (WINAPI *xi_get_state)(DWORD, XINPUT_STATE*);
typedef DWORD (WINAPI *xi_set_state)(DWORD, XINPUT_VIBRATION*);
typedef DWORD (WINAPI *xi_get_caps)(DWORD, DWORD, XINPUT_CAPABILITIES*);
struct xinput { HMODULE module; xi_get_state get; xi_set_state set; xi_get_caps caps; };
static int xinput_load(struct xinput* x, const char* dll) {
    memset(x, 0, sizeof(*x)); x->module = LoadLibraryA(dll);
    if (!x->module) return 0;
    x->get = (xi_get_state)(void*)GetProcAddress(x->module, "XInputGetState"); x->set = (xi_set_state)(void*)GetProcAddress(x->module, "XInputSetState");
    x->caps = (xi_get_caps)(void*)GetProcAddress(x->module, "XInputGetCapabilities");
    return x->get && x->set && x->caps;
}
static void test_xinput(void) {
    static const char* dlls[] = {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll", "xinput1_2.dll", "xinput1_1.dll", "xinputuap.dll"};
    for (unsigned d = 0; d < sizeof(dlls) / sizeof(dlls[0]); d++) {
        struct xinput x; char T[32]; snprintf(T, sizeof(T), "xinput-%s", dlls[d]); if (strchr(T, '.')) *strchr(T, '.') = 0;
        if (!wi_check(xinput_load(&x, dlls[d]), T, "LoadLibrary(%s) with XInputGetState/SetState/GetCapabilities (error %lu)", dlls[d], GetLastError())) continue;
        int connected = 0; DWORD first = ERROR_DEVICE_NOT_CONNECTED;
        for (DWORD slot = 0; slot < 4; slot++) { XINPUT_STATE state; memset(&state, 0, sizeof(state)); DWORD r = x.get(slot, &state); if (!slot) first = r; if (r == ERROR_SUCCESS) connected++; }
        wi_check(first == ERROR_SUCCESS, T, "XInputGetState(0) finds a controller (result %lu, %d of 4 slots connected)", (unsigned long)first, connected);
        XINPUT_CAPABILITIES caps; memset(&caps, 0, sizeof(caps)); DWORD r = x.caps(0, XINPUT_FLAG_GAMEPAD, &caps);
        wi_check(r == ERROR_SUCCESS && caps.Type == XINPUT_DEVTYPE_GAMEPAD, T, "XInputGetCapabilities(0): type=%u subtype=%u flags=0x%x buttons=0x%04x rumble=%u/%u (result %lu)",
                 caps.Type, caps.SubType, caps.Flags, caps.Gamepad.wButtons, caps.Vibration.wLeftMotorSpeed, caps.Vibration.wRightMotorSpeed, (unsigned long)r);
        XINPUT_STATE none; r = x.get(4, &none);
        wi_check(r == ERROR_BAD_ARGUMENTS, T, "XInputGetState(4) is ERROR_BAD_ARGUMENTS (result %lu)", (unsigned long)r);
    }
}
static void test_xwatch(const char* dll, double seconds) {
    const char* T = "xwatch"; struct xinput x;
    if (!wi_check(xinput_load(&x, dll), T, "LoadLibrary(%s)", dll)) return;
    XINPUT_STATE last; memset(&last, 0xEE, sizeof(last)); WORD seen = 0; int changes = 0, lost = 0; DWORD packets = 0;
    SHORT lo[4] = {0, 0, 0, 0}, hi[4] = {0, 0, 0, 0}; BYTE trigger[2] = {0, 0};
    while (since() < seconds) {
        XINPUT_STATE s; memset(&s, 0, sizeof(s)); DWORD r = x.get(0, &s);
        if (r != ERROR_SUCCESS) { lost++; Sleep(4); continue; }
        if (memcmp(&s.Gamepad, &last.Gamepad, sizeof(s.Gamepad))) {
            wi_info("pad", "x t=%.3f buttons=0x%04x lx=%d ly=%d rx=%d ry=%d lt=%u rt=%u packet=%lu", since(), s.Gamepad.wButtons, s.Gamepad.sThumbLX, s.Gamepad.sThumbLY,
                    s.Gamepad.sThumbRX, s.Gamepad.sThumbRY, s.Gamepad.bLeftTrigger, s.Gamepad.bRightTrigger, (unsigned long)s.dwPacketNumber);
            if (s.dwPacketNumber != last.dwPacketNumber) packets++;
            changes++; last = s; seen |= s.Gamepad.wButtons;
            SHORT axes[4] = {s.Gamepad.sThumbLX, s.Gamepad.sThumbLY, s.Gamepad.sThumbRX, s.Gamepad.sThumbRY};
            for (int i = 0; i < 4; i++) { if (axes[i] < lo[i]) lo[i] = axes[i]; if (axes[i] > hi[i]) hi[i] = axes[i]; }
            if (s.Gamepad.bLeftTrigger > trigger[0]) trigger[0] = s.Gamepad.bLeftTrigger;
            if (s.Gamepad.bRightTrigger > trigger[1]) trigger[1] = s.Gamepad.bRightTrigger;
        }
        Sleep(4);
    }
    wi_info("pad", "xseen dll=%s buttons=0x%04x lx=%d..%d ly=%d..%d rx=%d..%d ry=%d..%d lt=%u rt=%u changes=%d packets=%lu lost=%d", dll, seen, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], lo[3], hi[3],
            trigger[0], trigger[1], changes, (unsigned long)packets, lost);
    wi_check(changes > 1 && !lost, T, "%s: slot 0 stays connected and its state changes (%d changes, %d failed reads)", dll, changes, lost);
    wi_check(packets + 1 >= (DWORD)changes, T, "dwPacketNumber changes with the state (%lu of %d)", (unsigned long)packets, changes);
}
static void test_xrumble(const char* dll) {
    const char* T = "xrumble"; struct xinput x;
    if (!wi_check(xinput_load(&x, dll), T, "LoadLibrary(%s)", dll)) return;
    XINPUT_VIBRATION v = {40000, 20000}; DWORD r = x.set(0, &v);
    wi_check(r == ERROR_SUCCESS, T, "XInputSetState(0, left=40000, right=20000) (result %lu)", (unsigned long)r);
    Sleep(600); v.wLeftMotorSpeed = v.wRightMotorSpeed = 0; r = x.set(0, &v);
    wi_check(r == ERROR_SUCCESS, T, "XInputSetState(0, 0, 0) (result %lu)", (unsigned long)r);
    Sleep(300);
}

/* ---------------------------------------------------------------- DirectInput */
static IDirectInput8W* dinput; static GUID pad_instance; static int pads_found;
static BOOL CALLBACK enum_pad(const DIDEVICEINSTANCEW* device, void* context) {
    int quiet = context != NULL;
    if (!quiet) wi_info("pad", "dinput device %d: name=\"%ls\" product=\"%ls\" guidProduct=%08lx type=0x%lx", pads_found, device->tszInstanceName, device->tszProductName,
                        (unsigned long)device->guidProduct.Data1, (unsigned long)device->dwDevType);
    if (!pads_found) pad_instance = device->guidInstance;
    pads_found++; return DIENUM_CONTINUE;
}
static int dinput_count(int quiet) {
    if (!dinput && FAILED(DirectInput8Create(GetModuleHandleW(NULL), DIRECTINPUT_VERSION, &IID_IDirectInput8W, (void**)&dinput, NULL))) return -1;
    pads_found = 0; IDirectInput8_EnumDevices(dinput, DI8DEVCLASS_GAMECTRL, enum_pad, quiet ? (void*)1 : NULL, DIEDFL_ATTACHEDONLY); return pads_found;
}
static IDirectInputDevice8W* dinput_open(const char* T, DIDEVCAPS* caps) {
    int count = dinput_count(0); IDirectInputDevice8W* device = NULL;
    if (!wi_check(count > 0, T, "DirectInput8 lists an attached game controller (%d found)", count)) return NULL;
    HRESULT hr = IDirectInput8_CreateDevice(dinput, &pad_instance, &device, NULL);
    if (SUCCEEDED(hr)) hr = IDirectInputDevice8_SetDataFormat(device, &c_dfDIJoystick2);
    if (SUCCEEDED(hr)) hr = IDirectInputDevice8_SetCooperativeLevel(device, GetDesktopWindow(), DISCL_BACKGROUND | DISCL_EXCLUSIVE);
    if (FAILED(hr) && device) hr = IDirectInputDevice8_SetCooperativeLevel(device, GetDesktopWindow(), DISCL_BACKGROUND | DISCL_NONEXCLUSIVE);
    memset(caps, 0, sizeof(*caps)); caps->dwSize = sizeof(*caps);
    if (SUCCEEDED(hr)) hr = IDirectInputDevice8_GetCapabilities(device, caps);
    if (!wi_check(SUCCEEDED(hr), T, "CreateDevice, SetDataFormat(c_dfDIJoystick2), SetCooperativeLevel, GetCapabilities (hr=0x%08lx)", (unsigned long)hr)) { if (device) IDirectInputDevice8_Release(device); return NULL; }
    wi_info("pad", "dinput caps axes=%lu buttons=%lu povs=%lu flags=0x%lx forcefeedback=%d", (unsigned long)caps->dwAxes, (unsigned long)caps->dwButtons, (unsigned long)caps->dwPOVs,
            (unsigned long)caps->dwFlags, (caps->dwFlags & DIDC_FORCEFEEDBACK) ? 1 : 0);
    return device;
}
static void test_dinput(double seconds) {
    const char* T = "dinput"; DIDEVCAPS caps; IDirectInputDevice8W* device = dinput_open(T, &caps); if (!device) return;
    wi_check(caps.dwAxes >= 4 && caps.dwButtons >= 8, T, "the controller has sticks and buttons (%lu axes, %lu buttons, %lu POVs)", (unsigned long)caps.dwAxes, (unsigned long)caps.dwButtons, (unsigned long)caps.dwPOVs);
    HRESULT hr = IDirectInputDevice8_Acquire(device);
    wi_check(SUCCEEDED(hr), T, "Acquire (hr=0x%08lx)", (unsigned long)hr);
    DIJOYSTATE2 last; memset(&last, 0xEE, sizeof(last)); int changes = 0, errors = 0; DWORD seen = 0;
    while (since() < seconds) {
        DIJOYSTATE2 s; memset(&s, 0, sizeof(s)); IDirectInputDevice8_Poll(device); hr = IDirectInputDevice8_GetDeviceState(device, sizeof(s), &s);
        if (FAILED(hr)) { errors++; IDirectInputDevice8_Acquire(device); Sleep(4); continue; }
        DWORD buttons = 0; for (int i = 0; i < 32; i++) if (s.rgbButtons[i] & 0x80) buttons |= 1u << i;
        if (memcmp(&s, &last, sizeof(s))) {
            wi_info("pad", "d t=%.3f buttons=0x%08lx x=%ld y=%ld z=%ld rx=%ld ry=%ld rz=%ld pov=%ld", since(), (unsigned long)buttons, (long)s.lX, (long)s.lY, (long)s.lZ, (long)s.lRx, (long)s.lRy, (long)s.lRz, (long)(int)s.rgdwPOV[0]);
            changes++; last = s; seen |= buttons;
        }
        Sleep(4);
    }
    wi_info("pad", "dseen buttons=0x%08lx changes=%d errors=%d", (unsigned long)seen, changes, errors);
    wi_check(changes > 1 && !errors, T, "GetDeviceState follows the controller (%d changes, %d errors)", changes, errors);
    IDirectInputDevice8_Unacquire(device); IDirectInputDevice8_Release(device);
}
static void test_dirumble(void) {
    const char* T = "dirumble"; DIDEVCAPS caps; IDirectInputDevice8W* device = dinput_open(T, &caps); if (!device) return;
    if (wi_check((caps.dwFlags & DIDC_FORCEFEEDBACK) != 0, T, "the controller reports DIDC_FORCEFEEDBACK")) {
        HRESULT hr = IDirectInputDevice8_Acquire(device);
        DWORD axes[2] = {DIJOFS_X, DIJOFS_Y}; LONG direction[2] = {0, 0}; DICONSTANTFORCE force = {DI_FFNOMINALMAX}; DIEFFECT effect; memset(&effect, 0, sizeof(effect));
        effect.dwSize = sizeof(effect); effect.dwFlags = DIEFF_CARTESIAN | DIEFF_OBJECTOFFSETS; effect.dwDuration = 600 * 1000; effect.dwGain = DI_FFNOMINALMAX; effect.dwTriggerButton = DIEB_NOTRIGGER;
        effect.cAxes = 2; effect.rgdwAxes = axes; effect.rglDirection = direction; effect.cbTypeSpecificParams = sizeof(force); effect.lpvTypeSpecificParams = &force;
        IDirectInputEffect* object = NULL; HRESULT created = IDirectInputDevice8_CreateEffect(device, &GUID_ConstantForce, &effect, &object, NULL);
        if (FAILED(created)) { effect.cAxes = 1; created = IDirectInputDevice8_CreateEffect(device, &GUID_ConstantForce, &effect, &object, NULL); }
        HRESULT started = SUCCEEDED(created) ? IDirectInputEffect_Start(object, 1, 0) : created;
        wi_check(SUCCEEDED(hr) && SUCCEEDED(created) && SUCCEEDED(started), T, "Acquire (exclusive), CreateEffect(GUID_ConstantForce), Start (0x%08lx 0x%08lx 0x%08lx)", (unsigned long)hr, (unsigned long)created, (unsigned long)started);
        Sleep(700);
        if (object) { IDirectInputEffect_Stop(object); IDirectInputEffect_Release(object); }
        Sleep(200);
    }
    IDirectInputDevice8_Unacquire(device); IDirectInputDevice8_Release(device);
}

/* ---------------------------------------------------------------- Windows.Gaming.Input (WinRT ABI, declared here) */
typedef void* HSTRING_T;
struct inspectable_vtbl { HRESULT (WINAPI *QueryInterface)(void*, REFIID, void**); ULONG (WINAPI *AddRef)(void*); ULONG (WINAPI *Release)(void*);
                          HRESULT (WINAPI *GetIids)(void*, ULONG*, IID**); HRESULT (WINAPI *GetRuntimeClassName)(void*, HSTRING_T*); HRESULT (WINAPI *GetTrustLevel)(void*, int*); };
struct gamepad_reading { UINT64 timestamp; UINT32 buttons; double left_trigger, right_trigger, lx, ly, rx, ry; };
struct gamepad_vibration { double left_motor, right_motor, left_trigger, right_trigger; };
struct gamepad_statics_vtbl { struct inspectable_vtbl base; HRESULT (WINAPI *add_GamepadAdded)(void*, void*, INT64*); HRESULT (WINAPI *remove_GamepadAdded)(void*, INT64);
                              HRESULT (WINAPI *add_GamepadRemoved)(void*, void*, INT64*); HRESULT (WINAPI *remove_GamepadRemoved)(void*, INT64); HRESULT (WINAPI *get_Gamepads)(void*, void**); };
struct vector_view_vtbl { struct inspectable_vtbl base; HRESULT (WINAPI *GetAt)(void*, UINT32, void**); HRESULT (WINAPI *get_Size)(void*, UINT32*);
                          HRESULT (WINAPI *IndexOf)(void*, void*, UINT32*, BOOLEAN*); HRESULT (WINAPI *GetMany)(void*, UINT32, UINT32, void**, UINT32*); };
struct gamepad_vtbl { struct inspectable_vtbl base; HRESULT (WINAPI *get_Vibration)(void*, struct gamepad_vibration*); HRESULT (WINAPI *put_Vibration)(void*, struct gamepad_vibration);
                      HRESULT (WINAPI *GetCurrentReading)(void*, struct gamepad_reading*); };
DEFINE_GUID(IID_IGamepadStatics_, 0x8bbce529, 0xd49c, 0x39e9, 0x95, 0x60, 0xe4, 0x7d, 0xde, 0x96, 0xb7, 0xc8);
#define VTBL(object, type) (*(struct type**)(object))
static void* wgi_statics; static HMODULE combase;
static int wgi_init(const char* T) {
    if (wgi_statics) return 1;
    combase = LoadLibraryA("combase.dll");
    HRESULT (WINAPI *ro_initialize)(int) = combase ? (void*)GetProcAddress(combase, "RoInitialize") : NULL;
    HRESULT (WINAPI *get_factory)(HSTRING_T, REFIID, void**) = combase ? (void*)GetProcAddress(combase, "RoGetActivationFactory") : NULL;
    HRESULT (WINAPI *create_string)(const WCHAR*, UINT32, HSTRING_T*) = combase ? (void*)GetProcAddress(combase, "WindowsCreateString") : NULL;
    HRESULT (WINAPI *delete_string)(HSTRING_T) = combase ? (void*)GetProcAddress(combase, "WindowsDeleteString") : NULL;
    if (!ro_initialize || !get_factory || !create_string || !delete_string) { if (T) wi_check(0, T, "combase.dll with RoInitialize/RoGetActivationFactory/WindowsCreateString"); return 0; }
    ro_initialize(1);
    static const WCHAR name[] = L"Windows.Gaming.Input.Gamepad"; HSTRING_T text = NULL; create_string(name, (UINT32)(sizeof(name) / sizeof(WCHAR) - 1), &text);
    HRESULT hr = get_factory(text, &IID_IGamepadStatics_, &wgi_statics); delete_string(text);
    if (T) wi_check(SUCCEEDED(hr) && wgi_statics, T, "RoGetActivationFactory(Windows.Gaming.Input.Gamepad, IGamepadStatics) (hr=0x%08lx)", (unsigned long)hr);
    return SUCCEEDED(hr) && wgi_statics;
}
/* The number of gamepads; *first gets the first one (caller releases). */
static int wgi_gamepads(void** first) {
    void* view = NULL; UINT32 size = 0;
    if (first) *first = NULL;
    if (!wgi_statics || FAILED(VTBL(wgi_statics, gamepad_statics_vtbl)->get_Gamepads(wgi_statics, &view)) || !view) return -1;
    VTBL(view, vector_view_vtbl)->get_Size(view, &size);
    if (size && first) VTBL(view, vector_view_vtbl)->GetAt(view, 0, first);
    VTBL(view, inspectable_vtbl)->Release(view); return (int)size;
}
static void test_wgi(double seconds) {
    const char* T = "wgi"; void* pad = NULL; int count = 0;
    if (!wgi_init(T)) return;
    for (int i = 0; i < 100 && (count = wgi_gamepads(&pad)) <= 0; i++) Sleep(50);    /* the list fills asynchronously */
    if (!wi_check(count > 0 && pad, T, "Gamepad.Gamepads lists a controller (%d, after %.2f s)", count, since())) return;
    struct gamepad_reading last; memset(&last, 0xEE, sizeof(last)); int changes = 0, errors = 0; UINT32 seen = 0;
    while (since() < seconds) {
        struct gamepad_reading r; memset(&r, 0, sizeof(r));
        if (FAILED(VTBL(pad, gamepad_vtbl)->GetCurrentReading(pad, &r))) { errors++; Sleep(4); continue; }
        if (r.buttons != last.buttons || r.lx != last.lx || r.ly != last.ly || r.rx != last.rx || r.ry != last.ry || r.left_trigger != last.left_trigger || r.right_trigger != last.right_trigger) {
            wi_info("pad", "w t=%.3f buttons=0x%08lx lx=%.3f ly=%.3f rx=%.3f ry=%.3f lt=%.3f rt=%.3f", since(), (unsigned long)r.buttons, r.lx, r.ly, r.rx, r.ry, r.left_trigger, r.right_trigger);
            changes++; last = r; seen |= r.buttons;
        }
        Sleep(4);
    }
    wi_info("pad", "wseen buttons=0x%08lx changes=%d errors=%d", (unsigned long)seen, changes, errors);
    wi_check(changes > 1 && !errors, T, "GetCurrentReading follows the controller (%d changes, %d errors)", changes, errors);
    struct gamepad_vibration v = {0.6, 0.3, 0, 0}; HRESULT hr = VTBL(pad, gamepad_vtbl)->put_Vibration(pad, v);
    wi_check(SUCCEEDED(hr), T, "put_Vibration(left 0.6, right 0.3) (hr=0x%08lx)", (unsigned long)hr);
    Sleep(600); memset(&v, 0, sizeof(v)); VTBL(pad, gamepad_vtbl)->put_Vibration(pad, v); Sleep(300);
    VTBL(pad, inspectable_vtbl)->Release(pad);
}

/* ---------------------------------------------------------------- hot-plug */
static void test_hotplug(double seconds) {
    const char* T = "hotplug"; struct xinput x; int have_x = xinput_load(&x, "xinput1_4.dll"), have_w = wgi_init(NULL);
    int slot[4] = {-1, -1, -1, -1}, di = -1, wgi = -1, events = 0; double next_di = 0;
    wi_check(have_x, T, "xinput1_4.dll loaded"); wi_info("pad", "hotplug watching for %.1f s (wgi=%d)", seconds, have_w);
    while (since() < seconds) {
        for (DWORD i = 0; have_x && i < 4; i++) {
            XINPUT_STATE s; int connected = x.get(i, &s) == ERROR_SUCCESS;
            if (connected != slot[i]) { wi_info("pad", "plug t=%.3f api=xinput slot=%lu connected=%d", since(), (unsigned long)i, connected); slot[i] = connected; events++; }
        }
        if (since() >= next_di) {
            int count = dinput_count(1); next_di = since() + 0.25;
            if (count != di) { wi_info("pad", "plug t=%.3f api=dinput count=%d", since(), count); di = count; events++; }
            if (have_w) { int pads = wgi_gamepads(NULL); if (pads != wgi) { wi_info("pad", "plug t=%.3f api=wgi count=%d", since(), pads); wgi = pads; events++; } }
        }
        Sleep(10);
    }
    wi_info("pad", "hotplug done events=%d", events);
}

int main(int argc, char** argv) {
    const char* test = argc > 1 ? argv[1] : ""; t0 = wi_now();
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    wi_info("pad", "start test=%s bits=%d", test, WI_BITS);
    if (!strcmp(test, "xinput")) test_xinput();
    else if (!strcmp(test, "xwatch") && argc > 3) test_xwatch(argv[2], atof(argv[3]));
    else if (!strcmp(test, "xrumble") && argc > 2) test_xrumble(argv[2]);
    else if (!strcmp(test, "dinput") && argc > 2) test_dinput(atof(argv[2]));
    else if (!strcmp(test, "dirumble")) test_dirumble();
    else if (!strcmp(test, "wgi") && argc > 2) test_wgi(atof(argv[2]));
    else if (!strcmp(test, "hotplug") && argc > 2) test_hotplug(atof(argv[2]));
    else { printf("usage: wipad xinput | xwatch DLL SECONDS | xrumble DLL | dinput SECONDS | dirumble | wgi SECONDS | hotplug SECONDS\n"); return 2; }
    if (dinput) IDirectInput8_Release(dinput);
    char name[48]; snprintf(name, sizeof(name), "wipad-%s", test);
    return wi_summary(name);
}

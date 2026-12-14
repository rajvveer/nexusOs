"""Games round (io): input patches for Wine 10.0's winewayland.so, applied by winewayland_build.py after its own PATCH
(same (file, old, new) format: exact substitutions, each anchor found exactly once).

Mouse - Wine 10.0's Wayland driver locks the pointer (zwp_locked_pointer_v1 + relative motion) only while the cursor is
hidden AND the program has a ClipCursor rectangle or a window covering the whole screen. Games also do mouselook with
  * a hidden cursor that they put back in the middle with SetCursorPos after every move (no ClipCursor; windowed), or
  * raw input (WM_INPUT) with a hidden cursor,
and without a lock both get absolute positions: SetCursorPos cannot move a Wayland pointer, so the view spins or stops at
the screen edge. The driver now has a SetCursorPos entry: a program that moves its hidden cursor itself, or that has
registered for raw mouse input while its cursor is hidden, gets the pointer lock too (until it shows a cursor again), and
every SetCursorPos while locked is passed on as the lock's cursor position hint, so the compositor's pointer is where
the program left its cursor when the lock ends (no jump).

Focus - Wine 10.0's driver makes a window the Win32 foreground window when the Wayland keyboard enters it (an internal
message handled later in the window's thread) and does nothing when the keyboard leaves ("FIXME: update foreground
window as well"). Two Wine programs switched quickly (Alt+Tab away and back) then end with the keyboard on one window
and the Win32 foreground on the other: the second program's late request steals it, the game is never activated again
(no WM_ACTIVATE, no ClipCursor, keys go to the other program). Now a leave gives the foreground to the desktop window
at once when the keyboard left the process (what winex11 does), and an enter request that became stale is dropped.
"""
PATCH_IO = [
    # Foreground window (see the module comment: "Focus")
    ('waylanddrv.h', '''void wayland_keyboard_deinit(void);''', '''void wayland_keyboard_deinit(void);
void wayland_keyboard_set_foreground(HWND hwnd, BOOL left);   /* NexusOS (io) */'''),
    ('wayland_keyboard.c', '''    release_all_keys(hwnd);

    /* FIXME: update foreground window as well */
}''', '''    release_all_keys(hwnd);

    /* NexusOS (io): the window is not the foreground window any more once the keyboard left the process */
    NtUserPostMessage(hwnd, WM_WAYLAND_SET_FOREGROUND, 1, 0);
}

/* NexusOS (io): WM_WAYLAND_SET_FOREGROUND in the window's thread. left = FALSE: the Wayland keyboard entered hwnd - make
 * it the foreground window, unless the keyboard went elsewhere before this message was handled (a stale request must
 * not steal the foreground from the window that has the keyboard now). left = TRUE: the keyboard left hwnd - when no
 * window of this process has it, the foreground goes to the desktop window (as winex11 does on FocusOut), so the
 * program is deactivated at once instead of whenever another Wine process gets to its own message. */
void wayland_keyboard_set_foreground(HWND hwnd, BOOL left)
{
    struct wayland_keyboard *keyboard = &process_wayland.keyboard;
    HWND focused;

    pthread_mutex_lock(&keyboard->mutex);
    focused = keyboard->focused_hwnd;
    pthread_mutex_unlock(&keyboard->mutex);

    TRACE("hwnd=%p left=%d focused=%p foreground=%p\\n", hwnd, left, focused, NtUserGetForegroundWindow());
    if (!left)
    {
        if (focused == hwnd) NtUserSetForegroundWindow(hwnd);
    }
    else if (!focused && NtUserGetForegroundWindow() == hwnd)
        NtUserSetForegroundWindow(NtUserGetDesktopWindow());
}'''),
    # a key press while another process (or the desktop) is the foreground: ask for it again
    ('wayland_keyboard.c', '''    if (!(hwnd = wayland_keyboard_get_focused_hwnd())) return;

    TRACE_(key)("serial=%u hwnd=%p key=%d scan=%#x state=%#x\\n", serial, hwnd, key, scan, state);
''', '''    if (!(hwnd = wayland_keyboard_get_focused_hwnd())) return;

    TRACE_(key)("serial=%u hwnd=%p key=%d scan=%#x state=%#x\\n", serial, hwnd, key, scan, state);

    /* NexusOS (io): the Wayland keyboard is on this window, so its process should own the foreground window. Two
     * programs switched quickly can leave it with the other one or with the desktop (their requests are handled
     * later, in any order): a key press claims it again. A foreground window of this process (a menu, a dialog
     * without a surface of its own) is left alone. */
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED)
    {
        HWND foreground = NtUserGetForegroundWindow();
        DWORD pid = 0;

        if (foreground != hwnd && (!foreground || !NtUserGetWindowThread(foreground, &pid) || pid != GetCurrentProcessId()))
            NtUserPostMessage(hwnd, WM_WAYLAND_SET_FOREGROUND, 0, 0);
    }
'''),
    # the handler is in window.c (the graphics side's file): one line changes
    ('window.c', '''    case WM_WAYLAND_SET_FOREGROUND:
        NtUserSetForegroundWindow(hwnd);
        return 0;''', '''    case WM_WAYLAND_SET_FOREGROUND:
        wayland_keyboard_set_foreground(hwnd, wp != 0);   /* NexusOS (io): wayland_keyboard.c */
        return 0;'''),
    # Mouse
    ('waylanddrv.h', '''    uint32_t button_serial;
    struct wayland_cursor cursor;''', '''    uint32_t button_serial;
    BOOL warped;   /* NexusOS (io): the program moved its hidden cursor itself (SetCursorPos): mouselook */
    struct wayland_cursor cursor;'''),
    ('waylanddrv.h', '''BOOL WAYLAND_ClipCursor(const RECT *clip, BOOL reset);''', '''BOOL WAYLAND_ClipCursor(const RECT *clip, BOOL reset);
BOOL WAYLAND_SetCursorPos(INT x, INT y);   /* NexusOS (io) */'''),
    ('waylanddrv_main.c', '''    .pSetCursor = WAYLAND_SetCursor,''', '''    .pSetCursor = WAYLAND_SetCursor,
    .pSetCursorPos = WAYLAND_SetCursorPos,   /* NexusOS (io) */'''),
    ('wayland_pointer.c', '''    needs_lock = wl_surface && (confine_rect || covers_vscreen) &&
                 !pointer->cursor.wl_surface;''', '''    /* NexusOS (io): a hidden cursor the program moves itself (SetCursorPos) or reads as raw input is mouselook too. */
    if (pointer->cursor.wl_surface) pointer->warped = FALSE;
    needs_lock = wl_surface && (confine_rect || covers_vscreen || pointer->warped || raw_mouse_registered()) &&
                 !pointer->cursor.wl_surface;'''),
    ('wayland_pointer.c', '''static void wayland_pointer_update_constraint(struct wl_surface *wl_surface,
                                              RECT *confine_rect,
                                              BOOL covers_vscreen)
{''', '''/* NexusOS (io): whether this process registered for raw mouse input (usage page 1, usage 2). */
static BOOL raw_mouse_registered(void)
{
    RAWINPUTDEVICE devices[16];
    UINT i, count = ARRAY_SIZE(devices), got;

    got = NtUserGetRegisteredRawInputDevices(devices, &count, sizeof(*devices));
    if (got == ~0u) return FALSE;
    for (i = 0; i < got; i++)
        if (devices[i].usUsagePage == 1 && devices[i].usUsage == 2 && !(devices[i].dwFlags & RIDEV_REMOVE)) return TRUE;
    return FALSE;
}

static void wayland_pointer_update_constraint(struct wl_surface *wl_surface,
                                              RECT *confine_rect,
                                              BOOL covers_vscreen)
{'''),
    ('wayland_pointer.c', '''void wayland_pointer_clear_constraint(void)
{
    wayland_pointer_update_constraint(NULL, NULL, FALSE);
}''', '''void wayland_pointer_clear_constraint(void)
{
    wayland_pointer_update_constraint(NULL, NULL, FALSE);
}

/***********************************************************************
 *           WAYLAND_SetCursorPos   (NexusOS, io)
 *
 * A Wayland client cannot move the pointer. A program that moves its hidden cursor wants relative motion: the first
 * such call asks for the pointer lock (wayland_pointer_update_constraint, through the clip being applied again), and
 * while locked the position is the lock's cursor position hint (where the compositor may put its pointer on unlock).
 */
BOOL WAYLAND_SetCursorPos(INT x, INT y)
{
    struct wayland_pointer *pointer = &process_wayland.pointer;
    struct wayland_win_data *data;
    BOOL reapply = FALSE;
    HWND hwnd;
    int sx = 0, sy = 0;
    BOOL have_hint = FALSE;

    pthread_mutex_lock(&pointer->mutex);
    if (!pointer->cursor.wl_surface && pointer->focused_hwnd && !pointer->warped)
    {
        pointer->warped = TRUE;
        reapply = TRUE;
    }
    hwnd = pointer->zwp_locked_pointer_v1 ? pointer->constraint_hwnd : NULL;
    pthread_mutex_unlock(&pointer->mutex);

    if (hwnd && (data = wayland_win_data_get(hwnd)))
    {
        if (data->wayland_surface)
        {
            RECT *rect = &data->wayland_surface->window.rect;
            if (x >= rect->left && x < rect->right && y >= rect->top && y < rect->bottom)
            {
                wayland_surface_coords_from_window(data->wayland_surface, x - rect->left, y - rect->top, &sx, &sy);
                have_hint = TRUE;
            }
        }
        wayland_win_data_release(data);
    }
    if (have_hint)
    {
        pthread_mutex_lock(&pointer->mutex);
        if (pointer->zwp_locked_pointer_v1 && pointer->constraint_hwnd == hwnd)
            zwp_locked_pointer_v1_set_cursor_position_hint(pointer->zwp_locked_pointer_v1,
                                                           wl_fixed_from_int(sx), wl_fixed_from_int(sy));
        pthread_mutex_unlock(&pointer->mutex);
    }

    TRACE("x=%d y=%d warped=%d hint=%d\\n", x, y, reapply, have_hint);
    if (reapply) reapply_cursor_clipping();
    return TRUE;
}'''),
]

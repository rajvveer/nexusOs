"""Optional Windows backdrop for the floating Ghost controls. Use on Tk's UI thread."""
import ctypes as c
from ctypes import wintypes as w
import sys


class _HighContrast(c.Structure):
    _fields_ = [('size', w.UINT), ('flags', w.DWORD), ('scheme', w.LPWSTR)]


class _WindowClass(c.Structure):
    _fields_ = [('style', w.UINT), ('proc', c.c_void_p), ('class_extra', c.c_int),
                ('window_extra', c.c_int), ('instance', w.HINSTANCE), ('icon', w.HICON),
                ('cursor', w.HANDLE), ('brush', w.HBRUSH), ('menu', w.LPCWSTR),
                ('name', w.LPCWSTR)]


def _system(name):
    return c.WinDLL(name, winmode=0x800)  # LOAD_LIBRARY_SEARCH_SYSTEM32


def _opaque(user):
    contrast = _HighContrast(c.sizeof(_HighContrast))
    if (not user.SystemParametersInfoW(0x42, contrast.size, c.byref(contrast), 0)
            or contrast.flags & 1):  # SPI_GETHIGHCONTRAST, HCF_HIGHCONTRASTON
        return True
    import winreg
    try:
        key = r'Software\Microsoft\Windows\CurrentVersion\Themes\Personalize'
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, key) as settings:
            return not winreg.QueryValueEx(settings, 'EnableTransparency')[0]
    except FileNotFoundError:
        return False
    except OSError:
        return True


class Glass:
    """Clip Tk itself. Only the separate, non-layered window requests Desktop Acrylic."""

    def __init__(self):
        self._user = self._dwm = self._window = self._class = None
        self._shape = None
        self.opaque = True
        if sys.platform != 'win32':
            return
        try:
            self._gdi = _system('gdi32')
            self._gdi.CreateRoundRectRgn.restype = w.HRGN
            self._user = _system('user32')
            self.opaque = _opaque(self._user)
            if not self.opaque and sys.getwindowsversion().build >= 22621:
                self._dwm = _system('dwmapi')
        except (OSError, AttributeError):
            pass  # Clipping can work even if DWM is unavailable.

    def _clip(self, hwnd, width, height, radius):
        diameter = min(width, height, max(0, radius * 2))
        region = self._gdi.CreateRoundRectRgn(0, 0, width + 1, height + 1, diameter, diameter)
        if not region:
            return False
        if self._user.SetWindowRgn(w.HWND(hwnd), w.HRGN(region), True):
            return True  # Windows owns the region from here on.
        self._gdi.DeleteObject(w.HRGN(region))
        return False

    def _create(self):
        user = self._user
        user.DefWindowProcW.restype = c.c_ssize_t
        user.DefWindowProcW.argtypes = (w.HWND, w.UINT, w.WPARAM, w.LPARAM)
        proc = c.WINFUNCTYPE(c.c_ssize_t, *user.DefWindowProcW.argtypes)

        @proc
        def window_proc(hwnd, message, wp, lp):
            if message == 0x84:  # WM_NCHITTEST
                return -1  # HTTRANSPARENT
            if message == 0x21:  # WM_MOUSEACTIVATE
                return 3  # MA_NOACTIVATE
            return user.DefWindowProcW(hwnd, message, wp, lp)

        # Keep the callback alive until the window is destroyed and class unregistered.
        self._proc = window_proc
        kernel = _system('kernel32')
        kernel.GetModuleHandleW.restype = w.HINSTANCE
        self._gdi.GetStockObject.restype = w.HBRUSH
        wc = _WindowClass()
        wc.name = f'NexusGhostGlass_{id(self):x}'
        wc.proc = c.cast(window_proc, c.c_void_p)
        wc.instance = kernel.GetModuleHandleW(None)
        wc.brush = self._gdi.GetStockObject(4)  # BLACK_BRUSH exposes the extended DWM frame.
        if not wc.brush or not user.RegisterClassW(c.byref(wc)):
            return False
        self._class = wc
        user.CreateWindowExW.restype = w.HWND
        # NOACTIVATE | TOOLWINDOW | TRANSPARENT | TOPMOST, POPUP | DISABLED.
        self._window = user.CreateWindowExW(
            0x080000A8, wc.name, '', 0x88000000, 0, 0, 1, 1,
            None, None, w.HINSTANCE(wc.instance), None)
        if not self._window:
            return False
        hwnd = w.HWND(self._window)
        margins = (c.c_int * 4)(-1, -1, -1, -1)
        material = c.c_int(3)  # DWMSBT_TRANSIENTWINDOW
        return (self._dwm.DwmExtendFrameIntoClientArea(hwnd, c.byref(margins)) == 0
                and self._dwm.DwmSetWindowAttribute(
                    hwnd, 38, c.byref(material), c.sizeof(material)) == 0)  # SYSTEMBACKDROP_TYPE

    def apply(self, hwnd, x, y, width, height, radius):
        """Call after mapping or moving the topmost popup, with its outer HWND."""
        if not self._user or not hwnd or min(width, height) <= 0:
            self.hide()
            return
        try:
            shape = (hwnd, width, height, radius)
            resized = self._shape != shape
            if resized:
                if not self._clip(*shape):
                    self.hide()
                    return
                self._shape = shape
            if not self._dwm:
                return
            if not self._window and not self._create():
                self._disable()
                return
            if resized and not self._clip(self._window, width, height, radius):
                self._disable()
                return
            # Insert immediately behind Tk with SWP_NOACTIVATE | SWP_SHOWWINDOW.
            if not self._user.SetWindowPos(w.HWND(self._window), w.HWND(hwnd),
                                           x, y, width, height, 0x50):
                self._disable()
        except (OSError, AttributeError, c.ArgumentError):
            self._disable()

    def hide(self):
        if self._window:
            self._user.ShowWindow(w.HWND(self._window), 0)  # SW_HIDE

    def _disable(self):
        self._dwm = None
        if self._window:
            self.hide()
            self._user.DestroyWindow(w.HWND(self._window))
            self._window = None
        if self._class:
            self._user.UnregisterClassW(self._class.name, w.HINSTANCE(self._class.instance))
            self._class = self._proc = None

    def close(self):
        self._disable()
        self._user = None

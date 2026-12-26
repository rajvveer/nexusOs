"""Round the floating Ghost window without creating a second native window."""
import ctypes as c
from ctypes import wintypes as w
import sys


class _HighContrast(c.Structure):
    _fields_ = [('size', w.UINT), ('flags', w.DWORD), ('scheme', w.LPWSTR)]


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
    """Tk controls opacity and the color key. Clip the same HWND for hit testing."""

    def __init__(self):
        self._user = self._shape = None
        self.opaque = True
        if sys.platform == 'win32':
            try:
                self._gdi = _system('gdi32')
                self._gdi.CreateRoundRectRgn.restype = w.HRGN
                self._user = _system('user32')
                self.opaque = _opaque(self._user)
            except (OSError, AttributeError):
                pass  # Tk's color key can still mask the corners.

    def apply(self, hwnd, x, y, width, height, radius):
        """Regions use window coordinates. A move alone needs no new region."""
        if not self._user or not hwnd or min(width, height) <= 0:
            return
        diameter = min(width, height, max(0, radius * 2))
        shape = hwnd, width, height, diameter
        if shape == self._shape:
            return
        region = self._gdi.CreateRoundRectRgn(0, 0, width + 1, height + 1, diameter, diameter)
        if not region:
            return
        if self._user.SetWindowRgn(w.HWND(hwnd), w.HRGN(region), True):
            self._shape = shape  # Windows now owns the region.
        else:
            self._gdi.DeleteObject(w.HRGN(region))

    def hide(self):
        # Tk may recreate its outer HWND or reset its styles during a remap.
        self._shape = None

    def close(self):
        self.hide()
        self._user = None

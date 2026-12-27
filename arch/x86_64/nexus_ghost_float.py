"""Screen positioning for the floating Ghost controls, independent of Tk."""

TOP_INSET = 44
DOCK_INSET = 90
MARK_MARGIN = 24


def _clamp(x, y, work, width, height):
    left, up, right, down = work
    return max(left, min(x, right - width)), max(up, min(y, down - height))


class FloatPosition:
    """Track a dragged bar's bottom center relative to the guest's top left."""

    def __init__(self):
        self.reset()

    def reset(self):
        self._offset = None

    def drag(self, x, y, guest, work, width, height):
        """Commit a proposed top left and return its clamped screen position."""
        x, y = _clamp(x, y, work, width, height)
        self._offset = x + width // 2 - guest[0], y + height - guest[1]
        return x, y

    def place(self, guest, work, width, height, top=False, avoid=None):
        """Return the top left without committing temporary moves or resizes."""
        left, up, right, down = guest
        center = (left + right - width) // 2
        upper = center, max(up, min(up + TOP_INSET, down - height))
        lower = center, max(up, down - height - DOCK_INSET)
        preferred, alternate = (upper, lower) if top else (lower, upper)
        if self._offset is None:
            x, y = preferred
        else:
            dx, dy = self._offset
            x, y = left + dx - width // 2, up + dy - height
        x, y = _clamp(x, y, work, width, height)
        if avoid is None:
            return x, y

        px, py = avoid

        def clear(bx, by):
            return (px < bx - MARK_MARGIN or px >= bx + width + MARK_MARGIN
                    or py < by - MARK_MARGIN or py >= by + height + MARK_MARGIN)

        if clear(x, y):
            return x, y
        # If neither dock works, try just beyond each edge of the marker.
        for bx, by in (alternate, preferred,
                       (x, py - MARK_MARGIN - height), (x, py + MARK_MARGIN + 1),
                       (px - MARK_MARGIN - width, y), (px + MARK_MARGIN + 1, y)):
            bx, by = _clamp(bx, by, work, width, height)
            if clear(bx, by):
                return bx, by
        return x, y

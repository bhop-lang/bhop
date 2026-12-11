"""GDB pretty-printers for BunnyHopper types (`str`, `List[T]`, `Map[K, V]`).

Load in GDB:
    (gdb) source /path/to/bhop/tools/debug/bhop_gdb.py

Or run via `bhopc gdb <binary>`.
"""

import re
import gdb

_LIST_RE = re.compile(r"^(?:[A-Za-z0-9_/.]*\.)?List\[.*\]$")
_MAP_RE = re.compile(r"^(?:[A-Za-z0-9_/.]*\.)?Map\[.*\]$")


class BhopStrPrinter:
    def __init__(self, val):
        self.val = val

    def to_string(self):
        length = int(self.val["len"])
        if length == 0:
            return ""
        ptr = self.val["ptr"]
        if int(ptr) == 0:
            return "<null str>"
        max_read = min(length, 256)
        raw = gdb.selected_inferior().read_memory(int(ptr), max_read).tobytes()
        text = raw.decode("utf-8", errors="replace")
        if length > max_read:
            return f"{text}... (len={length})"
        return text

    def display_hint(self):
        return "string"


class BhopListPrinter:
    def __init__(self, val):
        self.val = val

    def to_string(self):
        size = int(self.val["size"])
        cap = int(self.val["cap"])
        return f"len={size}, cap={cap}"

    def children(self):
        size = int(self.val["size"])
        buf = self.val["buf"]
        if int(buf) == 0 or size == 0:
            return
        limit = min(size, 256)
        for i in range(limit):
            yield (f"[{i}]", (buf + i).dereference())

    def display_hint(self):
        return "array"


class BhopMapPrinter:
    def __init__(self, val):
        self.val = val

    def to_string(self):
        table = self.val["table"]
        if int(table) == 0:
            return "len=0"
        try:
            live = int(table.dereference()["live"])
            return f"len={live}"
        except Exception:
            return f"table=0x{int(table):x}"


def bhop_lookup(val):
    tag = val.type.strip_typedefs().tag
    if not tag:
        return None
    if tag == "bhop_str":
        return BhopStrPrinter(val)
    if _LIST_RE.match(tag):
        return BhopListPrinter(val)
    if _MAP_RE.match(tag):
        return BhopMapPrinter(val)
    return None


gdb.pretty_printers.append(bhop_lookup)

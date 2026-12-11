"""LLDB summary and synthetic child providers for BunnyHopper types (`str`, `List[T]`, `Map[K, V]`).

Load in LLDB:
    (lldb) command script import /path/to/bhop/tools/debug/bhop_lldb.py

Or run via `bhopc lldb <binary>`.
"""

import lldb


def bhop_str_summary(valobj, _internal_dict):
    try:
        ptr = valobj.GetChildMemberWithName("ptr").GetValueAsUnsigned(0)
        length = valobj.GetChildMemberWithName("len").GetValueAsUnsigned(0)
        if length == 0:
            return '""'
        if ptr == 0:
            return "<null str>"
        max_read = min(length, 256)
        err = lldb.SBError()
        raw = valobj.GetProcess().ReadMemory(ptr, max_read, err)
        if err.Fail() or raw is None:
            return f"<unreadable str len={length}>"
        text = raw.decode("utf-8", errors="replace")
        escaped = (
            text.replace("\\", "\\\\")
            .replace('"', '\\"')
            .replace("\n", "\\n")
            .replace("\r", "\\r")
            .replace("\t", "\\t")
        )
        if length > max_read:
            return f'"{escaped}..." (len={length})'
        return f'"{escaped}"'
    except Exception as exc:
        return f"<bhop_str error: {exc}>"


class BhopListSynthProvider:
    def __init__(self, valobj, _internal_dict):
        self.valobj = valobj
        self.buf = None
        self.buf_addr = 0
        self.size = 0
        self.elem_type = None
        self.elem_size = 0
        self.update()

    def update(self):
        try:
            self.buf = self.valobj.GetChildMemberWithName("buf")
            self.buf_addr = self.buf.GetValueAsUnsigned(0) if self.buf and self.buf.IsValid() else 0
            sz_child = self.valobj.GetChildMemberWithName("size")
            self.size = sz_child.GetValueAsUnsigned(0) if sz_child and sz_child.IsValid() else 0
            if self.buf and self.buf.IsValid():
                self.elem_type = self.buf.GetType().GetPointeeType()
                self.elem_size = self.elem_type.GetByteSize() if self.elem_type.IsValid() else 0
            else:
                self.elem_type = None
                self.elem_size = 0
        except Exception:
            self.size = 0
            self.buf_addr = 0
            self.elem_size = 0

    def has_children(self):
        return self.num_children() > 0

    def num_children(self):
        if self.buf_addr == 0 or self.elem_size <= 0:
            return 0
        return min(self.size, 256)

    def get_child_index(self, name):
        try:
            return int(name.lstrip("[").rstrip("]"))
        except Exception:
            return -1

    def get_child_at_index(self, index):
        if index < 0 or index >= self.num_children():
            return None
        try:
            offset = index * self.elem_size
            return self.buf.CreateChildAtOffset(f"[{index}]", offset, self.elem_type)
        except Exception:
            return None


def bhop_list_summary(valobj, _internal_dict):
    try:
        raw = valobj.GetNonSyntheticValue()
        size = raw.GetChildMemberWithName("size").GetValueAsUnsigned(0)
        cap = raw.GetChildMemberWithName("cap").GetValueAsUnsigned(0)
        return f"len={size}, cap={cap}"
    except Exception as exc:
        return f"<List error: {exc}>"


def bhop_map_summary(valobj, _internal_dict):
    try:
        raw = valobj.GetNonSyntheticValue()
        table = raw.GetChildMemberWithName("table")
        if not table or not table.IsValid():
            return "<Map>"
        addr = table.GetValueAsUnsigned(0)
        if addr == 0:
            return "len=0"
        tbl = table.Dereference()
        live = tbl.GetChildMemberWithName("live")
        if live and live.IsValid():
            return f"len={live.GetValueAsUnsigned(0)}"
        return f"table=0x{addr:x}"
    except Exception as exc:
        return f"<Map error: {exc}>"


def __lldb_init_module(debugger, _internal_dict):
    debugger.HandleCommand(
        'type summary add -F bhop_lldb.bhop_str_summary -x "^(struct )?bhop_str$" -w bhop'
    )
    debugger.HandleCommand(
        'type synthetic add -l bhop_lldb.BhopListSynthProvider -x "^(struct )?([A-Za-z0-9_/.]*\\.)?List\\[.*\\]$" -w bhop'
    )
    debugger.HandleCommand(
        'type summary add -e -F bhop_lldb.bhop_list_summary -x "^(struct )?([A-Za-z0-9_/.]*\\.)?List\\[.*\\]$" -w bhop'
    )
    debugger.HandleCommand(
        'type summary add -F bhop_lldb.bhop_map_summary -x "^(struct )?([A-Za-z0-9_/.]*\\.)?Map\\[.*\\]$" -w bhop'
    )
    debugger.HandleCommand("type category enable bhop")

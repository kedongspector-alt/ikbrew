"""Prints the parts of a macOS .ips crash report that say why a process died."""
import ctypes
import json
import pathlib
import re

reports = sorted(pathlib.Path.home().glob("Library/Logs/DiagnosticReports/*test_host*.ips"))
if not reports:
    raise SystemExit("no crash report")
body = json.loads(reports[-1].read_text().split("\n", 1)[1])
for key in ("exception", "termination", "ktriageinfo", "vmRegionInfo"):
    print(key, json.dumps(body.get(key))[:600])
thread = body["threads"][body.get("faultingThread", 0)]
state = thread.get("threadState", {})
for key in ("pc", "lr", "sp", "far", "esr"):
    print(key, hex(state.get(key, {}).get("value", 0)), state.get(key, {}).get("description", ""))
x = state.get("x", [])
print("x0..x3, x16:", [hex(r["value"]) for r in x[:4]], hex(x[16]["value"]) if len(x) > 16 else "")
for frame in thread.get("frames", [])[:8]:
    image = body["usedImages"][frame["imageIndex"]]
    print("  frame", image.get("name", "?"), hex(image.get("base", 0) + frame["imageOffset"]), frame.get("symbol", ""))


class Info(ctypes.Structure):
    _fields_ = [("file", ctypes.c_char_p), ("fbase", ctypes.c_void_p), ("name", ctypes.c_char_p), ("addr", ctypes.c_void_p)]


# The guest cache is this Mac's cache at another address, so this process can
# name guest addresses by looking up the same offset in its own copy.
libc = ctypes.CDLL(None)
libc._dyld_get_shared_cache_range.restype = ctypes.c_void_p
length = ctypes.c_size_t()
host = libc._dyld_get_shared_cache_range(ctypes.byref(length))
header = re.search(r"cache: .* at (0x[0-9a-f]+)", pathlib.Path("trace.txt").read_text(errors="replace"))
guest = int(header.group(1), 16) if header else 0
print("guest cache at", hex(guest))
addresses = [state.get("pc", {}).get("value", 0), state.get("lr", {}).get("value", 0)]
addresses += [body["usedImages"][f["imageIndex"]].get("base", 0) + f["imageOffset"] for f in thread.get("frames", [])[:14]]
for address in addresses:
    offset = address - guest
    info = Info()
    if guest and 0 <= offset < length.value and libc.dladdr(ctypes.c_void_p(host + offset), ctypes.byref(info)):
        print(f"  cache+0x{offset:x} {(info.file or b'?').decode().rsplit('/', 1)[-1]} {(info.name or b'?').decode()}")
    else:
        print(f"  0x{address:x} (outside the guest cache)")

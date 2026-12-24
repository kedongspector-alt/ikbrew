"""Prints the parts of a macOS .ips crash report that say why a process died."""
import json
import pathlib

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

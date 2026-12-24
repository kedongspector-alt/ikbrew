"""Prints symbolised disassembly of dyld around hex offsets, or around any
instruction that refers to a given string."""
import re
import subprocess
import sys


def main(binary, targets):
    text = subprocess.run(["otool", "-tvV", binary], capture_output=True, text=True, check=True).stdout
    functions, name, body = [], "?", []
    for line in text.splitlines():
        if line.endswith(":") and not line[:1].isdigit():
            functions.append((name, body))
            name, body = line[:-1], []
            continue
        m = re.match(r"([0-9a-f]{8,16})\s", line)
        if m:
            body.append((int(m.group(1), 16), line))
    functions.append((name, body))
    for target in targets:
        for name, body in functions:
            if target == "fn:" + name:
                print(f"=== {target}")
                for _, line in body:
                    print(line)
                continue
            if target.startswith("0x"):
                offset = int(target, 16)
                hits = [a for a, _ in body if a == offset]
            else:
                hits = [a for a, line in body if "literal" in line and target in line]
            for hit in hits[:3]:
                print(f"=== {target} at 0x{hit:x} in {name}")
                for address, line in body:
                    if hit - 0x180 <= address <= hit + 0x20:
                        print(line)


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2:])

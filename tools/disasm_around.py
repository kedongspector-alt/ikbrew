"""Prints the symbolised disassembly of the functions containing the given offsets."""
import re
import subprocess
import sys


def main(binary, offsets):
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
    for offset in offsets:
        for name, body in functions:
            if body and body[0][0] <= offset <= body[-1][0]:
                print(f"=== 0x{offset:x} in {name}")
                for address, line in body:
                    if offset - 0x200 <= address <= offset + 0x40:
                        print(line)


if __name__ == "__main__":
    main(sys.argv[1], [int(a, 16) for a in sys.argv[2:]])

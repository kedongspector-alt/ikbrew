"""Prints the layout of an extracted dyld shared cache (main file plus subcaches)."""
import pathlib
import struct
import sys

MB = 1 << 20


def mappings(path):
    with path.open("rb") as f:
        head = f.read(0x18)
        if not head.startswith(b"dyld_v1"):
            return None
        offset, count = struct.unpack_from("<II", head, 0x10)
        f.seek(offset)
        raw = f.read(32 * count)
    if len(raw) != 32 * count:
        raise ValueError(f"{path.name}: truncated mapping table")
    # address, size, fileOffset, maxProt, initProt
    return [struct.unpack_from("<QQQII", raw, 32 * i) for i in range(count)]


def main(root):
    files = sorted(p for p in pathlib.Path(root).rglob("dyld_shared_cache_*")
                   if p.is_file() and p.suffix not in (".map", ".symbols"))
    totals, low, high, parsed = {}, None, 0, 0
    for path in files:
        entries = mappings(path)
        if entries is None:
            print(f"{path.name}: not a cache file, skipped")
            continue
        parsed += 1
        for address, size, _, _, prot in entries:
            kind = "code" if prot & 4 else "writable" if prot & 2 else "read-only"
            totals[kind] = totals.get(kind, 0) + size
            low = address if low is None else min(low, address)
            high = max(high, address + size)
    if not parsed:
        sys.exit("no cache files found")
    print(f"cache files: {parsed}")
    print(f"span: 0x{low:x} - 0x{high:x} = {(high - low) // MB} MB")
    for kind, size in sorted(totals.items()):
        print(f"{kind}: {size // MB} MB")


if __name__ == "__main__":
    main(sys.argv[1])

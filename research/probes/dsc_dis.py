#!/usr/bin/env python3
# Disassemble a VM range of a dyld shared cache file (single-file cache) and annotate ADRP+ADD/LDR
# targets that are C strings. Usage: dsc_dis.py <cache> <vmaddr> <len>
import re, struct, subprocess, sys, tempfile, os
if sys.argv[1] == "--raw":
    d = open(sys.argv[2], "rb").read()
    maps = [(int(sys.argv[3], 0), len(d), 0)]
    va, n = int(sys.argv[4], 0), int(sys.argv[5], 0)
else:
    import glob, mmap
    cache, va, n = sys.argv[1], int(sys.argv[2], 0), int(sys.argv[3], 0)
    # A split cache: every subcache file maps its own ranges; concatenate them virtually.
    files = [cache] + sorted(f for f in glob.glob(cache + ".*") if not f.endswith((".map", ".atlas", ".symbols")))
    parts, maps, base = [], [], 0
    for f in files:
        m = mmap.mmap(os.open(f, os.O_RDONLY), 0, prot=mmap.PROT_READ)
        mo, mc = struct.unpack_from("<II", m, 0x10)
        for i in range(mc):
            a, sz, fo = struct.unpack_from("<QQQ", m, mo + 32 * i)
            maps.append((a, sz, base + fo))
        parts.append((base, m))
        base += len(m)
    class Cat:
        def __getitem__(self, sl):
            for b, m in parts:
                if b <= sl.start < b + len(m):
                    return m[sl.start - b:sl.stop - b]
        def find(self, sub, start, end):
            for b, m in parts:
                if b <= start < b + len(m):
                    r = m.find(sub, start - b, end - b)
                    return r + b if r >= 0 else -1
    d = Cat()
def v2f(v):
    for a, s, f in maps:
        if a <= v < a + s:
            return f + v - a
def cstr(v):
    f = v2f(v)
    if f is None:
        return None
    e = d.find(b"\0", f, f + 200)
    s = d[f:e]
    return s.decode("latin1") if e > f and all(32 <= c < 127 or c in (9, 10) for c in s) else None
with tempfile.TemporaryDirectory() as t:
    open(f"{t}/s.bin", "wb").write(d[v2f(va):v2f(va) + n])
    subprocess.run(["llvm-objcopy19", "-I", "binary", "-O", "elf64-littleaarch64", "--rename-section",
                    ".data=.text,code,alloc,load,readonly,contents", f"{t}/s.bin", f"{t}/s.o"], check=True)
    out = subprocess.run(["llvm-objdump19", "-d", "--no-show-raw-insn", f"--adjust-vma={va:#x}", f"{t}/s.o"],
                         capture_output=True, text=True).stdout
pages = {}
for line in out.splitlines():
    m = re.match(r"\s*([0-9a-f]+):\s+(\S+)\s+(.*)", line)
    if not m:
        continue
    pc, op, args = int(m.group(1), 16), m.group(2), m.group(3)
    note = ""
    if op == "adrp":
        r = args.split(",")[0]
        pages[r] = int(re.search(r"0x([0-9a-f]+)", args).group(1), 16)
    elif op == "add" and "#" in args:
        rd, rn = [x.strip() for x in args.split(",")[:2]]
        if rn in pages:
            imm = int(re.search(r"#(0x[0-9a-f]+|\d+)", args).group(1), 0)
            s = cstr(pages[rn] + imm)
            if s:
                note = f'  ; "{s[:90]}"'
    args = re.sub(r"<_binary\S+>", "", args)
    print(f"{pc:x}: {op:8} {args}{note}")

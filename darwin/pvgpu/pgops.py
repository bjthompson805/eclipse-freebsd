"""pgops.py METHODS DISASM > pgops.txt: the PG ("ParavirtualizedGraphics")
command opcodes, read from Apple's paravirtual Metal driver
(/System/Library/Extensions/AppleParavirtGPUMetalIOGPUFamily.bundle, its
arm64e slice).

METHODS: "0xADDR Class selector" lines, every Objective-C method of the
driver (from its class list); DISASM: `llvm-objdump --macho -d` of it.
Each PGSerializer*Encoder method gets its command's bytes with
-getCommandBytes:forCommand: or -getCommandBytesRetry:forCommand: (w2 the
payload size, w3 the opcode), or hands the opcode to a binding helper
(-setBuffers:...withCommand: and the like) in a fixed argument register;
those immediates, by containing method, are the table.  The stub
addresses below are the driver's (macOS 27.2.1, 26B131).
"""
import bisect
import re
import sys

COMMAND_BYTES = ('0x2be80', '0x2bea0')	# getCommandBytes(Retry):forCommand:
# binding helpers: their withCommand: argument's register
HELPERS = {
    '0x2dc80': 6,	# setBuffers:offsets:withRange:withCommand:bindings:
    '0x2dc60': 7,	# setBuffers:offsets:attributeStrides:withRange:...
    '0x2e520': 5,	# setTextures:withRange:withCommand:bindings:
    '0x2e220': 5,	# setSamplerStates:withRange:withCommand:bindings:
    '0x2e200': 7,	# setSamplerStates:lodMinClamps:lodMaxClamps:...
    '0x2dca0': 5,	# setBytes:length:atIndex:withCommand:bindings:
}

methods = []
for l in open(sys.argv[1]):
    if l.startswith('0x'):
        p = l.split(None, 1)
        methods.append((int(p[0], 16), p[1].strip()))
methods.sort()
addrs = [a for a, _ in methods]
ops = {}
recent = []
line = re.compile(r'\s*([0-9a-f]+):\s+(?:[0-9a-f]{2} ){3}[0-9a-f]{2}\s+(\S+)'
                  r'\s*(.*)')
for l in open(sys.argv[2]):
    m = line.match(l)
    if not m:
        continue
    a, ins, arg = int(m.group(1), 16), m.group(2), m.group(3)
    i = bisect.bisect_right(addrs, a) - 1
    if recent and recent[-1][2] != i:
        recent = []
    recent.append((ins, arg, i))
    recent = recent[-16:]
    tgt = arg.split()[0] if arg else ''
    if ins != 'bl':
        continue
    if tgt in HELPERS:
        op = None
        for i2, a2, _ in reversed(recent[:-1]):
            mm = re.match(r'w%d, #(0x[0-9a-f]+|\d+)' % HELPERS[tgt], a2)
            if i2 == 'mov' and mm:
                op = int(mm.group(1), 0)
                break
        ops.setdefault(op, set()).add((methods[i][1] + ' (via helper)',
                                       None))
    elif tgt in COMMAND_BYTES:
        w2 = w3 = None
        for i2, a2, _ in reversed(recent[:-1]):
            mm = re.match(r'w([23]), #(0x[0-9a-f]+|\d+)', a2)
            if i2 == 'mov' and mm:
                v = int(mm.group(2), 0)
                if mm.group(1) == '3' and w3 is None:
                    w3 = v
                if mm.group(1) == '2' and w2 is None:
                    w2 = v
        ops.setdefault(w3, set()).add((methods[i][1], w2))
print('# opcode payload-size method (pgops.py; payload sizes as the '
      'driver asks, the command adds 8)')
for op in sorted(ops, key=lambda x: (x is None, x or 0)):
    for name, sz in sorted(ops[op], key=lambda t: t[0]):
        print('%-6s %-6s %s' % (hex(op) if op is not None else '?',
                                hex(sz) if sz is not None else '?', name))

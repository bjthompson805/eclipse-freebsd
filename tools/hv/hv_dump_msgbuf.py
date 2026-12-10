# Fed to the m1n1 hypervisor shell (stdin) after INT_AFTER: dump FreeBSD's kernel message buffer.
import struct
def _rd(va, n):
    pa = hv.p.hv_translate(va, False, False)
    if not pa:
        raise Exception(f"VA {va:#x} not mapped")
    return iface.readmem(pa, n)
# msgbufp's address in the running kernel: MSGBUFP_ADDR, or `nm` of the kernel
# file (KERNEL_FILE, as tools/env.sh sets it).
import os, subprocess
if "MSGBUFP_ADDR" in os.environ:
    MSGBUFP = int(os.environ["MSGBUFP_ADDR"], 16)
else:
    MSGBUFP = next(int(l.split()[0], 16) for l in subprocess.run(
        ["nm", os.environ["KERNEL_FILE"]], capture_output=True, text=True).stdout.splitlines()
        if l.endswith(" msgbufp"))
mb = struct.unpack("<Q", _rd(MSGBUFP, 8))[0]
ptr, magic, size, wseq, rseq = struct.unpack("<QIIII", _rd(mb, 24))
print(f"MSGBUF @ {mb:#x}: ptr={ptr:#x} magic={magic:#x} size={size:#x} wseq={wseq:#x}")
data = b"".join(_rd(ptr + o, min(0x1000, size - o)) for o in range(0, size, 0x1000))
w = wseq % size
text = (data[w:] + data[:w]).replace(b"\x00", b"")
print("=====MSGBUF-START=====")
print(text.decode("latin-1"))
print("=====MSGBUF-END=====")

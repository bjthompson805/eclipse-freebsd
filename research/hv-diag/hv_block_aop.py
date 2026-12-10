# m1n1 HV script: keep the SoC AOP stopped under macOS (drop the RUN bit in its
# ASC CPU_CONTROL, 0x390600044) to test whether N1 alpha (Wi-Fi) needs the AOP.
AOP_CPU_CONTROL = 0x390600044
RUN = 0x10

def aop_ctl_read(base, off, width):
    return hv.p.read32(base + off)

def aop_ctl_write(base, off, data, width):
    if data & RUN:
        print(f"[aopblock] dropped AOP RUN (CPU_CONTROL write {data:#x})")
    hv.p.write32(base + off, data & ~RUN)

hv.map_hook(AOP_CPU_CONTROL, 4, read=aop_ctl_read, write=aop_ctl_write)
print(f"[aopblock] armed, CPU_CONTROL now {hv.p.read32(AOP_CPU_CONTROL):#x}")

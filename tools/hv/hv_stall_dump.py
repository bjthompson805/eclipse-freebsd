# HV shell script (exec'd via HV_STDIN): dump every active CPU's guest context after a stall, then reboot.
for _c in sorted(hv.started_cpus):
    try:
        hv.cpu(_c)
        print(f"===== guest context on CPU {_c} =====", flush=True)
        hv.u.print_context(hv.ctx, False, sym=hv.get_sym)
        # The guest's own EL1 fault registers (VHE: *_EL12 from EL2).
        for _r in ("ESR_EL12", "FAR_EL12", "ELR_EL12", "VBAR_EL12", "TCR_EL12", "TTBR1_EL12", "SCTLR_EL12"):
            try:
                print(f"  {_r} = {hv.u.mrs(_r):#x}", flush=True)
            except Exception as _e:
                print(f"  {_r}: {type(_e).__name__}: {_e}", flush=True)
    except Exception as _e:
        print(f"===== CPU {_c}: {type(_e).__name__}: {_e}", flush=True)
# FreeBSD early-fault aid: the outermost trapframes on initstack (16K-page bring-up).
try:
    import struct as _st
    _KPA = int(globals().get("STALL_KPA", 0x10330800000))	# kernel PA base (VA KERNBASE)
    _TOP = int(globals().get("STALL_STACK_TOP", 0xed4000))	# initstack_end - KERNBASE
    _buf = iface.readmem(_KPA + _TOP - 0x4000, 0x4000)
    _q = _st.unpack("<%dQ" % (len(_buf) // 8), _buf)
    _n = 0
    for _i in range(len(_q) - 6, -1, -1):
        _elr, _esr, _far = _q[_i + 2], _q[_i + 4], _q[_i + 5]
        if (_elr >> 32) == 0xffff0000 and (_esr >> 26) in (0x25, 0x24, 0x21, 0x20, 0x15, 0x22, 0x26) and (_esr >> 32) == 0:
            _va = 0xffff000000000000 + _TOP - 0x4000 + _i * 8
            print(f"  trapframe @ {_va:#x}: sp={_q[_i]:#x} lr={_q[_i+1]:#x} elr={_elr:#x} spsr={_q[_i+3]:#x} esr={_esr:#x} far={_far:#x}", flush=True)
            print("    x0-x7: " + " ".join(f"{v:#x}" for v in _q[_i+6:_i+14]), flush=True)
            _n += 1
            if _n >= 4:
                break
    if _n == 0:
        print("  no trapframe found in the top 16K of initstack", flush=True)
except Exception as _e:
    print(f"  initstack scan: {type(_e).__name__}: {_e}", flush=True)
p.reboot()

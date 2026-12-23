#!/usr/bin/env python3
# One proxy session, read-only: SPRR/GXF state on fresh secondaries, then a
# full SMC key dump to OUTFILE.  Usage: probe_sprr_smc.py OUTFILE
import os, sys, runpy
here = os.path.dirname(os.path.abspath(__file__))
out = sys.argv[1]
sys.argv = [os.path.join(here, "smp_sprr_state.py")]
runpy.run_path(sys.argv[0], run_name="__main__")
sys.argv = [os.path.join(here, "smc_dump.py"), out]
runpy.run_path(sys.argv[0], run_name="__main__")

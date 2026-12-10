#!/bin/sh
# Build the J815 (M5 MacBook Air) device trees from boot/dts into $OBJ/dtb:
#   t8142-j815.dtb           the DT as written
#   t8142-j815-noserial.dtb  without /chosen/stdout-path, for native boots:
#                            stdout is the dockchannel UART, which U-Boot has
#                            no driver for, so it would hang in serial_init
#   overlays/*.dtbo          the audio and speaker overlays for loader.conf
# boot/dts/t8142-j815.dts is aurora-silicon/linux's t8142-j815.dts after the C
# preprocessor (its line markers name the original files). Needs GNU dtc
# from ports (/usr/local/bin/dtc); base dtc cannot parse it.
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
. "$ROOT/tools/env.sh"
D=$OBJ/dtb
mkdir -p $D/overlays
/usr/local/bin/dtc -q -I dts -O dtb -o $D/t8142-j815.dtb "$ROOT/boot/dts/t8142-j815.dts"
cp $D/t8142-j815.dtb $D/t8142-j815-noserial.dtb
/usr/local/bin/fdtput -d $D/t8142-j815-noserial.dtb /chosen stdout-path
for o in "$ROOT"/boot/dts/overlays/*.dtso; do
	/usr/local/bin/dtc -q -@ -I dts -O dtb -o $D/overlays/$(basename "$o" .dtso).dtbo "$o"
done
ls -la $D/*.dtb $D/overlays

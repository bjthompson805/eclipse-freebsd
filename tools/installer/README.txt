Eclipse FreeBSD for the M5 MacBook Air (Mac17,4)
================================================

FreeBSD installs into a partition of its own next to macOS. macOS and its
partitions are not changed, and stay the way back.

This download:

  eclipse-boot.bin                the boot object: m1n1, its boot menu, U-Boot
  eclipse-installer.img           the live system: the installer, and a
                                  desktop for repairs
  fetch-firmware-macos-metal.sh   copies this Mac's firmware (and, for
                                  macOS apps later, its macOS and Xcode's
                                  Metal compiler) to the transfer partition

You need about 80 GB free on the SSD.


1. Partitions (in macOS, Disk Utility)

   Select the internal disk's container and use Partition to add three:

   - "MacOS Stub", APFS, 60 GB or so: a small macOS install that Apple's
     boot picks; its boot object becomes eclipse-boot.bin.
   - "FreeBSD", APFS, as large as you like: the installer erases it and
     installs FreeBSD there.
   - "TRANSFER", MS-DOS (FAT), 20 GB or more: macOS and FreeBSD both read
     it. The installer is started from here.

   Then install macOS into "MacOS Stub" from Recovery (hold the power
   button at start-up, Options, Reinstall macOS, pick MacOS Stub) and
   finish its set-up.

2. Copy the files (in macOS)

   Copy the files of this download to TRANSFER, then in Terminal:

       sudo sh /Volumes/TRANSFER/fetch-firmware-macos-metal.sh

   It shows what it will copy and waits for Return. It only reads macOS and
   only writes to TRANSFER: no partitions, installs or settings are
   changed. The firmware is all the installer needs (--firmware copies just
   that, in under a minute); --help lists the options.

3. Install the boot object (in Recovery)

   Hold the power button at start-up, choose Options, then:

   - Utilities > Startup Security Utility: select MacOS Stub, choose
     Reduced Security.
   - Utilities > Terminal:

       kmutil configure-boot -c /Volumes/TRANSFER/eclipse-boot.bin --raw \
           --entry-point 2048 --lowest-virtual-address 0 -v "/Volumes/MacOS Stub"

4. Install FreeBSD

   Restart and pick MacOS Stub (hold the power button at start-up). The
   boot menu appears; press the number of "Install or recover Eclipse
   FreeBSD". It starts the live system, a desktop that runs from TRANSFER
   and changes nothing on the SSD. The first time, it adds this Mac's
   firmware to itself (a few seconds).

   The installer opens by itself. To add its optional apps (the
   eclipse-shell desktop, the Partitions app), join Wi-Fi from the
   panel's Wi-Fi menu first. It asks everything before it changes
   anything, offers only partitions that are safe to erase (the "FreeBSD"
   one), and asks again before it erases it. If graphics don't start, the
   live system says so and offers the text installer instead.

   Restart. The boot menu now lists the new install and starts it by
   default after five seconds.

The same menu entry is the way to repair an install: the live system has a
browser (Chromium, Super+B), a terminal (foot, Super+Q), and Partitions, a
partition manager.

Getting back to macOS: hold the power button at start-up and pick macOS.

More: https://github.com/bjthompson805/eclipse-freebsd (docs/install.md)

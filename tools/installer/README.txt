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


Supported macOS versions for MacOS Stub
---------------------------------------

The macOS in MacOS Stub decides the firmware Apple's boot starts before
FreeBSD (display, GPU, SSD and more), so it must be one of these. Each is
one that softwareupdate offers for this Mac:

  Version   Build
  27.2.1    26B131

Your main macOS can be any version; only the stub's version matters.


1. Make three partitions (in macOS, with Disk Utility)

   Use macOS's Disk Utility for these, not the Eclipse Partitions app of
   the live system: it does not make APFS partitions. Select the internal
   disk's container and use Partition to add three:

   - "MacOS Stub", APFS, 60 GB or so: a small macOS install that Apple's
     boot picks; its boot object becomes eclipse-boot.bin.
   - "FreeBSD", APFS, as large as you like: the installer erases it and
     installs FreeBSD there.
   - "TRANSFER", MS-DOS (FAT), 20 GB or more: macOS and FreeBSD both read
     it. The installer is started from here.

   Then install a supported macOS (see above) into "MacOS Stub" with
   Apple's installer. Not from Recovery: Recovery installs whichever
   version it offers, often one that is not supported yet. In Terminal
   (in your main macOS):

       softwareupdate --list-full-installers

   checks that the version and build are offered, and

       softwareupdate --fetch-full-installer --full-installer-version 27.2.1

   puts its "Install macOS" app in Applications. Open it and pick
   MacOS Stub as the disk. The Mac restarts into the stub to finish; set
   up a user there (an administrator, needed in step 3) and don't install
   updates in it, which would change its version.

2. Copy the files (in macOS)

   Copy the files of this download to TRANSFER, then in Terminal:

       sudo sh /Volumes/TRANSFER/fetch-firmware-macos-metal.sh

   It copies from MacOS Stub, not from the macOS you run it in, and stops
   if the stub's version is not a supported one. It mounts the stub's
   volumes read-only to read them, and asks before each of its three
   copies: firmware, macOS's system and the Metal compiler. It only reads
   macOS and only writes to TRANSFER: no partitions, installs or settings
   are changed. The firmware is all the installer needs (under a minute);
   --help lists the options, and --stub NAME names a stub with another name.

   Optional, for macOS games and 3D apps in FreeBSD: Apple's Metal
   compiler, which Xcode downloads in your main macOS. It must be the
   Xcode of the stub's macOS version (27.2, for 27.2.1). If it isn't
   installed, the script says how to install it; you can do that at any
   time and run the script again.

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
   eclipse-shell desktop, the Eclipse Partitions app), join Wi-Fi from the
   panel's Wi-Fi menu first. It asks everything before it changes
   anything, offers only partitions that are safe to erase (the "FreeBSD"
   one), and asks again before it erases it. If graphics don't start, the
   live system says so and offers the text installer instead.

   Restart. The boot menu now lists the new install and starts it by
   default after five seconds.

The same menu entry is the way to repair an install: the live system has a
browser (Chromium, Super+B), a terminal (foot, Super+Q), and Eclipse
Partitions, a partition manager (no APFS; make APFS partitions in Disk Utility).

Getting back to macOS: hold the power button at start-up and pick macOS.

More: https://github.com/bjthompson805/eclipse-freebsd (docs/install.md)

Apple touchpads: no thumb detection. Without touch size or pressure it is
by area only, which jails every touch that starts in the bottom 15% of a
clickpad until it moves fast, so slow fine motion there is lost (Apple M5
MTP trackpad, apple_mtp + hmt). macOS has no such zone.

--- src/evdev-mt-touchpad-thumb.c.orig	2026-12-02 16:19:18.635591000 -0800
+++ src/evdev-mt-touchpad-thumb.c	2026-12-02 16:19:19.312991000 -0800
@@ -375,6 +375,13 @@
 	if (!tp->buttons.is_clickpad)
 		return;

+	/* Apple touchpads: no thumb detection. Without touch size or
+	 * pressure it is by area only, which jails every touch that starts
+	 * in the bottom 15% until it moves fast, so slow fine motion there
+	 * is lost. macOS has no such zone. */
+	if (evdev_device_has_model_quirk(device, QUIRK_MODEL_APPLE_TOUCHPAD))
+		return;
+
 	/* if the touchpad is less than 50mm high, skip thumb detection.
 	 * it's too small to meaningfully interact with a thumb on the
 	 * touchpad */

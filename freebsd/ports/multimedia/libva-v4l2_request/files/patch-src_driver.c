--- src/driver.c.orig
+++ src/driver.c
@@ -323,6 +323,15 @@ const struct v4l2r_format_info *v4l2r_capture_format_info(struct v4l2r_context *
 static int devnode_from_devnum(uint32_t major, uint32_t minor, char *path,
 			       size_t path_size)
 {
+#ifdef __FreeBSD__
+	/* devfs knows it (there is no sysfs) */
+	const char *devnode = devname(makedev(major, minor), S_IFCHR);
+
+	if (!devnode || devnode[0] == '#' || devnode[0] == '?')
+		return -1;
+	snprintf(path, path_size, "/dev/%s", devnode);
+	return 0;
+#else
 	char sys_path[64], line[300];
 	FILE *file;
 	int ret = -1;
@@ -347,6 +356,7 @@ static int devnode_from_devnum(uint32_t major, uint32_t minor, char *path,
 
 	fclose(file);
 	return ret;
+#endif
 }
 
 /*

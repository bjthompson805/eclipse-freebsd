/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * /dev/avd_test (root's): one picture at a time through the video decoder,
 * for tools/avd's test.  Not an interface for programs: that is to be V4L2.
 */

#ifndef _ARM64_APPLE_AVD_AVD_TEST_IOCTL_H_
#define	_ARM64_APPLE_AVD_AVD_TEST_IOCTL_H_

#include <sys/types.h>
#include <sys/ioccom.h>

/*
 * The stream: its coded size (rounded up here: width to 64, height to 16)
 * and bit depth, 8 (pictures come as NV12) or 10 (P010), 4:2:0.  Once per
 * open.
 */
struct avd_test_setup {
	uint32_t	width, height;
	uint32_t	bit_depth;
	uint32_t	stride;		/* out: bytes a row */
	uint32_t	rows;		/* out: of luma; chroma follows them */
	uint32_t	pictures;	/* out: how many the stream has */
	uint64_t	picture_size;	/* out: a decoded picture's bytes */
};

/*
 * An HEVC picture decoded into picture number "picture".  The pointers are
 * to V4L2's stateless controls (struct v4l2_ctrl_hevc_*); a reference's
 * "timestamp" in the decode parameters is its picture number.
 */
struct avd_test_hevc {
	const void	*sps, *pps, *decode, *scaling;
	const void	*slices;	/* [num_slices] */
	const uint32_t	*entry_points;
	const void	*data;
	void		*out;		/* the picture, or NULL */
	uint32_t	num_slices, num_entry_points;
	uint32_t	data_size;
	uint32_t	picture;
	uint32_t	usec;		/* out: the decoder's time */
};

#define	AVD_TEST_SETUP	_IOWR('V', 200, struct avd_test_setup)
#define	AVD_TEST_HEVC	_IOWR('V', 201, struct avd_test_hevc)

#endif /* _ARM64_APPLE_AVD_AVD_TEST_IOCTL_H_ */

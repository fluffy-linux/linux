/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * kwcam: the camera of a unkernel instance, a V4L2 capture device
 * (drivers/media/platform/kwcam.c, driver "kwcam").
 *
 * Copyright (C) 2026 Pooya Parsa <pooya@pi0.io>
 *
 * Each frame the host writes into a buffer comes with the host's id of it
 * (128 random bits; zero for a black frame, when the host had none). A
 * consumer that the host also serves (the VA-API driver, kwva) can name
 * that frame to the host instead of sending its pixels: KWCAM_IOC_FRAME,
 * on the device, takes a dma-buf exported from one of its buffers
 * (VIDIOC_EXPBUF) and says which buffer it is, whether user space holds it
 * now (dequeued: then its pixels are the frame `id` names, as the host
 * wrote them), and whether the buffer is mapped writable anywhere (then a
 * program may have changed them). A read-only mapping of a kwcam buffer
 * (V4L2 mmap or the dma-buf's) cannot be made writable later (mprotect).
 */
#ifndef _UAPI_LINUX_KWCAM_H
#define _UAPI_LINUX_KWCAM_H

#include <linux/ioctl.h>
#include <linux/types.h>

/* struct kwcam_frame flags. */
#define KWCAM_FRAME_DEQUEUED	(1U << 0)	/* user space holds the buffer */
#define KWCAM_FRAME_WRITABLE	(1U << 1)	/* the buffer is (or was) mapped writable */

struct kwcam_frame {
	__s32 fd;		/* in: a dma-buf exported from a buffer of this device */
	__u32 index;		/* out: the buffer's index */
	__u32 flags;		/* out: KWCAM_FRAME_* */
	__u32 sequence;		/* out: the frame's sequence number (v4l2_buffer.sequence) */
	__u32 pixelformat;	/* out: the stream's format (V4L2_PIX_FMT_*), */
	__u32 width;		/*      size */
	__u32 height;
	__u32 bytesperline;	/*      and line pitch: the buffer's layout */
	__u32 bytesused;	/* out: bytes of the frame */
	__u32 reserved[3];
	__u8 id[16];		/* out: the host's id of the frame; all zero: none */
};

/* VIDIOC_PRIVATE + 0 ('V', BASE_VIDIOC_PRIVATE 192) */
#define KWCAM_IOC_FRAME		_IOWR('V', 192, struct kwcam_frame)

#endif /* _UAPI_LINUX_KWCAM_H */

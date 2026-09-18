// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * pipecam - V4L2 driver for the Look Kellyop "lem01camera" USB pipe camera
 *
 * Copyright (C) 2026 Christian Reiß
 *
 * The camera (USB ID 3456:4321) is not a UVC device.  Both of its interfaces
 * are vendor specific (class 0xff, subclass 0xf0) and it carries no UVC class
 * descriptors at all, so uvcvideo cannot bind it.  Interface 0 is an Apple
 * MFi "iAP Interface"; interface 1 announces the External Accessory protocol
 * "com.linkback.protocol" and carries the video stream.  This driver binds
 * interface 1 only and leaves the iAP interface alone.
 *
 * Wire format, established from captures of the live device:
 *
 *  - Interface 1 altsetting 1 exposes bulk IN endpoint 0x82.  Selecting that
 *    altsetting starts the stream; selecting altsetting 0, which has no IN
 *    endpoint, stops it.  There is no vendor start or stop command.
 *
 *  - The stream is a sequence of logical packets aligned at 512-byte offsets
 *    within each bulk transfer.  Every packet starts with a UVC-style
 *    payload header, whose flag bits are the UVC_STREAM_* values from
 *    <linux/usb/video.h>:
 *
 *        byte 0      bHeaderLength, always 12
 *        byte 1      bmHeaderInfo: FID, EOF, PTS, SCR, ERR, EOH
 *        byte 2..5   PTS
 *        byte 6..11  SCR
 *
 *    The device ends almost every logical packet with a short USB packet, so
 *    a transfer usually carries one packet and its payload varies widely;
 *    the 500 bytes that fill a 512-byte packet are the exception.  The frame
 *    ID toggles between frames and EOF marks the final packet of a frame.
 *    Stripping one header per transfer instead of one per packet yields a
 *    subtly sheared image.
 *
 *  - A complete frame is exactly 405000 payload bytes: 450x450 pixels, packed
 *    YUYV 4:2:2, 900 bytes per line.  The geometry was recovered by
 *    autocorrelation of the payload stream and confirmed visually against a
 *    colour target; the sensor emits full-range YCbCr, luma first.  A small
 *    share of frames arrive short or flagged in error and are dropped.
 *
 *  - The frame rate, roughly 20 to 27 fps, follows the sensor's automatic
 *    exposure and cannot be selected by the host, so no frame interval
 *    ioctls are offered.  Completed buffers carry their real capture time.
 *
 * Driver structure:
 *
 *    A pool of bulk URBs is allocated at probe time and kept for the lifetime
 *    of the device.  STREAMON selects the streaming altsetting and submits
 *    the pool; every completion walks its transfer packet by packet, appends
 *    the payload to the buffer being assembled and resubmits itself.
 *    STREAMOFF kills the pool and selects the idle altsetting.
 *
 * Locking:
 *
 *    pipecam.lock is the videobuf2 queue lock.  It serialises every ioctl
 *    and queue operation with suspend, USB reset and disconnect.
 *
 *    pipecam.qlock protects the stream state, the list of buffers queued by
 *    userspace and the frame assembly state.  It is taken from URB completion
 *    in interrupt context and nothing sleeps under it.
 */

#include <linux/container_of.h>
#include <linux/errno.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/lockdep.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/usb.h>
#include <linux/usb/video.h>
#include <linux/videodev2.h>

#include <media/v4l2-dev.h>
#include <media/v4l2-device.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-v4l2.h>
#include <media/videobuf2-vmalloc.h>

#define PIPECAM_DRIVER_NAME	"pipecam"
#define PIPECAM_CARD_NAME	"Look Kellyop lem01camera"

#define PIPECAM_USB_VID		0x3456
#define PIPECAM_USB_PID		0x4321

/* The video interface, the descriptor values it must carry and its roles. */
#define PIPECAM_IFNUM		1
#define PIPECAM_IF_SUBCLASS	0xf0
#define PIPECAM_IF_PROTOCOL	1
#define PIPECAM_ALT_IDLE	0
#define PIPECAM_ALT_STREAM	1
#define PIPECAM_EP_IN		0x82

/* The one and only frame geometry. */
#define PIPECAM_WIDTH		450U
#define PIPECAM_HEIGHT		450U
#define PIPECAM_BPL		(PIPECAM_WIDTH * 2)
#define PIPECAM_IMGSIZE		(PIPECAM_BPL * PIPECAM_HEIGHT)

/*
 * Transport: logical packets are aligned to the 512-byte high-speed bulk
 * packet size.  Every payload header the device emits is exactly 12 bytes:
 * the length and flag bytes followed by the PTS and SCR fields.  Any other
 * value is payload misread as a header, so it poisons the frame instead of
 * being taken as a length to skip.
 */
#define PIPECAM_PKT_SIZE	512
#define PIPECAM_HDR_LEN		12

/*
 * URB pool: each transfer spans PIPECAM_PKTS_PER_URB packets.  A short packet
 * ends a bulk transfer early and is handled as the final, shorter logical
 * packet.  An endpoint that fails PIPECAM_MAX_URB_ERRORS times in a row is
 * given up on.
 */
#define PIPECAM_NURBS		16
#define PIPECAM_PKTS_PER_URB	64
#define PIPECAM_URB_SIZE	(PIPECAM_PKT_SIZE * PIPECAM_PKTS_PER_URB)
#define PIPECAM_MAX_URB_ERRORS	256

/**
 * struct pipecam_buf - a videobuf2 buffer with its place in the queue list
 * @vb: the videobuf2 buffer
 * @list: entry in &pipecam.buf_list while waiting to be filled
 */
struct pipecam_buf {
	struct vb2_v4l2_buffer	vb;
	struct list_head	list;
};

/**
 * enum pipecam_stream_state - life cycle of the URB pool
 * @PIPECAM_STOPPED: no URB is in flight
 * @PIPECAM_STARTING: start_streaming() is submitting the pool; completions
 *	resubmit their URB but deliver no data yet, so that a failure during
 *	submission is reported as a failed STREAMON rather than as a broken
 *	stream
 * @PIPECAM_RUNNING: completions assemble frames and resubmit
 * @PIPECAM_STOPPING: the pool is being killed; completions do nothing
 * @PIPECAM_FAILED: the endpoint or the device failed; completions do nothing
 *	and the queue stays in error until STREAMOFF
 *
 * Protected by &pipecam.qlock.  Every transition except the one into
 * %PIPECAM_FAILED is made by the queue operations under &pipecam.lock.
 * %PIPECAM_FAILED is entered from URB completion, which holds only
 * &pipecam.qlock, and from suspend, reset and disconnect.
 */
enum pipecam_stream_state {
	PIPECAM_STOPPED,
	PIPECAM_STARTING,
	PIPECAM_RUNNING,
	PIPECAM_STOPPING,
	PIPECAM_FAILED,
};

/**
 * struct pipecam - per-device state
 * @v4l2_dev: V4L2 parent device; its release callback frees this structure
 * @vdev: the registered video node
 * @queue: videobuf2 capture queue
 * @lock: queue lock; serialises ioctls, queue operations, PM, reset and
 *	disconnect
 * @qlock: protects @urb_errors, @stream_state, @buf_list and the frame
 *	assembly state from @cur on; taken from URB completion, so nothing
 *	sleeps under it
 * @udev: USB device, referenced for the lifetime of this structure
 * @intf: bound interface, referenced because completions log through it
 * @present: cleared by disconnect() so that no further USB request is made;
 *	accessed under @lock
 * @pipe: receive pipe of the bulk IN endpoint
 * @urb: transfer pool, allocated at probe time and kept until release
 * @urb_errors: consecutive failed transfers; reset by every good completion
 * @stream_state: see &enum pipecam_stream_state
 * @buf_list: buffers queued by userspace and not yet claimed for a frame
 * @cur: buffer receiving the frame being assembled, or NULL if none was
 *	available when the frame started
 * @cur_vaddr: kernel mapping of @cur
 * @frame_bytes: payload bytes seen since the last frame boundary, stored or
 *	not; doubles as the write offset into @cur
 * @frame_bad: the frame being assembled is corrupt and must not be delivered
 * @frame_synced: a frame boundary has been seen since STREAMON
 * @fid_valid: @cur_fid holds the frame ID of the previous packet
 * @cur_fid: frame ID of the previous packet; a change is a frame boundary
 * @sequence: sequence number of the next frame boundary
 */
struct pipecam {
	struct v4l2_device	v4l2_dev;
	struct video_device	vdev;
	struct vb2_queue	queue;
	struct mutex		lock;	/* queue lock, see above */
	spinlock_t		qlock;	/* stream and frame state */

	struct usb_device	*udev;
	struct usb_interface	*intf;
	bool			present;
	unsigned int		pipe;
	struct urb		*urb[PIPECAM_NURBS];

	unsigned int		urb_errors;
	enum pipecam_stream_state stream_state;
	struct list_head	buf_list;

	struct pipecam_buf	*cur;
	void			*cur_vaddr;
	unsigned int		frame_bytes;
	bool			frame_bad;
	bool			frame_synced;
	bool			fid_valid;
	u8			cur_fid;
	u32			sequence;
};

static inline struct pipecam_buf *to_pipecam_buf(struct vb2_v4l2_buffer *vbuf)
{
	return container_of(vbuf, struct pipecam_buf, vb);
}

/* -------------------------------------------------------------------------
 * Frame assembly
 */

/*
 * Take the oldest queued buffer for the frame that is starting.  Returns
 * false if userspace has not supplied one; the frame is then counted but
 * dropped.
 */
static bool pipecam_claim_buffer(struct pipecam *dev)
{
	struct pipecam_buf *buf;

	lockdep_assert_held(&dev->qlock);

	while (!list_empty(&dev->buf_list)) {
		buf = list_first_entry(&dev->buf_list, struct pipecam_buf,
				       list);
		list_del(&buf->list);

		dev->cur_vaddr = vb2_plane_vaddr(&buf->vb.vb2_buf, 0);
		if (dev->cur_vaddr) {
			dev->cur = buf;
			return true;
		}
		vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_ERROR);
	}
	return false;
}

/*
 * Append the payload of one packet to the frame being assembled.  A buffer
 * is claimed only when a frame starts: one that becomes available in the
 * middle of a frame waits for the next one instead of receiving a torn
 * image.  Payload beyond the frame size marks the frame as bad and is
 * discarded.
 */
static void pipecam_append(struct pipecam *dev, const u8 *data,
			   unsigned int len)
{
	lockdep_assert_held(&dev->qlock);

	if (!len || dev->frame_bad)
		return;

	if (len > PIPECAM_IMGSIZE - dev->frame_bytes) {
		dev->frame_bad = true;
		return;
	}

	if (!dev->frame_bytes && !dev->cur)
		pipecam_claim_buffer(dev);

	if (dev->cur)
		memcpy(dev->cur_vaddr + dev->frame_bytes, data, len);
	dev->frame_bytes += len;
}

/*
 * Handle a frame boundary.  Only frames of exactly the expected size are
 * delivered; a short or corrupt frame leaves its buffer in place for the
 * next one.  Every boundary after the first consumes a sequence number,
 * including frames dropped for lack of a buffer or because the payload was
 * malformed, so that gaps in v4l2_buffer.sequence are meaningful to
 * userspace.
 */
static void pipecam_frame_end(struct pipecam *dev)
{
	struct pipecam_buf *buf = dev->cur;
	bool complete = !dev->frame_bad && dev->frame_bytes == PIPECAM_IMGSIZE;
	bool synced = dev->frame_synced;
	u32 sequence;

	lockdep_assert_held(&dev->qlock);

	/*
	 * A boundary with nothing since the previous one, such as a repeated
	 * EOF or a header-only trailer, is not a frame.
	 */
	if (!dev->frame_bytes && !dev->frame_bad)
		return;

	dev->frame_bytes = 0;
	dev->frame_bad = false;
	dev->frame_synced = true;

	/*
	 * The first boundary after STREAMON usually ends a frame that began
	 * before the URBs were submitted.  Synchronise on it, but do not
	 * report that unavoidable partial frame as a drop.
	 */
	if (!synced && !complete)
		return;

	sequence = dev->sequence++;
	if (!buf || !complete)
		return;

	buf->vb.vb2_buf.timestamp = ktime_get_ns();
	buf->vb.sequence = sequence;
	buf->vb.field = V4L2_FIELD_NONE;
	vb2_set_plane_payload(&buf->vb.vb2_buf, 0, PIPECAM_IMGSIZE);
	vb2_buffer_done(&buf->vb.vb2_buf, VB2_BUF_STATE_DONE);

	dev->cur = NULL;
	dev->cur_vaddr = NULL;
}

/*
 * Walk one completed transfer.  Each logical packet at a 512-byte offset
 * carries its own payload header; a header that does not fit its packet
 * poisons the frame rather than triggering a blind resynchronisation.
 */
static void pipecam_process(struct pipecam *dev, const u8 *data,
			    unsigned int len)
{
	unsigned long flags;
	unsigned int off;

	spin_lock_irqsave(&dev->qlock, flags);
	if (dev->stream_state != PIPECAM_RUNNING)
		goto unlock;

	for (off = 0; off < len; off += PIPECAM_PKT_SIZE) {
		const u8 *pkt = data + off;
		unsigned int plen = min(PIPECAM_PKT_SIZE, len - off);
		u8 hlen, info;

		if (plen < PIPECAM_HDR_LEN) {
			dev->frame_bad = true;
			break;
		}

		hlen = pkt[0];
		info = pkt[1];
		if (hlen != PIPECAM_HDR_LEN) {
			dev->frame_bad = true;
			continue;
		}

		if (dev->fid_valid && (info & UVC_STREAM_FID) != dev->cur_fid)
			pipecam_frame_end(dev);
		dev->cur_fid = info & UVC_STREAM_FID;
		dev->fid_valid = true;

		if (info & UVC_STREAM_ERR)
			dev->frame_bad = true;
		else
			pipecam_append(dev, pkt + hlen, plen - hlen);

		if (info & UVC_STREAM_EOF) {
			pipecam_frame_end(dev);
			dev->fid_valid = false;
		}
	}

unlock:
	spin_unlock_irqrestore(&dev->qlock, flags);
}

/* -------------------------------------------------------------------------
 * URB pool
 */

static bool pipecam_stream_active(const struct pipecam *dev)
{
	lockdep_assert_held(&dev->qlock);

	return dev->stream_state == PIPECAM_STARTING ||
	       dev->stream_state == PIPECAM_RUNNING;
}

/*
 * Abort an active stream.  Once the stream is running, userspace is told
 * through the queue error flag: DQBUF and read() return -EIO until it issues
 * STREAMOFF.  Before that, STREAMON itself fails.  Returns true if this call
 * is the one that failed the stream.
 *
 * Called from URB completion and, under dev->lock, from suspend, reset and
 * disconnect; it must not sleep.
 */
static bool pipecam_fail_stream(struct pipecam *dev)
{
	unsigned long flags;
	bool first, notify;

	spin_lock_irqsave(&dev->qlock, flags);
	first = pipecam_stream_active(dev);
	notify = dev->stream_state == PIPECAM_RUNNING;
	if (first)
		dev->stream_state = PIPECAM_FAILED;
	spin_unlock_irqrestore(&dev->qlock, flags);

	if (notify)
		vb2_queue_error(&dev->queue);
	return first;
}

/*
 * Account for a transfer that completed with an error and decide whether to
 * resubmit it.  A stalled endpoint needs usb_clear_halt(), which may sleep
 * and so cannot be done here, and an endpoint that only produces errors
 * must not be resubmitted forever.  Both fail the stream: userspace sees
 * -EIO and the next STREAMON clears the halt.
 */
static bool pipecam_urb_error(struct pipecam *dev, int status)
{
	unsigned long flags;
	bool active, fail, notify;

	spin_lock_irqsave(&dev->qlock, flags);
	active = pipecam_stream_active(dev);
	fail = active && (status == -EPIPE ||
			  ++dev->urb_errors >= PIPECAM_MAX_URB_ERRORS);
	notify = fail && dev->stream_state == PIPECAM_RUNNING;
	if (active)
		dev->frame_bad = true;	/* this transfer's payload is lost */
	if (fail)
		dev->stream_state = PIPECAM_FAILED;
	spin_unlock_irqrestore(&dev->qlock, flags);

	if (!active)
		return false;

	if (!fail) {
		dev_dbg(&dev->intf->dev, "URB status %d\n", status);
		return true;
	}

	dev_err(&dev->intf->dev,
		"endpoint failing (status %d), stopping stream; restart capture to recover\n",
		status);
	if (notify)
		vb2_queue_error(&dev->queue);
	return false;
}

/*
 * Completion handler for every URB in the pool, in interrupt context.  A
 * clean transfer is walked by pipecam_process(); an unlinked one belongs to
 * a pool that is being killed and must not be touched again; any other
 * status is judged by pipecam_urb_error().  Everything else ends in
 * resubmission, which is what keeps the pool circulating.  The state is
 * checked again right before that, because STREAMOFF or disconnect may have
 * begun killing the pool on another CPU in the meantime.
 */
static void pipecam_urb_complete(struct urb *urb)
{
	struct pipecam *dev = urb->context;
	unsigned long flags;
	bool active;
	int ret;

	switch (urb->status) {
	case 0:
		spin_lock_irqsave(&dev->qlock, flags);
		active = pipecam_stream_active(dev);
		if (active)
			dev->urb_errors = 0;
		spin_unlock_irqrestore(&dev->qlock, flags);
		if (!active)
			return;
		if (urb->actual_length)
			pipecam_process(dev, urb->transfer_buffer,
					urb->actual_length);
		break;
	case -ENOENT:
	case -ECONNRESET:
	case -ESHUTDOWN:
		return;			/* unlinked: the pool is being killed */
	default:
		if (!pipecam_urb_error(dev, urb->status))
			return;
		break;
	}

	spin_lock_irqsave(&dev->qlock, flags);
	active = pipecam_stream_active(dev);
	spin_unlock_irqrestore(&dev->qlock, flags);
	if (!active)
		return;

	/* -EPERM, -ENODEV, -ESHUTDOWN and -ENOENT are teardown races. */
	ret = usb_submit_urb(urb, GFP_ATOMIC);
	if (ret && ret != -EPERM && ret != -ENODEV && ret != -ESHUTDOWN &&
	    ret != -ENOENT && pipecam_fail_stream(dev))
		dev_err(&dev->intf->dev,
			"URB resubmit failed: %d, stopping stream\n", ret);
}

/* Release the pool built by pipecam_alloc_urbs(); safe on a partial pool. */
static void pipecam_free_urbs(struct pipecam *dev)
{
	unsigned int i;

	for (i = 0; i < PIPECAM_NURBS; i++) {
		if (!dev->urb[i])
			continue;
		kfree(dev->urb[i]->transfer_buffer);
		usb_free_urb(dev->urb[i]);
		dev->urb[i] = NULL;
	}
}

/* Unlink every URB in the pool; sleeps until each completion has returned. */
static void pipecam_kill_urbs(struct pipecam *dev)
{
	unsigned int i;

	for (i = 0; i < PIPECAM_NURBS; i++)
		usb_kill_urb(dev->urb[i]);
}

/*
 * Build the pool once, at probe time.  STREAMON submits the same URBs that
 * STREAMOFF killed, so nothing here has to be repeated per stream.
 */
static int pipecam_alloc_urbs(struct pipecam *dev)
{
	unsigned int i;

	for (i = 0; i < PIPECAM_NURBS; i++) {
		struct urb *urb;
		void *buf;

		urb = usb_alloc_urb(0, GFP_KERNEL);
		if (!urb)
			goto err_free;
		dev->urb[i] = urb;

		buf = kmalloc(PIPECAM_URB_SIZE, GFP_KERNEL);
		if (!buf)
			goto err_free;

		usb_fill_bulk_urb(urb, dev->udev, dev->pipe, buf,
				  PIPECAM_URB_SIZE, pipecam_urb_complete, dev);
	}
	return 0;

err_free:
	pipecam_free_urbs(dev);
	return -ENOMEM;
}

/* -------------------------------------------------------------------------
 * videobuf2
 */

static int pipecam_queue_setup(struct vb2_queue *q, unsigned int *nbuffers,
			       unsigned int *nplanes, unsigned int sizes[],
			       struct device *alloc_devs[])
{
	if (*nplanes) {
		if (*nplanes != 1 || sizes[0] < PIPECAM_IMGSIZE)
			return -EINVAL;
		return 0;
	}

	*nplanes = 1;
	sizes[0] = PIPECAM_IMGSIZE;
	return 0;
}

/* USERPTR and DMABUF buffers are sized by userspace, so check every one. */
static int pipecam_buf_prepare(struct vb2_buffer *vb)
{
	if (vb2_plane_size(vb, 0) < PIPECAM_IMGSIZE)
		return -EINVAL;

	return 0;
}

static void pipecam_buf_queue(struct vb2_buffer *vb)
{
	struct pipecam *dev = vb2_get_drv_priv(vb->vb2_queue);
	struct pipecam_buf *buf = to_pipecam_buf(to_vb2_v4l2_buffer(vb));
	unsigned long flags;

	spin_lock_irqsave(&dev->qlock, flags);
	list_add_tail(&buf->list, &dev->buf_list);
	spin_unlock_irqrestore(&dev->qlock, flags);
}

/* Hand every buffer the driver holds back to videobuf2 in the given state. */
static void pipecam_return_buffers(struct pipecam *dev,
				   enum vb2_buffer_state state)
{
	struct pipecam_buf *buf, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&dev->qlock, flags);
	if (dev->cur) {
		vb2_buffer_done(&dev->cur->vb.vb2_buf, state);
		dev->cur = NULL;
		dev->cur_vaddr = NULL;
	}
	list_for_each_entry_safe(buf, tmp, &dev->buf_list, list) {
		list_del(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
	spin_unlock_irqrestore(&dev->qlock, flags);
}

/*
 * Select the idle altsetting, which has no IN endpoint and so stops the
 * device.  A device that is being unplugged fails with -ENODEV or
 * -ESHUTDOWN, which is not worth a warning.
 */
static void pipecam_set_idle(struct pipecam *dev)
{
	int ret;

	ret = usb_set_interface(dev->udev, PIPECAM_IFNUM, PIPECAM_ALT_IDLE);
	if (ret && ret != -ENODEV && ret != -ESHUTDOWN)
		dev_warn(&dev->intf->dev,
			 "failed to select idle altsetting: %d\n", ret);
}

static void pipecam_set_stream_state(struct pipecam *dev,
				     enum pipecam_stream_state state)
{
	unsigned long flags;

	spin_lock_irqsave(&dev->qlock, flags);
	dev->stream_state = state;
	spin_unlock_irqrestore(&dev->qlock, flags);
}

/*
 * Submit the whole pool and only then report success, so that a failure
 * during startup becomes a failed STREAMON rather than a stream that never
 * delivers.  The state stays %PIPECAM_STARTING until the last URB is in:
 * completions that run meanwhile resubmit but discard their data, and one
 * of them may already have failed the stream, which is why the state is
 * rechecked after every submission.
 */
static int pipecam_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct pipecam *dev = vb2_get_drv_priv(q);
	unsigned long flags;
	unsigned int i, submitted = 0;
	int ret;

	if (!dev->present) {
		pipecam_return_buffers(dev, VB2_BUF_STATE_QUEUED);
		return -ENODEV;
	}

	spin_lock_irqsave(&dev->qlock, flags);
	dev->cur = NULL;
	dev->cur_vaddr = NULL;
	dev->frame_bytes = 0;
	dev->frame_bad = false;
	dev->frame_synced = false;
	dev->fid_valid = false;
	dev->sequence = 0;
	dev->urb_errors = 0;
	dev->stream_state = PIPECAM_STARTING;
	spin_unlock_irqrestore(&dev->qlock, flags);

	/* Selecting the streaming altsetting is what starts the data flow. */
	ret = usb_set_interface(dev->udev, PIPECAM_IFNUM, PIPECAM_ALT_STREAM);
	if (ret) {
		dev_err(&dev->intf->dev, "set_interface(alt %d) failed: %d\n",
			PIPECAM_ALT_STREAM, ret);
		goto err_stopped;
	}

	/*
	 * A previous -EPIPE leaves the endpoint halted.  Clearing it here is
	 * what makes the documented STREAMOFF/STREAMON recovery deterministic.
	 */
	ret = usb_clear_halt(dev->udev, dev->pipe);
	if (ret)
		dev_warn(&dev->intf->dev, "clear_halt failed: %d, continuing\n",
			 ret);

	for (i = 0; i < PIPECAM_NURBS; i++) {
		ret = usb_submit_urb(dev->urb[i], GFP_KERNEL);
		if (ret) {
			dev_err(&dev->intf->dev, "URB %u submit failed: %d\n",
				i, ret);
			goto err_kill;
		}
		submitted++;

		/* A completion may already have failed the stream. */
		spin_lock_irqsave(&dev->qlock, flags);
		if (dev->stream_state == PIPECAM_FAILED)
			ret = -EIO;
		spin_unlock_irqrestore(&dev->qlock, flags);
		if (ret)
			goto err_kill;
	}

	spin_lock_irqsave(&dev->qlock, flags);
	if (dev->stream_state == PIPECAM_STARTING)
		dev->stream_state = PIPECAM_RUNNING;
	else
		ret = -EIO;
	spin_unlock_irqrestore(&dev->qlock, flags);
	if (!ret)
		return 0;

err_kill:
	pipecam_set_stream_state(dev, PIPECAM_STOPPING);
	for (i = 0; i < submitted; i++)
		usb_kill_urb(dev->urb[i]);
	pipecam_set_idle(dev);
err_stopped:
	pipecam_set_stream_state(dev, PIPECAM_STOPPED);
	pipecam_return_buffers(dev, VB2_BUF_STATE_QUEUED);
	return ret;
}

static void pipecam_stop_streaming(struct vb2_queue *q)
{
	struct pipecam *dev = vb2_get_drv_priv(q);

	pipecam_set_stream_state(dev, PIPECAM_STOPPING);
	pipecam_kill_urbs(dev);

	/*
	 * Skip the request when tearing down from disconnect: the device is
	 * gone, or usbcore reclaims the interface right after unbind anyway.
	 */
	if (dev->present)
		pipecam_set_idle(dev);

	pipecam_return_buffers(dev, VB2_BUF_STATE_ERROR);
	pipecam_set_stream_state(dev, PIPECAM_STOPPED);
}

static const struct vb2_ops pipecam_vb2_ops = {
	.queue_setup		= pipecam_queue_setup,
	.buf_prepare		= pipecam_buf_prepare,
	.buf_queue		= pipecam_buf_queue,
	.start_streaming	= pipecam_start_streaming,
	.stop_streaming		= pipecam_stop_streaming,
};

/* -------------------------------------------------------------------------
 * V4L2 ioctls
 */

static int pipecam_querycap(struct file *file, void *priv,
			    struct v4l2_capability *cap)
{
	struct pipecam *dev = video_drvdata(file);

	strscpy(cap->driver, PIPECAM_DRIVER_NAME);
	strscpy(cap->card, PIPECAM_CARD_NAME);
	usb_make_path(dev->udev, cap->bus_info, sizeof(cap->bus_info));
	return 0;
}

static int pipecam_enum_fmt(struct file *file, void *priv,
			    struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;

	f->pixelformat = V4L2_PIX_FMT_YUYV;
	return 0;
}

/*
 * Every field is written: a TRY_FMT or S_FMT reply would otherwise echo
 * caller-supplied values back, and V4L2_PIX_FMT_FLAG_SET_CSC in particular
 * is not supported.
 */
static void pipecam_fill_fmt(struct v4l2_format *f)
{
	struct v4l2_pix_format *p = &f->fmt.pix;

	p->width	= PIPECAM_WIDTH;
	p->height	= PIPECAM_HEIGHT;
	p->pixelformat	= V4L2_PIX_FMT_YUYV;
	p->field	= V4L2_FIELD_NONE;
	p->bytesperline	= PIPECAM_BPL;
	p->sizeimage	= PIPECAM_IMGSIZE;
	p->colorspace	= V4L2_COLORSPACE_SRGB;
	p->ycbcr_enc	= V4L2_YCBCR_ENC_601;
	/* Measured luma spans 6..254: the sensor does not clip to 16..235. */
	p->quantization	= V4L2_QUANTIZATION_FULL_RANGE;
	p->xfer_func	= V4L2_XFER_FUNC_SRGB;
	p->flags	= 0;
}

static int pipecam_g_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	pipecam_fill_fmt(f);
	return 0;
}

/* The device has exactly one mode, so TRY_FMT simply reports it. */
static int pipecam_try_fmt(struct file *file, void *priv,
			   struct v4l2_format *f)
{
	pipecam_fill_fmt(f);
	return 0;
}

static int pipecam_s_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct pipecam *dev = video_drvdata(file);

	if (vb2_is_busy(&dev->queue))
		return -EBUSY;

	pipecam_fill_fmt(f);
	return 0;
}

static int pipecam_enum_framesizes(struct file *file, void *priv,
				   struct v4l2_frmsizeenum *fsize)
{
	if (fsize->index || fsize->pixel_format != V4L2_PIX_FMT_YUYV)
		return -EINVAL;

	fsize->type = V4L2_FRMSIZE_TYPE_DISCRETE;
	fsize->discrete.width = PIPECAM_WIDTH;
	fsize->discrete.height = PIPECAM_HEIGHT;
	return 0;
}

static int pipecam_enum_input(struct file *file, void *priv,
			      struct v4l2_input *inp)
{
	if (inp->index)
		return -EINVAL;

	inp->type = V4L2_INPUT_TYPE_CAMERA;
	strscpy(inp->name, "Pipe Camera");
	return 0;
}

static int pipecam_g_input(struct file *file, void *priv, unsigned int *i)
{
	*i = 0;
	return 0;
}

static int pipecam_s_input(struct file *file, void *priv, unsigned int i)
{
	return i ? -EINVAL : 0;
}

static const struct v4l2_ioctl_ops pipecam_ioctl_ops = {
	.vidioc_querycap		= pipecam_querycap,
	.vidioc_enum_fmt_vid_cap	= pipecam_enum_fmt,
	.vidioc_g_fmt_vid_cap		= pipecam_g_fmt,
	.vidioc_s_fmt_vid_cap		= pipecam_s_fmt,
	.vidioc_try_fmt_vid_cap		= pipecam_try_fmt,
	.vidioc_enum_framesizes		= pipecam_enum_framesizes,
	.vidioc_enum_input		= pipecam_enum_input,
	.vidioc_g_input			= pipecam_g_input,
	.vidioc_s_input			= pipecam_s_input,

	.vidioc_reqbufs			= vb2_ioctl_reqbufs,
	.vidioc_create_bufs		= vb2_ioctl_create_bufs,
	.vidioc_prepare_buf		= vb2_ioctl_prepare_buf,
	.vidioc_querybuf		= vb2_ioctl_querybuf,
	.vidioc_qbuf			= vb2_ioctl_qbuf,
	.vidioc_dqbuf			= vb2_ioctl_dqbuf,
	.vidioc_expbuf			= vb2_ioctl_expbuf,
	.vidioc_streamon		= vb2_ioctl_streamon,
	.vidioc_streamoff		= vb2_ioctl_streamoff,
};

static const struct v4l2_file_operations pipecam_fops = {
	.owner		= THIS_MODULE,
	.open		= v4l2_fh_open,
	.release	= vb2_fop_release,
	.read		= vb2_fop_read,
	.poll		= vb2_fop_poll,
	.mmap		= vb2_fop_mmap,
	.unlocked_ioctl	= video_ioctl2,
};

/* -------------------------------------------------------------------------
 * USB probe, power management and disconnect
 */

/*
 * Runs when the last reference to the V4L2 device is dropped, which is at
 * disconnect or, if file handles were still open then, at the last close.
 * The URB pool is idle by then: disconnect stops the stream before it
 * returns and a failed probe never submitted anything.
 */
static void pipecam_release(struct v4l2_device *v4l2_dev)
{
	struct pipecam *dev = container_of(v4l2_dev, struct pipecam, v4l2_dev);

	pipecam_free_urbs(dev);
	v4l2_device_unregister(&dev->v4l2_dev);
	usb_put_intf(dev->intf);
	usb_put_dev(dev->udev);
	mutex_destroy(&dev->lock);
	kfree(dev);
}

static bool pipecam_altsetting_ok(const struct usb_host_interface *alt)
{
	const struct usb_interface_descriptor *d = &alt->desc;

	return d->bInterfaceNumber == PIPECAM_IFNUM &&
	       d->bInterfaceClass == USB_CLASS_VENDOR_SPEC &&
	       d->bInterfaceSubClass == PIPECAM_IF_SUBCLASS &&
	       d->bInterfaceProtocol == PIPECAM_IF_PROTOCOL;
}

/*
 * The vendor ID is not USB-IF assigned, so a match on the ID alone proves
 * little.  Insist on the exact interface layout this driver was written
 * against before touching the device: the idle altsetting must really stop
 * input, and the stream must come from the expected high-speed bulk
 * endpoint rather than from whichever bulk IN endpoint comes first.
 */
static int pipecam_check_interface(struct usb_interface *intf)
{
	const struct usb_host_interface *idle, *stream;
	const struct usb_endpoint_descriptor *ep = NULL;
	unsigned int i;

	idle = usb_altnum_to_altsetting(intf, PIPECAM_ALT_IDLE);
	stream = usb_altnum_to_altsetting(intf, PIPECAM_ALT_STREAM);
	if (!idle || !stream ||
	    !pipecam_altsetting_ok(idle) || !pipecam_altsetting_ok(stream))
		goto unsupported;

	for (i = 0; i < idle->desc.bNumEndpoints; i++)
		if (usb_endpoint_dir_in(&idle->endpoint[i].desc))
			goto unsupported;

	for (i = 0; i < stream->desc.bNumEndpoints; i++)
		if (stream->endpoint[i].desc.bEndpointAddress == PIPECAM_EP_IN)
			ep = &stream->endpoint[i].desc;
	if (!ep || !usb_endpoint_is_bulk_in(ep))
		goto unsupported;

	if (usb_endpoint_maxp(ep) != PIPECAM_PKT_SIZE) {
		dev_err(&intf->dev,
			"endpoint packet size %d, need %d: not a high-speed link?\n",
			usb_endpoint_maxp(ep), PIPECAM_PKT_SIZE);
		return -ENODEV;
	}
	return 0;

unsupported:
	dev_err(&intf->dev, "unsupported interface layout\n");
	return -ENODEV;
}

/*
 * Bring the device up in the order that teardown relies on.  Until
 * v4l2_device_register() has succeeded nothing owns @dev and err_free
 * releases it by hand; from then on the release callback is armed and a
 * failure simply drops the last reference, which runs pipecam_release().
 */
static int pipecam_probe(struct usb_interface *intf,
			 const struct usb_device_id *id)
{
	struct usb_device *udev = interface_to_usbdev(intf);
	struct pipecam *dev;
	struct vb2_queue *q;
	int ret;

	ret = pipecam_check_interface(intf);
	if (ret)
		return ret;

	dev = kzalloc_obj(*dev);
	if (!dev)
		return -ENOMEM;

	dev->udev = usb_get_dev(udev);
	dev->intf = usb_get_intf(intf);
	dev->present = true;
	dev->pipe = usb_rcvbulkpipe(udev,
				    PIPECAM_EP_IN & USB_ENDPOINT_NUMBER_MASK);
	mutex_init(&dev->lock);
	spin_lock_init(&dev->qlock);
	INIT_LIST_HEAD(&dev->buf_list);

	/* Start from the idle altsetting whatever state the device is in. */
	ret = usb_set_interface(udev, PIPECAM_IFNUM, PIPECAM_ALT_IDLE);
	if (ret) {
		dev_err(&intf->dev, "set_interface(alt %d) failed: %d\n",
			PIPECAM_ALT_IDLE, ret);
		goto err_free;
	}

	dev->v4l2_dev.release = pipecam_release;
	ret = v4l2_device_register(&intf->dev, &dev->v4l2_dev);
	if (ret) {
		dev_err(&intf->dev, "v4l2_device_register failed: %d\n", ret);
		goto err_free;
	}

	q = &dev->queue;
	q->type			= V4L2_BUF_TYPE_VIDEO_CAPTURE;
	q->io_modes		= VB2_MMAP | VB2_USERPTR | VB2_DMABUF |
				  VB2_READ;
	q->dev			= &intf->dev;
	q->drv_priv		= dev;
	q->buf_struct_size	= sizeof(struct pipecam_buf);
	q->ops			= &pipecam_vb2_ops;
	q->mem_ops		= &vb2_vmalloc_memops;
	q->timestamp_flags	= V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	/* One buffer being filled while userspace holds another. */
	q->min_queued_buffers	= 2;
	q->lock			= &dev->lock;
	ret = vb2_queue_init(q);
	if (ret) {
		dev_err(&intf->dev, "vb2_queue_init failed: %d\n", ret);
		goto err_put;
	}

	/*
	 * The pool lives as long as the device.  STREAMOFF only kills the
	 * URBs, so a later capture cannot fail because memory has become too
	 * fragmented to rebuild it.
	 */
	ret = pipecam_alloc_urbs(dev);
	if (ret)
		goto err_put;

	strscpy(dev->vdev.name, PIPECAM_CARD_NAME);
	dev->vdev.v4l2_dev	= &dev->v4l2_dev;
	dev->vdev.fops		= &pipecam_fops;
	dev->vdev.ioctl_ops	= &pipecam_ioctl_ops;
	dev->vdev.release	= video_device_release_empty;
	dev->vdev.queue		= q;
	dev->vdev.lock		= &dev->lock;
	dev->vdev.device_caps	= V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING |
				  V4L2_CAP_READWRITE;
	video_set_drvdata(&dev->vdev, dev);

	ret = video_register_device(&dev->vdev, VFL_TYPE_VIDEO, -1);
	if (ret) {
		dev_err(&intf->dev, "video_register_device failed: %d\n", ret);
		goto err_put;
	}

	usb_set_intfdata(intf, dev);
	dev_info(&intf->dev, "%s registered as %s (%ux%u YUYV)\n",
		 PIPECAM_CARD_NAME, video_device_node_name(&dev->vdev),
		 PIPECAM_WIDTH, PIPECAM_HEIGHT);
	return 0;

err_put:
	/* The release callback is armed: this frees dev. */
	v4l2_device_put(&dev->v4l2_dev);
	return ret;
err_free:
	usb_put_intf(dev->intf);
	usb_put_dev(dev->udev);
	mutex_destroy(&dev->lock);
	kfree(dev);
	return ret;
}

/*
 * System sleep, USB reset and disconnect all interrupt an active capture.
 * The stream is failed rather than resumed: the node and any open file
 * handles survive, userspace sees -EIO and recovers with STREAMOFF and
 * STREAMON, and STREAMOFF is also what restores the idle altsetting.
 * Nothing here talks to the device, which keeps this safe both on a device
 * that is being removed and inside a system sleep transition.
 */
static void pipecam_interrupt_capture(struct pipecam *dev)
{
	pipecam_fail_stream(dev);
	pipecam_kill_urbs(dev);
}

static int pipecam_suspend(struct usb_interface *intf, pm_message_t message)
{
	struct pipecam *dev = usb_get_intfdata(intf);

	mutex_lock(&dev->lock);
	pipecam_interrupt_capture(dev);
	mutex_unlock(&dev->lock);
	return 0;
}

/*
 * Also the reset_resume handler: the interface is back at the altsetting
 * it had before the sleep either way, and an interrupted capture stays
 * failed until userspace restarts it, so there is nothing to restore.
 */
static int pipecam_resume(struct usb_interface *intf)
{
	return 0;
}

/* Holds the queue lock until post_reset() so that no URB is submitted. */
static int pipecam_pre_reset(struct usb_interface *intf)
{
	struct pipecam *dev = usb_get_intfdata(intf);

	mutex_lock(&dev->lock);
	pipecam_interrupt_capture(dev);
	return 0;
}

/*
 * usbcore reselects the altsetting that was current before the reset, so
 * a device that was streaming streams again into a dead pool; stop it.
 * The result is deliberately not returned: a non-zero value would make
 * usbcore unbind and rebind the interface, destroying the video node.
 */
static int pipecam_post_reset(struct usb_interface *intf)
{
	struct pipecam *dev = usb_get_intfdata(intf);

	if (dev->present)
		pipecam_set_idle(dev);
	mutex_unlock(&dev->lock);
	return 0;
}

/*
 * Fail the stream and unregister the node before releasing anything: once
 * @present is false and the node is gone, no ioctl reaches the device and
 * no URB can be submitted for it.
 */
static void pipecam_disconnect(struct usb_interface *intf)
{
	struct pipecam *dev = usb_get_intfdata(intf);

	usb_set_intfdata(intf, NULL);

	mutex_lock(&dev->lock);
	dev->present = false;
	pipecam_fail_stream(dev);
	vb2_queue_error(&dev->queue);
	mutex_unlock(&dev->lock);

	/*
	 * Stop streaming now rather than at the last close: no URB may
	 * complete after disconnect returns and usbcore reclaims the
	 * endpoints.
	 */
	vb2_video_unregister_device(&dev->vdev);
	v4l2_device_disconnect(&dev->v4l2_dev);

	/*
	 * Open file handles still reach dev->queue and dev->lock after this
	 * returns, so the structure and the USB references it holds are only
	 * released with the last of them, from pipecam_release().
	 */
	v4l2_device_put(&dev->v4l2_dev);
}

static const struct usb_device_id pipecam_table[] = {
	{ USB_DEVICE_INTERFACE_NUMBER(PIPECAM_USB_VID, PIPECAM_USB_PID,
				      PIPECAM_IFNUM) },
	{ }
};
MODULE_DEVICE_TABLE(usb, pipecam_table);

static struct usb_driver pipecam_driver = {
	.name		= PIPECAM_DRIVER_NAME,
	.probe		= pipecam_probe,
	.disconnect	= pipecam_disconnect,
	.suspend	= pipecam_suspend,
	.resume		= pipecam_resume,
	.reset_resume	= pipecam_resume,
	.pre_reset	= pipecam_pre_reset,
	.post_reset	= pipecam_post_reset,
	.id_table	= pipecam_table,
};

module_usb_driver(pipecam_driver);

MODULE_AUTHOR("Christian Reiß <email@christian-reiss.de>");
MODULE_DESCRIPTION("Look Kellyop lem01camera USB pipe camera driver");
MODULE_LICENSE("GPL");

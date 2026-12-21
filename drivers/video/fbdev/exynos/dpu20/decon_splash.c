// SPDX-License-Identifier: GPL-2.0-only
#include <asm/unaligned.h>
#include <linux/dma-buf.h>
#include <linux/firmware.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/moduleparam.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/xz.h>

#include "decon.h"

#define SPLASH_FIRMWARE "exynos/decon-splash.bin"
#define SPLASH_HEADER_SIZE 16
#define SPLASH_MAX_SIDE 2048
#define SPLASH_MAX_FPS 60
#define SPLASH_MAX_DURATION 5
#define SPLASH_MAX_HOLD_MS 4000U

struct splash_sequence {
	u16 width;
	u16 height;
	u16 frames;
	u16 fps;
};

static bool boot_splash = true;
module_param(boot_splash, bool, 0400);
MODULE_PARM_DESC(boot_splash, "Show the built-in DECON boot animation");

static unsigned int boot_splash_hold_frame = 86;
module_param(boot_splash_hold_frame, uint, 0400);
MODULE_PARM_DESC(boot_splash_hold_frame, "Zero-based frame to hold");

static unsigned int boot_splash_hold_ms = 3000;
module_param(boot_splash_hold_ms, uint, 0400);
MODULE_PARM_DESC(boot_splash_hold_ms, "Extra display time for the held frame (milliseconds)");

static bool splash_read_header(const struct firmware *fw,
			       struct splash_sequence *seq)
{
	if (fw->size <= SPLASH_HEADER_SIZE || memcmp(fw->data, "DECSPL01", 8))
		return false;

	seq->width = get_unaligned_le16(fw->data + 8);
	seq->height = get_unaligned_le16(fw->data + 10);
	seq->frames = get_unaligned_le16(fw->data + 12);
	seq->fps = get_unaligned_le16(fw->data + 14);

	return seq->width > 0 && seq->width <= SPLASH_MAX_SIDE &&
	       seq->height > 0 && seq->height <= SPLASH_MAX_SIDE &&
	       seq->fps > 0 && seq->fps <= SPLASH_MAX_FPS &&
	       seq->frames > 0 && seq->frames <= SPLASH_MAX_DURATION * seq->fps;
}

static bool splash_decode_frame(struct xz_dec *decoder, struct xz_buf *stream,
				u8 *rgb, size_t bytes)
{
	enum xz_ret ret;

	stream->out = rgb;
	stream->out_size = bytes;
	stream->out_pos = 0;

	do {
		ret = xz_dec_run(decoder, stream);
		if (ret != XZ_OK && ret != XZ_STREAM_END)
			return false;
	} while (ret != XZ_STREAM_END && stream->out_pos < bytes);

	return stream->out_pos == bytes;
}

static void splash_draw(void *page, const struct fb_info *fb, const u8 *rgb,
			const struct splash_sequence *seq, const u16 *columns,
			unsigned int width, unsigned int height)
{
	unsigned int left = (fb->var.xres - width) / 2;
	unsigned int top = (fb->var.yres - height) / 2;
	unsigned int x, y;

	memset(page, 0, (size_t)fb->fix.line_length * fb->var.yres);
	for (y = 0; y < height; y++) {
		const u8 *src = rgb + (y * seq->height / height) *
					  seq->width * 3;
		u32 *dst = page + (top + y) * fb->fix.line_length + left * sizeof(u32);

		/* decon_pan_display() programs the 32-bit window as ABGR8888. */
		for (x = 0; x < width; x++) {
			const u8 *p = src + columns[x] * 3;

			dst[x] = 0xff000000 | (u32)p[2] << 16 | (u32)p[1] << 8 | p[0];
		}
	}
}

static void splash_wait(struct decon_device *decon, ktime_t deadline)
{
	ktime_t remaining = ktime_sub(deadline, ktime_get());

	if (remaining > 0)
		wait_event_hrtimeout(decon->splash_wait,
				    READ_ONCE(decon->splash_claimed), remaining);
}

static int splash_present(struct decon_device *decon, struct fb_info *fb,
			  struct dma_buf *buffer, void *mapping, const u8 *rgb,
			  const struct splash_sequence *seq, const u16 *columns,
			  unsigned int width, unsigned int height)
{
	struct fb_var_screeninfo var;
	int ret = -ENODEV;

	if (!lock_fb_info(fb))
		return ret;
	if (READ_ONCE(decon->splash_claimed))
		goto out_unlock;

	var = fb->var;
	var.xoffset = 0;
	var.yoffset = var.yoffset ? 0 : var.yres;
	if (decon->state == DECON_STATE_INIT) {
		ret = fb->fbops->fb_blank(FB_BLANK_UNBLANK, fb);
		if (ret)
			goto out_unlock;
	}

	ret = dma_buf_begin_cpu_access(buffer, DMA_TO_DEVICE);
	if (ret)
		goto out_unlock;
	splash_draw(mapping + (size_t)var.yoffset * fb->fix.line_length,
		    fb, rgb, seq, columns, width, height);
	ret = dma_buf_end_cpu_access(buffer, DMA_TO_DEVICE);
	if (!ret)
		ret = decon_pan_display(&var, fb);

out_unlock:
	unlock_fb_info(fb);
	return ret;
}

static void splash_play(struct work_struct *work)
{
	struct decon_device *decon = container_of(work, struct decon_device, splash_work);
	struct decon_win *win = decon->win[decon->dt.dft_win];
	struct fb_info *fb = win->fbinfo;
	struct dma_buf *buffer = NULL;
	struct splash_sequence seq;
	const struct firmware *fw;
	struct xz_dec *decoder;
	struct xz_buf stream = {};
	unsigned int width, height, frame, x;
	size_t bytes, i, page_bytes;
	u8 *rgb, *delta;
	u16 *columns;
	void *mapping;
	ktime_t start;

	if (READ_ONCE(decon->splash_claimed))
		return;
	if (request_firmware_direct(&fw, SPLASH_FIRMWARE, decon->dev))
		return;
	if (!splash_read_header(fw, &seq))
		goto out_firmware;

	decoder = xz_dec_init(XZ_PREALLOC, SZ_8M);
	if (!decoder)
		goto out_firmware;

	stream.in = fw->data + SPLASH_HEADER_SIZE;
	stream.in_size = fw->size - SPLASH_HEADER_SIZE;
	bytes = (size_t)seq.width * seq.height * 3;
	rgb = kvzalloc(bytes, GFP_KERNEL);
	delta = kvmalloc(bytes, GFP_KERNEL);
	columns = NULL;

	if (!lock_fb_info(fb))
		goto out_memory;
	if (READ_ONCE(decon->splash_claimed) || fb->var.bits_per_pixel != 32 ||
	    !fb->var.xres || !fb->var.yres ||
	    fb->var.xres_virtual != fb->var.xres ||
	    fb->fix.line_length != (size_t)fb->var.xres * sizeof(u32) ||
	    fb->var.yres > fb->var.yres_virtual / 2) {
		unlock_fb_info(fb);
		goto out_memory;
	}
	page_bytes = (size_t)fb->fix.line_length * fb->var.yres;
	buffer = win->dma_buf_data[0].dma_buf;
	if (!buffer || page_bytes > min_t(size_t, fb->fix.smem_len, buffer->size) / 2) {
		buffer = NULL;
		unlock_fb_info(fb);
		goto out_memory;
	}
	get_dma_buf(buffer);
	width = min_t(unsigned int, fb->var.xres,
		      fb->var.yres * seq.width / seq.height);
	unlock_fb_info(fb);

	height = width * seq.height / seq.width;
	columns = kmalloc_array(width, sizeof(*columns), GFP_KERNEL);
	if (!width || !height || !rgb || !delta || !columns)
		goto out_memory;

	for (x = 0; x < width; x++)
		columns[x] = x * seq.width / width;

	mapping = dma_buf_vmap(buffer);
	if (IS_ERR_OR_NULL(mapping))
		goto out_memory;

	start = ktime_get();
	for (frame = 0; frame < seq.frames; frame++) {
		if (READ_ONCE(decon->splash_claimed) ||
		    !splash_decode_frame(decoder, &stream, delta, bytes))
			break;
		for (i = 0; i < bytes; i++)
			rgb[i] ^= delta[i];

		splash_wait(decon, ktime_add_ns(start,
			    div_u64((u64)frame * NSEC_PER_SEC, seq.fps)));
		if (splash_present(decon, fb, buffer, mapping, rgb, &seq,
				   columns, width, height))
			break;

		if (frame == boot_splash_hold_frame)
			start = ktime_add_ms(start, min(boot_splash_hold_ms, SPLASH_MAX_HOLD_MS));
	}
	if (frame == seq.frames)
		splash_wait(decon, ktime_add_ns(start,
			    div_u64((u64)frame * NSEC_PER_SEC, seq.fps)));

	dma_buf_vunmap(buffer, mapping);
	dev_info(decon->dev, "boot splash presented %u/%u frames\n", frame, seq.frames);

out_memory:
	if (buffer)
		dma_buf_put(buffer);
	kfree(columns);
	kvfree(delta);
	kvfree(rgb);
	xz_dec_end(decoder);
out_firmware:
	release_firmware(fw);
}

void decon_splash_init(struct decon_device *decon)
{
	init_waitqueue_head(&decon->splash_wait);
	INIT_WORK(&decon->splash_work, splash_play);
}

void decon_splash_start(struct decon_device *decon)
{
	if (boot_splash && !decon->id && decon->dt.out_type == DECON_OUT_DSI &&
	    !IS_ENABLED(CONFIG_EXYNOS_VIRTUAL_DISPLAY))
		schedule_work(&decon->splash_work);
}

int decon_splash_fb_open(struct fb_info *fb, int user)
{
	struct decon_win *win = fb->par;
	struct decon_device *decon = win->decon;

	if (user) {
		WRITE_ONCE(decon->splash_claimed, true);
		wake_up(&decon->splash_wait);
	}

	return 0;
}

void decon_splash_stop(struct decon_device *decon)
{
	WRITE_ONCE(decon->splash_claimed, true);
	wake_up(&decon->splash_wait);
	cancel_work_sync(&decon->splash_work);
}

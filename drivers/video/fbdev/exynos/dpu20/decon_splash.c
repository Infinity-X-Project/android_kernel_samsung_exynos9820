// SPDX-License-Identifier: GPL-2.0-only
#include <asm/unaligned.h>
#include <linux/bitmap.h>
#include <linux/dma-buf.h>
#include <linux/firmware.h>
#include <linux/init.h>
#include <linux/kmsg_dump.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/semaphore.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/utsname.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <linux/xz.h>

#include "decon.h"
#include "decon_splash.h"

#ifdef CONFIG_EXYNOS_DECON_BOOT_SPLASH_9825
#define SPLASH_FIRMWARE "exynos/decon-splash-9825.bin"
#else
#define SPLASH_FIRMWARE "exynos/decon-splash.bin"
#endif
#define SPLASH_HEADER_SIZE 24
#define SPLASH_MAX_FPS 60
#define SPLASH_MAX_DURATION 8
#define SPLASH_RING 6
#define SPLASH_GLYPHS 95		/* ' ' to '~' */
#define SPLASH_LOG_LINES 19
#define SPLASH_LOG_INFO 5		/* lines about the phone */
#define SPLASH_LOG_COLUMNS 100
#define SPLASH_LOG_INTRO "Starting FrEeRuNnErKeRnEl....."
#define SPLASH_LOG_TYPE 2		/* typed characters per frame */
#define SPLASH_LOG_BLINK 5		/* frames */
/* The cursor blinks twice, then the lines about the phone follow. */
#define SPLASH_LOG_INFO_AT (sizeof(SPLASH_LOG_INTRO) / SPLASH_LOG_TYPE + \
			    4 * SPLASH_LOG_BLINK)
#define SPLASH_LOG_INFO_STEP 3		/* frames per line */
#define SPLASH_LOG_PROMPT_AT (SPLASH_LOG_INFO_AT + 8 + \
			      SPLASH_LOG_INFO * SPLASH_LOG_INFO_STEP)
#define SPLASH_LOG_LABEL 9		/* columns, dimmer than the rest */
#define SPLASH_LOG_DECODE 12		/* log characters per frame */
#define SPLASH_LOG_CIPHER 12		/* random characters ahead of them */
#define SPLASH_LOG_DISSOLVE 12		/* frames */
#define SPLASH_LOG_CURSOR '\x7f'
#define SPLASH_LOG_BLUE 0xe7bf00	/* BGR; the blue of the animation */
#define SPLASH_LOG_DIM 0x8a7200
#define SPLASH_LOG_BRIGHT 0xffffc8

struct splash_sequence {
	u16 width;
	u16 height;
	u16 frames;
	u16 fps;
	/* where and when the kernel log is shown; log_top 0: never */
	u16 log_top;
	u16 log_first;
	u16 log_last;
};

/* Coverage maps of the terminal font, for 1440 and for 1080 pixel panels. */
struct splash_fonts {
	u8 large[SPLASH_GLYPHS][32][16];
	u8 small[SPLASH_GLYPHS][24][12];
};

struct splash_log {
	struct kmsg_dumper reader;
	const u8 *font;
	unsigned int glyph_width;
	unsigned int glyph_height;
	unsigned int columns;
	unsigned int top;
	unsigned int left;
	/* frames since the terminal opened, and until it is gone */
	unsigned int frame;
	unsigned int remaining;
	/* changes with every visible change; what each page shows */
	unsigned int version;
	unsigned int drawn[2];
	/* from top to bottom: intro, info, prompt, and count log lines */
	unsigned int infos;
	char info[SPLASH_LOG_INFO][SPLASH_LOG_COLUMNS + 1];
	char prompt[32];
	unsigned int count;
	struct {
		unsigned int born;
		char text[SPLASH_LOG_COLUMNS + 1];
	} lines[SPLASH_LOG_LINES - 2 - SPLASH_LOG_INFO];
	char record[1024];
};

static bool boot_splash = true;
module_param(boot_splash, bool, 0400);
MODULE_PARM_DESC(boot_splash, "Show the built-in DECON boot animation");

struct splash_frame {
	u8 *rgb;
	/* source rows that differ from the previous frame */
	DECLARE_BITMAP(dirty, SPLASH_MAX_SIDE);
};

/* Frames are decoded ahead by a worker of their own, in display order. */
struct splash_player {
	struct work_struct decode_work;
	struct splash_sequence seq;
	struct splash_frame ring[SPLASH_RING];
	struct semaphore empty;
	struct semaphore filled;
	struct xz_dec *decoder;
	struct xz_buf stream;
	struct splash_scene *scene;
	struct splash_fonts *fonts;
	struct splash_log log;
	bool stop;
	bool failed;

	/* scaling, and what each of the two framebuffer pages still lacks */
	unsigned int width;
	unsigned int height;
	u16 *columns;
	u32 *line;
	u32 *log_line;
	bool cleared[2];
	DECLARE_BITMAP(pending[2], SPLASH_MAX_SIDE);
};

static bool boot_splash_log = true;
module_param(boot_splash_log, bool, 0400);
MODULE_PARM_DESC(boot_splash_log, "Show the kernel log below the boot animation");

static bool splash_read_header(const struct firmware *fw,
			       struct splash_sequence *seq)
{
	if (fw->size <= SPLASH_HEADER_SIZE || memcmp(fw->data, "DECSPL03", 8))
		return false;

	seq->width = get_unaligned_le16(fw->data + 8);
	seq->height = get_unaligned_le16(fw->data + 10);
	seq->frames = get_unaligned_le16(fw->data + 12);
	seq->fps = get_unaligned_le16(fw->data + 14);
	seq->log_top = get_unaligned_le16(fw->data + 16);
	seq->log_first = get_unaligned_le16(fw->data + 18);
	seq->log_last = get_unaligned_le16(fw->data + 20);

	return seq->width > 0 && seq->width <= SPLASH_MAX_SIDE &&
	       seq->height > 0 && seq->height <= SPLASH_MAX_SIDE &&
	       seq->fps > 0 && seq->fps <= SPLASH_MAX_FPS &&
	       seq->frames > 0 && seq->frames <= SPLASH_MAX_DURATION * seq->fps;
}

static bool splash_decode(struct xz_dec *decoder, struct xz_buf *stream,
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

static bool splash_read(void *from, void *to, size_t bytes)
{
	struct splash_player *player = from;

	return splash_decode(player->decoder, &player->stream, to, bytes);
}

static void splash_decode_work(struct work_struct *work)
{
	struct splash_player *player =
		container_of(work, struct splash_player, decode_work);
	const struct splash_sequence *seq = &player->seq;
	size_t stride = seq->width * 3;
	const u8 *last = NULL;
	unsigned int n, y;

	for (n = 0; n < seq->frames; n++) {
		struct splash_frame *frame = &player->ring[n % SPLASH_RING];

		down(&player->empty);
		if (READ_ONCE(player->stop))
			return;
		if (!splash_scene_next(player->scene, splash_read, player,
				       frame->rgb)) {
			player->failed = true;
			up(&player->filled);
			return;
		}

		bitmap_zero(frame->dirty, SPLASH_MAX_SIDE);
		for (y = 0; y < seq->height; y++) {
			const u8 *row = frame->rgb + y * stride;

			if (last ? memcmp(row, last + y * stride, stride) :
				   !!memchr_inv(row, 0, stride))
				__set_bit(y, frame->dirty);
		}
		last = frame->rgb;
		up(&player->filled);
	}
}

static void splash_log_add(struct splash_log *log, const char *text, size_t len)
{
	if (log->count == ARRAY_SIZE(log->lines)) {
		memmove(&log->lines[0], &log->lines[1],
			sizeof(log->lines) - sizeof(log->lines[0]));
		log->count--;
	}
	len = min_t(size_t, len, log->columns);
	memcpy(log->lines[log->count].text, text, len);
	log->lines[log->count].text[len] = '\0';
	log->lines[log->count].born = log->frame;
	log->count++;
}

static const struct {
	const char *model;
	const char *name;
} splash_phones[] = {
	{ "SM-G970", "Galaxy S10e" },
	{ "SM-G973", "Galaxy S10" },
	{ "SM-G975", "Galaxy S10+" },
	{ "SM-G977", "Galaxy S10 5G" },
	{ "SM-N970", "Galaxy Note10" },
	{ "SM-N971", "Galaxy Note10 5G" },
	{ "SM-N975", "Galaxy Note10+" },
	{ "SM-N976", "Galaxy Note10+ 5G" },
	{ "SM-E625", "Galaxy F62" },
	{ "SM-M625", "Galaxy M62" },
};

static const char *splash_board(void)
{
	const char *board;

	if (of_property_read_string(of_root, "model", &board))
		return "unknown";
	return board;
}

static const char *splash_chip(void)
{
	return strstr(splash_board(), "9825") ? "9825" : "9820";
}

/* The model as the bootloader reports it, else the board's name. */
static void splash_info_device(char *out, size_t size)
{
	static const char key[] = "androidboot.em.model=";
	const char *model = strstr(saved_command_line, key);
	const char *name = NULL;
	unsigned int i;
	int len;

	if (!model) {
		snprintf(out, size, "DEVICE   %s", splash_board());
		return;
	}
	model += strlen(key);
	len = min_t(int, strcspn(model, " \""), 16);
	for (i = 0; i < ARRAY_SIZE(splash_phones); i++)
		if (!strncmp(model, splash_phones[i].model,
			     strlen(splash_phones[i].model)))
			name = splash_phones[i].name;
	if (name)
		snprintf(out, size, "DEVICE   %s (%.*s)", name, len, model);
	else
		snprintf(out, size, "DEVICE   %.*s", len, model);
}

/* The font has ASCII only. */
static void splash_info_kernel(char *out, size_t size)
{
	const char *release = utsname()->release;
	size_t len = scnprintf(out, size, "KERNEL   ");

	for (; *release && len + 1 < size; release++)
		if (*release > ' ' && *release <= '~')
			out[len++] = *release;
	out[len] = '\0';
}

/* Per cent, or 0 while the battery driver has nothing to say. */
static int splash_battery(void)
{
	union power_supply_propval value = { .intval = 0 };
	struct power_supply *battery;

	if (!IS_ENABLED(CONFIG_POWER_SUPPLY))
		return 0;
	battery = power_supply_get_by_name("battery");
	if (!battery)
		return 0;
	if (power_supply_get_property(battery, POWER_SUPPLY_PROP_CAPACITY, &value))
		value.intval = 0;
	power_supply_put(battery);
	return value.intval > 0 && value.intval <= 100 ? value.intval : 0;
}

static void splash_log_info(struct splash_log *log)
{
	const size_t size = sizeof(log->info[0]);
	/* The kernel sees a little less than what is fitted, an even number. */
	unsigned long gigabytes = DIV_ROUND_UP(totalram_pages,
					       SZ_2G >> PAGE_SHIFT) * 2;
	int battery = splash_battery();

	splash_info_device(log->info[log->infos++], size);
	snprintf(log->info[log->infos++], size, "SOC      Exynos %s // %u cores online",
		 splash_chip(), num_online_cpus());
	snprintf(log->info[log->infos++], size, "MEMORY   %lu GB", gigabytes);
	splash_info_kernel(log->info[log->infos++], size);
	if (battery)
		snprintf(log->info[log->infos++], size, "BATTERY  %d%%", battery);
}

/* Print one more record, from the first one the kernel still has. */
static void splash_log_update(struct splash_player *player, unsigned int number)
{
	const struct splash_sequence *seq = &player->seq;
	struct splash_log *log = &player->log;
	size_t len;

	if (!log->columns)
		return;
	if (number < seq->log_first || number > seq->log_last) {
		if (log->remaining)
			log->version++;
		log->remaining = 0;
		return;
	}
	log->frame = number - seq->log_first;
	log->remaining = seq->log_last - number + 1;
	log->version++;
	if (log->frame >= SPLASH_LOG_INFO_AT && !log->infos)
		splash_log_info(log);
	if (log->frame <= SPLASH_LOG_PROMPT_AT +
			  strlen(log->prompt) / SPLASH_LOG_TYPE + 1)
		return;

	while (kmsg_dump_get_line(&log->reader, false, log->record,
				  sizeof(log->record) - 1, &len)) {
		log->record[len] = '\0';
		/* Boot screens get filmed: keep the serial number off them. */
		if (strstr(log->record, "androidboot.") ||
		    strstr(log->record, "serialno"))
			continue;
		splash_log_add(log, log->record, strcspn(log->record, "\n"));
		break;
	}
}

static void splash_log_init(struct splash_player *player)
{
	const struct splash_sequence *seq = &player->seq;
	struct splash_log *log = &player->log;
	unsigned int bottom;

	if (!boot_splash_log || !seq->log_top || seq->log_top >= seq->height ||
	    seq->log_last < seq->log_first)
		return;

	if (player->width >= 1280) {
		log->font = &player->fonts->large[0][0][0];
		log->glyph_width = 16;
		log->glyph_height = 32;
	} else {
		log->font = &player->fonts->small[0][0][0];
		log->glyph_width = 12;
		log->glyph_height = 24;
	}
	log->left = 2 * log->glyph_width;	/* room for cursor and glitch */
	log->top = seq->log_top * player->height / seq->height;
	bottom = log->top + SPLASH_LOG_LINES * log->glyph_height;
	if (bottom > player->height || player->width <= 2 * log->left)
		return;

	snprintf(log->prompt, sizeof(log->prompt), "root@exynos%s:~# dmesg -w",
		 splash_chip());
	log->reader.active = true;
	kmsg_dump_rewind(&log->reader);
	log->columns = min_t(unsigned int, SPLASH_LOG_COLUMNS,
			     (player->width - 2 * log->left) / log->glyph_width);
}

static u32 splash_blend(u32 pixel, u32 colour, unsigned int cover)
{
	unsigned int shift;
	u32 out = 0xff000000;

	for (shift = 0; shift < 24; shift += 8)
		out |= (((pixel >> shift & 0xff) * (256 - cover) +
			 (colour >> shift & 0xff) * cover) >> 8) << shift;
	return out;
}

/* Repeatable, so that every row of a character agrees on it. */
static u32 splash_noise(u32 a, u32 b, u32 c)
{
	u32 hash = a * 0x9e3779b1 ^ b * 0x85ebca77 ^ c * 0xc2b2ae3d;

	hash = (hash ^ hash >> 15) * 0x2c1b3c6d;
	return (hash ^ hash >> 13) >> 8;
}

/* A line being typed, with the cursor behind it until the next line starts. */
static char splash_log_typed(const char *text, unsigned int column,
			     unsigned int frame, bool cursor)
{
	unsigned int length = strlen(text);
	unsigned int end = min_t(unsigned int, frame * SPLASH_LOG_TYPE, length);
	unsigned int idle = frame - min_t(unsigned int, frame,
					  length / SPLASH_LOG_TYPE);

	if (column < end)
		return text[column];
	if (column == end && cursor && idle / SPLASH_LOG_BLINK % 2 == 0)
		return SPLASH_LOG_CURSOR;
	return ' ';
}

/* What the terminal shows at a place: the text, on its way to being readable. */
static char splash_log_char(const struct splash_log *log, unsigned int line,
			    unsigned int column, u32 *colour)
{
	unsigned int end, clear, born;
	const char *text;
	bool newest;

	*colour = SPLASH_LOG_BLUE;
	if (log->remaining <= SPLASH_LOG_DISSOLVE &&
	    splash_noise(line, column, 1) % SPLASH_LOG_DISSOLVE >= log->remaining - 1)
		return ' ';

	if (!line)
		return splash_log_typed(SPLASH_LOG_INTRO, column, log->frame,
					log->frame < SPLASH_LOG_INFO_AT);
	line--;
	if (line < log->infos) {
		text = log->info[line];
		born = SPLASH_LOG_INFO_AT + line * SPLASH_LOG_INFO_STEP;
		newest = false;
		if (column < SPLASH_LOG_LABEL)
			*colour = SPLASH_LOG_DIM;
	} else if (line == log->infos) {
		if (log->frame < SPLASH_LOG_PROMPT_AT)
			return ' ';
		return splash_log_typed(log->prompt, column,
					log->frame - SPLASH_LOG_PROMPT_AT,
					!log->count);
	} else {
		line -= log->infos + 1;
		text = log->lines[line].text;
		born = log->lines[line].born;
		newest = line + 1 == log->count;
	}
	if (log->frame < born)
		return ' ';

	clear = (log->frame - born + 1) * SPLASH_LOG_DECODE;
	end = min_t(unsigned int, clear + SPLASH_LOG_CIPHER, strlen(text));
	if (column == end && newest) {
		*colour = SPLASH_LOG_BRIGHT;
		return SPLASH_LOG_CURSOR;
	}
	if (column >= end)
		return ' ';
	if (column < clear || text[column] == ' ')
		return text[column];
	*colour = SPLASH_LOG_BRIGHT;
	return '!' + splash_noise(born, column, log->frame) % (SPLASH_GLYPHS - 1);
}

/* Put row y of the terminal over the picture in out. */
static void splash_log_row(const struct splash_log *log, u32 *out, unsigned int y)
{
	unsigned int line = y / log->glyph_height, column, level = 256, x;
	size_t glyph = log->glyph_width * log->glyph_height;
	u32 glitch = splash_noise(log->frame / 2, 0, 2);
	unsigned int last = log->infos + 1 + log->count;
	int shift = 0;

	if (line > last)
		return;
	/* the older, the dimmer */
	if (line > log->infos + 1)
		level -= (last - line) * 12;

	/* Now and then a line jumps aside, by less than the margin. */
	if (glitch % 8 == 0 && glitch / 8 % SPLASH_LOG_LINES == line)
		shift = glitch & 0x100 ? log->glyph_width : -(int)log->glyph_width;
	out += (int)log->left + shift;

	for (column = 0; column <= log->columns; column++, out += log->glyph_width) {
		const u8 *cover;
		u32 colour;
		char c = splash_log_char(log, line, column, &colour);

		if (c == SPLASH_LOG_CURSOR) {
			for (x = 0; x < log->glyph_width; x++)
				out[x] = splash_blend(out[x], colour, 224);
			continue;
		}
		if (c <= ' ' || c > '~')
			continue;
		cover = log->font + (c - ' ') * glyph +
			y % log->glyph_height * log->glyph_width;
		for (x = 0; x < log->glyph_width; x++)
			if (cover[x])
				out[x] = splash_blend(out[x], colour,
						      cover[x] * level >> 8);
	}
}

/* The page is mapped uncached: write only the rows that changed, once each. */
static void splash_draw(struct splash_player *player, void *page,
			const struct fb_info *fb, const u8 *rgb,
			unsigned int index)
{
	const struct splash_sequence *seq = &player->seq;
	struct splash_log *log = &player->log;
	unsigned int left = (fb->var.xres - player->width) / 2;
	unsigned int top = (fb->var.yres - player->height) / 2;
	unsigned int log_height = log->columns ? SPLASH_LOG_LINES * log->glyph_height : 0;
	bool log_changed = log->drawn[index] != log->version;
	unsigned int row, ready = UINT_MAX;
	unsigned int x, y;

	if (!player->cleared[index]) {
		memset(page, 0, (size_t)fb->fix.line_length * fb->var.yres);
		bitmap_fill(player->pending[index], SPLASH_MAX_SIDE);
		player->cleared[index] = true;
	}

	for (y = 0; y < player->height; y++) {
		bool in_log = y >= log->top && y - log->top < log_height;
		const u32 *line = player->line;

		row = y * seq->height / player->height;
		if (!test_bit(row, player->pending[index]) &&
		    !(in_log && log_changed))
			continue;
		if (row != ready) {
			const u8 *src = rgb + row * seq->width * 3;

			/* decon_pan_display() programs the 32-bit window as ABGR8888. */
			for (x = 0; x < player->width; x++) {
				const u8 *p = src + player->columns[x] * 3;

				player->line[x] = 0xff000000 | (u32)p[2] << 16 |
						  (u32)p[1] << 8 | p[0];
			}
			ready = row;
		}
		if (in_log && log->remaining) {
			memcpy(player->log_line, line, player->width * sizeof(u32));
			splash_log_row(log, player->log_line, y - log->top);
			line = player->log_line;
		}
		memcpy(page + (top + y) * fb->fix.line_length + left * sizeof(u32),
		       line, player->width * sizeof(u32));
	}
	bitmap_zero(player->pending[index], SPLASH_MAX_SIDE);
	log->drawn[index] = log->version;
}

static void splash_wait(struct decon_device *decon, ktime_t deadline)
{
	ktime_t remaining = ktime_sub(deadline, ktime_get());

	if (remaining > 0)
		wait_event_hrtimeout(decon->splash_wait,
				    READ_ONCE(decon->splash_claimed), remaining);
}

static int splash_present(struct decon_device *decon, struct fb_info *fb,
			  struct dma_buf *buffer, void *mapping,
			  struct splash_player *player, const u8 *rgb)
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
	splash_draw(player, mapping + (size_t)var.yoffset * fb->fix.line_length,
		    fb, rgb, !!var.yoffset);
	ret = dma_buf_end_cpu_access(buffer, DMA_TO_DEVICE);
	if (!ret)
		ret = decon_pan_display(&var, fb);

out_unlock:
	unlock_fb_info(fb);
	return ret;
}

static void splash_free(struct splash_player *player)
{
	unsigned int i;

	for (i = 0; i < SPLASH_RING; i++)
		kvfree(player->ring[i].rgb);
	splash_scene_free(player->scene);
	kvfree(player->fonts);
	kfree(player->columns);
	kfree(player->line);
	kfree(player->log_line);
	if (player->decoder)
		xz_dec_end(player->decoder);
	kvfree(player);
}

static struct splash_player *splash_alloc(const struct firmware *fw)
{
	struct splash_player *player;
	size_t bytes;
	unsigned int i;

	player = kvzalloc(sizeof(*player), GFP_KERNEL);
	if (!player)
		return NULL;
	if (!splash_read_header(fw, &player->seq))
		goto err;

	bytes = (size_t)player->seq.width * player->seq.height * 3;
	for (i = 0; i < SPLASH_RING; i++) {
		player->ring[i].rgb = kvmalloc(bytes, GFP_KERNEL);
		if (!player->ring[i].rgb)
			goto err;
	}
	player->scene = splash_scene_alloc(player->seq.width, player->seq.height);
	player->fonts = kvmalloc(sizeof(*player->fonts), GFP_KERNEL);
	player->decoder = xz_dec_init(XZ_PREALLOC, SZ_8M);
	if (!player->scene || !player->fonts || !player->decoder)
		goto err;

	player->stream.in = fw->data + SPLASH_HEADER_SIZE;
	player->stream.in_size = fw->size - SPLASH_HEADER_SIZE;
	if (!splash_decode(player->decoder, &player->stream, (u8 *)player->fonts,
			   sizeof(*player->fonts)))
		goto err;
	sema_init(&player->empty, SPLASH_RING);
	sema_init(&player->filled, 0);
	INIT_WORK(&player->decode_work, splash_decode_work);
	return player;

err:
	splash_free(player);
	return NULL;
}

static void splash_play(struct work_struct *work)
{
	struct decon_device *decon = container_of(work, struct decon_device, splash_work);
	struct decon_win *win = decon->win[decon->dt.dft_win];
	struct fb_info *fb = win->fbinfo;
	unsigned int number, x, late = 0, skipped = 0;
	const struct splash_sequence *seq;
	struct splash_player *player;
	struct dma_buf *buffer;
	const struct firmware *fw;
	size_t page_bytes;
	void *mapping;
	ktime_t start = 0;

	if (READ_ONCE(decon->splash_claimed))
		return;
	if (request_firmware_direct(&fw, SPLASH_FIRMWARE, decon->dev))
		return;
	player = splash_alloc(fw);
	if (!player)
		goto out_firmware;
	seq = &player->seq;

	if (!lock_fb_info(fb))
		goto out_player;
	page_bytes = (size_t)fb->fix.line_length * fb->var.yres;
	buffer = win->dma_buf_data[0].dma_buf;
	if (READ_ONCE(decon->splash_claimed) || fb->var.bits_per_pixel != 32 ||
	    !fb->var.xres || !fb->var.yres ||
	    fb->var.xres_virtual != fb->var.xres ||
	    fb->fix.line_length != (size_t)fb->var.xres * sizeof(u32) ||
	    fb->var.yres > fb->var.yres_virtual / 2 || !buffer ||
	    page_bytes > min_t(size_t, fb->fix.smem_len, buffer->size) / 2) {
		unlock_fb_info(fb);
		goto out_player;
	}
	get_dma_buf(buffer);
	player->width = min_t(unsigned int, fb->var.xres,
			      fb->var.yres * seq->width / seq->height);
	unlock_fb_info(fb);

	player->height = player->width * seq->height / seq->width;
	if (!player->width || !player->height)
		goto out_buffer;
	player->columns = kmalloc_array(player->width, sizeof(*player->columns),
					GFP_KERNEL);
	player->line = kmalloc_array(player->width, sizeof(*player->line),
				     GFP_KERNEL);
	player->log_line = kmalloc_array(player->width, sizeof(*player->log_line),
					 GFP_KERNEL);
	if (!player->columns || !player->line || !player->log_line)
		goto out_buffer;
	for (x = 0; x < player->width; x++)
		player->columns[x] = x * seq->width / player->width;
	splash_log_init(player);

	mapping = dma_buf_vmap(buffer);
	if (IS_ERR_OR_NULL(mapping))
		goto out_buffer;

	queue_work(decon->splash_wq, &player->decode_work);
	for (number = 0; number < seq->frames; number++) {
		struct splash_frame *frame = &player->ring[number % SPLASH_RING];
		ktime_t due;

		down(&player->filled);
		if (READ_ONCE(decon->splash_claimed) || player->failed)
			break;
		if (!number)
			start = ktime_get();

		bitmap_or(player->pending[0], player->pending[0], frame->dirty,
			  SPLASH_MAX_SIDE);
		bitmap_or(player->pending[1], player->pending[1], frame->dirty,
			  SPLASH_MAX_SIDE);

		splash_log_update(player, number);

		/*
		 * A whole frame late: let the next one, which includes this one's
		 * changes, take its place. Never two in a row and never the last.
		 */
		due = ktime_add_ns(start, div_u64((u64)number * NSEC_PER_SEC, seq->fps));
		if (!late && number + 1 < seq->frames &&
		    ktime_to_ns(ktime_sub(ktime_get(), due)) > NSEC_PER_SEC / seq->fps) {
			late = 1;
			skipped++;
			up(&player->empty);
			continue;
		}
		late = 0;

		splash_wait(decon, due);
		if (splash_present(decon, fb, buffer, mapping, player, frame->rgb))
			break;
		up(&player->empty);
	}
	if (number == seq->frames)
		splash_wait(decon, ktime_add_ns(start,
			    div_u64((u64)number * NSEC_PER_SEC, seq->fps)));

	WRITE_ONCE(player->stop, true);
	up(&player->empty);
	flush_work(&player->decode_work);
	dma_buf_vunmap(buffer, mapping);
	dev_info(decon->dev, "boot splash: %u/%u frames, %u skipped, %lld ms\n",
		 number, seq->frames, skipped,
		 start ? ktime_ms_delta(ktime_get(), start) : 0);

out_buffer:
	dma_buf_put(buffer);
out_player:
	splash_free(player);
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
	if (!boot_splash || decon->id || decon->dt.out_type != DECON_OUT_DSI ||
	    IS_ENABLED(CONFIG_EXYNOS_VIRTUAL_DISPLAY))
		return;

	/* One worker shows the frames while the other decodes the next ones. */
	decon->splash_wq = alloc_workqueue("decon_splash",
					   WQ_UNBOUND | WQ_HIGHPRI, 2);
	if (decon->splash_wq)
		queue_work(decon->splash_wq, &decon->splash_work);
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
	if (decon->splash_wq) {
		destroy_workqueue(decon->splash_wq);
		decon->splash_wq = NULL;
	}
}

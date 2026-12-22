/*
 * Pictures of the early boot animation.
 *
 * Copyright (c) 2026 FrEeRuNnEr4EvEr
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 * A frame is stored as what was drawn, not as pixels: a flat drawing that
 * gets its glow here, a second one on top with a glow of its own, plain text,
 * and a correction that makes the result exact.
 */
#include <asm/unaligned.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/vmalloc.h>

#include "decon_splash.h"

#define SCENE_REACH 18		/* the farthest a pixel glows */
#define SCENE_TONES 2296	/* 255 * (own + blur), at most, and one */
#define SCENE_DISC 8		/* bytes: row, column, size, colour */
#define SCENE_SQUASH BIT(0)
#define SCENE_BLANK BIT(1)

/* A drawing and how it glows: a blur made of three box filters each way. */
struct scene_light {
	u8 *plate;			/* flat drawing, without its discs */
	u8 *drawn;			/* the same with them */
	u8 *spread;			/* blurred along the rows */
	u8 *glow;			/* finished layer */
	u8 *moved;			/* rows drawn on since the last frame */
	int radius;			/* of a box, and its weights in 1/2^24 */
	u32 weight;
	u32 edges;
	unsigned int own;		/* tone[] index: own * pixel + blur * its blur */
	unsigned int blur;
	unsigned int period;		/* rows y % period == phase are dimmed */
	unsigned int phase;
	u8 tone[2][3][SCENE_TONES];
};

struct splash_scene {
	unsigned int width;
	unsigned int height;
	unsigned int block;		/* columns per bit of a row mask */
	size_t stride;
	struct scene_light lower;
	struct scene_light upper;
	u8 *text;
	u8 *fix;
	u8 *spare;
	u8 *next;
	const u8 *last;			/* the frame before, NULL if of no use */
	u8 *stale;			/* rows that differ from it */
	u64 *dirty;			/* columns changed, per row */
	u64 *reach;
};

/* One pass over n pixels at in; reads radius + 1 more on both sides. */
static void scene_pass(const struct scene_light *l, u8 *out, const u8 *in, int n,
		       int step)
{
	int i, k, reach = (l->radius + 1) * step;
	u32 sum;

	for (k = 0; k < step; k++) {
		sum = 0;
		for (i = -l->radius; i < l->radius; i++)
			sum += in[k + i * step];
		for (i = k; i < n * step; i += step) {
			sum += in[i + reach - step];
			out[i] = (sum * l->weight +
				  (in[i - reach] + in[i + reach]) * l->edges +
				  (1 << 23)) >> 24;
			sum -= in[i - reach + step];
		}
	}
}

static void scene_blur_row(struct splash_scene *s, struct scene_light *l,
			   unsigned int y, int from, int to)
{
	const u8 *in = l->drawn + y * s->stride;
	u8 *a = s->spare, *b = s->spare + s->stride + 6 * SCENE_REACH, *t;
	int left = max(from - SCENE_REACH, 0);
	int right = min_t(int, to + SCENE_REACH, s->width);
	int pass, i, c, n = right - left;

	/* a and b have SCENE_REACH pixels of room before the first one */
	a += 3 * SCENE_REACH;
	b += 3 * SCENE_REACH;
	memcpy(a, in + left * 3, n * 3);
	for (pass = 0; pass < 3; pass++) {
		/* the picture continues with its outermost pixel */
		for (i = 1; i <= l->radius + 1; i++)
			for (c = 0; c < 3; c++) {
				a[c - i * 3] = a[c];
				a[(n - 1 + i) * 3 + c] = a[(n - 1) * 3 + c];
			}
		scene_pass(l, b, a, n, 3);
		t = a;
		a = b;
		b = t;
	}
	memcpy(l->spread + y * s->stride + from * 3, a + (from - left) * 3,
	       (to - from) * 3);
}

/* The same down a block of columns, for rows from..to; result in the glow. */
static void scene_blur_block(struct splash_scene *s, struct scene_light *l,
			     unsigned int block, int from, int to)
{
	unsigned int x = block * s->block * 3;
	unsigned int w = min_t(size_t, s->block * 3, s->stride - x);
	int top = max(from - SCENE_REACH, 0);
	int bottom = min_t(int, to + SCENE_REACH, s->height);
	int n = bottom - top, y, pass, i, room = SCENE_REACH;
	size_t half = (size_t)(s->height + 2 * room) * w;
	u8 *a = s->spare + room * w, *b = a + half, *t;
	unsigned int k, c;

	for (y = 0; y < n; y++)
		memcpy(a + y * w, l->spread + (top + y) * s->stride + x, w);
	for (pass = 0; pass < 3; pass++) {
		for (i = 1; i <= l->radius + 1; i++) {
			memcpy(a - i * w, a, w);
			memcpy(a + (n - 1 + i) * w, a + (n - 1) * w, w);
		}
		scene_pass(l, b, a, n, w);
		t = a;
		a = b;
		b = t;
	}
	for (y = from; y < to; y++) {
		const u8 *in = l->drawn + y * s->stride + x;
		const u8 *blur = a + (y - top) * w;
		u8 *out = l->glow + y * s->stride + x;
		const u8 (*tone)[SCENE_TONES] = l->tone[y % l->period == l->phase];

		for (k = 0; k < w; k += 3)
			for (c = 0; c < 3; c++)
				out[k + c] = tone[c][in[k + c] * l->own +
						     blur[k + c] * l->blur];
	}
}

/* Renew the glow around what changed in the drawing. */
static void scene_glow(struct splash_scene *s, struct scene_light *l)
{
	unsigned int blocks = DIV_ROUND_UP(s->width, s->block);
	unsigned int spread = DIV_ROUND_UP(SCENE_REACH, s->block);
	unsigned int y, b, k, end;

	for (y = 0; y < s->height; y++) {
		u64 m = s->dirty[y];

		for (k = 0; k < spread; k++)
			m |= m << 1 | m >> 1;
		s->dirty[y] = m;
		for (b = 0; b < blocks; b = end + 1) {
			for (; b < blocks && !(m >> b & 1); b++)
				;
			for (end = b; end < blocks && (m >> end & 1); end++)
				;
			if (b < blocks)
				scene_blur_row(s, l, y, b * s->block,
					       min(end * s->block, s->width));
		}
	}
	memset(s->reach, 0, s->height * sizeof(*s->reach));
	for (y = 0; y < s->height; y++) {
		if (!s->dirty[y])
			continue;
		end = min(y + SCENE_REACH + 1, s->height);
		for (k = y > SCENE_REACH ? y - SCENE_REACH : 0; k < end; k++)
			s->reach[k] |= s->dirty[y];
	}
	for (b = 0; b < blocks; b++)
		for (y = 0; y < s->height; y = end + 1) {
			for (; y < s->height && !(s->reach[y] >> b & 1); y++)
				;
			for (end = y; end < s->height && (s->reach[end] >> b & 1); end++)
				;
			if (y < s->height) {
				scene_blur_block(s, l, b, y, end);
				memset(s->stale + y, 1, end - y);
			}
		}
}

/* Shrink the finished picture to rows lines, as the picture tube does. */
static void scene_squash(struct splash_scene *s, u8 *out, unsigned int first,
			 unsigned int rows)
{
	int height = s->height, y, i, x;

	memset(out, 0, s->stride * height);
	for (y = 0; y < rows && first + y < height; y++) {
		int centre = (2 * y + 1) * height;
		int from = max(centre - 2 * height + (int)rows, 0) / (2 * (int)rows);
		int to = min_t(int, (centre + 2 * height + rows) / (2 * rows), height);
		u32 *sum = (u32 *)s->spare, total = 0;

		for (i = from; i < to; i++)
			total += max(2 * height - abs((2 * i + 1) * (int)rows - centre), 0);
		for (x = 0; x < s->stride; x++)
			sum[x] = 1 << 21;
		for (i = from; i < to; i++) {
			u32 part = max(2 * height - abs((2 * i + 1) * (int)rows - centre), 0);
			u32 weight = div_u64(((u64)part << 22) + total / 2, total);
			const u8 *in = s->lower.glow + i * s->stride;

			for (x = 0; x < s->stride; x++)
				sum[x] += in[x] * weight;
		}
		for (x = 0; x < s->stride; x++)
			out[(first + y) * s->stride + x] = min_t(u32, sum[x] >> 22, 255);
	}
}

/* Half widths of the rows of a disc, by size. */
static const s8 scene_discs[3][4] = { { 1, 0, -1, -1 }, { 2, 2, 1, -1 }, { 3, 3, 2, 1 } };

static void scene_disc(struct splash_scene *s, u8 *to, const u8 *disc, bool lighten)
{
	int y = get_unaligned_le16(disc), x = get_unaligned_le16(disc + 2);
	int dy, i, c;

	for (dy = -3; dy <= 3; dy++) {
		int half = scene_discs[disc[4] % 3][abs(dy)];

		if (y + dy < 0 || y + dy >= s->height)
			continue;
		for (i = max(x - half, 0); i <= x + half && i < s->width; i++) {
			u8 *p = to + (y + dy) * s->stride + i * 3;

			for (c = 0; c < 3; c++)
				if (!lighten || p[c] < disc[5 + c])
					p[c] = disc[5 + c];
		}
	}
}

/* Rows that changed: a bit for each, then their red, green and blue. */
static bool scene_read_rows(struct splash_scene *s, splash_read_t read, void *from,
			    u8 *layer, u8 *moved)
{
	u8 changed[SPLASH_MAX_SIDE / 8];
	unsigned int x, y;

	if (!read(from, changed, DIV_ROUND_UP(s->height, 8)))
		return false;
	for (y = 0; y < s->height; y++) {
		u8 *row = layer + y * s->stride;

		if (!(changed[y / 8] >> y % 8 & 1))
			continue;
		if (!read(from, s->spare, s->stride))
			return false;
		for (x = 0; x < s->width; x++) {
			row[x * 3] = s->spare[x];
			row[x * 3 + 1] = s->spare[x + s->width];
			row[x * 3 + 2] = s->spare[x + 2 * s->width];
		}
		moved[y] = 1;
	}
	return true;
}

/* Fetch a list of discs into s->spare; how many, or -1. */
static int scene_read_discs(struct splash_scene *s, splash_read_t read, void *from)
{
	u8 count[2];
	size_t bytes;

	if (!read(from, count, sizeof(count)))
		return -1;
	bytes = get_unaligned_le16(count) * SCENE_DISC;
	if (bytes > s->stride * s->height ||
	    (bytes && !read(from, s->spare, bytes)))
		return -1;
	return get_unaligned_le16(count);
}

static void scene_mark_discs(struct splash_scene *s, u8 *rows, int discs)
{
	int i, y, end;

	for (i = 0; i < discs; i++) {
		y = get_unaligned_le16(s->spare + i * SCENE_DISC);
		end = min_t(int, y + 4, s->height);
		for (y = max(y - 3, 0); y < end; y++)
			rows[y] = 1;
	}
}

/* Draw a layer from its plate and the discs in s->spare, and light it. */
static void scene_light_up(struct splash_scene *s, struct scene_light *l, int discs)
{
	bool changed = false;
	unsigned int x, y;
	int i;

	scene_mark_discs(s, l->moved, discs);
	for (y = 0; y < s->height; y++)
		if (l->moved[y])
			memcpy(s->next + y * s->stride, l->plate + y * s->stride,
			       s->stride);
	for (i = 0; i < discs; i++)
		scene_disc(s, s->next, s->spare + i * SCENE_DISC, false);

	for (y = 0; y < s->height; y++) {
		u8 *old = l->drawn + y * s->stride;
		const u8 *new = s->next + y * s->stride;
		u64 dirty = 0;

		if (l->moved[y] && memcmp(old, new, s->stride)) {
			for (x = 0; x < s->width; x++, old += 3, new += 3)
				if (old[0] != new[0] || old[1] != new[1] ||
				    old[2] != new[2])
					dirty |= 1ULL << (x / s->block);
			memcpy(l->drawn + y * s->stride,
			       s->next + y * s->stride, s->stride);
			changed = true;
		}
		s->dirty[y] = dirty;
	}

	/* where discs are now, the next frame has to draw again */
	memset(l->moved, 0, s->height);
	scene_mark_discs(s, l->moved, discs);
	if (changed)
		scene_glow(s, l);
}

static void scene_lighten(u8 *to, const u8 *row, size_t bytes)
{
	const u8 *first = memchr_inv(row, 0, bytes);
	size_t x;

	if (!first)
		return;
	for (x = first - row; x < bytes; x++)
		if (row[x] > to[x])
			to[x] = row[x];
}

/* The row of the upper layer that a squashed picture shows at y, or -1. */
static int scene_source_row(const struct splash_scene *s, int y, int centre,
			    int scale)
{
	int row = ((y - centre) * 2000 + scale + 8192 * scale) / (2 * scale) -
		  4096 + centre;

	return row >= 0 && row < s->height ? row : -1;
}

/*
 * Decode the next frame into out, height rows of stride bytes. What did not
 * change is taken from the out of the call before, which must still be there.
 */
bool splash_scene_next(struct splash_scene *s, splash_read_t read, void *from,
		       u8 *out)
{
	size_t bytes = s->stride * s->height, x;
	unsigned int first = 0, rows = 0, centre = 0, scale = 0;
	u8 head[1];
	int y, i, discs;

	if (!read(from, head, 1))
		return false;
	if (head[0] & SCENE_SQUASH) {
		u8 squash[8];

		if (!read(from, squash, sizeof(squash)))
			return false;
		first = get_unaligned_le16(squash);
		rows = get_unaligned_le16(squash + 2);
		centre = get_unaligned_le16(squash + 4);
		scale = get_unaligned_le16(squash + 6);
		if (!rows || rows > s->height || first > s->height || !scale ||
		    scale > 1000 || centre >= s->height)
			return false;
	}

	if (!scene_read_rows(s, read, from, s->lower.plate, s->lower.moved))
		return false;
	discs = scene_read_discs(s, read, from);
	if (discs < 0)
		return false;
	scene_light_up(s, &s->lower, discs);

	if (!scene_read_rows(s, read, from, s->upper.plate, s->upper.moved))
		return false;
	scene_light_up(s, &s->upper, 0);

	if (!scene_read_rows(s, read, from, s->text, s->stale) ||
	    !scene_read_rows(s, read, from, s->fix, s->stale))
		return false;

	if (head[0] & SCENE_SQUASH)
		scene_squash(s, out, first, rows);
	else if (head[0] & SCENE_BLANK)
		memset(out, 0, bytes);
	if (head[0] || !s->last)
		memset(s->stale, 1, s->height);

	discs = scene_read_discs(s, read, from);
	if (discs < 0)
		return false;
	scene_mark_discs(s, s->stale, discs);

	for (y = 0; y < s->height; y++) {
		u8 *to = out + y * s->stride;
		int row = rows ? scene_source_row(s, y, centre, scale) : y;

		if (!s->stale[y]) {
			memcpy(to, s->last + y * s->stride, s->stride);
			continue;
		}
		if (!head[0])
			memcpy(to, s->lower.glow + y * s->stride, s->stride);
		if (row < 0 || (head[0] & SCENE_BLANK))
			continue;
		scene_lighten(to, s->upper.glow + row * s->stride, s->stride);
		scene_lighten(to, s->text + row * s->stride, s->stride);
	}
	for (i = 0; i < discs; i++)
		scene_disc(s, out, s->spare + i * SCENE_DISC, true);
	for (y = 0; y < s->height; y++) {
		u8 *to = out + y * s->stride;
		const u8 *fix = s->fix + y * s->stride;

		if (!s->stale[y] || !memchr_inv(fix, 0, s->stride))
			continue;
		for (x = 0; x < s->stride; x++)
			to[x] ^= fix[x];
	}

	memset(s->stale, 0, s->height);
	scene_mark_discs(s, s->stale, discs);
	s->last = head[0] ? NULL : out;
	return true;
}

static void scene_free_light(struct scene_light *l)
{
	kvfree(l->plate);
	kvfree(l->drawn);
	kvfree(l->spread);
	kvfree(l->glow);
	kvfree(l->moved);
}

void splash_scene_free(struct splash_scene *s)
{
	if (!s)
		return;
	scene_free_light(&s->lower);
	scene_free_light(&s->upper);
	kvfree(s->text);
	kvfree(s->fix);
	kvfree(s->spare);
	kvfree(s->next);
	kvfree(s->stale);
	kvfree(s->dirty);
	kvfree(s->reach);
	kvfree(s);
}

static bool scene_alloc_light(struct scene_light *l, size_t bytes)
{
	l->plate = kvzalloc(bytes, GFP_KERNEL);
	l->drawn = kvzalloc(bytes, GFP_KERNEL);
	l->spread = kvzalloc(bytes, GFP_KERNEL);
	l->glow = kvzalloc(bytes, GFP_KERNEL);
	l->moved = kvzalloc(SPLASH_MAX_SIDE, GFP_KERNEL);
	return l->plate && l->drawn && l->spread && l->glow && l->moved;
}

struct splash_scene *splash_scene_alloc(unsigned int width, unsigned int height)
{
	static const u8 tint[3] = { 215, 220, 225 };
	struct splash_scene *s;
	unsigned int v, c, tone;
	size_t bytes;

	if (width < 64 || height < 64 || width > SPLASH_MAX_SIDE ||
	    height > SPLASH_MAX_SIDE)
		return NULL;
	s = kvzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return NULL;

	s->width = width;
	s->height = height;
	s->block = DIV_ROUND_UP(width, 64);
	s->stride = width * 3;
	bytes = s->stride * height;
	s->text = kvzalloc(bytes, GFP_KERNEL);
	s->fix = kvzalloc(bytes, GFP_KERNEL);
	s->spare = kvzalloc(bytes, GFP_KERNEL);
	s->next = kvzalloc(bytes, GFP_KERNEL);
	s->stale = kvzalloc(SPLASH_MAX_SIDE, GFP_KERNEL);
	s->dirty = kvcalloc(height, sizeof(*s->dirty), GFP_KERNEL);
	s->reach = kvcalloc(height, sizeof(*s->reach), GFP_KERNEL);
	if (!scene_alloc_light(&s->lower, bytes) ||
	    !scene_alloc_light(&s->upper, bytes) || !s->text || !s->fix ||
	    !s->spare || !s->next || !s->stale || !s->dirty || !s->reach) {
		splash_scene_free(s);
		return NULL;
	}

	/* sigma 6; (pixel + blur) / 1.35, every fourth row tinted */
	s->lower.radius = 5;
	s->lower.weight = 1407878;
	s->lower.edges = 645279;
	s->lower.own = 1;
	s->lower.blur = 1;
	s->lower.period = 4;
	s->lower.phase = 0;
	/* sigma 5; pixel + 0.8 blur, every other row at 88 per cent */
	s->upper.radius = 4;
	s->upper.weight = 1694668;
	s->upper.edges = 762602;
	s->upper.own = 5;
	s->upper.blur = 4;
	s->upper.period = 2;
	s->upper.phase = 1;
	for (c = 0; c < 3; c++)
		for (v = 0; v < ARRAY_SIZE(s->lower.tone[0][0]); v++) {
			tone = min(v * 20 / 27, 255U);
			s->lower.tone[0][c][v] = tone;
			s->lower.tone[1][c][v] = tone * tint[c] / 255;
			tone = v < 30 ? 0 : min(v, 1275U);
			s->upper.tone[0][c][v] = tone / 5;
			s->upper.tone[1][c][v] = tone * 88 / 500;
		}
	return s;
}

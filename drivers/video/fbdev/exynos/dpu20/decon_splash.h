/*
 * Copyright (c) 2026 FrEeRuNnEr4EvEr
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */
#ifndef __DECON_SPLASH_H__
#define __DECON_SPLASH_H__

#include <linux/types.h>

#define SPLASH_MAX_SIDE 2048

struct splash_scene;

/* Fetch the next bytes of the animation; false if there are none. */
typedef bool (*splash_read_t)(void *from, void *to, size_t bytes);

struct splash_scene *splash_scene_alloc(unsigned int width, unsigned int height);
void splash_scene_free(struct splash_scene *scene);
/*
 * Decode the next frame into out, as packed RGB. The out of the call before
 * must still hold its frame.
 */
bool splash_scene_next(struct splash_scene *scene, splash_read_t read, void *from,
		       u8 *out);

#endif

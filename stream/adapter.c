/*
 * Copyright 2026 cmus Contributors
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 */

#include "provider.h"
#include "../cache.h"
#include "../keyval.h"
#include "../play_queue.h"
#include "../pl.h"
#include "../lib.h"
#include "../xmalloc.h"

#include <string.h>

struct track_info *stream_node_to_ti(const struct source_node *n)
{
	if (!n || n->kind != SOURCE_TRACK || !n->id)
		return NULL;

	GROWING_KEYVALS(c);
	if (n->title && n->title[0])
		keyvals_add(&c, "title", xstrdup(n->title));
	if (n->artist && n->artist[0])
		keyvals_add(&c, "artist", xstrdup(n->artist));
	if (n->album && n->album[0])
		keyvals_add(&c, "album", xstrdup(n->album));
	keyvals_terminate(&c);

	struct track_info *ti = track_info_new(n->id);
	ti->duration = n->duration;
	ti->bitrate = -1;
	ti->mtime = -1;
	ti->media_kind = n->media_kind;
	track_info_set_comments(ti, c.keyvals);

	cache_lock();
	cache_put_ti(ti);
	cache_unlock();

	return ti;
}

void stream_play_node(const struct source_node *n)
{
	struct track_info *ti = stream_node_to_ti(n);
	if (!ti)
		return;
	stream_play_track(ti);
}

void stream_add_node_to_queue(const struct source_node *n)
{
	struct track_info *ti = stream_node_to_ti(n);
	if (!ti)
		return;
	play_queue_append(ti, NULL);
	track_info_unref(ti);
}

void stream_add_node_to_playlist(const struct source_node *n)
{
	struct track_info *ti = stream_node_to_ti(n);
	if (!ti)
		return;
	pl_add_track_to_marked_pl(ti);
	track_info_unref(ti);
}

void stream_add_node_to_library(const struct source_node *n)
{
	struct track_info *ti = stream_node_to_ti(n);
	if (!ti)
		return;
	lib_add_track(ti, NULL);
	track_info_unref(ti);
}

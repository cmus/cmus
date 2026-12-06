/*
 * Copyright 2026 cmus Contributors
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 */

#include "provider.h"
#include "../player.h"
#include "../cache.h"
#include "../ui_curses.h"
#include "../xmalloc.h"
#include "../debug.h"
#include "../locking.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct resolve_cache_entry {
	struct list_head node;
	char *canonical_url;
	struct stream_resolved res;
};

static LIST_HEAD(resolve_cache);
static pthread_mutex_t resolve_cache_mutex = CMUS_MUTEX_INITIALIZER;
static _Atomic uint64_t pending_play_gen = ATOMIC_VAR_INIT(0);

static void resolve_copy(const struct stream_resolved *src, struct stream_resolved *dst)
{
	memset(dst, 0, sizeof(*dst));
	dst->url = src->url ? xstrdup(src->url) : NULL;
	dst->headers = src->headers ? keyvals_dup(src->headers) : NULL;
	dst->expires = src->expires;
	dst->title = src->title ? xstrdup(src->title) : NULL;
	dst->artist = src->artist ? xstrdup(src->artist) : NULL;
	dst->album = src->album ? xstrdup(src->album) : NULL;
	dst->duration = src->duration;
	dst->media_kind = src->media_kind;
	dst->has_media_kind = src->has_media_kind;
}

static void resolve_cache_entry_free(struct resolve_cache_entry *e)
{
	free(e->canonical_url);
	stream_resolved_clear(&e->res);
	free(e);
}

void stream_resolve_cache_clear(void)
{
	struct resolve_cache_entry *e, *tmp;

	cmus_mutex_lock(&resolve_cache_mutex);
	list_for_each_entry_safe(e, tmp, &resolve_cache, node) {
		list_del(&e->node);
		resolve_cache_entry_free(e);
	}
	cmus_mutex_unlock(&resolve_cache_mutex);
}

void stream_resolve_cache_invalidate(const char *canonical_url)
{
	struct resolve_cache_entry *e, *tmp;

	if (!canonical_url)
		return;

	cmus_mutex_lock(&resolve_cache_mutex);
	list_for_each_entry_safe(e, tmp, &resolve_cache, node) {
		if (strcmp(e->canonical_url, canonical_url) == 0) {
			list_del(&e->node);
			resolve_cache_entry_free(e);
			break;
		}
	}
	cmus_mutex_unlock(&resolve_cache_mutex);
}

void stream_resolve_cache_put(const char *canonical_url,
		const struct stream_resolved *res)
{
	struct resolve_cache_entry *e, *tmp;

	if (!canonical_url || !res || !res->url)
		return;

	cmus_mutex_lock(&resolve_cache_mutex);
	list_for_each_entry_safe(e, tmp, &resolve_cache, node) {
		if (strcmp(e->canonical_url, canonical_url) == 0) {
			list_del(&e->node);
			resolve_cache_entry_free(e);
			break;
		}
	}

	e = xnew0(struct resolve_cache_entry, 1);
	e->canonical_url = xstrdup(canonical_url);
	resolve_copy(res, &e->res);
	if (e->res.expires <= 0) {
		int ttl = stream_resolve_cache_ttl > 0 ? stream_resolve_cache_ttl : 3600;
		e->res.expires = time(NULL) + ttl;
	}
	list_add_tail(&e->node, &resolve_cache);
	cmus_mutex_unlock(&resolve_cache_mutex);
}

bool stream_resolve_cache_get(const char *canonical_url,
		struct stream_resolved *out)
{
	struct resolve_cache_entry *e, *tmp;
	time_t now = time(NULL);
	bool found = false;

	if (!canonical_url)
		return false;

	cmus_mutex_lock(&resolve_cache_mutex);
	list_for_each_entry_safe(e, tmp, &resolve_cache, node) {
		if (strcmp(e->canonical_url, canonical_url) == 0) {
			/* Keep a 30s safety margin before expiry */
			if (e->res.expires > now + 30) {
				resolve_copy(&e->res, out);
				found = true;
			} else {
				list_del(&e->node);
				resolve_cache_entry_free(e);
			}
			break;
		}
	}
	cmus_mutex_unlock(&resolve_cache_mutex);
	return found;
}

bool stream_url_needs_resolve(const char *url)
{
	return stream_provider_match_url(url, NULL, NULL);
}

static char *last_err_line(const char *buf)
{
	if (!buf || !buf[0])
		return NULL;
	const char *end = buf + strlen(buf);
	while (end > buf && (end[-1] == '\n' || end[-1] == '\r' || end[-1] == ' '))
		end--;
	if (end == buf)
		return NULL;
	const char *start = end;
	while (start > buf && start[-1] != '\n')
		start--;
	return xstrndup(start, end - start);
}

int stream_resolve_sync(const char *url, bool force_refresh,
		struct stream_resolved *out, char **err_out)
{
	char *exec_path = NULL;
	char *stdout_buf = NULL;
	char *stderr_buf = NULL;

	memset(out, 0, sizeof(*out));
	out->duration = -1;
	if (err_out)
		*err_out = NULL;

	if (!force_refresh && stream_resolve_cache_get(url, out))
		return 0;

	if (!stream_provider_match_url(url, &exec_path, NULL)) {
		if (err_out)
			*err_out = xstrdup("no resolver provider matches URL");
		return -1;
	}

	char *argv[] = { exec_path, (char *)"resolve", (char *)url, NULL };
	int rc = stream_exec_sync(argv, stream_timeout, -1, &stdout_buf, &stderr_buf);
	free(exec_path);

	if (stderr_buf && stderr_buf[0])
		d_print("stream resolve stderr: %s\n", stderr_buf);

	if (rc != 0 || !stdout_buf) {
		if (err_out) {
			char *last = last_err_line(stderr_buf);
			*err_out = last ? last : xstrdup("failed to resolve URL");
		}
		free(stdout_buf);
		free(stderr_buf);
		return -1;
	}

	rc = stream_parse_resolve(stdout_buf, out);
	free(stdout_buf);
	free(stderr_buf);
	if (rc != 0) {
		if (err_out)
			*err_out = xstrdup("resolver returned invalid output");
		return -1;
	}

	stream_resolve_cache_put(url, out);
	return 0;
}

void stream_cancel_pending_play(void)
{
	atomic_fetch_add_explicit(&pending_play_gen, 1, memory_order_relaxed);
}

static void on_resolve_for_play(uint64_t gen, struct track_info *ti,
		struct stream_resolved *res, const char *err_msg, void *opaque)
{
	uint64_t expected = (uint64_t)(uintptr_t)opaque;
	uint64_t cur = atomic_load_explicit(&pending_play_gen, memory_order_relaxed);

	if (expected != cur)
		return;

	if (!res || !res->url) {
		error_msg("Stream resolve failed: %s",
				err_msg ? err_msg : "unknown error");
		return;
	}

	if (res->has_media_kind)
		ti->media_kind = res->media_kind;
	if (res->duration > 0 && ti->duration <= 0)
		ti->duration = res->duration;

	track_info_ref(ti);
	player_play_file_resolved(ti, res->url, res->headers);
}

void stream_play_track(struct track_info *ti)
{
	if (!ti)
		return;

	uint64_t my_gen = atomic_fetch_add_explicit(&pending_play_gen, 1, memory_order_relaxed) + 1;

	if (!stream_url_needs_resolve(ti->filename)) {
		player_play_file_resolved(ti, NULL, NULL);
		return;
	}

	struct stream_resolved cached;
	if (stream_resolve_cache_get(ti->filename, &cached)) {
		if (cached.has_media_kind)
			ti->media_kind = cached.media_kind;
		if (cached.duration > 0 && ti->duration <= 0)
			ti->duration = cached.duration;
		player_play_file_resolved(ti, cached.url, cached.headers);
		stream_resolved_clear(&cached);
		return;
	}

	info_msg("Resolving stream URL...");
	stream_request_resolve(ti, false, on_resolve_for_play,
			(void *)(uintptr_t)my_gen);
	/* stream_request_resolve took its own ref; drop the caller's ownership ref */
	track_info_unref(ti);
}

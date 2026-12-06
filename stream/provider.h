/*
 * Copyright 2026 cmus Contributors
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 */

#ifndef CMUS_STREAM_PROVIDER_H
#define CMUS_STREAM_PROVIDER_H

#include "../list.h"
#include "../keyval.h"
#include "../track_info.h"

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#define STREAM_PROTOCOL_VERSION 1

enum source_provider_caps {
	SOURCE_CAP_BROWSE  = 1 << 0,
	SOURCE_CAP_SEARCH  = 1 << 1,
	SOURCE_CAP_RESOLVE = 1 << 2,
};

enum source_node_kind {
	SOURCE_DIR,
	SOURCE_TRACK,
	SOURCE_MORE,
};

struct source_node {
	struct list_head node;
	enum source_node_kind kind;
	char *id;          /* opaque dir/cursor id or canonical track URL */
	char *title;
	char *subtitle;    /* right-aligned dir info or pagination label */
	char *artist;      /* track only */
	char *album;       /* track only */
	int duration;      /* seconds, -1 unknown */
	uint8_t media_kind;
};

struct source_provider {
	struct list_head node;
	char *name;
	char *title;
	char *exec_path;
	unsigned int caps;
	char **url_matches;
};

struct stream_resolved {
	char *url;
	struct keyval *headers;
	time_t expires;
	char *title;
	char *artist;
	char *album;
	int duration;
	uint8_t media_kind;
	bool has_media_kind;
};

extern int stream_fd;
extern char *stream_provider_dir;
extern int stream_timeout;
extern int stream_resolve_cache_ttl;

/* Lifecycle */
void stream_init(void);
void stream_exit(void);
void stream_handle_events(void);

/* Provider registry */
void stream_providers_reload(void);
void stream_providers_free(void);
int stream_providers_copy_snapshot(struct list_head *out_nodes);
bool stream_provider_get_exec(const char *name, char **exec_path_out,
		unsigned int *caps_out, char **title_out);
bool stream_provider_match_url(const char *url, char **exec_path_out,
		char **name_out);

/* Node helpers */
struct source_node *source_node_new(enum source_node_kind kind);
struct source_node *source_node_dup(const struct source_node *src);
void source_node_free(struct source_node *n);
void source_node_list_free(struct list_head *head);

/* Protocol v1 parsers */
int stream_parse_items(const char *data, struct list_head *out);
int stream_parse_resolve(const char *data, struct stream_resolved *out);
void stream_resolved_clear(struct stream_resolved *res);

/* Subprocess runner */
int stream_exec_sync(char *const argv[], int timeout_sec, int cancel_fd,
		char **stdout_out, char **stderr_out);

typedef void (*stream_list_cb)(uint64_t gen, struct list_head *nodes,
		const char *err_msg, void *opaque);
typedef void (*stream_resolve_cb)(uint64_t gen, struct track_info *ti,
		struct stream_resolved *res, const char *err_msg, void *opaque);

uint64_t stream_request_browse(const char *provider_name, const char *node_id,
		stream_list_cb cb, void *opaque);
uint64_t stream_request_search(const char *provider_name, const char *query,
		const char *cursor_id, stream_list_cb cb, void *opaque);
uint64_t stream_request_resolve(struct track_info *ti, bool force_refresh,
		stream_resolve_cb cb, void *opaque);
void stream_cancel_interactive(void);

/* Resolve cache & playback integration */
bool stream_url_needs_resolve(const char *url);
int stream_resolve_sync(const char *url, bool force_refresh,
		struct stream_resolved *out, char **err_out);
void stream_resolve_cache_put(const char *canonical_url,
		const struct stream_resolved *res);
bool stream_resolve_cache_get(const char *canonical_url,
		struct stream_resolved *out);
void stream_resolve_cache_invalidate(const char *canonical_url);
void stream_resolve_cache_clear(void);

/* High-level playback / adapter */
void stream_play_track(struct track_info *ti);
void stream_cancel_pending_play(void);
struct track_info *stream_node_to_ti(const struct source_node *n);
void stream_play_node(const struct source_node *n);
void stream_add_node_to_queue(const struct source_node *n);
void stream_add_node_to_playlist(const struct source_node *n);
void stream_add_node_to_library(const struct source_node *n);

#endif

/*
 * Copyright 2026 cmus Contributors
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 */

#ifndef CMUS_SOURCE_VIEW_H
#define CMUS_SOURCE_VIEW_H

#include "window.h"
#include "search.h"
#include "stream/provider.h"

#include <stddef.h>

enum source_add_target {
	SOURCE_ADD_LIBRARY,
	SOURCE_ADD_PLAYLIST,
	SOURCE_ADD_QUEUE_APPEND,
	SOURCE_ADD_QUEUE_PREPEND,
};

extern struct window *source_win;
extern struct searchable *source_searchable;

static inline struct source_node *iter_to_source_node(const struct iter *iter)
{
	return iter->data1;
}

void source_view_init(void);
void source_view_exit(void);
void source_view_open(const char *provider, const char *node_id);
void source_view_search(const char *provider, const char *query);
void source_view_enter(void);
void source_view_up(void);
void source_view_reload(void);
void source_view_search_prompt(void);
void source_view_add_selected(enum source_add_target target, int advance);
void source_view_format_title(char *buf, size_t size);

#endif

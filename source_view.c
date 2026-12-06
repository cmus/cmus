/*
 * Copyright 2026 cmus Contributors
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 */

#include "source_view.h"
#include "cmdline.h"
#include "ui_curses.h"
#include "options.h"
#include "play_queue.h"
#include "pl.h"
#include "lib.h"
#include "misc.h"
#include "uchar.h"
#include "xmalloc.h"
#include "xstrjoin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_SOURCE_DEPTH 32

struct source_crumb {
	char *provider_name;
	char *provider_title;
	char *node_id;      /* NULL = provider root */
	char *label;
	char *search_query; /* non-NULL if this frame is search results */
	int saved_sel;
};

struct source_dir_add_ctx {
	enum source_add_target target;
	char *dir_title;
};

struct window *source_win;
struct searchable *source_searchable;

static LIST_HEAD(source_head);
static int source_nr_items = 0;

static struct source_crumb stack[MAX_SOURCE_DEPTH];
static int stack_depth = 0;

static bool source_loading = false;
static uint64_t active_list_gen = 0;
static bool pending_append_more = false;
static int pending_restore_sel = -1;

static GENERIC_ITER_PREV(source_get_prev, struct source_node, node)
static GENERIC_ITER_NEXT(source_get_next, struct source_node, node)

static void crumb_clear(struct source_crumb *c)
{
	free(c->provider_name);
	free(c->provider_title);
	free(c->node_id);
	free(c->label);
	free(c->search_query);
	memset(c, 0, sizeof(*c));
}

static void stack_clear(void)
{
	for (int i = 0; i < stack_depth; i++)
		crumb_clear(&stack[i]);
	stack_depth = 0;
}

static int get_selected_index(void)
{
	struct iter sel;
	struct source_node *n;
	int idx = 0;

	if (!window_get_sel(source_win, &sel))
		return 0;
	struct source_node *target = iter_to_source_node(&sel);
	list_for_each_entry(n, &source_head, node) {
		if (n == target)
			return idx;
		idx++;
	}
	return 0;
}

static void select_index(int target_idx)
{
	struct source_node *n;
	int idx = 0;

	if (target_idx < 0)
		target_idx = 0;

	list_for_each_entry(n, &source_head, node) {
		if (idx == target_idx) {
			struct iter iter = {
				.data0 = &source_head,
				.data1 = n,
				.data2 = NULL
			};
			window_set_sel(source_win, &iter);
			return;
		}
		idx++;
	}
}

static void source_clear_list(void)
{
	source_node_list_free(&source_head);
	source_nr_items = 0;
	window_set_contents(source_win, &source_head);
	window_changed(source_win);
}

static void load_root_providers(int restore_idx)
{
	stream_cancel_interactive();
	active_list_gen = 0;
	source_loading = false;
	pending_append_more = false;
	pending_restore_sel = -1;

	source_node_list_free(&source_head);
	source_nr_items = stream_providers_copy_snapshot(&source_head);
	window_set_contents(source_win, &source_head);
	if (restore_idx > 0)
		select_index(restore_idx);
	window_changed(source_win);
}

static int source_search_get_current(void *data, struct iter *iter,
		enum search_direction dir)
{
	return window_get_sel(source_win, iter);
}

static int source_search_matches(void *data, struct iter *iter, const char *text)
{
	struct source_node *n = iter_to_source_node(iter);
	char **words = get_words(text);
	int matched = 0;

	for (size_t i = 0; words[i]; i++) {
		matched = 1;
		bool ok = false;
		if (n->title && u_strcasestr_base(n->title, words[i]))
			ok = true;
		else if (n->artist && u_strcasestr_base(n->artist, words[i]))
			ok = true;
		else if (n->album && u_strcasestr_base(n->album, words[i]))
			ok = true;
		else if (n->subtitle && u_strcasestr_base(n->subtitle, words[i]))
			ok = true;
		if (!ok) {
			matched = 0;
			break;
		}
	}
	free_str_array(words);
	if (matched)
		window_set_sel(source_win, iter);
	return matched;
}

static const struct searchable_ops source_search_ops = {
	.get_prev = source_get_prev,
	.get_next = source_get_next,
	.get_current = source_search_get_current,
	.matches = source_search_matches,
};

static void on_list_loaded(uint64_t gen, struct list_head *nodes,
		const char *err_msg, void *opaque)
{
	if (gen != active_list_gen)
		return;

	source_loading = false;

	if (err_msg) {
		pending_append_more = false;
		pending_restore_sel = -1;
		error_msg("Source error: %s", err_msg);
		window_changed(source_win);
		return;
	}

	if (pending_append_more) {
		int prev_sel = get_selected_index();
		/* Remove trailing SOURCE_MORE row before appending */
		struct source_node *n, *tmp;
		list_for_each_entry_safe(n, tmp, &source_head, node) {
			if (n->kind == SOURCE_MORE) {
				list_del(&n->node);
				source_node_free(n);
				if (source_nr_items > 0)
					source_nr_items--;
			}
		}
		while (!list_empty(nodes)) {
			struct list_head *item = nodes->next;
			list_del(item);
			list_add_tail(item, &source_head);
			source_nr_items++;
		}
		pending_append_more = false;
		window_set_contents(source_win, &source_head);
		select_index(prev_sel);
		window_changed(source_win);
		return;
	}

	source_node_list_free(&source_head);
	source_nr_items = 0;
	while (!list_empty(nodes)) {
		struct list_head *item = nodes->next;
		list_del(item);
		list_add_tail(item, &source_head);
		source_nr_items++;
	}

	window_set_contents(source_win, &source_head);
	if (pending_restore_sel > 0)
		select_index(pending_restore_sel);
	pending_restore_sel = -1;
	window_changed(source_win);
}

static void fetch_top_frame(int restore_sel)
{
	if (stack_depth == 0) {
		load_root_providers(restore_sel);
		return;
	}

	struct source_crumb *top = &stack[stack_depth - 1];
	pending_append_more = false;
	pending_restore_sel = restore_sel;
	source_clear_list();
	source_loading = true;
	window_changed(source_win);

	if (top->search_query) {
		active_list_gen = stream_request_search(top->provider_name,
				top->search_query, NULL, on_list_loaded, NULL);
	} else {
		active_list_gen = stream_request_browse(top->provider_name,
				top->node_id, on_list_loaded, NULL);
	}
	if (active_list_gen == 0) {
		source_loading = false;
		error_msg("Source '%s' does not support this operation",
				top->provider_name);
		window_changed(source_win);
	}
}

void source_view_init(void)
{
	struct iter iter;

	source_win = window_new(source_get_prev, source_get_next);
	window_set_contents(source_win, &source_head);

	iter.data0 = &source_head;
	iter.data1 = NULL;
	iter.data2 = NULL;
	source_searchable = searchable_new(NULL, &iter, &source_search_ops);

	load_root_providers(0);
}

void source_view_exit(void)
{
	stack_clear();
	source_node_list_free(&source_head);
	if (source_searchable)
		searchable_free(source_searchable);
	if (source_win)
		window_free(source_win);
}

void source_view_open(const char *provider, const char *node_id)
{
	unsigned int caps = 0;
	char *title = NULL;

	if (!provider || !provider[0]) {
		stack_clear();
		load_root_providers(0);
		return;
	}

	if (!stream_provider_get_exec(provider, NULL, &caps, &title)) {
		error_msg("Unknown source provider: %s", provider);
		return;
	}

	if (!(caps & SOURCE_CAP_BROWSE)) {
		free(title);
		if (caps & SOURCE_CAP_SEARCH) {
			char *prompt = xstrjoin("source-search ", provider, " ");
			cmdline_set_text(prompt);
			free(prompt);
			enter_command_mode();
			return;
		}
		error_msg("Provider '%s' does not support browse", provider);
		return;
	}

	stack_clear();
	struct source_crumb *c = &stack[stack_depth++];
	c->provider_name = xstrdup(provider);
	c->provider_title = title;
	c->node_id = (node_id && node_id[0]) ? xstrdup(node_id) : NULL;
	c->label = (node_id && node_id[0]) ? xstrdup(node_id) : xstrdup(c->provider_title);
	fetch_top_frame(0);
}

void source_view_search(const char *provider, const char *query)
{
	unsigned int caps = 0;
	char *title = NULL;

	if (!provider || !provider[0] || !query || !query[0]) {
		error_msg("usage: source-search <provider> <query>");
		return;
	}

	if (!stream_provider_get_exec(provider, NULL, &caps, &title)) {
		error_msg("Unknown source provider: %s", provider);
		return;
	}

	if (!(caps & SOURCE_CAP_SEARCH)) {
		free(title);
		error_msg("Provider '%s' does not support search", provider);
		return;
	}

	if (stack_depth > 0 && stack[stack_depth - 1].search_query &&
			strcmp(stack[stack_depth - 1].provider_name, provider) == 0) {
		/* Replace current search frame in place */
		free(stack[stack_depth - 1].search_query);
		stack[stack_depth - 1].search_query = xstrdup(query);
		free(title);
	} else {
		if (stack_depth > 0)
			stack[stack_depth - 1].saved_sel = get_selected_index();
		if (stack_depth >= MAX_SOURCE_DEPTH)
			stack_clear();
		struct source_crumb *c = &stack[stack_depth++];
		c->provider_name = xstrdup(provider);
		c->provider_title = title;
		c->label = xstrdup(c->provider_title);
		c->search_query = xstrdup(query);
	}
	fetch_top_frame(0);
}

void source_view_search_prompt(void)
{
	const char *prov = NULL;
	unsigned int caps = 0;

	if (stack_depth > 0) {
		prov = stack[stack_depth - 1].provider_name;
	} else {
		struct iter sel;
		if (window_get_sel(source_win, &sel)) {
			struct source_node *n = iter_to_source_node(&sel);
			if (n && n->kind == SOURCE_DIR)
				prov = n->id;
		}
	}

	if (!prov) {
		cmdline_set_text("source-search ");
		enter_command_mode();
		return;
	}

	if (!stream_provider_get_exec(prov, NULL, &caps, NULL)) {
		error_msg("Unknown source provider: %s", prov);
		return;
	}
	if (!(caps & SOURCE_CAP_SEARCH)) {
		error_msg("Provider '%s' does not support search", prov);
		return;
	}

	char *prompt = xstrjoin("source-search ", prov, " ");
	cmdline_set_text(prompt);
	free(prompt);
	enter_command_mode();
}

void source_view_enter(void)
{
	struct iter sel;

	if (!window_get_sel(source_win, &sel))
		return;

	struct source_node *n = iter_to_source_node(&sel);
	if (!n)
		return;

	if (stack_depth == 0) {
		/* Selecting a provider at root */
		unsigned int caps = 0;
		char *title = NULL;

		if (!stream_provider_get_exec(n->id, NULL, &caps, &title))
			return;

		if (!(caps & SOURCE_CAP_BROWSE)) {
			free(title);
			if (caps & SOURCE_CAP_SEARCH) {
				char *prompt = xstrjoin("source-search ", n->id, " ");
				cmdline_set_text(prompt);
				free(prompt);
				enter_command_mode();
			} else {
				error_msg("Provider '%s' has no browse or search capability", n->id);
			}
			return;
		}

		struct source_crumb *c = &stack[stack_depth++];
		c->provider_name = xstrdup(n->id);
		c->provider_title = title;
		c->node_id = NULL;
		c->label = xstrdup(c->provider_title);
		c->saved_sel = get_selected_index();
		fetch_top_frame(0);
		return;
	}

	if (n->kind == SOURCE_DIR) {
		if (stack_depth >= MAX_SOURCE_DEPTH) {
			error_msg("Maximum browse depth reached");
			return;
		}
		struct source_crumb *parent = &stack[stack_depth - 1];
		parent->saved_sel = get_selected_index();

		struct source_crumb *c = &stack[stack_depth++];
		c->provider_name = xstrdup(parent->provider_name);
		c->provider_title = xstrdup(parent->provider_title);
		c->node_id = xstrdup(n->id);
		c->label = xstrdup(n->title);
		fetch_top_frame(0);
	} else if (n->kind == SOURCE_TRACK) {
		stream_play_node(n);
	} else if (n->kind == SOURCE_MORE) {
		struct source_crumb *top = &stack[stack_depth - 1];
		pending_append_more = true;
		source_loading = true;
		window_changed(source_win);
		if (top->search_query) {
			active_list_gen = stream_request_search(top->provider_name,
					top->search_query, n->id, on_list_loaded, NULL);
		} else {
			active_list_gen = stream_request_browse(top->provider_name,
					n->id, on_list_loaded, NULL);
		}
	}
}

void source_view_up(void)
{
	if (stack_depth == 0)
		return;

	int root_saved = stack[0].saved_sel;
	crumb_clear(&stack[stack_depth - 1]);
	stack_depth--;

	if (stack_depth == 0) {
		load_root_providers(root_saved);
	} else {
		int restore = stack[stack_depth - 1].saved_sel;
		fetch_top_frame(restore);
	}
}

void source_view_reload(void)
{
	stream_providers_reload();
	if (stack_depth == 0) {
		load_root_providers(get_selected_index());
	} else {
		fetch_top_frame(get_selected_index());
	}
}

static void add_track_to_target(const struct source_node *n,
		enum source_add_target target)
{
	struct track_info *ti = stream_node_to_ti(n);
	if (!ti)
		return;

	switch (target) {
	case SOURCE_ADD_LIBRARY:
		lib_add_track(ti, NULL);
		break;
	case SOURCE_ADD_PLAYLIST:
		pl_add_track_to_marked_pl(ti);
		break;
	case SOURCE_ADD_QUEUE_APPEND:
		play_queue_append(ti, NULL);
		break;
	case SOURCE_ADD_QUEUE_PREPEND:
		play_queue_prepend(ti, NULL);
		break;
	}
	track_info_unref(ti);
}

static void on_dir_add_loaded(uint64_t gen, struct list_head *nodes,
		const char *err_msg, void *opaque)
{
	struct source_dir_add_ctx *ctx = opaque;
	int added = 0;

	if (err_msg) {
		error_msg("Source add failed: %s", err_msg);
	} else if (ctx->target == SOURCE_ADD_QUEUE_PREPEND) {
		struct source_node *n;
		list_for_each_entry_reverse(n, nodes, node) {
			if (n->kind == SOURCE_TRACK) {
				add_track_to_target(n, ctx->target);
				added++;
			}
		}
	} else {
		struct source_node *n;
		list_for_each_entry(n, nodes, node) {
			if (n->kind == SOURCE_TRACK) {
				add_track_to_target(n, ctx->target);
				added++;
			}
		}
	}

	if (!err_msg) {
		if (added > 0)
			info_msg("Added %d tracks from %s", added, ctx->dir_title);
		else
			info_msg("No direct tracks in %s (open it first)", ctx->dir_title);
	}

	free(ctx->dir_title);
	free(ctx);
}

void source_view_add_selected(enum source_add_target target, int advance)
{
	struct iter sel;

	if (!window_get_sel(source_win, &sel))
		return;

	struct source_node *n = iter_to_source_node(&sel);
	if (!n)
		return;

	if (n->kind == SOURCE_TRACK) {
		add_track_to_target(n, target);
		if (advance)
			window_down(source_win, 1);
	} else if (n->kind == SOURCE_DIR && stack_depth > 0) {
		struct source_crumb *top = &stack[stack_depth - 1];
		struct source_dir_add_ctx *ctx = xnew(struct source_dir_add_ctx, 1);
		ctx->target = target;
		ctx->dir_title = xstrdup(n->title);
		info_msg("Loading tracks from %s...", n->title);
		if (stream_request_browse(top->provider_name, n->id,
				on_dir_add_loaded, ctx) == 0) {
			free(ctx->dir_title);
			free(ctx);
			error_msg("Provider '%s' does not support browse", top->provider_name);
			return;
		}
		if (advance)
			window_down(source_win, 1);
	}
}

void source_view_format_title(char *buf, size_t size)
{
	char path[1024];
	size_t off = 0;

	off += snprintf(path + off, sizeof(path) - off, "Sources");
	for (int i = 0; i < stack_depth && off < sizeof(path) - 1; i++) {
		if (stack[i].search_query) {
			off += snprintf(path + off, sizeof(path) - off,
					" / %s [search: %s]",
					stack[i].provider_title,
					stack[i].search_query);
		} else {
			off += snprintf(path + off, sizeof(path) - off,
					" / %s", stack[i].label);
		}
	}

	if (source_loading) {
		snprintf(buf, size, "%s (loading...)", path);
	} else if (stack_depth == 0 && source_nr_items == 0) {
		snprintf(buf, size, "%s (no providers found)", path);
	} else {
		snprintf(buf, size, "%s - %d items", path, source_nr_items);
	}
}

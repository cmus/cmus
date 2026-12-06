/*
 * Copyright 2026 cmus Contributors
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 */

#include "provider.h"
#include "../misc.h"
#include "../xmalloc.h"
#include "../xstrjoin.h"
#include "../debug.h"
#include "../locking.h"
#include "../utils.h"

#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

char *stream_provider_dir = NULL;
int stream_timeout = 15;
int stream_resolve_cache_ttl = 3600;

static LIST_HEAD(provider_head);
static pthread_mutex_t provider_mutex = CMUS_MUTEX_INITIALIZER;

#define provider_lock() cmus_mutex_lock(&provider_mutex)
#define provider_unlock() cmus_mutex_unlock(&provider_mutex)

struct source_node *source_node_new(enum source_node_kind kind)
{
	struct source_node *n = xnew0(struct source_node, 1);
	n->kind = kind;
	n->duration = -1;
	n->media_kind = MEDIA_URL_FILE;
	return n;
}

struct source_node *source_node_dup(const struct source_node *src)
{
	struct source_node *n = source_node_new(src->kind);
	n->id = src->id ? xstrdup(src->id) : NULL;
	n->title = src->title ? xstrdup(src->title) : NULL;
	n->subtitle = src->subtitle ? xstrdup(src->subtitle) : NULL;
	n->artist = src->artist ? xstrdup(src->artist) : NULL;
	n->album = src->album ? xstrdup(src->album) : NULL;
	n->duration = src->duration;
	n->media_kind = src->media_kind;
	return n;
}

void source_node_free(struct source_node *n)
{
	if (!n)
		return;
	free(n->id);
	free(n->title);
	free(n->subtitle);
	free(n->artist);
	free(n->album);
	free(n);
}

void source_node_list_free(struct list_head *head)
{
	struct source_node *n, *tmp;

	list_for_each_entry_safe(n, tmp, head, node) {
		list_del(&n->node);
		source_node_free(n);
	}
}

void stream_resolved_clear(struct stream_resolved *res)
{
	if (!res)
		return;
	free(res->url);
	if (res->headers)
		keyvals_free(res->headers);
	free(res->title);
	free(res->artist);
	free(res->album);
	memset(res, 0, sizeof(*res));
	res->duration = -1;
}

static void provider_free(struct source_provider *p)
{
	if (!p)
		return;
	free(p->name);
	free(p->title);
	free(p->exec_path);
	if (p->url_matches) {
		for (int i = 0; p->url_matches[i]; i++)
			free(p->url_matches[i]);
		free(p->url_matches);
	}
	free(p);
}

static void providers_free_locked(void)
{
	struct source_provider *p, *tmp;

	list_for_each_entry_safe(p, tmp, &provider_head, node) {
		list_del(&p->node);
		provider_free(p);
	}
}

void stream_providers_free(void)
{
	provider_lock();
	providers_free_locked();
	provider_unlock();
}

static int split_tsv_line(char *line, char **cols, int max_cols)
{
	int n = 0;
	char *p = line;

	while (n < max_cols) {
		cols[n++] = p;
		char *tab = strchr(p, '\t');
		if (!tab)
			break;
		*tab = '\0';
		p = tab + 1;
	}
	return n;
}

static void strip_cr(char *s)
{
	size_t len = strlen(s);
	if (len > 0 && s[len - 1] == '\r')
		s[len - 1] = '\0';
}

static uint8_t parse_media_kind(const char *s)
{
	if (s && strcmp(s, "live") == 0)
		return MEDIA_LIVE_STREAM;
	return MEDIA_URL_FILE;
}

int stream_parse_items(const char *data, struct list_head *out)
{
	if (!data)
		return 0;

	char *copy = xstrdup(data);
	char *saveptr = NULL;
	char *line;

	for (line = strtok_r(copy, "\n", &saveptr); line;
			line = strtok_r(NULL, "\n", &saveptr)) {
		char *cols[8];
		int ncols;

		strip_cr(line);
		if (!line[0])
			continue;

		ncols = split_tsv_line(line, cols, 8);
		if (strcmp(cols[0], "dir") == 0) {
			if (ncols < 3 || !cols[1][0] || !cols[2][0]) {
				d_print("stream: ignoring malformed dir row\n");
				continue;
			}
			struct source_node *n = source_node_new(SOURCE_DIR);
			n->id = xstrdup(cols[1]);
			n->title = xstrdup(cols[2]);
			n->subtitle = (ncols >= 4 && cols[3][0]) ? xstrdup(cols[3]) : NULL;
			list_add_tail(&n->node, out);
		} else if (strcmp(cols[0], "track") == 0) {
			if (ncols < 3 || !cols[1][0]) {
				d_print("stream: ignoring malformed track row\n");
				continue;
			}
			struct source_node *n = source_node_new(SOURCE_TRACK);
			n->id = xstrdup(cols[1]);
			n->title = xstrdup(cols[2][0] ? cols[2] : cols[1]);
			n->artist = (ncols >= 4 && cols[3][0]) ? xstrdup(cols[3]) : NULL;
			n->album = (ncols >= 5 && cols[4][0]) ? xstrdup(cols[4]) : NULL;
			if (ncols >= 6 && cols[5][0]) {
				long val = -1;
				if (str_to_int(cols[5], &val) == 0 && val >= 0)
					n->duration = (int)val;
			}
			n->media_kind = (ncols >= 7) ? parse_media_kind(cols[6]) : MEDIA_URL_FILE;
			list_add_tail(&n->node, out);
		} else if (strcmp(cols[0], "more") == 0) {
			if (ncols < 2 || !cols[1][0]) {
				d_print("stream: ignoring malformed more row\n");
				continue;
			}
			struct source_node *n = source_node_new(SOURCE_MORE);
			n->id = xstrdup(cols[1]);
			n->title = xstrdup((ncols >= 3 && cols[2][0]) ? cols[2] : "Load more...");
			list_add_tail(&n->node, out);
		} else {
			d_print("stream: unknown record type '%s'\n", cols[0]);
		}
	}

	free(copy);
	return 0;
}

int stream_parse_resolve(const char *data, struct stream_resolved *out)
{
	memset(out, 0, sizeof(*out));
	out->duration = -1;
	out->media_kind = MEDIA_URL_FILE;

	if (!data)
		return -1;

	GROWING_KEYVALS(headers);
	char *copy = xstrdup(data);
	char *saveptr = NULL;
	char *line;

	for (line = strtok_r(copy, "\n", &saveptr); line;
			line = strtok_r(NULL, "\n", &saveptr)) {
		char *cols[2];
		int ncols;

		strip_cr(line);
		if (!line[0])
			continue;

		ncols = split_tsv_line(line, cols, 2);
		if (ncols < 2)
			continue;

		const char *key = cols[0];
		const char *val = cols[1];

		if (strcmp(key, "url") == 0) {
			free(out->url);
			out->url = xstrdup(val);
		} else if (strcmp(key, "header") == 0) {
			const char *colon = strchr(val, ':');
			if (colon && colon > val) {
				char *hk = xstrndup(val, colon - val);
				const char *hv = colon + 1;
				while (*hv == ' ' || *hv == '\t')
					hv++;
				keyvals_add(&headers, hk, xstrdup(hv));
				free(hk);
			}
		} else if (strcmp(key, "expires") == 0) {
			long ts = 0;
			if (str_to_int(val, &ts) == 0 && ts > 0)
				out->expires = (time_t)ts;
		} else if (strcmp(key, "kind") == 0) {
			out->media_kind = parse_media_kind(val);
			out->has_media_kind = true;
		} else if (strcmp(key, "title") == 0 && val[0]) {
			free(out->title);
			out->title = xstrdup(val);
		} else if (strcmp(key, "artist") == 0 && val[0]) {
			free(out->artist);
			out->artist = xstrdup(val);
		} else if (strcmp(key, "album") == 0 && val[0]) {
			free(out->album);
			out->album = xstrdup(val);
		} else if (strcmp(key, "duration") == 0 && val[0]) {
			long dur = -1;
			if (str_to_int(val, &dur) == 0 && dur >= 0)
				out->duration = (int)dur;
		}
	}

	free(copy);
	if (headers.count > 0) {
		keyvals_terminate(&headers);
		out->headers = headers.keyvals;
	} else {
		free(headers.keyvals);
	}

	if (!out->url || !out->url[0]) {
		stream_resolved_clear(out);
		return -1;
	}
	return 0;
}

static bool valid_provider_name(const char *name)
{
	if (!name || !name[0])
		return false;
	for (const char *p = name; *p; p++) {
		unsigned char c = (unsigned char)*p;
		if (!(isalnum(c) || c == '_' || c == '-'))
			return false;
	}
	return true;
}

static unsigned int parse_caps(const char *val)
{
	unsigned int caps = 0;
	char *copy = xstrdup(val);
	char *saveptr = NULL;
	char *tok;

	for (tok = strtok_r(copy, ",", &saveptr); tok;
			tok = strtok_r(NULL, ",", &saveptr)) {
		while (*tok == ' ' || *tok == '\t')
			tok++;
		strip_trailing_spaces(tok);
		if (strcmp(tok, "browse") == 0)
			caps |= SOURCE_CAP_BROWSE;
		else if (strcmp(tok, "search") == 0)
			caps |= SOURCE_CAP_SEARCH;
		else if (strcmp(tok, "resolve") == 0)
			caps |= SOURCE_CAP_RESOLVE;
	}
	free(copy);
	return caps;
}

static struct source_provider *probe_provider(const char *path)
{
	char *argv[] = { (char *)path, (char *)"info", NULL };
	char *stdout_buf = NULL;
	char *stderr_buf = NULL;
	int rc;

	rc = stream_exec_sync(argv, 5, -1, &stdout_buf, &stderr_buf);
	if (rc != 0 || !stdout_buf) {
		d_print("stream: provider '%s' info failed (rc=%d): %s\n",
				path, rc, stderr_buf ? stderr_buf : "");
		free(stdout_buf);
		free(stderr_buf);
		return NULL;
	}
	free(stderr_buf);

	struct source_provider *p = xnew0(struct source_provider, 1);
	p->exec_path = xstrdup(path);

	int proto = 0;
	int match_count = 0, match_alloc = 0;
	char *saveptr = NULL;
	char *line;

	for (line = strtok_r(stdout_buf, "\n", &saveptr); line;
			line = strtok_r(NULL, "\n", &saveptr)) {
		char *cols[2];
		int ncols;

		strip_cr(line);
		if (!line[0])
			continue;
		ncols = split_tsv_line(line, cols, 2);
		if (ncols < 2)
			continue;

		if (strcmp(cols[0], "protocol") == 0) {
			long v = 0;
			if (str_to_int(cols[1], &v) == 0)
				proto = (int)v;
		} else if (strcmp(cols[0], "name") == 0) {
			free(p->name);
			p->name = xstrdup(cols[1]);
		} else if (strcmp(cols[0], "title") == 0) {
			free(p->title);
			p->title = xstrdup(cols[1]);
		} else if (strcmp(cols[0], "capabilities") == 0) {
			p->caps = parse_caps(cols[1]);
		} else if (strcmp(cols[0], "match") == 0 && cols[1][0]) {
			if (match_count + 2 > match_alloc) {
				match_alloc = match_alloc ? match_alloc * 2 : 4;
				p->url_matches = xrenew(char *, p->url_matches, match_alloc);
			}
			p->url_matches[match_count++] = xstrdup(cols[1]);
			p->url_matches[match_count] = NULL;
		}
	}
	free(stdout_buf);

	if (proto != STREAM_PROTOCOL_VERSION || !valid_provider_name(p->name) || p->caps == 0) {
		d_print("stream: ignoring provider '%s' (protocol=%d, name=%s, caps=%u)\n",
				path, proto, p->name ? p->name : "(null)", p->caps);
		provider_free(p);
		return NULL;
	}
	if (!p->title || !p->title[0]) {
		free(p->title);
		p->title = xstrdup(p->name);
	}
	return p;
}

static bool provider_exists_in_list(struct list_head *head, const char *name)
{
	struct source_provider *p;

	list_for_each_entry(p, head, node) {
		if (strcmp(p->name, name) == 0)
			return true;
	}
	return false;
}

static void scan_provider_dir(const char *dir_path, struct list_head *out)
{
	DIR *dir;
	struct dirent *d;

	if (!dir_path || !dir_path[0])
		return;

	dir = opendir(dir_path);
	if (!dir)
		return;

	while ((d = readdir(dir)) != NULL) {
		struct stat st;
		char *full;

		if (d->d_name[0] == '.' || d->d_name[0] == '_')
			continue;

		full = xstrjoin(dir_path, "/", d->d_name);
		if (stat(full, &st) != 0 || !S_ISREG(st.st_mode) || access(full, X_OK) != 0) {
			free(full);
			continue;
		}

		struct source_provider *p = probe_provider(full);
		free(full);
		if (!p)
			continue;

		if (provider_exists_in_list(out, p->name)) {
			provider_free(p);
			continue;
		}
		d_print("stream: registered provider '%s' (%s) caps=%u\n",
				p->name, p->exec_path, p->caps);
		list_add_tail(&p->node, out);
	}

	closedir(dir);
}

void stream_providers_reload(void)
{
	LIST_HEAD(new_list);
	char *user_dir = cmus_config_dir ? xstrjoin(cmus_config_dir, "/providers") : NULL;
	char *data_dir = cmus_data_dir ? xstrjoin(cmus_data_dir, "/providers") : NULL;

	if (stream_provider_dir && stream_provider_dir[0])
		scan_provider_dir(stream_provider_dir, &new_list);
	scan_provider_dir(user_dir, &new_list);
	scan_provider_dir(data_dir, &new_list);
	scan_provider_dir("./providers", &new_list);

	free(user_dir);
	free(data_dir);

	provider_lock();
	providers_free_locked();
	while (!list_empty(&new_list)) {
		struct list_head *item = new_list.next;
		list_del(item);
		list_add_tail(item, &provider_head);
	}
	provider_unlock();
}

static char *format_caps_subtitle(unsigned int caps)
{
	char buf[64] = "";

	if (caps & SOURCE_CAP_BROWSE)
		strcat(buf, "browse");
	if (caps & SOURCE_CAP_SEARCH) {
		if (buf[0])
			strcat(buf, ", ");
		strcat(buf, "search");
	}
	return xstrdup(buf);
}

int stream_providers_copy_snapshot(struct list_head *out_nodes)
{
	struct source_provider *p;
	int count = 0;

	provider_lock();
	list_for_each_entry(p, &provider_head, node) {
		struct source_node *n = source_node_new(SOURCE_DIR);
		n->id = xstrdup(p->name);
		n->title = xstrdup(p->title);
		n->subtitle = format_caps_subtitle(p->caps);
		list_add_tail(&n->node, out_nodes);
		count++;
	}
	provider_unlock();
	return count;
}

bool stream_provider_get_exec(const char *name, char **exec_path_out,
		unsigned int *caps_out, char **title_out)
{
	struct source_provider *p;
	bool found = false;

	if (!name)
		return false;

	provider_lock();
	list_for_each_entry(p, &provider_head, node) {
		if (strcmp(p->name, name) == 0) {
			if (exec_path_out)
				*exec_path_out = xstrdup(p->exec_path);
			if (caps_out)
				*caps_out = p->caps;
			if (title_out)
				*title_out = xstrdup(p->title);
			found = true;
			break;
		}
	}
	provider_unlock();
	return found;
}

bool stream_provider_match_url(const char *url, char **exec_path_out,
		char **name_out)
{
	struct source_provider *p;
	bool found = false;

	if (!url || !is_remote_url(url))
		return false;

	provider_lock();
	list_for_each_entry(p, &provider_head, node) {
		if (!(p->caps & SOURCE_CAP_RESOLVE) || !p->url_matches)
			continue;
		for (int i = 0; p->url_matches[i]; i++) {
			size_t len = strlen(p->url_matches[i]);
			if (strncmp(url, p->url_matches[i], len) == 0) {
				if (exec_path_out)
					*exec_path_out = xstrdup(p->exec_path);
				if (name_out)
					*name_out = xstrdup(p->name);
				found = true;
				break;
			}
		}
		if (found)
			break;
	}
	provider_unlock();
	return found;
}

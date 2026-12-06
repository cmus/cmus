/*
 * Copyright 2026 cmus Contributors
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 */

#include "provider.h"
#include "../gbuf.h"
#include "../xmalloc.h"
#include "../utils.h"
#include "../debug.h"
#include "../locking.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define STREAM_MAX_STDOUT_BYTES (8 * 1024 * 1024)
#define STREAM_MAX_STDERR_BYTES (64 * 1024)

int stream_fd = -1;
static int stream_fd_priv = -1;

static int cancel_fd = -1;
static int cancel_fd_priv = -1;

enum stream_job_kind {
	JOB_BROWSE,
	JOB_SEARCH,
	JOB_RESOLVE,
};

struct stream_job {
	struct list_head node;
	enum stream_job_kind kind;
	uint64_t gen;
	char *exec_path;
	char *arg1;
	char *arg2;
	bool force_refresh;
	struct track_info *ti;
	stream_list_cb list_cb;
	stream_resolve_cb resolve_cb;
	void *opaque;
};

struct stream_result {
	struct list_head node;
	enum stream_job_kind kind;
	uint64_t gen;
	struct list_head nodes;
	struct stream_resolved resolved;
	bool has_resolved;
	struct track_info *ti;
	char *err_msg;
	stream_list_cb list_cb;
	stream_resolve_cb resolve_cb;
	void *opaque;
};

static pthread_t worker_thread;
static bool worker_started = false;
static bool worker_stop = false;

static pthread_mutex_t queue_mutex = CMUS_MUTEX_INITIALIZER;
static pthread_cond_t queue_cond = CMUS_COND_INITIALIZER;
static LIST_HEAD(job_queue);
static LIST_HEAD(result_queue);

static _Atomic uint64_t interactive_gen = ATOMIC_VAR_INIT(0);
static _Atomic uint64_t resolve_gen = ATOMIC_VAR_INIT(0);

static void stream_job_free(struct stream_job *j)
{
	if (!j)
		return;
	free(j->exec_path);
	free(j->arg1);
	free(j->arg2);
	if (j->ti)
		track_info_unref(j->ti);
	free(j);
}

static void stream_result_free(struct stream_result *r)
{
	if (!r)
		return;
	source_node_list_free(&r->nodes);
	if (r->has_resolved)
		stream_resolved_clear(&r->resolved);
	if (r->ti)
		track_info_unref(r->ti);
	free(r->err_msg);
	free(r);
}

static char *extract_last_line(const char *buf)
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

static long monotonic_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long)(ts.tv_sec * 1000L + ts.tv_nsec / 1000000L);
}

static void kill_process_group(pid_t pid)
{
	if (pid <= 0)
		return;
	kill(-pid, SIGTERM);
	for (int i = 0; i < 10; i++) {
		int status;
		pid_t r = waitpid(pid, &status, WNOHANG);
		if (r == pid || r == -1)
			return;
		ms_sleep(10);
	}
	kill(-pid, SIGKILL);
	int status;
	waitpid(pid, &status, 0);
}

int stream_exec_sync(char *const argv[], int timeout_sec, int watch_cancel_fd,
		char **stdout_out, char **stderr_out)
{
	int out_pipe[2] = { -1, -1 };
	int err_pipe[2] = { -1, -1 };
	pid_t pid;

	if (stdout_out)
		*stdout_out = NULL;
	if (stderr_out)
		*stderr_out = NULL;

	if (pipe(out_pipe) == -1)
		return -1;
	if (pipe(err_pipe) == -1) {
		close(out_pipe[0]);
		close(out_pipe[1]);
		return -1;
	}

	pid = fork();
	if (pid == -1) {
		close(out_pipe[0]);
		close(out_pipe[1]);
		close(err_pipe[0]);
		close(err_pipe[1]);
		return -1;
	}

	if (pid == 0) {
		int dev_null;

		setpgid(0, 0);
		dup2(out_pipe[1], STDOUT_FILENO);
		dup2(err_pipe[1], STDERR_FILENO);

		dev_null = open("/dev/null", O_RDONLY);
		if (dev_null != -1) {
			dup2(dev_null, STDIN_FILENO);
			if (dev_null > 2)
				close(dev_null);
		} else {
			close(STDIN_FILENO);
		}

		for (int fd = 3; fd < 256; fd++)
			close(fd);

		execvp(argv[0], argv);
		_exit(127);
	}

	close(out_pipe[1]);
	close(err_pipe[1]);
	fcntl(out_pipe[0], F_SETFL, O_NONBLOCK);
	fcntl(err_pipe[0], F_SETFL, O_NONBLOCK);

	GBUF(obuf);
	GBUF(ebuf);
	bool out_eof = false;
	bool err_eof = false;
	bool cancelled = false;
	bool timed_out = false;
	long deadline = monotonic_ms() + (timeout_sec > 0 ? timeout_sec : 15) * 1000L;

	while (!out_eof || !err_eof) {
		struct pollfd pfds[3];
		int nfds = 0;
		int idx_out = -1, idx_err = -1, idx_cancel = -1;

		if (!out_eof) {
			idx_out = nfds;
			pfds[nfds].fd = out_pipe[0];
			pfds[nfds].events = POLLIN;
			nfds++;
		}
		if (!err_eof) {
			idx_err = nfds;
			pfds[nfds].fd = err_pipe[0];
			pfds[nfds].events = POLLIN;
			nfds++;
		}
		if (watch_cancel_fd >= 0) {
			idx_cancel = nfds;
			pfds[nfds].fd = watch_cancel_fd;
			pfds[nfds].events = POLLIN;
			nfds++;
		}

		long rem = deadline - monotonic_ms();
		if (rem <= 0) {
			timed_out = true;
			break;
		}
		int prc = poll(pfds, nfds, (int)(rem > 500 ? 500 : rem));
		if (prc < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (prc == 0)
			continue;

		if (idx_cancel >= 0 && (pfds[idx_cancel].revents & POLLIN)) {
			clear_pipe(watch_cancel_fd, 64);
			cancelled = true;
			break;
		}
		if (idx_out >= 0 && (pfds[idx_out].revents & (POLLIN | POLLHUP | POLLERR))) {
			char tmp[4096];
			ssize_t n = read(out_pipe[0], tmp, sizeof(tmp));
			if (n > 0) {
				if (obuf.len + (size_t)n <= STREAM_MAX_STDOUT_BYTES)
					gbuf_add_bytes(&obuf, tmp, n);
				else {
					timed_out = true;
					break;
				}
			} else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
				out_eof = true;
			}
		}
		if (idx_err >= 0 && (pfds[idx_err].revents & (POLLIN | POLLHUP | POLLERR))) {
			char tmp[1024];
			ssize_t n = read(err_pipe[0], tmp, sizeof(tmp));
			if (n > 0) {
				if (ebuf.len + (size_t)n <= STREAM_MAX_STDERR_BYTES)
					gbuf_add_bytes(&ebuf, tmp, n);
			} else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
				err_eof = true;
			}
		}
	}

	close(out_pipe[0]);
	close(err_pipe[0]);

	int status = 0;
	int rc;
	if (cancelled || timed_out) {
		kill_process_group(pid);
		rc = cancelled ? -2 : -3;
	} else {
		while (waitpid(pid, &status, 0) == -1 && errno == EINTR) { }
		if (WIFEXITED(status))
			rc = WEXITSTATUS(status);
		else
			rc = -1;
	}

	if (stdout_out)
		*stdout_out = gbuf_steal(&obuf);
	else
		gbuf_free(&obuf);

	if (stderr_out) {
		if (timed_out) {
			gbuf_free(&ebuf);
			*stderr_out = xstrdup("provider timed out");
		} else if (cancelled) {
			gbuf_free(&ebuf);
			*stderr_out = xstrdup("cancelled");
		} else {
			*stderr_out = gbuf_steal(&ebuf);
		}
	} else {
		gbuf_free(&ebuf);
	}

	return rc;
}

static void push_result(struct stream_result *res)
{
	cmus_mutex_lock(&queue_mutex);
	list_add_tail(&res->node, &result_queue);
	cmus_mutex_unlock(&queue_mutex);
	notify_via_pipe(stream_fd_priv);
}

static void run_job(struct stream_job *j)
{
	struct stream_result *res = xnew0(struct stream_result, 1);
	list_init(&res->nodes);
	res->kind = j->kind;
	res->gen = j->gen;
	res->list_cb = j->list_cb;
	res->resolve_cb = j->resolve_cb;
	res->opaque = j->opaque;
	if (j->ti) {
		track_info_ref(j->ti);
		res->ti = j->ti;
	}

	if (j->kind == JOB_BROWSE || j->kind == JOB_SEARCH) {
		char *argv[6];
		int argc = 0;
		char *stdout_buf = NULL;
		char *stderr_buf = NULL;

		/* Drain stale cancel bytes before starting */
		clear_pipe(cancel_fd, 64);
		if (j->gen != atomic_load_explicit(&interactive_gen, memory_order_relaxed)) {
			stream_result_free(res);
			return;
		}

		argv[argc++] = j->exec_path;
		if (j->kind == JOB_BROWSE) {
			argv[argc++] = (char *)"browse";
			if (j->arg1 && j->arg1[0])
				argv[argc++] = j->arg1;
		} else {
			argv[argc++] = (char *)"search";
			argv[argc++] = j->arg1 ? j->arg1 : (char *)"";
			if (j->arg2 && j->arg2[0]) {
				argv[argc++] = (char *)"--cursor";
				argv[argc++] = j->arg2;
			}
		}
		argv[argc] = NULL;

		int rc = stream_exec_sync(argv, stream_timeout, cancel_fd,
				&stdout_buf, &stderr_buf);
		if (rc == -2) {
			free(stdout_buf);
			free(stderr_buf);
			stream_result_free(res);
			return;
		}
		if (stderr_buf && stderr_buf[0])
			d_print("stream stderr: %s\n", stderr_buf);

		if (rc != 0) {
			char *last = extract_last_line(stderr_buf);
			res->err_msg = last ? last : xstrdup("provider command failed");
		} else if (stdout_buf) {
			stream_parse_items(stdout_buf, &res->nodes);
		}
		free(stdout_buf);
		free(stderr_buf);
		push_result(res);
	} else if (j->kind == JOB_RESOLVE) {
		char *err = NULL;
		int rc = stream_resolve_sync(j->arg1, j->force_refresh,
				&res->resolved, &err);
		if (rc == 0) {
			res->has_resolved = true;
		} else {
			res->err_msg = err ? err : xstrdup("failed to resolve stream URL");
			err = NULL;
		}
		free(err);
		push_result(res);
	}
}

static void *stream_worker_loop(void *arg)
{
	while (1) {
		struct stream_job *j = NULL;

		cmus_mutex_lock(&queue_mutex);
		while (!worker_stop && list_empty(&job_queue))
			pthread_cond_wait(&queue_cond, &queue_mutex);
		if (worker_stop) {
			cmus_mutex_unlock(&queue_mutex);
			break;
		}
		j = list_entry(job_queue.next, struct stream_job, node);
		list_del(&j->node);
		cmus_mutex_unlock(&queue_mutex);

		run_job(j);
		stream_job_free(j);
	}
	return NULL;
}

void stream_init(void)
{
	init_pipes(&stream_fd, &stream_fd_priv);
	init_pipes(&cancel_fd, &cancel_fd_priv);
	stream_providers_reload();

	worker_stop = false;
	if (pthread_create(&worker_thread, NULL, stream_worker_loop, NULL) == 0)
		worker_started = true;
}

void stream_exit(void)
{
	stream_cancel_interactive();

	cmus_mutex_lock(&queue_mutex);
	worker_stop = true;
	pthread_cond_broadcast(&queue_cond);
	cmus_mutex_unlock(&queue_mutex);

	if (worker_started) {
		pthread_join(worker_thread, NULL);
		worker_started = false;
	}

	struct stream_job *j, *jtmp;
	list_for_each_entry_safe(j, jtmp, &job_queue, node) {
		list_del(&j->node);
		stream_job_free(j);
	}
	struct stream_result *r, *rtmp;
	list_for_each_entry_safe(r, rtmp, &result_queue, node) {
		list_del(&r->node);
		stream_result_free(r);
	}

	if (stream_fd >= 0) {
		close(stream_fd);
		stream_fd = -1;
	}
	if (stream_fd_priv >= 0) {
		close(stream_fd_priv);
		stream_fd_priv = -1;
	}
	if (cancel_fd >= 0) {
		close(cancel_fd);
		cancel_fd = -1;
	}
	if (cancel_fd_priv >= 0) {
		close(cancel_fd_priv);
		cancel_fd_priv = -1;
	}

	stream_resolve_cache_clear();
	stream_providers_free();
}

void stream_handle_events(void)
{
	clear_pipe(stream_fd, 128);

	while (1) {
		struct stream_result *r = NULL;

		cmus_mutex_lock(&queue_mutex);
		if (!list_empty(&result_queue)) {
			r = list_entry(result_queue.next, struct stream_result, node);
			list_del(&r->node);
		}
		cmus_mutex_unlock(&queue_mutex);

		if (!r)
			break;

		if (r->kind == JOB_BROWSE || r->kind == JOB_SEARCH) {
			if (r->list_cb)
				r->list_cb(r->gen, &r->nodes, r->err_msg, r->opaque);
		} else if (r->kind == JOB_RESOLVE) {
			if (r->resolve_cb)
				r->resolve_cb(r->gen, r->ti,
						r->has_resolved ? &r->resolved : NULL,
						r->err_msg, r->opaque);
		}
		stream_result_free(r);
	}
}

void stream_cancel_interactive(void)
{
	atomic_fetch_add_explicit(&interactive_gen, 1, memory_order_relaxed);
	if (cancel_fd_priv >= 0)
		notify_via_pipe(cancel_fd_priv);
}

static uint64_t enqueue_interactive(enum stream_job_kind kind,
		const char *provider_name, const char *arg1, const char *arg2,
		stream_list_cb cb, void *opaque)
{
	char *exec_path = NULL;
	unsigned int caps = 0;

	if (!stream_provider_get_exec(provider_name, &exec_path, &caps, NULL))
		return 0;

	if (kind == JOB_BROWSE && !(caps & SOURCE_CAP_BROWSE)) {
		free(exec_path);
		return 0;
	}
	if (kind == JOB_SEARCH && !(caps & SOURCE_CAP_SEARCH)) {
		free(exec_path);
		return 0;
	}

	uint64_t gen = atomic_fetch_add_explicit(&interactive_gen, 1, memory_order_relaxed) + 1;
	if (cancel_fd_priv >= 0)
		notify_via_pipe(cancel_fd_priv);

	struct stream_job *j = xnew0(struct stream_job, 1);
	j->kind = kind;
	j->gen = gen;
	j->exec_path = exec_path;
	j->arg1 = arg1 ? xstrdup(arg1) : NULL;
	j->arg2 = arg2 ? xstrdup(arg2) : NULL;
	j->list_cb = cb;
	j->opaque = opaque;

	cmus_mutex_lock(&queue_mutex);
	/* Drop queued obsolete interactive jobs */
	struct stream_job *q, *tmp;
	list_for_each_entry_safe(q, tmp, &job_queue, node) {
		if (q->kind == JOB_BROWSE || q->kind == JOB_SEARCH) {
			list_del(&q->node);
			stream_job_free(q);
		}
	}
	list_add_tail(&j->node, &job_queue);
	pthread_cond_signal(&queue_cond);
	cmus_mutex_unlock(&queue_mutex);
	return gen;
}

uint64_t stream_request_browse(const char *provider_name, const char *node_id,
		stream_list_cb cb, void *opaque)
{
	return enqueue_interactive(JOB_BROWSE, provider_name, node_id, NULL, cb, opaque);
}

uint64_t stream_request_search(const char *provider_name, const char *query,
		const char *cursor_id, stream_list_cb cb, void *opaque)
{
	return enqueue_interactive(JOB_SEARCH, provider_name, query, cursor_id, cb, opaque);
}

uint64_t stream_request_resolve(struct track_info *ti, bool force_refresh,
		stream_resolve_cb cb, void *opaque)
{
	if (!ti || !ti->filename)
		return 0;

	uint64_t gen = atomic_fetch_add_explicit(&resolve_gen, 1, memory_order_relaxed) + 1;
	struct stream_job *j = xnew0(struct stream_job, 1);
	j->kind = JOB_RESOLVE;
	j->gen = gen;
	j->arg1 = xstrdup(ti->filename);
	j->force_refresh = force_refresh;
	track_info_ref(ti);
	j->ti = ti;
	j->resolve_cb = cb;
	j->opaque = opaque;

	cmus_mutex_lock(&queue_mutex);
	list_add_tail(&j->node, &job_queue);
	pthread_cond_signal(&queue_cond);
	cmus_mutex_unlock(&queue_mutex);
	return gen;
}

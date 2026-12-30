/*
 * Copyright 2008-2013 Various Authors
 * Copyright 2006 Chun-Yu Shei <cshei AT cs.indiana.edu>
 *
 * Cleaned up by Timo Hirvonen <tihirvon@gmail.com>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <http://www.gnu.org/licenses/>.
 */

#include "ape.h"
#include "file.h"
#include "xmalloc.h"
#include "utils.h"

#include <errno.h>
#include <limits.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <strings.h>

/* http://www.personal.uni-jena.de/~pfk/mpp/sv8/apetag.html */

#define PREAMBLE_SIZE (8)
static const char preamble[PREAMBLE_SIZE] = { 'A', 'P', 'E', 'T', 'A', 'G', 'E', 'X' };

/* NOTE: not sizeof(struct ape_header)! */
#define HEADER_SIZE (32)

/* returns position of APE header, -1 on I/O error or -2 if not found */
static off_t find_ape_tag_slow(int fd)
{
	char buf[4096];
	int match = 0;
	off_t pos = 0;

	/* seek to start of file */
	if (lseek(fd, pos, SEEK_SET) == -1)
		return -1;

	while (1) {
		int i, got = read(fd, buf, sizeof(buf));

		if (got == -1) {
			if (errno == EAGAIN || errno == EINTR)
				continue;
			return -1;
		}
		if (got == 0)
			return -2;

		for (i = 0; i < got; i++) {
			if (buf[i] != preamble[match]) {
				/* the preamble only starts with one 'A' */
				match = buf[i] == preamble[0];
				continue;
			}

			match++;
			if (match == PREAMBLE_SIZE)
				return pos + i + 1 - PREAMBLE_SIZE;
		}
		pos += got;
	}
}

static int ape_parse_header(const char *buf, struct ape_header *h)
{
	if (memcmp(buf, preamble, PREAMBLE_SIZE))
		return 0;

	h->version = read_le32(buf + 8);
	h->size = read_le32(buf + 12);
	h->count = read_le32(buf + 16);
	h->flags = read_le32(buf + 20);
	return 1;
}

static int read_header(int fd, struct ape_header *h)
{
	char buf[HEADER_SIZE];
	ssize_t n = read_all(fd, buf, sizeof(buf));

	if (n < 0)
		return -1;
	if (n != sizeof(buf))
		return 0;

	return ape_parse_header(buf, h);
}

/* Leave fd after the header. Return 1 if found, 0 if absent, -1 on error. */
static int find_ape_tag(int fd, struct ape_header *h, int slow)
{
	off_t pos;
	int rc;

	if (lseek(fd, -HEADER_SIZE, SEEK_END) == -1)
		return errno == EINVAL ? 0 : -1;
	rc = read_header(fd, h);
	if (rc)
		return rc;

	/* try to skip ID3v1 tag at the end of the file */
	if (lseek(fd, -(HEADER_SIZE + 128), SEEK_END) == -1)
		return errno == EINVAL ? 0 : -1;
	rc = read_header(fd, h);
	if (rc)
		return rc;

	if (!slow)
		return 0;

	pos = find_ape_tag_slow(fd);
	if (pos == -2)
		return 0;
	if (pos == -1 || lseek(fd, pos, SEEK_SET) == -1)
		return -1;
	return read_header(fd, h);
}

/*
 * All keys are ASCII and length is 2..255
 *
 * UTF-8:	Artist, Album, Title, Genre
 * Integer:	Track (N or N/M)
 * Date:	Year (release), "Record Date"
 *
 * UTF-8 strings are NOT zero terminated.
 *
 * Also support "discnumber" (vorbis) and "disc" (non-standard)
 */
static int ape_parse_one(const char *buf, size_t size, char **keyp, char **valp)
{
	struct byte_reader r = { buf, size };
	uint32_t val_len, flags;
	const char *key_p, *val_p, *nul;
	char *key, *val;

	while (br_le32(&r, &val_len) && br_le32(&r, &flags)) {
		nul = memchr(r.buf, 0, r.len);
		if (!nul) {
			/* corrupt */
			break;
		}
		key_p = br_take(&r, nul - r.buf + 1);
		val_p = br_take(&r, val_len);
		if (!val_p) {
			/* corrupt */
			break;
		}

		if (!AF_IS_UTF8(flags)) {
			/* ignore binary data */
			continue;
		}

		key = xstrdup(key_p);

		/* should not be NUL-terminated */
		val = xstrndup(val_p, val_len);

		/* could be moved to comment.c but I don't think anyone else would use it */
		if (!strcasecmp(key, "record date") || !strcasecmp(key, "year")) {
			free(key);
			key = xstrdup("date");
		}

		if (!strcasecmp(key, "date")) {
			/* Date format
			 *
			 * 1999-08-11 12:34:56
			 * 1999-08-11 12:34
			 * 1999-08-11
			 * 1999-08
			 * 1999
			 * 1999-W34	(week 34, totally crazy)
			 *
			 * convert to year, pl.c supports only years anyways
			 *
			 * FIXME: which one is the most common tag (year or record date)?
			 */
			if (strlen(val) > 4)
				val[4] = 0;
		}

		*keyp = key;
		*valp = val;
		return r.buf - buf;
	}
	return -1;
}

static int read_tag_data(struct apetag *ape, int fd)
{
	struct ape_header *h = &ape->header;
	ssize_t n;

	if (h->size > 16 * 1024 * 1024)
		return -2;
	if (h->count > INT_MAX)
		return -2;

	if (AF_IS_FOOTER(h->flags)) {
		/* seek back right after the header */
		if (lseek(fd, -(off_t)h->size, SEEK_CUR) == -1)
			return errno == EINVAL ? -2 : -1;
	}

	ape->buf = xnew(char, h->size);
	n = read_all(fd, ape->buf, h->size);
	if (n != h->size)
		return n < 0 ? -1 : -2;
	return h->count;
}

int ape_read_tags(struct apetag *ape, int fd, int slow)
{
	off_t old_pos = lseek(fd, 0, SEEK_CUR);
	int rc, save;

	if (old_pos == -1)
		return -1;

	rc = find_ape_tag(fd, &ape->header, slow);
	if (rc > 0)
		rc = read_tag_data(ape, fd);

	save = errno;
	if (lseek(fd, old_pos, SEEK_SET) == -1)
		return -1;
	errno = save;
	return rc;
}

/* returned key-name must be free'd */
char *ape_get_comment(struct apetag *ape, char **val)
{
	struct ape_header *h = &ape->header;
	char *key;
	int rc;

	if (ape->pos >= h->size)
		return NULL;

	rc = ape_parse_one(ape->buf + ape->pos, h->size - ape->pos, &key, val);
	if (rc < 0)
		return NULL;
	ape->pos += rc;

	return key;
}

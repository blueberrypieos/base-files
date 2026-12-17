/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 *
 * usage: kernel-log rotate | watch | save
 */

#include <sys/file.h>
#include <sys/stat.h>

#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sysexits.h>
#include <unistd.h>

#define CURRENT "kernel-current.log"
#define PREVIOUS "kernel-previous.log"
#define OLDER "kernel-previous.1.log"
#define TEMP ".kernel-log.new"
#define LIMIT (1024 * 1024)
#define SYNC_INTERVAL 4
#define SYNC_PENDING 1

static int log_dir, final_save;
static char message[LIMIT + 1], tail[LIMIT];

static void
rotation_error(const char *name)
{
	if (errno == EROFS && !final_save)
		exit(EX_TEMPFAIL);
	err(EX_CANTCREAT, "%s", name);
}

static int
sync_directory(void)
{
	if (fsync(log_dir) == 0)
		return 0;
	if (errno != EINVAL && errno != ENOTSUP)
		return -1;
	sync();
	return 0;
}

static int
open_log(const char *name, int flags, struct stat *st)
{
	int fd = open(name, flags | O_RDWR | O_NOFOLLOW | O_NONBLOCK, 0600);
	if (fd < 0)
		return -1;
	if (fstat(fd, st) == 0) {
		if (!S_ISREG(st->st_mode) || st->st_uid != geteuid())
			errno = EPERM;
		else if (st->st_nlink > 1 || (st->st_mode & 07777) == 0600 ||
		    fchmod(fd, 0600) == 0)
			return fd;
	}
	int error = errno;
	close(fd);
	errno = error;
	return -1;
}

static int
read_tail(int fd, off_t end, size_t len)
{
	ssize_t n = pread(fd, tail, len, end - len);
	if (n == (ssize_t)len)
		return 0;
	if (n >= 0)
		errno = EIO;
	return -1;
}

static int
write_all(int fd, const char *data, size_t len)
{
	while (len) {
		ssize_t n = write(fd, data, len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			if (n == 0)
				errno = EIO;
			return -1;
		}
		data += n;
		len -= n;
	}
	return 0;
}

static int
replace(const char *name, int fd, off_t end, size_t keep, const char *data, size_t len)
{
	if (read_tail(fd, end, keep) < 0)
		return -1;
	if (unlink(TEMP) < 0 && errno != ENOENT)
		return -1;
	int out = open(TEMP, O_WRONLY | O_CREAT | O_EXCL, 0600);
	if (out < 0)
		return -1;
	int rc = -1;
	if (write_all(out, tail, keep) == 0 && write_all(out, data, len) == 0 &&
	    fsync(out) == 0 && rename(TEMP, name) == 0 && fsync(out) == 0)
		rc = sync_directory();
	int error = errno;
	close(out);
	if (rc < 0)
		unlink(TEMP);
	errno = error;
	return rc;
}

static int
prepare(const char *name)
{
	struct stat st;
	int fd = open_log(name, 0, &st);
	if (fd < 0) {
		if (errno == ENOENT)
			return 0;
		rotation_error(name);
	}
	if (st.st_size > LIMIT || st.st_nlink > 1) {
		size_t keep = st.st_size > LIMIT ? LIMIT : (size_t)st.st_size;
		if (replace(name, fd, st.st_size, keep, NULL, 0) < 0)
			rotation_error(name);
	} else if (st.st_size && !strcmp(name, CURRENT) && fsync(fd) < 0)
		rotation_error(name);
	close(fd);
	if (st.st_size == 0 && unlink(name) < 0)
		rotation_error(name);
	return st.st_size != 0;
}

static void
rotate_once(int lock)
{
	struct stat st;
	if (fstat(lock, &st) < 0)
		rotation_error("kernel-log.lock");
	if (st.st_size != 0)
		return;
	if (unlink(TEMP) < 0 && errno != ENOENT)
		rotation_error(TEMP);
	int current = prepare(CURRENT);
	if (prepare(PREVIOUS) && current) {
		if (rename(PREVIOUS, OLDER) < 0)
			rotation_error(OLDER);
	} else {
		prepare(OLDER);
	}
	if (current && rename(CURRENT, PREVIOUS) < 0)
		rotation_error(PREVIOUS);
	if (sync_directory() < 0 || ftruncate(lock, 1) < 0)
		rotation_error("kernel-log rotation");
}

static size_t
overlap(size_t len, off_t *end)
{
	static uint32_t prefix[LIMIT];
	if (memcmp(tail, message, len) == 0)
		return len;

	size_t match = 0;
	for (size_t i = 1; i < len; i++) {
		while (match && message[match] != message[i])
			match = prefix[match - 1];
		if (message[match] == message[i])
			match++;
		prefix[i] = match;
	}
	size_t partial = 0;
	match = 0;
	for (size_t i = 0; i < len; i++) {
		if (i + 1 == len && tail[i] == '\n' && message[match] != '\n' &&
		    match && (match == i || memchr(message, '\n', match)))
			partial = match;
		while (match && message[match] != tail[i])
			match = prefix[match - 1];
		if (message[match] == tail[i])
			match++;
	}
	if (!match && partial) {
		(*end)--;
		return partial;
	}
	return match;
}

static int
update(int fd, const struct stat *st, size_t len, int flush)
{
	off_t size = st->st_size;
	size_t check = size < (off_t)len ? (size_t)size : len;
	if (read_tail(fd, size, check) < 0)
		return -1;
	size_t skip = overlap(check, &size);
	size_t add = len - skip;
	if (size > LIMIT - (off_t)add) {
		size_t keep = LIMIT - add;
		if (keep > LIMIT / 2)
			keep = LIMIT / 2;
		if (keep < skip)
			keep = skip;
		return replace(CURRENT, fd, size, keep, message + skip, add);
	}
	if (st->st_nlink > 1)
		return replace(CURRENT, fd, size, size, message + skip, add);
	if (lseek(fd, size, SEEK_SET) < 0 || write_all(fd, message + skip, add) < 0)
		return -1;
	return flush ? fsync(fd) : SYNC_PENDING;
}

static int
save(void)
{
	static size_t last;
	static int dirty, sync_in;
	struct stat st;
	if (sync_in)
		sync_in--;
	int n = proc_kmsgbuf(message, sizeof(message));
	int error = errno;
	size_t len = n > 0 ? n - 1 : 0;
	int changed = len && (last != len || memcmp(message, tail, len));
	if (!changed && !final_save && (!dirty || sync_in))
		return n <= 0 ? -1 : 0;

	int first = !last;
	last = 0;
	int fd = open_log(CURRENT, len ? O_CREAT : 0, &st);
	if (fd < 0) {
		if (!len && n > 0 && errno == ENOENT)
			return 0;
		return -1;
	}
	int sync_dir = first || st.st_size == 0;
	int rc = update(fd, &st, changed ? len : 0, sync_dir || !sync_in || final_save);
	if (rc == 0 && sync_dir)
		rc = sync_directory();
	if (close(fd) < 0 || rc < 0)
		return -1;
	dirty = rc == SYNC_PENDING;
	if (!dirty)
		sync_in = SYNC_INTERVAL;
	if (n <= 0) {
		errno = error;
		return -1;
	}
	memcpy(tail, message, len);
	last = len;
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc != 2 || (strcmp(argv[1], "rotate") && strcmp(argv[1], "watch") &&
	    strcmp(argv[1], "save")))
		errx(1, "usage: kernel-log rotate | watch | save");

	final_save = !strcmp(argv[1], "save");
	umask(077);
	log_dir = open("/var/log", O_RDONLY | O_DIRECTORY);
	if (log_dir < 0 || fchdir(log_dir) < 0)
		rotation_error("/var/log");
	int lock = open("/var/run/kernel-log.lock", O_CREAT | O_RDWR | O_NOFOLLOW, 0600);
	if (lock < 0)
		rotation_error("kernel-log.lock");
	if (flock(lock, LOCK_EX) < 0)
		rotation_error("lock");
	rotate_once(lock);
	if (!strcmp(argv[1], "rotate"))
		return 0;

	int failed = 0;
	for (;;) {
		int rc = save();
		if (rc < 0 && !failed)
			warn("%s", CURRENT);
		failed = rc < 0;
		if (flock(lock, LOCK_UN) < 0)
			err(1, "unlock");
		if (final_save)
			return failed;
		sleep(1);
		if (flock(lock, LOCK_EX) < 0)
			err(1, "lock");
	}
}

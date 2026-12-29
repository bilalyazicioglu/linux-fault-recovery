/*
 * checkpoint.c - File-based application-level checkpointing
 *
 * The process may die at any instant, including during a save, so an existing
 * checkpoint is never overwritten in place:
 *
 *   1. write the new state to <path>.tmp
 *   2. fsync() it
 *   3. rename <path>     -> <path>.bak
 *   4. rename <path>.tmp -> <path>
 *
 * rename() is atomic. Once a first checkpoint exists, a process crash between
 * any two steps leaves at least one complete checkpoint on disk.
 */
#define _GNU_SOURCE
#include "checkpoint.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "clock.h"

#define SUFFIX_MAX 8

/* ---------- helpers ---------- */

static uint32_t crc32_update(uint32_t crc, const void *data, size_t len)
{
    const unsigned char *p = data;

    crc = ~crc;
    while (len--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

/* The header is passed by value: its crc field counts as zero */
static uint32_t checkpoint_crc(struct ckpt_header hdr, const void *state, size_t size)
{
    hdr.crc = 0;
    return crc32_update(crc32_update(0, &hdr, sizeof hdr), state, size);
}

static int write_all(int fd, const void *data, size_t len)
{
    const char *p = data;

    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int read_all(int fd, void *data, size_t len)
{
    char *p = data;

    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;                  /* error or premature end of file */
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Makes renames inside the checkpoint directory durable */
static int sync_parent_dir(const char *path)
{
    char copy[CKPT_PATH_MAX];           /* dirname() may modify its argument */
    int fd, rc;

    snprintf(copy, sizeof copy, "%s", path);
    fd = open(dirname(copy), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    rc = fsync(fd);
    close(fd);
    return rc;
}

/* ---------- saving ---------- */

/* Writes c->snapshot to disk */
static int save_snapshot(struct ckpt *c)
{
    char tmp[CKPT_PATH_MAX + SUFFIX_MAX], bak[CKPT_PATH_MAX + SUFFIX_MAX];
    struct ckpt_header hdr;
    int fd;

    snprintf(tmp, sizeof tmp, "%s.tmp", c->path);
    snprintf(bak, sizeof bak, "%s.bak", c->path);

    memset(&hdr, 0, sizeof hdr);
    hdr.magic      = CKPT_MAGIC;
    hdr.version    = CKPT_VERSION;
    hdr.state_size = (uint32_t)c->size;
    hdr.sequence   = c->sequence + 1;
    hdr.timestamp  = (int64_t)time(NULL);
    hdr.pid        = (int32_t)getpid();
    hdr.crc        = checkpoint_crc(hdr, c->snapshot, c->size);

    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        perror("checkpoint: open");
        return -1;
    }
    if (write_all(fd, &hdr, sizeof hdr) < 0 ||
        write_all(fd, c->snapshot, c->size) < 0 ||
        fsync(fd) < 0) {
        perror("checkpoint: write");    /* previous checkpoint is untouched */
        close(fd);
        unlink(tmp);
        return -1;
    }
    close(fd);                          /* data is already on disk */

    /* ENOENT is expected for the very first checkpoint */
    if (rename(c->path, bak) < 0 && errno != ENOENT)
        perror("checkpoint: rename to backup");
    if (rename(tmp, c->path) < 0) {
        perror("checkpoint: rename");
        unlink(tmp);
        return -1;
    }
    c->sequence++;

    /* The new file is in place. Without this it may not survive power loss. */
    if (sync_parent_dir(c->path) < 0)
        perror("checkpoint: fsync directory");
    return 0;
}

/* ---------- loading ---------- */

const char *ckpt_read_file(const char *path, struct ckpt_header *hdr,
                           void *state, size_t size)
{
    const char *error = NULL;
    void *buf;
    int fd = open(path, O_RDONLY | O_CLOEXEC);

    if (fd < 0)
        return strerror(errno);

    buf = malloc(size);
    if (!buf)
        error = "out of memory";
    else if (read_all(fd, hdr, sizeof *hdr) < 0)
        error = "incomplete header";
    else if (hdr->magic != CKPT_MAGIC)
        error = "not a checkpoint file";
    else if (hdr->version != CKPT_VERSION || hdr->state_size != size)
        error = "version or size mismatch";
    else if (read_all(fd, buf, size) < 0)
        error = "truncated state";
    else if (checkpoint_crc(*hdr, buf, size) != hdr->crc)
        error = "CRC mismatch";
    else
        memcpy(state, buf, size);

    free(buf);
    close(fd);
    return error;
}

enum ckpt_source ckpt_load(struct ckpt *c)
{
    char bak[CKPT_PATH_MAX + SUFFIX_MAX];
    struct ckpt_header hdr;
    const char *error;

    error = ckpt_read_file(c->path, &hdr, c->state, c->size);
    if (!error) {
        c->sequence = hdr.sequence;
        return CKPT_PRIMARY;
    }
    if (access(c->path, F_OK) == 0)
        printf("[checkpoint] %s rejected: %s\n", c->path, error);

    snprintf(bak, sizeof bak, "%s.bak", c->path);
    if (ckpt_read_file(bak, &hdr, c->state, c->size) == NULL) {
        c->sequence = hdr.sequence;
        /* Promote the backup. Otherwise the next save would move the damaged
         * primary over the only valid copy. */
        if (rename(bak, c->path) < 0)
            perror("checkpoint: rename from backup");
        return CKPT_BACKUP;
    }
    return CKPT_NONE;
}

/* ---------- checkpoint thread ---------- */

static void *checkpoint_loop(void *arg)
{
    struct ckpt *c = arg;
    char text[256];

    pthread_mutex_lock(&c->lock);
    while (!c->finished) {
        struct timespec deadline;
        double start;

        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_sec  += c->interval_ms / 1000;
        deadline.tv_nsec += (c->interval_ms % 1000) * 1000000L;
        if (deadline.tv_nsec >= 1000000000L) {
            deadline.tv_sec++;
            deadline.tv_nsec -= 1000000000L;
        }

        /* Releases the lock while waiting; loops on spurious wakeups */
        while (!c->finished &&
               pthread_cond_timedwait(&c->wakeup, &c->lock, &deadline) != ETIMEDOUT)
            ;
        if (c->finished)
            break;

        /* Only a memory copy happens under the lock, so the application
         * never waits for disk I/O. */
        memcpy(c->snapshot, c->state, c->size);
        pthread_mutex_unlock(&c->lock);

        start = now_ms();
        if (save_snapshot(c) == 0) {
            c->describe(c->snapshot, text, sizeof text);
            printf("    checkpoint #%-3llu %s  (%.1f ms)\n",
                   (unsigned long long)c->sequence, text, now_ms() - start);
        }
        pthread_mutex_lock(&c->lock);
    }
    pthread_mutex_unlock(&c->lock);
    return NULL;
}

/* ---------- public interface ---------- */

int ckpt_init(struct ckpt *c, const char *path, void *state, size_t size)
{
    memset(c, 0, sizeof *c);
    if (strlen(path) >= sizeof c->path)
        return -1;
    strcpy(c->path, path);
    c->state = state;
    c->size = size;
    c->snapshot = malloc(size);
    return c->snapshot ? 0 : -1;
}

int ckpt_start(struct ckpt *c, int interval_ms, ckpt_describe_fn describe)
{
    pthread_condattr_t attr;

    c->interval_ms = interval_ms;
    c->describe = describe;
    pthread_mutex_init(&c->lock, NULL);

    /* Wall-clock changes must not affect the interval */
    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&c->wakeup, &attr);
    pthread_condattr_destroy(&attr);

    return pthread_create(&c->thread, NULL, checkpoint_loop, c) == 0 ? 0 : -1;
}

void ckpt_lock(struct ckpt *c)
{
    pthread_mutex_lock(&c->lock);
}

void ckpt_unlock(struct ckpt *c)
{
    pthread_mutex_unlock(&c->lock);
}

int ckpt_finish(struct ckpt *c)
{
    int rc;

    pthread_mutex_lock(&c->lock);
    c->finished = 1;
    pthread_cond_signal(&c->wakeup);
    pthread_mutex_unlock(&c->lock);
    pthread_join(c->thread, NULL);

    /* Single-threaded from here on, no locking needed */
    memcpy(c->snapshot, c->state, c->size);
    rc = save_snapshot(c);

    pthread_cond_destroy(&c->wakeup);
    pthread_mutex_destroy(&c->lock);
    free(c->snapshot);
    c->snapshot = NULL;
    return rc;
}

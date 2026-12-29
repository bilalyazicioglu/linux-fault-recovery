/*
 * checkpoint.h - File-based application-level checkpointing
 *
 * Call order:
 *   ckpt_init()                  bind a file path to a state buffer
 *   ckpt_load()                  restore the last valid state, if any
 *   ckpt_start()                 start the periodic checkpoint thread
 *   ckpt_lock() / ckpt_unlock()  guard every modification of the state
 *   ckpt_finish()                stop the thread and save the final state
 */
#ifndef CHECKPOINT_H
#define CHECKPOINT_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#define CKPT_MAGIC      0x54504B43u     /* "CKPT" on little-endian machines */
#define CKPT_VERSION    1u
#define CKPT_PATH_MAX   512

/* On-disk layout: this header followed by state_size bytes of state */
struct ckpt_header {
    uint32_t magic;
    uint32_t version;
    uint32_t state_size;
    uint32_t crc;               /* CRC32 of header (crc = 0) and state */
    uint64_t sequence;          /* incremented by every successful save */
    int64_t  timestamp;         /* Unix time of the save */
    int32_t  pid;               /* process that wrote the file */
    int32_t  reserved;          /* explicit padding, always 0 */
};

enum ckpt_source {
    CKPT_NONE,                  /* no valid checkpoint, state untouched */
    CKPT_PRIMARY,               /* restored from <path> */
    CKPT_BACKUP                 /* restored from <path>.bak */
};

/* Formats a state as one line of text for the log */
typedef void (*ckpt_describe_fn)(const void *state, char *buf, size_t size);

struct ckpt {
    char             path[CKPT_PATH_MAX];
    void            *state;     /* live application state */
    void            *snapshot;  /* private copy that is written to disk */
    size_t           size;
    int              interval_ms;
    uint64_t         sequence;
    ckpt_describe_fn describe;

    pthread_t        thread;
    pthread_mutex_t  lock;      /* protects *state and finished */
    pthread_cond_t   wakeup;
    int              finished;
};

int              ckpt_init(struct ckpt *c, const char *path, void *state, size_t size);
enum ckpt_source ckpt_load(struct ckpt *c);
int              ckpt_start(struct ckpt *c, int interval_ms, ckpt_describe_fn describe);
void             ckpt_lock(struct ckpt *c);
void             ckpt_unlock(struct ckpt *c);
int              ckpt_finish(struct ckpt *c);

/* Reads and validates one file. Returns NULL on success, otherwise a
 * description of the problem. *state is written only on success. */
const char *ckpt_read_file(const char *path, struct ckpt_header *hdr,
                           void *state, size_t size);

#endif

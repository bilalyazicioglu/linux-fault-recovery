/* protocol.h - Definitions shared by the supervisor and its workers */
#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stdint.h>

/* Worker exit codes */
#define EXIT_DONE       0       /* task completed                            */
#define EXIT_ERROR      1       /* unrecoverable error, e.g. missing input   */
#define EXIT_STOPPED    3       /* SIGTERM: state saved, task incomplete     */

/* A worker reports progress every HEARTBEAT_INTERVAL_MS. If the supervisor
 * hears nothing for HEARTBEAT_TIMEOUT_MS it considers the worker hung. */
#define HEARTBEAT_INTERVAL_MS   100
#define HEARTBEAT_TIMEOUT_MS    600

enum msg_type {
    MSG_READY,                  /* state restored, about to start work       */
    MSG_HEARTBEAT,              /* main loop is making progress              */
    MSG_FINISHING               /* writing the final checkpoint, stop timing */
};

/* All workers write to one pipe. Messages are smaller than PIPE_BUF, so
 * concurrent writes are atomic and never interleave. */
struct msg {
    int32_t  task_id;
    int32_t  pid;
    int32_t  type;              /* enum msg_type */
    int32_t  source;            /* enum ckpt_source */
    uint64_t step;              /* current step of the worker */
};

#endif

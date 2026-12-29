/*
 * worker.c - Runs one workload under checkpoint protection
 *
 * Started by the supervisor through fork() and exec(). Two threads:
 *   main thread        executes the workload and modifies the state
 *   checkpoint thread  periodically saves the state to a file
 * The shared state is protected by a mutex.
 *
 * Heartbeats are sent by the main thread on purpose: if the work stalls, so
 * do the heartbeats. A dedicated heartbeat thread would keep reporting a
 * stalled worker as alive.
 */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <unistd.h>

#include "checkpoint.h"
#include "clock.h"
#include "protocol.h"
#include "workloads.h"

static volatile sig_atomic_t stop_requested = 0;

static void on_sigterm(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static void send_msg(int fd, int task_id, enum msg_type type,
                     enum ckpt_source source, uint64_t step)
{
    struct msg m = {
        .task_id = task_id,
        .pid     = (int32_t)getpid(),
        .type    = (int32_t)type,
        .source  = (int32_t)source,
        .step    = step,
    };

    if (write(fd, &m, sizeof m) != sizeof m) {
        /* The supervisor is gone. PR_SET_PDEATHSIG delivers SIGTERM, which
         * triggers a final save, so there is nothing to do here. */
    }
}

/* Fault injection: FAULT_INJECT=primes:500 makes primes crash at step 500 */
static uint64_t injected_crash_step(const char *task)
{
    const char *spec = getenv("FAULT_INJECT");
    size_t len = strlen(task);

    if (spec && strncmp(spec, task, len) == 0 && spec[len] == ':')
        return strtoull(spec + len + 1, NULL, 10);
    return 0;
}

int main(int argc, char *argv[])
{
    if (argc != 7) {
        fprintf(stderr, "This program is started by ./supervisor.\n"
                "Usage: %s <task> <checkpoint file> <interval ms> "
                "<step delay us> <pipe fd> <task id>\n", argv[0]);
        return EXIT_ERROR;
    }
    const char *task    = argv[1];
    const char *path    = argv[2];
    int interval_ms     = atoi(argv[3]);    /* validated by the supervisor */
    useconds_t delay_us = (useconds_t)atoi(argv[4]);
    int pipe_fd         = atoi(argv[5]);
    int task_id         = atoi(argv[6]);

    setvbuf(stdout, NULL, _IOLBF, 0);

    /* Disable core dumps. With a piped core_pattern (e.g. apport) a crashed
     * process is not reaped until its dump is written, delaying recovery. */
    prctl(PR_SET_DUMPABLE, 0);

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigterm;
    sigaction(SIGTERM, &sa, NULL);
    /* If the supervisor dies, writing to the pipe must not kill the worker
     * before its final save. */
    signal(SIGPIPE, SIG_IGN);

    const struct workload *w = workload_find(task);
    if (!w) {
        fprintf(stderr, "unknown task: %s\n", task);
        return EXIT_ERROR;
    }

    /* 1. Build the initial state */
    struct task_state initial, state;
    memset(&initial, 0, sizeof initial);
    snprintf(initial.task, sizeof initial.task, "%s", task);
    if (w->init(&initial) < 0)
        return EXIT_ERROR;
    state = initial;

    /* 2. Replace it with the last valid checkpoint, if there is one */
    struct ckpt c;
    if (ckpt_init(&c, path, &state, sizeof state) < 0)
        return EXIT_ERROR;
    enum ckpt_source source = ckpt_load(&c);
    if (source != CKPT_NONE && (strcmp(state.task, task) != 0 ||
                                state.total_steps != initial.total_steps)) {
        printf("[%s] checkpoint belongs to a different job, starting over\n", task);
        state = initial;
        source = CKPT_NONE;
    }

    /* 3. Start periodic checkpoints. The supervisor started this process with
     *    signals blocked; the checkpoint thread inherits that mask, so SIGTERM
     *    is always handled by the main thread. */
    if (ckpt_start(&c, interval_ms, state_describe) < 0)
        return EXIT_ERROR;
    sigset_t none;
    sigemptyset(&none);
    pthread_sigmask(SIG_SETMASK, &none, NULL);
    send_msg(pipe_fd, task_id, MSG_READY, source, state.step);

    if (state.step >= state.total_steps)
        printf("[%s] already completed (use ./supervisor -r to start over)\n", task);

    /* 4. Main loop */
    uint64_t crash_step = injected_crash_step(task);
    int failed = 0;
    double last_heartbeat = now_ms();
    while (!stop_requested && !failed && state.step < state.total_steps) {
        ckpt_lock(&c);
        if (crash_step && state.step == crash_step)
            raise(SIGSEGV);
        if (w->step(&state) < 0)
            failed = 1;
        else
            state.step++;
        ckpt_unlock(&c);

        if (now_ms() - last_heartbeat >= HEARTBEAT_INTERVAL_MS) {
            send_msg(pipe_fd, task_id, MSG_HEARTBEAT, source, state.step);
            last_heartbeat = now_ms();
        }
        usleep(delay_us);
    }

    /* 5. Save the final state and exit. A failed step may have left a partial
     *    update behind, so that state is not saved. */
    if (failed) {
        fprintf(stderr, "[%s] step %llu failed\n", task,
                (unsigned long long)state.step);
        return EXIT_ERROR;
    }
    send_msg(pipe_fd, task_id, MSG_FINISHING, source, state.step);
    if (ckpt_finish(&c) < 0)
        return EXIT_ERROR;
    if (state.step < state.total_steps)
        return EXIT_STOPPED;

    char result[128];
    w->result(&state, result, sizeof result);
    printf("RESULT %s: %s\n", task, result);
    return EXIT_DONE;
}

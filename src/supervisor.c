/*
 * supervisor.c - Starts, monitors and restarts the workers
 *
 * Two kinds of failure are handled:
 *   crash  the worker dies; the kernel reports it with SIGCHLD
 *   hang   the worker is alive but makes no progress; its heartbeats stop.
 *          The supervisor kills it, after which it is handled as a crash.
 *
 * Recovery time runs from the detection of a failure to the arrival of
 * MSG_READY from the replacement. It does not include the time needed to
 * detect the failure.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "checkpoint.h"
#include "clock.h"
#include "protocol.h"

#define RECOVERY_TARGET_MS      1000.0  /* slower recoveries are reported */
#define MAX_STALLED_FAILURES    5       /* give up after this many failures
                                           without progress in between */
#define SHUTDOWN_TIMEOUT_MS     3000.0

enum task_status { RUNNING, COMPLETED, STOPPED, ABANDONED };

struct task {
    const char      *name;
    pid_t            pid;
    pid_t            old_pid;
    enum task_status status;
    char             path[CKPT_PATH_MAX];

    int              monitored;         /* heartbeats are expected */
    double           last_msg;          /* arrival time of the last message */
    int              hung;              /* killed by us after a timeout */

    int              recovering;        /* failed, waiting for MSG_READY */
    double           detected_at;
    char             reason[64];
    uint64_t         last_start_step;
    int              stalled_failures;  /* failures without progress */

    int              crashes;
    int              hangs;
    int              recoveries;
    int              over_target;
    double           recovery_total;
    double           recovery_max;
};

static struct task tasks[] = {
    { .name = "primes" }, { .name = "pi" }, { .name = "scores" },
};
#define TASK_COUNT ((int)(sizeof tasks / sizeof tasks[0]))

static const char *ckpt_dir = "checkpoints";
static int interval_ms      = 1000;
static int step_delay_us    = 20000;
static int msg_pipe[2];
static double started_at;
static FILE *recovery_log;

static volatile sig_atomic_t child_exited = 0;
static volatile sig_atomic_t stop_requested = 0;

static void on_sigchld(int sig)
{
    (void)sig;
    child_exited = 1;
}

static void on_stop(int sig)
{
    (void)sig;
    stop_requested = 1;
}

#define LOG(...) do {                                               \
        printf("[%7.3f s] ", (now_ms() - started_at) / 1000.0);     \
        printf(__VA_ARGS__);                                        \
        putchar('\n');                                              \
    } while (0)

/* ---------- starting workers ---------- */

static int start_worker(int id)
{
    struct task *t = &tasks[id];
    pid_t supervisor = getpid();
    pid_t pid;

    fflush(NULL);                       /* do not duplicate buffered output */
    pid = fork();
    if (pid < 0) {
        perror("fork");
        return -1;
    }

    if (pid == 0) {
        char interval[16], delay[16], fd[16], task_id[16];

        /* Do not outlive the supervisor: save the state and exit */
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != supervisor)
            _exit(EXIT_ERROR);
        /* Ctrl+C reaches the whole process group, but the supervisor
         * coordinates the shutdown. */
        signal(SIGINT, SIG_IGN);

        snprintf(interval, sizeof interval, "%d", interval_ms);
        snprintf(delay, sizeof delay, "%d", step_delay_us);
        snprintf(fd, sizeof fd, "%d", msg_pipe[1]);
        snprintf(task_id, sizeof task_id, "%d", id);
        execl("./worker", "worker", t->name, t->path, interval, delay, fd,
              task_id, (char *)NULL);
        perror("exec ./worker");
        _exit(127);
    }

    t->pid = pid;
    t->status = RUNNING;
    t->hung = 0;
    t->monitored = 1;
    t->last_msg = now_ms();
    return 0;
}

/* ---------- failure detection and recovery ---------- */

static void handle_failure(int id, int wstatus)
{
    struct task *t = &tasks[id];

    if (t->hung)
        snprintf(t->reason, sizeof t->reason, "heartbeat timeout");
    else if (WIFSIGNALED(wstatus))
        snprintf(t->reason, sizeof t->reason, "signal %d - %s",
                 WTERMSIG(wstatus), strsignal(WTERMSIG(wstatus)));
    else
        snprintf(t->reason, sizeof t->reason, "exit code %d",
                 WEXITSTATUS(wstatus));

    if (t->hung) {
        t->hangs++;                     /* already logged as HANG */
    } else {
        LOG("CRASH    %-6s PID %d (%s)", t->name, t->pid, t->reason);
        t->crashes++;
    }

    /* A task that keeps failing at the same point has a persistent fault that
     * a restart cannot fix. */
    if (++t->stalled_failures >= MAX_STALLED_FAILURES) {
        LOG("GAVE UP  %-6s %d failures without progress", t->name,
            t->stalled_failures);
        t->status = ABANDONED;
        return;
    }
    t->old_pid = t->pid;
    if (start_worker(id) < 0)
        t->status = ABANDONED;
}

/* Several exits can be merged into one SIGCHLD, hence the loop */
static void reap_children(void)
{
    int wstatus;
    pid_t pid;

    while ((pid = waitpid(-1, &wstatus, WNOHANG)) > 0) {
        double now = now_ms();

        for (int i = 0; i < TASK_COUNT; i++) {
            struct task *t = &tasks[i];

            if (t->pid != pid || t->status != RUNNING)
                continue;

            if (WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == EXIT_DONE) {
                t->status = COMPLETED;
                t->recovering = 0;
                LOG("DONE     %-6s PID %d", t->name, pid);
            } else if (stop_requested) {
                t->status = STOPPED;
            } else {
                /* If a replacement fails too, keep the first timestamp */
                if (!t->recovering)
                    t->detected_at = now;
                t->recovering = 1;
                handle_failure(i, wstatus);
            }
            break;                      /* the slot may hold a new PID now */
        }
    }
}

/* Kills workers whose heartbeats stopped. The restart happens in
 * reap_children() once the kernel reports the exit. */
static void check_heartbeats(void)
{
    static double last_check = 0;
    double now = now_ms();

    /* If the supervisor itself was suspended (Ctrl+Z, paused VM), silence
     * says nothing about the workers. Restart their timers. */
    int was_suspended = now - last_check > HEARTBEAT_TIMEOUT_MS / 2;
    last_check = now;

    for (int i = 0; i < TASK_COUNT; i++) {
        struct task *t = &tasks[i];
        double silence;

        if (t->status != RUNNING || !t->monitored || t->hung)
            continue;
        if (was_suspended) {
            t->last_msg = now;
            continue;
        }
        silence = now - t->last_msg;
        if (silence < HEARTBEAT_TIMEOUT_MS)
            continue;

        LOG("HANG     %-6s PID %d, no heartbeat for %.0f ms, killing it",
            t->name, t->pid, silence);
        t->hung = 1;
        if (!t->recovering)
            t->detected_at = now;
        t->recovering = 1;
        kill(t->pid, SIGKILL);
    }
}

static void record_recovery(struct task *t, uint64_t step, const char *source)
{
    double elapsed = now_ms() - t->detected_at;
    int in_target = elapsed <= RECOVERY_TARGET_MS;
    struct timespec ts;

    t->recovering = 0;
    t->recoveries++;
    t->recovery_total += elapsed;
    if (elapsed > t->recovery_max)
        t->recovery_max = elapsed;
    if (!in_target)
        t->over_target++;

    LOG("RECOVERY %-6s PID %d -> %d, step %llu (%s), %.1f ms%s", t->name,
        t->old_pid, t->pid, (unsigned long long)step, source, elapsed,
        in_target ? "" : " [OVER TARGET]");

    clock_gettime(CLOCK_REALTIME, &ts);
    fprintf(recovery_log, "%lld.%03ld,%s,%d,%s,%d,%llu,%s,%.1f,%s\n",
            (long long)ts.tv_sec, ts.tv_nsec / 1000000, t->name, t->old_pid,
            t->reason, t->pid, (unsigned long long)step, source, elapsed,
            in_target ? "yes" : "no");
    fflush(recovery_log);
}

static void read_messages(void)
{
    struct msg m;

    while (read(msg_pipe[0], &m, sizeof m) == sizeof m) {
        struct task *t;
        const char *source;

        if (m.task_id < 0 || m.task_id >= TASK_COUNT)
            continue;
        t = &tasks[m.task_id];
        if (m.pid != t->pid || t->hung)
            continue;                   /* left over from a dead worker */

        t->last_msg = now_ms();         /* any message is a sign of life */
        if (m.type == MSG_FINISHING)
            t->monitored = 0;
        if (m.type != MSG_READY)
            continue;

        source = m.source == CKPT_PRIMARY ? "checkpoint" :
                 m.source == CKPT_BACKUP  ? "backup"     : "scratch";
        if (m.step > t->last_start_step)
            t->stalled_failures = 0;
        t->last_start_step = m.step;

        if (t->recovering)
            record_recovery(t, m.step, source);
        else
            LOG("START    %-6s PID %d, step %llu (%s)", t->name, t->pid,
                (unsigned long long)m.step, source);
    }
}

/* ---------- setup and summary ---------- */

static void signal_workers(int sig)
{
    for (int i = 0; i < TASK_COUNT; i++)
        if (tasks[i].status == RUNNING)
            kill(tasks[i].pid, sig);
}

static int running_count(void)
{
    int n = 0;

    for (int i = 0; i < TASK_COUNT; i++)
        n += tasks[i].status == RUNNING;
    return n;
}

static void remove_checkpoints(void)
{
    static const char *const suffixes[] = { "", ".bak", ".tmp" };
    char path[CKPT_PATH_MAX + 16];

    for (int i = 0; i < TASK_COUNT; i++) {
        for (int k = 0; k < 3; k++) {
            snprintf(path, sizeof path, "%s%s", tasks[i].path, suffixes[k]);
            if (unlink(path) < 0 && errno != ENOENT)
                perror(path);
        }
    }
}

/* Returns the exit status of the supervisor */
static int print_summary(void)
{
    static const char *const status[] = {
        "running", "completed", "stopped", "abandoned"
    };
    int failed = 0;

    printf("\n--- SUMMARY ---\n");
    for (int i = 0; i < TASK_COUNT; i++) {
        struct task *t = &tasks[i];

        printf("%-6s %s, crashes: %d, hangs: %d, recoveries: %d", t->name,
               status[t->status], t->crashes, t->hangs, t->recoveries);
        if (t->recoveries)
            printf(", recovery avg/max: %.1f / %.1f ms",
                   t->recovery_total / t->recoveries, t->recovery_max);
        printf("\n");
        if (t->status == ABANDONED || t->over_target)
            failed = 1;
    }
    if (stop_requested)
        printf("Run the same command again (without -r) to resume.\n");
    return failed;
}

static void usage(FILE *out, const char *prog)
{
    fprintf(out, "Usage: %s [options]\n"
            "  -d DIR  checkpoint directory         (default: checkpoints)\n"
            "  -i MS   checkpoint interval          (default: 1000, min 10)\n"
            "  -s US   delay between steps          (default: 20000, 50-300000)\n"
            "  -r      remove old checkpoints and start over\n"
            "  -h      show this help\n", prog);
}

static int parse_int(const char *text, int min, int max, int *out)
{
    char *end;
    long value;

    errno = 0;
    value = strtol(text, &end, 10);
    if (errno || end == text || *end != '\0' || value < min || value > max)
        return -1;
    *out = (int)value;
    return 0;
}

int main(int argc, char *argv[])
{
    int reset = 0, opt;

    while ((opt = getopt(argc, argv, "d:i:s:rh")) != -1) {
        int bad = 0;

        switch (opt) {
        case 'd':
            ckpt_dir = optarg;
            bad = strlen(ckpt_dir) > CKPT_PATH_MAX - 64;
            break;
        case 'i':
            bad = parse_int(optarg, 10, INT_MAX, &interval_ms) < 0;
            break;
        case 's':
            bad = parse_int(optarg, 50, 300000, &step_delay_us) < 0;
            break;
        case 'r':
            reset = 1;
            break;
        case 'h':
            usage(stdout, argv[0]);
            return 0;
        default:
            usage(stderr, argv[0]);
            return 1;
        }
        if (bad) {
            fprintf(stderr, "%s: invalid value for -%c: %s\n", argv[0], opt, optarg);
            return 1;
        }
    }
    if (optind < argc) {
        usage(stderr, argv[0]);
        return 1;
    }
    if (access("./worker", X_OK) != 0) {
        fprintf(stderr, "./worker not found: run 'make' and start the "
                "supervisor from the repository root\n");
        return 1;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    started_at = now_ms();

    if (mkdir(ckpt_dir, 0755) < 0 && errno != EEXIST) {
        perror(ckpt_dir);
        return 1;
    }
    for (int i = 0; i < TASK_COUNT; i++)
        snprintf(tasks[i].path, sizeof tasks[i].path, "%s/%s.ckpt",
                 ckpt_dir, tasks[i].name);

    /* One supervisor per directory. The lock is inherited by the workers, so
     * a new supervisor cannot start while old workers are still running. */
    char path[CKPT_PATH_MAX + 16];
    snprintf(path, sizeof path, "%s/.lock", ckpt_dir);
    int lock_fd = open(path, O_RDWR | O_CREAT, 0644);
    if (lock_fd < 0) {
        perror(path);
        return 1;
    }
    if (flock(lock_fd, LOCK_EX | LOCK_NB) < 0) {
        if (errno == EWOULDBLOCK)
            fprintf(stderr, "%s is in use by another supervisor or its workers\n",
                    ckpt_dir);
        else
            perror("flock");
        return 1;
    }
    if (reset)
        remove_checkpoints();

    snprintf(path, sizeof path, "%s/recovery.csv", ckpt_dir);
    recovery_log = fopen(path, reset ? "we" : "ae");
    if (!recovery_log) {
        perror(path);
        return 1;
    }
    fseek(recovery_log, 0, SEEK_END);
    if (ftell(recovery_log) == 0) {
        fprintf(recovery_log, "time,task,old_pid,reason,new_pid,resume_step,"
                "source,recovery_ms,within_target\n");
        fflush(recovery_log);
    }

    /* Workers inherit the write end but not the read end */
    if (pipe(msg_pipe) < 0) {
        perror("pipe");
        return 1;
    }
    if (fcntl(msg_pipe[0], F_SETFD, FD_CLOEXEC) < 0 ||
        fcntl(msg_pipe[0], F_SETFL, O_NONBLOCK) < 0) {
        perror("fcntl");
        return 1;
    }

    /* Signals stay blocked except inside ppoll(). This closes the race where
     * a signal arrives after the flags are checked but before the wait. */
    sigset_t blocked, wait_mask;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGCHLD);
    sigaddset(&blocked, SIGINT);
    sigaddset(&blocked, SIGTERM);
    sigprocmask(SIG_BLOCK, &blocked, &wait_mask);
    sigdelset(&wait_mask, SIGCHLD);
    sigdelset(&wait_mask, SIGINT);
    sigdelset(&wait_mask, SIGTERM);

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigchld;
    sigaction(SIGCHLD, &sa, NULL);
    sa.sa_handler = on_stop;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    LOG("supervisor PID %d, checkpoint interval %d ms, directory %s",
        getpid(), interval_ms, ckpt_dir);
    for (int i = 0; i < TASK_COUNT; i++)
        if (start_worker(i) < 0)
            tasks[i].status = ABANDONED;

    int stop_sent = 0;
    double stop_sent_at = 0;
    while (running_count() > 0) {
        struct pollfd pfd = { .fd = msg_pipe[0], .events = POLLIN };
        struct timespec timeout = { 0, HEARTBEAT_INTERVAL_MS * 1000000L };

        if (ppoll(&pfd, 1, &timeout, &wait_mask) < 0 && errno != EINTR) {
            perror("ppoll");
            signal_workers(SIGTERM);
            return 1;
        }

        read_messages();
        if (child_exited) {
            child_exited = 0;
            reap_children();
        }
        if (!stop_requested)
            check_heartbeats();

        if (stop_requested && !stop_sent) {
            LOG("stopping, workers are saving their state");
            signal_workers(SIGTERM);
            stop_sent = 1;
            stop_sent_at = now_ms();
        } else if (stop_requested && now_ms() - stop_sent_at > SHUTDOWN_TIMEOUT_MS) {
            signal_workers(SIGKILL);    /* last checkpoint remains valid */
        }
    }
    fclose(recovery_log);
    return print_summary();
}

/*
 * workloads.c - Example workloads: primes, pi, scores
 *
 * All three are deterministic: a run with failures must produce exactly the
 * same result as a run without. The tests rely on this property.
 */
#include "workloads.h"

#include <stdio.h>
#include <string.h>

/* ---------- primes: count primes up to 3,000,000 ---------- */

#define PRIMES_STEPS    1500
#define PRIMES_PER_STEP 2000            /* numbers tested per step */

static int is_prime(uint64_t n)
{
    if (n < 2)
        return 0;
    if (n % 2 == 0)
        return n == 2;
    for (uint64_t d = 3; d * d <= n; d += 2)
        if (n % d == 0)
            return 0;
    return 1;
}

static int primes_init(struct task_state *s)
{
    s->total_steps = PRIMES_STEPS;
    s->u.primes.next = 1;
    return 0;
}

static int primes_step(struct task_state *s)
{
    for (int i = 0; i < PRIMES_PER_STEP; i++, s->u.primes.next++) {
        if (is_prime(s->u.primes.next)) {
            s->u.primes.count++;
            s->u.primes.largest = s->u.primes.next;
        }
    }
    return 0;
}

static void primes_result(const struct task_state *s, char *buf, size_t size)
{
    snprintf(buf, size, "count=%llu, largest=%llu",
             (unsigned long long)s->u.primes.count,
             (unsigned long long)s->u.primes.largest);
}

/* ---------- pi: Monte Carlo estimate ---------- */

#define PI_STEPS    1500
#define PI_PER_STEP 20000               /* samples per step */
#define PI_SEED     0x9E3779B97F4A7C15u /* arbitrary, must be nonzero */

/* xorshift64. The hidden state of rand() cannot be saved, so the generator
 * state lives in the checkpoint and the sequence continues after a restart. */
static double next_random(uint64_t *rng)
{
    *rng ^= *rng << 13;
    *rng ^= *rng >> 7;
    *rng ^= *rng << 17;
    return (double)(*rng >> 11) / 9007199254740992.0;   /* 2^53, gives [0,1) */
}

static int pi_init(struct task_state *s)
{
    s->total_steps = PI_STEPS;
    s->u.pi.rng = PI_SEED;
    return 0;
}

static int pi_step(struct task_state *s)
{
    for (int i = 0; i < PI_PER_STEP; i++) {
        double x = next_random(&s->u.pi.rng);
        double y = next_random(&s->u.pi.rng);
        if (x * x + y * y < 1.0)
            s->u.pi.inside++;
        s->u.pi.samples++;
    }
    return 0;
}

static void pi_result(const struct task_state *s, char *buf, size_t size)
{
    double pi = 0.0;

    if (s->u.pi.samples)
        pi = 4.0 * (double)s->u.pi.inside / (double)s->u.pi.samples;
    snprintf(buf, size, "pi=%.8f, samples=%llu", pi,
             (unsigned long long)s->u.pi.samples);
}

/* ---------- scores: process "id;score;score" lines from a file ---------- */

#define SCORES_FILE "examples/scores.txt"

/* An open FILE cannot be checkpointed; its byte offset is saved instead */
static FILE *scores_file;

static int scores_init(struct task_state *s)
{
    char line[256];

    scores_file = fopen(SCORES_FILE, "re");
    if (!scores_file) {
        perror(SCORES_FILE);
        return -1;
    }
    while (fgets(line, sizeof line, scores_file))
        s->total_steps++;               /* one step per line */
    s->u.scores.best = -1;
    return 0;
}

static int scores_step(struct task_state *s)
{
    char line[256], id[36];
    int a, b;

    if (fseek(scores_file, (long)s->u.scores.offset, SEEK_SET) != 0 ||
        !fgets(line, sizeof line, scores_file))
        return -1;
    s->u.scores.offset = ftell(scores_file);

    if (sscanf(line, "%35[^;];%d;%d", id, &a, &b) == 3) {
        s->u.scores.sum += (uint64_t)(a + b);
        if (a + b > s->u.scores.best) {
            s->u.scores.best = a + b;
            strcpy(s->u.scores.best_id, id);
        }
    }
    return 0;
}

static void scores_result(const struct task_state *s, char *buf, size_t size)
{
    /* Bounded: a restored state may lack a terminator */
    snprintf(buf, size, "sum=%llu, best=%d (%.*s)",
             (unsigned long long)s->u.scores.sum, s->u.scores.best,
             (int)sizeof s->u.scores.best_id, s->u.scores.best_id);
}

/* ---------- workload table ---------- */

static const struct workload workloads[] = {
    { "primes", primes_init, primes_step, primes_result },
    { "pi",     pi_init,     pi_step,     pi_result     },
    { "scores", scores_init, scores_step, scores_result },
};

const struct workload *workload_find(const char *name)
{
    for (size_t i = 0; i < sizeof workloads / sizeof workloads[0]; i++)
        if (strcmp(workloads[i].name, name) == 0)
            return &workloads[i];
    return NULL;
}

void state_describe(const void *state, char *buf, size_t size)
{
    const struct task_state *s = state;
    const struct workload *w = workload_find(s->task);
    char result[128] = "?";

    if (w)
        w->result(s, result, sizeof result);
    snprintf(buf, size, "%-6.*s step %4llu/%llu  %s", (int)sizeof s->task,
             s->task, (unsigned long long)s->step,
             (unsigned long long)s->total_steps, result);
}

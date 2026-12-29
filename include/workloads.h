/*
 * workloads.h - Example applications that run under checkpoint protection
 *
 * A task's state must hold everything needed to resume it. Nothing else
 * survives a restart.
 */
#ifndef WORKLOADS_H
#define WORKLOADS_H

#include <stddef.h>
#include <stdint.h>

struct task_state {
    char     task[16];
    uint64_t step;              /* completed steps */
    uint64_t total_steps;
    union {
        struct {
            uint64_t next;      /* next number to test */
            uint64_t count;
            uint64_t largest;
        } primes;
        struct {
            uint64_t rng;       /* generator state */
            uint64_t inside;
            uint64_t samples;
        } pi;
        struct {
            int64_t  offset;    /* byte position in the input file */
            uint64_t sum;
            int32_t  best;
            char     best_id[36];
        } scores;
    } u;
};

struct workload {
    const char *name;
    int  (*init)(struct task_state *s);     /* initial state, -1 on error */
    int  (*step)(struct task_state *s);     /* one unit of work, -1 on error */
    void (*result)(const struct task_state *s, char *buf, size_t size);
};

const struct workload *workload_find(const char *name);
void state_describe(const void *state, char *buf, size_t size);

#endif

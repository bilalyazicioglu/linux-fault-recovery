/* ckptinfo.c - Validates checkpoint files and prints their contents */
#include <stdio.h>
#include <time.h>

#include "checkpoint.h"
#include "workloads.h"

int main(int argc, char *argv[])
{
    int invalid = 0;

    if (argc < 2) {
        fprintf(stderr, "Usage: %s checkpoints/*.ckpt\n", argv[0]);
        return 1;
    }
    for (int i = 1; i < argc; i++) {
        struct ckpt_header hdr;
        struct task_state state;
        char text[256], when[32] = "?";
        const char *error = ckpt_read_file(argv[i], &hdr, &state, sizeof state);

        if (error) {
            printf("%s\n    INVALID: %s\n", argv[i], error);
            invalid = 1;
            continue;
        }
        time_t t = (time_t)hdr.timestamp;
        struct tm *tm = localtime(&t);
        if (tm)
            strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", tm);
        state_describe(&state, text, sizeof text);
        printf("%s\n    checkpoint #%llu, PID %d, %s, CRC %08x\n    %s\n",
               argv[i], (unsigned long long)hdr.sequence, hdr.pid, when,
               hdr.crc, text);
    }
    return invalid;
}

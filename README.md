# linux-fault-recovery

A small process supervisor and checkpoint library for Linux, written in C. It runs several worker processes, detects workers that crash or hang, and restarts them from their last valid checkpoint.

The project is a compact, readable implementation of these mechanisms, meant for study and experimentation. It is not intended for production use. See [Known limitations](#known-limitations).

## Features

- **Process supervision:** workers are started with `fork`/`exec` and reaped with `waitpid`. Signals are handled race-free with `ppoll`.
- **Two failure detectors:** `SIGCHLD` for crashes, heartbeats over a pipe for hangs.
- **Application-level checkpoint/restart:** each worker periodically saves an explicit state structure to its own file.
- **Checkpoint integrity:** files are replaced atomically, validated with CRC32, and backed by the previous checkpoint.
- **Bounded restarts:** a task that fails five times without making progress is abandoned.
- **Fault-injection tests:** crashes, hangs, corrupted files, supervisor death and persistent faults.

## Architecture

```
                         supervisor
          fork/exec, SIGCHLD + waitpid, heartbeat timeout
              |               |               |          ^
              v               v               v          |
       worker (primes)   worker (pi)   worker (scores)   |  pipe: READY,
              |               |               |----------+  HEARTBEAT, FINISHING
              v               v               v             (from every worker)
        primes.ckpt        pi.ckpt       scores.ckpt
        primes.ckpt.bak    pi.ckpt.bak   scores.ckpt.bak
```

| Path | Purpose |
|---|---|
| `src/supervisor.c` | Starts, monitors and restarts workers; measures recovery time |
| `src/worker.c` | Runs one workload under checkpoint protection |
| `src/checkpoint.c` | Checkpoint library: save, validate, restore, periodic thread |
| `src/workloads.c` | Three deterministic example workloads |
| `src/ckptinfo.c` | Validates checkpoint files and prints their contents |

The workloads count primes, estimate pi by Monte Carlo sampling, and process a text file of synthetic records (`examples/scores.txt`). Because they are deterministic, a recovered run can be compared exactly with a failure-free one.

## How it works

**Crash detection.** The kernel sends `SIGCHLD` when a worker dies. The supervisor reaps it with `waitpid`, records the cause and starts a replacement.

**Hang detection.** A stopped or stalled worker does not exit, so no signal arrives. Each worker therefore sends a heartbeat about every 100 ms from the thread that does the work. After 600 ms of silence the supervisor kills the worker with `SIGKILL` and handles it as a crash.

**Checkpointing.** A second thread in each worker copies the state under a mutex, releases the mutex, and then writes the copy to disk. The workload never waits for disk I/O. A save writes a temporary file, calls `fsync`, renames the current checkpoint to `.bak`, and renames the temporary file into place.

**Restart.** A new worker loads the primary checkpoint. If it is missing or fails validation, the worker loads the backup, and if that fails too it starts from scratch. Work done since the loaded checkpoint is repeated.

[docs/design.md](docs/design.md) covers the file format, the crash windows of a save, and the main design decisions.

## Build and usage

Requires Linux, GNU make, and GCC or Clang. There are no other dependencies.

```bash
make
./supervisor            # finishes in about 30 seconds
```

Run it from the repository root.

| Option | Meaning | Default |
|---|---|---|
| `-d DIR` | checkpoint directory | `checkpoints` |
| `-i MS` | checkpoint interval | 1000 |
| `-s US` | delay between steps, 50 to 300000 | 20000 |
| `-r` | remove old checkpoints and start over | |

`Ctrl+C` makes the workers save their state and exit. Running the same command again without `-r` resumes them.

## Failure injection

Start `./supervisor -r -s 50000` in one terminal and inject failures from another:

```bash
pkill -KILL -f "^worker primes"     # crash
pkill -SEGV -f "^worker pi"         # crash with another signal
pkill -STOP -f "^worker scores"     # hang, caught by the heartbeat timeout
./ckptinfo checkpoints/*.ckpt       # inspect the checkpoints
cat checkpoints/recovery.csv        # measured recoveries
```

Output from such a run (checkpoint lines omitted):

```
[  0.000 s] supervisor PID 31055, checkpoint interval 1000 ms, directory checkpoints
[  0.002 s] START    primes PID 31057, step 0 (scratch)
[  0.002 s] START    scores PID 31059, step 0 (scratch)
[  0.003 s] START    pi     PID 31058, step 0 (scratch)
[  5.021 s] CRASH    primes PID 31057 (signal 9 - Killed)
[  5.022 s] RECOVERY primes PID 31057 -> 31069, step 100 (checkpoint), 1.3 ms
[  8.645 s] HANG     scores PID 31059, no heartbeat for 617 ms, killing it
[  8.647 s] RECOVERY scores PID 31059 -> 31077, step 160 (checkpoint), 1.7 ms
```

A task that always crashes at the same step can be simulated with an environment variable. The supervisor abandons it and the other tasks finish normally:

```bash
FAULT_INJECT=primes:300 ./supervisor -r -i 200 -s 2000
```

## Testing

```bash
make test
make clean test SANITIZE=address,undefined
make clean test SANITIZE=thread
```

| Test | Checks |
|---|---|
| `separate_files` | Each task writes its own complete checkpoint |
| `crash_storm` | 18 crashes with five different signals; every worker resumes from a checkpoint |
| `hang_detection` | Workers stopped with `SIGSTOP` are detected and replaced |
| `corrupt_files` | Damaged primary falls back to the backup; damaged backup falls back to a fresh start |
| `supervisor_crash` | Workers exit after the supervisor is killed; a new supervisor resumes them |
| `persistent_fault` | A task that always crashes is abandoned without affecting the others |
| `invalid_arguments` | Malformed option values are rejected |

Every recovered task must produce exactly the result of the failure-free reference run. CI builds with GCC and Clang, treats warnings as errors, and also runs the tests under AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer.

## Performance

Two latencies matter, and they behave differently:

- **Detection latency:** from the failure until the supervisor notices it.
- **Recovery latency:** from detection until the replacement has loaded its state and reports ready. This is the value in `recovery.csv`.

`make bench` injects 50 crashes (`SIGKILL`) and 50 hangs (`SIGSTOP`) into one worker. One run gave:

| Failure | Latency | Median | p95 | Max |
|---|---|---|---|---|
| Crash | Detection | 0.6 ms | 0.7 ms | 0.8 ms |
| | Recovery | 1.3 ms | 1.4 ms | 1.5 ms |
| | Total | 2.0 ms | 2.0 ms | 2.0 ms |
| Hang | Detection | 584.5 ms | 601.6 ms | 631.5 ms |
| | Recovery | 1.5 ms | 1.8 ms | 2.2 ms |
| | Total | 586.0 ms | 603.0 ms | 633.0 ms |

Environment: virtual machine with 2 vCPUs (Intel Xeon, 2.60 GHz), Linux 6.18, ext-family file system, GCC 13.3 with `-O2`. Total latency is measured with millisecond timestamps by the benchmark script, so sub-millisecond detection values are approximate. The state is 88 bytes; larger states, slower storage or a loaded machine will give different numbers.

Hang detection dominates and is set by the heartbeat timeout, not by the restart. The measured value can be slightly below 600 ms because the timeout counts from the last heartbeat before the failure.

## Known limitations

- **Work is repeated after a failure.** Progress since the last checkpoint, normally up to about one interval, is lost and computed again.
- **Checkpointing is not transparent.** The application must put everything it needs into its state structure. Memory, open files and sockets are not captured.
- **Workloads must tolerate re-execution.** External side effects of a repeated step would happen twice.
- **The supervisor is a single point of failure.** It has to be restarted manually. A worker that is stopped when the supervisor dies can keep the directory lock until it is continued or killed.
- **Heartbeats detect stalls, not wrong results.** A step longer than 600 ms is treated as a hang, and a stall during the final save is not detected.
- **CRC32 detects accidental corruption only.** It does not protect against deliberate modification.
- **Checkpoints are not portable.** They are raw structures tied to the architecture and the state layout.
- **Restarts have no backoff,** and the set of tasks is fixed at compile time.
- **Durability depends on the storage stack.** Process crashes are tested; power loss is not.

## Project Background & Contributors

This project was originally developed at Marmara University as part of the BLM3003 Operating Systems course.

Contributors:

- Ahmet Bilal Yazıcıoğlu
- Ali Talha Yurtseven
- Bora Ceylan
- Ramazan Yusuf Uçak

Released under the [MIT License](LICENSE).

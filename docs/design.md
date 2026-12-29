# Design notes

## Checkpoint file

A checkpoint is a 40-byte header followed by the raw state structure, in native byte order.

| Field | Type | Meaning |
|---|---|---|
| `magic` | u32 | `0x54504B43` |
| `version` | u32 | format version, currently 1 |
| `state_size` | u32 | size of the state that follows |
| `crc` | u32 | CRC32 of header and state, computed with this field set to 0 |
| `sequence` | u64 | incremented by every successful save |
| `timestamp` | i64 | Unix time of the save |
| `pid` | i32 | process that wrote the file |
| `reserved` | i32 | 0 |

The state is copied into the application only after every check has passed.

## Crash windows of a save

A process crash can interrupt a save at any point. With checkpoint N being written:

| Crash after | `.tmp` | primary | `.bak` | Restart uses |
|---|---|---|---|---|
| start of write | partial N | N-1 | N-2 | N-1 |
| `fsync` | N | N-1 | N-2 | N-1 |
| primary renamed to `.bak` | N | missing | N-1 | N-1 (backup) |
| `.tmp` renamed to primary | missing | N | N-1 | N |

When the backup is used, it is promoted to primary immediately. Otherwise the next save would move a damaged primary over the only valid copy.

`fsync` on the file and its directory is intended to preserve this behavior across power loss, but that depends on the file system and hardware and has not been tested.

## Locking

Each worker has one mutex. It protects the state and the flag that stops the checkpoint thread. The main thread holds it for one step, so a checkpoint always falls between two steps. The checkpoint thread holds it only for a `memcpy`. With a single lock there is no lock ordering to get wrong.

## Signals

The supervisor blocks `SIGCHLD`, `SIGINT` and `SIGTERM` and unblocks them only inside `ppoll`. A signal that arrives after the flags are checked stays pending and interrupts the wait. Handlers only set flags. `waitpid` is called in a loop because several exits can be merged into one `SIGCHLD`.

In a worker, only the main thread accepts `SIGTERM`. The checkpoint thread is created while the signal is still blocked and inherits that mask.

## Process lifetime

- `PR_SET_PDEATHSIG` sends `SIGTERM` to the workers when the supervisor dies. They save their state and exit.
- The `flock` on the checkpoint directory is inherited by the workers. A new supervisor cannot start while old workers may still write checkpoints.
- Core dumps are disabled in workers. With a piped `core_pattern`, a crashed process cannot be reaped until its dump has been processed, which would delay detection.

## Failure policy

- Messages carry the sender's PID. Messages from a worker that has already been replaced are ignored.
- If a replacement fails before it is ready, recovery time still counts from the first failure.
- If the supervisor itself was suspended, the heartbeat timers restart instead of killing healthy workers.
- A failure counts as "without progress" if the worker did not start from a later step than the previous one. After five of these the task is abandoned. A task that crashes before every first checkpoint therefore also ends up abandoned.

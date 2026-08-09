# Task Result Outbox

## Responsibility

`DurableTaskResultOutbox` is the local handoff between process supervision and
the Controller's `ReportTaskState` RPC. A process-exit callback returns success
only after its terminal result is durable in the Agent state directory. The
outbox then delivers records on a separate thread, so Controller latency does
not block child reaping.

Process exits map to Controller states as follows:

| Process exit | Controller task state |
| --- | --- |
| successful exit | `SUCCEEDED` |
| non-zero exit or signal | `FAILED` |
| cancellation | `CANCELED` |
| local lease deadline | `EXPIRED` |
| Agent shutdown | `FAILED` |

Each record includes the task ID, allocation generation, terminal state, and a
diagnostic message containing the allocation ID and available exit status.

## Persistence and retry

The outbox uses one protobuf record per result. It writes a mode-`0600`
temporary file, synchronizes the file, publishes it under a unique pending
name, and synchronizes the directory before accepting the result. A directory
lock prevents two Agent processes from owning one outbox concurrently.

At startup, every pending record is validated and loaded before delivery
begins. A corrupt record fails startup rather than being discarded. Transport
or Controller errors retain the record and retry after the configured delay.
Only a successful RPC removes a record, and the directory is synchronized
after removal. A crash after the Controller applies a result but before local
removal can repeat the report; Controller terminal-state idempotency makes that
safe.

Records are delivered in local filename order. A rejected record remains at
the front of the queue instead of being silently dropped. This fail-closed
behavior preserves evidence but can block later reports until an operator
corrects the Controller or record state.

## Current boundary

The outbox and process executor are reusable runtime components. The production
`drex-agent` composition does not connect them yet. Controller state is also
still memory-resident, so this outbox protects Agent-side results but does not
provide complete control-plane recovery after a Controller restart.

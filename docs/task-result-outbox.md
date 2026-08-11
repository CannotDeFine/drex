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
The Agent validates the final report before serialization and reserves space
for the allocation and exit-status suffix before bounding the process message.
The complete diagnostic remains within 16 KiB, carries an explicit truncation
marker when needed, and never loses its structured identity suffix. A locally
generated process error therefore cannot be durably quarantined merely because
it exceeds the Controller's public message limit.

## Persistence and retry

The outbox uses one protobuf record per result. It writes a mode-`0600`
temporary file, synchronizes the file, publishes it under a unique pending
name, and synchronizes the directory before accepting the result. A directory
lock prevents two Agent processes from owning one outbox concurrently.

At startup, every pending record is validated and loaded before delivery
begins. A corrupt record fails startup rather than being discarded. Transport
and retryable Controller errors retain the record and retry after the
configured delay. Only a successful RPC removes a pending record, and the
directory is synchronized after removal. A crash after the Controller applies
a result but before local removal can repeat the report; Controller
terminal-state idempotency makes that safe.

Records are delivered in local filename order. `ERROR_CODE_RETRY_LATER` retains
the pending record, including an expiry report that arrived before the
Controller's monotonic deadline. Terminal races for the same allocation
generation return a successful `SUPERSEDED` disposition and are removed. Truly
stable identity or validation failures such as `NOT_FOUND`, `INVALID_ARGUMENT`,
or an unreconciled `FAILED_PRECONDITION` are renamed to `.rejected`, preserved
for operator reconciliation, and make the outbox unhealthy without blocking
later records. A rejected record and its unhealthy state survive Agent restart.

## Current boundary

The opt-in CPU execution composition connects the outbox to process exits before
command polling starts. Controller state is still memory-resident, so this
outbox protects Agent-side results but does not provide complete control-plane
recovery after a Controller restart. While rejected records exist, the process
executor rejects new launches. `AgentService.GetStatus` exposes pending and
rejected result counts plus the workload health error.

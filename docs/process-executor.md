# Local Process Executor

## Responsibility

`LocalProcessExecutor` is the node-local implementation boundary behind
`NodeCommandExecutor`. It accepts only Controller launch and cancellation
commands that have already crossed the Agent command-pull channel. It never
builds or invokes a shell command.

Before launch it:

1. revalidates the allocation against the Agent's current node inventory and
   the current Unix lease deadline;
2. validates the process argument vector and environment independently of the
   Controller;
3. resolves the workspace, working directory, executable, and allowed
   executable roots through canonical filesystem paths;
4. rejects a working directory outside the configured workspace root or an
   executable outside every configured executable root;
5. asks the optional DReX scheduling backend for its launch environment and
   prepended library paths.

The child environment starts from the Agent environment. Task values override
inherited values, and scheduling-backend values override task values so a task
cannot silently replace allocation-derived scheduler settings.

## Process lifecycle

The executor uses `fork` followed directly by `execve`; the child performs no
shell expansion. Each allocation starts in a separate process group. Launch is
idempotent by allocation ID, lease generation, task ID, and a canonical process
fingerprint. A duplicate delivery returns the original applied result and does
not fork another child, including after the original lease deadline.

Cancellation sends `SIGTERM` to the complete process group, waits for the
configured grace period, and escalates to `SIGKILL`. Repeated cancellation of a
stopped or absent allocation succeeds. A reaper thread collects every child and
emits one structured `ProcessExitEvent`. At the exact local lease deadline it
uses `SIGKILL`, classifies the exit as lease expiry, and prevents work from
continuing under an expired allocation.

## Current boundary

The executor applies environment produced by any `SchedulingBackend`, including
the XSched CUDA adapter, but the production `drex-agent` does not instantiate it
yet. Exit observers can reject an event handoff and receive it again while the
executor remains active. `DurableTaskResultOutbox` uses that contract to accept
events only after local persistence, but production composition remains a
separate step.

CPU affinity, cgroups, device-node isolation, output capture, workspace
provisioning, durable PID reconciliation, and authentication are not implemented
by this slice. Consequently the executor is covered by deterministic local
tests but must not be presented as a production isolation boundary.

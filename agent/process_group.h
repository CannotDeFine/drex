#pragma once

#include "agent/task_isolator.h"

#include <sys/types.h>

namespace drex::agent {

// The caller must keep the exited group leader waitable (WNOWAIT) until this
// completes, preventing PID/process-group reuse while cleanup is in progress.
// Trusted workloads must not escape their process group using setsid/setpgid.
[[nodiscard]] TaskIsolationCleanupResult CleanupProcessGroup(pid_t leader);

} // namespace drex::agent

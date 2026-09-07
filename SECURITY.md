# Security Policy

## Current security boundary

DReX is a trusted-environment remote-execution system, not a hardened
multi-tenant service. Its Controller, Agent, and Client bRPC endpoints do not
yet authenticate peers or encrypt transport. Keep every endpoint on a trusted
private network or authenticated overlay and do not expose them to the public
Internet.

The current execution path validates allocation ownership, policy-rooted
working directories and executables, and uses cgroup v2 for CPU, node-memory,
and process-count limits. These controls do not provide a complete sandbox:

- submitted workloads and their environment are trusted;
- Controller state is in memory and is not highly available;
- GPU allocation is admission accounting plus optional XSched UP queue control;
- GPU compute, memory, and device isolation are not enforced in hardware;
- XSched and its node-local service are external deployment dependencies.

Run Agents with the least operating-system privilege needed for their cgroup
delegation and configured workspace roots. Treat Agent executable roots,
Controller addresses, overlay-network membership, XSched configuration, and
all task submitters as security-sensitive operational configuration.

## Reporting a vulnerability

Do not disclose vulnerability details in a public issue. Use the repository
host's private security-advisory reporting path, or the private contact method
associated with the project owner's hosting account. Include affected revision,
reproduction steps, impact, and any suggested mitigation. A maintainer will
acknowledge the report, coordinate remediation, and agree on disclosure timing.

## Security review prompts

Security-sensitive changes must consider authentication and transport
protection, allocation-token replay, policy-root and symlink confinement,
command and environment trust boundaries, cgroup and device enforcement,
resource quotas, cancellation and crash cleanup, and the effect of external
backends on the trusted boundary.

# Security Policy

DReX executes uploaded code on remote nodes. The current transport uses
unencrypted bRPC connections and does not yet provide authentication or
workload sandboxing. Do not expose the service to an untrusted network or run
it with more operating-system privileges than required.

Security-sensitive changes must consider:

- authentication and transport encryption;
- workspace path and symlink confinement;
- upload, output, process, and time quotas;
- command and environment trust boundaries;
- allocation-token validation and replay prevention;
- cgroup and device enforcement before process execution;
- cleanup after cancellation, crashes, and lease expiry.

Do not include vulnerability details in a public issue before a maintainer has
had an opportunity to assess the report. Contact the repository owner through
the private contact method associated with the project hosting account.

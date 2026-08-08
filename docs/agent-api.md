# Agent API

## Scope

Each device node runs one `drex-agent`. It connects outbound to the global
Controller for registration and heartbeats and serves the node-local
`drex.agent.v1.AgentService` through bRPC. The current v1 Agent service is an
operational status API; it does not accept tasks or allocation authority.

The listen address and advertised address are intentionally separate. For
example:

```sh
./build/standard/agent/drex-agent \
  --controller_address=10.0.0.10:8070 \
  --node_id=device-node-a \
  --listen_address=0.0.0.0:8063 \
  --advertise_address=10.0.0.11:8063
```

`listen_address` is the local bind address. `advertise_address` is stored in
Controller inventory and must be reachable by future pool clients and
Controller-to-Agent calls.

## Status semantics

`GetStatus` returns the stable node ID, the current Agent process instance ID,
the last acknowledged heartbeat generation, and the current Controller
connection state:

- `STARTING`: the runtime has not completed its first Controller call;
- `REGISTERED`: the latest registration or heartbeat succeeded;
- `RETRYING`: the latest Controller call failed and will be retried;
- `STOPPED`: the runtime has stopped.

When state is `RETRYING`, `last_error_code` and `last_error` describe the latest
failure. A DReX Controller application error uses a stable
`drex.control.v1.ErrorCode`; other values may be bRPC or operating-system
transport errors. Callers must not parse error text for control flow.

## Protocol compatibility and security

`drex.agent.v1` is a new versioned protobuf package, so it changes no existing
wire fields. Within v1, field numbers and enum values are never reused; an
incompatible redesign requires a new package version. Generated protobuf files
remain build artifacts and are not committed.

The current service has no authentication or authorization. `GetStatus` also
exposes operational error text, so the endpoint must remain on a trusted
resource-pool network. A future execution API must authenticate the Controller,
bind requests to the advertised node and active allocation lease, and recheck
the lease immediately before launching any workload.

## Summary

Describe the behavior changed by this pull request and why it is needed.

## Validation

List the exact commands and relevant environment used for validation.

```text
./scripts/check.sh
```

## Hardware evidence

State whether accelerator and network results are simulated, provider-level,
or validated on named physical hardware. Write `not applicable` when the change
does not affect hardware support.

## Risk checklist

- [ ] The change is one reviewable logical unit.
- [ ] Behavior changes include tests or explain why deterministic testing is not possible.
- [ ] Public API or protobuf compatibility has been reviewed.
- [ ] Resource accounting, cleanup, and failure paths have been reviewed.
- [ ] Security and trust-boundary effects have been reviewed.
- [ ] Documentation is updated when workflows or interfaces changed.
- [ ] Hardware-support claims identify their validation level and environment.
- [ ] No build output, model, benchmark result, credential, or machine path is committed.
- [ ] No external source was copied without a compatible license and attribution review.

# process

Plan 37 spawn/wait. `posix_spawn` with an explicit argv. No implicit shell.
`proc_spawn_shell` is refused with `E_EXT_PROC_DENIED`. Timeouts on
`proc_wait` are mandatory. Capability: `proc`.

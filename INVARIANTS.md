# Invariants

Non-negotiable architectural and operational invariants for `OpenAgentsInc/openagents-os`, distilled from CoderOS, Verse OS, and OpenAgents microVM production lessons.

1. **Acyclic public dependency boundary:** `OpenAgentsInc/openagents-os` depends ONLY on `OpenAgentsInc/coax` (`vendor/coax`) and `OpenAgentsInc/psionic` (`vendor/psionic`). Zero private host inventories, SSH keys, personal hardware serials, or credentials enter this repository.
2. **CLI & protocol control plane first:** Every OS capability exposes a versioned local protocol and `--json` CLI address; GUIs and agents invoke the same surface.
3. **Typed capability grants as single source of truth:** Declarative Coax host config renders `/etc/openagents-os/<cap>.json` grants and policy outputs testable purely without booting hardware.
4. **Zero product logic in shell:** OS tools, daemons, power limiters, updaters, recorders, and hardware probes are compiled Coax with `#test`/`#forall`/`#authority` gates.
5. **Zero surviving mutants on `#authority` modules:** Every `#authority` policy (power, isolation, signer, updates, display admission, GPU boot, SASS audit) passes `coax mutate` with 0 surviving mutants.
6. **Immutable system, isolated user data, honest rollback:** Profile B ships read-only A/B root images with boot-counted rollback; user state lives on a separate TPM2-encrypted `/home` that system rollback never touches.
7. **Zero-rebuild escape hatch:** Every graphical session retains `Ctrl+Alt+F2..F6` VT release, hold-`Escape` exit, a non-`exec` login wrapper, a fallback TTY, and the prior boot entry.
8. **Weights & secrets never enter immutable stores or ISOs:** Model GGUFs live in content-addressed user storage or dedicated BlockIO partitions; secrets stay in `oa-signer` or host-only paths outside `/nix/store`.
9. **MicroVM is the minimum boundary for untrusted code:** Agents, external Pylon jobs, and untrusted apps run in isolated microVMs (`AF_VSOCK` RPC + SSRF-hardened egress proxy + secret-masked `VirtioFS`). Keys never sit where untrusted code runs.
10. **Durable log-only crash settlement:** Every agent turn/task settles to exactly one terminal state (`completed` / `failed` / `aborted`); interrupted side-effecting tool calls settle as `unknown-outcome` and are never blindly re-executed.
11. **Bounded everything with typed limit errors:** Queues, buffers, VM counts, step budgets, disk floors (`>= 40 GiB`), `TasksMax`, and `MemoryMax` carry explicit bounds and report structured limit errors.
12. **Hardware quirks live as checked code:** Intel RAPL 125 W + 88% `max_perf_pct` self-healing timers, GPU 100% play / 70% Pylon watt caps, audio device pinning + USB autosuspend disable + frame-liveness checks, and `dmesg --console-off`.
13. **Single-owner hardware daemons with drop-oldest mailboxes:** Exclusive devices (UVC cameras, microphones, raw GPU queues) have one owner fanning out via 1-frame drop-oldest queues.
14. **Time-based controls & honest telemetry:** Gesture, capture, and lease timeouts use wall-clock seconds (never frame counts); skipped/dropped/paced events are logged truthfully; LLM benchmarks place nonces before context.
15. **No raw `*T` pointers in safe Coax & no auto-approve backdoors:** Hardware MMIO/DMA/EFI lives strictly behind audited `#boundary` shims carrying `#effects(foreign, unsafe)`. Hotkeys never bypass `#authority` approvals or enable passwordless sudo by default.
16. **Truthful hardware verification:** Never declare done on compile checks or stubs; every milestone closes on real QEMU/OVMF or target-hardware execution with exact recorded evidence.

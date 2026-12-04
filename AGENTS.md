# AGENTS

Instructions for agents and contributors working in `OpenAgentsInc/openagents-os`.

## Core Rules

- **Start here:** Read [INVARIANTS.md](INVARIANTS.md), [docs/SPEC.md](docs/SPEC.md), and `coax/start-here.md` before changing policies, HALs, drivers, or images. Always invoke `./coax/bin/coax` (never bare `coax`).
- **Standalone public boundary:** `OpenAgentsInc/openagents-os` is **PUBLIC** and depends **ONLY** on `OpenAgentsInc/coax` (`vendor/coax`) and `OpenAgentsInc/psionic` (`vendor/psionic`) via `coax.toml`. Never commit personal host inventories, SSH keys, Tailnet IPs, hardware serials, model weights, or private credentials.
- **Fast compiler setup:** Run `./coax/build.sh` to install the matching checked `coax` binary from `~/.cache/coax-release` or `OpenAgentsInc/coax` GitHub Releases in seconds.
- **Checks & `#authority`:** Write `#test`/`#forall` checks before changing code. Every `#authority` file under `core/policy/` (and any `#authority` file you touch) MUST pass `./coax/bin/coax mutate FILE` with **zero surviving mutants** (mark true equivalents `// mutant: equivalent` with a checkable reason).
- **Zero product logic in shell:** All OS policies, daemons, hardware probes, updaters, and tools are written in Coax. Any tracked `.sh`/`.py`/`.c` file must carry a `Firm reason:` header explaining its narrow platform/wrapper boundary.
- **Done means real hardware / real boot truth:** Compile checks and unit tests are necessary, not sufficient. Verify bare-metal changes in QEMU/OVMF and real GPU hardware, and verify Linux image changes with real QEMU/KVM + `swtpm` boots and host dry-runs.
- **Hooks & commits:** Work in isolated branches/worktrees when making concurrent edits. Stage only files you changed. Never use `--no-verify`. End every commit message with `Co-Authored-By: <model>` and `Agent: <id>`.

## Key Verification Commands

```sh
./coax/build.sh
./scripts/check.sh
./coax/bin/coax test core/policy/isolation-policy.coax
./coax/bin/coax mutate core/policy/isolation-policy.coax
```

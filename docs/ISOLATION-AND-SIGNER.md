# Profile B: Multi-Domain Isolation, `oa-signer` & Durable Execution

Security and runtime architecture for `openagents-os-linux` (`linux/`), addressing the reality of automated Linux kernel LPE discovery, prompt-injected coding agents, and untrusted remote Pylon jobs.

---

## 1. Threat Model & Core Security Principle

A shared Linux kernel and single user account (`uid 1000`) are **not** a security boundary for untrusted code:

- Prompt-injected coding agents execute arbitrary shell/build commands with full access to everything the user can read (`~/.openagents` keys, wallet state, browser cookies, other repositories).
- Automated vulnerability pipelines find Linux kernel LPEs cheaply across syscalls, `io_uring`, netfilter, filesystems, and BPF; DAC permissions (`0600`) and containers sharing the host kernel do not stop kernel memory-corruption LPEs.
- External Pylon compute jobs run someone else's workload on your GPU.

**Principle:** *One machine, many trust domains. Hardware virtualization (KVM microVMs) is the minimum boundary for untrusted code, and keys never sit where untrusted code runs.*

---

## 2. Trust Domain Topology

```mermaid
flowchart LR
    subgraph Host["Domain 0: Minimal Trusted Host (RO NixOS / tmpfs root)"]
        Comp["oa-compositor (Wayland + Vulkan + #lease DMABUF)"]
        VMM["KVM / Firecracker VMM + Coax virtio devices"]
        BPF["Coax BPF: oa-sched-ext + oa-lsm"]
        Egress["Host Egress Proxy (AF_VSOCK :10421, SSRF/RFC1918 block)"]
        Signer["oa-signer (dedicated UID, TPM2-sealed Nostr + wallet)"]
    end

    subgraph AgentVM["Ephemeral Agent Workroom (KVM MicroVM, <1.5s boot)"]
        Repo["VirtioFS project dir (.env/.aws/.npmrc masked)"]
        Agent["Coding agent / native toolchains (git, coax, clang, cargo)"]
    end

    subgraph PylonVM["Ephemeral Pylon Job (KVM MicroVM)"]
        Job["External compute job + bounded GPU proxy"]
    end

    subgraph AppVM["Untrusted GUI App (KVM MicroVM)"]
        GuiApp["App + virtio-gpu cross-domain context"]
    end

    Agent -->|"AF_VSOCK :10420 (tool/MCP RPC)"| VMM
    Agent -->|"AF_VSOCK :10421 (allowlisted HTTP)"| Egress
    VMM -->|"scoped sign/pay request"| Signer
    GuiApp -->|"virtio-gpu buffer (#lease)"| Comp
    PylonVM -->|"job-only endpoints"| Egress
```

### Host Hardening Baseline (Domain 0)

Every `openagents-os-linux` image enforces (verified by automated image tests):

- Read-only `/nix/store` + `tmpfs` `/` (immutable A/B root)
- Zero `setuid` / `setgid` binaries on root
- Unprivileged user namespaces disabled (`kernel.unprivileged_userns_clone=0`)
- Kernel lockdown (`lockdown=integrity`), `NoNewPrivileges=yes` across services
- `wheelNeedsPassword = true` by default; no listening `sshd` by default
- Explicit `git.safeDirectories` allowlist (never `*`)
- Loopback-only control ports asserted against firewall rules at build time

---

## 3. `oa-signer`: Isolated Key & Wallet Custody (`linux/signer/`)

`oa-signer` is a small Coax daemon running under a dedicated unprivileged system UID (`oa-signer`), listening only on a restricted `AF_UNIX` socket and host-side `AF_VSOCK` proxy:

- **Custody:** Holds Nostr private keys and wallet secrets sealed to the machine's TPM2 (`/dev/tpmrm0`). Plaintext key material exists only transiently in memory and is wiped with Coax's `secure_zero(...)` immediately after use.
- **Unprivileged isolation test:** A test running as the interactive user (`pilot`) attempting to open the sealed key store MUST fail with `EACCES`.
- **`#authority` Policy (`core/policy/signer-policy.coax`, 0 surviving mutants):**
  - **Nostr signing:** Explicit event-kind allowlist per domain (agent domains cannot sign arbitrary wallet/delegation/metadata events).
  - **Payments / Credits:** Hard per-transaction cap and rolling 24-hour cap; requests exceeding thresholds pause for explicit human approval in the OS HUD / desktop prompt.
  - **Scoped tokens:** Mints short-lived (e.g., 600s) audience-scoped model/API tokens for microVM workrooms instead of ever passing master bearer tokens into guests.
  - **Epoch revocation:** Matches `host_grants.coax` epoch semantics so revoking a domain invalidates all outstanding grants immediately.

---

## 4. Ephemeral MicroVM Workrooms (`linux/vmm/`)

Mirroring OpenAgents' proven arm64 Cowork Linux microVM design (`AF_VSOCK` + `VirtioFS` + egress proxy), adapted for Linux KVM/Firecracker:

1. **Admission (`core/policy/isolation-policy.coax`, `#authority`):**
   - Enforces `max_vms = min(free_ram_gb / vm_ram_gb, total_cores / vm_cpus, 64)` and hard `free_disk_gb >= 40`.
   - Refuses over-capacity spawns with a typed error naming the exact limit, current usage, and knob.
2. **Sub-1.5s Minimal Linux Guest:**
   - Read-only squashfs/ext4 base image with `git`, `coax`, `clang`, and build toolchains; ephemeral writable overlay discarded on teardown.
   - Guest processes never share the host PID, mount, IPC, or network namespaces.
3. **Workspace Mount (`VirtioFS` + Secret Masking):**
   - Mounts ONLY the single target repo/worktree directory — never `$HOME`, never `~/.openagents`, never `~/.ssh`.
   - Masks secret-bearing files (`.env*`, `.npmrc`, `.aws`, `.netrc`, private key patterns) unless explicitly granted by `#authority` domain policy.
4. **Dual `AF_VSOCK` Channels (Zero Raw Host Network):**
   - Guest has **no** direct LAN/WAN interface.
   - **Port `10420`:** Typed tool / MCP JSON-RPC bridge (`order_run`, events, diff delivery, `coax-desk` requests).
   - **Port `10421`:** Host egress HTTP/TLS proxy enforcing per-domain host allowlists and **post-DNS SSRF / RFC1918 / loopback / link-local / metadata-IP blocking** (defeating DNS rebinding).
5. **Cross-Domain GUI Panels (`virtio-gpu`):**
   - Untrusted GUI apps run inside a microVM and export framebuffers over `virtio-gpu` cross-domain contexts; `oa-compositor` imports them as Vulkan textures via scoped `#lease` regions, never trusting guest pixel/protocol parsers with host privileges.

---

## 5. Durable Execution & Crash Settlement (`core/agent/`)

Adopting the Flue / Agent OS log contract (`ch035-flue-and-agent-os.md`):

- **Accepted-work contract:** Every admitted agent submission appends to a durable per-session log and must settle to **exactly one** terminal record (`completed`, `failed`, or `aborted`) across crashes or power loss.
- **Conservative crash recovery (no double side effects):**
  - Partial assistant streams close as `aborted`.
  - Recorded tool outputs are preserved.
  - Interrupted ordinary / side-effecting tool calls (shell commands, git pushes, payments, OS updates) are **never blindly re-executed** — they settle with a structured `unknown-outcome` record so the model inspects live state before deciding next steps.
  - Only explicitly declared `idempotent: true` / read-only tools auto-replay.
- **Non-authoritative fold checkpoints:** Snapshot caches accelerate log replay; any checksum or schema mismatch falls back cleanly to full log replay.

---

## 6. Kernel-Level Coax via `coax c --bpf` (`linux/bpf/`)

Instead of writing fragile kernel modules (`.ko`), OpenAgents OS targets two safe Linux BPF extension points using a restricted `coax c --bpf` compiler profile (bounded loops, no recursion, no floats, `<= 512 B` stack, `#authority` mutation-tested before the kernel verifier sees it):

1. **`oa-sched-ext.coax` (`sched_ext` CPU scheduler):**
   - Encodes real workstation priority classes: **16.6 ms display compositor frames > interactive input & voice > local Psionic inference > background builds (`coax`/`cargo`/`nix`)**.
   - Prevents the historical build-starvation/OOM class; any scheduler fault falls back automatically to the default Linux CFS/EEVDF scheduler.
2. **`oa-lsm.coax` (BPF-LSM enforcement hooks):**
   - Generated directly from `host.coax` domain grants to enforce file-open, exec, and socket policies at kernel LSM hook entry points.

# Core HAL Contracts (`core/hal/`)

Narrow, typed Coax `#boundary` interfaces decoupling the freestanding OpenAgents OS core (`core/`) from the underlying substrate (`bare/` UEFI Ring-0 vs `linux/` multi-domain host).

Planned HAL modules (M0–M5):

- `gpu_ops.coax` — 8-function compute/DMA HAL (`probe`, `init`, `alloc`, `dma_copy`, `submit_compute`, `wait_u64`, `fill_launch`, `query_telemetry`).
- `llm_ops.coax` — 8-function model-agnostic inference HAL (`reset`, `encode`, `decode_piece`, `prefill`, `greedy_head`, `decode_step`, `commit_last`, `get_info`).
- `display_ops.coax` — framebuffer / KMS / Vulkan scanout, input polling, and VT release/reacquire.
- `net_ops.coax` — non-blocking TCP/HTTP/SSE transport over Ring-0 NIC rings or POSIX/`AF_VSOCK` sockets.
- `signer_ops.coax` — TPM2-backed Nostr signing, wallet balance/payment admission, and scoped token minting.
- `vm_ops.coax` — ephemeral microVM lifecycle (`spawn_workroom`, `vsock_rpc`, `teardown`, `capacity_budget`).

Safe Coax outside `core/hal/` never touches raw pointers or hardware registers directly.

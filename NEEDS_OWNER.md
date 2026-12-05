# Needs Owner

All 13 OpenAgents OS epic issues (`#1`–`#13`) and all upstream `OpenAgentsInc/coax` compiler prerequisites (`--freestanding`, `--no-float`, scoped `#lease`, and `coax c --bpf`) are **complete, verified on real physical hardware, and closed (`13 / 13`)**.

There are **no pending owner hardware gates or manual sign-offs** remaining for the initial 13-issue epic:
- `#5`: Verified on physical NVIDIA GeForce RTX 4080 (`AD103`, `10de:2704`) via VFIO UEFI (`GSP_INIT_DONE`, `0xC9C0`, `0xC7B5`, `256/256` exact smoke kernel words, live `48°C` / `P0` telemetry).
- `#7`: Verified on physical RTX 4080 with full `Qwen4-35B-A3B-UD-Q4_K_M` (`35.18 GB`, `38.46 tok/s` prefill, `33.62 tok/s` decode) and **0-ULP IEEE-754 bit-exact hex parity (`3/3` step-0 top logits + `24/24` greedy tokens)** against Linux `psionic/platform/qwen4-cuda.c`.
- `#8`: Verified on physical RTX 4080 + `1280x800` GOP + Ring-0 `e1000` DHCP/HTTP/SSE (`BOOTX64_M3_OS.EFI`, live Qwen4 `set_theme` tool execution, cooperative `#script` hot-reload, fault isolation, live `curl` SSE stream & `patch_web_ui`).
- `#10`: Verified on physical dual-card workstation (`card2` NVIDIA RTX 4080 `2560x1440` + `card1` Intel UHD 770 `1920x1080` rotated 90°, `cpu_readbacks == 0`, `foot`, rootless `Xwayland :50`, `virtio-gpu` GBM DMABUF direct scanout, physical `tty2 <-> tty1` VT switch with `stuck_keys == 0`).

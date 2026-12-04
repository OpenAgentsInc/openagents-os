# Public Example Hosts (`examples/`)

Public, placeholder host declarations demonstrating `workstation` and `build-host` profiles.

- `examples/build-host.coax` → `examples/build-host.json`: Headless Linux build-host (`example-build-host`, user `pilot`).
- `examples/workstation.coax` → `examples/workstation.json`: Dual-boot workstation with dual displays including a 90-degree rotated side monitor (`example-workstation`, user `pilot`, `dual_boot_specialisation = true`).

## Usage

```sh
./coax/bin/coax run examples/build-host.coax | python3 -m json.tool
./coax/bin/coax run examples/workstation.coax | python3 -m json.tool
```

To regenerate the committed JSON snapshots (and matching Nix flake fixtures under `linux/nix/fixtures/`):

```sh
./coax/bin/coax run examples/build-host.coax > examples/build-host.json
./coax/bin/coax run examples/workstation.coax > examples/workstation.json
cp examples/build-host.json linux/nix/fixtures/build-host.json
cp examples/workstation.json linux/nix/fixtures/workstation.json
```

Personal host definitions (machine-specific hardware files, SSH keys, Tailnet configs, device serials) live strictly in a separate private host repository (e.g. `openagents-os-hosts`), never here.

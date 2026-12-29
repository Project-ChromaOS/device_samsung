# device_samsung

[![CI](https://github.com/Project-ChromaOS/device_samsung/actions/workflows/ci.yml/badge.svg)](https://github.com/Project-ChromaOS/device_samsung/actions/workflows/ci.yml)
[![License: GPL-3.0](https://img.shields.io/badge/License-GPL--3.0-blue.svg)](LICENSE)

Samsung device enablement repository for [**Project ChromaOS**](https://github.com/Project-ChromaOS/ChromaOS).

Each Samsung model lives in its own `<codename>/` subdirectory (for example, `gts7fewifi/` for Galaxy Tab S7 FE Wi-Fi `SM-T733`). Vendor-shared assets (if any) can be placed under `common/`.

## Supported Devices

| Codename | Model | SoC | Status | Directory |
|---|---|---|---|---|
| [gts7fewifi](gts7fewifi/) | Galaxy Tab S7 FE Wi-Fi (SM-T733) | SM7325 | Experimental / source-only | [Board notes](gts7fewifi/README.md) |

The SM-T733 is a source-only port. Its kernel, DTB, module bundle and private firmware are staged during the locked image build. CI validates the manifest, source checksums, scripts and unit tests in a fresh checkout. Run the strict file and binary checks after staging. See the [board instructions](gts7fewifi/README.md).

## Repository Layout

```text
device_samsung/
├── .github/workflows/ci.yml   # Validates every */device.yaml directory
├── common/                    # Optional vendor-shared assets
└── <codename>/                # One directory per device model (e.g. gts7fewifi/)
    ├── device.yaml
    ├── README.md
    ├── flash.sh
    ├── boot/
    ├── kernel/
    ├── firmware/
    ├── rootfs-overlay/
    └── state-overlay/
```

## Adding a Samsung Device

1. Scaffold a new board directory from the workspace root:
   ```bash
   python3 ChromaOS/tools/new-device.py --vendor samsung --codename <codename> --soc <soc>
   ```
   (Defaults to `../device_samsung/<codename>`.)
2. Populate `device.yaml`, `kernel/`, `boot/`, `firmware/`, `rootfs-overlay/`, `state-overlay/`, `flash.sh`, and `<codename>/README.md`.
   - Keep UNIX symlinks and executable permissions intact (work inside Linux / WSL2 rather than NTFS Windows `git.exe`).
3. Validate strictly before submitting a Pull Request:
   ```bash
   python3 ChromaOS/tools/validate-device.py --device ./device_samsung/<codename> --strict-files
   ```
4. Open a Pull Request to `Project-ChromaOS/device_samsung` adding `<codename>/`.
5. Register `boards/samsung-<codename>.yaml` in [`Project-ChromaOS/build`](https://github.com/Project-ChromaOS/build) using:
   ```yaml
   device_repo:
     url: https://github.com/Project-ChromaOS/device_samsung.git
     branch: main
     dir: device_samsung
     subdir: <codename>
   ```

## Community

- **QQ Group (交流群)**: `1092274657`
- **Docs & Wiki**: https://code002.xyz/

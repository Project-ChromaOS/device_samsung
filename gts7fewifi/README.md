# Samsung Galaxy Tab S7 FE Wi-Fi (SM-T733, gts7fewifi)

This is the normal v62 FydeOS 23.1 port for SM7325. Use the matching locked build checkout, Linux kernel, ChromaOS tools, UEFI and container platform. This device tree contains the board manifest, userspace overlay, HAL sources and component tests. It does not include a boot template, stock firmware or an installer.

## Inputs

The [board inputs](tools/sources.json) identify the external firmware subtree. The [third-party source notes](third_party/README.md) list the camera headers, GNSS sources, binder interfaces and Hexagon RPC sources included here. Obtain only material you can use. The vendor speaker protection pair and the modem module come from the matching SM-T733 firmware. Do not substitute other devices, microphone recordings, personal calibration, NV partitions or user data.

- Camera headers are staged and link libraries are checked by [prepare.sh](tools/camera/prepare.sh). The libraries are extracted from the pinned Pi 5 base.
- The sensor build uses a separate patched Hexagon RPC daemon. It installs the matching source archive, patch, build instructions and license alongside the binaries.
- [GNSS](tools/gnss/build.sh) builds the transport and modem services. The Android service uses the Android 13 AIDL API and the target binder library. Do not restart MPSS repeatedly during a boot.
- [ARC32](tools/build-arc32.sh) builds Mesa 26.2.5 Freedreno against the target libdrm ABI. The 32-bit dependency belongs to the board recipe. A driver with a different library name needs separate integration and testing.
- [Debian](tools/linux/seed.py) verifies the base archive, signed index and package hashes before installing packages in an isolated AArch64 VM.

## Checks and limits

Run the locked build instructions in the build repository. From the workspace root run `python3 -B ChromaOS/tools/validate-device.py --device device_samsung/gts7fewifi --strict-files` after staging, then the KVM image verifier and `bash device_samsung/gts7fewifi/tests/test-normal-boot.sh`. The latter compares the packaged kernel, DTB, command line and initramfs with the associated build.

These checks do not certify a tablet boot. The original v62 hardware work included display, touch, audio, camera diagnostics, Bluetooth and Linux microphone permission testing. One indoor location report did not establish a satellite fix. Outdoor GNSS, Android location permissions, OTG hotplug, both DP orientations and powered dock PD/PPS remain unverified. Preserve existing STATE, Linux data and recovery. The normal image contains a USB maintenance interface. Use a trusted physical connection.

## Integration

The reviewed scripts under `hooks` run in the image build VM. The initramfs staging script also runs on the packaging host. The standalone helper prepares the maintenance console, reads a local clock reference when available and starts Bluetooth setup from the original host mount. Keep any locally provisioned clock and controller address files private. The rootfs hook installs board configuration, camera declarations and the read-only ARC layers before generating the binderfs variants. The verification hook checks the release inside the VM.

Run `python3 -B -m unittest discover -s tests -v` from this board directory, with ChromaOS and device_samsung checked out in the same workspace. Run `bash device_samsung/gts7fewifi/tools/build-vm.sh --verify-only` at the workspace root to verify the compressed release again. The additional Linux integration harness under `tests/linux` is only for a disposable target test namespace. Do not run it on a live installation.

The v62 boot configuration enables developer mode, permissive SELinux and unauthenticated USB ACM maintenance commands, including status, logs and reboot. Use only trusted hosts and do not publish logs. Linux runs in namespaces with a shared host kernel and network. Mapped desktop groups and the render node are defined by the read-only device overlay.

## Source notices

Preserve the SPDX licenses in each source. The ChromaOS-derived hook code uses GPL-3.0-only. Separate helper programs retain their own licenses. The upstream QRTR, rmtfs and tqftpserv license texts and the patched Hexagon RPC source bundle are staged during the build. The Linux guest test harness comes from the matching cros-container integration. Firmware, stock images, archives, build tools, and generated binaries are excluded. Check each input's terms before obtaining or redistributing it.

### Camera tests

From the workspace root, use `bash device_samsung/gts7fewifi/tools/camera/build.sh --host-test` for the synthetic image, exposure, auto-focus and JPEG checks. The host suite needs g++, libjpeg, libexif and the address and undefined-behavior sanitizers. With the Pi 5 raw input and camera headers available, use `--lab` to cross-compile the HAL and ARM64 test programs, `--queue-test` for host queue and flush checks and `--switch-test` for the switching test binary. Building these programs does not access a camera. The optional recording tests use a separate OpenH264 checkout at the commit in `tests/build-codec.sh`. They are outside the image build.

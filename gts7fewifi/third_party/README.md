# Sources used by the SM-T733 build

The first four projects below are fetched at the listed commits by [fetch-msm.sh](../tools/fetch-msm.sh). Only the interface headers, AIDL and notices in the remaining rows are stored here. Authors retain credit and the license terms in each file and directory. The board integration applies changes to disposable copies. No upstream project endorses this port.

| Directory | Source and revision | Local use |
| --- | --- | --- |
| qrtr | [linux-msm/qrtr](https://github.com/linux-msm/qrtr/tree/29e36ae164389580a0f8ea7a7fdb728140ae978d) | QRTR library and headers |
| rmtfs | [linux-msm/rmtfs](https://github.com/linux-msm/rmtfs/tree/b30a3eb38f9af283f18dbd3c7755653efc52c094) | Board build selects the read-only RAM backend and applies rmtfs-once.patch |
| tqftpserv | [linux-msm/tqftpserv](https://github.com/linux-msm/tqftpserv/tree/d46637eb3394177eba8b511353d61a74ba382016) | Server with board-owned firmware path handling |
| hexagonrpc | [linux-msm/hexagonrpc](https://github.com/linux-msm/hexagonrpc/tree/3702396f3ef64a9e56af3aabc4d926f7007dd7ea) | Source tree except GitHub workflow. The board applies hexagonrpc-registry.patch |
| android-13 | AOSP [GNSS AIDL v2](https://android.googlesource.com/platform/hardware/interfaces/+/refs/tags/android-13.0.0_r1/gnss/aidl/aidl_api/android.hardware.gnss/2/) and [binder NDK headers](https://android.googlesource.com/platform/frameworks/native/+/refs/tags/android-13.0.0_r1/libs/binder/ndk/) | Interface definitions and headers only. Supply the host compiler and runtime separately |
| libcamera | [libcamera v0.3.0](https://github.com/libcamera-org/libcamera/tree/v0.3.0/include/android) | Android headers and license files |
| libjpeg-turbo | [libjpeg-turbo 3.0.0](https://github.com/libjpeg-turbo/libjpeg-turbo/tree/3.0.0) | Public JPEG headers and notices |
| platform2 | [ChromiumOS camera headers](https://chromium.googlesource.com/chromiumos/platform2/+/487bd7a5c16467d9307e098bb22e689ea11e6ad6/camera/include/cros-camera/) | Four camera ABI headers with ChromiumOS license |

From the device directory run `sha256sum -c tools/third-party.sha256` to verify the imported files. The board scripts and patches live outside these directories.

# EXPERIMENTAL — MFNet v3 on OpenCDSP

Hardware-specific prototype based on Valve Gamescope 3.17.0. Tested on a Vivobook with Snapdragon X Elite, Gentoo, Linux 7.4.0-rc1, OpenCDSP ABI 1/FW16 and a 120 Hz Wayland session. Requires a compatible quarantine-enabled driver, firmware and matching MFNet v3 model. Weights and firmware are separate and are not distributed here.

## Usage on a configured system

Steam launch options

```
gamescope-npufg %command%
```

For native games run `gamescope-npufg -- /path/to/game [args]`. Select 1920×1080 SDR in the game. F8 toggles FG x2 and originals only. The launcher requests a 120 Hz virtual display and does not impose an FPS limit. CS2 uses forced mouse grab, a separate low-priority Vulkan queue layer and -insecure. Do not use this experimental setup in protected multiplayer. Other titles retain their arguments and may be incompatible.

The GPU packs inputs into DMA-BUF and warps the intermediate frame. The NPU estimates motion. There is no CPU copy of frame tensors. The HUD uses separate shared memory for text and its graph. OUT counts presentation feedback and FG counts only presented synthetic frames. A busy pipeline may coalesce inputs. A 120 Hz display cannot present every submission above 120 FPS.

## Measurements

| Workload | NPU busy | Average unused time per source frame |
| --- | ---: | ---: |
| 1080p synthetic 60 → 120, 960 draws | 65.0% | 5.8 ms |
| CS2, median 64 input and 120 presented FPS | 73.7% | 4.1 ms |

The synthetic run completed 959 jobs with a 10.393 s increase in the driver busy counter over a nominal 16 s. CS2 figures are medians over 25 roughly one-second samples selected for 60–66 input and 115–123 reported presentations per interval, including sampling jitter. These describe high-output segments, not a full-match average. The final game session ended with mailbox_fault=0. The optional priority capability check was built after these runs.

A separate QuickSRNet Small x2 benchmark at 1280×720 took 8.77 ms median ioctl wall time and 7.97 ms DSP time, excluding packing, synchronization and presentation. It shared the device with another client. This exceeds both average budgets, even for one SR inference per original. Combined SR and FG were not benchmarked. Average spare time is not a guaranteed contiguous scheduling window.

## Build and integration notes

Build Gamescope using the upstream Meson instructions with the 3.17.0 dependencies. The additional compute shaders are included in src/meson.build. The runtime files here are a reference for a custom system, not a portable installer.

From this directory, run `bash verify.sh` for mock power and quarantine checks. Build the daemon using `cc -O2 strict-source/daemon/npufgd-zc.c -o npufgd-zc`. Build runtime/low.c as a shared library with -fPIC. For runtime/hud.c generate layer.h and layer.c from wlr-layer-shell-unstable-v1.xml using wayland-scanner client-header and private-code, and xdg.c from xdg-shell.xml using private-code. Link these sources with wayland-client and cairo.

The reference layout uses /usr/local/bin/gamescope-npufg and /usr/local/libexec/gamescope-npufg/ containing gamescope, hud, low.so, low/low.json, npufgd-zc and session.py. The socket and service templates in runtime/ use a fixed local UID. Review them before deployment. The root-owned /etc/gamescope-npufg.conf must define CLIENT_UID matching SocketUser, MODEL_DIR, DRIVER_ID from open_cdsp/srcversion, WEIGHTS_SHA256 and STAGES_SHA256 for trusted local files. The session manager expects the Vivobook-specific remoteproc, debugfs power state, gavno-render.service and stock npufgd.socket. It enforces exclusive access and a 20 second cooldown. Never bypass quarantine or reuse DMA buffers following an untrusted completion.

# oem-aa-mod

Custom `LD_PRELOAD` shims for the Mazda CMU (Connectivity Master Unit)
infotainment system. Each shim targets one specific OEM `.so` (e.g.
`blmjciaapa.so`) and is deployed into a single PID via `sm.conf`'s
`<environ_var>` mechanism. Cross-compiled on WSL/Linux with the
`m3-toolchain` and deployed to the head unit via SD card.

> **Disclaimer.** This is an unofficial, community-developed
> modification. It is not affiliated with, endorsed by, supported by,
> or in any way associated with Mazda Motor Corporation or any of its
> subsidiaries. "Mazda" and related names are used only descriptively
> to identify the hardware these modifications run on. Use at your
> own risk; installing it may void your vehicle warranty and there is
> no warranty of any kind from the authors (see [LICENSE](LICENSE)).

Why multiple binaries: each preload library is scoped to one OEM
library it patches and one PID it lives in, so failures stay isolated
and each shim only carries the symbols and code its target host
actually needs.

## Repository layout

| Path | Purpose |
| --- | --- |
| `mazda/` | Source code and build system for the on-device shims. Anything that gets cross-compiled lives here. |
| `mazda/patches/` | One subdirectory per OEM `.so` we patch. The directory name is the OEM library's basename without the extension. |
| `mazda/patches/blmjciaapa/` | Sources for `libpatch-blmjciaapa.so` — hooks into `blmjciaapa.so` (loaded by the `{L_jciAAPA}` `sm_svclauncher` PID) to add Android Auto touch passthrough, HUD guidance (including the GAL 1.6 maneuver/lane guidance relayed from the `aap_service` shim), and an optional mute→media bridge that pauses the phone's Android Auto media on a user mute and resumes it on unmute. |
| `mazda/patches/aap_service/` | Sources for `libpatch-aap_service.so` — hooks into `aap_service` (the Android Auto projection daemon) to advertise GAL protocol 1.6, so the phone sends the richer navigation (maneuver, lanes, distance), and relays those frames to `libpatch-blmjciaapa.so` for the HUD. Optional: only needed with `use_protocol_v1_6 = true`. |
| `mazda/patches/svcjcinavi/` | Sources for `libpatch-svcjcinavi.so` — hooks into `svcjcinavi.so` (the OEM navigation service PID) to merge Android Auto HUD guidance with the OEM nav engine's so the head-up display doesn't flicker between the two. Also passes the Android Auto speed limit on to the HUD and keeps the cluster compass alive (`compass_always_on`). Needed for the HUD with `hud_transport = svcnavi` (the default) and for the compass; runs with or without the navigation SD card. |
| `mazda/tools/` | Plain on-device programs (not shims): the wireless-AA helpers `aaw_listend` / `aaw_handler`, and `aa_splimit`, which reads the speed-limit sign off the Android Auto screen for the HUD and the traffic-sign camera ([docs/speed_limit.md](docs/speed_limit.md)). `mkcountries.py` builds the country border file. Built with `make -C mazda tools`. |
| `resources/speed_limit/` | Data for `aa_speed_limit`: the country border file `countries.bin` (from Natural Earth) and one folder per navigation app (`google_maps/`, `waze/`: sign geometry and digit templates). |
| `mazda/Makefile` | Multi-target cross-compile build system. Targets: `make debug`, `make release` (default), `make all`, `make <patch>` / `make <patch>-debug`, `make clean`. Outputs go to `mazda/build/{debug,release}/libpatch-<patch>.so`. |
| `mazda/m3-toolchain/` | Git submodule: ARM Cortex-A9 NEON GCC 4.9.1 cross toolchain (`arm-cortexa9_neon-linux-gnueabi`) plus sysroot matching the CMU's glibc. Source: <https://github.com/lmagder/m3-toolchain>. |
| `mazda/build/` | Build output. Ignored by git. `debug/` is `-O0 -g3`, `release/` is `-O3 -flto -Wl,--gc-sections -Wl,-s`. |

## Android Auto speed limit

With `aa_speed_limit = true` the speed limit Google Maps shows on the Android Auto screen
goes to the HUD in place of the OEM navigation's limit (which stays as the fallback while AA
shows none), and with it to the traffic-sign camera, which reads the same frame as its
navigation input. The limit is read off the screen, so it is **advisory only**: it can be
wrong or late, and posted signs always take precedence. Setup, limitations and logs:
[docs/speed_limit.md](docs/speed_limit.md).

## Building from source

Building the shims and adding new patch targets is covered in
[docs/build.md](docs/build.md).

## Install

Installing a prebuilt release and the on-device setup are covered in
[docs/installation.md](docs/installation.md).

## Toolchain notes

- Triple: `arm-cortexa9_neon-linux-gnueabi`
- Arch flags: `-march=armv7-a -mtune=cortex-a9 -mfpu=neon`
- Always built with `--sysroot=mazda/m3-toolchain/arm-cortexa9_neon-linux-gnueabi/sysroot` so headers/libs come from the CMU's glibc, not the host.
- `-static-libstdc++` to avoid a runtime libstdc++ mismatch on the device.

## License & attribution

This project is licensed under the GNU Affero General Public License
v3.0 — see [LICENSE](LICENSE). Portions are derived from the
[Trevelopment/headunit](https://github.com/Trevelopment/headunit)
project, also under AGPL-3.0. See [NOTICE.md](NOTICE.md) for the
attribution and a copyleft summary.

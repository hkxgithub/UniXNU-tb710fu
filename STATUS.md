# TB710FU Clean-Room Status

> Authoritative compact status (hard limit: <= 80 lines; enforced by `.githooks/pre-commit`).
> `main` is the release branch. Functional work is on `dev`.

## Dev integration · 2026-12-05

- `dev` merged the display, touch, wireless, speaker, shutdown and power-observation series at `7b7ddb925f4805ffd2ce5b6ed8d149ef630a1c29`. CDC includes `tail`, `power` and `cores`. The DMA unwind experiment was kept in existing evidence refs.
- The merged tree's native arm64e build is tracked in [run 47497013686](https://github.com/limingerf/UniXNU-tb710fu/actions/runs/47497013686). The v87 runtime used source `19a38c0fa06397b0b1a35e8c00b4178f1e5eeba8`, [run 47488247457](https://github.com/limingerf/UniXNU-tb710fu/actions/runs/47488247457), prelinked kernel SHA-256 `2b4eb4028d8fb6b04fef765daa2974061f68dd4c44998a80110e076f24b1d493`. Read-only USB enumeration showed CDC on COM5.
- Follow-up commits publish a time-weighted CPU vote and utilization window, remove the frame floor from idle CPU domains, protect Wi-Fi `PreferredOrder` XML, and validate WCN7850 BHI/BHIe offsets and the shared Bluetooth/WLAN power sequence.
- Host results: Wi-Fi 108/108, Bluetooth C model 319/319, touch 392/392, audio 313/313 with stock ACF absent, power, CDC and display layout/ABI passed. The Bluetooth IOKit syntax model lacks an `IODeviceTreeSupport.h` fixture.
- v80 bench, source `bc704bd938b8a11ac7081d515edea5fbe6d9570b`, [run 47471756422](https://github.com/limingerf/UniXNU-tb710fu/actions/runs/47471756422), kernel SHA-256 `7841f994718fad279303f5adcf1f12365b9f98ee79d2d941069e12ec0421c32a`. The lab log `out/pl16-47471756422-v80-power-observation/power-benchmark.log` has SHA-256 `94da658c8dd0980e4a20bc279c7f3b03ef1ab62c359e8db3d965bea557bce664`.
- Across eight v80 snapshots, GPU DCVS reported level 1 at 231 MHz and 0% busy. L3 voted 2035 MHz and CPU DDR voted level 9 in each snapshot. XNU separately reported 67% recent CPU for one `PerfPowerService` thread over about 134 s. All PMIC samples had USB input at 8.81–8.82 W; CPU EPSS voltages are OPP targets. Per-rail V/I and GPU residency are still unknown.
- GPU source audit: the CX/MX bootstrap posts a `0x180` ARC level through RPMh; TCS cleanup clears command state. The runtime HFI startup does not request IFPC and its 231 MHz vote does not establish GX collapse. Verify vote ownership and residency before changing rail policy.
- `IODisplayWrangler` is present in v80 IORegistry. Its backlight path is opt-in through `--extra tb710fu-backlight=2 --experimental tb710fu-backlight`. Both argument sets pass the 1020-byte loader limit at 1013 B.
- Hardware acceptance is open for active touch-to-display latency, display idle/wake, orderly PSCI shutdown/restart, saved Wi-Fi and paired Bluetooth reconnect, and CoreAudio HAL to speaker playback. UFS already uses 32 interrupt-driven slots and zero-copy DMA; app cold-launch and queue-latency measurements are pending. Iris power, SMMU and HFI remain prerequisites to a VideoToolbox hardware path.

## Current Gate

- **v61 release baseline on `main`**: **HARDWARE VERIFIED — MACOS 27.3 120 Hz DESKTOP + NATIVE WI-FI 7 + NATIVE BLUETOOTH + TOUCH + VIRTUAL KEYBOARD**
- **Verified Kernel**: Run `47271591537` (`807f408`, strict prelink `kernel.macho` `143,441,920` B, sha256 `5830d5c3...`), auto-login Data `46738687177` (`data.dbr` `21,848,208` B), L3 `NativeMetal@60f4f9f`.
- **Verified Runtime Assets (`assets/verified/`)**:
  - `v55-nativemetal-touch-wifi-bt.gpuaddon` (`28,995,528` B, 21 entries, sha256 `6e205919...`)
  - `v55-nativemetal-touch-wifi.trustcache` (`451,420` B, 6 modules, sha256 `da96cb59...`)
- **v61 Boot-Args**: 989 B validated (`vsync=120`, `fb-gamma=2`, `tb710fu-dpu-scanout=1`, `dpu-scanout=2`, `gpu-power=9`, `gpu-metal=1`, `adsp=2`, `battery=1`, `tb710fu-cpufreq=4`, `tb710fu-touch=3`, `tb710fu-keys=1`, `tb710fu-backlight=1`, `wifi=5`, `bt=4`).

## Hardware-Verified Milestones (`v54`–`v61`)

1. **120 Hz Zero-Copy 4-Pipe DPU Direct Scanout**: `vsync=120` with `VIG0..3` (`copy=0`, `misses=0`, notch-free ADT) + Adreno 750 `NativeMetal@60f4f9f` (`stage=9/9`, DCVS `903 MHz`).
2. **Wi-Fi 7 (WCN7850 `17cb:1107`, `wifi=5`)**: SM8650 Stage-1 SMMU + MHI/QRTR/QMI/ath12k + `org.unixnu.wifi.control` (`unixnu-wpa_supplicant`) + native `IO80211Controller` (`en1`, `IFNET_SUBFAMILY_WIFI`, `Apple80211` UserClient); connected via macOS Control Center / System Settings (>1.05 GB transferred, zero drops).
3. **Bluetooth (WCN7850 QUP2 SE6, `bt=4`)**: 3 Mbaud <1 s firmware load (`hmtbtfw20.tlv` + `hmtnv20.bin`, `BTFW.HAMILTON.2.0.1-00442-PATCHZ-1`), QCA IBS (`0xFE/0xFD/0xFC`), Apple/Broadcom VSC shim (`0xFC79`/`0xFC5A`/`0x0C5A`/`0x0C5B` + LE `oat`), programmed unicast `BD_ADDR`, `/dev/cu.BLTH` + native `bluetooth` IOService; `BlueTool` + `bluetoothd` online and working via macOS Control Center / System Settings.
4. **Touch, Keys, Backlight PM & Virtual Keyboard**: NT36532 SPI touch (`tb710fu-touch=3`), SPMI keys (`tb710fu-keys=1`), dual SY7758 backlight PM (`tb710fu-backlight=1`), and `TB710FU Keyboard` virtual USB HID keyboard (`type <text>` via COM5).
5. **Battery & CPU DVFS**: ADSP PAS/GLINK `IOPMPowerSource` battery telemetry + EPSS/L3 frequency scaling (`tb710fu-cpufreq=4`).

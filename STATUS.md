# TB710FU Clean-Room Status

> Authoritative compact status (hard limit: <= 80 lines; enforced by `.githooks/pre-commit`).
> `main` is the release branch. Functional work is on `dev`.

## Dev integration · 2026-12-05

- `dev` merged the display, touch, wireless, speaker, shutdown and power-observation series at `7b7ddb925f4805ffd2ce5b6ed8d149ef630a1c29`. CDC includes `tail`, `power` and `cores`. The DMA unwind experiment was kept in existing evidence refs.
- The merged source passed native arm64e compilation. The `MH_EXECUTE` kernel is 28,012,120 B, SHA-256 `703543e5cf57277e62759dbcb28bcaa71c1d01cd14cc660b6d82264698f45e5f`. Artifact `15922754959`, 10,755,176 B, SHA-256 `7edeba90d1a5547447f1ba6cf947c0f75e7f903512586970907a8d7ef8afc836`, matched the downloaded archive. [Run 47497013686](https://github.com/limingerf/UniXNU-tb710fu/actions/runs/47497013686)
- The follow-up kernel source `969613724ce3f7e3fbaee1ae82eb97950f55c4cc` passed native arm64e and strict prelink. UniXNU `0c1bac3d51a3009dca1708b15a5198f4b43d057a`, XNU `ac9718fb1af618d5ce8678d0dc6e8a58f252216f`, native input SHA-256 `835ea1be059e461d21422c40412edf7ee67e9ec21bfa884d0d04a6e1701ff0b5`. The fileset has 79 entries, 143,474,688 B, SHA-256 `84aba10e5c1362b1ca1b38184baef735466ee70bf1cb1cec54c55602618d2b67`, complete mapping, and zero missing or stubbed imports. Cloud and local pinned DarwinBoot parser checks passed. Artifact `15923996051`, 39,801,455 B, SHA-256 `e92f3f8511b0b0390c36e561f11fcf396dc5da5f481abcb5b5d4a793a2b230d0`, matched the downloaded archive. Hardware boot is pending. [Run 47497988193](https://github.com/limingerf/UniXNU-tb710fu/actions/runs/47497988193)
- Runtime evidence in the handoff is from v87, source `19a38c0fa06397b0b1a35e8c00b4178f1e5eeba8`, [run 47488247457](https://github.com/limingerf/UniXNU-tb710fu/actions/runs/47488247457), prelinked kernel SHA-256 `2b4eb4028d8fb6b04fef765daa2974061f68dd4c44998a80110e076f24b1d493`. Read-only USB enumeration showed CDC on COM5.
- Follow-up commits publish a time-weighted CPU vote and utilization window, remove the frame floor from idle CPU domains, protect Wi-Fi `PreferredOrder` XML, and validate WCN7850 BHI/BHIe offsets and the shared Bluetooth/WLAN power sequence. CPU vote telemetry originated at `24bce9696f635f39aa15e5ac169dc2ffc8b84e05`. The CPU frame-floor model passed eight load cases under UBSan.
- Host results: Wi-Fi 108/108, Bluetooth C model 319/319, touch 392/392, audio 328/328 with stock ACF SHA-256 `d882509c3467c61fff6bc5c266a01a139c4ca75779ec3f105253855bc9f4a331`. Power, CDC, WCN rail/PMU and display layout/ABI checks passed. The Bluetooth IOKit syntax model lacks an `IODeviceTreeSupport.h` fixture.
- The source-storage packager now loads the historical reporter verifier on the diagnostic path. Host packaging checks passed 14 tests and skipped four retained-artifact tests. This packaging tool is outside the kernel inputs.
- v80 bench, source `bc704bd938b8a11ac7081d515edea5fbe6d9570b`, [run 47471756422](https://github.com/limingerf/UniXNU-tb710fu/actions/runs/47471756422), kernel SHA-256 `7841f994718fad279303f5adcf1f12365b9f98ee79d2d941069e12ec0421c32a`. The lab log `out/pl16-47471756422-v80-power-observation/power-benchmark.log` has SHA-256 `94da658c8dd0980e4a20bc279c7f3b03ef1ab62c359e8db3d965bea557bce664`.
- Across eight v80 snapshots, GPU DCVS reported level 1 at 231 MHz and 0% busy. L3 voted 2035 MHz and CPU DDR voted level 9 in each snapshot. XNU separately reported 67% recent CPU for one `PerfPowerService` thread over about 134 s. All PMIC samples had USB input at 8.81–8.82 W. CPU EPSS voltages are OPP targets. Per-rail V/I and GPU residency are still unknown.
- The CX/MX bootstrap posts a `0x180` ARC level through RPMh. TCS cleanup clears command state. HFI startup omits an IFPC request and the runtime report exposes the 231 MHz vote. GX collapse and runtime CX/MX vote ownership still need verification.
- `IODisplayWrangler` is present in v80 IORegistry. Its backlight path is opt-in through `--extra tb710fu-backlight=2 --experimental tb710fu-backlight`. Both argument sets pass the 1020-byte loader limit at 1013 B.
- The audio service defaults to mode 0. Appending `audio=4` would produce 1021 B. An audio test profile omitting the optional `tb710fu-gop-frame=1` and adding `audio=4` validates at 1001 B.
- TB710FU VPU source: the device-exported tree has `qcom,sm8650-vidc-v2` at `0x0aa00000`, SPI 174, nonsecure SIDs `0x1940` and `0x1947`. Board firmware `vpu33_4v.mbn` SHA-256 is `8e15610b19adf2cfd7194032ad8f64366b1af3ae64c514d35a6d321c048be5c6`. The pinned UniXNU tree documents the QcomIris/VideoToolbox path for SM8550, and its component tree does not include that driver.
- Hardware acceptance is open for active touch-to-display latency, display idle/wake, orderly PSCI shutdown/restart, saved Wi-Fi and paired Bluetooth reconnect, and CoreAudio HAL to speaker playback. UFS already uses 32 interrupt-driven slots and zero-copy DMA. App cold-launch and queue-latency measurements are pending. Iris power, SMMU and HFI remain prerequisites to a VideoToolbox hardware path.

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

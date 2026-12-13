# TB710FU Clean-Room Status

> Authoritative compact status (hard limit: <= 80 lines; enforced by `.githooks/pre-commit`).
> `main` is the release branch; active hardware bring-up is on `dev`.

## Hardware-Verified Subsystems on `dev` (Updated 2026-12-13)

- **USB 3.0 5 Gbps OTG Host & Instant Auto-Mount (`3b791c1`, `6c782e5`)**: SM8650 QMP USB3 PHY (165 DTB settings, Type-C GPIO orientation, PM8550B rail, QSCRATCH/DWC3 PIPE clock switch), `site.AppleUSBXHCI` (`0xf88`) balanced Host↔CDC teardown, per-attempt early-U3 resume (`kern.tb710fu_otg_usb3=8` default, `tb710fu-otg-usb3=0` USB2 fallback), and `LU3LFPSRXTIM` (~300 ns U3 exit) + `snps,dis-u1/u2-entry-quirk`. B-slot `otg-v22-als-signed` (`242C5A91-703F-3000-9ACC-34DC72AE8146`) verified in both Type-C orientations: 5 Gbps enumeration in 254 ms, auto-mount `/Volumes/Ventoy`, 89.3–90.1 MB/s read with 0 link errors, clean return to `COM5` CDC.
- **Auto-Brightness / ALS (`48c978a`, `tb710fu-als=1`)**: PR #4 `Tb710fuSensors` + `sensors.pack` (`288,793` bytes from stock `android_vendor_lenovo_TB710FU`, installed at `/private/var/firmware/qcom/sm8650/xiaoxin/gt/sensors.pack`). FastRPC registry (`opens=424`, `reads=603`) and QRTR SSC (`5:21`, `suid=1`, `sub=1/1`) verified on hardware with live STK6B9X lux telemetry and smooth SY7758 backlight tracking.
- **Iris33 HW Video Decode (`9f516e9`)**: SM8650 Iris33 VPU (`vpu33_4v.mbn`) + Apps SMMU + `VtParavirt` (`phase=2 stage=6 err=0 fault=0 vtpv_rc=1`); `VTDecompressionSession` hardware H.264 & HEVC decode verified (`DecCreate=0 usingHW=1`).
- **Adreno 750 NativeMetal, Thermal/DVFS & 60/120/144 Hz Display (`417d310`, `84cc04e`, `86b8382`, `13a6cde`)**:
  - Zero-copy 4-pipe DPU direct scanout (`VIG0..3`) with stride/32 MiB bounds checks and 60/120/144 Hz support.
  - NativeMetal fixes: AIR vertex attribute float reflection (fixed inverted models), `fs_kill` `A6XX_LATE_Z` + `fs_prefetch` fix (fixed alpha-cutout leaf flicker), `CADisplayLink` high-refresh unlock without PAC crash.
  - Coordinated CPU/GPU thermal DVFS (`Tb710fuCpuFreq` + `Tb710fuA750`, 84–91°C soft taper, 578 MHz floor) + dynamic refresh-aligned touch HID coalescing (`touch_hid` −86%); PlayCover Minecraft PE runs up to 120 FPS (avg `gpuwait` 1.68 ms, 0 faults).
- **Four-Speaker Audio (`c3a1945`, `c5b4069`)**: All four AW88461 amps (`0x34`–`0x37`, GPIO2 reset pad claimed for `0x36`) + ADSP AudioReach 48 kHz stereo playback + `Tb710fuAudio.driver` CoreAudio HAL verified on hardware.
- **Wi-Fi 7 & Bluetooth (WCN7850)**: `wifi=5` native `IO80211Controller` + `unixnu-wpa_supplicant` (>1 GB traffic, 0 drops); `bt=4` 3 Mbaud UART + QCA IBS + Apple/Broadcom VSC shim + native `bluetoothd`/`BlueTool` online in macOS Control Center.
- **Core Platform**: Internal UFS APFS boot + persistent Data volume, NT36532 SPI multi-touch, dual SY7758 backlight slider & auto-sleep, ADSP GLINK battery + PMIC-GLINK `AppleSMC`, Mac App Store / FairPlay (`acm_fastsim=1`, `vmm-hide`), and ad-hoc iOS app launch (`no-lc=1`).

## Open / Disabled by Default

- **Camera (`48c978a`, `tb710fu-cam`)**: Front GC13A2 / Rear OV13B10 + Virtual UVC 1.1 merged via PR #4, **disabled by default** (do not set `tb710fu-cam=1`) due to resource contention with Iris33 hardware video decode.
- **Internal Microphone (WCD9395)**: ADSP PRM votes verified (`status=0`); `swr2` frame-gen and CoreAudio capture HAL bring-up pending.
- **Minor Polish**: 60/120→144 Hz single-frame mode-switch flash; dynamic lock-screen green-block investigation; occasional 200 ms frame spikes under heavy 3D camera pans.

## Branch & Release Baseline

- **`main`** (`fa3f7b0`): Release baseline with four-speaker playback (`c3a1945`, CI `48120321586`) and sponsor/CI documentation.
- **`dev`**: Active integration branch including USB3 5 Gbps OTG, ALS auto-brightness, Iris33 HW decode, and A750/DVFS optimizations.

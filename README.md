# TB710FU · Native macOS 27.3 on Lenovo Xiaoxin Pad Pro GT

Clean-room [UniXNU](https://github.com/UniXNU/UniXNU) device port bringing native **macOS 27.3 (`26C5035r`, arm64e)** to the **Lenovo Xiaoxin Pad Pro GT (`TB710FU`, Qualcomm Snapdragon 8 Gen 3 / `SM8650Q-AB` 6-core)** — booting directly from internal UFS APFS into a **120 Hz zero-copy 4-pipe DPU + Adreno 750 NativeMetal** desktop with **native macOS System Settings / Control Center Wi-Fi 7 & Bluetooth**, **Novatek NT36532 touchscreen**, **dual SY7758 backlight PM**, and **ADSP GLINK battery telemetry**.

> **Authoritative compact status**: see [`STATUS.md`](STATUS.md).
> **Mainline (`main`)** includes the TB710FU four-speaker fix. Playback was verified on hardware with the signed B-slot image built from `c3a1945`. [Build 48120321586](https://github.com/limingerf/UniXNU-tb710fu/actions/runs/48120321586)
> **Sponsor this port**: [赞赏码 / reward QR](assets/sponsor/reward-qrcode.png) · [钱花在哪](docs/SPONSOR.md)

---

## Hardware Target

| Component | Lenovo TB710FU Specification |
| --- | --- |
| **SoC** | Qualcomm Snapdragon 8 Gen 3 (`SM8650Q-AB`, 6-core: 1× Cortex-X4 + 3× Cortex-A720 + 2× Cortex-A520) |
| **GPU** | Qualcomm Adreno 750v2 (`A750`, GMU + HFI + SMMU, DCVS up to 903 MHz, zero Vulkan / zero Turnip) |
| **Display** | 11.1" 3200 × 2000 60/120/144 Hz LCD (`lenovo,nt36532-wqhd`), 4-pipe zero-copy DPU direct scanout (`VIG0..3`), dual Silergy SY7758 I2C backlight (`i2c6`/`i2c2` @ `0x2e`) |
| **Video Decode** | Qualcomm SM8650 Iris33 VPU (`vpu33_4v.mbn`) + Apps SMMU + `VtParavirt` hardware H.264 / HEVC decode (`VTDecompressionSession`) |
| **USB / OTG** | SM8650 DWC3 + `AppleUSBXHCI` vtable bridge + UCSI automatic Device/Host role switching (`Tb710fuOtg`, default `tb710fu-otg=1`) |
| **Touch & Keys** | Novatek NT36532 over QUP1 SE4 SPI (`spi@a90000`, 108-byte point reports) + PMK8550/PM8550 SPMI keys + COM5 virtual HID keyboard (`type <text>`) |
| **Storage** | Internal UFS (`ufshc@1d84000`, APFS System + persistent writable Data volume) |
| **Battery** | PMK8550 + PM8550 via ADSP PAS/GLINK (`IOPMPowerSource`) |
| **Speakers** | Four AW88461 smart amplifiers driven by Qualcomm ADSP AudioReach over Secondary TDM |
| **Wi-Fi 7** | Qualcomm WCN7850 (`17cb:1107`, PCIe0 + SM8650 Stage-1 SMMU + MHI/QRTR/QMI/ath12k + native `IO80211Controller` / `Apple80211` UserClient + `unixnu-wpa_supplicant`) |
| **Bluetooth** | Qualcomm WCN7850 Hamilton (QUP2 SE6 3 Mbaud GENI UART + QCA IBS + Apple/Broadcom VSC shim + `/dev/cu.BLTH` + native `bluetoothd` / `BlueTool`) |
| **OS Profile** | `macos-27.3-26C5035r` (`UniXNU/UniXNU@0c1bac3d51a3009dca1708b15a5198f4b43d057a`) |

---

## Hardware Adaptation Status

Every status below reflects **actual on-device hardware verification** on TB710FU (never inferred from a compiler-only or prelink-only build):

| Subsystem | Stage | Verified Details |
| --- | --- | --- |
| **UEFI & XNU Boot** | **Hardware Verified** | Clean-room UEFI + strict prelinked `kernel.macho` (`26C5035r`), `COM5` USB CDC-ACM live console & diagnostic shell (`help`, `ls`, `cat`, `stat`, `ioreg`, `ps`, `disp`, `frame`, `gpu`, `bl`, `input`, `type`, `wifi`, `edl`, `reboot`) |
| **Internal UFS & APFS** | **Hardware Verified** | Boots from internal UFS APFS System volume with persistent writable Data volume (`autoLoginUser`) |
| **CPU EPSS & L3 DVFS** | **Hardware Verified** | `Tb710fuCpuFreq` (`tb710fu-cpufreq=4`) lifts SM8650 boot floor across all 4 domains (`d0=2265`, `d1=2956`, `d2=3302`, `d3=2956`, `L3=2035 MHz`) |
| **60/120/144 Hz Display & DPU Scanout** | **Hardware Verified** | Native 3200 × 2000 60/120/144 Hz (`vsync=120`, `fb-gamma=2`, `tb710fu-dpu-scanout=1`, `dpu-scanout=2`), 100% zero-copy 4-pipe DPU direct scanout (`VIG0..3`, `copy=0`, `misses=0`), notch-free ADT (60/120→144 Hz single-frame transition flash deferred) |
| **Adreno 750 GPU (`NativeMetal`)** | **Hardware Verified** | Zero-Vulkan `NativeMetal@60f4f9f` (`stage=9/9 live=1`, `faults=g:0/gmu:0/gpu:0`, DCVS `903 MHz`, full macOS Desktop, Dock, Control Center, WallpaperAerials) |
| **Video Decode (`Iris33` + `VtParavirt`)** | **Hardware Verified** | SM8650 Iris33 (`vpu33_4v.mbn`, `phase=2 stage=6 err=0 cb=61 asid=189 oas=36 fault=0 vtpv_rc=1`), end-to-end `VTDecompressionSession` (`RequireHardwareAcceleratedVideoDecoder`) verified for H.264 & HEVC (`DecCreate=0 usingHW=1`) |
| **USB Host / OTG (`Tb710fuOtg`)** | **Integrated (`dev`)** | PR #3 merged (`mode=1` auto UCSI role switching, `AppleUSBXHCI` vtable cloned, `Tb710fuOtgStatus` Stage 5 active without breaking COM5 CDC; external USB drive Host-mode plug-in verification pending) |
| **Wi-Fi 7 (WCN7850)** | **Hardware Verified** | `wifi=5` — Stage 4 READY, 2.4/5 GHz RF scan (30–80 APs), `org.unixnu.wifi.control` + `unixnu-wpa_supplicant`, native `IO80211Controller` (`en1`, `IFNET_SUBFAMILY_WIFI`, `Apple80211` UserClient); **connected via macOS Control Center / System Settings** (>1 GB real traffic, zero drops) |
| **Bluetooth (WCN7850)** | **Hardware Verified** | `bt=4` — 3 Mbaud <1 s firmware load (`hmtbtfw20.tlv` + `hmtnv20.bin`, `BTFW.HAMILTON.2.0.1-00442-PATCHZ-1`), QCA IBS (`0xFE/0xFD/0xFC`), Apple/Broadcom VSC shim (`0xFC79`/`0xFC5A`/`0x0C5A`/`0x0C5B` + LE `oat`), `/dev/cu.BLTH` + native `bluetooth` IOService; **`BlueTool` + `bluetoothd` online and working via macOS Control Center / System Settings** |
| **Touchscreen & Virtual Keyboard** | **Hardware Verified** | NT36532 SPI (`tb710fu-touch=3`) 108-byte multi-touch + SPMI Power/Vol keys (`tb710fu-keys=1`) + `TB710FU Keyboard` virtual USB HID keyboard (`type <text>` over COM5) |
| **Backlight PM & Sleep/Wake** | **Hardware Verified** | Dual SY7758 (`i2c6`/`i2c2` @ `0x2e`, `tb710fu-backlight=2`) with native brightness controls, Display PM hooks and short-press Power sleep/wake |
| **Battery (ADSP GLINK)** | **Hardware Verified** | `Tb710fuAdsp` + `Tb710fuBattery` (`IOPMPowerSource`), live battery percentage & voltage in menu bar |
| **Internal Speakers** | **Hardware Verified** | `TB710FU Speakers` is the native CoreAudio stereo output at 48 kHz. All four amplifiers enabled output during the stereo test, and the user confirmed normal playback after the fourth amplifier was restored. |
| **Internal Microphone (WCD9395)** | **In Progress (`dev`)** | ADSP PRM votes (`MACRO`/`DCODEC`/`TX_CORE_MCLK`) verified `status=0`; `swr2` (`0x06D30000`) frame-gen bring-up and CoreAudio input HAL deployment in progress |
| **Auto-Brightness (ALS / SSC)** | **In Progress (`dev`)** | QRTR ↔ SSC (`sns_client_api` `0x190 @ 5:21`) verified; physical sensor registration (FastRPC registry or direct QUP I2C ALS polling) in progress |
| **Camera** | **Planned** | Camera sensor support |

---

## Verified Boot-Args & Runtime Assets

- The verified image uses the boot arguments in `[payload].kernel_args` (984 bytes), including `audio=4`, `adsp=2`, and `tb710fu-backlight=2`. [board.toml](board.toml)
- **Verified Addon & TrustCache**: tracked in [`assets/verified/`](assets/verified/README.md) with `SHA256SUMS.txt` (`v55-nativemetal-touch-wifi-bt.gpuaddon` + `v55-nativemetal-touch-wifi.trustcache`, containing Adreno 750 `NativeMetal`, ADSP, Touch, WCN7850 Wi-Fi/BT firmware, and arm64e `unixnu-wpa_supplicant`).

---

## Architecture & Repository Layout

| Path | Responsibility |
| --- | --- |
| `board.toml`, `configs/`, `hardware.toml`, `soc/` | Pinned TB710FU board profile, SM8650Q-AB 6-core facts, canonical boot-args, and XNU defconfig |
| `assets/verified/` | Hardware-verified `NGPUADD2` runtime addon (`NativeMetal` + ADSP + Touch + Wi-Fi/BT fw + `unixnu-wpa_supplicant`) and TrustCache |
| `assets/sponsor/` | Donation QR code (`reward-qrcode.png`) used by the sponsor section below |
| `package/Tb710fuWifi/` | WCN7850 PCIe0 + Stage-1 SMMU + ath12k/MHI/QRTR + `kern_control` + native `IO80211Controller` / `Apple80211` bridge (`libTb710fuWifi.a`) |
| `package/Tb710fuBluetooth/` | WCN7850 QUP2 SE6 3 Mbaud GENI UART + QCA loader + IBS framing + Apple/Broadcom VSC shim + `/dev/cu.BLTH` tty (`libTb710fuBt.a`) |
| `package/Tb710fuA750/` | Adreno 750v2 GMU/HFI/SMMU/DCVS kernel driver (`libTb710fuA750.a`) |
| `package/GopDisplayStart.cpp`, `package/GopDisplaySupport.cpp` | macOS 27 `IOMobileFramebufferLegacy` runtime vtable adoption, 120 Hz zero-copy 4-pipe DPU direct scanout, PM hooks, and `frame` capture |
| `package/Tb710fuInput/` | NT36532 GENI SPI touchscreen, SPMI hardware buttons, virtual HID keyboard (`type`), QUP1 clock voter, and dual SY7758 GENI I2C backlight PM |
| `package/Tb710fuAdsp/`, `package/Tb710fuPower/` | ADSP PAS/GLINK/QRTR transport, SSC ALS diagnostics, and `IOPMPowerSource` battery driver |
| `package/Tb710fuIris/` | SM8650 Iris33 VPU + Apps SMMU + VFS firmware loader + `VtParavirt` hardware H.264/HEVC video decode (`libTb710fuIris.a`) |
| `package/Tb710fuOtg/` | SM8650 DWC3 + `AppleUSBXHCI` vtable bridge + UCSI automatic USB Host/Device role manager (`libTb710fuOtg.a`) |
| `package/Tb710fuAudio/`, `hal/` | AudioReach playback/capture graph, AW88461 amplifier control, WCD9395/`swr2` mic bring-up, and the CoreAudio HAL |
| `package/Tb710fuCpuFreq.cpp`, `package/Tb710fuEthernet.cpp` | SM8650 EPSS/L3 frequency scaling and synthetic `en0` for `clocksyncd` |
| `package/Tb710fuUsbCdc/` | DWC3 USB CDC-ACM early console, panic loop, and interactive COM5 diagnostic shell |
| `package/Tb710fuSourceStorage/`, `package/Source*.cpp` | Internal UFS + APFS root binding (`libTb710fuSourceStorage.a`) |
| `scripts/build-tb710fu-*.py`, `scripts/check-tb710fu-*.py` | Reproducible per-archive XNU build scripts, ABI/PAC audits, and host unit tests |
| `patches/`, `.github/workflows/` | Scoped XNU/pre-OS patches and GitHub Actions macOS 26 cloud build workflows |

---

## Cloud Build Workflows (GitHub Actions)

All macOS arm64e builds run on GitHub `macos-26` runners (Xcode 26.6, Python 3.13) without committing any Apple binaries, IPSW members, credentials, or signing keys:

1. **`macos-kernel.yml`** defaults to `stage: prelink`. A single macOS job builds the native arm64e XNU kernel, strictly prelinks that kernel, and packages the fileset with `unixnu-wpa_supplicant` and the CoreAudio HAL on branches that include it. Select `native` for a compiler and linker check alone.
2. **`macos-prelink.yml`** can retry strict prelinking with a completed `stage: native` run that still has its artifact.
3. **`macos-gpu-addon.yml`** — Builds the zero-Vulkan L3 `NativeMetal` Metal bundle (`AGXMetalA750.bundle` / `gpuaddon.bin`) and trustcache.
4. **`macos-userdata.yml`** — Builds a clean APFS `data.dbr` seed image with optional local user auto-login provisioning.
5. **`uefi-firmware.yml`** — Builds the reviewed 3 MiB TB710FU UEFI FD image (`firmware/overlay`).

### Local Host Checks (Linux / WSL / macOS)

```sh
python3 scripts/check-tb710fu-audio-host.py
python3 scripts/check-tb710fu-input-host.py
python3 scripts/check-gop-display-abi.py
python3 scripts/check-gop-display-layout.py
```

---

## Key Technical Notes

- **4 KiB XNU vs. 16 KiB APFS `decmpfs`**: Never inject single-page `text-fixup` patches into compressed dyld shared cache pages on 4 KiB XNU (triggers `apfs_pagein` `error 94` `EAUTH`). Without `text-fixup`, `WindowServer` natively presents 8-bit `BGRA` surfaces.
- **120 Hz Zero-Copy DPU Scanout**: `vsync=120 tb710fu-dpu-scanout=1 dpu-scanout=2 fb-gamma=2` drives 4-pipe `VIG0..3` direct scanout with zero CPU frame copies.
- **WCN7850 Coexistence**: `Tb710fuBluetoothPower.c` must not pull `WLAN_EN` (GPIO 16) low while Wi-Fi PCIe is active; QUP2 SE6 UART requires `TB_UART_IO_MACRO_CTRL (0x240) = 0x431c`, 3 Mbaud fast switch (`0xFC48`), QCA IBS (`0xFE/0xFD/0xFC`), and the Apple/Broadcom VSC shim for stock `BlueTool` / `bluetoothd`.

---

## Credits & References

- [Same-board peripheral measurements from progt](docs/PROGT_PERIPHERALS.md) — PL93 macOS observations, host tests, and Ubuntu hardware measurements.
- **[UniXNU](https://github.com/UniXNU/UniXNU)** — Core Darwin/XNU ARM64e framework, `GopFramebuffer`, `AppleKeyStoreState`, `SoftwareAES`, `NativeMetal`, and `UniXNU-sheng` Wi-Fi/BT architecture.
- **[breezeczz/UniXNU-caihong](https://github.com/breezeczz/UniXNU-caihong)** — SM8650 reference for WCN7850 Stage-1 SMMU, QUP2 SE6 UART, and Apple/Broadcom Bluetooth HCI VSC shim.
- **[fakerUZI/tb710fu-macos](https://github.com/fakerUZI/tb710fu-macos)** — TB710FU hardware-verified GENI SPI polling, 108-byte Novatek NT36532 point-report decoding, and SY7758 GENI I2C backlight diagnostics.

---

## Support This Port / 赞赏

<img src="assets/sponsor/reward-qrcode.png" alt="赞赏码 · 无名" width="220">

Native macOS bring-up is paid for in spare hardware, CI time, and nights of serial-console triage — every arm64e native build, strict prelink, and GPU addon run burns CI cycles (public-repo workflows don't consume runner minutes, but they still take time and can hit concurrency limits), and hardware claims only count after a real flash-and-boot cycle.

If this port saved you time, scan the QR code to send a tip of any amount. It is entirely voluntary: it buys no priority, no private patches, and no support, and the repository stays fully open regardless. Bug reports and hardware-verified PRs help far more than money — open an Issue instead.

扫码赞赏，金额随意；赞赏纯属自愿，不换功能排期或技术支持。完整说明见 [`docs/SPONSOR.md`](docs/SPONSOR.md)。


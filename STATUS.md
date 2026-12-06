# TB710FU Clean-Room Status

> Authoritative compact status (hard limit: <= 80 lines; enforced by `.githooks/pre-commit`).
> `main` is the release branch. Functional work is on `dev`.

## Hardware-Verified Progress on `dev` · 2026-12-06

- **Current B-slot image**: `dev@8e8f4ad` (CI `47628535698`, `out/dev-8e8f4ad-boost-bt/signed/`, `vendor_boot_b` sha256 `63b0b894...`, `vbmeta_b` 2-sector sha256 `9d309ab9...`; boot-args `1014 B <= 1020 B` with `tb710fu-backlight=2 tb710fu-edid-120hz=1`).
- **Wi-Fi auto-reconnect (`333f5bd`, `35f17bd`, `863b10e`) — HARDWARE VERIFIED**:
  - Fixed `CFDictionaryCreateMutable` callbacks in `nw_supplicant_frontend.c`, upgraded `Apple80211` `scan_result` to 2280 B (`0x8e8`) + `kRssiBounds` (106) + `kBeaconScanCache` (390) in `Tb710fuWifiApple80211.cpp`, and relaxed 64 MiB SMMU alignment/retry in `Tb710fuWifiDriver.cpp`.
  - Verified across 5+ consecutive reboots: `airportd` associates within ~0.2 s of radio-on and reaches `NW_STA_UP (sta=6)` with DHCP (`192.168.1.40`) and bidirectional traffic.
- **Auto-sleep backlight OFF + zero boot progress dots (`863b10e`, `09f15d2`) — HARDWARE VERIFIED**:
  - `tb710fu_gop_blank_now()` zeroes boot framebuffer + `flush_dcache64`; `native_legacy_blank_power()` hooks `directToBoot()`/`directScanout` via `thread_call` (`tb710fu-backlight=2`).
  - Verified on hardware: auto-sleep turns both SY7758 channels (`se=6`, `se=2`) to `off=1 cur=0 saved=1023`, wakes cleanly to `1023/1023` (`sleeps=2 wakes=1`), zero residual dots.
- **Idle power & thermal (`2117aee`, `c208f45`, `0c5e991`) — HARDWARE VERIFIED**:
  - Proportional A750 DCVS + `100 ms` idle backoff + auto-sleep backlight OFF reduced steady-state screen-off idle draw from ~8+ W to **3.52 W** (`usb_mw=3522`, `battery_ma=0`, GPU `231 MHz / 62.7–65.4°C`, `wfi=1` confirmed essential; `wfi=0` falsified at 8.38 W).
  - Added `gpuInterruptHandler` RBBM storm guard (`0c5e991`) after observing a 177k/s CPU0 IRQ storm; CPU0 idle restored cleanly.
- **Bluetooth Classic reconnect (`7b938b1`, `c4bf539`, `305d775`, `0c5e991`, `8e8f4ad`) — HARDWARE VERIFIED**:
  - Fixed byte-reversed multicast `BD_ADDR` (`D1:...` -> unicast `BE:BB:E9:49:E9:D1`), patched `hmtnv20.bin` NVM Tag 2 + disabled QCA IBS/deep-sleep (`tag17`/`tag27`, opt-in `tb710fu-bt-sleep=1`), widened `0x0c1c` Page Scan to 14% duty (`0x0100/0x0024`, Interlaced `0x0c47=1`).
  - Hardware-verified native inbound `conn REQUEST -> 0x0409 -> 0x040b` auto-reconnect on boot and mid-session power-cycle for Bluetooth headphones (`08:12:87:af:43:59`).
  - Extended `BootWatchdogPolicy.c` `bt-power` LaunchAgent (unit-tested in `tests/test_bt_login_agent.py`) to keep Classic HID keyboards (`LANGTU BT3.0_1`, `HIDNormallyConnectable`) reconnected at login and mid-session.
- **Display smoothness & Touch Input-Boost (`3dd3889`, `305d775`, `c4bf539`, `8e8f4ad`) — IN PROGRESS**:
  - `GopDisplayTiming.h` synced `vsync_send == vblank count` (120 Hz) and dropped `inflight` from 27.4% to 0; `8e8f4ad` adds Android-style 250 ms Touch Input-Boost (`tb710fu_touch_last_mach()` -> CPU 75%/55% + GPU 629 MHz floor).
  - **Open items**:
    1. Re-measure continuous window drag FPS on `8e8f4ad` (was ~34.7 FPS on `305d775` with `GopDisplay` taking 5.2 ms/frame; remaining ~23 ms/frame in `WindowServer` / `depth=2` / `relbuf=0`).
    2. Investigate left/right dual-DSI partial UI flicker during video playback (`relbuf=0` buffer reuse vs vblank-edge flip).

## Current Release Baseline (`main`)

- **v61 release baseline on `main`**: **HARDWARE VERIFIED — MACOS 27.3 120 Hz DESKTOP + NATIVE WI-FI 7 + NATIVE BLUETOOTH + TOUCH + VIRTUAL KEYBOARD**
- **Verified Kernel**: Run `47271591537` (`807f408`, strict prelink `kernel.macho` `143,441,920` B, sha256 `5830d5c3...`), auto-login Data `46738687177` (`data.dbr` `21,848,208` B), L3 `NativeMetal@60f4f9f`.
- **Verified Runtime Assets (`assets/verified/`)**:
  - `v55-nativemetal-touch-wifi-bt.gpuaddon` (`28,995,528` B, 21 entries, sha256 `6e205919...`)
  - `v55-nativemetal-touch-wifi.trustcache` (`451,420` B, 6 modules, sha256 `da96cb59...`)

## Hardware-Verified Milestones (`v54`–`v61`)

1. **120 Hz Zero-Copy 4-Pipe DPU Direct Scanout**: `vsync=120` with `VIG0..3` (`copy=0`, `misses=0`, notch-free ADT) + Adreno 750 `NativeMetal@60f4f9f` (`stage=9/9`, DCVS `903 MHz`).
2. **Wi-Fi 7 (WCN7850 `17cb:1107`, `wifi=5`)**: SM8650 Stage-1 SMMU + MHI/QRTR/QMI/ath12k + `org.unixnu.wifi.control` (`unixnu-wpa_supplicant`) + native `IO80211Controller` (`Apple80211` UserClient).
3. **Bluetooth (WCN7850 QUP2 SE6, `bt=4`)**: 3 Mbaud <1 s firmware load (`BTFW.HAMILTON.2.0.1-00442-PATCHZ-1`), Apple/Broadcom VSC shim, `/dev/cu.BLTH` + native `bluetooth` IOService.
4. **Touch, Keys, Backlight PM & Virtual Keyboard**: NT36532 SPI touch (`tb710fu-touch=3`), SPMI keys (`tb710fu-keys=1`), dual SY7758 backlight PM (`tb710fu-backlight=2`), and `TB710FU Keyboard` virtual USB HID (`type <text>`).
5. **Battery & CPU DVFS**: ADSP PAS/GLINK `IOPMPowerSource` battery telemetry + EPSS/L3/DDR frequency scaling (`tb710fu-cpufreq=4`).

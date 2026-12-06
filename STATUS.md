# TB710FU Clean-Room Status

> Authoritative compact status (hard limit: <= 80 lines; enforced by `.githooks/pre-commit`).
> `main` is the release branch. Functional work is on `dev`.

## Hardware-Verified Progress on `dev` · 2026-12-07

- **Current B-slot image**: `dev@649e98b` + `audio-tdm-sd=1` (CI `47704972781`, `out/dev-649e98b-audio-drain/signed-sd1/`, `vendor_boot_b` sha256 `50298775...`, `vbmeta_b` sha256 `de142aa5...`; boot-args `999 B < 1024 B`).
- **Mac App Store & FairPlay/ACM (`f6c180e`, `2c0a749`, `d55b8a4`) — HARDWARE VERIFIED**:
  - Prelinked `com.apple.driver.FairPlayIOKit` + `com.apple.driver.AppleCredentialManager` (`acm_fastsim=1` fixes black desktop SEP timeout), ported `UniXNU@cf924b27` (`vmm-hide=adid,fairplayd,fairplaydeviceidentityd,akd`), backported `SoftwareAES@e060206f` (`0x899` FairPlay wrapping key), and injected `serial-number=TB7631DACB7`.
  - User confirmed native Mac App Store downloads work cleanly.
- **Native macOS Backlight Slider & Auto-Sleep (`79f94a3`, `6d3f500`, `fe4b1ea`) — HARDWARE VERIFIED**:
  - Merged `codex/tb710fu-audio-mic` (`9788608`, `d1898d1`, `37bd506`) with auto-sleep blank fix intact.
  - Native macOS Control Center / System Settings brightness slider drives both SY7758 chips (`tb710fu-backlight=2`, `sets=52 native=52 err=0`).
- **Power, Thermal & Memory Smoothness (`6336718`, `c6fa441`, `f7efe73`) — HARDWARE VERIFIED**:
  - Fixed 118 kHz APPS RSC SPI 5 IRQ storm (`cpu0` IRQ rate dropped 370x; `ADSP rsc_for=0 ipcc_for=0`).
  - Added real PMIC-GLINK `AppleSMC` (`Tb710fuSmc.cpp`), fixing `PerfPowerServices` 100% CPU loop (~90x reduction).
  - Tuned GPU DCVS (366/422 MHz UI floors, 72–82°C smooth thermal taper vs 90°C cliff), CPU/DDR touch boost, and ported 3 upstream `UniXNU` macOS VM patches (`0018` `macos-pageout-balance`, `0019` `4K 4x free-page reserve + idle compressor`, `0020` `memorystatus-clean-warn`).
  - Verified on hardware: 3–6 vsync frame lag dropped >3x (87% of frames in tightest 2-vsync bucket), GPU peak 720 MHz / idle 231 MHz (`54.5°C`), `faults=0/0/0`.
- **AW88461 + ADSP Speaker Audio (`8835b2e`, `aa299e6`, `e0573be`, `649e98b`) — IN PROGRESS (STAGE 3/4)**:
  - Enabled GCC `i2c_hub_4` clocks (`0x152008`), `gpio72/73` `i2chub0_se4` pinmux, 100 kHz SCL counters, AW88461 reset release, 8-bit register wire format, and GENI NACK drain; packed `aw88461_tb710fu.bin` in NGPUADD2 RAM addon.
  - Verified on hardware: 3/4 AW88461 amps (`0x34`/`0x35`/`0x37`, chip ID `0x2308`) load all 75 stock ACF pairs (`10/10` readback ok, `267` I2C ops, 0 write errors), `Tb710fuAudioDevice` registered (`registered=1`), ADSP GPR/APM passes 8/10 graph steps (`SpfProbe`..`PlaybackPrepare`).
  - **Next open items**:
    1. Wire `prm_clock_attr()` (Q6PRM `LPASS_CLK_ID_SEC_MI2S_IBIT`) before `SpeakerStart` (step 8 `status=0x1`) + check `amp 2` (`0x36`, `TLMM 2` EGPIO).
    2. Build & install CoreAudio `AudioServerPlugIn` (`Tb710fuAudio.driver` -> `/Library/Audio/Plug-Ins/HAL/`) speaking `Tb710fuAudioAbi.h`.

## Current Release Baseline (`main`)

- **v61 release baseline on `main`**: **HARDWARE VERIFIED — MACOS 27.3 120 Hz DESKTOP + NATIVE WI-FI 7 + NATIVE BLUETOOTH + TOUCH + VIRTUAL KEYBOARD**
- **Verified Kernel**: Run `47271591537` (`807f408`, strict prelink `kernel.macho` `143,441,920` B), auto-login Data `46738687177`, L3 `NativeMetal@60f4f9f`.

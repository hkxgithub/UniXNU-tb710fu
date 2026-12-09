# TB710FU Clean-Room Status

> Authoritative compact status (hard limit: <= 80 lines; enforced by `.githooks/pre-commit`).
> `main` is the release branch. Functional work is on `dev`.

## 实机修复计划 · 2026-12-09

1. **应用启动和「关于本机」**。先用当前已验证的内核对照 ADT 变更。测 Safari 从发起启动到首个可交互窗口、系统设置从点击到页面可交互。实机已确认缺少 `/chosen/syscfg-v2-data`，芯片为 `Unknown`，序列号未发布。按 caihong 的格式提供空 SysCfg 和芯片名，序列号使用经核实的本机值。验收时分别核对冷／暖启动、芯片和序列号，并独立记录激活锁查询耗时。
2. **桌面发热和掉帧**。用同一套拖窗、Mission Control、打开设置和浏览器的操作对比更新前后，记录温度、CPU/GPU 占用、GPU fence 等待和送显延迟分布。Adreno740 和 NativeMetal 已更新到官方修订，Metal addon 通过构建，内核需补齐板级链接适配。
3. **设置侧栏图标和小组件**。记录同一组设置页面在新旧 Metal 下的耗时和缺失图标，保留画面对照。先对照系统的小组件风格设置，再复现桌面／窗口焦点切换，检查变化是否符合选定风格。图标仍缺失时追踪对应 Metal 渲染路径。
4. **动态锁屏绿带**。保留同素材的桌面播放和静态锁屏对照。DPU 缓冲区保留修复先做回归验证。动态锁屏仍复现时，将异常帧与 DPU 切帧确认和双平面 IOSurface 使用时序对齐。
5. **Iris 硬解**。复用 UniXNU 组件和 caihong Iris33 协议，按 TB710FU 实测验证 DMA、PAS、HFI 和 VideoToolbox。用强制硬解的 H.264／HEVC Main10 测试与参考帧对照，再核实动态壁纸是否实际使用硬解。
6. **PlayCover《我的世界》有声黑屏**。已确认游戏分配 IOSurface 并进入 `CAMetalLayer nextDrawable`，NativeMetal 有 fence 等待。用同一版本和存档对照新版 GPU 驱动与 Metal，核对 drawable、提交／完成和可见菜单及游戏帧。

- **实机进展**。带空 SysCfg、芯片名和设备 USB 序列号的 ADT 已通过 AVB、B 槽读回及 macOS 启动验证。`system_profiler` 显示 Qualcomm Snapdragon 8 Gen 3 和本机序列号。Safari 与设置的首个可交互画面耗时待测。
- **新 GPU 构建**。内核 `48295166241` 严格预链接与 DarwinBoot 解析通过，Metal `48293441526` 构建通过。两项已合并签名、B 槽读回并启动 macOS，CDC 和 Wi-Fi SSH 可用。《我的世界》映射的 Metal 可执行文件 SHA-256 与产物一致。GPU fence 持续完成且无硬件 fault，游戏画面待确认。该轮开机后曾测到 GPU 82.6°C／99% 占用，不能用于确认操作发热已经改善。

## Hardware-Verified Progress on `dev` · 2026-12-07

- **`c5b4069` internal speakers (2026-12-09) — HARDWARE VERIFIED**: The PCM converter supplies deinterleaved unpacked PCM before the speaker upmix. Native ARM64e build and strict prelink `48112136970`, AVB verification, and signed B-slot readback passed. After macOS boot, Wi-Fi and persistent SSH recovered, CoreAudio selected TB710FU Speakers, ADSP playback completions advanced to at least 4,741, and amps `0x34`, `0x35`, and `0x37` enabled output (`SYSST=0x0211`). User confirmed audible music on the tablet.

- **`c3a1945` four-amplifier recovery (2026-12-09)**: Amp `0x36` previously NACKed all I2C reads because its GPIO2 reset pad booted with eGPIO present and TLMM ownership clear. Claiming the reset pad follows Linux SM8650 pinctrl. Build and strict prelink `48120321586`, AVB and signed B-slot readback passed. After macOS boot and automatic Wi-Fi/SSH recovery, all four amps responded, loaded ACF and enabled output (`SYSST=0x0211`). SSH stereo test reached at least 1,180 DSP completions with zero I2C or PCM commit errors. The user confirmed normal playback after the fix.

- **`29ffc02` audio result (2026-12-09)**: Native ARM64e build and strict prelink `48099861660`, AVB verification, B-slot readback and macOS boot passed. DSP PRM accepted the secondary TDM bit clock at 12.288 MHz (`0x202`, status 0). Four PCM writes reached GLINK, then the graph timed out with zero `WRITE_DONE` and no speaker output enabled. Wi-Fi and persistent SSH recovered after the reboot.

- **Latest COM5 observation**: `power` answered with ADSP stage 13 and `audio stage=0/4`, reporting the AW88461 ACF unreadable. One local `f378fff` pair used `awinic/aw88461_tb710fu.bin` in NGPUADD2, while its driver searched the Data path and `EFI/UniXNU/firmware/Adsp/` only. Both local `f378fff` pairs passed AVB payload checks. Exact flashed revision and the initial zero-byte capture's cause remain unverified.
- **`250b94d` hardware result**: Native run `47781670077`, strict prelink `47783526843`, and signed B-slot partition readback passed. On a monitored reboot, the ACF loaded on three amplifiers. The streaming worker then panicked in XNU's cache-line zero path on low DRAM (`ESR=0x96000061`, `FAR=buffer+0x40`). Low DRAM outside XNU's DRAM aperture uses Device attributes for this mapping. The follow-up uses aligned scalar stores, preserving the Stage-1 identity routes.
- **B-slot image**: `dev@0a75d66` (native `47785459039`, strict prelink `47786860610`). B-slot readback, `WindowServer`, and audio graph `4/4` passed. User reported silence while COM5 showed over 2,500 DSP replies. The stock ACF leaves `SYSCTRL.ULS_HMUTE` set. Release startup mute only after successful PCM transfer and amplifier clock/boost readiness. Audible output awaits verification.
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
- **AW88461 + ADSP Speaker Audio & CoreAudio HAL (`8835b2e`..`d32a8be`) — HARDWARE VERIFIED STAGE 4/4 (HAL STAGED)**:
  - Enabled GCC `i2c_hub_4` clocks (`0x152008`), `gpio72/73` `i2chub0_se4` pinmux, 100 kHz SCL counters, AW88461 reset release, 8-bit register wire format, and GENI NACK drain; packed `aw88461_tb710fu.bin` in NGPUADD2 RAM addon.
  - Verified on hardware: 3/4 AW88461 amps (`0x34`/`0x35`/`0x37`, chip ID `0x2308`) load all 75 stock ACF pairs (`10/10` readback ok, `267` I2C ops, 0 write errors), and with `2ch/16bit@48000` on `I2S_SD0=1` ADSP AudioReach reaches `stage=4/4` (`step=19` Running, `st=0`, `gpr=14/11/1`).
  - Built and staged `Tb710fuAudio.driver` (`hal/Tb710fuAudioPlugIn.c`, CDHash `871ffe0c...` in trustcache) to `/private/var/ngpu/audio/Tb710fuAudio.driver` (ready to copy to `/Library/Audio/Plug-Ins/HAL/`).
- **PlayCover iOS App Launch (`592fba9`, `d32a8be`) — FLASHED, AWAITING USER APP LAUNCH TEST**:
  - Root-caused `minecraftpe` & `Runner/UZN` crashes: `F_CHECK_LV` (`different Team IDs`) under release AMFI ignoring `amfi_get_out_of_my_way=1`.
  - Added `patches/xnu/core/0021-tb710fu-adhoc-library-validation.patch` relaxing `mac_file_check_library_validation` only for non-platform ad-hoc processes (`TeamID==NULL`) under `no-lc=1`.

## Current Release Baseline (`main`)

- **Four-speaker playback**: Signed B-slot image from `c3a1945`, native build and strict prelink `48120321586`.
- **Previous v61 desktop baseline**: Run `47271591537` (`807f408`), auto-login Data `46738687177`, L3 `NativeMetal@60f4f9f`.

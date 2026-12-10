# TB710FU Clean-Room Status

> Authoritative compact status (hard limit: <= 80 lines; enforced by `.githooks/pre-commit`).
> `main` is the release branch. Functional work is on `dev`.

## Gemini 接手 · 2026-12-10

- 本地 dev 的 1435efc 记录拖窗约 47 FPS，怀疑 WindowServer 单线程合成受 500–730 MHz CPU 频率限制。候选按 GPU 提交节奏提升 CPU/L3/DDR，并提前推进 DPU 交换队列。续跑平板上的严格预链接已通过。
- dev@13a6cde 补齐直扫初次提交及预取的 DPU 步幅和 32 MiB 映射检查。平板 Xcode 原生 ARM64e、严格预链接、DarwinBoot、显示 ABI、FAT 与 AVB 均通过。B 槽 vendor_boot_b、vbmeta_b 读回通过，macOS、CDC 与 Wi-Fi SSH 恢复，运行内核 UUID 0BE7638E-6816-3F82-B6CB-9047FF4F23D9。回退镜像对应 fa9bbc2。证据在 out/desktop-adt-check/13a6cde-signed/。
- 约 48 秒手动拖窗采样含前后区间，显示验证/退帧增量 2502/2501，整段约 53 FPS。超过 8 ms 的 GPU fence 计数无增长，GPU 约 63–65°C 且无 fault；未精确标记手势的 10 秒。日志见 out/stage4-13a6cde/manual-drag-20261210-122809.log。
- 无触控对照：轻量动画稳定区间 961 次 vblank / 961 帧退帧，整窗程序移动稳定区间 1081 / 1043（约 116 FPS）。现场 WindowServer 主线程 48/53 个栈样本经过 BKHIDDirectTouchEventProcessor，空闲 CPU 约 2%。待用同窗对比实体触屏和鼠标并对齐 HID 报告与提交节奏。证据见 out/stage4-13a6cde/refresh*-cdc.log 和 windowserver-sample.log。
- dev@8f02fb2 将独立并行 mip 对照错点从 38272 降至 0，但玩家实测树叶仍闪、实体贴图新增闪烁且倒立持续。dev@23d0716 撤回候选，B 槽回退镜像读回与开机驱动哈希通过，内核仍为 13a6cde。实体倒立早于候选，存档资源包和行为包为空。
- 《我的世界》垂直同步开/关对照呈现间隔中位数均为 16.66 ms，取帧中位数 16.68/16.69 ms。同步设置已恢复，帧率上限仍为 0，透明树叶开启。已回退到 AIR 顶点反射修复版 Metal。锁屏绿块待验。
- NativeAdrenoMetal 三合一实机验证通过：0002（VFD 整型属性按 AIR 浮点 stage-in 置 `_float=1` 修复实体模型倒立）、0003（`fs_kill` 保持 `A6XX_LATE_Z` 消除树叶白色噪点闪烁）、0004（驱动层通用 `CADisplayLink` 高刷解锁，动态读取 `NSScreen.maximumFramesPerSecond`）。平板原生构建、PAC 重写、4 KiB 签名（CDHash `111345de…`）、B 槽读回与开机驱动哈希（`dea5f254…`）一致；原版 `minecraftpe` 实测模型正立、树叶无噪点，关 VSync 后主世界稳态约 75 FPS。证据在 `out/desktop-adt-check/mc-all3-signed/`。
- CPU/GPU 温控与调频协同（参考一加 SM8650 `powerhint.json`/`post_boot`）实机验证通过：`Tb710fuCpuFreq` 接入 `tb710fu_a750_temp_deci_c()`，收敛 `highFps` 过激升频并按 78/86°C 分档削减 X4 3.3 GHz/1.09 V 高压尾（交互保持 400 ms、A520 底频 1344 MHz）；`Tb710fuA750` 软降频窗口调至 82–90°C（下限 578 MHz）。平板原生内核（`be12e115…`）+ 三合一 Metal 驱动（`dea5f254…`）B 槽读回与开机通过；《我的世界》实测 GPU 从 366–422 MHz 升至 680 MHz/94%，单帧 GPU 等帧从 10.3 ms 降至 4.39 ms，120 Hz `miss8` 从 69.5% 降至 14.3%，静置 80–90 FPS，零 fault。证据在 `out/desktop-adt-check/thermal-dvfs-v2-signed/`。


## 实机修复计划 · 2026-12-09

- **`dev-2` caihong GPU 实机对照**。`edb717d` 固定 `UniXNU-caihong@cc0a82e` 的 `drivers/PadNativeMetal`。平板用 Xcode 27.3 本地构建，schema、arm64e PAC 审计和 4 KiB 签名通过。沿用 `e35df14` 严格预链接内核和身份 ADT，保留 21 个板级 addon 条目。FAT 读回、AVB 和 B 槽两分区读回通过，macOS 启动后 CDC 与 Wi-Fi SSH 自动恢复。候选见 `out/desktop-adt-check/caihong-signed/`，回退见 `out/desktop-adt-check/gpu-signed/`。
- **《我的世界》对照结果**。进程实际映射的 Metal 驱动 SHA-256 与 caihong 产物一致。12 张呈现前 BGRA 帧各采样 1056 点，全部为不透明黑色，11 帧获有效呈现时间。记录在 `out/desktop-adt-check/caihong-signed/minecraft-frames.log`。动态锁屏和 Iris 硬解未在本轮验证。平板已回到 EDL 9008（COM3）。
- **`dev-2` GPU 缓存维护对照**。实机内核 `fabdf173` 已有按提交缓存维护和分阶段回收。使用其 `gpu-maint-all=1` 做单变量对照，只改 `unixnu.toml`，FAT、AVB、B 槽读回与 macOS 实际启动参数均通过。游戏连续 300 帧中 279 帧采样全黑，21 帧各有 6–173/9504 个非黑采样点，均有有效呈现时间。确认局部色块在 DPU 扫描前已出现。远程锁屏截图未取得。镜像、读回和采样见 `out/desktop-adt-check/caihong-maint-all/`。
- **caihong 内核来源核对**。已公开的实机记录使用 `Adreno740@2962e28`，是 TB710FU `fabdf173` 的祖先。v208 的提交说明仅确认用户态变更及运行结果，未指定实机内核源码版本。`fabdf173` 已含映射恢复空指针修复，以及带提交清单的缓存维护和分阶段 fence 回收；`2962e28` 缺少后续的提交清单和 surface generation 接口。内核源码对照尚未构建。

1. **应用启动和「关于本机」**。先用当前已验证的内核对照 ADT 变更。测 Safari 从发起启动到首个可交互窗口、系统设置从点击到页面可交互。实机已确认缺少 `/chosen/syscfg-v2-data`，芯片为 `Unknown`，序列号未发布。按 caihong 的格式提供空 SysCfg 和芯片名，序列号使用经核实的本机值。验收时分别核对冷／暖启动、芯片和序列号，并独立记录激活锁查询耗时。
2. **桌面发热和掉帧**。用同一套拖窗、Mission Control、打开设置和浏览器的操作对比更新前后，记录温度、CPU/GPU 占用、GPU fence 等待和送显延迟分布。Adreno740 和 NativeMetal 已更新到官方修订，Metal addon 通过构建，内核需补齐板级链接适配。
3. **设置侧栏图标和小组件**。记录同一组设置页面在新旧 Metal 下的耗时和缺失图标，保留画面对照。先对照系统的小组件风格设置，再复现桌面／窗口焦点切换，检查变化是否符合选定风格。图标仍缺失时追踪对应 Metal 渲染路径。
4. **动态锁屏绿带**。用户报告切换 caihong GPU 用户态后仍有闪绿块；该镜像的内核已含 DPU 缓冲区保留修复 `cf16b3c`。保留同素材的桌面播放和静态锁屏对照，将异常帧与 DPU 切帧确认和双平面 IOSurface 使用时序对齐。caihong 的四个内核 Adreno740 补丁在 TB710FU 实机版本 `fabdf173` 上均无法直接应用。
5. **Iris 硬解**。复用 UniXNU 组件和 caihong Iris33 协议，按 TB710FU 实测验证 DMA、PAS、HFI 和 VideoToolbox。用强制硬解的 H.264／HEVC Main10 测试与参考帧对照，再核实动态壁纸是否实际使用硬解。
6. **PlayCover《我的世界》有声黑屏**。1.26.3 黑屏且偶尔闪块。Core Animation IOSurface 压缩和 Adreno UBWC 对照均复现，已恢复默认与原 2× 缩放。独立 Metal 绘制、私有纹理跨通道采样及 drawable 读回在 1080p 和 4K 均通过。在平板用 Xcode 27.3 编译临时 arm64e 诊断库，游戏进程内采样 12 张普通 BGRA drawable，呈现前每帧 1056 个像素均为不透明黑色，11 帧随后获有效呈现时间。多个通道直接写入同一 drawable，含一次黑色清屏；临时禁用深度／模板状态后仍全黑。继续检查清屏后的具体绘制与片元输入。

   - 以 drawable ID 关联菜单索引绘制和呈现。只换成恒定亮色片元着色器时，12 帧仍全黑。再换成已知屏幕坐标的顶点着色器后，12 帧均有 841/1056 个采样点写出颜色。原始管线没有有效的顶点属性，槽 0 的共享缓冲区在绑定时为零，提交后有数据。关闭 CPU 标记优化、提交前显式标记三个共享缓冲区，以及关闭 SS6 间接常量加载，均未恢复颜色。游戏已恢复普通启动。
   - `b44047f` 通过 AIR 元数据实现 Metal 顶点属性反射，补齐游戏使用的索引 0、2、3。平板原生编译及签名，FAT、AVB、B 槽读回和 macOS 启动通过。运行内核仍是 `48295166241`，已核对游戏映射的新 Metal bundle。诊断启动中前 3 帧黑屏，随后连续 297 帧有颜色和有效呈现时间，用户也确认普通启动有画面。
   - 游戏操作高延迟，用户报告树叶闪烁。主菜单每档比较 340 帧，PlayCover 2×（3840×2160）与 1×（1920×1080）的 drawable 获取到呈现中位耗时分别为 52.25 和 30.90 ms，帧间隔 p95 为 33.25 和 25.05 ms。1× 仍有 516.53 ms 最大帧间隔。已只为游戏设为 1× 并普通启动，原设置已备份。存档内延迟和叶片修复待验证。原始帧日志见 `out/desktop-adt-check/caihong-reflection-signed/minecraft-scale-timing.log`。

   - 存档转视角时 GPU 达 82.2°C，DCVS 从 422 MHz 降到 231 MHz，占用持续 99–100%，待完成 fence 从最多 1 个升至 5 个，无 GPU/GMU fault。现行温控在 82°C 进入冷却，76°C 退出。现场采样见 `minecraft-world-gpu.log` 和 `minecraft-world-cpu.log`。
   - 调频实验 `exp/pl160-gpu-dcvs@b0cf2e6` 基于当前实机内核对应的 `e35df14`。持续中低负载下，软件按下一档 OPP 的预期占用进行降频，保留 82°C／76°C 温控阈值。主机策略断言通过。游戏配置仍未设帧率上限，透明树叶仍开启。
   - `b0cf2e6` 的云构建 `48375536555` 完成 ARM64e、严格预链接和 DarwinBoot 解析。内核单变量签名镜像通过 FAT 和 AVB 校验，B 槽两分区实机读回成功，主备 GPT 与 `boot_b` 校验通过。macOS 运行内核 UUID `1C17692F-B08D-3F8E-B611-7F2EBC310699`，CDC 与 Wi-Fi SSH 恢复，Metal 二进制哈希匹配上一版。
   - 同一离屏负载进入中负载阶段，旧版停留在 770 MHz／36–38%，新版回落到 629 MHz／45–49%，4 秒完成量 4367 对 4483，平均提交至完成 0.64 对 0.70 ms。两次起始温度不同，未以此比较散热效果。新版透明纹理和双 pass 深度测试仍为零像素错误。签名、刷入和串口证据见 `out/desktop-adt-check/pl160-signed/`。平板本地构建因网络取依赖超时，本轮实机使用云产物。
   - 本轮实机测试后，已确认平板处于 Qualcomm 9008 EDL（COM3）。
   - 树叶诊断：双 pass、纹理 alpha 丢弃、深度清除后跨 pass 保留的独立 Metal 测试，在默认和禁用 LRZ 两组均为零错像素。当前尚无存档内的叶片修复。记录见 `minecraft-cutout-atlas.log`。
   - 上游 NativeMetal PR #71（`3298298`）尚未合并。候选为 AIR-to-NIR 未定义值循环修复 `119cfa7` 和间接图形常量同步 `afb24c3`，上游验收有 caihong 的 PlayCover《原神》，尚无《我的世界》结果。当前 `e6fc480` 已含 UBO 延迟拷贝 `b65246f` 和顶点缓冲区重绑 `0f1c043`。

- **实机进展**。带空 SysCfg、芯片名和设备 USB 序列号的 ADT 已通过 AVB、B 槽读回及 macOS 启动验证。`system_profiler` 显示 Qualcomm Snapdragon 8 Gen 3 和本机序列号。Safari 与设置的首个可交互画面耗时待测。
- **新 GPU 构建**。内核 `48295166241` 严格预链接与 DarwinBoot 解析通过，Metal `48293441526` 构建通过。两项已合并签名、B 槽读回并启动 macOS，CDC 和 Wi-Fi SSH 可用。《我的世界》映射的 Metal 可执行文件 SHA-256 与产物一致。GPU fence 持续完成且无硬件 fault。该轮开机后曾测到 GPU 82.6°C／99% 占用，交互时的温度待测。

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

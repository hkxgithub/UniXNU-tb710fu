# 支持 TB710FU 原生 macOS 移植 / Support This Port

<img src="../assets/sponsor/reward-qrcode.png" alt="赞赏码 · 无名" width="280">

> 扫码即可赞赏，金额随意，心意为主。

## 钱花在哪

这个项目不是在"改配置"——它是把一台 **Lenovo Xiaoxin Pad Pro GT（TB710FU / SM8650Q-AB）** 一行一行地带进原生 **macOS 27.3（`26C5035r`, arm64e）**：零 Vulkan 的 Adreno 750 `NativeMetal`、4 管零拷贝 DPU 120 Hz 直扫、WCN7850 的 Wi-Fi 7 与蓝牙、NT36532 触摸、双 SY7758 背光、ADSP GLINK 电池遥测，以及四颗 AW88461 扬声器。

硬件移植的账单很朴素：

- **设备与耗材**：验证靠真机反复刷写，砖机、写坏的 UFS、拆坏的排线都是常态成本；
- **算力**：每次 arm64e 原生编译 + 严格 prelink + GPU addon 都在 GitHub Actions 上跑，分钟数按次消耗；
- **时间**：绝大多数结论来自"刷一次、等一次、看一次串口"，一次回归往往就是一整个通宵。

赞赏会被优先用在**降低下一次验证的成本**上：多一块能反复刷的实验机、多跑几轮 CI、少几次因为工具链卡住而停摆的夜晚。

## 说明

- 赞赏**完全自愿**，与代码许可无关；本仓库始终开源可自由使用、修改、分发。
- 赞赏**不换取**功能排期、私有补丁、一对一技术支持或任何形式的回报承诺。
- 本项目不售卖任何 Apple 二进制、IPSW 成员、签名密钥或凭据，赞赏也不会改变这一点。
- 如果你是来解决问题的，请直接开 Issue —— 那比赞赏有用得多。

## 除了钱，还能怎么帮

- 在**同型号或相近 SM8650 设备**上复现并回报串口日志（`COM5` 诊断 shell 的输出最有价值）；
- 提交带着真实硬件证据的 PR：`Origin-Commit:` / `Upstream-Ref:` 齐全，并说清楚验证到了哪一层（编译 / prelink / 真机启动 / macOS 用户态）；
- 把踩过的坑写进 `docs/` —— 一份能省掉别人两天排查的笔记，价值高于任何一笔赞赏。

---

# Support This Port (English)

Scan the QR code above to send a tip of any amount. It goes straight into the recurring cost of hardware bring-up: spare tablets to flash and re-flash, GitHub Actions minutes for arm64e native builds and strict prelinks, and the long nights spent reading serial consoles.

Tips are **entirely voluntary**, buy **no priority, private patches, or support**, and do not affect the license. Bug reports, hardware-verified PRs, and write-ups in `docs/` help far more than money does.

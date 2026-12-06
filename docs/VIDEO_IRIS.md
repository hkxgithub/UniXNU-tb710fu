# TB710FU Iris video decoding

The firmware staging step is host-verified. The TB710FU boot path also
checks the optional addon's MDT layout before releasing the addon. An
opt-in boot path can request Iris regulator votes and exercise the
VideoCC clock and reset sequence for the lowest OPP. The clock sequence
has passed host tests. The experimental boot path can also inspect both
Iris streams on the Apps SMMU. SMMU attachment, HFI sessions and
VideoToolbox delivery are still open.

## Hardware and source pins

| Item | TB710FU evidence |
| --- | --- |
| Core and interrupt | `qcom,sm8650-iris`, MMIO `0x0aa00000` / `0xf0000`, GIC SPI 174 |
| App SMMU | Two distinct stream IDs, `0x1940` and `0x1947`; dedicated VPU DMA domain required |
| VideoCC | SM8650 controller at `0x0aaf0000`, `venus` and `vcodec0` GDSCs, `mxc` and `mmcx` RPMh domains |
| Firmware memory | `video_mem` at `0x9bb00000`, size `0x800000`, marked `no-map` in both the Linux device tree and the stock FDT |
| Signed firmware | `qcom/sm8650/xiaoxin/gt/vpu33_4v.mbn` from the pinned board archive |

[TB710FU board DTS](https://github.com/SpendyYT/tb710fu-linux/blob/4d04410798b538fbe4b50664e3a66d9500a2ed31/arch/arm64/boot/dts/qcom/sm8650-lenovo-tb710fu.dts#L763)
and [SM8650 DTSI](https://github.com/SpendyYT/tb710fu-linux/blob/4d04410798b538fbe4b50664e3a66d9500a2ed31/arch/arm64/boot/dts/qcom/sm8650.dtsi#L5195)
provide the platform values. The input is the
[TB710FU stock firmware archive](https://github.com/MeteoricmeteorLL/tb710fu-linux/tree/16e800d4f6e5cf4a8517900a9e11eec0ebc91bd3/firmware).
Use the [Caihong Iris 3.3 port](https://github.com/breezeczz/UniXNU-caihong/tree/53670d214535f8a69907c4aef3f140197b7024f6/package)
as the SM8650 reference. Its [video evidence](https://github.com/breezeczz/UniXNU-caihong/blob/53670d214535f8a69907c4aef3f140197b7024f6/evidence/opd2404-video.json)
records H.264 and HEVC output on stock Android. Its macOS 27.3 run read
the firmware and confirmed PAS support. PAS authentication, HFI startup
and VideoToolbox hardware decoding remain unverified in that record.
The OnePlus and Lenovo firmware files share a name, size and ELF layout
but have different SHA-256 hashes. TB710FU uses the Lenovo-signed member.

The three active RPMh TCS slots are already in use. CPU DDR, USB, Wi-Fi,
Bluetooth and Iris now serialize transactions on slot 2. The documented
MXC/MMCX rail vote uses the lowest Iris OPP's LOW_SVS_D1 corner. Iris
checks the DONE interrupt and both command responses, then restores the
affected IRQ bit and wait mask.

For the rail test, use an experimental boot image with the Iris addon and
`vpu=1`, keeping the final boot argument payload within the board limit.
`TB710FU Iris: rail bring-up result=0` indicates a completed rail vote.
The test holds its two RPMh votes for the boot. The default boot profile
leaves this path disabled.

`vpu=2` performs the same vote and then exercises VideoCC once. It uses
the SM8650 588 MHz PLL0 rate from the
[Linux VideoCC driver](https://kernel.googlesource.com/pub/scm/linux/kernel/git/torvalds/linux.git/+/361efac9e90e03d97e46743c49558466dd5b4bb6/drivers/clk/qcom/videocc-sm8550.c)
and reads the hardware dividers. It proceeds only with an idle controller
and a 196 MHz codec clock, enables MVS0C before MVS0, then restores the
clock and reset fields. If a cleanup wait fails, it holds the remaining
parents until reboot. This test leaves PAS and HFI inactive. Use it to
confirm the clock stage before configuring the two nonsecure SMMU streams.

A successful cycle reports `TB710FU Iris: VideoCC result=0 stage=12 restore=0`
and `codec=196000000`. The controller rate reflects its own divider.
Open the VideoToolbox transport after firmware acknowledges HFI init.

## Apps SMMU inspection

The TB710FU baseline boot log reports Apps SMMU `sCR0=0x002b0406`,
`ID0=0x4c017e6b` and 36-bit output addresses. It already faults unmatched
streams. The stock FDT describes separate command and pixel context banks
and sets ACTLR to 0x103 for both SIDs. Mainline Linux lists both streams on
the same Iris node. The stock command pool spans 0x25800000–0xdfffffff
and the pixel pool spans 0x00100000–0xdfffffff.

After the experimental image has booted and Wi-Fi has initialized, run
`iris` on COM5. The command uses CDC's existing mapping of the Apps SMMU
at physical `0x15000000`.
The Iris addon is optional for this mode. The snapshot reads 32-bit
registers in the global page. The command leaves the rail vote, VideoCC,
PAS and HFI untouched. Capture these lines from COM5.

- `TB710FU Iris: SMMU snapshot result=0` followed by the global policy,
  identification registers and recorded global fault status.
- `sid=1940` and `sid=1947` with exact and masked match counts. The fields
  `first`, `smr` and `s2cr` describe the lowest matching slot. With zero
  matches, `first` equals the total slot count.
- `invalid_fault_slots` and the `unrouted` bitmap. The bitmap's
  rightmost word starts at bank 0. It excludes stage-2-only banks, banks
  referenced by any valid translating route, and the board's top eight
  UFS-reserved banks. The slot count excludes the last, UFS-reserved slot.

Before attaching either SID, verify the selected bank's state and establish
a shared bank/slot/ASID lease and SMMU fault handling.
Apps SMMU has reported SLVERR on non-32-bit accesses. Wi-Fi programs TTBR0
with two 32-bit writes to a disabled bank. The current ArmSmmu4K context
API requires a real 64-bit TTBR access, so Iris needs a platform-supported
context programming path before enabling DMA.

To exercise the clock sequence and the SMMU snapshot without hardware:

```sh
c++ -std=c++17 -Wall -Wextra -Werror -I package/Tb710fuIris \
  scripts/tests/tb710fu_iris_clock_test.cpp package/Tb710fuIris/Tb710fuIrisClock.cpp \
  -o /tmp/tb710fu-iris-clock-test
/tmp/tb710fu-iris-clock-test

c++ -std=c++17 -Wall -Wextra -Werror -I package/Tb710fuIris \
  scripts/tests/tb710fu_iris_smmu_test.cpp package/Tb710fuIris/Tb710fuIrisSmmu.cpp \
  -o /tmp/tb710fu-iris-smmu-test
/tmp/tb710fu-iris-smmu-test
```

## Packaging and verification

Select `include_iris_firmware` in the macOS userdata workflow to add the
firmware to `boot-shims.bin` at `EFI/UniXNU/firmware/Video/vpu33_4v.mbn`.
The staging script checks SHA-256 for the archive and its firmware member.
It then reuses the existing Qualcomm MDT parser to check every loadable
segment against the board carveout and verify the PAS metadata extent. The pinned
image contains 15 loadable segments, occupies the full 8 MiB region and
has 5,564 bytes of PAS metadata. The workflow uploads the firmware receipt
alongside the addon. On a kernel build that contains this change, check the
`TB710FU Iris firmware:` boot line for `phdrs=22 load=15 span=8388608 metadata=5564`.
This confirms the firmware reached the kernel's parser.

Run the artifact's `tb710fu-vt-decode-check` on the tablet with one short
H.264 clip and one short HEVC clip.

```sh
./tb710fu-vt-decode-check h264.mp4
./tb710fu-vt-decode-check hevc10.mp4
```

The checker creates VideoToolbox sessions with
`RequireHardwareAcceleratedVideoDecoder`, verifies that
`UsingHardwareAcceleratedVideoDecoder` is true, and counts completed pictures
from known-good H.264 and HEVC clips. Compare the returned pictures with a
reference decoder before claiming support for 10-bit output.

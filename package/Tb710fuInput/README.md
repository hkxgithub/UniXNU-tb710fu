# Tb710fuInput

Novatek NT36532 touchscreen over QUPv3 GENI SPI4 and the TB710FU physical keys
(PON power, PON RESIN volume-down, PM8550 GPIO6 volume-up) for macOS 27.3
(`26C5035r`, arm64e).

Read `docs/INPUT_TOUCH_KEYS.md` first: it carries the DTS provenance table, the
boot-argument stages, the host evidence and the merge wiring. This file is only
a map of the directory.

## Layout

- `Tb710fuInputHardware.h` — every hardware fact, each with the DTS node it
  came from. Nothing else in this directory may hardcode an address.
- `Tb710fuInputConfig.{h,c}` — `tb710fu-touch=0..3`, `tb710fu-keys=0..1`, and the
  diagnosis switches (`-fuse`, `-frames`, `-verbose`). Defaults are off.
- `Tb710fuMem.h` — aligned 32/64-bit MMIO accessors. A mapping is never touched
  any other way.
- `Tb710fuGeni.{h,c}` — SE identity, init, SPI setup, divider, polled FIFO
  transfer, cancel/abort recovery.
- `Tb710fuNvt.{h,c}` — NT36532 wire protocol, non-destructive identify, frame
  read and 60x40 decode.
- `Tb710fuNvtFirmware.{h,c}` — stock firmware image parse and vendor CRC-32.
  Validation only; this port never uploads firmware.
- `Tb710fuTracker.{h,c}` — stable contact ids, radius gate, clamping.
- `Tb710fuHid.{h,c}` — descriptors, report packing, report-bit accounting.
- `Tb710fuSpmi.{h,c}` — SPMI arbiter v7 observer reads for the PMIC keys.
- `Tb710fuKeys.{h,c}` — key sampling, two-sample debounce, HID bit mapping.
- `Tb710fuInputHidSlots.h` — generated IOHIDDevice vtable table; regenerate with
  `scripts/build-tb710fu-input.py --emit-hid-slots`.
- `Tb710fuInputProbe.cpp` — windows, threads, vtable adoption and HID creation.
- `Tb710fuBacklightPm.cpp` — dual SY7758 power and brightness control.
- `Tb710fuInput.h` — `tb710fu_input_start()`, `tb710fu_input_stop()`,
  `tb710fu_input_firmware_check()`.
- `host/Tb710fuInputHostTests.c` — the host test body, driven by
  `scripts/check-tb710fu-input-host.py`.

## Native macOS brightness

With `tb710fu-backlight=2` and both SY7758s probed, the primary framebuffer
publishes built-in display and SDR brightness properties before registration.
WindowServer's macOS 27.3 swap record carries an optional packed luminance.
The adapter checks for the field, calls the original submission method, and
queues a valid target to the backlight worker if the swap succeeds. The worker
uses the same dual-chip transaction as the board panel. The boot profile's
500-nit ceiling is an estimate for mapping, pending panel calibration.

The display protocol comes from
[UniXNU-xiaomipad8pro's macOS 27.3 swap adapter](https://github.com/lenzhang/UniXNU-xiaomipad8pro/blob/223b22cc92e5acff648c715b906cb41df5c450a1/package/NativeGopDisplay/NativeGopDisplay.cpp)
and the TB710FU `26C5035r` framebuffer ABI fixture. Device acceptance needs a
new kernel boot and a slider drag in Control Center and System Settings. The
CDC `bl` report should show increasing `native` and matching chip levels.
Display sleep and wake should still power both chips and restore the last level.

## macOS brightness panel

Build the AppKit panel on a Mac with the command-line developer tools from this
branch. The matching TB710FU boot image needs the updated input archive, with
both SY7758 controllers available in 12-bit mode.

```sh
sh scripts/build-tb710fu-brightness-panel.sh
```

Copy the resulting `TB710FU Brightness.app` from `build/tb710fu-brightness/` to
the tablet and open it from the Mac desktop. The panel displays the configured
brightness and applies the selected 1–100% when the slider is released.
The kernel exposes `kern.tb710fu_brightness` with a console-user or root check for
writes. Slider changes while the display sleeps become the level for the next
wake. The panel uses the board interface directly and can be used to test the
backlight independently of WindowServer.

For a hardware smoke test, move the slider to 25%, 50%, and 100%. The two SY7758
levels reported by the CDC `bl` command should agree and the panel should visibly dim
or brighten at each step. Then set 25%, wait for display sleep, and verify both
controllers return to the 25% level on wake. A host check covers conversion and
both readback/rollback failure paths through the same C code used by the kernel.

## Rules that are easy to break

- No `memcpy`/`memset`/`bzero` on a mapping, and no `volatile` arithmetic
  (`*reg = *reg + 1`, never `*reg += 1` / `++*reg`).
- No Apple private kext symbols: the device is created by the live metaclass and
  the vtable is adopted (see `docs/INPUT_TOUCH_KEYS.md`).
- No raw-address function pointer without
  `ptrauth_sign_unauthenticated(..., ptrauth_key_function_pointer, ...)`.
- No writes to GCC branch registers or TLMM: neither is pinned by a DTS for
  this path.

#!/usr/bin/env python3
"""Build the pinned ArmCpu sleep driver with TB710FU LPI and PON support.

The upstream driver already serializes boot CPU SPI-IPI setup. Preserve its
resume path and the existing board-specific PCIe LPI dispatch.
"""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys


def load_helper(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# GICv3 LPI dispatch, emitted next to the generated ArmCpu.cpp.
# Origin: fakerUZI/tb710fu-macos patches/armcpu/ArmGicLpi.h (same board).
ARM_GIC_LPI_HEADER = '''#pragma once
#include <stdint.h>

// GICv3 LPI (Locality-specific Peripheral Interrupt) dispatch.
//
// Origin: fakerUZI/tb710fu-macos patches/armcpu/ArmGicLpi.h (same board).
// Reason: a PCIe MSI on SM8650 is delivered as an LPI (INTID >= 8192). The
// pinned ArmCpu::interrupt() treats every INTID >= 1020 as "special" and
// returns from the drain, so an LPI is acknowledged and immediately completed
// without ever reaching a device handler. WCN7850 has no other way to signal a
// completed DMA, so Wi-Fi stalls before the first received frame.
//
// The built-in ITS owner installs one image-lifetime handler before enabling
// LPIs. It resolves only events allocated to its devices. Called in primary IRQ
// context.
using ArmGicLpiHandler = void (*)(uint32_t);
extern "C" bool armcpu_install_lpi_handler(ArmGicLpiHandler handler);

enum class ArmGicIrqClass { legacy, special, extendedOrReserved, lpi };

static constexpr ArmGicIrqClass armGicIrqClass(uint32_t id)
{
    if (id < 1020) return ArmGicIrqClass::legacy;
    if (id < 1024) return ArmGicIrqClass::special;
    if (id < 8192) return ArmGicIrqClass::extendedOrReserved;
    return ArmGicIrqClass::lpi;
}

class ArmGicLpiDomain {
    ArmGicLpiHandler handler = nullptr;
public:
    bool install(ArmGicLpiHandler candidate)
    {
        if (!candidate) return false;
        ArmGicLpiHandler expected = nullptr;
        return __atomic_compare_exchange_n(&handler, &expected, candidate, false,
                                           __ATOMIC_RELEASE, __ATOMIC_RELAXED) || expected == candidate;
    }
    void dispatch(uint32_t intid) const
    {
        const auto deliver = __atomic_load_n(&handler, __ATOMIC_ACQUIRE);
        if (deliver) deliver(intid);
    }
};
'''


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def transform_armcpu(text):
    patches = (
        # Always arm a deadline in the experimental configuration, even if
        # PMIC observer reads fail. No change to the default sleep-disabled boot.
        ('    gSleepWakeAfterS = wakeAfter;',
         '    gSleepWakeAfterS = wakeAfter && wakeAfter <= 86400 ? wakeAfter : 30;'),
        # No driver owns the shared PMIC interrupt yet. Use the existing
        # virtual timer to sample PON without acknowledging other APIDs.
        ('  const uint64_t tickTicks = board != nullptr && board->tick != nullptr && board->tick_s != 0 ? uint64_t (board->tick_s) * gCounterHz : 0;',
         '  const uint64_t tickTicks = board && board->should_wake ? gCounterHz / 50u : 0;'),
        ('        board->tick ();',
         '        if (board->should_wake (kVirtualTimerPpi)) { reason = ArmcpuWakeSource; }'),
        ('      if (event == ArmcpuTimerWake) {',
         '      if (reason == ArmcpuWakeSource) { break; }\n'
         '      if (event == ArmcpuTimerWake) {'),
        # LPIs are outside the GICD SPI mask. Leave the pending MSI for its
        # normal driver on resume instead of spinning on HPPIR with IRQs masked.
        ('    if (intid >= 1020) { continue; }',
         '    if (intid >= 8192) { reason = ArmcpuWakeStorm; break; }\n'
         '    if (intid >= 1020) { continue; }'),
        # GICv3 LPI dispatch. Origin: fakerUZI/tb710fu-macos
        # patches/armcpu/0001-dispatch-gicv3-lpis.patch (same board). A PCIe MSI
        # on SM8650 arrives as an LPI (INTID >= 8192); the pinned handler treats
        # every INTID >= 1020 as "special", so it completes the interrupt without
        # ever calling a device handler and WCN7850 never sees a DMA completion.
        (
            '// SPDX-License-Identifier: BSD-2-Clause-Patent\n'
            '#include <IOKit/IOCPU.h>\n',
            '// SPDX-License-Identifier: BSD-2-Clause-Patent\n'
            '#include "ArmGicLpi.h"\n'
            '#include <IOKit/IOCPU.h>\n',
        ),
        (
            'static bool spiDispatch (uint32_t intid)\n',
            'static ArmGicLpiDomain gLpiDomain;\n'
            'extern "C" bool armcpu_install_lpi_handler(ArmGicLpiHandler handler)\n'
            '{\n'
            '  return gLpiDomain.install(handler);\n'
            '}\n\n'
            'static bool spiDispatch (uint32_t intid)\n',
        ),
        (
            '    armcpu_irq_id=static_cast<uint32_t>(id & 0xffffff);\n'
            '    if ((id & 0xffffff) >= 1020) {\n',
            '    const uint32_t intid = static_cast<uint32_t>(id & 0xffffff);\n'
            '    const ArmGicIrqClass irqClass = armGicIrqClass(intid);\n'
            '    armcpu_irq_id=intid;\n'
            '    if (irqClass == ArmGicIrqClass::special) {\n',
        ),
        (
            '    } else {\n'
            '      const uint32_t intid = static_cast<uint32_t> (id & 0xffffff);\n'
            '      core.deviceInterrupts = core.deviceInterrupts + 1;\n'
            '      wokenBy (core, 2);\n'
            '      armcpu_irq_phase = 7;\n'
            '      if (spiDispatch (intid)) {\n'
            '      } else if (intid >= 32 && gDist != 0) {\n'
            '        armcpu_spi_unhandled = armcpu_spi_unhandled + 1;\n'
            '        armcpu_spi_unhandled_id = intid;\n'
            '        write32 (gDist, 0x180 + (intid / 32) * 4, 1U << (intid % 32));\n'
            '      } else {\n'
            '        panic ("ArmCpu: unexpected architectural IRQ %llu", id);\n'
            '      }\n'
            '    }\n'
            '    armcpu_irq_phase=6;\n'
            '    __asm__ volatile ("msr icc_eoir1_el1, %0\\n\\tisb" :: "r" (id) : "memory");\n'
            '  }\n',
            '    } else {\n'
            '      core.deviceInterrupts = core.deviceInterrupts + 1;\n'
            '      wokenBy (core, 2);\n'
            '      armcpu_irq_phase = 7;\n'
            '      if (irqClass == ArmGicIrqClass::lpi) {\n'
            '        gLpiDomain.dispatch(intid);\n'
            '      } else if (irqClass == ArmGicIrqClass::legacy && !spiDispatch(intid)) {\n'
            '        if (intid < 32 || !gDist) {\n'
            '          panic ("ArmCpu: unexpected architectural IRQ %llu", id);\n'
            '        }\n'
            '        armcpu_spi_unhandled = armcpu_spi_unhandled + 1;\n'
            '        armcpu_spi_unhandled_id = intid;\n'
            '        write32 (gDist, 0x180 + (intid / 32) * 4, 1U << (intid % 32));\n'
            '      }\n'
            '    }\n'
            '    armcpu_irq_phase=6;\n'
            '    __asm__ volatile ("msr icc_eoir1_el1, %0\\n\\tisb" :: "r" (id) : "memory");\n'
            '    // This board does not configure extended peripheral IRQs. Complete the\n'
            '    // acknowledge without touching legacy distributor registers or draining\n'
            '    // an unowned level source forever.\n'
            '    if (irqClass == ArmGicIrqClass::extendedOrReserved) {\n'
            '      armcpu_irq_phase = 0;\n'
            '      break;\n'
            '    }\n'
            '  }\n',
        ),
    )
    for before, after in patches:
        if text.count(before) != 1:
            raise SystemExit('ArmCpu.cpp patch anchor changed: ' + before.splitlines()[0])
        text = text.replace(before, after, 1)
    return text


def main():
    tree = Path.cwd().resolve()
    catalog = tree / 'components.toml'
    if not catalog.is_symlink():
        raise SystemExit('Expected resolved framework catalog link')
    framework = catalog.resolve().parent
    target = load_helper('tb710fu_armcpu_target', framework / 'scripts/kernel_target.py')

    driver = tree / 'refer/Tb710fuArmCpu'
    src = driver / 'ArmCpu.cpp'
    revision = subprocess.check_output(['git', '-C', str(driver), 'rev-parse', 'HEAD'], text=True).strip()
    if revision != '7620b6517dd101e13467d1bf7eb27602ea6b2d2a':
        raise SystemExit('Unexpected ArmCpu revision')
    if not src.is_file():
        raise SystemExit(f'Missing pinned ArmCpu source: {src}')

    recipe = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
    if not recipe.is_file():
        raise SystemExit(f'Missing compile record: {recipe}')
    record = json.loads(recipe.read_text().strip().rstrip(','))

    out = tree / 'build/armcpu'
    out.mkdir(parents=True, exist_ok=True)
    gen_src = out / 'ArmCpu.cpp'
    gen_src.write_text(transform_armcpu(src.read_text()))

    # The generated ArmCpu.cpp is compiled from build/armcpu, so the overlay
    # header it includes is emitted beside it. The tree's package/ directory is
    # not refreshed by CI (only scripts/ is), so the header cannot be read from
    # there; emit it from this script instead.
    (out / 'ArmGicLpi.h').write_text(ARM_GIC_LPI_HEADER)

    obj = out / 'ArmCpu.o'
    archive = out / 'libArmCpu.a'
    old_sha = sha(archive) if archive.is_file() else None

    arguments = record['arguments']
    cmd = []
    i = 0
    while i < len(arguments):
        v = arguments[i]
        if v == record['file']:
            cmd.append(str(gen_src))
        elif v == '-o':
            cmd.extend(['-o', str(obj)])
            i += 1
        elif v == '-Xclang' and i + 1 < len(arguments) and arguments[i + 1].startswith('-W'):
            i += 1
        elif not v.startswith('-W'):
            cmd.append(v)
        i += 1

    cmd.extend([
        '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
        '-Wno-c99-designator', '-Wno-reorder-init-list',
        '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier',
        '-Wno-overriding-option', '-I', str(tree / '.cache/xnu-work/osfmk'), '-I', str(driver),
    ])
    cmd = [f'--target={target.TRIPLE}' if v.startswith('--target=') else v for v in cmd]
    (out / 'compile-command.json').write_text(json.dumps(cmd, indent=2) + '\n')

    res = subprocess.run(cmd, cwd=record['directory'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (out / 'compile.log').write_text(res.stdout)
    if res.returncode:
        raise SystemExit(res.stdout[-3500:])

    target.check_object(obj.read_bytes(), 'ArmCpu')
    archive.unlink(missing_ok=True)
    subprocess.run(['xcrun', 'ar', 'rcs', str(archive), str(obj)], check=True)
    subprocess.run(['xcrun', 'ranlib', str(archive)], check=True)

    new_sha = sha(archive)
    if old_sha != new_sha:
        records = tree / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
        for name in ('kernel.development.bcm2837', 'mach.development.bcm2837.unstripped.noctf'):
            p = records / name
            if p.is_file():
                p.unlink()
    print(f'ArmCpu (TB710FU standby + LPI): -Werror build and {target.TRIPLE} object audit passed')


if __name__ == '__main__':
    main()

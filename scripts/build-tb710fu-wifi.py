#!/usr/bin/env python3
"""Build the TB710FU Wi-Fi archive (SM8650 WCN7850 over PCIe0 + MHI, package/Tb710fuWifi).

Same pinned-schema2 archive pattern as scripts/build-tb710fu-adsp.py: the portable C layers (board/TLMM/iATU/BAR
planning, MHI state machine, firmware manifest, QRTR/QMI/HTC/WMI encoders, VFS firmware reader) compile with the XNU C
or BSD record, the kernel driver/PCIe/network files with the IOKit C++ record, and a changed archive invalidates the XNU
link target. Tb710fuWifiSlots.h is generated from the verified 26C5035r IONetworkingFamily fixture, exactly as
build-tb710fu-macos27-services.py does for Tb710fuEthernetSlots.h.
"""
import hashlib
import importlib.util
import json
import os
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DEVICE = Path(os.environ['UNIXNU_DEVICE']).resolve() if os.environ.get('UNIXNU_DEVICE') else ROOT
PACKAGE = DEVICE / 'package/Tb710fuWifi'
OUT = ROOT / 'build/tb710fu-wifi'


def reported(path):
    for base in (DEVICE, ROOT):
        try:
            return str(path.relative_to(base))
        except ValueError:
            pass
    return str(path)


RECORD_C = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json'
RECORD_CPP = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
RECORD_BSD = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/crc32.o.json'
C_SOURCES = [PACKAGE / name for name in (
    'Tb710fuWifiBoard.c', 'Tb710fuWifiMhi.c', 'Tb710fuWifiManifest.c', 'Tb710fuWifiProto.c',
    'Tb710fuWcnPmu.c')]
BSD_SOURCES = [PACKAGE / 'Tb710fuWifiFirmware.c']
CPP_SOURCES = [PACKAGE / name for name in (
    'Tb710fuWifiPcie.cpp', 'Tb710fuWifiDriver.cpp', 'Tb710fuWifiNet.cpp', 'Tb710fuWifiApple80211.cpp')]
HEADERS = [PACKAGE / name for name in (
    'Tb710fuWifiRegs.h', 'Tb710fuWifiBoard.h', 'Tb710fuWifiMhi.h', 'Tb710fuWifiManifest.h',
    'Tb710fuWifiProto.h', 'Tb710fuWifiFirmware.h', 'Tb710fuWifiPcie.h', 'Tb710fuWifiPcieTables.h',
    'Tb710fuWcnPmu.h')]
TARGET = 'arm64e-apple-ios27.0'


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def helper(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def compile_command(record, source, output, includes, extra):
    arguments = record['arguments']
    command = []
    index = 0
    replaced = False
    output_seen = False
    while index < len(arguments):
        value = arguments[index]
        if value == record['file']:
            if not replaced:
                command.append(str(source))
                replaced = True
        elif value == '-o':
            if not output_seen:
                command.extend(['-o', str(output)])
                output_seen = True
            index += 1
        elif value in ('-MF', '-MT', '-MQ', '-MJ'):
            index += 1
        elif value in ('-MD', '-MMD', '-MP'):
            pass
        elif value == '-Xclang' and index + 1 < len(arguments) and arguments[index + 1].startswith('-W'):
            index += 1
        elif value.startswith('-Wno-'):
            command.append(value)
        elif not value.startswith('-W'):
            command.append(value)
        index += 1
    if not replaced:
        raise SystemExit(f'{record["file"]}: compile record does not name its source')
    if not output_seen:
        command.extend(['-o', str(output)])
    command = ['--target=' + TARGET if value.startswith('--target=') else value for value in command]
    command += ['-Oz', '-Wall', '-Wextra', '-Werror', '-Wno-overriding-option', '-Wno-unused-parameter']
    for include in includes:
        command += ['-I', str(include)]
    command += extra
    return command


def generate_slots(output):
    fixture = DEVICE / 'scripts/net-ether-26C5035r.json'
    if not fixture.is_file():
        raise SystemExit(f'Missing Ethernet ABI fixture: {fixture}')
    abi = json.loads(fixture.read_text())
    slots = abi['slots']
    iface_slots = abi['interface_slots']
    bindings = abi['bindings']
    diversities = ', '.join(f'{int(d, 16):#06x}' for _, d in slots)
    iface_diversities = ', '.join(f'{int(d, 16):#06x}' for _, d in iface_slots)
    path = output / 'Tb710fuWifiSlots.h'
    path.write_text(
        '#pragma once\n'
        '#include <stdint.h>\n'
        f'#define TB710FU_WIFI_METACLASS_VA {int(bindings["__ZN20IOEthernetController10gMetaClassE"], 16):#x}ULL\n'
        f'#define TB710FU_WIFI_VTABLE_VA {int(abi["vtable"], 16):#x}ULL\n'
        f'#define TB710FU_WIFI_C2_VA {int(bindings["__ZN20IOEthernetControllerC2EPK11OSMetaClass"], 16):#x}ULL\n'
        f'#define TB710FU_WIFI_INSTANCE_SIZE {int(abi["instance_size"], 16):#x}U\n'
        f'#define TB710FU_WIFI_SLOT_COUNT {len(slots)}U\n'
        f'static const uint16_t tb710fu_wifi_slot_diversity[{len(slots)}] = {{ {diversities} }};\n'
        f'#define TB710FU_WIFI_IFACE_METACLASS_VA {int(bindings["__ZN19IOEthernetInterface10gMetaClassE"], 16):#x}ULL\n'
        f'#define TB710FU_WIFI_IFACE_VTABLE_VA {int(abi["interface_vtable"], 16):#x}ULL\n'
        f'#define TB710FU_WIFI_IFACE_C2_VA {int(bindings["__ZN19IOEthernetInterfaceC2EPK11OSMetaClass"], 16):#x}ULL\n'
        f'#define TB710FU_WIFI_IFACE_INSTANCE_SIZE {int(abi["interface_instance_size"], 16):#x}U\n'
        f'#define TB710FU_WIFI_IFACE_SLOT_COUNT {len(iface_slots)}U\n'
        f'static const uint16_t tb710fu_wifi_iface_slot_diversity[{len(iface_slots)}] = {{ {iface_diversities} }};\n'
        f'#define TB710FU_WIFI_SET_SUBTYPE_VA {int(bindings["__ZN18IONetworkInterface19setInterfaceSubTypeEj"], 16):#x}ULL\n'
        f'#define TB710FU_WIFI_MED_CREATE_VA {int(bindings["__ZN15IONetworkMedium6mediumEjyjjPKc"], 16):#x}ULL\n'
        f'#define TB710FU_WIFI_MED_ADD_VA {int(bindings["__ZN15IONetworkMedium9addMediumEP12OSDictionaryPKS_"], 16):#x}ULL\n'
        f'#define TB710FU_WIFI_PUB_MED_VA {int(bindings["__ZN19IONetworkController23publishMediumDictionaryEPK12OSDictionary"], 16):#x}ULL\n'
    )
    return path


def defer_constructor(obj, late, init):
    data = bytearray(obj.read_bytes())
    count = struct.unpack_from('<I', data, 16)[0]
    symtab, renamed, offset = None, 0, 32
    for _ in range(count):
        command, size = struct.unpack_from('<II', data, offset)
        if command == 0x19:
            sections = struct.unpack_from('<I', data, offset + 64)[0]
            for index in range(sections):
                section = offset + 72 + index * 80
                if data[section:section + 16].rstrip(b'\0') == b'__mod_init_func':
                    data[section:section + 16] = b'__mod_deferred\0\0'
                    flags = struct.unpack_from('<I', data, section + 64)[0]
                    struct.pack_into('<I', data, section + 64, flags & ~0xff)
                    renamed += 1
        elif command == 0x2:
            symtab = struct.unpack_from('<IIII', data, offset + 8)
        offset += size
    if not renamed:
        raise SystemExit(f'{obj}: expected eager metaclass constructor section missing')
    symoff, nsyms, stroff, _ = symtab
    external = 0
    for index in range(nsyms):
        entry = symoff + index * 16
        string, n_type = struct.unpack_from('<IB', data, entry)
        name = bytes(data[stroff + string:]).split(b'\0', 1)[0]
        if name == init.encode():
            struct.pack_into('<B', data, entry + 4, n_type | 0x01)
            external += 1
    if not external:
        raise SystemExit(f'{obj}: expected deferred constructor {init} missing from symbols')
    late.write_bytes(bytes(data))


def invalidate_link(digest):
    records = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
    target = records / 'mach.development.bcm2837.unstripped.noctf'
    stamp = records / '.tb710fu-wifi-link-input.json'
    text = json.dumps({'archive_sha256': digest}, indent=2) + '\n'
    previous = stamp.read_text() if stamp.is_file() else ''
    if previous == text:
        return False
    target.unlink(missing_ok=True)
    with tempfile.NamedTemporaryFile(mode='w', dir=records, prefix=stamp.name + '.', delete=False) as stream:
        temporary = Path(stream.name)
        stream.write(text)
    os.replace(temporary, stamp)
    return True


def build_ath12k(module, out_dir, target):
    """Compile the vendored Ath12kWifi module into symbol-namespaced kernel objects."""
    out_dir.mkdir(parents=True, exist_ok=True)
    raw = out_dir / 'raw'
    raw.mkdir(exist_ok=True)
    deps_link = module / 'deps'
    deps_cache = ROOT / '.cache/sources/ath12k-deps'
    if not deps_link.exists() and not deps_link.is_symlink():
        deps_cache.mkdir(parents=True, exist_ok=True)
        deps_link.symlink_to(deps_cache)
    subprocess.run(['bash', str(module / 'tools/fetch-sources.sh')], check=True)
    subprocess.run(['bash', str(module / 'tools/prepare.sh')], check=True)

    clang = subprocess.run(['xcrun', '-f', 'clang'], check=True, capture_output=True, text=True).stdout.strip()
    resource = subprocess.run([clang, '-print-resource-dir'], check=True, capture_output=True, text=True).stdout.strip() + '/include'
    flags = [
        '-target', TARGET, '-mkernel', '-Os', '-g0', '-ffreestanding', '-fno-builtin', '-fno-common',
        '-fno-strict-aliasing', '-fwrapv', '-fno-stack-protector', '-Wno-incompatible-pointer-types',
        '-Wno-error', '-fno-delete-null-pointer-checks', '-mgeneral-regs-only', '-momit-leaf-frame-pointer',
        '-std=gnu11', '-w',
        '-DCONFIG_CFG80211=1', '-DCONFIG_MAC80211=1',
        '-DCONFIG_MAC80211_STA_HASH_MAX_SIZE=0', '-DCONFIG_MAC80211_RC_DEFAULT=""',
        '-nostdinc', '-isystem', str(module / 'shim/libc'), '-isystem', resource, '-include', 'lx_pci.h',
        '-I', str(module / 'shim/include'), '-I', str(module / 'include'),
        '-I', str(module / 'out/pinned'), '-I', str(module / 'src'), '-I', str(module / 'out'),
    ]
    trees = {
        'ath12k': ['-I', str(module / 'out/ath12k-src'), '-I', str(module / 'out/ath12k-src/wifi7')],
        'mhi': ['-I', str(module / 'out/mhi-src')],
        'qmi': ['-I', str(module / 'out/os-src')],
        'mac80211': ['-I', str(module / 'out/mac80211')],
        'cfg80211': ['-I', str(module / 'out/cfg80211')],
        'generated': ['-I', str(module / 'out/cfg80211')],
        'crypto': ['-I', str(module / 'shim/crypto'), '-I', str(module / 'out/crypto')],
    }

    jobs = []
    for line in (module / 'tools/sources.txt').read_text().splitlines():
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        tree, _, name = line.partition(':') if ':' in line else ('', '', line)
        if tree == 'ath12k':
            src = module / 'out/ath12k-src' / name
        elif tree == 'mhi':
            src = module / 'out/mhi-src' / name
        elif tree == 'qmi':
            src = module / 'out/os-src' / name
        elif tree in ('mac80211', 'cfg80211', 'crypto'):
            src = module / 'out' / tree / name
        elif tree == 'generated':
            src = module / 'out' / name
        else:
            src = module / name
        obj = out_dir / (('w7_' if '/wifi7/' in str(src) else tree + '_' if tree else '') + src.stem + '.o')
        extra = trees.get(tree, trees['ath12k'] if name.startswith('src/') else [])
        if name.startswith('src/nw_cfg80211_'):
            extra = trees['cfg80211']
        if name == 'src/nw_fils.c':
            extra = trees['mac80211']
        if name == 'src/nw_crypto_mac80211.c':
            extra = trees['crypto'] + trees['mac80211']
        if tree == 'crypto' and name == 'aes-siv.c':
            extra = [*extra, '-Daes_siv_encrypt=nw_aes_siv_encrypt', '-Daes_siv_decrypt=nw_aes_siv_decrypt']
        jobs.append((src, obj, extra))

    def compile_one(job):
        src, obj, extra = job
        raw_obj = raw / obj.name
        dependencies = raw_obj.with_suffix('.d')
        identity = raw_obj.with_suffix('.inputs.json')
        command = [clang, '-c', *extra, *flags, '-MD', '-MF', str(dependencies), str(src), '-o', str(raw_obj)]
        if raw_obj.exists() and identity.exists():
            record = json.loads(identity.read_text())
            if (record.get('schema') == 1 and record.get('command') == command and
                    record.get('object_sha256') == sha(raw_obj) and all(
                        Path(p).is_file() and sha(Path(p)) == digest
                        for p, digest in record.get('dependencies', {}).items())):
                return raw_obj
        res = subprocess.run(command, capture_output=True, text=True)
        if res.returncode:
            raise SystemExit(f'Ath12kWifi compile failed: {src}\n{res.stderr[-6000:]}')
        header_paths = shlex.split(dependencies.read_text().replace('\\\n', '').partition(':')[2])
        identity.write_text(json.dumps({
            'schema': 1, 'command': command, 'object_sha256': sha(raw_obj),
            'dependencies': {str(Path(p).absolute()): sha(Path(p)) for p in header_paths},
        }, sort_keys=True) + '\n')
        return raw_obj

    with ThreadPoolExecutor(8) as pool:
        raw_objects = list(pool.map(compile_one, jobs))

    keep = {
        '_nw_wifi_start', '_nw_wifi_step', '_nw_wifi_stop', '_nw_wifi_stats', '_nw_wifi_set_events',
        '_nw_wifi_scan', '_nw_wifi_bss_count', '_nw_wifi_bss_get', '_nw_wifi_connect', '_nw_wifi_disconnect',
        '_nw_wifi_tx', '_nw_wifi_status_get', '_nw_wifi_where', '_nw_wifi_power',
        '_nw_wifi_tx_packet', '_nw_wifi_link_state', '_nw_wifi_tx_reasons', '_nw_wifi_buffer_stats_get',
        '_nw_wifi_buffer_pool_configure', '_nw_wifi_buffer_pool_trim',
        '_nw_wifi_irq_mode', '_nw_wifi_irq_pending', '_nw_wifi_wait_ms', '_nw_wifi_poll',
        '_nw_wifi_control_transport_set', '_nw_wifi_control_attach', '_nw_wifi_control_detach',
        '_nw_wifi_control_receive', '_nw_wifi_control_writable', '_nw_wifi_control_stats_get',
        '_nw_control_begin', '_nw_control_decode', '_nw_control_put', '_nw_control_get',
        '_nw_control_put_u32', '_nw_control_get_u32',
        '_nw_wifi_set_platform',
    }
    objs = [o for _, o, _ in jobs]
    names = set()
    llvm = Path(subprocess.run(['brew', '--prefix', 'llvm'], check=True, capture_output=True, text=True).stdout.strip()) / 'bin'
    for o in raw_objects:
        res = subprocess.run([str(llvm / 'llvm-nm'), '-g', '--defined-only', str(o)], check=True, capture_output=True, text=True)
        for line in res.stdout.splitlines():
            parts = line.split()
            if len(parts) == 3 and parts[2] not in keep:
                names.add(parts[2])
    mapping = out_dir / 'rename.txt'
    mapping.write_text(''.join(f'{n} _nwk{n}\n' for n in sorted(names)))
    for o in objs:
        shutil.copyfile(raw / o.name, o)
        subprocess.run([str(llvm / 'llvm-objcopy'), f'--redefine-syms={mapping}', str(o)], check=True)
        target.check_object(o.read_bytes(), o.name)
    return objs


def main():
    device = Path(os.environ['UNIXNU_DEVICE']).resolve()
    tree = Path.cwd().resolve()
    catalog = tree / 'components.toml'
    if not catalog.is_symlink():
        raise SystemExit('Expected the fixed framework catalog link in the resolved tree')
    framework = catalog.resolve().parent
    lock = json.loads((device / 'upstream.lock.json').read_text())
    revision = subprocess.check_output(['git', '-C', str(framework), 'rev-parse', 'HEAD'], text=True).strip()
    if revision != lock['unixnu']['commit']:
        raise SystemExit('Framework revision differs from upstream.lock.json')

    for record in (RECORD_C, RECORD_CPP, RECORD_BSD):
        if not record.is_file():
            raise SystemExit(f'{record} missing; build the minimal XNU kernel first')
    c_record = json.loads(RECORD_C.read_text().strip().rstrip(','))
    cpp_record = json.loads(RECORD_CPP.read_text().strip().rstrip(','))
    bsd_record = json.loads(RECORD_BSD.read_text().strip().rstrip(','))

    adapter = helper('tb710fu_ufs_adapter', device / 'scripts/build-tb710fu-ufs-adapter.py')
    target = helper('tb710fu_source_target', framework / 'scripts/kernel_target.py')

    OUT.mkdir(parents=True, exist_ok=True)
    archive = OUT / 'libTb710fuWifi.a'
    archive.unlink(missing_ok=True)
    slots = generate_slots(OUT)
    objects, commands = [], {}
    includes = [PACKAGE, OUT,
                # Tb710fuWcnPmu.c reuses CdcQcomRpmh.h, the RPMH transaction helper the USB
                # CDC transport already drives its own rails with on this board.
                DEVICE / 'package/Tb710fuUsbCdc',
                DEVICE / 'drivers/Ath12kWifi/include']

    for source in C_SOURCES + BSD_SOURCES:
        output = OUT / (source.stem + '.o')
        record = bsd_record if source in BSD_SOURCES else c_record
        command = compile_command(record, source, output, includes,
                                  ['-mgeneral-regs-only', '-Wno-implicit-fallthrough'])
        commands[source.name] = command
        result = subprocess.run(command, cwd=record['directory'], text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (OUT / (source.stem + '.log')).write_text(result.stdout)
        if result.returncode:
            raise SystemExit(f'{source.name}:\nCMD: {" ".join(command)}\n'
                             f'RECORD: {record["arguments"]}\n{result.stdout[-6000:]}')
        target.check_object(output.read_bytes(), source.name)
        objects.append(output)

    for source in CPP_SOURCES:
        output = OUT / (source.stem + '.o')
        command = adapter.compile_command(cpp_record, source, output, includes, [])
        command = ['--target=' + TARGET if value.startswith('--target=') else value for value in command]
        command += ['-DXNU_TARGET_OS_OSX=1', '-Wno-unused-parameter', '-Wno-implicit-fallthrough',
                    '-Wno-missing-designated-field-initializers', '-Wno-sign-compare',
                    '-Wno-missing-field-initializers', '-Wno-unused-function']
        commands[source.name] = command
        result = subprocess.run(command, cwd=cpp_record['directory'], text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (OUT / (source.stem + '.log')).write_text(result.stdout)
        if result.returncode:
            raise SystemExit(f'{source.name}:\nCMD: {" ".join(command)}\n'
                             f'RECORD: {cpp_record["arguments"]}\n{result.stdout[-6000:]}')
        if source.name == 'Tb710fuWifiNet.cpp':
            late = OUT / (source.stem + '.late.o')
            defer_constructor(output, late, '__GLOBAL__sub_I_Tb710fuWifiNet.cpp')
            target.check_object(late.read_bytes(), late.name)
            objects.append(late)
        else:
            target.check_object(output.read_bytes(), source.name)
            objects.append(output)

    ath12k_objs = build_ath12k(DEVICE / 'drivers/Ath12kWifi', OUT / 'ath12k', target)
    objects.extend(ath12k_objs)

    subprocess.run(['xcrun', 'ar', 'rcs', str(archive), *map(str, objects)], check=True)
    digest = sha(archive)
    report = {
        'archive': str(archive),
        'archive_sha256': digest,
        'framework_revision': revision,
        'objects': {obj.name: sha(obj) for obj in objects},
        'sources': {reported(path): sha(path) for path in C_SOURCES + BSD_SOURCES + CPP_SOURCES + HEADERS + [slots]},
        'compile_commands_sha256': {name: hashlib.sha256(json.dumps(cmd).encode()).hexdigest()
                                    for name, cmd in commands.items()},
        'provenance': 'package/Tb710fuWifi/Tb710fuWifiRegs.h header; DTS sm8650-lenovo-tb710fu.dts/sm8650.dtsi; '
                      'UniXNU-sheng (BSD-2-Clause-Patent) for the PCIe/MHI sequence',
        'device_wifi': False,  # needs the firmware installed (addon or Data volume) and an on-device wifi=1..5 run
    }
    (OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    if invalidate_link(digest):
        print('TB710FU Wi-Fi archive changed: invalidated the XNU link target')
    print(f'TB710FU Wi-Fi archive passed: {archive} ({digest[:12]})')


if __name__ == '__main__':
    sys.exit(main())

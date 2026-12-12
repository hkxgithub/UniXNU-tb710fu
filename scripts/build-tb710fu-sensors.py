#!/usr/bin/env python3
"""Build the TB710FU ADSP Sensor PD & STK6B9X ALS archive (libTb710fuSensors.a).

Zero __PRELINK_TEXT (__TEXT) growth: relocates __TEXT,__const / __cstring / __literal*
sections inside every compiled Mach-O object into __DATA_CONST.
"""
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DEVICE = Path(os.environ['UNIXNU_DEVICE']).resolve() if os.environ.get('UNIXNU_DEVICE') else ROOT
PACKAGE = DEVICE / 'package/Tb710fuSensors'
ADSP = DEVICE / 'package/Tb710fuAdsp'
POWER = DEVICE / 'package/Tb710fuPower'
INPUT = DEVICE / 'package/Tb710fuInput'
OUT = ROOT / 'build/tb710fu-sensors'

RECORD_C = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json'
RECORD_CPP = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
RECORD_BSD = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/crc32.o.json'
TARGET = 'arm64e-apple-ios27.0'

C_SOURCES = [PACKAGE / name for name in (
    'SensorsArena.c', 'SensorsPack.c', 'SensorsPb.c', 'SensorsSsc.c', 'SensorsRpc.c',
)]
BSD_SOURCES = [PACKAGE / 'Tb710fuSensorsControl.c']
CPP_SOURCES = [PACKAGE / 'Tb710fuSensors.cpp']


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def helper(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def relocate_text_rodata(obj_path):
    """Move __TEXT,__const/__cstring/__literal*/__os_log into __DATA_CONST (0 bytes __PRELINK_TEXT)."""
    data = bytearray(obj_path.read_bytes())
    if struct.unpack_from('<I', data)[0] != 0xfeedfacf:
        raise SystemExit(f'{obj_path}: not a 64-bit Mach-O object')
    ncmds = struct.unpack_from('<I', data, 16)[0]
    off = 32
    rename_map = {
        b'__const': b'__tb_const',
        b'__cstring': b'__tb_cstr',
        b'__literal4': b'__tb_lit4',
        b'__literal8': b'__tb_lit8',
        b'__literal16': b'__tb_lit16',
        b'__os_log': b'__tb_oslog',
        b'__ustring': b'__tb_ustr',
    }
    moved = 0
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from('<II', data, off)
        if cmd == 0x19:
            nsects = struct.unpack_from('<I', data, off + 64)[0]
            for i in range(nsects):
                s = off + 72 + i * 80
                sect = bytes(data[s:s + 16]).rstrip(b'\0')
                seg = bytes(data[s + 16:s + 32]).rstrip(b'\0')
                if seg == b'__TEXT' and sect in rename_map:
                    data[s:s + 16] = rename_map[sect].ljust(16, b'\0')
                    data[s + 16:s + 32] = b'__DATA_CONST'.ljust(16, b'\0')
                    flags = struct.unpack_from('<I', data, s + 64)[0]
                    struct.pack_into('<I', data, s + 64, flags & ~0xff)
                    moved += 1
        off += sz
    if moved:
        obj_path.write_bytes(bytes(data))
    return moved


def compile_command(record, source, output, includes, extra):
    arguments = record['arguments']
    command, replaced, output_seen = [], False, False
    i = 0
    while i < len(arguments):
        v = arguments[i]
        if v == record['file']:
            if not replaced:
                command.append(str(source))
                replaced = True
        elif v == '-o':
            if not output_seen:
                command.extend(['-o', str(output)])
                output_seen = True
            i += 1
        elif v in ('-MF', '-MT', '-MQ', '-MJ'):
            i += 1
        elif v in ('-MD', '-MMD', '-MP'):
            pass
        elif v == '-Xclang' and i + 1 < len(arguments) and arguments[i + 1].startswith('-W'):
            i += 1
        elif v.startswith('-Wno-'):
            command.append(v)
        elif not v.startswith('-W'):
            command.append(v)
        i += 1
    if not replaced:
        raise SystemExit(f'{record["file"]}: compile record missing source')
    if not output_seen:
        command.extend(['-o', str(output)])
    command = ['--target=' + TARGET if v.startswith('--target=') else v for v in command]
    command += ['-Wall', '-Wextra', '-Werror', '-Wno-overriding-option', '-Wno-unused-parameter']
    for inc in includes:
        command += ['-I', str(inc)]
    command += extra
    return command


def invalidate_link(digest):
    records = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
    target = records / 'mach.development.bcm2837.unstripped.noctf'
    stamp = records / '.tb710fu-sensors-link-input.json'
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


def main():
    device = Path(os.environ['UNIXNU_DEVICE']).resolve()
    tree = Path.cwd().resolve()
    catalog = tree / 'components.toml'
    if not catalog.is_symlink():
        raise SystemExit('Expected fixed framework catalog link')
    framework = catalog.resolve().parent
    lock = json.loads((device / 'upstream.lock.json').read_text())
    revision = subprocess.check_output(['git', '-C', str(framework), 'rev-parse', 'HEAD'], text=True).strip()
    if revision != lock['unixnu']['commit']:
        raise SystemExit('Framework revision differs from upstream.lock.json')

    for rec in (RECORD_C, RECORD_CPP, RECORD_BSD):
        if not rec.is_file():
            raise SystemExit(f'{rec} missing; build minimal XNU first')
    c_record = json.loads(RECORD_C.read_text().strip().rstrip(','))
    cpp_record = json.loads(RECORD_CPP.read_text().strip().rstrip(','))
    bsd_record = json.loads(RECORD_BSD.read_text().strip().rstrip(','))

    adapter = helper('tb710fu_ufs_adapter', device / 'scripts/build-tb710fu-ufs-adapter.py')
    target = helper('tb710fu_source_target', framework / 'scripts/kernel_target.py')

    OUT.mkdir(parents=True, exist_ok=True)
    archive = OUT / 'libTb710fuSensors.a'
    archive.unlink(missing_ok=True)
    objects = []
    includes = [PACKAGE, ADSP, POWER, INPUT]

    for src in C_SOURCES:
        obj = OUT / (src.stem + '.o')
        cmd = compile_command(c_record, src, obj, includes,
                              ['-mgeneral-regs-only', '-Wno-implicit-fallthrough'])
        res = subprocess.run(cmd, cwd=c_record['directory'], text=True,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (OUT / (src.stem + '.log')).write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f'{src.name}:\n{res.stdout[-6000:]}')
        relocate_text_rodata(obj)
        target.check_object(obj.read_bytes(), src.name)
        objects.append(obj)

    for src in BSD_SOURCES:
        obj = OUT / (src.stem + '.o')
        cmd = compile_command(bsd_record, src, obj, includes, ['-mgeneral-regs-only'])
        res = subprocess.run(cmd, cwd=bsd_record['directory'], text=True,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (OUT / (src.stem + '.log')).write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f'{src.name}:\n{res.stdout[-6000:]}')
        relocate_text_rodata(obj)
        target.check_object(obj.read_bytes(), src.name)
        objects.append(obj)

    for src in CPP_SOURCES:
        obj = OUT / (src.stem + '.o')
        cmd = adapter.compile_command(cpp_record, src, obj, includes, [])
        cmd = ['--target=' + TARGET if v.startswith('--target=') else v for v in cmd]
        cmd += ['-Wno-unused-parameter', '-Wno-implicit-fallthrough',
                '-Wno-missing-designated-field-initializers', '-Wno-unused-const-variable']
        res = subprocess.run(cmd, cwd=cpp_record['directory'], text=True,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (OUT / (src.stem + '.log')).write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f'{src.name}:\n{res.stdout[-6000:]}')
        relocate_text_rodata(obj)
        target.check_object(obj.read_bytes(), src.name)
        objects.append(obj)

    subprocess.run(['xcrun', 'ar', 'rcs', str(archive), *map(str, objects)], check=True)
    digest = sha(archive)
    if invalidate_link(digest):
        print('TB710FU Sensors archive changed: invalidated XNU link target')
    print(f'TB710FU Sensors archive passed: {archive} ({digest[:12]})')


if __name__ == '__main__':
    sys.exit(main())

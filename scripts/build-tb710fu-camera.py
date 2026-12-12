#!/usr/bin/env python3
"""Build the TB710FU SM8650 Camera + Pure-Kernel Virtual UVC 1.1 archive.

Zero __PRELINK_TEXT (__TEXT) growth: relocates __TEXT,__const / __cstring / __literal*
sections inside every compiled Mach-O object into __DATA_CONST (490 KiB free in 26C5035r).
Verifies every single PAC-signed vtable slot of Tb710fuVirtualUvcController (385 slots)
and Tb710fuVirtualUvcPort (343 slots) against scripts/usb-uvc-26C5035r.json.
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
PACKAGE = DEVICE / 'package/Tb710fuCamera'
A750 = DEVICE / 'package/Tb710fuA750'
OUT = ROOT / 'build/tb710fu-camera'

RECORD_CPP = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
RECORD_BSD = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/crc32.o.json'
TARGET = 'arm64e-apple-ios27.0'

_HC_IOSVC_DECLS = [
    "void free() override;",
    "bool init(OSDictionary *properties = nullptr) override;",
    "IOReturn setProperties(OSObject *properties) override;",
    "bool didTerminate(IOService *provider, IOOptionBits options, bool *defer) override;",
    "void systemWillShutdown(IOOptionBits specifier) override;",
    "void registerService(IOOptionBits options = 0) override;",
    "bool start(IOService *provider) override;",
    "void stop(IOService *provider) override;",
    "bool open(IOService *forClient, IOOptionBits options = 0, void *arg = nullptr) override;",
    "void close(IOService *forClient, IOOptionBits options = 0) override;",
    "bool handleOpen(IOService *forClient, IOOptionBits options, void *arg) override;",
    "void handleClose(IOService *forClient, IOOptionBits options) override;",
    "bool handleIsOpen(const IOService *forClient) const override;",
    "bool terminate(IOOptionBits options = 0) override;",
    "bool matchPropertyTable(OSDictionary *table, SInt32 *score) override;",
    "bool attach(IOService *provider) override;",
    "IOWorkLoop *getWorkLoop() const override;",
    "IOReturn message(UInt32 type, IOService *provider, void *argument = nullptr) override;",
    "void PMstop() override;",
    "IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;",
    "unsigned long maxCapabilityForDomainState(IOPMPowerFlags domainState) override;",
    "unsigned long initialPowerStateForDomainState(IOPMPowerFlags domainState) override;",
    "IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) override;",
    "IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) override;",
]

_PORT_IOSVC_DECLS = [
    "void free() override;",
    "bool init(OSDictionary *properties = nullptr) override;",
    "IOReturn setProperties(OSObject *properties) override;",
    "bool init(IORegistryEntry *from, const IORegistryPlane *inPlane) override;",
    "bool willTerminate(IOService *provider, IOOptionBits options) override;",
    "bool didTerminate(IOService *provider, IOOptionBits options, bool *defer) override;",
    "void systemWillShutdown(IOOptionBits specifier) override;",
    "void registerService(IOOptionBits options = 0) override;",
    "bool start(IOService *provider) override;",
    "void stop(IOService *provider) override;",
    "bool open(IOService *forClient, IOOptionBits options = 0, void *arg = nullptr) override;",
    "void close(IOService *forClient, IOOptionBits options = 0) override;",
    "bool handleOpen(IOService *forClient, IOOptionBits options, void *arg) override;",
    "void handleClose(IOService *forClient, IOOptionBits options) override;",
    "bool handleIsOpen(const IOService *forClient) const override;",
    "IOWorkLoop *getWorkLoop() const override;",
    "IOReturn message(UInt32 type, IOService *provider, void *argument = nullptr) override;",
    "IOReturn setPowerState(unsigned long powerStateOrdinal, IOService *whatDevice) override;",
    "unsigned long maxCapabilityForDomainState(IOPMPowerFlags domainState) override;",
    "unsigned long initialPowerStateForDomainState(IOPMPowerFlags domainState) override;",
    "IOReturn powerStateWillChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) override;",
    "IOReturn powerStateDidChangeTo(IOPMPowerFlags capabilities, unsigned long stateNumber, IOService *whatDevice) override;",
]


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def helper(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def require(cond, msg):
    if not cond:
        raise SystemExit(f'TB710FU Camera ABI check failed: {msg}')


def discriminator(name):
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask
    key = bytes([0xB5, 0xD4, 0xC9, 0xEB, 0x79, 0x10, 0x4A, 0x79, 0x6F, 0xEC, 0x8B, 0x1B, 0x42, 0x87, 0x81, 0xD4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736F6D6570736575 ^ k0, 0x646F72616E646F6D ^ k1, 0x6C7967656E657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)

    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = (len(data) << 56) & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xFF; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xFFFF + 1


def object_layout(data):
    require(struct.unpack_from('<I', data)[0] == 0xfeedfacf, 'not a 64-bit Mach-O object')
    ncmds = struct.unpack_from('<I', data, 16)[0]
    sections, symtab, off = [], None, 32
    for _ in range(ncmds):
        cmd, sz = struct.unpack_from('<II', data, off)
        if cmd == 0x19:
            nsects = struct.unpack_from('<I', data, off + 64)[0]
            for i in range(nsects):
                s = off + 72 + i * 80
                sect = data[s:s + 16].rstrip(b'\0').decode()
                seg = data[s + 16:s + 32].rstrip(b'\0').decode()
                addr, size, foff, _, reloff, nreloc = struct.unpack_from('<QQIIII', data, s + 32)
                sections.append({'sect': sect, 'seg': seg, 'addr': addr, 'size': size,
                                 'foff': foff, 'reloff': reloff, 'nreloc': nreloc})
        elif cmd == 0x2:
            symtab = struct.unpack_from('<IIII', data, off + 8)
        off += sz
    require(symtab is not None, 'object missing LC_SYMTAB')
    symoff, nsyms, stroff, _ = symtab
    symbols = []
    for i in range(nsyms):
        e = symoff + i * 16
        strx, n_type, n_sect, n_desc, n_value = struct.unpack_from('<IBBHQ', data, e)
        name = data[stroff + strx:].split(b'\0', 1)[0].decode()
        symbols.append((name, n_type, n_sect, n_value))
    return sections, symbols


def object_vtable(data, sections, symbols, vt_name, count):
    vt_sym = [s for s in symbols if s[0] == vt_name and (s[1] & 0x0e) == 0x0e]
    require(len(vt_sym) == 1, f'expected unique definition of {vt_name}')
    _, _, sect_ord, vt_val = vt_sym[0]
    sec = sections[sect_ord - 1]
    base_off = vt_val - sec['addr'] + 16  # skip offset-to-top + RTTI
    relocs = {}
    for i in range(sec['nreloc']):
        r_addr, r_word = struct.unpack_from('<iI', data, sec['reloff'] + i * 8)
        r_sym = r_word & 0x00ffffff
        r_ext = (r_word >> 27) & 1
        r_type = (r_word >> 28) & 0xf
        if r_ext and r_type == 11:  # ARM64_RELOC_AUTHENTICATED_POINTER
            relocs[r_addr] = symbols[r_sym][0]
    entries = []
    for i in range(count):
        slot_off = base_off + i * 8
        sym = relocs.get(slot_off)
        word = struct.unpack_from('<Q', data, sec['foff'] + slot_off)[0]
        entries.append((sym, word) if sym is not None else None)
    return entries


def relocate_text_rodata(obj_path):
    """Move __TEXT,__const/__cstring/__literal*/__os_log into __DATA_CONST (0 bytes __PRELINK_TEXT)."""
    data = bytearray(obj_path.read_bytes())
    require(struct.unpack_from('<I', data)[0] == 0xfeedfacf, f'{obj_path}: not Mach-O 64')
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
                    new_sect = rename_map[sect].ljust(16, b'\0')
                    data[s:s + 16] = new_sect
                    data[s + 16:s + 32] = b'__DATA_CONST'.ljust(16, b'\0')
                    flags = struct.unpack_from('<I', data, s + 64)[0]
                    # Clear SECTION_TYPE (low byte) to S_REGULAR (0), keep pure attributes off
                    struct.pack_into('<I', data, s + 64, flags & ~0xff)
                    moved += 1
        off += sz
    if moved:
        obj_path.write_bytes(bytes(data))
    return moved


def defer_constructor(obj, late, init):
    data = bytearray(obj.read_bytes())
    require(struct.unpack_from('<I', data)[0] == 0xfeedfacf, f'{obj}: not Mach-O 64')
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
    require(renamed > 0, f'{obj}: expected eager metaclass constructor section missing')
    require(symtab is not None, f'{obj}: no symbol table')
    symoff, nsyms, stroff, _ = symtab
    external = 0
    for index in range(nsyms):
        entry = symoff + index * 16
        string, n_type = struct.unpack_from('<IB', data, entry)
        name = bytes(data[stroff + string:]).split(b'\0', 1)[0]
        if name == init.encode():
            struct.pack_into('<B', data, entry + 4, n_type | 0x01)
            external += 1
    require(external > 0, f'{obj}: expected deferred constructor {init} missing from symbols')
    late.write_bytes(bytes(data))


def emit_class_header(abi_cls, iosvc_decls):
    cls = abi_cls['class']
    base_slots = abi_cls['base_slots']
    slots = abi_cls['slots']
    methods = {int(k): v for k, v in abi_cls['methods'].items()}
    macros = {int(k): v for k, v in abi_cls.get('macros', {}).items()}
    lines = []
    for slot, macro in sorted(macros.items()):
        lines.append(f'#define {macro} {methods[slot]["name"]}')
    lines.append(f'class {cls} : public IOService {{')
    lines.append(f'    OSDeclareAbstractStructors({cls})')
    lines.append(f'    unsigned char originalPrivate[{abi_cls["instance_size"]} - sizeof(IOService)];')
    lines.append('public:')
    for decl in iosvc_decls:
        lines.append(f'    {decl}')
    for i in range(base_slots, len(slots)):
        m = methods[i]
        qual = ' const' if m.get('const') else ''
        lines.append(f'    virtual {m["returns"]} {m["name"]}({m["parameters"]}){qual};')
    lines.append('};')
    lines.append(f'static_assert(sizeof({cls}) == {abi_cls["instance_size"]}, "{cls} instance size");')
    return '\n'.join(lines) + '\n'


def compile_bsd_command(record, source, output, includes):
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
    require(replaced, f'{record["file"]}: compile record missing source')
    if not output_seen:
        command.extend(['-o', str(output)])
    command = ['--target=' + TARGET if v.startswith('--target=') else v for v in command]
    command += ['-Wall', '-Wextra', '-Werror', '-Wno-overriding-option', '-Wno-unused-parameter', '-mgeneral-regs-only']
    for inc in includes:
        command += ['-I', str(inc)]
    return command


def invalidate_link(digest):
    records = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837'
    target = records / 'mach.development.bcm2837.unstripped.noctf'
    stamp = records / '.tb710fu-camera-link-input.json'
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
    require(catalog.is_symlink(), 'Expected fixed framework catalog symlink')
    framework = catalog.resolve().parent
    lock = json.loads((device / 'upstream.lock.json').read_text())
    revision = subprocess.check_output(['git', '-C', str(framework), 'rev-parse', 'HEAD'], text=True).strip()
    require(revision == lock['unixnu']['commit'], 'Framework revision differs from upstream.lock.json')

    fixture = json.loads((device / 'scripts/usb-uvc-26C5035r.json').read_text())
    require(fixture['kernelcache_sha256'] == lock['kernelcache_sha256'],
            'usb-uvc-26C5035r.json kernelcache_sha256 differs from upstream.lock.json')
    slide = int(fixture['collection_slide'], 16)

    for rec in (RECORD_CPP, RECORD_BSD):
        require(rec.is_file(), f'{rec} missing; build minimal XNU first')
    cpp_record = json.loads(RECORD_CPP.read_text().strip().rstrip(','))
    bsd_record = json.loads(RECORD_BSD.read_text().strip().rstrip(','))

    adapter = helper('tb710fu_ufs_adapter', device / 'scripts/build-tb710fu-ufs-adapter.py')
    target = helper('tb710fu_source_target', framework / 'scripts/kernel_target.py')

    OUT.mkdir(parents=True, exist_ok=True)
    archive = OUT / 'libTb710fuCamera.a'
    archive.unlink(missing_ok=True)

    # 1. Emit verified IOUSBHostFamily ABI header
    header = (
        '// Generated from scripts/usb-uvc-26C5035r.json; opaque IOUSBHostFamily ABI only.\n'
        '#pragma once\n'
        '#include <IOKit/IOService.h>\n'
        '#include <IOKit/IOMemoryDescriptor.h>\n'
        '#include <stdint.h>\n\n'
        + emit_class_header(fixture['controller'], _HC_IOSVC_DECLS)
        + '\n'
        + emit_class_header(fixture['port'], _PORT_IOSVC_DECLS)
        + '''
extern "C" {
void *uvc_req_get_pipe(const void *req) __asm__("__ZNK17AppleUSBIORequest7getPipeEv");
IOService *uvc_req_get_device(const void *req) __asm__("__ZNK17AppleUSBIORequest9getDeviceEv");
void uvc_req_complete(void *req) __asm__("__ZN17AppleUSBIORequest8completeEv");
IOMemoryDescriptor *uvc_req_get_buffer(const void *req) __asm__("__ZNK17AppleUSBIORequest9getBufferEv");
uint32_t uvc_req_get_io_length(const void *req) __asm__("__ZNK17AppleUSBIORequest11getIOLengthEv");
const void *uvc_req_get_setup(const void *req) __asm__("__ZNK17AppleUSBIORequest10getRequestEv");
void uvc_req_set_status(void *req, IOReturn status) __asm__("__ZN17AppleUSBIORequest9setStatusEi");
void uvc_req_set_bytes_transferred(void *req, uint32_t bytes) __asm__("__ZN17AppleUSBIORequest19setBytesTransferredEj");
void uvc_req_set_timestamp(void *req, uint64_t ts) __asm__("__ZN17AppleUSBIORequest12setTimeStampEy");
uint16_t uvc_dev_get_address(const IOService *dev) __asm__("__ZNK15IOUSBHostDevice10getAddressEv");
void *uvc_pipe_create(const void *epDesc, const void *cfgDesc, AppleUSBHostController *hc,
                      IOService *dev, IOService *iface, uint8_t speed, uint16_t addr)
    __asm__("__ZN13IOUSBHostPipe24withDescriptorsAndOwnersEPKN11StandardUSB18EndpointDescriptorEPKNS0_23ConfigurationDescriptorEP22AppleUSBHostControllerP15IOUSBHostDeviceP18IOUSBHostInterfaceht");
const void *uvc_pipe_get_ep_desc(void *pipe, uint32_t options)
    __asm__("__ZN13IOUSBHostPipe21getEndpointDescriptorENS_29tGetEndpointDescriptorOptionsE");
IOReturn uvc_port_reset(IOService *port, uint32_t delayMs, uint32_t reason)
    __asm__("__ZN16AppleUSBHostPort5resetEjNS_37AppleUSBHostPortTerminateDeviceReasonE");
}
'''
    )
    (OUT / 'OriginalUsbUvcABI.h').write_text(header)

    includes = [OUT, PACKAGE, A750, tree / '.cache/xnu-work/osfmk', tree / '.cache/xnu-work/libkern']

    def compile_cpp(src, obj):
        cmd = adapter.compile_command(cpp_record, src, obj, includes, [])
        cmd = ['--target=' + TARGET if v.startswith('--target=') else v for v in cmd]
        cmd += ['-Wno-unused-parameter', '-Wno-missing-designated-field-initializers',
                '-Wno-unused-const-variable', '-Wno-overloaded-virtual',
                '-Wno-suggest-override', '-Wno-suggest-destructor-override']
        res = subprocess.run(cmd, cwd=cpp_record['directory'], text=True,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (OUT / (src.stem + '.log')).write_text(res.stdout)
        if res.returncode:
            raise SystemExit(f'{src.name}:\n{res.stdout[-6000:]}')
        target.check_object(obj.read_bytes(), src.name)

    # 2. Compile Tb710fuVirtualUvc.cpp and strictly verify every PAC vtable slot
    uvc_obj = OUT / 'Tb710fuVirtualUvc.o'
    compile_cpp(PACKAGE / 'Tb710fuVirtualUvc.cpp', uvc_obj)

    raw = uvc_obj.read_bytes()
    sections, symbols = object_layout(raw)
    bindings = {sym: int(va_s, 16) + slide for sym, va_s in fixture['helpers'].items()}

    for key, sub_vt, sub_prefixes in (
        ('controller', '__ZTV27Tb710fuVirtualUvcController',
         ('__ZN27Tb710fuVirtualUvcController', '__ZNK27Tb710fuVirtualUvcController')),
        ('port', '__ZTV21Tb710fuVirtualUvcPort',
         ('__ZN21Tb710fuVirtualUvcPort', '__ZNK21Tb710fuVirtualUvcPort')),
    ):
        c = fixture[key]
        base_cls = c['class']
        base_tag = f'{len(base_cls)}{base_cls}'
        base_slots = c['base_slots']
        slots = [(int(t, 16), int(d, 16)) for t, d in c['slots']]
        pure = set(c['pure_slots'])

        for sym, va_s in c['bindings'].items():
            # Skip data symbols (gMetaClass / vtable): metaclasses are resolved dynamically at runtime!
            if sym.endswith('10gMetaClassE') or sym.startswith('__ZTV'):
                continue
            bindings[sym] = int(va_s, 16) + slide

        entries = object_vtable(raw, sections, symbols, sub_vt, len(slots))
        require(all(entries), f'{sub_vt}: missing entries in {len(slots)}-slot vtable')
        for i, (name, word) in enumerate(entries):
            require(
                (word >> 63) and ((word >> 48) & 1) and ((word >> 49) & 3) == 0 and ((word >> 32) & 0xFFFF) == slots[i][1],
                f'{sub_vt} slot {i} ({name}) PAC diversity mismatch: want {slots[i][1]:#x}',
            )
            if base_tag in name:
                require(i not in pure, f'{sub_vt} slot {i} ({name}) must override pure virtual slot')
                require(bindings.setdefault(name, slots[i][0] + slide) == slots[i][0] + slide,
                        f'{name}: inconsistent original target address')
            elif not name.startswith(sub_prefixes):
                require(i < base_slots, f'{sub_vt} slot {i} ({name}) must be inherited from IOService')

        override_by_sym = {orig_sym: slots[idx][0] + slide for idx, orig_sym in c['ioservice_overrides']}
        for idx, _ in c['ioservice_overrides']:
            if idx in (0, 1, 7):
                continue
            name = entries[idx][0]
            require(base_tag in name or name.startswith(sub_prefixes),
                    f'{sub_vt} slot {idx} ({name}) must reach {base_cls} override')

        slot_by_div = {d: i for i, (_, d) in enumerate(slots)}
        undef_base = {n for n, nt, _, _ in symbols if (nt & 0x0e) == 0 and base_tag in n}
        for name in sorted(undef_base - set(bindings)):
            require(not name.endswith('10gMetaClassE') and not name.startswith('__ZTV'),
                    f'unexpected data symbol reference {name}')
            if name in override_by_sym:
                bindings[name] = override_by_sym[name]
                continue
            slot = slot_by_div.get(discriminator(name[1:]))
            require(slot is not None and slot not in pure, f'{name}: unresolved {base_cls} concrete slot')
            bindings[name] = slots[slot][0] + slide

    # 3. Emit CODE-ONLY BTI/B adapter stubs + .original collection addresses (XnuPrelink relocate_original_stubs)
    asm_text = '.section __TEXT_EXEC,__text,regular,pure_instructions\n.p2align 2\n'
    asm_addr = ''
    for name, va in sorted(bindings.items()):
        asm_addr += f'.globl {name}.original\n.set {name}.original, {va:#x}\n'
        asm_text += f'.globl {name}\n{name}:\n bti c\n b {name}.original\n'
    (OUT / 'uvc-bindings.S').write_text(asm_text)
    (OUT / 'uvc-addresses.S').write_text(asm_addr)

    sdk = subprocess.check_output(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
    asm_objs = []
    for stem in ('uvc-bindings', 'uvc-addresses'):
        o = OUT / f'{stem}.o'
        subprocess.run(['xcrun', 'clang', '-target', TARGET, '-mkernel', '-isysroot', sdk,
                        '-c', str(OUT / f'{stem}.S'), '-o', str(o)], check=True)
        target.check_object(o.read_bytes(), f'{stem}.o')
        asm_objs.append(o)

    uvc_late = OUT / 'Tb710fuVirtualUvc.late.o'
    defer_constructor(uvc_obj, uvc_late, '__GLOBAL__sub_I_Tb710fuVirtualUvc.cpp')
    relocate_text_rodata(uvc_late)
    target.check_object(uvc_late.read_bytes(), 'Tb710fuVirtualUvc.late.o')

    # 4. Compile Tb710fuCamera.cpp and Tb710fuCameraControl.c
    cam_obj = OUT / 'Tb710fuCamera.o'
    compile_cpp(PACKAGE / 'Tb710fuCamera.cpp', cam_obj)
    relocate_text_rodata(cam_obj)
    target.check_object(cam_obj.read_bytes(), 'Tb710fuCamera.o')

    ctl_obj = OUT / 'Tb710fuCameraControl.o'
    ctl_cmd = compile_bsd_command(bsd_record, PACKAGE / 'Tb710fuCameraControl.c', ctl_obj, [PACKAGE])
    res = subprocess.run(ctl_cmd, cwd=bsd_record['directory'], text=True,
                         stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    (OUT / 'Tb710fuCameraControl.log').write_text(res.stdout)
    if res.returncode:
        raise SystemExit(f'Tb710fuCameraControl.c:\n{res.stdout[-6000:]}')
    relocate_text_rodata(ctl_obj)
    target.check_object(ctl_obj.read_bytes(), 'Tb710fuCameraControl.o')

    objects = [cam_obj, ctl_obj, uvc_late, *asm_objs]
    subprocess.run(['xcrun', 'ar', 'rcs', str(archive), *map(str, objects)], check=True)
    digest = sha(archive)
    if invalidate_link(digest):
        print('TB710FU Camera archive changed: invalidated XNU link target')
    print(f'TB710FU Camera archive passed: {archive} ({digest[:12]}, '
          f'{len(fixture["controller"]["slots"])} HC + {len(fixture["port"]["slots"])} Port PAC slots verified)')


if __name__ == '__main__':
    sys.exit(main())

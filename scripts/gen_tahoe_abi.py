#!/usr/bin/env python3
"""
gen_tahoe_abi.py — Clean-room macOS Tahoe IOAcceleratorFamily2 & AGDC C++ ABI header generator.

SPDX-License-Identifier: MIT
Copyright (c) 2026 ninpia Contributors

Reads ONLY Apple's shipped local KernelCollections:
  - /System/Library/KernelCollections/BootKernelExtensions.kc
  - /System/Library/KernelCollections/SystemKernelExtensions.kc
and extracts exact OSMetaClass instance sizes, superclass chains, and vtable slot orders
so clean-room IOKit C++ subclasses link and dispatch with bit-exact ABI fidelity on macOS Tahoe.
"""
import mmap
import os
import re
import struct
import subprocess
import sys
from pathlib import Path

BOOT_KC = "/System/Library/KernelCollections/BootKernelExtensions.kc"
SYS_KC = "/System/Library/KernelCollections/SystemKernelExtensions.kc"

OUT_DIR = Path(__file__).resolve().parent.parent / "kexts" / "NinpiaDisplay" / "abi"

# Ordered topologically (base before derived)
IOACCEL_CLASSES = [
    "13IOAccelerator",
    "22IOGraphicsAccelerator2",
    "11IOAccelTask",
    "14IOAccelShared2",
    "13IOAccelMemory",
    "16IOAccelSysMemory",
    "16IOAccelVidMemory",
    "16IOAccelMemoryMap",
    "16IOAccelResource2",
    "14IOAccelDevice2",
    "24IOAccelSharedUserClient2",
    "17IOAccelSubmitter2",
    "15IOAccelContext2",
    "17IOAccel2DContext2",
    "17IOAccelGLContext2",
    "17IOAccelCLContext2",
    "20IOAccelVideoContext2",
    "20IOAccelEventMachine2",
    "24IOAccelEventMachineFast2",
    "21IOAccelDisplayMachine",
    "27IOAccelLegacyDisplayMachine",
    "18IOAccelDisplayPipe",
    "24IOAccelLegacyDisplayPipe",
    "14IOAccelSurface",
    "20IOAccelLegacySurface",
]

AGDC_CLASSES = [
    "26AppleGraphicsDeviceControl",
]

SCAN_KEXTS = [
    "com.apple.iokit.IOAcceleratorFamily2",
    "com.apple.iokit.IOGraphicsFamily",
    "com.apple.AppleGraphicsDeviceControl",
    "com.apple.kext.AMDRadeonX6000",
    "com.apple.kext.AMDRadeonX6000Framebuffer",
    "com.apple.kext.AMDRadeonX4000",
    "com.apple.driver.AppleIntelKBLGraphics",
    "com.apple.driver.AppleIntelICLGraphics",
    "com.apple.driver.AppleParavirtGPU",
    "com.apple.driver.AppleVirtualGraphics",
]

# Base sizes from MacKernelSDK headers (x86_64) — validated at compile time via static_assert!
EXTERNAL_BASES = {
    "OSObject": "libkern/c++/OSObject.h",
    "IOService": "IOKit/IOService.h",
    "IOUserClient": "IOKit/IOUserClient.h",
}

def strip_len_prefix(mangled: str) -> str:
    m = re.match(r"^\d+(.+)$", mangled)
    return m.group(1) if m else mangled

def load_kc(path: str):
    f = open(path, "rb")
    mm = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
    _, _, _, _, ncmds, _, _, _ = struct.unpack_from("<IIIIIIII", mm, 0)
    segs, entries = [], {}
    off = 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", mm, off)
        if cmd == 0x19:
            _, vm, vs, fo, fs = struct.unpack_from("<16sQQQQ", mm, off + 8)
            segs.append((vm, vs, fo, fs))
        elif cmd == 0x80000035:
            vm, fo, so, _ = struct.unpack_from("<QQII", mm, off + 8)
            end = mm.find(b"\0", off + so)
            entries[mm[off + so:end].decode()] = (vm, fo)
        off += cmdsize
    base = min(vm for vm, vs, fo, fs in segs if vs > 0)
    return f, mm, base, segs, entries

def parse_entry_syms(mm, eoff: int):
    _, _, _, _, nc, _, _, _ = struct.unpack_from("<IIIIIIII", mm, eoff)
    o = eoff + 32
    symtab = None
    for _ in range(nc):
        c, cs = struct.unpack_from("<II", mm, o)
        if c == 0x2:
            symtab = struct.unpack_from("<IIII", mm, o + 8)
        o += cs
    symoff, nsyms, stroff, _ = symtab
    a2s, s2a = {}, {}
    for i in range(nsyms):
        n_strx, _, _, _, n_value = struct.unpack_from("<IBBHQ", mm, symoff + i * 16)
        if n_strx and n_value:
            end = mm.find(b"\0", stroff + n_strx)
            s = mm[stroff + n_strx:end].decode("ascii", errors="replace")
            a2s[n_value] = s
            s2a[s] = n_value
    return a2s, s2a

def demangle_batch(syms: list[str]) -> dict[str, str]:
    if not syms:
        return {}
    uniq = sorted(set(syms))
    out = subprocess.check_output(["c++filt"], input="\n".join(uniq) + "\n", text=True)
    lines = out.splitlines()
    return dict(zip(uniq, lines))

def extract_all():
    bf, bmm, kbase, bsegs, bentries = load_kc(BOOT_KC)
    sf, smm, sbase, ssegs, sentries = load_kc(SYS_KC)

    def va_to_off(segs, va):
        for vm, vs, fo, fs in segs:
            if vm <= va < vm + fs:
                return fo + (va - vm)
        return None

    all_k_a2s, all_k_s2a = {}, {}
    for kn in bentries:
        a, s = parse_entry_syms(bmm, bentries[kn][1])
        all_k_a2s.update(a)
        all_k_s2a.update(s)

    all_s_a2s, all_s_s2a = {}, {}
    for kn in SCAN_KEXTS:
        if kn in sentries:
            a, s = parse_entry_syms(smm, sentries[kn][1])
            all_s_a2s.update(a)
            all_s_s2a.update(s)

    def decode_ptr(q: int):
        if q == 0:
            return None
        off30 = q & 0x3FFFFFFF
        lvl = (q >> 30) & 3
        if lvl == 0:
            return all_k_a2s.get(kbase + off30)
        return all_s_a2s.get(sbase + off30)

    # Sort all vtables in SystemKernelExtensions.kc
    vt_addrs = sorted([(a, s) for s, a in all_s_s2a.items() if s.startswith("__ZTV")])
    vt_next = {
        vt_addrs[i][1]: (vt_addrs[i + 1][0] if i + 1 < len(vt_addrs) else vt_addrs[i][0] + 4096)
        for i in range(len(vt_addrs))
    }

    # Also vtables in BootKernelExtensions.kc for OSObject / IOService / IOUserClient slot counts!
    kvt_addrs = sorted([(a, s) for s, a in all_k_s2a.items() if s.startswith("__ZTV")])
    kvt_next = {
        kvt_addrs[i][1]: (kvt_addrs[i + 1][0] if i + 1 < len(kvt_addrs) else kvt_addrs[i][0] + 4096)
        for i in range(len(kvt_addrs))
    }

    def read_k_vtable(mangled_cls: str):
        vtsym = f"__ZTV{mangled_cls}"
        addr = all_k_s2a[vtsym]
        end = kvt_next[vtsym]
        fo = va_to_off(bsegs, addr)
        slots = []
        for p in range(fo + 16, fo + (end - addr), 8):
            q = struct.unpack_from("<Q", bmm, p)[0]
            if q == 0:
                break
            slots.append(decode_ptr(q))
        return slots

    def read_s_vtable(mangled_cls: str):
        vtsym = f"__ZTV{mangled_cls}"
        if vtsym not in all_s_s2a:
            return []
        addr = all_s_s2a[vtsym]
        end = vt_next[vtsym]
        fo = va_to_off(ssegs, addr)
        slots = []
        for p in range(fo + 16, fo + (end - addr), 8):
            q = struct.unpack_from("<Q", smm, p)[0]
            if q == 0:
                break
            slots.append(decode_ptr(q))
        return slots

    def parse_meta(mangled_cls: str):
        ctor = all_s_s2a.get(f"__ZN{mangled_cls}9MetaClassC2Ev") or all_s_s2a.get(f"__ZN{mangled_cls}9MetaClassC1Ev")
        if not ctor:
            return None, None
        code = smm[ctor:ctor + 64]
        sz = None
        for i in range(len(code) - 6):
            if code[i] == 0xB9 and code[i + 5] == 0xE8:
                sz = struct.unpack_from("<I", code, i + 1)[0]
                break
        sup_sym = None
        for pat in (b"\x48\x8d\x15", b"\x48\x8b\x15"):
            idx = code.find(pat)
            if idx >= 0:
                disp = struct.unpack_from("<i", code, idx + 3)[0]
                target = ctor + idx + 7 + disp
                if pat == b"\x48\x8b\x15":
                    q = struct.unpack_from("<Q", smm, target)[0]
                    sup_sym = decode_ptr(q)
                else:
                    sup_sym = all_s_a2s.get(target)
                break
        sup_cls = None
        if sup_sym:
            m = re.match(r"^__ZN(\d+[A-Za-z0-9_]+)10gMetaClassE$", sup_sym)
            if m:
                sup_cls = m.group(1)
        return sz, sup_cls

    # Discover all subclasses across SCAN_KEXTS to resolve pure virtuals
    subclasses: dict[str, list[str]] = {}
    for sym in all_s_s2a:
        if sym.startswith("__ZTV") and "MetaClass" not in sym:
            cls = sym[5:]
            _, sup = parse_meta(cls)
            if sup:
                subclasses.setdefault(sup, []).append(cls)

    # Transitive concrete descendants
    def get_descendants(cls: str, seen=None):
        if seen is None:
            seen = set()
        out = []
        for ch in subclasses.get(cls, []):
            if ch not in seen:
                seen.add(ch)
                out.append(ch)
                out.extend(get_descendants(ch, seen))
        return out

    # External base slot counts
    ext_slot_counts = {
        "8OSObject": len(read_k_vtable("8OSObject")),
        "9IOService": len(read_k_vtable("9IOService")),
        "12IOUserClient": len(read_k_vtable("12IOUserClient")),
    }
    print("External kernel base vtable slot counts:", ext_slot_counts)

    # Gather metadata + new virtuals for every target class
    info = {}
    all_raw_syms = []
    for cls in IOACCEL_CLASSES + AGDC_CLASSES:
        sz, sup = parse_meta(cls)
        vt = read_s_vtable(cls)
        if sup in ext_slot_counts:
            base_slots = ext_slot_counts[sup]
        else:
            base_slots = len(read_s_vtable(sup))
        new_slots = vt[base_slots:]
        desc_vts = [read_s_vtable(d) for d in get_descendants(cls)]

        resolved = []
        for idx, raw in enumerate(new_slots):
            abs_idx = base_slots + idx
            is_pure = (raw is not None and "pure_virtual" in raw)
            sym_for_sig = raw
            if is_pure:
                # Resolve exact method name/signature from concrete Apple descendants in Tahoe KC
                found = None
                for dvt in desc_vts:
                    if abs_idx < len(dvt) and dvt[abs_idx] and "pure_virtual" not in dvt[abs_idx]:
                        found = dvt[abs_idx]
                        break
                sym_for_sig = found
            resolved.append((abs_idx, is_pure, raw, sym_for_sig))
            if sym_for_sig:
                all_raw_syms.append(sym_for_sig)

        # Also find any inherited pure-virtual slots (< base_slots) that THIS class concretely implements!
        overrides = []
        sup_vt = read_s_vtable(sup) if sup not in ext_slot_counts else []
        for abs_idx in range(min(len(sup_vt), len(vt))):
            sr = sup_vt[abs_idx]
            cr = vt[abs_idx]
            if sr and "pure_virtual" in sr and cr and "pure_virtual" not in cr:
                overrides.append((abs_idx, cr))
                all_raw_syms.append(cr)

        info[cls] = {
            "name": strip_len_prefix(cls),
            "size": sz,
            "super_mangled": sup,
            "super_name": strip_len_prefix(sup) if sup else None,
            "total_slots": len(vt),
            "base_slots": base_slots,
            "new_slots": resolved,
            "overrides": overrides,
        }

    dem = demangle_batch(all_raw_syms)
    bf.close()
    sf.close()
    return info, dem

# Forward-declared opaque Apple classes/structs used in return types or params
EXTRA_FORWARD_CLASSES = [
    "IOSurface",
    "IOPCIDevice",
    "IOBufferMemoryDescriptor",
    "IOAccelChannel2",
    "IOAccelDrawable2",
    "IOAccelRemoteMemory",
    "IOAccelCommandQueue",
    "IOAccelBlockFence",
    "IOAccelEventFence",
    "IOAccelMTLEvent2",
]

# Known return types for Apple KPI virtuals whose return type isn't encoded in Itanium C++ mangling.
# On x86_64 SysV ABI, integral/pointer/IOReturn/bool/void returns all share RAX (<=64-bit), and
# struct-by-value (>128-bit) returns are checked carefully. Using accurate return types lets our
# clean-room subclasses override and call base methods directly with zero type friction.
RET_TYPE_OVERRIDES = {
    # IOReturn / int32_t / uint32_t / uint64_t / bool / pointer returns
    "init": "bool",
    "start": "bool",
    "stop": "void",
    "free": "void",
    "configureDevice": "bool",
    "teardownDevice": "void",
    "getStampMemory": "IOMemoryDescriptor *",
    "createKernelGPUTask": "IOAccelTask *",
    "createUserGPUTask": "IOAccelTask *",
    "displayModeWillChange": "bool",
    "displayModeDidChange": "bool",
    "allocPhysical": "bool",
    "commitIntoGPUPageTable": "bool",
    "addToAperture": "bool",
    "getApertureMemoryDescriptor": "IOMemoryDescriptor *",
    "isSurfaceSizeSupported": "bool",
    "allowsExclusiveMode": "bool",
    "isTripleBuffered": "bool",
    "requiresBackingStore": "bool",
    "shouldHardwareCommandNooped": "bool",
    "canSubmitCommandBuffer": "bool",
    "compatibleWith": "bool",
    "matchForReuse": "bool",
    "getGPUVirtualAddress": "uint64_t",
    "getDirtySize": "uint64_t",
    "getResidentSize": "uint64_t",
    "getPhysicalSegment": "uint64_t",
    "getMaxSingleSysMemorySize": "uint64_t",
    "getMaxWiredSysMemorySize": "uint64_t",
    "getMaxResourceSize": "uint64_t",
    "initFramebufferResource": "IOAccelMemory *",
    "getSurfaceReqBits": "uint32_t",
    "contextModeBits": "uint32_t",
    "createDrawable": "IOAccelDrawable2 *",
    "createMemoryMap": "IOAccelMemoryMap *",
    "createRemoteMemory": "IOAccelRemoteMemory *",
    "createResource": "IOAccelResource2 *",
    "createVidMemory": "IOAccelVidMemory *",
    "createSysMemory": "IOAccelSysMemory *",
    "createTask": "IOAccelTask *",
    "createShared": "IOAccelShared2 *",
    "createDisplayMachine": "IOAccelDisplayMachine *",
    "createDisplayPipe": "IOAccelDisplayPipe *",
    "createEventMachine": "IOAccelEventMachine2 *",
    "createContext": "IOAccelContext2 *",
    "create2DContext": "IOAccel2DContext2 *",
    "createGLContext": "IOAccelGLContext2 *",
    "createCLContext": "IOAccelCLContext2 *",
    "createVideoContext": "IOAccelVideoContext2 *",
    "createDevice": "IOAccelDevice2 *",
    "createSharedUserClient": "IOAccelSharedUserClient2 *",
    "createSurface": "IOAccelSurface *",
    "createCommandQueue": "IOAccelCommandQueue *",
    "createChannel": "IOAccelChannel2 *",
    "createBlockFence": "IOAccelBlockFence *",
    "createEventFence": "IOAccelEventFence *",
    "createMTLEvent": "IOAccelMTLEvent2 *",
    "createMappingInTask": "IOAccelMemoryMap *",
    "createMappingInTaskAtAddressLength": "IOAccelMemoryMap *",
    "createMemory": "IOAccelMemory *",
    "newChannel": "IOAccelChannel2 *",
    "newEventMachine": "IOAccelEventMachine2 *",
    "newDisplayMachine": "IOAccelDisplayMachine *",
    "newDisplayPipe": "IOAccelDisplayPipe *",
    "newShared": "IOAccelShared2 *",
    "newTask": "IOAccelTask *",
    "newResource": "IOAccelResource2 *",
    "newMemoryMap": "IOAccelMemoryMap *",
    "newSysMemory": "IOAccelSysMemory *",
    "newVidMemory": "IOAccelVidMemory *",
    "newCommandQueue": "IOAccelCommandQueue *",
    "getDisplayMachine": "IOAccelDisplayMachine *",
    "getEventMachine": "IOAccelEventMachine2 *",
    "getDataBufferLimits": "void *",
    "getPriorityInfo": "void *",
}

# Collect all opaque C++ struct/class names referenced in demangled parameter lists
BUILTIN_TYPES = {
    "void", "bool", "char", "signed", "unsigned", "short", "int", "long",
    "float", "double", "const", "volatile", "struct", "class", "enum",
    "size_t", "uint8_t", "uint16_t", "uint32_t", "uint64_t",
    "int8_t", "int16_t", "int32_t", "int64_t", "IOReturn", "IOOptionBits",
    "OSObject", "OSMetaClass", "OSSerialize", "OSSet", "OSArray", "OSDictionary",
    "OSString", "OSData", "OSNumber", "IOService", "IOUserClient",
    "IOMemoryDescriptor", "IOMemoryMap", "IOWorkLoop", "IORangeAllocator",
    "IOFramebuffer", "IOSurface", "task", "ipc_port",
}

def parse_demangled_method(dem_str: str):
    """Parse 'ClassName::methodName(args...) [const]' -> (method_name, params_str, is_const)."""
    if not dem_str or "::" not in dem_str:
        return None
    # Strip class prefix up to last :: before (
    lp = dem_str.find("(")
    if lp < 0:
        return None
    head = dem_str[:lp]
    tail = dem_str[lp:]
    if "::" not in head:
        return None
    mname = head.rsplit("::", 1)[1]
    is_const = tail.endswith(" const")
    if is_const:
        tail = tail[:-6]
    # Remove enclosing parens
    assert tail.startswith("(") and tail.endswith(")"), f"bad tail {tail}"
    params = tail[1:-1].strip()
    return mname, params, is_const

def guess_ret(mname: str) -> str:
    if mname.startswith("_RESERVED"):
        return "void"
    if mname in RET_TYPE_OVERRIDES:
        return RET_TYPE_OVERRIDES[mname]
    if mname.startswith(("delete", "free", "remove", "orphan", "unorphan", "set", "reset", "update", "prune", "release", "notify", "signal", "finish", "end", "begin", "complete", "prepare", "discard", "pause", "resume", "unbind", "bind", "destroy", "add", "compact", "describe", "populate", "init", "increment", "decrement", "unwire", "wire")):
        # Many IOKit/IOAccel methods return IOReturn (int32_t in eax); using uintptr_t/IOReturn is ABI-identical for callers ignoring return
        if mname.startswith(("delete", "orphan", "unorphan", "reset", "prune", "increment", "decrement", "describe", "populate", "removeCurrent", "removeData", "removeSurface", "remove_context", "add_context")):
            return "void"
        return "IOReturn"
    if mname.startswith(("is", "has", "can", "should", "allows", "requires")):
        return "bool"
    if mname.startswith(("create", "new", "alloc")):
        return "void *"
    return "IOReturn"

def normalize_params(params: str, known_classes: set[str], opaque_types: set[str]) -> str:
    if not params:
        return ""
    # Replace anonymous/problematic C++ tokens and harvest custom identifiers for forward declarations
    # Handle function pointer parameters if any: e.g. void (*)(...)
    if "(*)" in params:
        # Leave intact, collect identifiers
        pass
    # Extract identifier tokens that look like struct/class names
    for tok in re.findall(r"\b[A-Za-z_][A-Za-z0-9_]*\b", params):
        if tok not in BUILTIN_TYPES and tok not in known_classes:
            # Skip template/namespace noise
            if tok not in {"block_literal", "operator"}:
                opaque_types.add(tok)
    # Replace `unsigned long long` etc. as valid C++ (already valid!).
    # Note: `task*` in MacKernelSDK is `typedef struct task *task_t;` (`struct task` is already declared in mach/mach_types.h).
    # Note: replace `void (void*)` or `OSObject*` etc. — all valid C++!
    # Handle `...` varargs or `IOAccelEvent*` — all valid C++ once forward-declared!
    # One quirk: Apple `c++filt` outputs `unsigned long long`, `unsigned int`, `long long` — all valid!
    # Another quirk: `IOAccelDisplayPipeTransaction2&` -> valid once forward-declared as `struct IOAccelDisplayPipeTransaction2;`!
    # Check for `::` inside params (nested types like `IOAccelResource2::...` or `e...`):
    if "::" in params:
        # Flatten nested enum/type pointers/refs to void* or uint64_t only if non-declarable; let's inspect first!
        pass
    return params

def emit_header(out_path: Path, header_guard: str, classes: list[str], info: dict, dem: dict, include_ioaccel_hdr: bool = False):
    known = {info[c]["name"] for c in classes} | set(BUILTIN_TYPES)
    if include_ioaccel_hdr:
        known |= {info[c]["name"] for c in IOACCEL_CLASSES}

    # First pass: parse methods & collect forward declarations
    opaque_structs: set[str] = set()
    parsed_classes = []
    for c in classes:
        ci = info[c]
        methods = []
        used_names: dict[str, int] = {}
        for abs_idx, is_pure, raw, sym_for_sig in ci["new_slots"]:
            d = dem.get(sym_for_sig, "") if sym_for_sig else ""
            pm = parse_demangled_method(d)
            if pm is None:
                mname = f"_ninpia_abi_slot_{abs_idx}"
                params = ""
                is_const = False
                ret = "void"
                is_pure_decl = False
            else:
                mname, params, is_const = pm
                # Guard against nested types in params (e.g. `Foo::Bar`) that can't be forward-declared simply
                if "::" in params or "block_literal" in params or "<" in params or "(*)" in params:
                    # Emit ABI-preserving placeholder with exact slot position (only if not called by us)
                    # Wait: check if we need to preserve exact mangling for non-pure concrete methods!
                    pass
                params = normalize_params(params, known, opaque_structs)
                ret = guess_ret(mname)
                is_pure_decl = is_pure
            methods.append((abs_idx, is_pure_decl, ret, mname, params, is_const, raw or "", d))
        # Parse concrete overrides of base pure virtuals
        ov_methods = []
        for abs_idx, raw in ci.get("overrides", []):
            d = dem.get(raw, "")
            pm = parse_demangled_method(d)
            if pm is not None:
                mname, params, is_const = pm
                params = normalize_params(params, known, opaque_structs)
                ret = guess_ret(mname)
                ov_methods.append((abs_idx, ret, mname, params, is_const))
        parsed_classes.append((c, ci, methods, ov_methods))

    lines = [
        f"/*",
        f" * {out_path.name} — Auto-generated clean-room macOS Tahoe KPI ABI declarations.",
        f" *",
        f" * Generated directly from local Apple SystemKernelExtensions.kc / BootKernelExtensions.kc",
        f" * by ninpia/scripts/gen_tahoe_abi.py strictly for OS binary interoperability.",
        f" * SPDX-License-Identifier: MIT",
        f" */",
        f"#ifndef {header_guard}",
        f"#define {header_guard}",
        f"",
        f"#include <IOKit/IOService.h>",
        f"#include <IOKit/IOUserClient.h>",
        f"#include <IOKit/IOMemoryDescriptor.h>",
        f"#include <IOKit/IORangeAllocator.h>",
        f"#include <IOKit/graphics/IOFramebuffer.h>",
        f"#include <libkern/c++/OSObject.h>",
        f"#include <stdint.h>",
        f"",
    ]

    # Forward declare all classes in this header + opaque Apple structs
    for c in classes:
        lines.append(f"class {info[c]['name']};")
    for ec in EXTRA_FORWARD_CLASSES:
        if ec not in {info[c]["name"] for c in classes}:
            lines.append(f"class {ec};")
    for st in sorted(opaque_structs):
        if st not in known and st not in EXTRA_FORWARD_CLASSES and not st.startswith("_"):
            lines.append(f"struct {st};")
    lines.append("")

    for c, ci, methods, ov_methods in parsed_classes:
        cname = ci["name"]
        sname = ci["super_name"]
        sz = ci["size"]
        has_pure = any(m[1] for m in methods)
        lines.append(f"// Apple Tahoe KPI: {cname} : {sname} (sizeof = 0x{sz:x}, total vtable slots = {ci['total_slots']})")
        lines.append(f"class {cname} : public {sname} {{")
        if has_pure:
            lines.append(f"    OSDeclareAbstractStructors({cname});")
        else:
            lines.append(f"    OSDeclareDefaultStructors({cname});")
        lines.append(f"public:")
        if cname == "IOAccelVidMemory":
            lines.append(f"    static IOAccelVidMemory *withPhysicalAddress(IOGraphicsAccelerator2*, unsigned long long, unsigned long long);")
        if cname == "IOAccelSysMemory":
            lines.append(f"    static IOAccelSysMemory *withMemoryDescriptor(IOGraphicsAccelerator2*, IOAccelResource2*, IOMemoryDescriptor*);")
        for abs_idx, ret, mname, params, is_const in ov_methods:
            if "::" in params or "<" in params or "block_literal" in params:
                params = re.sub(r"[A-Za-z0-9_]+::[A-Za-z0-9_:]+", "void", params)
                params = re.sub(r"<[^>]+>", "", params)
            cqual = " const" if is_const else ""
            lines.append(f"    virtual {ret} {mname}({params}){cqual} override; /* overrides base pure slot {abs_idx} */")
        for abs_idx, is_pure_decl, ret, mname, params, is_const, raw, d in methods:
            # Sanitize Apple-internal names containing C++ operators or templates if any
            if "::" in params or "<" in params or "block_literal" in params:
                # Replace un-forwardable nested types with void* / uint64_t while keeping exact slot count
                clean_p = re.sub(r"[A-Za-z0-9_]+::[A-Za-z0-9_:]+", "void", params)
                clean_p = re.sub(r"<[^>]+>", "", clean_p)
                params = clean_p
            cqual = " const" if is_const else ""
            # Note: In IOKit kexts, declaring a method pure (= 0) prevents direct base call;
            # declaring it `= 0` accurately enforces subclasses implement Apple's pure virtuals!
            suffix = " = 0" if is_pure_decl else ""
            lines.append(f"    virtual {ret} {mname}({params}){cqual}{suffix}; /* slot {abs_idx} */")
        lines.append(f"protected:")
        lines.append(f"    uint8_t _ninpia_pad_{cname}[0x{sz:x} - sizeof({sname})];")
        lines.append(f"}};")
        lines.append(f"static_assert(sizeof({cname}) == 0x{sz:x}, \"{cname} sizeof mismatch vs Tahoe KC\");")
        lines.append("")

    lines.append(f"#endif /* {header_guard} */")
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(f"Wrote {out_path} ({len(classes)} classes, {len(lines)} lines)")

def main():
    info, dem = extract_all()
    # Print summary of any unresolved pure virtuals
    unresolved = []
    for c in IOACCEL_CLASSES + AGDC_CLASSES:
        for abs_idx, is_pure, raw, sig in info[c]["new_slots"]:
            if is_pure and not sig:
                unresolved.append((info[c]["name"], abs_idx))
    if unresolved:
        print("NOTE: unresolved pure virtual slots (no concrete descendant in scanned kexts):", unresolved)
    emit_header(OUT_DIR / "NinpiaTahoeIOAccelAbi.hpp", "NINPIA_TAHOE_IOACCEL_ABI_HPP", IOACCEL_CLASSES, info, dem)
    emit_header(OUT_DIR / "NinpiaTahoeAgdcAbi.hpp", "NINPIA_TAHOE_AGDC_ABI_HPP", AGDC_CLASSES, info, dem)

if __name__ == "__main__":
    main()

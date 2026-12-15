#!/usr/bin/env python3
"""M2 build: Silksong IL -> C++ -> HarmonyOS ARM64 libil2cpp.so + global-metadata.dat.

Re-hosts SilksongAndroid's on-device tools/ondevice-il2cpp/build-il2cpp.sh on the
Windows host with the OpenHarmony (OHOS) NDK (Option A: musl target) and the
Unity 6000.0.61f1 il2cpp.dll running under the installed .NET 8 runtime.

Stages (all content-hash cached and resumable):

  1. stage   - compose staged_asm/ (game Managed base, Android player overlay,
               unityaot-linux BCL overlay, rebuilt Unity.InputSystem overlay),
               verify every AssemblyRef resolves.
  2. convert - `dotnet il2cpp.dll --convert-to-cpp` -> cpp/ + data/Metadata/.
  3. compile - generated C++ / C, libil2cpp runtime, bdwgc, zlib, brotli,
               compiled parallel with the OHOS clang against aarch64-linux-ohos.
  4. link    - libil2cpp.so with --no-undefined, SONAME libil2cpp.so, static libc++.
  5. verify  - readelf NEEDED/SONAME, llvm-nm exports, metadata magic.

Run:  python D:\\SilkSong-Neon\\scripts\\m2_build_il2cpp.py [--jobs N] [--opt -O1]
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

# --------------------------------------------------------------------------- paths

ROOT = Path(r"D:\SilkSong-Neon")
WORK = ROOT / "build" / "m2-il2cpp"

GAME_MANAGED = ROOT / "build" / "m2-staging" / "game_data" / "Managed"
ENGINE_MANAGED = (
    ROOT / "build" / "m2-staging" / "unity-android" / "Variations" / "il2cpp" / "Managed"
)
INPUTSYSTEM_DLL = ROOT / "build" / "m2-staging" / "inputsystem" / "out" / "Unity.InputSystem.dll"

UNITY_DATA = ROOT / "cache" / "unity-editor-6000.0.61f1" / "Editor" / "Data"
BCL_DIR = UNITY_DATA / "MonoBleedingEdge" / "lib" / "mono" / "unityaot-linux"
IL2CPP_DIR = UNITY_DATA / "il2cpp"
LIBIL2CPP = IL2CPP_DIR / "libil2cpp"
EXTERNAL = IL2CPP_DIR / "external"
DEPLOY = IL2CPP_DIR / "build" / "deploy"
IL2CPP_DLL = DEPLOY / "il2cpp.dll"

BASELIB = (
    ROOT
    / "cache"
    / "android-player-6000.0.61f1"
    / "Variations"
    / "il2cpp"
    / "Release"
    / "StaticLibs"
    / "arm64-v8a"
    / "baselib.a"
)
COMPAT_OBJ = ROOT / "build" / "m2-staging" / "il2cpp_compat" / "baselib_compat.o"
SHIM_DIR = ROOT / "native" / "shim" / "out" / "arm64-v8a"

OHOS = Path(r"C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony\native")
CLANG = OHOS / "llvm" / "bin" / "clang.exe"
CLANGXX = OHOS / "llvm" / "bin" / "clang++.exe"
LLVM_READELF = OHOS / "llvm" / "bin" / "llvm-readelf.exe"
LLVM_NM = OHOS / "llvm" / "bin" / "llvm-nm.exe"
SYSROOT = OHOS / "sysroot"
RESOURCE_DIR = OHOS / "llvm" / "lib" / "clang" / "15.0.4"

STAGED_DIR = WORK / "staged_asm"
COMPAT_INC = WORK / "inc_compat"
COMPAT_SRC_DIR = WORK / "compat_src"
CPPDIR = WORK / "cpp"
DATADIR = WORK / "data"
METADATA = DATADIR / "Metadata" / "global-metadata.dat"
OBJDIR = WORK / "obj"
LOGDIR = WORK / "logs"
OUTDIR = WORK / "out" / "arm64-v8a"
SO_PATH = OUTDIR / "libil2cpp.so"

METADATA_MAGIC = 0xFAB11BAF

CREATIONFLAGS = 0x08000000 if os.name == "nt" else 0

# --------------------------------------------------------------------------- helpers


def log(msg: str) -> None:
    print(msg, flush=True)


def sha256_file(path: Path) -> str:
    with open(path, "rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def write_json_atomic(path: Path, data: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(data, indent=2, sort_keys=True), encoding="utf-8")
    os.replace(tmp, path)


def read_json(path: Path) -> dict:
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except Exception:
        return {}


def run_logged(cmd: list[str], cwd: Path | None, log_path: Path, timeout: int) -> int:
    log_path.parent.mkdir(parents=True, exist_ok=True)
    with open(log_path, "wb") as sink:
        try:
            res = subprocess.run(
                cmd,
                cwd=str(cwd) if cwd else None,
                stdout=sink,
                stderr=subprocess.STDOUT,
                timeout=timeout,
                creationflags=CREATIONFLAGS,
            )
            return res.returncode
        except subprocess.TimeoutExpired:
            sink.write(b"\n*** TIMEOUT ***\n")
            return 124


def tail_text(path: Path, max_lines: int = 40) -> str:
    try:
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    except Exception as exc:
        return f"(could not read {path}: {exc})"
    return "\n".join(lines[-max_lines:])


# --------------------------------------------------------------------------- CLI metadata parser
# Minimal ECMA-335 metadata reader: just enough to extract the Assembly name
# and AssemblyRef names so staging can prove every reference resolves.


def _u16(d: bytes, o: int) -> int:
    return struct.unpack_from("<H", d, o)[0]


def _u32(d: bytes, o: int) -> int:
    return struct.unpack_from("<I", d, o)[0]


def _u64(d: bytes, o: int) -> int:
    return struct.unpack_from("<Q", d, o)[0]


def read_assembly_metadata(path: Path) -> tuple[str, list[str]]:
    d = path.read_bytes()
    if len(d) < 64 or d[:2] != b"MZ":
        raise ValueError("not a PE file")
    pe = _u32(d, 0x3C)
    if d[pe : pe + 4] != b"PE\x00\x00":
        raise ValueError("bad PE signature")
    coff = pe + 4
    num_sections = _u16(d, coff + 2)
    size_opt = _u16(d, coff + 16)
    opt = coff + 20
    magic = _u16(d, opt)
    if magic == 0x10B:
        dd_off = opt + 96
    elif magic == 0x20B:
        dd_off = opt + 112
    else:
        raise ValueError(f"unknown PE optional header magic {magic:#x}")
    cli_rva = _u32(d, dd_off + 14 * 8)
    cli_size = _u32(d, dd_off + 14 * 8 + 4)
    if cli_rva == 0 or cli_size < 72:
        raise ValueError("no CLI header")

    sections = []
    sec = opt + size_opt
    for i in range(num_sections):
        base = sec + i * 40
        vsize = _u32(d, base + 8)
        va = _u32(d, base + 12)
        raw_size = _u32(d, base + 16)
        raw_ptr = _u32(d, base + 20)
        sections.append((va, max(vsize, raw_size), raw_size, raw_ptr))

    def rva_to_off(rva: int) -> int:
        for va, span, raw_size, raw_ptr in sections:
            if va <= rva < va + span:
                if rva - va < raw_size:
                    return raw_ptr + (rva - va)
                return raw_ptr + (rva - va)  # virtual-only tail; best effort
        raise ValueError(f"RVA {rva:#x} not in any section")

    cli_off = rva_to_off(cli_rva)
    md_rva = _u32(d, cli_off + 8)
    md_off = rva_to_off(md_rva)
    if _u32(d, md_off) != 0x424A5342:  # BSJB
        raise ValueError("bad metadata signature")
    ver_len = _u32(d, md_off + 12)
    p = md_off + 16 + ver_len
    num_streams = _u16(d, p + 2)
    p += 4
    streams: dict[str, tuple[int, int]] = {}
    for _ in range(num_streams):
        off = _u32(d, p)
        size = _u32(d, p + 4)
        p += 8
        end = d.index(b"\x00", p)
        name = d[p:end].decode("ascii", "replace")
        p = end + 1
        p = md_off + ((p - md_off + 3) & ~3)
        streams[name] = (off, size)

    tkey = "#~" if "#~" in streams else "#-" if "#-" in streams else None
    if tkey is None or "#Strings" not in streams:
        raise ValueError("no metadata tables/strings stream")
    strings_off = md_off + streams["#Strings"][0]

    def get_string(idx: int) -> str:
        s = strings_off + idx
        e = d.index(b"\x00", s)
        return d[s:e].decode("utf-8", "replace")

    def get_idx(off: int, width: int) -> int:
        return _u32(d, off) if width == 4 else _u16(d, off)

    t_off = md_off + streams[tkey][0]
    heap_sizes = d[t_off + 6]
    valid = _u64(d, t_off + 8)
    p = t_off + 24
    rowcounts = [0] * 64
    for t in range(64):
        if (valid >> t) & 1:
            rowcounts[t] = _u32(d, p)
            p += 4
    if heap_sizes & 0x40:  # extra data (EnC / #-)
        p += 4

    s_idx = 4 if heap_sizes & 1 else 2
    g_idx = 4 if heap_sizes & 2 else 2
    b_idx = 4 if heap_sizes & 4 else 2

    def ridx(t: int) -> int:
        return 4 if rowcounts[t] >= 0x10000 else 2

    def cidx(tables: list[int], bits: int) -> int:
        mx = max(rowcounts[t] for t in tables)
        return 4 if mx >= (1 << (16 - bits)) else 2

    c_res_scope = cidx([0, 26, 35, 1], 2)
    c_typedef_or_ref = cidx([2, 1, 27], 2)
    c_has_const = cidx([4, 8, 23], 2)
    c_has_ca = cidx([6, 4, 1, 2, 8, 9, 10, 0, 14, 23, 20, 17, 26, 27, 32, 35, 38, 39, 40, 42, 44, 43], 5)
    c_has_fm = cidx([4, 8], 1)
    c_has_ds = cidx([2, 6, 32], 2)
    c_mr_parent = cidx([2, 1, 26, 6, 27], 3)
    c_has_sem = cidx([20, 23], 1)
    c_md_or_ref = cidx([6, 10], 1)
    c_member_fwd = cidx([4, 6], 1)
    c_impl = cidx([38, 35, 39], 2)
    c_ca_type = cidx([6, 10], 3)
    c_type_or_md = cidx([2, 6], 1)

    rs = [0] * 36
    rs[0] = 2 + s_idx + g_idx + g_idx + g_idx
    rs[1] = c_res_scope + s_idx + s_idx
    rs[2] = 4 + s_idx + s_idx + c_typedef_or_ref + ridx(4) + ridx(6)
    rs[3] = ridx(4)
    rs[4] = 2 + s_idx + b_idx
    rs[5] = ridx(6)
    rs[6] = 4 + 2 + 2 + s_idx + b_idx + ridx(8)
    rs[7] = ridx(8)
    rs[8] = 4 + s_idx
    rs[9] = ridx(2) + c_typedef_or_ref
    rs[10] = c_mr_parent + s_idx + b_idx
    rs[11] = 1 + 1 + c_has_const + b_idx
    rs[12] = c_has_ca + c_ca_type + b_idx
    rs[13] = c_has_fm + b_idx
    rs[14] = 2 + c_has_ds + b_idx
    rs[15] = 2 + 4 + ridx(2)
    rs[16] = 4 + ridx(4)
    rs[17] = b_idx
    rs[18] = ridx(2) + ridx(20)
    rs[19] = ridx(20)
    rs[20] = 2 + s_idx + c_typedef_or_ref
    rs[21] = ridx(2) + ridx(23)
    rs[22] = ridx(23)
    rs[23] = 2 + s_idx + b_idx
    rs[24] = 2 + ridx(6) + c_has_sem
    rs[25] = ridx(2) + c_md_or_ref + c_md_or_ref
    rs[26] = s_idx
    rs[27] = b_idx
    rs[28] = 2 + c_member_fwd + s_idx + ridx(26)
    rs[29] = 4 + ridx(4)
    rs[30] = 8
    rs[31] = 4
    rs[32] = 16 + b_idx + s_idx + s_idx
    rs[33] = 4
    rs[34] = 12
    rs[35] = 12 + b_idx + s_idx + s_idx + b_idx

    table_off = [0] * 36
    cur = p
    for t in range(36):
        table_off[t] = cur
        cur += rs[t] * rowcounts[t]

    own_name = path.stem
    if rowcounts[32] > 0:
        name_idx = get_idx(table_off[32] + 16 + b_idx, s_idx)
        own_name = get_string(name_idx)

    refs: list[str] = []
    seen: set[str] = set()
    for i in range(rowcounts[35]):
        base = table_off[35] + i * rs[35]
        # Major/Minor/Build/Rev(8) + Flags(4) + PublicKeyOrToken(b) -> Name(s)
        name_idx = get_idx(base + 12 + b_idx, s_idx)
        name = get_string(name_idx)
        if name not in seen:
            seen.add(name)
            refs.append(name)
    return own_name, refs


# --------------------------------------------------------------------------- 1. staging


def stage_assemblies() -> tuple[list[Path], dict[str, str], dict]:
    for p in [GAME_MANAGED, ENGINE_MANAGED, BCL_DIR, INPUTSYSTEM_DLL, IL2CPP_DLL, BASELIB, COMPAT_OBJ]:
        if not p.exists():
            raise SystemExit(f"missing required input: {p}")

    # Overlay order: game base -> engine -> unityaot BCL -> rebuilt InputSystem.
    # (Equivalently the plan's first-wins order BCL -> engine -> game -> rebuilt.)
    layers: list[tuple[str, Path]] = [
        ("game", GAME_MANAGED),
        ("engine", ENGINE_MANAGED),
        ("bcl", BCL_DIR),
        ("inputsystem", INPUTSYSTEM_DLL.parent),
    ]

    STAGED_DIR.mkdir(parents=True, exist_ok=True)
    # Only keep *.dll files we will stage; remove stale files from prior runs.
    source_for: dict[str, tuple[Path, str]] = {}
    for label, directory in layers:
        dlls = sorted(p for p in directory.iterdir() if p.is_file() and p.suffix.lower() == ".dll")
        if label == "inputsystem":
            dlls = [INPUTSYSTEM_DLL]
        for src in dlls:
            if label == "bcl" and src.suffix.lower() != ".dll":
                continue
            source_for[src.name] = (src, label)

    existing = {p.name for p in STAGED_DIR.iterdir() if p.is_file()}
    for name in existing - set(source_for):
        (STAGED_DIR / name).unlink()

    provenance: dict[str, str] = {}
    hash_cache: dict[Path, str] = {}
    for name in sorted(source_for):
        src, label = source_for[name]
        dst = STAGED_DIR / name
        if src not in hash_cache:
            hash_cache[src] = sha256_file(src)
        src_hash = hash_cache[src]
        need_copy = True
        if dst.is_file() and dst.stat().st_size == src.stat().st_size:
            if sha256_file(dst) == src_hash:
                need_copy = False
        if need_copy:
            shutil.copy2(src, dst)
        provenance[name] = label

    staged = sorted(STAGED_DIR.glob("*.dll"))
    counts: dict[str, int] = {}
    for name in provenance:
        counts[provenance[name]] = counts.get(provenance[name], 0) + 1
    log(
        "stage: %d assemblies (%s)"
        % (len(staged), ", ".join(f"{k}={v}" for k, v in sorted(counts.items())))
    )

    # Identity + reference verification.
    defined: dict[str, str] = {}  # assembly identity -> filename
    refs_by_file: dict[str, list[str]] = {}
    parse_errors: list[str] = []
    staged_hashes: dict[str, str] = {}
    for dll in staged:
        staged_hashes[dll.name] = sha256_file(dll)
        try:
            asm_name, refs = read_assembly_metadata(dll)
        except Exception as exc:
            parse_errors.append(f"{dll.name}: {exc}")
            continue
        if asm_name in defined and defined[asm_name] != dll.name:
            parse_errors.append(
                f"duplicate assembly identity {asm_name!r}: {defined[asm_name]} and {dll.name}"
            )
        defined[asm_name] = dll.name
        refs_by_file[dll.name] = refs

    if parse_errors:
        for e in parse_errors[:20]:
            log(f"stage: ERROR {e}")
        raise SystemExit(f"stage: {len(parse_errors)} assembly metadata error(s)")

    missing: list[tuple[str, list[str]]] = []
    for filename, refs in sorted(refs_by_file.items()):
        miss = [r for r in refs if r not in defined]
        if miss:
            missing.append((filename, miss))
    total_refs = sum(len(v) for v in refs_by_file.values())
    if missing:
        log(f"stage: {len(missing)} assembl(ies) have unresolved references:")
        for filename, miss in missing[:40]:
            log(f"  {filename}: {', '.join(miss)}")
        raise SystemExit(
            f"stage: FAILED reference verification "
            f"({sum(len(m) for _, m in missing)} missing ref(s) across {len(missing)} file(s))"
        )
    log(
        "stage: reference check OK - %d assemblies, %d definitions, %d AssemblyRef rows, 0 missing"
        % (len(staged), len(defined), total_refs)
    )

    info = {
        "staged_count": len(staged),
        "provenance_counts": counts,
        "provenance": provenance,
        "assembly_names": {fn: asm for asm, fn in defined.items()},
    }
    write_json_atomic(WORK / "staging.json", info)
    return staged, staged_hashes, info


# --------------------------------------------------------------------------- 2. conversion


def convert_to_cpp(staged: list[Path], staged_hashes: dict[str, str], force: bool) -> dict:
    argv = ["--convert-to-cpp"]
    for dll in staged:
        argv.append(f"--assembly={dll.resolve()}")
    argv += [
        f"--generatedcppdir={CPPDIR.resolve()}",
        f"--data-folder={DATADIR.resolve()}",
        "--dotnetprofile=unityaot-linux",
        "--emit-null-checks",
        "--enable-array-bounds-check",
        "--static-lib-il2-cpp",
    ]
    sig_payload = {
        "il2cpp_dll": sha256_file(IL2CPP_DLL),
        "assemblies": [[p.name, staged_hashes[p.name]] for p in staged],
        "argv_flags": [a for a in argv if not a.startswith("--assembly=") and not a.startswith("--generatedcppdir=") and not a.startswith("--data-folder=")],
        "version": 1,
    }
    sig = hashlib.sha256(
        json.dumps(sig_payload, sort_keys=True).encode("utf-8")
    ).hexdigest()
    marker = WORK / "conversion.json"
    prev = read_json(marker)

    def counts() -> tuple[int, int]:
        cpp_n = sum(1 for _ in CPPDIR.rglob("*.cpp"))
        c_n = sum(1 for _ in CPPDIR.rglob("*.c"))
        return cpp_n, c_n

    if not force and prev.get("sig") == sig and METADATA.is_file() and prev.get("metadata_size") == METADATA.stat().st_size:
        cpp_n, c_n = counts()
        if cpp_n == prev.get("cpp_count") and c_n == prev.get("c_count") and cpp_n > 0:
            log(f"convert: cached ({cpp_n} .cpp, {c_n} .c, metadata {prev['metadata_size']:,} B)")
            return prev

    log("convert: running dotnet il2cpp.dll --convert-to-cpp (%d assemblies)" % len(staged))
    if CPPDIR.exists():
        shutil.rmtree(CPPDIR)
    if DATADIR.exists():
        shutil.rmtree(DATADIR)
    CPPDIR.mkdir(parents=True, exist_ok=True)
    DATADIR.mkdir(parents=True, exist_ok=True)

    cmd = ["dotnet", str(IL2CPP_DLL)] + argv
    convert_log = WORK / "convert.log"
    t0 = time.time()
    rc = run_logged(cmd, DEPLOY, convert_log, timeout=1800)
    dt = time.time() - t0
    if rc != 0:
        log(f"convert: FAILED exit {rc} after {dt:.1f}s; tail of {convert_log}:")
        log(tail_text(convert_log, 60))
        raise SystemExit(1)
    if not METADATA.is_file() or METADATA.stat().st_size == 0:
        log(f"convert: FAILED - no metadata at {METADATA}; tail of {convert_log}:")
        log(tail_text(convert_log, 60))
        raise SystemExit(1)

    cpp_n, c_n = counts()
    if cpp_n == 0:
        log("convert: FAILED - no generated .cpp files")
        raise SystemExit(1)
    magic_bytes = METADATA.read_bytes()[:8]
    magic, version = struct.unpack("<II", magic_bytes)
    if magic != METADATA_MAGIC:
        log(f"convert: FAILED - global-metadata magic {magic:#010x} != {METADATA_MAGIC:#010x}")
        raise SystemExit(1)
    info = {
        "sig": sig,
        "cpp_count": cpp_n,
        "c_count": c_n,
        "metadata_size": METADATA.stat().st_size,
        "metadata_magic": f"{magic:#010x}",
        "metadata_version": version,
        "seconds": round(dt, 1),
    }
    write_json_atomic(marker, info)
    log(
        "convert: done in %.1fs - %d .cpp, %d .c, global-metadata.dat %d B, magic %#010x (version %d)"
        % (dt, cpp_n, c_n, info["metadata_size"], magic, version)
    )
    return info


# --------------------------------------------------------------------------- 3. compile

COMPAT_PAL_ERRNO_H = """#pragma once
/* OHOS/musl: strerror_r is the POSIX (int-returning) variant, not GNU.
 * os/Linux/pal_linux.h assumes GNU because IL2CPP_TARGET_LINUX is set under
 * --target=aarch64-linux-ohos (__linux__). Pre-including the platform headers
 * and forcing the macro to 0 makes pal_errno.cpp take its existing POSIX
 * branch; the #pragma once guards stop re-inclusion from resetting it. */
#include "il2cpp-config.h"
#include "os/ClassLibraryPAL/pal_platform.h"
#undef IL2CPP_HAVE_GNU_STRERROR_R
#define IL2CPP_HAVE_GNU_STRERROR_R 0
"""

COMPAT_LIB_NAMES_H = """#pragma once
/* OHOS/musl replacement for glibc's <gnu/lib-names.h>.
 * libil2cpp's os/Posix/LibraryLoader.cpp uses only LIBC_SO, for P/Invoke
 * into plain "libc". musl's runtime soname on OHOS is libc.so. */
#define LIBC_SO "libc.so"
"""

COMPAT_PTHREAD_C = """/* OHOS musl does not implement POSIX thread cancellation, but Boehm GC's
 * pthread wrappers (amd64/arm64 and the Linux build) call these from
 * GC_err_printf's cancellation guard and GC_pthread_cancel. Stub them as
 * successful no-ops, matching a thread with cancellation permanently disabled. */
#include <pthread.h>

int pthread_setcancelstate(int state, int *oldstate);
int pthread_setcanceltype(int type, int *oldtype);
int pthread_cancel(pthread_t thread);

int pthread_setcancelstate(int state, int *oldstate)
{
    (void)state;
    if (oldstate)
        *oldstate = PTHREAD_CANCEL_ENABLE;
    return 0;
}

int pthread_setcanceltype(int type, int *oldtype)
{
    (void)type;
    if (oldtype)
        *oldtype = PTHREAD_CANCEL_DEFERRED;
    return 0;
}

int pthread_cancel(pthread_t thread)
{
    (void)thread;
    return 0;
}
"""

# TU-specific OHOS/musl compatibility injection. Object name -> compat header
# whose content is folded into that TU's manifest signature.
SPECIAL_COMPAT = {
    "r_os_ClassLibraryPAL_pal_errno.cpp.o": COMPAT_INC / "ohos_pal_errno.h",
    "r_os_Posix_LibraryLoader.cpp.o": COMPAT_INC / "gnu" / "lib-names.h",
}


def ensure_compat_headers() -> None:
    files = {
        COMPAT_INC / "ohos_pal_errno.h": COMPAT_PAL_ERRNO_H,
        COMPAT_INC / "gnu" / "lib-names.h": COMPAT_LIB_NAMES_H,
        COMPAT_SRC_DIR / "ohos_pthread_compat.c": COMPAT_PTHREAD_C,
    }
    for path, content in files.items():
        if path.is_file() and path.read_text(encoding="utf-8") == content:
            continue
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8")


def sanitize_rel(rel: str) -> str:
    return re.sub(r"[^A-Za-z0-9._-]", "_", rel.replace("\\", "/"))


class TU:
    __slots__ = ("phase", "src", "obj", "cmd", "obj_name")

    def __init__(self, phase: str, src: Path, obj_name: str, cmd: list[str]):
        self.phase = phase
        self.src = src
        self.obj_name = obj_name
        self.obj = OBJDIR / obj_name
        self.cmd = cmd


def build_tu_list(opt: str, pch_cpp: Path | None, pch_c: Path | None) -> list[TU]:
    tgt = ["--target=aarch64-linux-ohos", f"--sysroot={SYSROOT}"]
    inc = [
        f"-I{CPPDIR}",
        f"-I{LIBIL2CPP}",
        f"-I{LIBIL2CPP / 'pch'}",
        f"-I{EXTERNAL / 'baselib' / 'Include'}",
        f"-I{EXTERNAL / 'baselib' / 'Platforms' / 'Android' / 'Include'}",
        f"-I{EXTERNAL / 'bdwgc' / 'include'}",
        f"-I{LIBIL2CPP / 'os' / 'ClassLibraryPAL' / 'brotli' / 'include'}",
    ]
    defs = [
        "-DANDROID",
        "-DHAVE_INTTYPES_H",
        "-DNDEBUG",
        "-DTARGET_ARM64",
        "-DGC_NOT_DLL",
        "-DBASELIB_INLINE_NAMESPACE=il2cpp_baselib",
        "-DIL2CPP_MONO_DEBUGGER_DISABLED",
        "-DRUNTIME_IL2CPP",
        "-DIL2CPP_ENABLE_WRITE_BARRIERS=1",
        "-DIL2CPP_INCREMENTAL_TIME_SLICE=3",
        "-DIL2CPP_DEFAULT_DATA_DIR_PATH=Data",
    ]
    cxxflags = [
        "-march=armv8-a",
        opt,
        "-fPIC",
        "-fexceptions",
        "-fno-rtti",
        "-funwind-tables",
        "-fvisibility=hidden",
        "-fomit-frame-pointer",
        "-fno-strict-overflow",
        "-ffunction-sections",
        "-fdata-sections",
        "-fstack-protector",
        "-no-canonical-prefixes",
        "-Wno-invalid-offsetof",
        "-Wno-missing-declarations",
        "-Wno-unused-value",
        "-Wno-unknown-warning-option",
        "-Wno-pragma-once-outside-header",
        "-Wno-tautological-compare",
        "-Wno-null-conversion",
        "-Wno-undef-prefix",
    ]

    tus: list[TU] = []

    # Phase A: generated C++ (PCH pch-cpp.hpp, c++11)
    pch_a = ["-include-pch", str(pch_cpp)] if pch_cpp else []
    for src in sorted(CPPDIR.rglob("*.cpp")):
        rel = src.relative_to(CPPDIR).as_posix()
        obj_name = "g_" + sanitize_rel(rel) + ".o"
        cmd = (
            [str(CLANGXX), "-x", "c++", "-std=c++11"]
            + pch_a
            + cxxflags
            + defs
            + inc
            + tgt
            + ["-c", str(src), "-o", str(OBJDIR / obj_name)]
        )
        tus.append(TU("A", src, obj_name, cmd))

    # Phase B: generated C (PCH pch-c.h, c11) - uses the same flags as PCH/reference
    pch_b = ["-include-pch", str(pch_c)] if pch_c else []
    for src in sorted(CPPDIR.rglob("*.c")):
        rel = src.relative_to(CPPDIR).as_posix()
        obj_name = "c_" + sanitize_rel(rel) + ".o"
        cmd = (
            [str(CLANG), "-x", "c", "-std=c11"]
            + pch_b
            + cxxflags
            + defs
            + inc
            + tgt
            + ["-c", str(src), "-o", str(OBJDIR / obj_name)]
        )
        tus.append(TU("B", src, obj_name, cmd))

    # Phase C: libil2cpp runtime (no PCH, c++11)
    for src in sorted(LIBIL2CPP.rglob("*.cpp")):
        rel = src.relative_to(LIBIL2CPP).as_posix()
        obj_name = "r_" + sanitize_rel(rel) + ".o"
        extra: list[str] = []
        if obj_name == "r_os_ClassLibraryPAL_pal_errno.cpp.o":
            extra = ["-include", str(SPECIAL_COMPAT[obj_name])]
        elif obj_name == "r_os_Posix_LibraryLoader.cpp.o":
            extra = [f"-I{COMPAT_INC}"]
        cmd = (
            [str(CLANGXX), "-x", "c++", "-std=c++11"]
            + extra
            + cxxflags
            + defs
            + inc
            + tgt
            + ["-c", str(src), "-o", str(OBJDIR / obj_name)]
        )
        tus.append(TU("C", src, obj_name, cmd))

    # Phase C2: Boehm GC amalgamated gc.c
    gc_src = EXTERNAL / "bdwgc" / "extra" / "gc.c"
    gc_def = [
        "-DANDROID",
        "-DHAVE_INTTYPES_H",
        "-DNDEBUG",
        "-DGC_NOT_DLL",
        "-DHAVE_BOEHM_GC",
        "-DALL_INTERIOR_POINTERS=1",
        "-DGC_GCJ_SUPPORT=1",
        "-DJAVA_FINALIZATION=1",
        "-DNO_EXECUTE_PERMISSION=1",
        "-DGC_NO_THREADS_DISCOVERY=1",
        "-DIGNORE_DYNAMIC_LOADING=1",
        "-DGC_DONT_REGISTER_MAIN_STATIC_DATA=1",
        "-DGC_VERSION_MAJOR=7",
        "-DGC_VERSION_MINOR=7",
        "-DGC_VERSION_MICRO=0",
        "-DGC_THREADS=1",
        "-DUSE_MMAP=1",
        "-DUSE_MUNMAP=1",
        "-DIL2CPP_ENABLE_WRITE_BARRIERS=1",
        "-DIL2CPP_INCREMENTAL_TIME_SLICE=3",
    ]
    obj_name = "zgc_amalg.o"
    cmd = (
        [
            str(CLANG),
            "-x",
            "c",
            "-std=gnu99",
            "-march=armv8-a",
            opt,
            "-fPIC",
            "-fvisibility=hidden",
            "-no-canonical-prefixes",
            "-Wno-implicit-function-declaration",
        ]
        + gc_def
        + [
            f"-I{EXTERNAL / 'bdwgc' / 'include'}",
            f"-I{EXTERNAL / 'bdwgc' / 'libatomic_ops' / 'src'}",
        ]
        + tgt
        + ["-c", str(gc_src), "-o", str(OBJDIR / obj_name)]
    )
    tus.append(TU("C2", gc_src, obj_name, cmd))

    # Phase C3: zlib with Z_PREFIX
    zlib_dir = EXTERNAL / "zlib"
    for src in sorted(zlib_dir.glob("*.c")):
        obj_name = "zl_" + sanitize_rel(src.name) + ".o"
        cmd = (
            [
                str(CLANG),
                "-x",
                "c",
                "-std=gnu99",
                "-march=armv8-a",
                opt,
                "-fPIC",
                "-fvisibility=hidden",
                "-no-canonical-prefixes",
                "-DZ_PREFIX",
                "-DHAVE_HIDDEN",
                "-DNDEBUG",
                "-DANDROID",
                f"-I{zlib_dir}",
            ]
            + tgt
            + ["-c", str(src), "-o", str(OBJDIR / obj_name)]
        )
        tus.append(TU("C3", src, obj_name, cmd))

    # Phase C4: brotli
    br_dir = LIBIL2CPP / "os" / "ClassLibraryPAL" / "brotli"
    for src in sorted(br_dir.rglob("*.c")):
        rel = src.relative_to(br_dir).as_posix()
        obj_name = "br_" + sanitize_rel(rel) + ".o"
        cmd = (
            [
                str(CLANG),
                "-x",
                "c",
                "-std=gnu99",
                "-march=armv8-a",
                opt,
                "-fPIC",
                "-fvisibility=hidden",
                "-no-canonical-prefixes",
                "-DNDEBUG",
                "-DANDROID",
                f"-I{br_dir / 'include'}",
                f"-I{LIBIL2CPP}",
                f"-I{br_dir}",
            ]
            + tgt
            + ["-c", str(src), "-o", str(OBJDIR / obj_name)]
        )
        tus.append(TU("C4", src, obj_name, cmd))

    # Phase X: OHOS/musl compat TUs (pthread cancellation no-ops for bdwgc)
    compat_src = COMPAT_SRC_DIR / "ohos_pthread_compat.c"
    obj_name = "x_ohos_pthread_compat.o"
    cmd = (
        [
            str(CLANG),
            "-x",
            "c",
            "-std=gnu99",
            "-march=armv8-a",
            opt,
            "-fPIC",
            "-fvisibility=hidden",
            "-no-canonical-prefixes",
            "-DANDROID",
        ]
        + tgt
        + ["-c", str(compat_src), "-o", str(OBJDIR / obj_name)]
    )
    tus.append(TU("X", compat_src, obj_name, cmd))

    return tus


def compile_flags_signature(opt: str) -> str:
    payload = {
        "version": 2,
        "opt": opt,
        "clang": str(CLANG),
        "clang_mtime": CLANG.stat().st_mtime_ns if CLANG.exists() else 0,
        "clangxx": str(CLANGXX),
        "clangxx_mtime": CLANGXX.stat().st_mtime_ns if CLANGXX.exists() else 0,
        "sysroot": str(SYSROOT),
        "flags": [
            "--target=aarch64-linux-ohos",
            "-march=armv8-a", opt,
            "-fPIC", "-fexceptions", "-fno-rtti", "-funwind-tables",
            "-fvisibility=hidden", "-fomit-frame-pointer", "-fno-strict-overflow",
            "-ffunction-sections", "-fdata-sections", "-fstack-protector",
            "-no-canonical-prefixes",
            "-DANDROID", "-DHAVE_INTTYPES_H", "-DNDEBUG", "-DTARGET_ARM64",
            "-DGC_NOT_DLL", "-DBASELIB_INLINE_NAMESPACE=il2cpp_baselib",
            "-DIL2CPP_MONO_DEBUGGER_DISABLED", "-DRUNTIME_IL2CPP",
            "-DIL2CPP_ENABLE_WRITE_BARRIERS=1", "-DIL2CPP_INCREMENTAL_TIME_SLICE=3",
            "-DIL2CPP_DEFAULT_DATA_DIR_PATH=Data",
            "GC:HAVE_BOEHM_GC,ALL_INTERIOR_POINTERS=1,GC_THREADS=1,USE_MMAP=1,USE_MUNMAP=1",
            "ZLIB:-DZ_PREFIX -DHAVE_HIDDEN",
            "BROTLI:-DNDEBUG -DANDROID",
        ],
    }
    return hashlib.sha256(json.dumps(payload, sort_keys=True).encode()).hexdigest()


def build_pch(clang: Path, lang: str, std: str, header: Path, out: Path) -> bool:
    if not header.is_file():
        return False
    # Rebuild PCH whenever missing or header newer.
    if out.is_file() and out.stat().st_mtime_ns >= header.stat().st_mtime_ns:
        return True
    tgt = ["--target=aarch64-linux-ohos", f"--sysroot={SYSROOT}"]
    inc = [
        f"-I{CPPDIR}",
        f"-I{LIBIL2CPP}",
        f"-I{LIBIL2CPP / 'pch'}",
        f"-I{EXTERNAL / 'baselib' / 'Include'}",
        f"-I{EXTERNAL / 'baselib' / 'Platforms' / 'Android' / 'Include'}",
        f"-I{EXTERNAL / 'bdwgc' / 'include'}",
        f"-I{LIBIL2CPP / 'os' / 'ClassLibraryPAL' / 'brotli' / 'include'}",
    ]
    defs = [
        "-DANDROID", "-DHAVE_INTTYPES_H", "-DNDEBUG", "-DTARGET_ARM64", "-DGC_NOT_DLL",
        "-DBASELIB_INLINE_NAMESPACE=il2cpp_baselib",
        "-DIL2CPP_MONO_DEBUGGER_DISABLED", "-DRUNTIME_IL2CPP",
        "-DIL2CPP_ENABLE_WRITE_BARRIERS=1", "-DIL2CPP_INCREMENTAL_TIME_SLICE=3",
        "-DIL2CPP_DEFAULT_DATA_DIR_PATH=Data",
    ]
    cxxflags = [
        "-march=armv8-a", OPT_GLOBAL,
        "-fPIC", "-fexceptions", "-fno-rtti", "-funwind-tables",
        "-fvisibility=hidden", "-fomit-frame-pointer", "-fno-strict-overflow",
        "-ffunction-sections", "-fdata-sections", "-fstack-protector",
        "-no-canonical-prefixes",
        "-Wno-invalid-offsetof", "-Wno-missing-declarations", "-Wno-unused-value",
        "-Wno-unknown-warning-option", "-Wno-pragma-once-outside-header",
        "-Wno-tautological-compare", "-Wno-null-conversion", "-Wno-undef-prefix",
    ]
    cmd = (
        [str(clang), "-x", lang + "-header", "-std=" + std]
        + cxxflags
        + defs
        + inc
        + tgt
        + ["-o", str(out), str(header)]
    )
    LOGDIR.mkdir(parents=True, exist_ok=True)
    plog = LOGDIR / f"pch-{out.stem}.log"
    rc = run_logged(cmd, None, plog, timeout=300)
    if rc != 0 or not out.is_file():
        log(f"compile: PCH {header.name} failed (exit {rc}); will compile without PCH")
        log(tail_text(plog, 20))
        try:
            out.unlink()
        except OSError:
            pass
        return False
    log(f"compile: PCH {out.name} built ({out.stat().st_size:,} B)")
    return True


OPT_GLOBAL = "-O1"


def compile_objects(opt: str, jobs: int, force_all: bool) -> tuple[list[Path], dict]:
    OBJDIR.mkdir(parents=True, exist_ok=True)
    LOGDIR.mkdir(parents=True, exist_ok=True)
    flagsig_path = OBJDIR / ".flagsig"
    manifest_path = OBJDIR / ".manifest.json"
    flagsig = compile_flags_signature(opt)

    old_sig = flagsig_path.read_text().strip() if flagsig_path.is_file() else ""
    if force_all or old_sig != flagsig:
        if old_sig and old_sig != flagsig:
            log("compile: flags/toolchain changed - wiping obj/")
        elif force_all:
            log("compile: --full - wiping obj/")
        if OBJDIR.exists():
            shutil.rmtree(OBJDIR)
        OBJDIR.mkdir(parents=True, exist_ok=True)
        flagsig_path.write_text(flagsig, encoding="utf-8")

    manifest = read_json(manifest_path)
    if not isinstance(manifest, dict):
        manifest = {}
    ensure_compat_headers()

    pch_cpp = OBJDIR / "pch-cpp.pch"
    pch_c = OBJDIR / "pch-c.pch"
    have_cpp = build_pch(CLANGXX, "c++", "c++11", LIBIL2CPP / "pch" / "pch-cpp.hpp", pch_cpp)
    have_c = build_pch(CLANG, "c", "c11", LIBIL2CPP / "pch" / "pch-c.h", pch_c)

    tus = build_tu_list(opt, pch_cpp if have_cpp else None, pch_c if have_c else None)
    expected_names = {tu.obj_name for tu in tus}

    # Prune stale/duplicate objects.
    stale = 0
    for p in OBJDIR.glob("*.o"):
        if p.name not in expected_names:
            p.unlink()
            stale += 1
    for k in list(manifest.keys()):
        if k not in expected_names:
            manifest.pop(k, None)
    if stale:
        log(f"compile: pruned {stale} stale object(s)")

    # Content-hash decision.
    t_hash0 = time.time()
    todo: list[TU] = []
    phase_totals: dict[str, int] = {}
    phase_cached: dict[str, int] = {}
    for tu in tus:
        phase_totals[tu.phase] = phase_totals.get(tu.phase, 0) + 1
        h = sha256_file(tu.src)
        tu_sig = h  # flags are covered by obj/.flagsig wipe
        compat_hdr = SPECIAL_COMPAT.get(tu.obj_name)
        if compat_hdr is not None:
            tu_sig = f"{h}:compat={sha256_file(compat_hdr)}"
        if (
            manifest.get(tu.obj_name) == tu_sig
            and tu.obj.is_file()
            and tu.obj.stat().st_size > 0
        ):
            phase_cached[tu.phase] = phase_cached.get(tu.phase, 0) + 1
            continue
        todo.append((tu, tu_sig))

    hash_dt = time.time() - t_hash0
    log(
        "compile: %d TUs total (%s), %d unchanged, %d to build (hashing %.1fs)"
        % (
            len(tus),
            ", ".join(f"{k}={phase_totals[k]}" for k in sorted(phase_totals)),
            len(tus) - len(todo),
            len(todo),
            hash_dt,
        )
    )

    if todo:
        # Largest source first keeps the parallel tail short.
        todo.sort(key=lambda item: item[0].src.stat().st_size, reverse=True)
        total = len(todo)
        done = 0
        failed = 0
        t_start = time.time()
        failures: list[tuple[TU, str]] = []
        lock = threading.Lock()
        last_flush = [time.time()]
        flush_counter = [0]

        def worker(tu: TU) -> tuple[TU, bool, str, bytes]:
            try:
                res = subprocess.run(
                    tu.cmd,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    timeout=1200,
                    creationflags=CREATIONFLAGS,
                )
                out = res.stdout or b""
                ok = res.returncode == 0 and tu.obj.is_file() and tu.obj.stat().st_size > 0
                return tu, ok, "" if ok else f"exit {res.returncode}", out
            except Exception as exc:  # timeout or launch failure
                return tu, False, f"exception: {exc}", b""

        log(f"compile: starting pool of {jobs} workers for {total} units")
        with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
            futures = [pool.submit(worker, tu) for tu, _ in todo]
            sig_by_name = {tu.obj_name: sig for tu, sig in todo}
            for fut in concurrent.futures.as_completed(futures):
                tu, ok, why, out = fut.result()
                if ok:
                    manifest[tu.obj_name] = sig_by_name[tu.obj_name]
                else:
                    failed += 1
                    text = out.decode("utf-8", "replace")
                    flog = LOGDIR / f"fail_{tu.obj_name}.log"
                    try:
                        flog.write_text(
                            f"# phase {tu.phase}\n# src {tu.src}\n# cmd {' '.join(tu.cmd)}\n{text}",
                            encoding="utf-8",
                        )
                    except OSError:
                        pass
                    failures.append((tu, why + "\n" + "\n".join(text.splitlines()[-25:])))
                done += 1
                flush_counter[0] += 1
                now = time.time()
                if flush_counter[0] >= 25 or done == total:
                    write_json_atomic(manifest_path, manifest)
                    flush_counter[0] = 0
                    last_flush[0] = now
                if done % 25 == 0 or done == total:
                    elapsed = now - t_start
                    rate = done / elapsed if elapsed > 0 else 0.0
                    eta = (total - done) / rate if rate > 0 else 0.0
                    log(
                        f"compile: [{done}/{total}] ok={done - failed} failed={failed} "
                        f"rate={rate:.1f}/s elapsed={elapsed:.0f}s eta={eta:.0f}s"
                    )

        if failures:
            log(f"compile: FAILED - {failed} of {total} translation units failed")
            fail_report = LOGDIR / "compile_failures.txt"
            with open(fail_report, "w", encoding="utf-8") as f:
                for tu, msg in failures:
                    f.write(f"=== {tu.phase} {tu.obj_name} ({tu.src}) ===\n{msg}\n\n")
            for tu, msg in failures[:12]:
                log(f"--- {tu.phase} {tu.src.name} ---")
                log(msg[:1800])
            log(f"compile: full failure reports in {fail_report} and {LOGDIR}/fail_*.log")
            raise SystemExit(1)

        write_json_atomic(manifest_path, manifest)
        dt = time.time() - t_start
        log(
            "compile: done in %.1fs - %d rebuilt, %d cached"
            % (dt, total, len(tus) - total)
        )
    else:
        log("compile: all objects up to date; nothing to compile")

    # Every expected object must exist (guards against a short link).
    missing = [tu.obj_name for tu in tus if not (OBJDIR / tu.obj_name).is_file()]
    if missing:
        log(f"compile: FAILED - {len(missing)} expected object(s) missing, e.g. {missing[:5]}")
        raise SystemExit(1)

    objs = [OBJDIR / name for name in sorted(expected_names)]
    stats = {"tu_count": len(tus), "phase_counts": phase_totals}
    return objs, stats


# --------------------------------------------------------------------------- 4/5. link + verify


def link_so(objs: list[Path], opt: str) -> dict:
    OUTDIR.mkdir(parents=True, exist_ok=True)
    link_sig_payload = {
        "version": 2,
        "opt": opt,
        "objs": [[p.name, p.stat().st_size] for p in objs],
        "manifest": read_json(OBJDIR / ".manifest.json"),
        "baselib": [BASELIB.stat().st_size, BASELIB.stat().st_mtime_ns],
        "compat": [COMPAT_OBJ.stat().st_size, COMPAT_OBJ.stat().st_mtime_ns],
        "shim": [
            (SHIM_DIR / "libbionic_shim.so").stat().st_size,
            (SHIM_DIR / "libbionic_shim.so").stat().st_mtime_ns,
        ],
        "flags": [
            "-shared", "-fPIC", "-fuse-ld=lld", "-nostdlib++",
            "-Wl,-soname,libil2cpp.so", "-Wl,-z,max-page-size=4096",
            "-Wl,--no-undefined",
            "-lbionic_shim", "-lc++_static", "-lc++abi", "-lunwind", "-lm", "-ldl", "-lc",
        ],
    }
    link_sig = hashlib.sha256(json.dumps(link_sig_payload, sort_keys=True).encode()).hexdigest()
    link_marker = WORK / "link.json"
    prev = read_json(link_marker)
    if SO_PATH.is_file() and prev.get("sig") == link_sig:
        log(f"link: cached ({SO_PATH.stat().st_size:,} B)")
        return prev

    log(f"link: linking {len(objs)} objects -> {SO_PATH}")
    tmp_so = OUTDIR / "libil2cpp.so.tmp"
    if tmp_so.exists():
        tmp_so.unlink()
    tgt = ["--target=aarch64-linux-ohos", f"--sysroot={SYSROOT}"]
    # 1577 object paths exceed Windows' 32,767-char command-line limit, so the
    # inputs go through a clang/lld response file (forward slashes avoid any
    # backslash-escape ambiguity in LLVM's response-file parser).
    rsp_path = WORK / "link.rsp"
    rsp_tokens = [p.as_posix() for p in objs] + [
        COMPAT_OBJ.as_posix(),
        BASELIB.as_posix(),
        "-L" + SHIM_DIR.as_posix(),
        "-lbionic_shim",
        "-lc++_static",
        "-lc++abi",
        "-lunwind",
        "-lm",
        "-ldl",
        "-lc",
    ]
    rsp_path.write_text(
        "\n".join(f'"{t}"' for t in rsp_tokens) + "\n", encoding="utf-8"
    )
    cmd = [
        str(CLANGXX),
        *tgt,
        "-shared",
        "-fPIC",
        "-fuse-ld=lld",
        "-nostdlib++",
        "-Wl,-soname,libil2cpp.so",
        "-Wl,-z,max-page-size=4096",
        "-Wl,--no-undefined",
        "-o",
        str(tmp_so),
        f"@{rsp_path}",
    ]
    link_log = WORK / "link.log"
    t0 = time.time()
    rc = run_logged(cmd, None, link_log, timeout=900)
    dt = time.time() - t0
    if rc != 0 or not tmp_so.is_file():
        if tmp_so.exists():
            tmp_so.unlink()
        if SO_PATH.exists():
            # A failed link must not leave a stale/mismatched artifact.
            pass
        log(f"link: FAILED exit {rc} after {dt:.1f}s; tail of {link_log}:")
        log(tail_text(link_log, 80))
        raise SystemExit(1)
    os.replace(tmp_so, SO_PATH)
    info = {
        "sig": link_sig,
        "size": SO_PATH.stat().st_size,
        "seconds": round(dt, 1),
    }
    write_json_atomic(link_marker, info)
    log(f"link: done in {dt:.1f}s - {SO_PATH.stat().st_size:,} B")
    return info


def verify_outputs() -> dict:
    if not SO_PATH.is_file():
        raise SystemExit(f"verify: missing {SO_PATH}")

    # readelf -d
    relf = subprocess.run(
        [str(LLVM_READELF), "-d", str(SO_PATH)],
        capture_output=True,
        text=True,
        errors="replace",
        timeout=120,
        creationflags=CREATIONFLAGS,
    )
    dyn = relf.stdout
    sonames = re.findall(r"\(SONAME\).*?\[(.+?)\]", dyn)
    needed = re.findall(r"\(NEEDED\).*?\[(.+?)\]", dyn)

    # llvm-nm -D --defined-only
    res_nm = subprocess.run(
        [str(LLVM_NM), "-D", "--defined-only", str(SO_PATH)],
        capture_output=True,
        text=True,
        errors="replace",
        timeout=180,
        creationflags=CREATIONFLAGS,
    )
    if res_nm.returncode != 0:
        raise SystemExit(f"verify: llvm-nm failed: {res_nm.stderr[:500]}")
    symbols: set[str] = set()
    for line in res_nm.stdout.splitlines():
        parts = line.split()
        if parts:
            symbols.add(parts[-1])
    il2cpp_exports = sorted(s for s in symbols if s.startswith("il2cpp_"))
    required = [
        "il2cpp_init",
        "il2cpp_shutdown",
        "il2cpp_domain_get",
        "il2cpp_runtime_invoke",
        "il2cpp_thread_attach",
        "il2cpp_thread_detach",
        "il2cpp_gc_disable",
        "il2cpp_string_new",
        "il2cpp_object_new",
    ]
    missing_syms = [s for s in required if s not in symbols]

    # metadata
    md_size = METADATA.stat().st_size
    with open(METADATA, "rb") as f:
        head = f.read(8)
    magic, version = struct.unpack("<II", head)

    ok = True
    if sonames != ["libil2cpp.so"]:
        ok = False
    if magic != METADATA_MAGIC:
        ok = False
    if missing_syms:
        ok = False
    disallowed = [n for n in needed if n not in {"libbionic_shim.so", "libc.so", "libm.so", "libdl.so"}]
    if disallowed:
        ok = False

    summary = {
        "so_path": str(SO_PATH),
        "so_size": SO_PATH.stat().st_size,
        "soname": sonames,
        "needed": needed,
        "metadata_path": str(METADATA),
        "metadata_size": md_size,
        "metadata_magic": f"{magic:#010x}",
        "metadata_version": version,
        "il2cpp_export_count": len(il2cpp_exports),
        "required_symbols_present": {s: (s in symbols) for s in required},
        "missing_required_symbols": missing_syms,
        "disallowed_needed": disallowed,
        "ok": ok,
    }
    write_json_atomic(WORK / "build_summary.json", summary)

    log("verify: SONAME = %s" % (sonames or ["<none>"]))
    log("verify: NEEDED = %s" % (needed or ["<none>"]))
    log(
        "verify: exports: %d il2cpp_* symbols; required present = %d/%d"
        % (len(il2cpp_exports), len(required) - len(missing_syms), len(required))
    )
    for s in required:
        log(f"verify:   {s}: {'PRESENT' if s in symbols else 'MISSING'}")
    log(
        "verify: global-metadata.dat %d B, magic %#010x (expected %#010x), version %d"
        % (md_size, magic, METADATA_MAGIC, version)
    )
    if not ok:
        log(
            "verify: FAILED - "
            + "; ".join(
                x
                for x in [
                    f"soname={sonames}" if sonames != ["libil2cpp.so"] else "",
                    f"disallowed needed={disallowed}" if disallowed else "",
                    f"missing symbols={missing_syms}" if missing_syms else "",
                    f"bad magic={magic:#010x}" if magic != METADATA_MAGIC else "",
                ]
                if x
            )
        )
        raise SystemExit(1)
    log("verify: PASS")
    return summary


# --------------------------------------------------------------------------- main


def main() -> int:
    global OPT_GLOBAL
    ap = argparse.ArgumentParser(description="Build Silksong IL2CPP libil2cpp.so for HarmonyOS ARM64")
    ap.add_argument("--jobs", type=int, default=int(os.environ.get("JOBS", min(os.cpu_count() or 4, 16))))
    ap.add_argument("--opt", default=os.environ.get("OPT", "-O1"), choices=["-O1", "-O2"])
    ap.add_argument("--full", action="store_true", help="wipe obj/ and recompile everything")
    ap.add_argument("--reconvert", action="store_true", help="force IL2CPP conversion even if cached")
    ap.add_argument(
        "--stop-after",
        choices=["stage", "convert", "compile", "link"],
        default=None,
        help="stop early after the named stage",
    )
    args = ap.parse_args()
    OPT_GLOBAL = args.opt
    WORK.mkdir(parents=True, exist_ok=True)

    t_all = time.time()
    log(f"m2_build_il2cpp: work={WORK} jobs={args.jobs} opt={args.opt}")

    staged, staged_hashes, staging_info = stage_assemblies()
    if args.stop_after == "stage":
        return 0

    conv = convert_to_cpp(staged, staged_hashes, force=args.reconvert)
    if args.stop_after == "convert":
        return 0

    objs, compile_stats = compile_objects(args.opt, args.jobs, force_all=args.full)
    if args.stop_after == "compile":
        return 0

    link = link_so(objs, args.opt)
    if args.stop_after == "link":
        return 0

    summary = verify_outputs()
    summary["staging"] = {
        k: staging_info[k] for k in ("staged_count", "provenance_counts")
    }
    summary["compile"] = compile_stats
    summary["timings_seconds"] = {"total_this_run": round(time.time() - t_all, 1)}
    write_json_atomic(WORK / "build_summary.json", summary)
    log(f"m2_build_il2cpp: ALL DONE in {time.time() - t_all:.1f}s")
    return 0


if __name__ == "__main__":
    sys.exit(main())

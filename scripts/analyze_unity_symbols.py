#!/usr/bin/env python3
"""
Analyze external symbol gaps of Unity 6000.0.61f1 Android ARM64 libunity.so
against DevEco Studio's OpenHarmony (aarch64-linux-ohos) NDK sysroot.
"""

from __future__ import annotations

import argparse
import collections
import pathlib
import re
import subprocess
import sys

DEFAULT_OHOS_SDK = pathlib.Path(
    r"C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony"
)

# Sysroot libraries to scan for symbols already exported natively on HarmonyOS
OHOS_SCAN_LIBS = [
    "libc.so",
    "libm.so",
    "libdl.so",
    "libz.so",
    "libvulkan.so",
    "libohaudio.so",
    "libnative_window.so",
    "libhilog_ndk.z.so",
    "libEGL.so",
    "libGLESv3.so",
]


def run_tool(args: list[str]) -> str:
    proc = subprocess.run(
        args,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        check=True,
    )
    return proc.stdout


def get_needed_libs(readelf: pathlib.Path, so_path: pathlib.Path) -> list[str]:
    out = run_tool([str(readelf), "-d", str(so_path)])
    needed: list[str] = []
    for line in out.splitlines():
        m = re.search(r"\(NEEDED\)\s+Shared library:\s+\[([^\]]+)\]", line)
        if m:
            needed.append(m.group(1))
    return needed


def get_undefined_symbols(nm: pathlib.Path, so_path: pathlib.Path) -> dict[str, str]:
    """Return {base_symbol: raw_symbol_with_version} for all undefined dynamic symbols."""
    out = run_tool([str(nm), "-D", "-u", str(so_path)])
    # llvm-nm -D -u outputs lines like: "                 U memcpy@LIBC"
    syms: dict[str, str] = {}
    for line in out.splitlines():
        parts = line.strip().split()
        if len(parts) >= 2 and parts[-2] in ("U", "w"):
            raw = parts[-1]
            base = raw.split("@", 1)[0]
            syms[base] = raw
    return syms


def get_defined_symbols(nm: pathlib.Path, so_path: pathlib.Path) -> set[str]:
    out = run_tool([str(nm), "-D", "--defined-only", str(so_path)])
    syms: set[str] = set()
    for line in out.splitlines():
        parts = line.strip().split()
        if len(parts) >= 3:
            raw = parts[-1]
            syms.add(raw.split("@", 1)[0])
    return syms


def classify_missing(sym: str, raw: str) -> str:
    if sym.startswith(("ANativeWindow_", "AAsset", "AConfiguration_", "ASensor", "ALooper_", "AInput", "AMotionEvent_", "AKeyEvent_", "ATrace_", "AChoreographer")):
        return "libandroid (NDK)"
    if sym.startswith(("vk", "VK_")):
        return "libvulkan"
    if sym.startswith(("slCreateEngine", "SL_IID_", "AAudio")):
        return "audio (OpenSLES/AAudio)"
    if sym.startswith(("__android_log",)):
        return "liblog"
    if sym.startswith(("egl", "gl")):
        return "EGL/GLES"
    if sym.startswith(("JNI_", "Java_")):
        return "JNI"
    if "@LIBC" in raw or sym.startswith(("__", "pthread_", "android_", "getauxval", "dl_")):
        return "bionic/libc"
    if sym.startswith("_Z"):
        return "C++ ABI / libstdc++"
    return "other"


def main() -> int:
    parser = argparse.ArgumentParser(description="Diff Unity Android .so symbols against OHOS NDK")
    parser.add_argument("target_so", type=pathlib.Path, help="Path to Android arm64 libunity.so")
    parser.add_argument("--ohos-sdk", type=pathlib.Path, default=DEFAULT_OHOS_SDK)
    parser.add_argument("--out", type=pathlib.Path, default=None, help="Optional Markdown report output path")
    args = parser.parse_args()

    if not args.target_so.exists():
        print(f"ERROR: target not found: {args.target_so}", file=sys.stderr)
        return 1

    llvm_bin = args.ohos_sdk / "native" / "llvm" / "bin"
    readelf = llvm_bin / "llvm-readelf.exe"
    nm = llvm_bin / "llvm-nm.exe"
    syslib = args.ohos_sdk / "native" / "sysroot" / "usr" / "lib" / "aarch64-linux-ohos"

    needed = get_needed_libs(readelf, args.target_so)
    undef = get_undefined_symbols(nm, args.target_so)

    ohos_exports: set[str] = set()
    scanned_libs: list[str] = []
    for lib_name in OHOS_SCAN_LIBS:
        p = syslib / lib_name
        if p.exists():
            scanned_libs.append(lib_name)
            ohos_exports |= get_defined_symbols(nm, p)

    matched = sorted(s for s in undef if s in ohos_exports)
    missing = {s: raw for s, raw in undef.items() if s not in ohos_exports}

    grouped: dict[str, list[tuple[str, str]]] = collections.defaultdict(list)
    for s, raw in sorted(missing.items()):
        grouped[classify_missing(s, raw)].append((s, raw))

    lines: list[str] = []
    lines.append(f"# Symbol Gap Analysis: `{args.target_so.name}` vs OpenHarmony ARM64 NDK\n")
    lines.append(f"- **Target**: `{args.target_so}`")
    lines.append(f"- **OHOS Scanned Libs**: `{', '.join(scanned_libs)}`")
    lines.append(f"- **`DT_NEEDED` ({len(needed)})**: `{', '.join(needed)}`")
    lines.append(f"- **Total Undefined Dynamic Symbols**: `{len(undef)}`")
    lines.append(f"- **Directly Matched in OHOS Sysroot**: `{len(matched)}` ({len(matched)*100.0/max(len(undef),1):.1f}%)")
    lines.append(f"- **Missing / Need Shim**: `{len(missing)}`\n")

    lines.append("## Missing Symbols by Category\n")
    lines.append("| Category | Count |")
    lines.append("| :--- | ---: |")
    for cat, items in sorted(grouped.items(), key=lambda kv: -len(kv[1])):
        lines.append(f"| {cat} | {len(items)} |")

    for cat, items in sorted(grouped.items(), key=lambda kv: -len(kv[1])):
        lines.append(f"\n### {cat} ({len(items)})\n")
        lines.append("```text")
        for s, raw in items:
            lines.append(raw)
        lines.append("```")

    report = "\n".join(lines) + "\n"
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(report, encoding="utf-8")
        print(f"Wrote report to {args.out}")
    else:
        print(report)

    print(
        f"Summary: total={len(undef)}, matched={len(matched)}, missing={len(missing)}",
        file=sys.stderr,
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

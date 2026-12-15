#!/usr/bin/env python3
"""Validate a Steam Linux depot (app 1030300, depot 1030303) for M2.

The M2 pipeline builds Silksong's ``libil2cpp.so`` and retargets the Linux
depot's Addressables bundles for the HarmonyOS PC port.  It only works if the
copy on disk is the *Linux* depot, is complete, and carries the Unity version
the engine was fetched for (``6000.0.61f1``).

This script answers that question before an expensive build does.  It is
read-only and uses the standard library only, so it is safe to run with
``python -I`` against a copy of somebody's game.

Usage
-----
    python -I check_depot.py <depot-or-parent>
    python -I check_depot.py <depot-or-parent> --json
    python -I check_depot.py <depot-or-parent> --expected-version 6000.0.61f1

``<depot-or-parent>`` may be either the folder that contains ``UnityPlayer.so``
and ``Hollow Knight Silksong_Data``, or a parent that contains it one or two
levels down (DepotDownloader's ``-dir`` is often such a parent).

Exit status
-----------
    0  every required check passed (warnings allowed)
    1  at least one required check failed
    2  bad invocation, or the path does not exist

Checks
------
    * UnityPlayer.so is present and is a 64-bit x86-64 ELF (the Linux depot)
    * Hollow Knight Silksong_Data/ exists
    * globalgamemanagers exists and its serialized-file header names the
      expected Unity version (6000.0.61f1)
    * globalgamemanagers.assets and resources.assets exist (shader retarget)
    * Managed/Assembly-CSharp.dll and Managed/Unity.InputSystem.dll exist
    * StreamingAssets/aa/ has a catalog and a StandaloneLinux64/ tree with
      bundles
    * Plugins/x86_64/libsteam_api.so is present (a HarmonyOS stub is needed)
    * the depot is large enough to be plausible, and is not a Windows or
      macOS depot wearing the same folder name
"""

from __future__ import annotations

import argparse
import json
import os
import re
import struct
import sys
from pathlib import Path

EXPECTED_VERSION = "6000.0.61f1"
DATA_DIR_NAME = "Hollow Knight Silksong_Data"
AA_PLATFORM = "StandaloneLinux64"

# A complete copy is ~9-15 GB and ~2000 bundles.  These are sanity floors,
# not exact expectations: a copy below either is much more likely to have been
# interrupted than to be a repack.
MIN_BUNDLES = 1000
WARN_DEPOT_BYTES = 8 * 1024 ** 3

EM_X86_64 = 62
EM_AARCH64 = 183

OK = "OK"
WARN = "WARN"
FAIL = "FAIL"
INFO = "INFO"


class Report:
    def __init__(self) -> None:
        self.items: list[dict[str, str]] = []

    def add(self, level: str, name: str, detail: str = "") -> None:
        self.items.append({"level": level, "name": name, "detail": detail})

    def ok(self, name: str, detail: str = "") -> None:
        self.add(OK, name, detail)

    def warn(self, name: str, detail: str = "") -> None:
        self.add(WARN, name, detail)

    def fail(self, name: str, detail: str = "") -> None:
        self.add(FAIL, name, detail)

    def info(self, name: str, detail: str = "") -> None:
        self.add(INFO, name, detail)

    @property
    def failures(self) -> list[dict[str, str]]:
        return [i for i in self.items if i["level"] == FAIL]

    @property
    def warnings(self) -> list[dict[str, str]]:
        return [i for i in self.items if i["level"] == WARN]

    def summary(self) -> dict[str, int]:
        out = {OK: 0, WARN: 0, FAIL: 0, INFO: 0}
        for i in self.items:
            out[i["level"]] += 1
        return out


def human(n: int) -> str:
    for unit in ("B", "KiB", "MiB", "GiB", "TiB"):
        if abs(n) < 1024 or unit == "TiB":
            return f"{n:.1f} {unit}" if unit != "B" else f"{n} B"
        n /= 1024.0
    return f"{n:.1f} TiB"


def elf_machine(path: Path) -> int | None:
    """Return the ELF e_machine, or None when the file is not a 64-bit ELF."""
    try:
        with open(path, "rb") as f:
            head = f.read(20)
    except OSError:
        return None
    if len(head) < 20 or head[:4] != b"\x7fELF":
        return None
    if head[4] != 2:  # ELFCLASS64
        return None
    endian = "<" if head[5] == 1 else ">"
    try:
        return struct.unpack_from(endian + "H", head, 18)[0]
    except struct.error:
        return None


VERSION_TEXT = re.compile(r"^\d+\.\d+\.\d+[abfp]\d+(?:-[0-9A-Za-z._-]+)?$")
VERSION_SCAN = re.compile(
    rb"(\d{4}\.\d+\.\d+[abfp]\d+(?:-[0-9A-Za-z._-]+)?)\x00"
)


def read_unity_version(path: Path) -> dict[str, object] | None:
    """Read the Unity version from a SerializedFile header.

    Unity 6 writes serialized-file version 22, whose header is::

        u32 metadata_size      (stale for v22)
        u32 file_size          (stale for v22)
        u32 version            (= 22)
        u32 data_offset        (stale for v22)
        u8  endianness
        u8  reserved[3]
        u32 metadata_size      (real)
        i64 file_size          (real)
        i64 data_offset        (real)
        i64 unknown
        char unity_version[]   NUL-terminated

    Every header field is **big-endian**, including the ones after the
    endianness byte; that byte describes the metadata/data that follows
    (0 = little-endian), not the header itself.  Reading the header as
    little-endian makes ``version`` come out as 0x16000000, which is why the
    fallback scan below exists.

    Versions before 22 use the first 20 bytes followed by the version string.
    If the header cannot be trusted, fall back to scanning the first 4 KiB for
    a NUL-terminated version token; the result says which path was taken.
    """
    try:
        size = path.stat().st_size
        with open(path, "rb") as f:
            head = f.read(4096)
    except OSError:
        return None

    if len(head) >= 48:
        # The header is big-endian regardless of the file's data endianness.
        version = struct.unpack_from(">I", head, 8)[0]
        endianness = head[16]
        if 5 <= version <= 40 and endianness in (0, 1):
            if version >= 22:
                metadata_size = struct.unpack_from(">I", head, 20)[0]
                file_size = struct.unpack_from(">q", head, 24)[0]
                data_offset = struct.unpack_from(">q", head, 32)[0]
                offset = 48
            else:
                metadata_size = struct.unpack_from(">I", head, 0)[0]
                file_size = struct.unpack_from(">I", head, 4)[0]
                data_offset = struct.unpack_from(">I", head, 12)[0]
                offset = 20
            end = head.find(b"\x00", offset, offset + 64)
            if end > offset:
                text = head[offset:end].decode("ascii", "replace")
                if VERSION_TEXT.fullmatch(text):
                    return {
                        "version": text,
                        "method": "header",
                        "serialized_version": version,
                        "metadata_size": metadata_size,
                        "file_size": file_size,
                        "data_offset": data_offset,
                        "actual_size": size,
                    }

    m = VERSION_SCAN.search(head)
    if m:
        return {
            "version": m.group(1).decode("ascii", "replace"),
            "method": "scan",
            "serialized_version": None,
            "metadata_size": None,
            "file_size": None,
            "data_offset": None,
            "actual_size": size,
        }
    return None


def locate_depot(root: Path) -> tuple[Path | None, str | None]:
    """Find the directory holding UnityPlayer.so + the _Data directory.

    Searches the given directory, its immediate children, and its
    grandchildren.  Also recognises a Windows or macOS depot so the failure
    names the actual mistake instead of "not found".
    """
    if not root.is_dir():
        return None, f"not a directory: {root}"

    candidates: list[Path] = [root]
    try:
        children = [p for p in root.iterdir() if p.is_dir()]
    except OSError as e:
        return None, f"cannot list {root}: {e}"
    candidates.extend(children)
    for child in children:
        try:
            candidates.extend(p for p in child.iterdir() if p.is_dir())
        except OSError:
            pass

    for d in candidates:
        if (d / "UnityPlayer.so").is_file() and (d / DATA_DIR_NAME).is_dir():
            return d, None

    for d in candidates:
        if (d / "UnityPlayer.dll").is_file() and (d / DATA_DIR_NAME).is_dir():
            return None, (
                f"this is the Windows depot at {d} (UnityPlayer.dll); "
                "depot 1030301 cannot be used -- download 1030303"
            )
    for d in candidates:
        if any(d.glob("*.app")):
            return None, (
                f"this looks like the macOS depot at {d}; "
                "depot 1030302 cannot be used -- download 1030303"
            )

    return None, (
        f"no UnityPlayer.so + '{DATA_DIR_NAME}' found under {root} "
        "(searched this directory, its children and grandchildren)"
    )


def walk_stats(root: Path) -> tuple[int, int]:
    """Return (file count, total bytes) without following symlinks."""
    count = 0
    total = 0
    for dirpath, _dirnames, filenames in os.walk(root, followlinks=False):
        for name in filenames:
            count += 1
            try:
                total += os.path.getsize(os.path.join(dirpath, name))
            except OSError:
                pass
    return count, total


def find_catalog(aa: Path) -> Path | None:
    if not aa.is_dir():
        return None
    preferred = aa / "catalog.bin"
    if preferred.is_file():
        return preferred
    for p in sorted(aa.iterdir()):
        if p.is_file() and p.name.startswith("catalog") and p.suffix in (".bin", ".json", ".hash"):
            return p
    return None


def check(root: Path, expected: str) -> tuple[Report, dict[str, object]]:
    report = Report()
    meta: dict[str, object] = {
        "input": str(root),
        "expected_version": expected,
    }

    depot, problem = locate_depot(root)
    if depot is None:
        report.fail("depot location", problem or "not found")
        return report, meta

    meta["depot"] = str(depot)
    report.ok("depot location", str(depot))

    # ── the Linux marker ────────────────────────────────────────────────────
    player = depot / "UnityPlayer.so"
    machine = elf_machine(player)
    if machine is None:
        report.fail("UnityPlayer.so", "not a 64-bit ELF -- is this really the Linux depot?")
    elif machine == EM_X86_64:
        report.ok("UnityPlayer.so", "ELF64 x86-64 (Linux depot)")
    elif machine == EM_AARCH64:
        report.warn(
            "UnityPlayer.so",
            "ELF64 AArch64 -- not the x86-64 Linux depot; unusual but not fatal",
        )
    else:
        report.warn("UnityPlayer.so", f"ELF64 with unexpected e_machine={machine}")

    launcher = depot / "Hollow Knight Silksong.x86_64"
    if launcher.is_file():
        report.ok("Hollow Knight Silksong.x86_64", human(launcher.stat().st_size))
    else:
        report.warn(
            "Hollow Knight Silksong.x86_64",
            "missing; not needed by M2, but its absence suggests a partial copy",
        )

    # ── the data directory ──────────────────────────────────────────────────
    data = depot / DATA_DIR_NAME
    if not data.is_dir():
        report.fail(DATA_DIR_NAME, "missing")
        return report, meta
    report.ok(DATA_DIR_NAME, str(data))

    ggm = data / "globalgamemanagers"
    if not ggm.is_file():
        report.fail("globalgamemanagers", "missing")
    else:
        parsed = read_unity_version(ggm)
        if parsed is None:
            report.fail("globalgamemanagers", "no Unity version string in the first 4 KiB")
        else:
            found = str(parsed["version"])
            meta["unity_version"] = found
            meta["unity_version_method"] = parsed["method"]
            detail = f"Unity {found} ({parsed['method']})"
            if parsed["method"] == "header" and parsed["file_size"] not in (None, 0):
                actual = parsed["actual_size"]
                if parsed["file_size"] != actual:
                    report.warn(
                        "globalgamemanagers header",
                        f"header says {parsed['file_size']} bytes, file is {actual} "
                        "-- possibly a truncated copy",
                    )
            if found == expected:
                report.ok("Unity version", detail + f", matches {expected}")
            elif found.startswith(expected):
                report.warn(
                    "Unity version",
                    detail + f"; expected exactly {expected}",
                )
            elif "-" in found:
                report.fail(
                    "Unity version",
                    detail + (
                        f"; this is an internal Unity branch, not {expected}. "
                        "M2 must re-stamp it with bundle-surgery set-unity-version"
                    ),
                )
            else:
                report.fail(
                    "Unity version",
                    detail + f"; expected {expected}. Fetch the matching engine.",
                )

    for name in ("globalgamemanagers.assets", "resources.assets"):
        p = data / name
        if p.is_file():
            report.ok(name, human(p.stat().st_size))
        else:
            report.fail(name, "missing -- needed for the shader retarget")

    # ── managed assemblies ──────────────────────────────────────────────────
    managed = data / "Managed"
    if not managed.is_dir():
        report.fail("Managed/", "missing")
    else:
        dlls = [p for p in managed.iterdir() if p.is_file() and p.suffix.lower() == ".dll"]
        report.ok("Managed/", f"{len(dlls)} DLL(s), {human(sum(p.stat().st_size for p in dlls))}")

        for name, required in (
            ("Assembly-CSharp.dll", True),
            ("Unity.InputSystem.dll", True),
            ("UnityEngine.UI.dll", False),
            ("TeamCherry.TK2D.dll", False),
            ("Unity.TextMeshPro.dll", False),
        ):
            p = managed / name
            if p.is_file():
                report.ok(f"Managed/{name}", human(p.stat().st_size))
            elif required:
                report.fail(f"Managed/{name}", "missing -- the converter needs it")
            else:
                report.warn(f"Managed/{name}", "missing")

        mono_bcl = managed / "mscorlib.dll"
        if mono_bcl.is_file():
            report.info(
                "Managed/mscorlib.dll",
                "present (Mono BCL). Do NOT feed it to IL2CPP -- "
                "use the unityaot-linux BCL instead.",
            )

    # ── Addressables content ────────────────────────────────────────────────
    aa = data / "StreamingAssets" / "aa"
    if not aa.is_dir():
        report.fail("StreamingAssets/aa/", "missing")
    else:
        catalog = find_catalog(aa)
        if catalog is None:
            report.fail("StreamingAssets/aa/catalog", "no catalog*.bin/.json found")
        else:
            report.ok("StreamingAssets/aa/catalog", catalog.name)
        settings = aa / "settings.json"
        if settings.is_file():
            report.ok("StreamingAssets/aa/settings.json", human(settings.stat().st_size))
        else:
            report.warn("StreamingAssets/aa/settings.json", "missing")

        platform = aa / AA_PLATFORM
        if not platform.is_dir():
            others = [p.name for p in aa.iterdir() if p.is_dir()]
            report.fail(
                f"StreamingAssets/aa/{AA_PLATFORM}/",
                "missing; found: " + (", ".join(others) if others else "(no platform dirs)"),
            )
        else:
            bundles = [
                p
                for p in platform.rglob("*")
                if p.is_file() and p.suffix.lower() == ".bundle"
            ]
            n = len(bundles)
            total = sum(p.stat().st_size for p in bundles)
            meta["bundles"] = n
            meta["bundle_bytes"] = total
            if n == 0:
                report.fail(
                    f"StreamingAssets/aa/{AA_PLATFORM}/ bundles",
                    "no *.bundle files -- the copy is incomplete or not the Linux depot",
                )
            elif n < MIN_BUNDLES:
                report.warn(
                    f"StreamingAssets/aa/{AA_PLATFORM}/ bundles",
                    f"{n} bundle(s), {human(total)}; a complete copy has ~2000",
                )
            else:
                report.ok(
                    f"StreamingAssets/aa/{AA_PLATFORM}/ bundles",
                    f"{n} bundle(s), {human(total)}",
                )

    # ── plugins / Steam ─────────────────────────────────────────────────────
    plugins = data / "Plugins" / "x86_64"
    if plugins.is_dir():
        names = {p.name for p in plugins.iterdir() if p.is_file()}
        if "libsteam_api.so" in names:
            report.ok(
                "Plugins/x86_64/libsteam_api.so",
                "present (Linux x86-64; M2 needs a HarmonyOS stub under this name)",
            )
        elif "steam_api64.dll" in names:
            report.fail(
                "Plugins/x86_64/",
                "contains steam_api64.dll -- this is a Windows depot, not 1030303",
            )
        else:
            report.warn("Plugins/x86_64/libsteam_api.so", "missing")
    else:
        report.warn("Plugins/x86_64/", "missing")

    # ── size sanity ─────────────────────────────────────────────────────────
    files, total = walk_stats(depot)
    meta["files"] = files
    meta["bytes"] = total
    if total < WARN_DEPOT_BYTES:
        report.warn(
            "depot size",
            f"{human(total)} across {files} files; a complete Linux depot is ~9-15 GB",
        )
    else:
        report.ok("depot size", f"{human(total)} across {files} files")

    return report, meta


def print_report(report: Report, meta: dict[str, object]) -> None:
    print("SilkSong-Neon M2 depot check")
    if "depot" in meta:
        print(f"  depot:          {meta['depot']}")
    else:
        print(f"  input:          {meta.get('input')}")
    print(f"  expected Unity: {meta.get('expected_version')}")
    if "unity_version" in meta:
        print(f"  found Unity:    {meta['unity_version']}")
    print()

    width = max((len(i["name"]) for i in report.items), default=0)
    for item in report.items:
        label = f"[ {item['level']:<4} ]"
        line = f"{label} {item['name']:<{width}}"
        if item["detail"]:
            line += f"  {item['detail']}"
        print(line)

    s = report.summary()
    print()
    print(f"Summary: {s[OK]} OK, {s[WARN]} WARN, {s[FAIL]} FAIL, {s[INFO]} INFO")
    if report.failures:
        print("Verdict: NOT READY -- fix the FAIL items above before building M2.")
    else:
        print("Verdict: READY for M2." + (" Review the WARN items." if s[WARN] else ""))


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description="Validate a Steam Linux depot (1030303) for the SilkSong-Neon M2 pipeline.",
    )
    ap.add_argument("path", help="depot folder, or a parent that contains it")
    ap.add_argument(
        "--expected-version",
        default=EXPECTED_VERSION,
        help=f"Unity version the engine was fetched for (default: {EXPECTED_VERSION})",
    )
    ap.add_argument("--json", action="store_true", help="emit machine-readable JSON")
    args = ap.parse_args(argv)

    root = Path(args.path)
    if not root.exists():
        print(f"error: no such path: {root}", file=sys.stderr)
        return 2

    report, meta = check(root, args.expected_version)

    if args.json:
        payload = {
            "ok": not report.failures,
            "meta": meta,
            "checks": report.items,
            "summary": report.summary(),
        }
        print(json.dumps(payload, indent=2, ensure_ascii=False))
    else:
        print_report(report, meta)

    return 1 if report.failures else 0


if __name__ == "__main__":
    sys.exit(main())

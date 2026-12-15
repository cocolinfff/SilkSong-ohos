#!/usr/bin/env python3
"""M2 device-side asset push + lightweight data.apk builder.

SilkSong-Neon M2 runs the stock Android Unity engine (libunity.so) on HarmonyOS
PC.  The engine reads its player image from a ZIP whose layout mimics an APK:
``jar:file://<getPackageCodePath()>!/assets/bin/Data/...`` and
``.../assets/aa/{catalog.bin,settings.json}``.  The multi-gigabyte Addressables
bundles are NOT packed into that ZIP; the catalog's content-root token is
repointed at a directory on the device that the app process can read.

Device layout (verified on MateBook Pro S, HarmonyOS PC)
-----------------------------------------------------------------
App-side view (what the app process / FakeJNI config uses):

    /data/storage/el2/base/files/silksong/data.apk              (ZIP, ~90 MB)
    /data/storage/el2/base/files/silksong/aa/StandaloneLinux64/  (2,226 bundles)

hdc shell view (what `hdc shell` sees; app view is a per-app namespace):

    /data/app/el2/100/base/com.silksong.neon/files/silksong/...

IMPORTANT hdc quirks discovered on this device:

* Plain ``hdc file send`` into the app sandbox is denied (SELinux).  You MUST
  pass ``-b com.silksong.neon``: it routes through the debug-app data channel,
  creates files owned by the app uid (20020198) with the right SELinux label,
  and can create whole directory trees (but the parent of a new directory must
  already exist; empty directories are rejected).
* ``hdc file send`` exits 0 even when it prints ``[Fail]`` -- always parse the
  output / verify remote sizes.
* ``hdc shell`` runs as uid 2000 and can read/unlink inside the app's
  debug_hap_data_file directory (host view) but cannot create files there.
  We use that only for listing sizes and removing tiny sentinel files.

Commands
--------
    python -I scripts/m2_push_assets.py status
    python -I scripts/m2_push_assets.py push [--dry-run] [--jobs N] [--verify]
    python -I scripts/m2_push_assets.py push --bulk [--dry-run]
    python -I scripts/m2_push_assets.py build-apk [--push] [--metadata PATH]
    python -I scripts/m2_push_assets.py build-apk --out PATH --content-root PATH

``push`` is incremental: remote files are listed with
``find ... -printf '%s %P\\n'`` and any file whose size already matches the
local file is skipped.  Missing/mismatched files are sent with
``hdc file send -b com.silksong.neon`` (concurrent workers).  ``--bulk`` sends
the whole tree as one directory transfer and then repairs any size mismatch.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import zipfile
import zlib
from pathlib import Path
from typing import Iterable

# --------------------------------------------------------------------------- defaults

ROOT = Path(r"D:\SilkSong-Neon")
STAGING = ROOT / "build" / "m2-staging"
GAME_DATA = STAGING / "game_data"
BUNDLE_SRC = GAME_DATA / "StreamingAssets" / "aa" / "StandaloneLinux64"
ENGINE_RESOURCES = STAGING / "unity-android" / "Data" / "Resources" / "unity default resources"
BUNDLE_SURGERY = STAGING / "tools" / "bundle-surgery" / "BundleSurgery.exe"
IL2CPP_DATA = ROOT / "build" / "m2-il2cpp" / "data"
DEVICE_OUT = ROOT / "build" / "m2-device"

DEFAULT_PACKAGE = "com.silksong.ohos"
DEFAULT_ENDPOINT = (os.environ.get("OHOS_DEVICE", "").strip()
                    or os.environ.get("SILK_HDC_ENDPOINT", "").strip())
DEFAULT_HDC = r"C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony\toolchains\hdc.exe"

# app-process view (POSIX namespace of the HAP)
APP_FILES_DIR = "/data/storage/el2/base/files"
APP_SILKSONG_DIR = APP_FILES_DIR + "/silksong"
APP_AA_DIR = APP_SILKSONG_DIR + "/aa"
CONTENT_ROOT_DEFAULT = APP_AA_DIR  # 40 bytes; catalog token budget is 56
APP_DATA_APK = APP_SILKSONG_DIR + "/data.apk"

# hdc shell view of the same files
HOST_FILES_DIR = "/data/app/el2/100/base/{pkg}/files"
HOST_SILKSONG_DIR = HOST_FILES_DIR + "/silksong"

UNITY_VERSION = "6000.0.61f1"
CATALOG_TOKEN = b"{UnityEngine.AddressableAssets.Addressables.RuntimePath}"
CATALOG_TOKEN_LEN = len(CATALOG_TOKEN)  # 56
METADATA_MAGIC = 0xFAB11BAF

LEVEL_RE = re.compile(r"^level\d+$")
SHARED_RE = re.compile(r"^sharedassets\d+\.assets$")


# --------------------------------------------------------------------------- hdc helpers

def find_hdc(explicit: str | None = None) -> str:
    for cand in (
        explicit,
        os.environ.get("SILK_HDC"),
        os.environ.get("HDC"),
        DEFAULT_HDC,
        shutil.which("hdc"),
    ):
        if cand and Path(cand).is_file():
            return str(cand)
    raise SystemExit(
        "hdc not found (set SILK_HDC or pass --hdc; expected at "
        f"{DEFAULT_HDC})"
    )


def _env() -> dict:
    env = dict(os.environ)
    env["MSYS_NO_PATHCONV"] = "1"
    return env


def hdc_raw(hdc: str, args: list[str], timeout: float = 120.0) -> subprocess.CompletedProcess:
    return subprocess.run(
        [hdc] + [str(a) for a in args],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
        env=_env(),
    )


def _out(p: subprocess.CompletedProcess) -> str:
    return ((p.stdout or "") + (p.stderr or "")).strip()


def ensure_target(hdc: str, endpoint: str, timeout: int = 20) -> str:
    """Return a working hdc target key, connecting if needed."""

    def _alive(key: str) -> bool:
        try:
            p = hdc_raw(hdc, ["-t", key, "shell", "echo", "silksong_w12_ping"], timeout=15)
        except (subprocess.TimeoutExpired, OSError):
            return False
        return "silksong_w12_ping" in _out(p)

    try:
        p = hdc_raw(hdc, ["list", "targets", "-v"], timeout=15)
    except (subprocess.TimeoutExpired, OSError) as e:
        raise SystemExit(f"hdc list targets failed: {e}")
    connected: list[str] = []
    for line in _out(p).splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[2].lower() == "connected":
            connected.append(parts[0])
    for key in connected:
        if key == endpoint and _alive(key):
            return key
    for key in connected:
        if _alive(key):
            return key
    if not endpoint:
        raise SystemExit(
            "no hdc endpoint configured: pass --endpoint IP:PORT or set OHOS_DEVICE")
    try:
        hdc_raw(hdc, ["tconn", endpoint], timeout=25)
    except (subprocess.TimeoutExpired, OSError):
        pass
    deadline = time.time() + timeout
    while time.time() < deadline:
        if _alive(endpoint):
            return endpoint
        try:
            p = hdc_raw(hdc, ["list", "targets", "-v"], timeout=15)
            for line in _out(p).splitlines():
                parts = line.split()
                if len(parts) >= 3 and parts[2].lower() == "connected" and _alive(parts[0]):
                    return parts[0]
        except (subprocess.TimeoutExpired, OSError):
            pass
        time.sleep(1)
    raise SystemExit(f"no working hdc target (tried endpoint {endpoint})")


def device_shell(hdc: str, target: str, command: str, timeout: float = 120.0) -> str:
    p = hdc_raw(hdc, ["-t", target, "shell", command], timeout=timeout)
    return _out(p)


def hdc_send_file(
    hdc: str,
    target: str,
    local: Path | str,
    remote_app_view: str,
    package: str,
    timeout: float = 6 * 3600,
) -> tuple[bool, str]:
    """Send one file or directory into the debug app sandbox with -b.

    Returns (ok, message).  ok requires the hdc "FileTransfer finish" marker and
    no "[Fail]" line; hdc's exit status is 0 even on failure, so it is ignored.
    """
    p = hdc_raw(
        hdc,
        ["-t", target, "file", "send", "-b", package, str(local), remote_app_view],
        timeout=timeout,
    )
    text = _out(p)
    ok = ("FileTransfer finish" in text) and ("[Fail]" not in text)
    return ok, text


# --------------------------------------------------------------------------- tree manifests

def local_tree(src: Path) -> dict[str, tuple[Path, int]]:
    """relative POSIX path -> (Path, size) for every regular file under src."""
    if not src.is_dir():
        raise SystemExit(f"local bundle tree missing: {src}")
    out: dict[str, tuple[Path, int]] = {}
    for dirpath, dirnames, filenames in os.walk(src):
        dirnames.sort()
        for name in sorted(filenames):
            p = Path(dirpath) / name
            rel = p.relative_to(src).as_posix()
            out[rel] = (p, p.stat().st_size)
    return out


def remote_tree(hdc: str, target: str, host_root: str) -> dict[str, int]:
    """List regular files under host_root as rel -> size (empty if absent)."""
    cmd = f"find '{host_root}' -type f -printf '%s %P\\n' 2>/dev/null"
    text = device_shell(hdc, target, cmd, timeout=180)
    out: dict[str, int] = {}
    for line in text.splitlines():
        line = line.strip()
        if not line:
            continue
        parts = line.split(None, 1)
        if len(parts) != 2:
            continue
        try:
            size = int(parts[0])
        except ValueError:
            continue
        out[parts[1]] = size
    return out


# --------------------------------------------------------------------------- remote dir creation

def _is_dir(hdc: str, target: str, host_path: str) -> bool:
    out = device_shell(hdc, target, f"test -d '{host_path}' && echo __yes__ || echo __no__", timeout=20)
    return "__yes__" in out


def ensure_remote_dirs(
    hdc: str,
    target: str,
    package: str,
    host_files_dir: str,
    app_files_dir: str,
    remote_subdirs: Iterable[str],
    mkdir_tool_dir: Path,
) -> list[str]:
    """Create the silksong/aa/StandaloneLinux64 tree inside the app sandbox.

    hdc file send -b refuses empty directories, so each missing directory is
    created by sending a one-file sentinel directory to its (non-existent)
    target path; the sentinel file is then unlinked via the host view.
    """
    created: list[str] = []
    subdirs = sorted(set(remote_subdirs), key=lambda s: (s.count("/"), s))
    needed = ["silksong", "silksong/aa", "silksong/aa/StandaloneLinux64"] + [
        "silksong/aa/StandaloneLinux64/" + s for s in subdirs if s
    ]
    # de-dup preserving depth order
    seen: set[str] = set()
    ordered = []
    for rel in needed:
        if rel not in seen:
            seen.add(rel)
            ordered.append(rel)
    for rel in sorted(ordered, key=lambda s: (s.count("/"), s)):
        host_path = f"{host_files_dir}/{rel}"
        if _is_dir(hdc, target, host_path):
            continue
        app_path = f"{app_files_dir}/{rel}"
        ok, text = hdc_send_file(hdc, target, mkdir_tool_dir, app_path, package, timeout=120)
        if not ok:
            raise SystemExit(f"mkdir via hdc failed for {app_path}: {text}")
        device_shell(hdc, target, f"rm -f '{host_path}/.keep'", timeout=20)
        created.append(app_path)
    return created


# --------------------------------------------------------------------------- transfer workers

class Progress:
    def __init__(self, total_files: int, total_bytes: int, start_matching_bytes: int = 0,
                 start_matching_files: int = 0):
        self.lock = threading.Lock()
        self.total_files = total_files
        self.total_bytes = total_bytes
        self.done_files = 0
        self.done_bytes = 0
        self.start = time.time()
        self.last_print = 0.0
        self.start_matching_bytes = start_matching_bytes
        self.start_matching_files = start_matching_files
        self.failures: list[tuple[str, str]] = []

    def add(self, nbytes: int, force: bool = False) -> None:
        with self.lock:
            self.done_files += 1
            self.done_bytes += nbytes
            now = time.time()
            if force or now - self.last_print >= 5.0 or self.done_files == self.total_files:
                self.last_print = now
                elapsed = max(now - self.start, 1e-6)
                rate = self.done_bytes / elapsed / 1e6  # MB/s (decimal)
                overall_done = self.start_matching_bytes + self.done_bytes
                overall_rate = (overall_done / (now - self.start + 1e-6)) if self.start_matching_bytes == 0 else rate
                remaining = max(self.total_bytes - overall_done, 0)
                eta = remaining / (rate * 1e6) if rate > 0 else 0
                print(
                    f"[push] {self.done_files}/{self.total_files} files  "
                    f"{overall_done/1e9:.2f}/{self.total_bytes/1e9:.2f} GB  "
                    f"{rate:.2f} MB/s  ETA {eta/60:.1f} min  "
                    f"elapsed {(now-self.start)/60:.1f} min",
                    flush=True,
                )


def transfer_one(
    hdc: str,
    target: str,
    package: str,
    local: Path,
    size: int,
    remote_app_path: str,
) -> tuple[bool, str, float]:
    t0 = time.time()
    ok, text = hdc_send_file(hdc, target, local, remote_app_path, package)
    dt = time.time() - t0
    if not ok:
        return False, text, dt
    return True, "", dt


def run_transfers(
    hdc: str,
    target: str,
    package: str,
    items: list[tuple[str, Path, int, str]],  # rel, local, size, remote_app_path
    jobs: int,
    total_bytes: int,
    start_matching_bytes: int,
) -> list[tuple[str, str]]:
    failures: list[tuple[str, str]] = []
    if not items:
        return failures
    prog = Progress(len(items), total_bytes, start_matching_bytes=start_matching_bytes)
    lock = threading.Lock()
    print(f"[push] sending {len(items)} file(s) with {jobs} worker(s)...", flush=True)

    def send(rel: str, local: Path, size: int, remote: str) -> tuple[str, bool, str, int]:
        ok, msg, _ = transfer_one(hdc, target, package, local, size, remote)
        if not ok:
            # one retry for transient failures
            ok, msg2, _ = transfer_one(hdc, target, package, local, size, remote)
            if not ok:
                msg = msg2 or msg
        prog.add(size)
        return rel, ok, msg, size

    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, jobs)) as ex:
        futures = {
            ex.submit(send, rel, local, size, remote): rel for rel, local, size, remote in items
        }
        for fut in concurrent.futures.as_completed(futures):
            try:
                rel, ok, msg, _ = fut.result()
            except Exception as e:  # noqa: BLE001
                rel = futures[fut]
                ok, msg = False, f"{type(e).__name__}: {e}"
            if not ok:
                with lock:
                    failures.append((rel, msg))
                print(f"[push] FAIL {rel}: {msg.splitlines()[-1] if msg else ''}", flush=True)
    return failures


# --------------------------------------------------------------------------- push command

def host_roots(package: str) -> tuple[str, str]:
    host_silk = HOST_FILES_DIR.format(pkg=package) + "/silksong"
    return host_silk, host_silk + "/aa/StandaloneLinux64"


def do_status(args: argparse.Namespace) -> int:
    hdc = find_hdc(args.hdc)
    target = args.target or ensure_target(hdc, args.endpoint)
    src = Path(args.bundle_src)
    package = args.package
    host_silk, host_bundles = host_roots(package)
    local = local_tree(src)
    remote = remote_tree(hdc, target, host_bundles)
    local_bytes = sum(s for _, s in local.values())
    remote_bytes = sum(remote.values())
    matching = [rel for rel, (_, s) in local.items() if remote.get(rel) == s]
    mismatched = [rel for rel in local if rel in remote and remote[rel] != local[rel][1]]
    missing = [rel for rel in local if rel not in remote]
    match_bytes = sum(local[rel][1] for rel in matching)
    need_bytes = local_bytes - match_bytes
    report = {
        "target": target,
        "package": package,
        "local_root": str(src),
        "remote_app_view": APP_FILES_DIR + "/silksong/aa/StandaloneLinux64",
        "remote_host_view": host_bundles,
        "local_files": len(local),
        "local_bytes": local_bytes,
        "remote_files": len(remote),
        "remote_bytes": remote_bytes,
        "matching_files": len(matching),
        "mismatched_files": len(mismatched),
        "missing_files": len(missing),
        "bytes_to_transfer": need_bytes,
    }
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(f"target            : {target}")
        print(f"local             : {src}")
        print(f"                    {len(local)} files, {local_bytes/1e9:.3f} GB")
        print(f"remote (hdc shell): {host_bundles}")
        print(f"                    {len(remote)} files, {remote_bytes/1e9:.3f} GB")
        print(f"remote (app view) : {APP_FILES_DIR}/silksong/aa/StandaloneLinux64")
        print(f"matching by size  : {len(matching)}/{len(local)} files, {match_bytes/1e9:.3f} GB")
        print(f"mismatched        : {len(mismatched)} files")
        print(f"missing           : {len(missing)} files")
        print(f"to transfer       : {need_bytes/1e9:.3f} GB")
    return 0


def do_push(args: argparse.Namespace) -> int:
    hdc = find_hdc(args.hdc)
    target = args.target or ensure_target(hdc, args.endpoint)
    src = Path(args.bundle_src)
    package = args.package
    jobs = max(1, int(args.jobs))
    host_silk, host_bundles = host_roots(package)
    app_bundles = APP_AA_DIR + "/StandaloneLinux64"
    local = local_tree(src)
    if not local:
        raise SystemExit(f"no files under {src}")
    local_bytes = sum(s for _, s in local.values())

    remote = remote_tree(hdc, target, host_bundles)
    matching = {rel for rel, (_, s) in local.items() if remote.get(rel) == s}
    to_send = [rel for rel in local if rel not in matching]
    match_bytes = sum(local[rel][1] for rel in matching)
    need_bytes = local_bytes - match_bytes

    print(f"[plan] local {len(local)} files / {local_bytes/1e9:.3f} GB", flush=True)
    print(
        f"[plan] remote {len(remote)} files; match-by-size {len(matching)} "
        f"({match_bytes/1e9:.3f} GB); to send {len(to_send)} files "
        f"({need_bytes/1e9:.3f} GB)",
        flush=True,
    )

    # Directory skeleton (local dirs relative to bundle root)
    local_dirs: set[str] = set()
    for rel in local:
        parent = rel.rsplit("/", 1)[0] if "/" in rel else ""
        while parent:
            local_dirs.add(parent)
            parent = parent.rsplit("/", 1)[0] if "/" in parent else ""

    if args.dry_run:
        missing = [rel for rel in to_send if rel not in remote][:10]
        print("[dry-run] would create missing dirs:", sorted(local_dirs) or "(none)")
        print("[dry-run] first files to send:", missing or to_send[:10])
        return 0

    # Ensure remote directory tree exists.  For primary dirs (silksong/aa/
    # StandaloneLinux64) we need all ancestors; do a generic prefix walk.
    host_files = HOST_FILES_DIR.format(pkg=package)
    bulk_fresh = bool(args.bulk and not remote and to_send)

    def make_dirs(rel_dirs: list[str]) -> int:
        with tempfile.TemporaryDirectory(prefix="m2_push_mkdir_") as td:
            mk = Path(td) / "mk"
            mk.mkdir()
            (mk / ".keep").write_bytes(b"k")
            seen: set[str] = set()
            ordered = []
            for rel in rel_dirs:
                if rel not in seen:
                    seen.add(rel)
                    ordered.append(rel)
            ordered.sort(key=lambda s: (s.count("/"), s))
            made = 0
            for rel in ordered:
                host_path = f"{host_files}/{rel}"
                if _is_dir(hdc, target, host_path):
                    continue
                app_path = f"{APP_FILES_DIR}/{rel}"
                ok, text = hdc_send_file(hdc, target, mk, app_path, package, timeout=120)
                if not ok:
                    raise SystemExit(f"mkdir via hdc failed for {app_path}: {text}")
                device_shell(hdc, target, f"rm -f '{host_path}/.keep'", timeout=20)
                made += 1
            return made

    if bulk_fresh:
        # Bulk directory transfer needs the target root to NOT exist (hdc
        # creates it from the local directory's contents).  Only create the
        # parent silksong/aa here; remove any stale empty root first.
        created = make_dirs(["silksong", "silksong/aa"])
        if created:
            print(f"[push] created {created} remote dir(s)", flush=True)
        # created is the int count returned by make_dirs()
        device_shell(hdc, target, f"rm -rf '{host_bundles}'", timeout=60)
        print(f"[push] bulk sending whole tree {src} -> {app_bundles}", flush=True)
        t0 = time.time()
        ok, text = hdc_send_file(hdc, target, src, app_bundles, package, timeout=12 * 3600)
        dt = max(time.time() - t0, 1e-6)
        print(
            f"[push] bulk result ok={ok} {local_bytes/1e9:.3f} GB in {dt/60:.1f} min "
            f"({local_bytes/dt/1e6:.2f} MB/s): {text.splitlines()[-1] if text else ''}",
            flush=True,
        )
        # verify / repair by size
        remote = remote_tree(hdc, target, host_bundles)
        matching = {rel for rel, (_, s) in local.items() if remote.get(rel) == s}
        to_send = [rel for rel in local if rel not in matching]
        match_bytes = sum(local[rel][1] for rel in matching)
        print(f"[push] post-bulk mismatches/missing: {len(to_send)} file(s)", flush=True)
        if to_send:
            make_dirs(
                ["silksong/aa/StandaloneLinux64"]
                + ["silksong/aa/StandaloneLinux64/" + d for d in local_dirs]
            )

    if not bulk_fresh:
        rel_dirs = ["silksong", "silksong/aa", "silksong/aa/StandaloneLinux64"] + [
            "silksong/aa/StandaloneLinux64/" + d
            for d in sorted(local_dirs, key=lambda s: (s.count("/"), s))
        ]
        created = make_dirs(rel_dirs)
        if created:
            print(f"[push] created {created} remote dir(s)", flush=True)

    failures: list[tuple[str, str]] = []
    if to_send:
        items = [
            (rel, local[rel][0], local[rel][1], f"{app_bundles}/{rel}")
            for rel in sorted(to_send)
        ]
        t0 = time.time()
        failures = run_transfers(
            hdc, target, package, items, jobs, local_bytes,
            start_matching_bytes=match_bytes,
        )
        dt = max(time.time() - t0, 1e-6)
        sent_bytes = sum(sz for _, _, sz, _ in items)
        print(
            f"[push] sent {sent_bytes/1e9:.3f} GB in {dt/60:.1f} min "
            f"({sent_bytes/dt/1e6:.2f} MB/s)",
            flush=True,
        )

    # Final verification by size (always; hdc exit codes are unreliable)
    remote2 = remote_tree(hdc, target, host_bundles)
    bad = [
        (rel, local[rel][1], remote2.get(rel))
        for rel in local
        if remote2.get(rel) != local[rel][1]
    ]
    if bad:
        print(f"[verify] FAIL: {len(bad)} file(s) missing or size-mismatched", flush=True)
        for rel, ls, rs in bad[:20]:
            print(f"    {rel}: local={ls} remote={rs}", flush=True)
        return 1
    extra = sorted(set(remote2) - set(local))
    print(
        f"[verify] OK: all {len(local)} files present with matching size "
        f"({local_bytes/1e9:.3f} GB) on {target}",
        flush=True,
    )
    if extra:
        print(f"[verify] note: {len(extra)} extra file(s) on device outside local set:", flush=True)
        for rel in extra[:20]:
            print(f"    {rel}", flush=True)
    return 1 if failures and bad else 0


# --------------------------------------------------------------------------- data.apk builder

def run_surgery(tool: Path, args: list[str], label: str) -> str:
    if not tool.is_file():
        raise SystemExit(f"bundle-surgery tools not built: {tool}")
    p = subprocess.run(
        [str(tool)] + [str(a) for a in args],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=600,
    )
    text = ((p.stdout or "") + (p.stderr or "")).strip()
    if p.returncode != 0:
        raise SystemExit(f"BundleSurgery {label} failed (exit {p.returncode}):\n{text}")
    return text


def numbered(data_dir: Path, pattern: re.Pattern) -> list[str]:
    return sorted(
        (n for n in os.listdir(data_dir) if pattern.match(n)),
        key=lambda s: (len(s), s),
    )


def streamed_data(data_dir: Path) -> list[str]:
    return sorted(
        n for n in os.listdir(data_dir)
        if n.endswith(".resS") or n.endswith(".resource")
    )


def retarget_to_android_bytes(path: Path) -> None:
    """Stamp TargetPlatform=13 (Android) in a SerializedFile header.

    Same byte poke as SilksongAndroid PlayerImage.retargetToAndroid: the int
    sits immediately after the NUL-terminated Unity version string starting at
    offset 48.  Must run after set-unity-version (which can change the string
    length).
    """
    b = bytearray(path.read_bytes())
    i = 48
    while i < len(b) and b[i] != 0:
        i += 1
    if i + 4 >= len(b):
        raise SystemExit(f"{path.name}: no version string to retarget after offset 48")
    at = i + 1
    b[at:at + 4] = (13).to_bytes(4, "little")
    path.write_bytes(bytes(b))


def guid_from_metadata(metadata: Path) -> str:
    sha = hashlib.sha256(metadata.read_bytes()).hexdigest()
    h = hashlib.md5(sha.encode("ascii")).hexdigest()
    return f"{h[0:8]}-{h[8:12]}-{h[12:16]}-{h[16:20]}-{h[20:32]}"


def find_metadata(explicit: str | None, il2cpp_data: Path) -> Path:
    candidates: list[Path] = []
    if explicit:
        candidates.append(Path(explicit))
    candidates += [
        il2cpp_data / "Metadata" / "global-metadata.dat",
        ROOT / "build" / "m2-il2cpp" / "data" / "Metadata" / "global-metadata.dat",
        ROOT / "build" / "m2" / "global-metadata.dat",
        ROOT / "work" / "m2" / "data" / "Managed" / "Metadata" / "global-metadata.dat",
        ROOT / "work" / "m2" / "data" / "Metadata" / "global-metadata.dat",
    ]
    for c in candidates:
        if c.is_file() and c.stat().st_size > 0:
            return c
    raise SystemExit(
        "global-metadata.dat not found (Worker 11 output). Checked:\n  "
        + "\n  ".join(str(c) for c in candidates)
        + "\nPass --metadata PATH once the IL2CPP conversion has finished."
    )


def add_stored_file(zf: zipfile.ZipFile, src: Path, arcname: str) -> int:
    """Add a STORED entry with CRC/size in the local header (no descriptor)."""
    size = src.stat().st_size
    crc = 0
    with open(src, "rb") as f:
        while True:
            chunk = f.read(4 * 1024 * 1024)
            if not chunk:
                break
            crc = zlib.crc32(chunk, crc) & 0xFFFFFFFF
    zi = zipfile.ZipInfo(arcname, date_time=(2026, 1, 1, 0, 0, 0))
    zi.compress_type = zipfile.ZIP_STORED
    zi.external_attr = 0o100644 << 16
    zi.file_size = size
    zi.compress_size = size
    zi.CRC = crc
    zi.flag_bits &= ~0x08  # no data descriptor
    with open(src, "rb") as fin, zf.open(zi, "w", force_zip64=size > 0x7FFFFFFF) as fout:
        while True:
            chunk = fin.read(4 * 1024 * 1024)
            if not chunk:
                break
            fout.write(chunk)
    return size


def add_stored_tree(zf: zipfile.ZipFile, root: Path, prefix: str) -> tuple[int, int]:
    n = 0
    total = 0
    files: list[Path] = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames.sort()
        for name in sorted(filenames):
            files.append(Path(dirpath) / name)
    files.sort(key=lambda p: p.relative_to(root).as_posix())
    for f in files:
        rel = f.relative_to(root).as_posix()
        total += add_stored_file(zf, f, f"{prefix}/{rel}")
        n += 1
    return n, total


def do_build_apk(args: argparse.Namespace) -> int:
    game_data = Path(args.game_data)
    engine_res = Path(args.engine_resources)
    il2cpp_data = Path(args.il2cpp_data)
    tool = Path(args.bundle_surgery)
    out_dir = Path(args.out_dir)
    out_apk = Path(args.out) if args.out else out_dir / "data.apk"
    content_root = args.content_root.rstrip("/")

    if len(content_root.encode("ascii")) > CATALOG_TOKEN_LEN:
        raise SystemExit(
            f"content root {content_root!r} is {len(content_root)} bytes; "
            f"catalog token budget is {CATALOG_TOKEN_LEN} bytes"
        )
    if not game_data.is_dir():
        raise SystemExit(f"game data dir missing: {game_data}")
    if not engine_res.is_file():
        raise SystemExit(f"Android engine built-in resources missing: {engine_res}")

    metadata = find_metadata(args.metadata, il2cpp_data)
    mbytes = metadata.read_bytes()
    import struct
    magic = struct.unpack_from("<I", mbytes, 0)[0]
    if magic != METADATA_MAGIC:
        raise SystemExit(f"{metadata}: magic {magic:#010x} != {METADATA_MAGIC:#010x}")
    print(f"[apk] metadata: {metadata} ({len(mbytes)} bytes, magic {magic:#010x})", flush=True)

    image = out_dir / "image"
    aa_dir = out_dir / "aa"
    if image.exists():
        shutil.rmtree(image)
    if aa_dir.exists():
        shutil.rmtree(aa_dir)
    (image / "Resources").mkdir(parents=True)
    (image / "Managed" / "Metadata").mkdir(parents=True)
    (image / "Managed" / "Resources").mkdir(parents=True)
    aa_dir.mkdir(parents=True)

    # 1. Shader-bearing SerializedFiles: strip to Vulkan slice + TargetPlatform=Android
    shader_files = [n for n in ("globalgamemanagers.assets", "resources.assets")
                    if (game_data / n).is_file()]
    shader_files += numbered(game_data, SHARED_RE)
    for name in shader_files:
        src = game_data / name
        dst = image / name
        out = run_surgery(tool, ["extract-vulkan-android", str(src), str(dst)],
                          f"extract-vulkan-android {name}")
        print(f"[apk] {out.splitlines()[0] if out else name}", flush=True)

    # 2. Plain player files
    copied: list[str] = []
    for name in (
        ["globalgamemanagers", "boot.config", "RuntimeInitializeOnLoads.json",
         "ScriptingAssemblies.json", "app.info"]
        + numbered(game_data, LEVEL_RE)
        + streamed_data(game_data)
    ):
        src = game_data / name
        if src.is_file():
            shutil.copyfile(src, image / name)
            copied.append(name)

    # unity_builtin_extra is the GAME's (from depot); unity default resources
    # is the ENGINE's and MUST come from the Android player, not the Linux depot.
    ube = game_data / "Resources" / "unity_builtin_extra"
    if ube.is_file():
        shutil.copyfile(ube, image / "Resources" / "unity_builtin_extra")
        copied.append("Resources/unity_builtin_extra")
    shutil.copyfile(engine_res, image / "Resources" / "unity default resources")
    copied.append("Resources/unity default resources")

    # 3. IL2CPP conversion outputs
    shutil.copyfile(metadata, image / "Managed" / "Metadata" / "global-metadata.dat")
    copied.append("Managed/Metadata/global-metadata.dat")
    res_src = il2cpp_data / "Resources"
    if res_src.is_dir():
        for f in sorted(res_src.glob("*.dat")):
            if f.is_file():
                shutil.copyfile(f, image / "Managed" / "Resources" / f.name)
                copied.append(f"Managed/Resources/{f.name}")

    # 4. boot.config: player must pick the IL2CPP scripting backend
    boot = image / "boot.config"
    if boot.is_file():
        lines = boot.read_text(encoding="utf-8", errors="replace").splitlines()
        lines = [ln for ln in lines if not ln.startswith("scripting-backend=")]
        lines.append("scripting-backend=il2cpp")
        boot.write_text("\n".join(lines) + "\n", encoding="utf-8")

    # 5. Normalise Unity version & platform stamp on every SerializedFile
    serialized = ["globalgamemanagers", "globalgamemanagers.assets", "resources.assets"]
    serialized += numbered(game_data, LEVEL_RE) + numbered(game_data, SHARED_RE)
    serialized.append("Resources/unity_builtin_extra")
    for name in serialized:
        f = image / name
        if not f.is_file():
            continue
        run_surgery(tool, ["set-unity-version", str(f), UNITY_VERSION],
                    f"set-unity-version {name}")
        retarget_to_android_bytes(f)

    ggm = image / "globalgamemanagers"
    out_apis = run_surgery(tool, ["set-graphics-apis", str(ggm), "21"], "set-graphics-apis")
    out_bv = run_surgery(tool, ["set-build-version", str(ggm), UNITY_VERSION], "set-build-version")
    for line in (out_apis.splitlines() + out_bv.splitlines()):
        if line.strip():
            print(f"[apk] {line.strip()}", flush=True)

    # 6. unity_app_guid (hash of metadata, matches SilksongAndroid)
    guid = guid_from_metadata(metadata)
    (image / "unity_app_guid").write_text(guid, encoding="utf-8")
    copied.append("unity_app_guid")
    print(f"[apk] unity_app_guid = {guid}", flush=True)

    # 7. Addressables catalog + settings, patched to the device content root
    aa_src = game_data / "StreamingAssets" / "aa"
    settings_src = aa_src / "settings.json"
    catalog_src = aa_src / "catalog.bin"
    if not catalog_src.is_file():
        raise SystemExit(f"catalog.bin missing: {catalog_src}")
    if settings_src.is_file():
        shutil.copyfile(settings_src, aa_dir / "settings.json")
    catalog_dst = aa_dir / "catalog.bin"
    shutil.copyfile(catalog_src, catalog_dst)
    cat_bytes = catalog_dst.read_bytes()
    hits = cat_bytes.count(CATALOG_TOKEN)
    if hits == 0:
        raise SystemExit(f"{catalog_src}: RuntimePath token not found (already patched?)")
    print(f"[apk] catalog.bin: token x{hits}; patching content root -> {content_root}", flush=True)
    out = run_surgery(
        tool,
        ["patch-catalog-path", str(catalog_dst), str(catalog_dst), content_root],
        "patch-catalog-path",
    )
    for line in out.splitlines():
        if line.strip():
            print(f"[apk] {line.strip()}", flush=True)
    patched = catalog_dst.read_bytes()
    if CATALOG_TOKEN in patched:
        raise SystemExit("catalog patch did not remove RuntimePath token")
    if content_root.encode("ascii") not in patched:
        raise SystemExit("catalog patch did not write content root")
    if len(patched) != len(cat_bytes):
        raise SystemExit("catalog size changed unexpectedly")

    # 8. Pack stored ZIP: assets/bin/Data/... + assets/aa/{catalog.bin,settings.json}
    out_apk.parent.mkdir(parents=True, exist_ok=True)
    tmp_apk = out_apk.with_suffix(out_apk.suffix + ".part")
    if tmp_apk.exists():
        tmp_apk.unlink()
    t0 = time.time()
    entries = 0
    packed = 0
    with zipfile.ZipFile(tmp_apk, "w", compression=zipfile.ZIP_STORED, allowZip64=True) as zf:
        n1, b1 = add_stored_tree(zf, image, "assets/bin/Data")
        n2, b2 = add_stored_tree(zf, aa_dir, "assets/aa")
        entries, packed = n1 + n2, b1 + b2
    os.replace(tmp_apk, out_apk)
    apk_size = out_apk.stat().st_size
    sha = hashlib.sha256()
    with open(out_apk, "rb") as f:
        while True:
            chunk = f.read(8 * 1024 * 1024)
            if not chunk:
                break
            sha.update(chunk)
    print(
        f"[apk] wrote {out_apk} ({apk_size} bytes, {apk_size/1e6:.1f} MB, "
        f"{entries} stored entries, {packed/1e6:.1f} MB payload, "
        f"{time.time()-t0:.1f}s) sha256={sha.hexdigest()}",
        flush=True,
    )

    meta_sha = hashlib.sha256(mbytes).hexdigest()
    manifest = {
        "built_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "out": str(out_apk),
        "apk_bytes": apk_size,
        "apk_sha256": sha.hexdigest(),
        "entries": entries,
        "payload_bytes": packed,
        "unity_version": UNITY_VERSION,
        "content_root": content_root,
        "unity_app_guid": guid,
        "metadata": {"path": str(metadata), "bytes": len(mbytes), "sha256": meta_sha},
        "catalog": {"bytes": len(patched), "token_hits": hits},
        "image_files": sorted(
            p.relative_to(image).as_posix() for p in image.rglob("*") if p.is_file()
        ),
    }
    (out_dir / "data_apk_manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")

    if args.push:
        hdc = find_hdc(args.hdc)
        target = args.target or ensure_target(hdc, args.endpoint)
        # Ensure /files/silksong exists
        host_silk, _ = host_roots(args.package)
        host_files = HOST_FILES_DIR.format(pkg=args.package)
        if not _is_dir(hdc, target, host_silk):
            with tempfile.TemporaryDirectory(prefix="m2_mk_silk_") as td:
                mk = Path(td) / "mk"
                mk.mkdir()
                (mk / ".keep").write_bytes(b"k")
                ok, text = hdc_send_file(hdc, target, mk, APP_SILKSONG_DIR, args.package, timeout=120)
                if not ok:
                    raise SystemExit(f"mkdir via hdc failed for {APP_SILKSONG_DIR}: {text}")
                device_shell(hdc, target, f"rm -f '{host_silk}/.keep'", timeout=20)
        print(f"[apk] pushing -> {target}:{APP_DATA_APK} ...", flush=True)
        t0 = time.time()
        ok, text = hdc_send_file(hdc, target, out_apk, APP_DATA_APK, args.package, timeout=3600)
        dt = time.time() - t0
        print(
            f"[apk] push ok={ok} ({apk_size/dt/1e6:.2f} MB/s, {dt:.1f}s): "
            f"{text.splitlines()[-1] if text else ''}",
            flush=True,
        )
        host_apk = host_silk + "/data.apk"
        remote_size = device_shell(
            hdc, target, f"stat -c '%s' '{host_apk}' 2>/dev/null", timeout=20
        ).strip()
        try:
            rsize = int(remote_size)
        except ValueError:
            rsize = -1
        if not ok or rsize != apk_size:
            print(f"[apk] PUSH VERIFY FAILED: remote size {remote_size!r} != {apk_size}", flush=True)
            return 1
        print(f"[apk] verified on device: {host_apk} size={rsize}", flush=True)
    return 0


# --------------------------------------------------------------------------- CLI

def _safe_console() -> None:
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except Exception:  # noqa: BLE001 - older / redirected streams
            try:
                stream.reconfigure(errors="replace")
            except Exception:
                pass


def main(argv: list[str] | None = None) -> int:
    _safe_console()
    ap = argparse.ArgumentParser(
        description=__doc__.splitlines()[0],
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument("--hdc", default=None, help="hdc executable path")
    ap.add_argument("--endpoint", default=DEFAULT_ENDPOINT,
                    help="wireless hdc endpoint (default: $OHOS_DEVICE)")
    ap.add_argument("--target", default=None, help="already-connected hdc target key")
    sub = ap.add_subparsers(dest="cmd", required=True)

    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("--bundle", "--package", dest="package", default=DEFAULT_PACKAGE,
                        help=f"debug HAP bundle name for hdc -b (default {DEFAULT_PACKAGE})")

    sp = sub.add_parser("status", parents=[common], help="compare local bundles with device")
    sp.add_argument("--bundle-src", default=str(BUNDLE_SRC))
    sp.add_argument("--json", action="store_true")

    pp = sub.add_parser("push", parents=[common], help="incrementally push bundles to device")
    pp.add_argument("--bundle-src", default=str(BUNDLE_SRC))
    pp.add_argument("--jobs", type=int, default=4, help="concurrent hdc send workers (default 4)")
    pp.add_argument("--dry-run", action="store_true")
    pp.add_argument("--bulk", action="store_true",
                    help="single directory transfer for a fresh tree, then size-repair")
    pp.add_argument("--verify", action="store_true",
                    help="only verify remote sizes (no transfer)")

    bp = sub.add_parser("build-apk", parents=[common], help="build lightweight data.apk")
    bp.add_argument("--game-data", default=str(GAME_DATA))
    bp.add_argument("--engine-resources", default=str(ENGINE_RESOURCES))
    bp.add_argument("--il2cpp-data", default=str(IL2CPP_DATA))
    bp.add_argument("--metadata", default=None, help="global-metadata.dat path")
    bp.add_argument("--bundle-surgery", default=str(BUNDLE_SURGERY))
    bp.add_argument("--out-dir", default=str(DEVICE_OUT))
    bp.add_argument("--out", default=None, help="data.apk output path")
    bp.add_argument("--content-root", default=CONTENT_ROOT_DEFAULT)
    bp.add_argument("--push", action="store_true", help="push data.apk to device after building")

    args = ap.parse_args(argv)
    if args.cmd == "status":
        return do_status(args)
    if args.cmd == "push":
        if args.verify:
            args.dry_run = False
            # status-like: verify remote only
            hdc = find_hdc(args.hdc)
            target = args.target or ensure_target(hdc, args.endpoint)
            local = local_tree(Path(args.bundle_src))
            _, host_bundles = host_roots(args.package)
            remote = remote_tree(hdc, target, host_bundles)
            bad = [(rel, s, remote.get(rel)) for rel, (_, s) in local.items() if remote.get(rel) != s]
            print(f"[verify] {len(local)-len(bad)}/{len(local)} files match by size; {len(bad)} bad")
            for rel, ls, rs in bad[:20]:
                print(f"    {rel}: local={ls} remote={rs}")
            return 1 if bad else 0
        return do_push(args)
    if args.cmd == "build-apk":
        return do_build_apk(args)
    return 2


if __name__ == "__main__":
    sys.exit(main())

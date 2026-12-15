#!/usr/bin/env python3
"""Unified deploy / status CLI for SilkSong-Neon (HarmonyOS PC).

Wraps the existing stage -> build -> push scripts so the whole device loop can
be driven from one entry point:

    scripts/stage_m1a.py        stage native payload into hap/entry/libs/arm64-v8a/
    scripts/build_m1_hap.py     build (+ HoKit sign / install / launch) the HAP
    scripts/m2_push_assets.py   push data.apk + StandaloneLinux64 bundles

plus two device helpers that live here:

    --status                    device connection + bundle + asset count + scale
    --set-scale <float>         write render_scale.txt and push it via
                                `hdc file send -b com.silksong.ohos`

Device layout (app-process view):

    /data/storage/el2/base/files/silksong/render_scale.txt   (0.25 .. 1.0, default 0.5)
    /data/storage/el2/base/files/silksong/data.apk
    /data/storage/el2/base/files/silksong/aa/StandaloneLinux64/*.bundle

hdc shell sees the same files through the host view
/data/app/el2/100/base/com.silksong.ohos/files/silksong/.

Usage
-----
    python -I scripts/deploy_all.py --status
    python -I scripts/deploy_all.py --set-scale 0.5
    python -I scripts/deploy_all.py --stage
    python -I scripts/deploy_all.py --build --sign --install --run
    python -I scripts/deploy_all.py --push-assets [--jobs 4] [--verify]
    python -I scripts/deploy_all.py --build-apk
    python -I scripts/deploy_all.py --all [--no-install] [--no-run] [--no-assets]

Add `--dry-run` to any action to print the commands without running them, and
`--device IP:PORT` to override the default wireless hdc endpoint
(also configurable via the `OHOS_DEVICE` environment variable).

Exit codes: 0 success, 1 a wrapped script failed or the bundle is not
installed, 2 device unreachable / bad arguments.
"""
from __future__ import annotations

import argparse
import math
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
import device_env as env  # noqa: E402

PACKAGE = "com.silksong.ohos"
SCRIPTS = ROOT / "scripts"

# App-process view (what the app / shims read)
APP_SILKSONG_DIR = "/data/storage/el2/base/files/silksong"
RENDER_SCALE_APP_VIEW = APP_SILKSONG_DIR + "/render_scale.txt"

# hdc shell (host) view of the same sandbox
HOST_SILKSONG_DIR = f"/data/app/el2/100/base/{PACKAGE}/files/silksong"
HOST_BUNDLES_DIR = HOST_SILKSONG_DIR + "/aa/StandaloneLinux64"
HOST_DATA_APK = HOST_SILKSONG_DIR + "/data.apk"
HOST_RENDER_SCALE = HOST_SILKSONG_DIR + "/render_scale.txt"

LOCAL_BUNDLES = (ROOT / "build" / "m2-staging" / "game_data"
                 / "StreamingAssets" / "aa" / "StandaloneLinux64")
SCALE_STAGING = ROOT / "build" / "deploy_all" / "render_scale.txt"

SCALE_MIN = 0.25
SCALE_MAX = 1.0
DEFAULT_SCALE = 0.5


# --------------------------------------------------------------------------- helpers

def _child_env() -> dict:
    e = dict(os.environ)
    e["MSYS_NO_PATHCONV"] = "1"  # keep Git Bash from rewriting /data/... paths
    return e


def _quote(cmd: list[str]) -> str:
    return " ".join(f'"{c}"' if (" " in c or not c) else c for c in cmd)


def run_cmd(cmd: list[str], dry_run: bool = False, timeout: float | None = None) -> int:
    print(f"$ {_quote(cmd)}", flush=True)
    if dry_run:
        return 0
    try:
        p = subprocess.run(cmd, cwd=str(ROOT), env=_child_env(), timeout=timeout)
    except FileNotFoundError as e:
        print(f" !! {e}", file=sys.stderr)
        return 1
    return p.returncode


def py_script(script: str, *args: str) -> list[str]:
    return [sys.executable, "-I", str(SCRIPTS / script), *args]


def hdc_bin() -> str | None:
    if env.HDC.is_file():
        return str(env.HDC)
    found = shutil.which("hdc")
    return found or None


def hdc_run(target: str, *args: str, timeout: float = 60.0) -> tuple[int, str]:
    exe = hdc_bin()
    if not exe:
        return 127, "hdc not found (set SILK_HDC or install DevEco toolchains)"
    try:
        p = subprocess.run(
            [exe, "-t", target, *[str(a) for a in args]],
            capture_output=True, text=True, encoding="utf-8", errors="replace",
            timeout=timeout, env=_child_env(),
        )
    except (subprocess.TimeoutExpired, OSError) as e:
        return 1, str(e)
    return p.returncode, ((p.stdout or "") + (p.stderr or "")).strip()


def connect_target(device: str | None) -> str | None:
    if not hdc_bin():
        print(" !! hdc not found (set SILK_HDC or install DevEco toolchains)",
              file=sys.stderr)
        return None
    try:
        return env.ensure_device(device)
    except (RuntimeError, FileNotFoundError, OSError) as e:
        print(f" !! device not reachable: {e}", file=sys.stderr)
        print(f"    default endpoint: {device or env.DEVICE_ENDPOINT}", file=sys.stderr)
        print("    check 设置 -> 开发者选项 -> 无线调试 for the current IP:PORT, "
              "then pass --device IP:PORT", file=sys.stderr)
        return None


# --------------------------------------------------------------------------- actions

def cmd_status(args: argparse.Namespace) -> int:
    hp = hdc_bin()
    if not hp:
        print(" !! hdc not found (set SILK_HDC or install DevEco toolchains)",
              file=sys.stderr)
        return 2
    try:
        target = env.ensure_device(args.device)
    except (RuntimeError, FileNotFoundError, OSError) as e:
        print(f" !! device not reachable: {e}", file=sys.stderr)
        print(f"    endpoint: {args.device or env.DEVICE_ENDPOINT}", file=sys.stderr)
        return 2

    props = env.device_props(target)
    print("== SilkSong-Neon device status ==")
    print(f"  target        : {target}")
    print(f"  hdc           : {hp}")
    print(f"  model         : {props.get('const.product.model', '')} "
          f"({props.get('const.product.name', '')})")
    print(f"  system        : {props.get('const.product.software.version', '')}")
    print(f"  api / abi     : {props.get('const.ohos.apiversion', '')} / "
          f"{props.get('const.product.cpu.abilist', '')}")

    # Bundle installed?
    _, out = hdc_run(target, "shell", "bm", "dump", "-n", PACKAGE, timeout=30)
    ver = re.search(r'"versionName"\s*:\s*"([^"]+)"', out)
    installed = PACKAGE in out and (ver is not None or '"bundleName"' in out)
    if not installed:
        _, all_out = hdc_run(target, "shell", "bm", "dump", "-a", timeout=30)
        installed = PACKAGE in all_out.split()
    if installed:
        extra = f" versionName {ver.group(1)}" if ver else ""
        print(f"  bundle        : {PACKAGE} INSTALLED{extra}")
    else:
        print(f"  bundle        : {PACKAGE} NOT INSTALLED")

    # Asset count on device (host view is readable by hdc shell uid 2000)
    cmd = f"find {HOST_BUNDLES_DIR} -type f 2>/dev/null | wc -l"
    _, out = hdc_run(target, "shell", cmd, timeout=60)
    m = re.search(r"\d+", out)
    remote_files = int(m.group()) if m else 0
    local_files = None
    if LOCAL_BUNDLES.is_dir():
        local_files = sum(1 for p in LOCAL_BUNDLES.rglob("*") if p.is_file())
    local_note = f" (local expected {local_files})" if local_files is not None else ""
    print(f"  bundles       : {remote_files} file(s) under {HOST_BUNDLES_DIR}{local_note}")

    # data.apk
    _, out = hdc_run(target, "shell", f"wc -c < {HOST_DATA_APK} 2>/dev/null")
    m = re.search(r"\d+", out)
    if m:
        print(f"  data.apk      : {int(m.group()):,} bytes")
    else:
        print("  data.apk      : MISSING")

    # render scale
    _, out = hdc_run(target, "shell", f"cat {HOST_RENDER_SCALE} 2>/dev/null")
    scale = out.strip()
    if scale:
        print(f"  render_scale  : {scale} (file present)")
    else:
        print(f"  render_scale  : (not set, default {DEFAULT_SCALE:g})")

    if not installed:
        print("\n  hint: build + install with  python -I scripts/deploy_all.py "
              "--build --sign --install")
        return 1
    return 0


def _parse_scale(raw: str) -> float | None:
    try:
        v = float(raw)
    except ValueError:
        print(f" !! --set-scale: not a number: {raw!r}", file=sys.stderr)
        return None
    if not math.isfinite(v) or v < SCALE_MIN or v > SCALE_MAX:
        print(f" !! --set-scale: must be between {SCALE_MIN:g} and {SCALE_MAX:g} "
              f"(got {raw})", file=sys.stderr)
        return None
    return v


def cmd_set_scale(args: argparse.Namespace) -> int:
    scale = _parse_scale(args.set_scale)
    if scale is None:
        return 2
    text = f"{scale:.4f}".rstrip("0").rstrip(".") + "\n"

    target = None
    if not args.dry_run:
        target = connect_target(args.device)
        if target is None:
            return 2

    print(f"== set render scale: {text.strip()} ==")
    if not args.dry_run:
        SCALE_STAGING.parent.mkdir(parents=True, exist_ok=True)
        SCALE_STAGING.write_text(text, encoding="ascii")
    local = str(SCALE_STAGING)
    exe = hdc_bin() or "hdc"
    cmd = [exe, "-t", target or "<target>", "file", "send", "-b", PACKAGE,
           local, RENDER_SCALE_APP_VIEW]
    print(f"$ {_quote(cmd)}", flush=True)
    if args.dry_run:
        return 0

    try:
        p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8",
                           errors="replace", timeout=60, env=_child_env())
    except (subprocess.TimeoutExpired, OSError) as e:
        print(f" !! hdc file send failed: {e}", file=sys.stderr)
        return 1
    out = ((p.stdout or "") + (p.stderr or "")).strip()
    if out:
        print(out)
    # hdc's exit code is 0 even on failure; trust the transfer markers instead.
    if "[Fail]" in out or "FileTransfer finish" not in out:
        print(" !! render_scale.txt push failed (hdc reported [Fail] or no "
              "'FileTransfer finish').", file=sys.stderr)
        print("    Is the app installed and its sandbox created? "
              "Run --status / --push-assets first.", file=sys.stderr)
        return 1

    _, readback = hdc_run(target, "shell", f"cat {HOST_RENDER_SCALE} 2>/dev/null")
    readback = readback.strip()
    if readback != text.strip():
        print(f" !! readback mismatch: remote has {readback!r}, expected {text.strip()!r}",
              file=sys.stderr)
        return 1
    print(f"OK: {RENDER_SCALE_APP_VIEW} = {readback}")
    print("note: the scale is read once at app startup; restart the app to apply.")
    return 0


def cmd_stage(args: argparse.Namespace) -> int:
    extra: list[str] = []
    if args.check:
        extra.append("--check")
    if args.clean:
        extra.append("--clean")
    return run_cmd(py_script("stage_m1a.py", *extra), dry_run=args.dry_run)


def _build_args(args: argparse.Namespace, *, sign: bool, install: bool,
                run: bool) -> list[str]:
    cmd = py_script("build_m1_hap.py")
    if sign:
        cmd.append("--sign")
    if run and not install:
        install = True
    if install:
        cmd.append("--install")
    if run:
        cmd.append("--run")
    if args.bump:
        cmd.append("--bump")
    if args.clean:
        cmd.append("--clean")
    if args.device:
        cmd += ["--connect", args.device]
    return cmd


def _push_args(args: argparse.Namespace, *, verify_only: bool = False) -> list[str]:
    # m2_push_assets.py: global options (--hdc/--endpoint) precede the
    # subcommand; --package belongs to the subcommand parser.
    exe = hdc_bin() or env.HDC
    cmd = py_script("m2_push_assets.py", "--hdc", str(exe),
                    "--endpoint", args.device or env.DEVICE_ENDPOINT)
    cmd += ["push", "--package", PACKAGE, "--jobs", str(max(1, args.jobs))]
    if verify_only:
        cmd.append("--verify")
    elif args.dry_run:
        cmd.append("--dry-run")
    return cmd


def cmd_build(args: argparse.Namespace) -> int:
    sign = args.sign or args.install or args.run
    if (args.install or args.run) and not args.sign:
        print("note: --install/--run imply --sign", flush=True)
    return run_cmd(
        _build_args(args, sign=sign, install=args.install, run=args.run),
        dry_run=args.dry_run,
    )


def cmd_push_assets(args: argparse.Namespace) -> int:
    rc = run_cmd(_push_args(args), dry_run=args.dry_run)
    if rc == 0 and args.verify and not args.dry_run:
        print("\n== verify remote bundle sizes ==", flush=True)
        rc = run_cmd(_push_args(args, verify_only=True))
    return rc


def cmd_build_apk(args: argparse.Namespace) -> int:
    exe = hdc_bin() or env.HDC
    cmd = py_script("m2_push_assets.py", "--hdc", str(exe),
                    "--endpoint", args.device or env.DEVICE_ENDPOINT)
    cmd += ["build-apk", "--package", PACKAGE, "--push"]
    # build-apk has no --dry-run of its own; print only when asked to dry-run.
    return run_cmd(cmd, dry_run=args.dry_run)


def cmd_all(args: argparse.Namespace) -> int:
    steps: list[tuple[str, list[str]]] = []
    steps.append(("1/3 stage payload", py_script("stage_m1a.py")))
    steps.append((
        "2/3 build + sign + install + launch HAP",
        _build_args(args, sign=True,
                    install=not args.no_install,
                    run=not args.no_run),
    ))
    if not args.no_assets:
        steps.append(("3/3 push addressable bundles", _push_args(args)))

    for label, cmd in steps:
        print(f"\n== {label} ==", flush=True)
        rc = run_cmd(cmd, dry_run=args.dry_run)
        if rc != 0:
            print(f" !! step failed: {label} (exit {rc})", file=sys.stderr)
            return rc
    if args.verify and not args.no_assets and not args.dry_run:
        print("\n== verify remote bundle sizes ==", flush=True)
        rc = run_cmd(_push_args(args, verify_only=True))
        if rc != 0:
            return rc
    print("\n== deploy complete ==")
    return 0


# --------------------------------------------------------------------------- CLI

def build_parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        prog="deploy_all.py",
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    action = ap.add_mutually_exclusive_group()
    action.add_argument("--status", action="store_true",
                        help="check device connection, bundle, asset count, data.apk and render_scale")
    action.add_argument("--set-scale", metavar="FLOAT",
                        help=f"push render_scale.txt with FLOAT in [{SCALE_MIN:g}, {SCALE_MAX:g}]")
    action.add_argument("--stage", action="store_true",
                        help="stage native payload into hap/entry/libs/arm64-v8a/")
    action.add_argument("--build", action="store_true",
                        help="build the HAP (with --sign/--install/--run as requested)")
    action.add_argument("--push-assets", action="store_true",
                        help="incrementally push addressable bundles to the device")
    action.add_argument("--build-apk", action="store_true",
                        help="rebuild data.apk and push it to the device")
    action.add_argument("--all", action="store_true",
                        help="full pipeline: stage -> build+sign+install+run -> push assets")

    ap.add_argument("--device", "--connect", dest="device", metavar="IP:PORT",
                    default=None,
                    help="hdc endpoint (default: $OHOS_DEVICE)")
    ap.add_argument("--jobs", type=int, default=4, metavar="N",
                    help="concurrent asset push workers (default 4)")
    ap.add_argument("--sign", action="store_true",
                    help="[--build] sign the HAP with HoKit")
    ap.add_argument("--install", action="store_true",
                    help="[--build] install the signed HAP (implies --sign)")
    ap.add_argument("--run", action="store_true",
                    help="[--build] launch EntryAbility after install (implies --sign --install)")
    ap.add_argument("--bump", action="store_true",
                    help="[--build/--all] bump versionCode before building")
    ap.add_argument("--clean", action="store_true",
                    help="[--build/--stage] clean build outputs first")
    ap.add_argument("--check", action="store_true",
                    help="[--stage] verify staged payload only, change nothing")
    ap.add_argument("--verify", action="store_true",
                    help="[--push-assets/--all] verify remote sizes after push")
    ap.add_argument("--no-install", action="store_true",
                    help="[--all] skip HAP install")
    ap.add_argument("--no-run", action="store_true",
                    help="[--all] skip launching the app")
    ap.add_argument("--no-assets", action="store_true",
                    help="[--all] skip the bundle push")
    ap.add_argument("--dry-run", action="store_true",
                    help="print commands without executing them")
    return ap


def main(argv: list[str] | None = None) -> int:
    ap = build_parser()
    args = ap.parse_args(argv)

    if args.status:
        return cmd_status(args)
    if args.set_scale is not None:
        return cmd_set_scale(args)
    if args.stage:
        return cmd_stage(args)
    if args.build:
        return cmd_build(args)
    if args.push_assets:
        return cmd_push_assets(args)
    if args.build_apk:
        return cmd_build_apk(args)
    if args.all:
        return cmd_all(args)

    ap.print_help()
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
r"""
Hollow Knight: Silksong Save Sync (Windows Steam <-> HarmonyOS PC com.silksong.ohos)

Windows Steam saves live in:
  %USERPROFILE%\AppData\LocalLow\Team Cherry\Hollow Knight Silksong\<steam_account_id>\
HarmonyOS PC saves (without Steam subsystem) live in:
  /data/storage/el2/base/files/default/  (hdc host view: /data/app/el2/100/base/com.silksong.ohos/files/default/)

Save format (`user1.dat`..`user4.dat`, `shared.dat`, `Restore_Points1..4/`) is identical
between Windows/Linux PC and HarmonyOS PC — zero conversion required.
"""

from __future__ import annotations

import argparse
import datetime
import os
import pathlib
import subprocess
import sys

DEFAULT_HDC = pathlib.Path(
    r"C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony\toolchains\hdc.exe"
)
DEFAULT_DEVICE = (os.environ.get("OHOS_DEVICE", "").strip()
                  or os.environ.get("SILK_HDC_ENDPOINT", "").strip())
DEFAULT_BUNDLE = "com.silksong.ohos"
WIN_SAVE_ROOT = (
    pathlib.Path(os.environ.get("USERPROFILE", str(pathlib.Path.home())))
    / "AppData"
    / "LocalLow"
    / "Team Cherry"
    / "Hollow Knight Silksong"
)


def run_hdc(hdc: pathlib.Path, device: str, args: list[str], check: bool = True) -> str:
    cmd = [str(hdc), "-t", device, *args]
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    out = (proc.stdout or "") + (proc.stderr or "")
    if check and (proc.returncode != 0 or "[Fail]" in out):
        raise RuntimeError(f"hdc failed ({proc.returncode}): {' '.join(cmd)}\n{out.strip()}")
    return out


def list_windows_profiles() -> list[pathlib.Path]:
    if not WIN_SAVE_ROOT.exists():
        return []
    profiles: list[pathlib.Path] = []
    for p in sorted(WIN_SAVE_ROOT.iterdir()):
        if p.is_dir() and any((p / f"user{i}.dat").exists() for i in range(1, 5)):
            profiles.append(p)
    return profiles


def cmd_list(args: argparse.Namespace) -> int:
    print(f"=== Windows Steam Saves ({WIN_SAVE_ROOT}) ===")
    profiles = list_windows_profiles()
    if not profiles:
        print("  (none found)")
    for p in profiles:
        slots = []
        for i in range(1, 5):
            f = p / f"user{i}.dat"
            if f.exists():
                mtime = datetime.datetime.fromtimestamp(f.stat().st_mtime).strftime("%Y-%m-%d %H:%M")
                slots.append(f"user{i}.dat ({f.stat().st_size:,} B, {mtime})")
        print(f"  [{p.name}]")
        for s in slots:
            print(f"    - {s}")

    print(f"\n=== HarmonyOS PC Saves ({args.bundle} @ {args.device}) ===")
    try:
        out = run_hdc(
            args.hdc,
            args.device,
            ["shell", f"ls -la /data/app/el2/100/base/{args.bundle}/files/default/"],
            check=False,
        )
        print(out.strip())
    except Exception as exc:
        print(f"  (device unreachable: {exc})")
    return 0


def send_file_to_sandbox(
    hdc: pathlib.Path, device: str, bundle: str, local_file: pathlib.Path, rel_in_files: str
) -> None:
    rel_posix = rel_in_files.replace("\\", "/").lstrip("/")
    remote = f"data/storage/el2/base/files/{rel_posix}"
    out = run_hdc(hdc, device, ["file", "send", "-b", bundle, str(local_file), remote], check=True)
    if "FileTransfer finish" not in out:
        raise RuntimeError(f"Unexpected hdc file send output for {local_file}: {out.strip()}")


def remote_dir_exists(hdc: pathlib.Path, device: str, bundle: str, rel_in_files: str) -> bool:
    """Check a sandbox directory via the hdc-visible app sandbox path."""
    rel_posix = rel_in_files.replace("\\", "/").lstrip("/")
    remote = f"/data/app/el2/100/base/{bundle}/files/{rel_posix}"
    out = run_hdc(hdc, device, ["shell", f"test -d {remote} && echo YES || echo NO"], check=False)
    return "YES" in out


def cmd_import(args: argparse.Namespace) -> int:
    src = pathlib.Path(args.source)
    if not src.exists():
        candidate = WIN_SAVE_ROOT / args.source
        if candidate.exists():
            src = candidate
        else:
            print(f"ERROR: save source not found: {args.source}", file=sys.stderr)
            return 1

    # Stop the game first so it does not overwrite saves on exit
    print(f"[1/4] Stopping {args.bundle} on {args.device}...")
    run_hdc(args.hdc, args.device, ["shell", f"aa force-stop {args.bundle}"], check=False)

    # Backup existing device saves locally unless skipped
    if not args.no_backup:
        ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
        bak_dir = pathlib.Path(r"D:\SilkSong-Neon\build\save-backups") / f"ohos_before_import_{ts}"
        bak_dir.mkdir(parents=True, exist_ok=True)
        print(f"[2/4] Backing up existing HarmonyOS saves to {bak_dir}...")
        for name in ["user1.dat", "user2.dat", "user3.dat", "user4.dat", "shared.dat"]:
            run_hdc(
                args.hdc,
                args.device,
                [
                    "file",
                    "recv",
                    "-b",
                    args.bundle,
                    f"data/storage/el2/base/files/default/{name}",
                    str(bak_dir / name),
                ],
                check=False,
            )

    files_to_push: list[tuple[pathlib.Path, str]] = []
    if src.is_file():
        target_name = f"user{args.slot}.dat" if args.slot else src.name
        files_to_push.append((src, f"default/{target_name}"))
    else:
        for name in ["user1.dat", "user2.dat", "user3.dat", "user4.dat", "shared.dat"]:
            f = src / name
            if f.exists():
                files_to_push.append((f, f"default/{name}"))
        if args.with_restore_points:
            for i in range(1, 5):
                rp = src / f"Restore_Points{i}"
                if rp.is_dir():
                    if not remote_dir_exists(args.hdc, args.device, args.bundle,
                                             f"default/Restore_Points{i}"):
                        print(f"  ! skipping Restore_Points{i}: directory does not "
                              f"exist in device sandbox (create it once in-game to sync)")
                        continue
                    for f in sorted(rp.glob("*.dat")):
                        files_to_push.append((f, f"default/Restore_Points{i}/{f.name}"))

    if not files_to_push:
        print("ERROR: no .dat save files found to import.", file=sys.stderr)
        return 1

    print(f"[3/4] Pushing {len(files_to_push)} save file(s) to {args.bundle} (default/)...")
    for local_f, rel in files_to_push:
        print(f"  -> {rel} ({local_f.stat().st_size:,} B)")
        send_file_to_sandbox(args.hdc, args.device, args.bundle, local_f, rel)

    print("[4/4] Done! Verifying remote default/ directory:")
    out = run_hdc(
        args.hdc,
        args.device,
        ["shell", f"ls -la /data/app/el2/100/base/{args.bundle}/files/default/"],
        check=False,
    )
    print(out.strip())
    return 0


def cmd_export(args: argparse.Namespace) -> int:
    out_dir = pathlib.Path(args.dest)
    out_dir.mkdir(parents=True, exist_ok=True)
    pulled = 0
    for name in ["user1.dat", "user2.dat", "user3.dat", "user4.dat", "shared.dat"]:
        res = run_hdc(
            args.hdc,
            args.device,
            [
                "file",
                "recv",
                "-b",
                args.bundle,
                f"data/storage/el2/base/files/default/{name}",
                str(out_dir / name),
            ],
            check=False,
        )
        if "FileTransfer finish" in res:
            pulled += 1
            print(f"  <- {name}")
    print(f"Exported {pulled} save file(s) to {out_dir}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Sync Hollow Knight: Silksong saves (PC <-> HarmonyOS PC)")
    parser.add_argument("--hdc", type=pathlib.Path, default=DEFAULT_HDC)
    parser.add_argument("--device", default=DEFAULT_DEVICE)
    parser.add_argument("--bundle", default=DEFAULT_BUNDLE)
    sub = parser.add_subparsers(dest="cmd", required=True)

    sub.add_parser("list", help="List Windows Steam saves and HarmonyOS PC saves")

    p_imp = sub.add_parser("import", help="Import Windows Steam save dir or single .dat file into HarmonyOS PC")
    p_imp.add_argument("source", help="Steam account ID (e.g. <SteamID>), folder path, or single .dat file")
    p_imp.add_argument("--slot", type=int, choices=[1, 2, 3, 4], help="Target slot (1-4) when importing a single .dat file")
    p_imp.add_argument("--with-restore-points", action="store_true", help="Also copy Restore_Points1..4/*.dat")
    p_imp.add_argument("--no-backup", action="store_true", help="Skip backing up existing HarmonyOS saves")

    p_exp = sub.add_parser("export", help="Export HarmonyOS PC saves to a local backup directory")
    p_exp.add_argument("dest", help="Local destination folder")

    args = parser.parse_args()
    if not args.device:
        parser.error("no device endpoint: pass --device IP:PORT or set OHOS_DEVICE")
    if args.cmd == "list":
        return cmd_list(args)
    if args.cmd == "import":
        return cmd_import(args)
    if args.cmd == "export":
        return cmd_export(args)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())

#!/usr/bin/env python3
"""Single source of truth for the SilkSong-Neon HarmonyOS build/device toolchain.

The port uses one SDK tree (DevEco's bundled API 26 OpenHarmony SDK) for four
different jobs, so every script should get its paths from here instead of
hard-coding a personal directory:

    OHOS_SDK      API 26 OpenHarmony SDK root (ets/js/native/toolchains)
    CLANG         LLVM 15 cross compiler, target aarch64-linux-ohos
    CLANGXX       the same as clang++
    READELF/NM    llvm-readelf / llvm-nm (inspect libunity.so, shims)
    STRIP/LLD     llvm-strip / ld.lld
    SYSROOT       $OHOS_SDK/native/sysroot (libvulkan.so, libnative_window.so, ...)
    HDC           device bridge (wireless hdc over TCP on this PC)
    JAVA          DevEco's bundled JBR (runs hap-sign-tool)
    HAP_SIGN_TOOL HoKit's signer, falling back to the SDK copy

Environmental overrides (all optional):
    SILK_OHOS_SDK / OHOS_SDK      SDK tree (wins over the DevEco default)
    DEVECO_SDK_HOME              SDK root that holds `default/`
    SILK_HDC / HDC               hdc binary
    OHOS_DEVICE                  default `ip:port` for `hdc tconn`
                                 (alias: SILK_HDC_ENDPOINT)
    OHOS_UDID                    optional device UDID (informational)
    JAVA_HOME                    JDK to use when DevEco's JBR is absent

CLI:
    py -3 -I scripts/device_env.py check [--connect IP:PORT] [--no-connect] [--json]
    py -3 -I scripts/device_env.py print

`check` is the quick smoke test: it verifies every tool, then (unless
--no-connect) does `hdc tconn <endpoint>` if nothing is connected and prints the
device model / OS / API / ABI / UDID. Exit code is a bitmask: 1 = a tool is
missing, 2 = no usable device. 0 means both are good.
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

_IS_WIN = os.name == "nt"
_EXE = ".exe" if _IS_WIN else ""

# Wireless hdc endpoint of your HarmonyOS PC (ip:port -- NOT the Android 5555
# default). DHCP can move the address and re-pairing wireless debugging can
# change the port; set OHOS_DEVICE (or SILK_HDC_ENDPOINT) or pass --connect.
DEFAULT_ENDPOINT = os.environ.get("OHOS_DEVICE", "").strip() or os.environ.get(
    "SILK_HDC_ENDPOINT", "").strip()
KNOWN_UDID = os.environ.get("OHOS_UDID", "").strip()


def _env(name: str) -> str:
    return os.environ.get(name, "").strip()


def _first_dir(*cands) -> Path | None:
    for c in cands:
        if not c:
            continue
        p = Path(str(c)).expanduser()
        if p.is_dir():
            return p
    return None


def _first_file(*cands) -> Path | None:
    for c in cands:
        if not c:
            continue
        p = Path(str(c)).expanduser()
        if p.is_file():
            return p
    return None


# --------------------------------------------------------------------- SDK ---
DEVECO_SDK_HOME = Path(
    _env("DEVECO_SDK_HOME")
    or r"C:\Program Files\Huawei\DevEco Studio\sdk"
)

_explicit_sdk = _env("SILK_OHOS_SDK") or _env("OHOS_SDK")
if _explicit_sdk:
    OHOS_SDK = Path(_explicit_sdk).expanduser()
else:
    OHOS_SDK = (_first_dir(DEVECO_SDK_HOME / "default" / "openharmony")
                or DEVECO_SDK_HOME / "default" / "openharmony")

NATIVE = OHOS_SDK / "native"
LLVM_BIN = NATIVE / "llvm" / "bin"
SYSROOT = NATIVE / "sysroot"
SYSROOT_LIB = SYSROOT / "usr" / "lib" / "aarch64-linux-ohos"

CLANG = LLVM_BIN / f"clang{_EXE}"
CLANGXX = LLVM_BIN / f"clang++{_EXE}"
READELF = LLVM_BIN / f"llvm-readelf{_EXE}"
NM = LLVM_BIN / f"llvm-nm{_EXE}"
STRIP = LLVM_BIN / f"llvm-strip{_EXE}"
LLD = LLVM_BIN / f"ld.lld{_EXE}"

# The API-26 NAPI headers/libs (libace_napi.z.so, libnative_window.so, ...) that
# a CMake project links against via `nativeLib` in entry/build-profile.json5.
NAPI_INCLUDE = NATIVE / "sysroot" / "usr" / "include"
NATIVE_LIB = SYSROOT_LIB

# --------------------------------------------------------------------- hdc ---
_hdc_explicit = _env("SILK_HDC") or _env("HDC")
HDC = Path(_hdc_explicit).expanduser() if _hdc_explicit else (
    OHOS_SDK / "toolchains" / f"hdc{_EXE}")
if not HDC.is_file():
    HDC = _first_file(OHOS_SDK / "toolchains" / f"hdc{_EXE}") or HDC

DEVICE_ENDPOINT = (_env("OHOS_DEVICE") or _env("SILK_HDC_ENDPOINT")
                   or _env("HSTS1_HDC_ENDPOINT") or DEFAULT_ENDPOINT)

# ----------------------------------------------------------------- signing ---
_JBR = DEVECO_SDK_HOME.parent / "jbr" / "bin"
JAVA = _first_file(
    Path(_env("JAVA_HOME")) / "bin" / f"java{_EXE}" if _env("JAVA_HOME") else None,
    _JBR / f"java{_EXE}",
) or Path(shutil.which("java") or "java")

_LOCALAPPDATA = Path(os.environ.get("LOCALAPPDATA", Path.home() / "AppData" / "Local"))
HOKIT_SIGN_DIR = _LOCALAPPDATA / "Programs" / "HoKit" / "resources" / "assets" / "tools" / "sign"
HOKIT_P12 = HOKIT_SIGN_DIR / "store" / "ho-kit.p12"
HOKIT_CERT_DIR = _LOCALAPPDATA / "ho-kit" / "sign" / "certs"
HAP_SIGN_TOOL = _first_file(
    HOKIT_SIGN_DIR / "libs" / "hap-sign-tool.jar",
    OHOS_SDK / "toolchains" / "lib" / "hap-sign-tool.jar",
)
# HoKit provisions are bundle-bound and cached next to the HSL build tree.
PROFILE_DIR = Path(_env("SILK_PROFILE_DIR") or r"D:\HSL\build\hokit-provision")


# --------------------------------------------------------------- hdc tools ---
def hdc(*args, target: str | None = None, timeout: int = 30) -> subprocess.CompletedProcess:
    """Run hdc with the device path untouched by MSYS (Git Bash rewrites /x)."""
    if not HDC.is_file():
        raise FileNotFoundError(f"hdc not found: {HDC}")
    argv = [str(HDC)]
    if target:
        argv += ["-t", target]
    argv += [str(a) for a in args]
    env = dict(os.environ)
    env["MSYS_NO_PATHCONV"] = "1"
    return subprocess.run(argv, capture_output=True, text=True,
                          encoding="utf-8", errors="replace", timeout=timeout,
                          env=env)


def list_targets() -> list[dict]:
    """Rows from `hdc list targets -v`: key / transport / state."""
    p = hdc("list", "targets", "-v")
    out = (p.stdout or "") + (p.stderr or "")
    rows = []
    for line in out.splitlines():
        parts = line.split()
        if len(parts) < 3:
            continue
        key = parts[0]
        if ":" in key or key.upper().startswith("COM") or key.upper().startswith("USB"):
            rows.append({"key": key, "transport": parts[1], "state": parts[2]})
    return rows


def _alive(key: str) -> bool:
    try:
        p = hdc("shell", "echo", "silksongping", target=key, timeout=15)
    except (subprocess.TimeoutExpired, OSError):
        return False
    return "silksongping" in ((p.stdout or "") + (p.stderr or ""))


def connected_target(prefer: str | None = None) -> str | None:
    """A Connected row whose shell actually answers (stale TCP rows exist)."""
    alive = []
    for row in list_targets():
        if row["state"].lower() != "connected":
            continue
        if _alive(row["key"]):
            alive.append(row["key"])
    if prefer and prefer in alive:
        return prefer
    return alive[0] if alive else None


def ensure_device(connect: str | None = None, wait: int = 15) -> str:
    """Return a working target key, running `hdc tconn` first if needed."""
    endpoint = connect or DEVICE_ENDPOINT
    key = connected_target(prefer=endpoint)
    if key:
        return key
    if not endpoint:
        raise RuntimeError("no hdc target and no endpoint configured")
    hdc("tconn", endpoint, timeout=25)
    import time
    for _ in range(max(1, wait)):
        key = connected_target(prefer=endpoint)
        if key:
            return key
        time.sleep(1)
    raise RuntimeError(f"tconn {endpoint} did not produce a working target in {wait}s")


def device_udid(target: str) -> str:
    p = hdc("shell", "bm", "get", "--udid", target=target)
    out = (p.stdout or "") + (p.stderr or "")
    for tok in out.replace(":", " ").split():
        if len(tok) == 64 and all(c in "0123456789abcdefABCDEF" for c in tok):
            return tok.upper()
    return ""


def device_props(target: str) -> dict:
    props = {}
    for name in (
        "const.product.model",
        "const.product.name",
        "const.product.software.version",
        "const.ohos.apiversion",
        "const.product.cpu.abilist",
    ):
        try:
            p = hdc("shell", "param", "get", name, target=target, timeout=15)
            props[name] = ((p.stdout or "") + (p.stderr or "")).strip()
        except (subprocess.TimeoutExpired, OSError):
            props[name] = ""
    return props


# ------------------------------------------------------------------- check ---
TOOLS = {
    "OHOS_SDK": OHOS_SDK,
    "SYSROOT": SYSROOT,
    "CLANG": CLANG,
    "CLANGXX": CLANGXX,
    "READELF": READELF,
    "NM": NM,
    "STRIP": STRIP,
    "LLD": LLD,
    "HDC": HDC,
    "JAVA": JAVA,
    "HAP_SIGN_TOOL": HAP_SIGN_TOOL,
}


def check(connect: str | None = None, do_connect: bool = True,
          as_json: bool = False) -> int:
    tools = {}
    missing_tools = []
    for name, path in TOOLS.items():
        ok = bool(path) and Path(path).exists()
        tools[name] = {"path": str(path), "ok": ok}
        if not ok:
            missing_tools.append(name)

    device = {
        "endpoint": connect or DEVICE_ENDPOINT,
        "reachable": False,
        "target": "",
        "udid": "",
        "props": {},
        "targets": [],
        "error": "",
    }
    if HDC.is_file():
        try:
            device["targets"] = list_targets()
            target = (ensure_device(connect) if do_connect else connected_target(connect))
            if target:
                device.update(reachable=True, target=target,
                              udid=device_udid(target), props=device_props(target))
            else:
                device["error"] = "no working target (run: hdc tconn <ip>:<port>)"
        except Exception as e:  # noqa: BLE001 - report, do not crash the probe
            device["error"] = f"{type(e).__name__}: {e}"
    else:
        device["error"] = f"hdc missing at {HDC}"

    profiles = (sorted(str(p) for p in PROFILE_DIR.glob("*.p7b")
                       if not p.name.startswith("verify-"))
                if PROFILE_DIR.is_dir() else [])
    signing = {
        "keystore": {"path": str(HOKIT_P12), "ok": HOKIT_P12.is_file()},
        "cert_dir": str(HOKIT_CERT_DIR),
        "profile_dir": str(PROFILE_DIR),
        "profiles": profiles,
        "p12_pwd_env": "HOKIT_P12_PWD",
    }

    code = (1 if missing_tools else 0) | (2 if not device["reachable"] else 0)

    if as_json:
        print(json.dumps({"tools": tools, "device": device, "signing": signing,
                          "exit_code": code}, indent=2, ensure_ascii=False))
        return code

    print("== SilkSong-Neon device environment ==")
    print("\n[tools]")
    for name, info in tools.items():
        print(f"  {'OK     ' if info['ok'] else 'MISSING'} {name:14s} {info['path']}")
    if missing_tools:
        print(f"  !! missing: {', '.join(missing_tools)}")

    print("\n[device]")
    print(f"  endpoint       {device['endpoint']}")
    if device["targets"]:
        for row in device["targets"]:
            print(f"  target         {row['key']:24s} {row['transport']:8s} {row['state']}")
    else:
        print("  target         (none listed)")
    if device["reachable"]:
        print(f"  connected      {device['target']}")
        print(f"  udid           {device['udid']}")
        for k, v in device["props"].items():
            print(f"  {k:28s} {v}")
    else:
        print(f"  !! {device['error']}")

    print("\n[signing]")
    print(f"  keystore       {'OK   ' if signing['keystore']['ok'] else 'MISS'} {HOKIT_P12}")
    print(f"  keystore pwd   ${signing['p12_pwd_env']}")
    print(f"  certs          {HOKIT_CERT_DIR}")
    print(f"  profiles       {PROFILE_DIR}")
    if profiles:
        for p in profiles:
            print(f"    - {Path(p).name}")
    else:
        print("    (none cached; a new bundle needs HoKit + network to provision)")

    print("\n[verdict]")
    print(f"  tools  : {'ok' if not missing_tools else 'INCOMPLETE'}")
    print(f"  device : {'ok' if device['reachable'] else 'NOT CONNECTED'}")
    return code


# -------------------------------------------------------------------- CLI ----
def print_env() -> int:
    values = {
        "OHOS_SDK": OHOS_SDK,
        "SYSROOT": SYSROOT,
        "CLANG": CLANG,
        "CLANGXX": CLANGXX,
        "READELF": READELF,
        "NM": NM,
        "STRIP": STRIP,
        "LLD": LLD,
        "HDC": HDC,
        "JAVA": JAVA,
        "HAP_SIGN_TOOL": HAP_SIGN_TOOL,
        "PROFILE_DIR": PROFILE_DIR,
        "DEVICE_ENDPOINT": DEVICE_ENDPOINT,
        "KNOWN_UDID": KNOWN_UDID,
    }
    for k, v in values.items():
        print(f"{k}={v}")
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("command", nargs="?", default="check", choices=("check", "print"))
    ap.add_argument("--connect", metavar="IP:PORT",
                    help="endpoint for hdc tconn (default: $OHOS_DEVICE)")
    ap.add_argument("--no-connect", action="store_true",
                    help="only inspect already-connected targets")
    ap.add_argument("--json", action="store_true", help="machine-readable output (check)")
    args = ap.parse_args(argv)

    if args.command == "print":
        return print_env()
    use_connect = None if args.no_connect else args.connect
    return check(connect=use_connect, do_connect=not args.no_connect,
                 as_json=args.json)


if __name__ == "__main__":
    sys.exit(main())

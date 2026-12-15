#!/usr/bin/env python3
"""Build (and optionally sign / install / run) the SilkSong-Neon M1 probe HAP.

The project lives in ``hap/`` and is a deliberately minimal stage-mode HAP:

    bundleName   com.silksong.ohos      (official Silksong OHOS bundle)
    ability      EntryAbility
    UI           one full-window XComponent(id="silksong_surface", SURFACE,
                 libraryname="entry") — ArkUI loads libentry.so
    native       libentry.so registers OH_NativeXComponent_Callback, logs the
                 OHNativeWindow* + surface size to hilog and to
                 /data/storage/el2/base/files/m1_probe.log, and dlopen()s every
                 .so staged in entry/libs/arm64-v8a/ (none by default)

Build reuse
-----------
hvigor 6.26.22 + DevEco's Node are used directly, with ``node_modules`` copied
once from ``D:\\HSL\\host-template`` (override with ``SILK_HOST_TEMPLATE``).
Nothing under ``D:\\HSL`` is written: the HoKit profile cache is redirected to
``<repo>/build/hsl-sign/hokit-provision`` through ``HSL_BUILD``.

Signing
-------
``D:\\HSL\\scripts\\sign_hap_hokit.py`` signs the HAP with the HoKit debug
certificate.  A *new* bundle needs HoKit to be logged in and reachable (the
first ``com.silksong.ohos`` profile is requested from AGC); afterwards the
cached ``.p7b`` makes signing offline.  If signing is unavailable the script
keeps the unsigned HAP, prints the reason and exits 0 unless ``--require-sign``.

Usage
-----
    py -3 -I scripts/build_m1_hap.py                    # build unsigned HAP
    py -3 -I scripts/build_m1_hap.py --sign             # build + HoKit sign
    py -3 -I scripts/build_m1_hap.py --sign --install   # + bm install on device
    py -3 -I scripts/build_m1_hap.py --sign --install --run
    py -3 -I scripts/build_m1_hap.py --bump --sign --install --run
    py -3 -I scripts/build_m1_hap.py --reprovision      # drop cached profile

Exit codes: 0 success (or unsigned build when signing was not required),
1 build/install/verification failure, 2 signing requested with --require-sign
but HoKit could not sign.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
import device_env as env  # noqa: E402

BUNDLE = "com.silksong.ohos"
ABILITY = "EntryAbility"
VERSION_NAME = "0.3.0-m3"

PROJECT = ROOT / "hap"
ENTRY = PROJECT / "entry"
UNSIGNED_HAP = (ENTRY / "build" / "default" / "outputs" / "default"
                / "entry-default-unsigned.hap")
SIGNED_HAP = UNSIGNED_HAP.with_name("entry-default-hokit-signed.hap")
ACL = "ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY"

DEFAULT_HOST_TEMPLATE = Path(r"D:\HSL\host-template")
HOST_TEMPLATE = Path(os.environ.get("SILK_HOST_TEMPLATE", DEFAULT_HOST_TEMPLATE))
# Where sign_hap_hokit.py caches issued profiles (after HSL_BUILD redirection).
SIGN_BUILD_DIR = ROOT / "build" / "hsl-sign"
PROFILE_CACHE = SIGN_BUILD_DIR / "hokit-provision" / f"{BUNDLE}.p7b"
SIGN_SCRIPT = Path(os.environ.get("SILK_SIGN_SCRIPT",
                                  r"D:\HSL\scripts\sign_hap_hokit.py"))

# hvigor 6.26.22 must run on DevEco's Node 24; system Node >= 26 breaks on
# fs.rmdirSync.  Same constraint as D:\HSL.
NODE = Path(os.environ.get("SILK_NODE",
                           r"C:\Program Files\Huawei\DevEco Studio\tools\node\node.exe"))
HVIGOR_MARKER = Path("@ohos") / "hvigor" / "src" / "base" / "boot" / "hooks" / "exit.js"


def log(msg: str) -> None:
    print(f"  {msg}")


def _tolerant_stdio() -> None:
    """HoKit/hap-sign-tool emit Chinese text; a GBK console must not crash us."""
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(errors="replace")
        except (AttributeError, ValueError):
            pass


_tolerant_stdio()


def fail(msg: str) -> None:
    print(f" !! {msg}", file=sys.stderr)
    sys.exit(1)


def run(argv: list[str], *, cwd: Path | None = None,
        env_extra: dict[str, str] | None = None, quiet: bool = False,
        check: bool = True) -> subprocess.CompletedProcess:
    e = dict(os.environ)
    e["MSYS_NO_PATHCONV"] = "1"
    if env_extra:
        e.update(env_extra)
    cmds = [str(a) for a in argv]
    if not quiet:
        log("$ " + " ".join(cmds))
    p = subprocess.run(cmds, cwd=str(cwd) if cwd else None, env=e,
                       capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    out = (p.stdout or "") + (p.stderr or "")
    if p.returncode != 0 and check:
        tail = out[-6000:]
        print(tail, file=sys.stderr)
        fail(f"exit {p.returncode}: {cmds[0]}")
    return p


# ------------------------------------------------------------------ project ---
def prepare_project(bump: bool) -> None:
    """Generate local.properties and (optionally) bump versionCode."""
    sdk_dir = env.DEVECO_SDK_HOME
    if not (sdk_dir / "default" / "openharmony").is_dir():
        fail(f"DevEco SDK not found at {sdk_dir} (set DEVECO_SDK_HOME)")
    local_props = PROJECT / "local.properties"
    local_props.write_text("sdk.dir=" + str(sdk_dir).replace("\\", "/") + "\n",
                           encoding="utf-8")
    log(f"local.properties sdk.dir={sdk_dir}")

    app = PROJECT / "AppScope" / "app.json5"
    text = app.read_text(encoding="utf-8")
    if bump:
        m = re.search(r'"versionCode":\s*(\d+)', text)
        if not m:
            fail(f"no versionCode in {app}")
        code = int(m.group(1)) + 1
        text = re.sub(r'"versionCode":\s*\d+', f'"versionCode": {code}', text)
        app.write_text(text, encoding="utf-8")
        log(f"versionCode bumped to {code}")
    m = re.search(r'"bundleName":\s*"([^"]+)"', text)
    if not m or m.group(1) != BUNDLE:
        fail(f"{app} bundleName is not {BUNDLE}")
    m = re.search(r'"versionCode":\s*(\d+)', text)
    log(f"bundle={BUNDLE} versionCode={m.group(1) if m else '?'}")


def sync_node_modules() -> None:
    """Reuse the proven hvigor 6.26.22 tree; never write into D:\\HSL."""
    src = HOST_TEMPLATE / "node_modules"
    if not (src / HVIGOR_MARKER).is_file():
        fail(f"{src} does not look like the HSL host-template node_modules "
             f"(missing {HVIGOR_MARKER}). Set SILK_HOST_TEMPLATE to a project "
             f"that has @ohos/hvigor 6.26.22 installed.")
    dst = PROJECT / "node_modules"
    if (dst / HVIGOR_MARKER).is_file():
        log("node_modules already staged")
        return
    if dst.exists():
        shutil.rmtree(dst)
    log(f"copying node_modules <- {src} (263 MB, once)")
    shutil.copytree(src, dst)
    log("node_modules staged")


def build_hap() -> Path:
    hvigor = PROJECT / "node_modules" / "@ohos" / "hvigor" / "bin" / "hvigor.js"
    if not hvigor.is_file():
        fail(f"{hvigor} missing")
    if not NODE.is_file():
        fail(f"DevEco Node not found at {NODE} (set SILK_NODE)")

    if UNSIGNED_HAP.is_file():
        UNSIGNED_HAP.unlink()
    if SIGNED_HAP.is_file():
        SIGNED_HAP.unlink()
    legacy_signed = UNSIGNED_HAP.with_name(UNSIGNED_HAP.stem + "-hokit-signed.hap")
    if legacy_signed.is_file():
        legacy_signed.unlink()

    run([NODE, hvigor, "assembleHap",
         "-p", "product=default", "-p", "buildMode=debug", "--no-daemon"],
        cwd=PROJECT,
        env_extra={
            "DEVECO_SDK_HOME": str(env.DEVECO_SDK_HOME),
            "OHOS_BASE_SDK_HOME": str(env.OHOS_SDK.parent),
            "PATH": str(env.JAVA.parent) + os.pathsep + os.environ.get("PATH", ""),
        })
    if not UNSIGNED_HAP.is_file():
        fail(f"hvigor reported success but {UNSIGNED_HAP} is missing")
    return UNSIGNED_HAP


def verify_hap(hap: Path) -> dict:
    with zipfile.ZipFile(hap) as z:
        names = z.namelist()
        libs = [(i.filename, i.file_size) for i in z.infolist()
                if i.filename.startswith("libs/") and not i.is_dir()]
        mod = json.loads(z.read("module.json")) if "module.json" in names else {}
        pkg = json.loads(z.read("pack.info")) if "pack.info" in names else {}
    app = mod.get("app", {})
    bundle = app.get("bundleName") or pkg.get("app", {}).get("bundleName")
    code = app.get("versionCode")
    name = app.get("versionName")
    if bundle != BUNDLE:
        fail(f"HAP bundleName is {bundle!r}, expected {BUNDLE!r}")
    for required in ("libs/arm64-v8a/libentry.so", "module.json", "ets/modules.abc"):
        if required not in names:
            fail(f"HAP is missing {required}")
    log(f"HAP {hap}")
    log(f"bundle={bundle} versionCode={code} versionName={name} "
        f"size={hap.stat().st_size / 1048576.0:.2f} MiB")
    if libs:
        for n, size in libs:
            log(f"{size / 1048576.0:8.2f} MiB  {n}")
    else:
        fail("HAP contains no libs/ (libentry.so was not packed)")
    return {"bundle": bundle, "versionCode": code, "libs": [n for n, _ in libs]}


# ------------------------------------------------------------------ signing ---
def sign_hap(hap: Path, connect: str | None) -> tuple[bool, str]:
    """Run the HSL HoKit signer. Returns (ok, detail) without raising."""
    if not SIGN_SCRIPT.is_file():
        return False, f"signer not found: {SIGN_SCRIPT}"
    cached = PROFILE_CACHE if PROFILE_CACHE.is_file() else None
    argv = [sys.executable, "-I", str(SIGN_SCRIPT),
            "--hap", str(hap),
            "--out", str(SIGNED_HAP),
            "--bundle", BUNDLE,
            "--acl", ACL]
    if connect:
        argv += ["--connect", connect]
    if cached:
        argv += ["--profile", str(cached)]
        log(f"using cached profile {cached}")
    else:
        log("no cached profile: requesting one from AGC via HoKit "
            "(needs HoKit login + network)")
    # sign_hap_hokit.py writes its profile cache under $HSL_BUILD/hokit-provision;
    # redirect it into this repo so D:\HSL is never modified.
    p = run(argv, cwd=SIGN_SCRIPT.parent.parent, quiet=False, check=False,
            env_extra={"HSL_BUILD": str(SIGN_BUILD_DIR)})
    out = (p.stdout or "") + (p.stderr or "")
    print(out.rstrip())
    if p.returncode != 0:
        if "HOKIT_P12_PWD" in out:
            return False, ("HOKIT_P12_PWD is not available. It is usually loaded "
                           "from D:\\HSL\\hsl.env; export it in the environment "
                           "to sign.")
        if any(k in out for k in ("user_info.json", "re-login", "login",
                                  "401", "403")):
            return False, ("HoKit is not logged in or the session expired. Open "
                           "HoKit, sign in, then re-run with --sign.")
        return False, ("HoKit signing failed; a new bundle needs HoKit logged in "
                       "and network access to AGC. See the output above.")
    if not SIGNED_HAP.is_file():
        return False, "signer exited 0 but produced no signed HAP"
    return True, str(SIGNED_HAP)


def require_keystore_password() -> str | None:
    if os.environ.get("HOKIT_P12_PWD"):
        return None
    # hsl.env is loaded by sign_hap_hokit.py itself; check it exists so the
    # message can be actionable without printing the secret.
    hsl_env = SIGN_SCRIPT.parent.parent / "hsl.env"
    if hsl_env.is_file():
        try:
            if any(line.strip().startswith("HOKIT_P12_PWD=")
                   for line in hsl_env.read_text(encoding="utf-8").splitlines()):
                return None
        except OSError:
            pass
    return ("HOKIT_P12_PWD is not set and D:\\HSL\\hsl.env does not define it. "
            "Export HOKIT_P12_PWD before signing.")


# --------------------------------------------------------------- deployment ---
def install_hap(hap: Path, connect: str | None) -> str:
    if not hap.name.endswith("-hokit-signed.hap"):
        fail("refusing to install an unsigned HAP (bm would reject it with "
             "9568257). Run with --sign first.")
    target = env.ensure_device(connect)
    log(f"device {target}")
    remote_dir = "/data/local/tmp/silksong-m1/"
    remote = remote_dir + hap.name
    run([env.HDC, "-t", target, "shell", "mkdir", "-p", remote_dir])
    run([env.HDC, "-t", target, "file", "send", str(hap), remote])
    p = run([env.HDC, "-t", target, "shell",
             "bm", "install", "-r", "-g", "-p", remote], check=False)
    out = (p.stdout or "") + (p.stderr or "")
    print(out.rstrip())
    if p.returncode != 0 or "success" not in out.lower():
        fail("bm install failed (see output above)")
    log(f"installed {BUNDLE}")
    return target


def run_app(target: str) -> None:
    p = run([env.HDC, "-t", target, "shell",
             "aa", "start", "-a", ABILITY, "-b", BUNDLE], check=False)
    out = (p.stdout or "") + (p.stderr or "")
    print(out.rstrip())
    if p.returncode != 0 or "error" in out.lower():
        fail("aa start failed")
    log(f"started {BUNDLE}/{ABILITY}")
    log("logs: hdc -t %s shell hilog | grep SilkSongM1" % target)
    log("file: hdc -t %s shell 'cat /data/storage/el2/base/files/m1_probe.log'" % target)


# --------------------------------------------------------------------- main ---
def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--sign", action="store_true", help="sign with HoKit")
    ap.add_argument("--require-sign", action="store_true",
                    help="fail if HoKit signing does not succeed")
    ap.add_argument("--install", action="store_true",
                    help="bm install on the device (requires signing)")
    ap.add_argument("--run", action="store_true",
                    help="aa start EntryAbility after install")
    ap.add_argument("--bump", action="store_true",
                    help="increment versionCode before building")
    ap.add_argument("--reprovision", action="store_true",
                    help="delete the cached HoKit profile and request a new one")
    ap.add_argument("--clean", action="store_true",
                    help="remove entry/build and oh_modules before building")
    ap.add_argument("--connect", metavar="IP:PORT", default=None,
                    help=f"hdc endpoint (default {env.DEVICE_ENDPOINT})")
    ap.add_argument("--keystore-pwd-env", default="HOKIT_P12_PWD")
    ap.add_argument("--no-sign", action="store_true",
                    help="explicitly skip signing (same as omitting --sign)")
    args = ap.parse_args(argv)

    do_sign = args.sign and not args.no_sign
    if (args.install or args.run) and not do_sign:
        ap.error("--install/--run need --sign (an unsigned HAP cannot be installed)")

    print("== SilkSong-Neon M1 HAP ==")
    prepare_project(args.bump)

    if args.clean:
        for stale in (ENTRY / "build", ENTRY / "oh_modules", PROJECT / ".hvigor",
                      PROJECT / ".cxx"):
            if stale.is_dir():
                shutil.rmtree(stale)
                log(f"removed {stale}")

    sync_node_modules()
    hap = build_hap()
    verify_hap(hap)

    signed_ok = False
    signed_path = ""
    if do_sign:
        if args.reprovision and PROFILE_CACHE.is_file():
            PROFILE_CACHE.unlink()
            log(f"removed cached profile {PROFILE_CACHE}")
        warn = require_keystore_password()
        if warn:
            print(f" !! {warn}", file=sys.stderr)
            if args.require_sign:
                return 2
        else:
            signed_ok, detail = sign_hap(hap, args.connect)
            if signed_ok:
                signed_path = detail
                log(f"signed HAP: {signed_path}")
            else:
                print(f" !! signing unavailable: {detail}", file=sys.stderr)
                print(" !! the unsigned HAP above is still usable for inspection; "
                      "re-run with --sign once HoKit is logged in.", file=sys.stderr)
                if args.require_sign:
                    return 2
    else:
        log("unsigned build only (pass --sign to sign with HoKit)")

    target = None
    if args.install:
        if not signed_ok:
            fail("signing did not succeed; cannot install")
        target = install_hap(Path(signed_path), args.connect)
    if args.run:
        if target is None:
            fail("--run requires --install")
        run_app(target)

    print("\n== summary ==")
    print(f"  unsigned HAP : {UNSIGNED_HAP}")
    print(f"  signed HAP   : {signed_path if signed_ok else '(not signed)'}")
    print(f"  bundle       : {BUNDLE}")
    if not signed_ok and do_sign:
        print("  signing      : unavailable (see message above)")
    elif do_sign:
        print("  signing      : ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())

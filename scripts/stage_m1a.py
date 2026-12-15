#!/usr/bin/env python3
"""Stage the M1-B native payload into the probe HAP's libs/arm64-v8a/.

M1-A proved the device linker can *load* Unity.  M1-B additionally boots the
engine's JNI surface (JavaVM/JNIEnv stand-in) and translates its Android
Vulkan surface to HarmonyOS, and M2 adds the game's own IL2CPP runtime, so
the payload grows to eight files:

    dest name            source
    -------------------  -----------------------------------------------------
    libbionic_shim.so    native/shim/out/arm64-v8a/libbionic_shim.so
    liblog.so            native/shim/out/arm64-v8a/liblog_shim.so   (renamed)
    libandroid.so        native/shim/out/arm64-v8a/libandroid_shim.so (relinked)
    libmediandk.so       native/shim/out/arm64-v8a/libmediandk_shim.so (renamed)
    libfake_jni.so       native/host/out/arm64-v8a/libfake_jni.so    (built here)
    libvulkan.so         native/host/out/arm64-v8a/libvulkan_shim.so (built here;
                         keeps SONAME libvulkan_shim.so, renamed so Unity's
                         dlopen("libvulkan.so") finds the shim in the HAP libs)
    libunity.so          cache/android-player-6000.0.61f1/Variations/il2cpp/
                         Release/Libs/arm64-v8a/libunity.so
    libil2cpp.so         build/m2-il2cpp/out/arm64-v8a/libil2cpp.so
                         (copied through `llvm-strip --strip-debug`; the
                         unstripped worker-11 build stays untouched in build/)

libfake_jni.so and libvulkan_shim.so are compiled from native/host/*.c with the
DevEco OpenHarmony clang (the same toolchain as the shims) on every staging run
unless their outputs are already newer than the sources.

`nativeLib.collectAllLibs=true` in entry/build-profile.json5 packs whatever is
in that directory verbatim, and `dlopen` of anything outside the signed HAP is
not permitted, so the renames have to happen here, before hvigor runs.

The renames exist because the shims keep their original `DT_SONAME`
(`liblog_shim.so`, ...).  OHOS ld-musl loads a dependency by file name and does
not reject a SONAME mismatch.  libandroid.so is the exception: it is relinked
here (see below) and gets SONAME `libandroid.so`.

Dependency scope (why libandroid.so must NEED libbionic_shim.so + libfake_jni.so)
--------------------------------------------------------------------------------
The first device run failed with

    Error relocating .../libunity.so: __errno: symbol not found

even though `dlsym(RTLD_DEFAULT, "__errno")` returned the shim's address.
OHOS's ld-musl resolves a dlopen()ed library's relocations against that
library's own dependency closure; a separate `RTLD_GLOBAL` dlopen() feeds
`dlsym(RTLD_DEFAULT)` but does not put symbols into another library's closure.
libunity.so NEEDs libandroid.so, liblog.so and libmediandk.so but not
libbionic_shim.so, so `__errno`/`__sF` were out of reach.

The fix is a normal link-time edge: libandroid.so is relinked from
`native/shim/android_shim.c` with `-Wl,--no-as-needed libbionic_shim.so`.
libbionic_shim.so then sits in libunity's transitive dependency closure and the
bionic surface resolves.  The same rule applies to M1-B's surface bridge:
android_shim.c calls silksong_anative_window_from_surface() (exported by
libfake_jni.so), so the relinked libandroid.so also carries a NEEDED edge on
libfake_jni.so.  The original shim output is not modified; only the staged copy
is.

Android `@LIBC` symbol versions are *not* a problem: device libc.so and the
shims export unversioned symbols, and OHOS ld-musl accepts an unversioned
definition for a versioned reference (verified on device — the stock
libunity.so loads unmodified).

Usage:
    py -3 -I scripts/stage_m1a.py            # build + copy + relink + verify
    py -3 -I scripts/stage_m1a.py --check    # verify only, change nothing
    py -3 -I scripts/stage_m1a.py --clean    # remove staged payload first

Exit codes: 0 ok, 1 missing source / verification failure.
"""
from __future__ import annotations

import argparse
import hashlib
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
sys.path.insert(0, str(HERE))
import device_env as env  # noqa: E402

DEST = ROOT / "hap" / "entry" / "libs" / "arm64-v8a"
SHIM_OUT = ROOT / "native" / "shim" / "out" / "arm64-v8a"
ANDROID_SHIM_SRC = ROOT / "native" / "shim" / "android_shim.c"
BIONIC_SHIM = SHIM_OUT / "libbionic_shim.so"
HOST_SRC = ROOT / "native" / "host"
HOST_OUT = HOST_SRC / "out" / "arm64-v8a"
FAKE_JNI_SRC = HOST_SRC / "fake_jni.c"
INPUT_BRIDGE_SRC = HOST_SRC / "input_bridge.c"
VULKAN_SHIM_SRC = HOST_SRC / "vulkan_ohos_shim.c"
FAKE_JNI = HOST_OUT / "libfake_jni.so"
VULKAN_SHIM = HOST_OUT / "libvulkan_shim.so"
AAUDIO_SRC = SHIM_OUT / "libaaudio.so"
UNITY_SRC = (ROOT / "cache" / "android-player-6000.0.61f1" / "Variations"
             / "il2cpp" / "Release" / "Libs" / "arm64-v8a" / "libunity.so")
IL2CPP_SRC = (ROOT / "build" / "m2-il2cpp" / "out" / "arm64-v8a"
              / "libil2cpp.so")
STAMP_DIR = ROOT / "build" / "stage-m1a"

# (destination file name, source path)
STAGE = [
    ("libbionic_shim.so", SHIM_OUT / "libbionic_shim.so"),
    ("liblog.so", SHIM_OUT / "liblog_shim.so"),
    ("libandroid.so", SHIM_OUT / "libandroid_shim.so"),
    ("libmediandk.so", SHIM_OUT / "libmediandk_shim.so"),
    ("libaaudio.so", AAUDIO_SRC),
    ("libfake_jni.so", HOST_OUT / "libfake_jni.so"),
    # Installed under the name Unity dlopen()s ("libvulkan.so", searched in the
    # app lib dir before /system/lib64) while keeping the distinct SONAME
    # libvulkan_shim.so.  This makes Unity's dlsym(handle,"vkGetInstanceProcAddr")
    # fallback land on the shim even when its override slot is cleared.
    ("libvulkan.so", HOST_OUT / "libvulkan_shim.so"),
    ("libunity.so", UNITY_SRC),
    ("libil2cpp.so", IL2CPP_SRC),
]
MANAGED = {name for name, _ in STAGE}
# Sources that are copied through llvm-strip --strip-debug (the source file is
# never modified; the stripped copy goes straight to the destination).
STRIP_DEBUG = {"libil2cpp.so"}

# libunity.so DT_NEEDED entries that must be satisfied by this staging or by
# the OS.  libm.so / libdl.so / libnative_window.so are not staged: the device
# provides them to app processes (the shell cannot stat them, which is why an
# ad-hoc `dlopen` test from `hdc shell` would mislead).
SYSTEM_PROVIDED = {"libz.so", "libEGL.so", "libm.so", "libdl.so",
                   "libc.so", "libnative_window.so", "libohaudio.so",
                   "libhilog_ndk.z.so"}


def log(msg: str) -> None:
    print(f"  {msg}")


def fail(msg: str) -> None:
    print(f" !! {msg}", file=sys.stderr)
    sys.exit(1)


def readelf_dynamic(path: Path) -> tuple[str, list[str]]:
    """Return (soname, needed) parsed from llvm-readelf -d."""
    if not env.READELF.is_file():
        fail(f"llvm-readelf not found at {env.READELF}")
    p = subprocess.run([str(env.READELF), "-d", str(path)],
                       capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    if p.returncode != 0:
        fail(f"llvm-readelf failed on {path}: {p.stderr.strip()}")
    soname = ""
    needed: list[str] = []
    for line in p.stdout.splitlines():
        if "(SONAME)" in line:
            soname = line.rsplit("[", 1)[-1].rstrip("]").strip()
        elif "(NEEDED)" in line:
            needed.append(line.rsplit("[", 1)[-1].rstrip("]").strip())
    return soname, needed


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def clean() -> None:
    if not DEST.is_dir():
        return
    for name in sorted(MANAGED):
        p = DEST / name
        if p.is_file():
            p.unlink()
            log(f"removed {p.name}")


def _compile(name: str, src: Path, extra: list[str], libs: list[str],
             *, force: bool, extra_srcs: list[Path] | None = None) -> None:
    out = HOST_OUT / name
    srcs = [src] + (extra_srcs or [])
    for s in srcs:
        if not s.is_file():
            fail(f"source missing: {s}")
    newest = max(s.stat().st_mtime for s in srcs)
    if not force and out.is_file() and out.stat().st_mtime > newest:
        log(f"{name}: up to date ({out.relative_to(ROOT)})")
        return
    if not env.CLANG.is_file():
        fail(f"clang not found at {env.CLANG} (needed to build {name})")
    argv = [
        str(env.CLANG), "--target=aarch64-linux-ohos",
        f"--sysroot={env.SYSROOT}",
        "-fPIC", "-O2", "-Wall", "-Wextra", "-Werror", "-std=c11",
        "-shared", "-fvisibility=default",
        "-Wl,--no-undefined", "-Wl,--build-id=sha1",
        "-I", str(HOST_SRC),
        "-I", str(env.NAPI_INCLUDE), "-L", str(env.NATIVE_LIB),
        f"-Wl,-soname,{name}",
        *extra, *libs,
        "-o", str(out), *[str(s) for s in srcs],
    ]
    log(f"building {name} <- " + ", ".join(str(s.relative_to(ROOT)) for s in srcs))
    p = subprocess.run(argv, capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    if p.returncode != 0:
        fail(f"build of {name} failed:\n{(p.stdout or '')[-3000:]}"
             f"{(p.stderr or '')[-3000:]}")


def build_host_shims(force: bool = False) -> None:
    """Compile native/host/*.c into libfake_jni.so and libvulkan_shim.so."""
    HOST_OUT.mkdir(parents=True, exist_ok=True)
    _compile("libfake_jni.so", FAKE_JNI_SRC, ["-D__MUSL__"], ["-ldl"],
             force=force, extra_srcs=[INPUT_BRIDGE_SRC])
    _compile("libvulkan_shim.so", VULKAN_SHIM_SRC, ["-D__MUSL__"],
             ["-ldl", "-lpthread"], force=force)


def ensure_link_edges(dest: Path) -> None:
    """Relink libandroid.so with NEEDED edges on the bionic + fake-JNI shims.

    See the module docstring: OHOS ld-musl only consults a dlopen()ed
    library's dependency closure when relocating it, so the bionic surface and
    the M1-B ANativeWindow_fromSurface bridge must be reachable from
    libunity.so through one of its own DT_NEEDED entries.
    """
    _soname, needed = readelf_dynamic(dest)
    want = ("libbionic_shim.so", "libfake_jni.so")
    if (all(n in needed for n in want) and dest.is_file()
            and ANDROID_SHIM_SRC.is_file()
            and dest.stat().st_mtime >= ANDROID_SHIM_SRC.stat().st_mtime):
        log(f"{dest.name}: dependencies on {' + '.join(want)} present")
        return
    if not ANDROID_SHIM_SRC.is_file():
        fail(f"cannot relink {dest.name}: {ANDROID_SHIM_SRC} missing")
    for lib in (BIONIC_SHIM, FAKE_JNI):
        if not lib.is_file():
            fail(f"cannot relink {dest.name}: {lib} missing")
    if not env.CLANG.is_file():
        fail(f"clang not found at {env.CLANG} (needed to relink {dest.name})")
    argv = [
        str(env.CLANG), "--target=aarch64-linux-ohos",
        f"--sysroot={env.SYSROOT}",
        "-fPIC", "-O2", "-Wall", "-Wextra", "-Wno-unused-parameter",
        "-shared", "-fvisibility=default",
        "-Wl,--no-undefined", "-Wl,--build-id=sha1",
        "-I", str(env.NAPI_INCLUDE), "-L", str(env.NATIVE_LIB),
        "-Wl,-soname,libandroid.so",
        "-Wl,--no-as-needed", str(BIONIC_SHIM), str(FAKE_JNI),
        "-lnative_window", "-lnative_vsync", "-ldl",
        "-o", str(dest), str(ANDROID_SHIM_SRC),
    ]
    log(f"relinking {dest.name} with NEEDED "
        f"{' + '.join(want)}")
    p = subprocess.run(argv, capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    if p.returncode != 0:
        fail(f"relink of {dest.name} failed:\n{(p.stdout or '')[-3000:]}"
             f"{(p.stderr or '')[-3000:]}")
    _soname, needed = readelf_dynamic(dest)
    for lib in want:
        if lib not in needed:
            fail(f"relinked {dest.name} still lacks {lib} in NEEDED")


def verify(require_edges: bool) -> list[dict]:
    if not DEST.is_dir():
        fail(f"{DEST} does not exist")
    rows = []
    for name, _src in STAGE:
        p = DEST / name
        if not p.is_file():
            fail(f"missing staged {p}")
        soname, needed = readelf_dynamic(p)
        rows.append({"name": name, "size": p.stat().st_size,
                     "soname": soname, "needed": needed, "sha256": sha256(p)})
    unity = next(r for r in rows if r["name"] == "libunity.so")
    staged = {r["name"] for r in rows}
    unresolved = [n for n in unity["needed"]
                  if n not in staged and n not in SYSTEM_PROVIDED]
    if unresolved:
        fail(f"libunity.so needs {unresolved}: neither staged nor known-OS")
    il2cpp = next(r for r in rows if r["name"] == "libil2cpp.so")
    unresolved_i = [n for n in il2cpp["needed"]
                    if n not in staged and n not in SYSTEM_PROVIDED]
    if unresolved_i:
        fail(f"libil2cpp.so needs {unresolved_i}: neither staged nor known-OS")
    aaudio = next(r for r in rows if r["name"] == "libaaudio.so")
    unresolved_a = [n for n in aaudio["needed"]
                    if n not in staged and n not in SYSTEM_PROVIDED]
    if unresolved_a:
        fail(f"libaaudio.so needs {unresolved_a}: neither staged nor known-OS")
    android = next(r for r in rows if r["name"] == "libandroid.so")
    if require_edges:
        missing = [n for n in ("libbionic_shim.so", "libfake_jni.so")
                   if n not in android["needed"]]
        if missing:
            fail(f"libandroid.so does not depend on {missing}; OHOS ld-musl "
                 "would not see __errno/__sF or "
                 "silksong_anative_window_from_surface when relocating "
                 "libunity.so. Re-run without --check to relink it.")
    return rows


def main(argv: list[str] | None = None) -> int:
    global DEST
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--check", action="store_true",
                    help="verify the staged payload without copying")
    ap.add_argument("--clean", action="store_true",
                    help="remove the managed .so files before staging")
    ap.add_argument("--dest", type=Path, default=DEST)
    ap.add_argument("--no-build", action="store_true",
                    help="do not compile libfake_jni.so / libvulkan_shim.so")
    ap.add_argument("--force-build", action="store_true",
                    help="recompile the native/host shims even if up to date")
    ap.add_argument("--no-relink", action="store_true",
                    help="do not relink libandroid.so with the "
                         "libbionic_shim.so + libfake_jni.so dependency edges")
    args = ap.parse_args(argv)
    DEST = args.dest

    print("== SilkSong-Neon M1-B staging ==")
    if args.clean and not args.check:
        clean()

    if not args.check:
        if not args.no_build:
            build_host_shims(force=args.force_build)
        DEST.mkdir(parents=True, exist_ok=True)
        for name, src in STAGE:
            if not src.is_file():
                fail(f"source missing: {src}")
            dst = DEST / name
            if name in STRIP_DEBUG:
                # dst is a stripped copy, so its bytes never match src.  Keep a
                # sidecar with the source SHA-256 (outside DEST so it is never
                # packed into the HAP) and re-strip whenever the source changes.
                src_hash = sha256(src)
                STAMP_DIR.mkdir(parents=True, exist_ok=True)
                stamp = STAMP_DIR / (name + ".src.sha256")
                prior = stamp.read_text(encoding="utf-8").strip() if stamp.is_file() else ""
                if (dst.is_file() and dst.stat().st_size > 0
                        and prior == src_hash):
                    log(f"unchanged {name} (already stripped-staged)")
                    continue
                if not env.STRIP.is_file():
                    fail(f"llvm-strip not found at {env.STRIP} "
                         f"(needed for {name})")
                tmp = dst.with_name(dst.name + ".strip-tmp")
                if tmp.exists():
                    tmp.unlink()
                log(f"stripping {name} <- {src.relative_to(ROOT)} "
                    f"({src.stat().st_size / 1048576.0:.2f} MiB -> "
                    f"{dst.relative_to(ROOT)})")
                p = subprocess.run(
                    [str(env.STRIP), "--strip-debug", "-o", str(tmp), str(src)],
                    capture_output=True, text=True, encoding="utf-8",
                    errors="replace")
                if p.returncode != 0:
                    fail(f"llvm-strip failed on {src}:\n"
                         f"{(p.stdout or '')[-3000:]}{(p.stderr or '')[-3000:]}")
                tmp.replace(dst)
                stamp.write_text(src_hash + "\n", encoding="utf-8")
                log(f"staged {name} ({dst.stat().st_size / 1048576.0:.2f} MiB)")
                continue
            if dst.is_file() and sha256(dst) == sha256(src):
                log(f"unchanged {name}")
                continue
            shutil.copy2(src, dst)
            log(f"staged {name} <- {src.relative_to(ROOT)}")
        if not args.no_relink:
            ensure_link_edges(DEST / "libandroid.so")

    rows = verify(require_edges=not args.no_relink)
    print("\n  staged payload:")
    for r in rows:
        print(f"    {r['size'] / 1048576.0:8.2f} MiB  {r['name']:<20s} "
              f"soname={r['soname'] or '-':<20s} sha256={r['sha256'][:16]}")
    for r in rows:
        if r["needed"]:
            print(f"    {r['name']:<20s} NEEDED {', '.join(r['needed'])}")
    print("\n  verify: files present, libunity.so dependencies covered, "
          "libandroid.so -> libbionic_shim.so + libfake_jni.so edges present")
    return 0


if __name__ == "__main__":
    sys.exit(main())

#!/usr/bin/env python3
"""Extract the official Hollow Knight: Silksong icon for the HAP.

Source priority
---------------
1. ``Hollow Knight Silksong.exe`` (the user's Steam copy): parse the Windows PE
   resource directory (``RT_GROUP_ICON`` / ``RT_ICON``) and pick the largest
   icon frame, preferring a PNG-encoded 256x256 frame (standard for Unity EXEs).
   Bitmap-only (DIB) frames are converted through Pillow by wrapping the frame
   in a one-entry ICO.
2. ``C:\\Program Files (x86)\\Steam\\appcache\\librarycache\\1030300*``:
   fall back to the largest square image in Steam's cache and resize to 256.

Outputs (all square PNGs, the same art in every slot referenced by the HAP):
    hap/AppScope/resources/base/media/app_icon.png
    hap/entry/src/main/resources/base/media/app_icon.png
    hap/entry/src/main/resources/base/media/icon.png
    hap/entry/src/main/resources/base/media/foreground.png
    hap/entry/src/main/resources/base/media/background.png   (solid #000000)
    hap/entry/src/main/resources/base/media/layered_image.json

Usage:
    python -I scripts/extract_icon.py [--exe PATH] [--out-dir DIR]
"""
from __future__ import annotations

import argparse
import io
import json
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_EXE = Path(
    r"D:\SteamLibrary\steamapps\common\Hollow Knight Silksong"
    r"\Hollow Knight Silksong.exe")
STEAM_CACHE_ROOT = Path(r"C:\Program Files (x86)\Steam\appcache\librarycache")
STEAM_APPID = "1030300"

APP_MEDIA = ROOT / "hap" / "AppScope" / "resources" / "base" / "media"
ENTRY_MEDIA = ROOT / "hap" / "entry" / "src" / "main" / "resources" / "base" / "media"

RT_ICON = 3
RT_GROUP_ICON = 14
PNG_SIG = b"\x89PNG\r\n\x1a\n"


# --------------------------------------------------------------- PE parsing ---
class PE:
    def __init__(self, data: bytes) -> None:
        self.data = data
        if data[:2] != b"MZ":
            raise ValueError("not a PE file (missing MZ)")
        pe = struct.unpack_from("<I", data, 0x3C)[0]
        if data[pe:pe + 4] != b"PE\0\0":
            raise ValueError("not a PE file (missing PE signature)")
        machine, nsec, _, _, _, optsz, _ = struct.unpack_from("<HHIIIHH", data, pe + 4)
        opt = pe + 24
        magic = struct.unpack_from("<H", data, opt)[0]
        if magic == 0x20B:          # PE32+
            dd = opt + 112
        elif magic == 0x10B:        # PE32
            dd = opt + 96
        else:
            raise ValueError(f"unknown PE optional header magic 0x{magic:x}")
        self.rsrc_rva, self.rsrc_size = struct.unpack_from("<II", data, dd + 2 * 8)
        self.sections = []
        sec = opt + optsz
        for i in range(nsec):
            off = sec + i * 40
            vsize, vaddr, rawsize, rawptr = struct.unpack_from("<IIII", data, off + 8)
            self.sections.append((vaddr, vsize, rawsize, rawptr))
        if not self.rsrc_rva or not self.rsrc_size:
            raise ValueError("PE has no resource directory")

    def rva2off(self, rva: int) -> int:
        for vaddr, vsize, rawsize, rawptr in self.sections:
            span = max(vsize, rawsize)
            if vaddr <= rva < vaddr + span:
                delta = rva - vaddr
                if delta >= rawsize:
                    raise ValueError(f"RVA 0x{rva:x} falls in uninitialised section data")
                return rawptr + delta
        raise ValueError(f"RVA 0x{rva:x} not mapped by any section")

    def resources(self):
        """Yield ((type, name, lang), offset, size) for every resource leaf."""
        base = self.rva2off(self.rsrc_rva)
        data = self.data

        def walk(off: int, path: tuple):
            # IMAGE_RESOURCE_DIRECTORY is 16 bytes
            nh, ni = struct.unpack_from("<HH", data, base + off + 12)
            for i in range(nh + ni):
                name, child = struct.unpack_from("<II", data, base + off + 16 + i * 8)
                if name & 0x80000000:
                    key = ("str", name & 0x7FFFFFFF)
                else:
                    key = name
                if child & 0x80000000:
                    yield from walk(child & 0x7FFFFFFF, path + (key,))
                else:
                    rva, size, _, _ = struct.unpack_from("<IIII", data, base + child)
                    yield path + (key,), rva, size

        for path, rva, size in walk(0, ()):
            yield path, self.rva2off(rva), size

    def blob(self, off: int, size: int) -> bytes:
        return self.data[off:off + size]


def _png_dims(png: bytes) -> tuple[int, int]:
    if png[:8] != PNG_SIG:
        raise ValueError("not PNG")
    w, h = struct.unpack_from(">II", png, 16)
    return w, h


def _dib_to_png(dib: bytes) -> bytes:
    """Convert a BITMAPINFOHEADER icon frame to PNG bytes via Pillow."""
    from PIL import Image  # imported lazily; only needed for non-PNG frames
    # Wrap the frame in a single-entry .ico so Pillow applies ICO semantics
    # (AND mask, bottom-up rows, 0 height meaning 2*height).
    w = struct.unpack_from("<i", dib, 4)[0]
    h2 = struct.unpack_from("<i", dib, 8)[0]
    bpp = struct.unpack_from("<H", dib, 14)[0]
    ico = (struct.pack("<HHH", 0, 1, 1)
           + struct.pack("<BBBBHHII", w & 0xFF, (h2 // 2) & 0xFF, 0, 0, 1, bpp,
                         len(dib), 22)
           + dib)
    with Image.open(io.BytesIO(ico)) as im:
        im = im.convert("RGBA")
        out = io.BytesIO()
        im.save(out, format="PNG", optimize=True)
        return out.getvalue()


def extract_from_exe(exe: Path) -> tuple[bytes, int, str]:
    data = exe.read_bytes()
    pe = PE(data)
    icons: dict[int, bytes] = {}
    groups: dict[int, bytes] = {}
    for path, off, size in pe.resources():
        if len(path) != 3:
            continue
        rtype, rid, _lang = path
        if rtype == RT_ICON and isinstance(rid, int):
            icons[rid] = pe.blob(off, size)
        elif rtype == RT_GROUP_ICON and isinstance(rid, int):
            groups[rid] = pe.blob(off, size)
    if not groups:
        raise ValueError("PE has no RT_GROUP_ICON resources")
    if not icons:
        raise ValueError("PE has no RT_ICON resources")

    frames = []  # (area, is_png, width, height, icon_id, bytes)
    for _, blob in sorted(groups.items()):
        reserved, typ, count = struct.unpack_from("<HHH", blob, 0)
        for i in range(count):
            b = 6 + i * 14
            w, h, _cc, _res, _planes, _bpp, nbytes, nid = struct.unpack_from(
                "<BBBBHHIH", blob, b)
            w = w or 256
            h = h or 256
            raw = icons.get(nid)
            if raw is None:
                continue
            is_png = raw[:8] == PNG_SIG
            if is_png:
                try:
                    w, h = _png_dims(raw)
                except ValueError:
                    continue
            frames.append((w * h, 1 if is_png else 0, w, h, nid, raw))
    if not frames:
        raise ValueError("no icon frames could be resolved from RT_GROUP_ICON")
    # Highest resolution wins; on ties prefer a PNG-encoded (already RGBA) frame.
    frames.sort(key=lambda t: (t[0], t[1]), reverse=True)
    area, is_png, w, h, nid, raw = frames[0]
    png = raw if is_png else _dib_to_png(raw)
    pw, ph = _png_dims(png)
    if pw != ph:
        raise ValueError(f"extracted icon is not square: {pw}x{ph}")
    desc = (f"{exe} (RT_GROUP_ICON/RT_ICON id={nid}, "
            f"{'PNG-encoded' if is_png else 'DIB->PNG'}, {pw}x{ph}, "
            f"{len(frames)} frame(s))")
    return png, pw, desc


def extract_from_steam_cache() -> tuple[bytes, int, str]:
    from PIL import Image
    dirs = sorted(STEAM_CACHE_ROOT.glob(f"{STEAM_APPID}*"))
    candidates = []
    for d in dirs:
        for f in d.rglob("*"):
            if f.suffix.lower() in (".png", ".jpg", ".jpeg", ".ico"):
                candidates.append(f)
    # Prefer png/ico named logo/icon/header, then anything, by pixel area.
    best = None
    for f in candidates:
        try:
            with Image.open(f) as im:
                w, h = im.size
        except Exception:
            continue
        is_square = (w == h)
        name_score = 1 if any(k in f.name.lower() for k in ("logo", "icon")) else 0
        score = (1 if is_square else 0, name_score, w * h)
        if best is None or score > best[0]:
            best = (score, f)
    if best is None:
        raise FileNotFoundError(f"no image found under {STEAM_CACHE_ROOT}/{STEAM_APPID}*")
    f = best[1]
    with Image.open(f) as im:
        im = im.convert("RGBA")
        w, h = im.size
        side = min(w, h)
        if w != h:
            left = (w - side) // 2
            top = (h - side) // 2
            im = im.crop((left, top, left + side, top + side))
        if im.size != (256, 256):
            im = im.resize((256, 256), Image.LANCZOS)
        out = io.BytesIO()
        im.save(out, format="PNG", optimize=True)
    png = out.getvalue()
    return png, 256, f"{f} (Steam librarycache fallback, 256x256)"


def write_outputs(png: bytes, out_dir: Path | None = None) -> list[Path]:
    from PIL import Image
    with Image.open(io.BytesIO(png)) as im:
        w, h = im.size
    if w != h:
        raise ValueError(f"icon must be square, got {w}x{h}")
    app_media = APP_MEDIA
    entry_media = out_dir / "entry_media" if out_dir else ENTRY_MEDIA
    if out_dir:
        app_media = out_dir / "app_media"
    app_media.mkdir(parents=True, exist_ok=True)
    entry_media.mkdir(parents=True, exist_ok=True)

    written: list[Path] = []
    targets = [
        app_media / "app_icon.png",
        entry_media / "app_icon.png",
        entry_media / "icon.png",
        entry_media / "foreground.png",
    ]
    for t in targets:
        t.write_bytes(png)
        written.append(t)

    # Solid black background layer for the HarmonyOS layered icon.
    bg = Image.new("RGBA", (w, h), (0, 0, 0, 255))
    buf = io.BytesIO()
    bg.save(buf, format="PNG", optimize=True)
    bg_path = entry_media / "background.png"
    bg_path.write_bytes(buf.getvalue())
    written.append(bg_path)

    layered = {
        "layered-image": {
            "background": "$media:background",
            "foreground": "$media:foreground",
        }
    }
    lp = entry_media / "layered_image.json"
    lp.write_text(json.dumps(layered, indent=2) + "\n", encoding="utf-8")
    written.append(lp)
    return written


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--exe", type=Path, default=DEFAULT_EXE,
                    help=f"Silksong executable (default: {DEFAULT_EXE})")
    ap.add_argument("--out-dir", type=Path, default=None,
                    help="write into alternate dirs instead of hap/ resources")
    args = ap.parse_args(argv)

    source = None
    errors = []
    if args.exe.is_file():
        try:
            png, size, source = extract_from_exe(args.exe)
        except Exception as e:  # noqa: BLE001
            errors.append(f"{args.exe}: {e}")
    else:
        errors.append(f"{args.exe}: not found")

    if source is None:
        try:
            png, size, source = extract_from_steam_cache()
        except Exception as e:  # noqa: BLE001
            errors.append(f"steam cache fallback: {e}")
            for msg in errors:
                print(f" !! {msg}", file=sys.stderr)
            return 1

    written = write_outputs(png, args.out_dir)
    print(f"icon source : {source}")
    print(f"dimensions  : {size}x{size} ({len(png)} bytes PNG)")
    for p in written:
        print(f"wrote       : {p}")
    if errors:
        for msg in errors:
            print(f"note        : {msg}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())

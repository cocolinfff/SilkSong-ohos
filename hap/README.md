# SilkSong-Neon M1 probe HAP

Minimal stage-mode HAP (`com.silksong.neon`) that proves the device-side chain
before any Unity payload is staged:

- one `EntryAbility` → `pages/Index`;
- one full-window `XComponent(id="silksong_surface", XComponentType.SURFACE,
  libraryname="entry")`;
- `libentry.so` (built from `entry/src/main/cpp/entry_probe.cpp`) registers
  `OH_NativeXComponent_Callback` and, for every surface event, logs the
  `OHNativeWindow*` and surface size to:
  - hilog: domain `0x3301`, tag `SilkSongM1`;
  - `/data/storage/el2/base/files/m1_probe.log` (app sandbox).

On surface creation it also scans its own native library directory (the HAP's
`libs/arm64-v8a/`) and tries to `dlopen()` every `.so` that is not
`libentry.so`, logging success/failure. With no staged libraries the app still
builds and launches normally.

## Staging Unity libraries (Workers 2/3)

Drop prebuilt `arm64-v8a` `.so` files here; `nativeLib.collectAllLibs = true`
packs them into the HAP verbatim (HarmonyOS refuses `dlopen()` of a `.so` that
did not arrive inside the signed HAP):

```text
entry/libs/arm64-v8a/
├─ libunity.so      # Android player 6000.0.61f1 IL2CPP build
├─ libmain.so
├─ libandroid.so    # shim (OHOS has no libandroid.so)
├─ liblog.so        # shim (forwards to hilog)
└─ libmediandk.so   # shim
```

Then rebuild + reinstall; the probe log reports each `dlopen`.

## Build / sign / deploy

```bash
cd /d/SilkSong-Neon
python -I scripts/build_m1_hap.py                  # unsigned HAP only
python -I scripts/build_m1_hap.py --sign           # + HoKit debug signature
python -I scripts/build_m1_hap.py --sign --install --run
python -I scripts/build_m1_hap.py --bump --sign --install --run  # reinstall
```

- hvigor 6.26.22 + DevEco Node 24 are reused from `D:\HSL\host-template`
  (copied into `hap/node_modules` once; nothing in `D:\HSL` is written).
- HoKit signing uses `D:\HSL\scripts\sign_hap_hokit.py`; the issued profile is
  cached at `build/hsl-sign/hokit-provision/com.silksong.neon.p7b` (offline
  signing afterwards). Deleting it forces a fresh AGC request
  (`--reprovision`), which needs HoKit logged in and network access.
- Profile: type `debug`, ACL `ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY`,
  bound to UDID `<YOUR_DEVICE_UDID>`.

Artifacts:

```text
entry/build/default/outputs/default/entry-default-unsigned.hap
entry/build/default/outputs/default/entry-default-unsigned-hokit-signed.hap
```

## Reading the probe result

```bash
HDC="/c/Program Files/Huawei/DevEco Studio/sdk/default/openharmony/toolchains/hdc.exe"
"$HDC" -t <DEVICE_IP>:<PORT> shell hilog | grep SilkSongM1
"$HDC" -t <DEVICE_IP>:<PORT> shell 'cat /data/storage/el2/base/files/m1_probe.log'
```

Expected first lines include `Init: XComponent id=silksong_surface
register_callback_rc=0`, `OnSurfaceCreated … window=0x… size=<w>x<h>`, and
`libs in …: (none besides libentry.so)`.

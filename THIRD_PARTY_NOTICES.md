# Third-party notices

SilkSong-Neon itself (the native shims in `native/`, the ArkTS/XComponent host in
`hap/`, and the build/staging/deploy scripts in `scripts/` and `tools/`) is
MIT-licensed — see [`LICENSE`](LICENSE). Everything below is either (a) an open-source
project this pipeline leans on, or (b) a component the end user supplies from their own
licensed copy. **Nothing in this list is redistributed in this repository.**

## What this repository does not contain

Stated first, because it is the point of the whole design (BYOF — bring your own files):

| Not included | Owner | Where the user gets it |
|---|---|---|
| Game data: art, audio, text, `Managed/*.dll`, `global-metadata.dat`, `data.apk`, 2,226 Addressables `.bundle` files | © Team Cherry | the user's own purchased Steam copy (App `1030300`, Linux Depot `1030303`) |
| `libunity.so`, `libmain.so`, Unity Editor / `il2cpp.dll` / `baselib.a` | © Unity Technologies | Unity's official distribution channels (changeset `74a0adb02c31`, `6000.0.61f1`) |
| `libil2cpp.so` | produced locally by `scripts/m2_build_il2cpp.py` from the user's own game assemblies + Unity's IL2CPP | — (`.so` files are `.gitignore`d) |
| Hornet icon (`app_icon.png`, `icon.png`, `foreground.png`, `background.png`) | © Team Cherry (artwork) | extracted by `scripts/extract_icon.py` from the user's own `Hollow Knight Silksong.exe` or Steam library cache; the extracted copies are `.gitignore`d and are **not** committed |
| Signing material: `.p12`, `.p7b`, `.cer`, keystore, provisioning profiles, device UDIDs | the user | the user's own HoKit / AGC account |
| HoKit signing tool | proprietary, by yabi-zzh | user-installed; invoked by path (`SILK_SIGN_SCRIPT`), never bundled |
| `refs/` reference checkouts (e.g. SilksongAndroid) | their respective authors | fetched by each user; `refs/` is `.gitignore`d |

The only files carrying Team Cherry imagery in this repository are the four
documentation screenshots under [`docs/assets/`](docs/assets/) (`title-menu.jpg`,
`moss-grotto-60fps.jpg`, `select-profile.jpg`, `language-select.jpg`). They are
captures of the maintainer's own licensed copy, committed solely to document that the
port actually runs, and they remain © Team Cherry; they are **not** covered by the
repository's MIT licence and may not be reused as game assets.

## Open-source components this pipeline builds on

| Component | Version / pin | Licence | How it is used |
|---|---|---|---|
| [`jakobkhansen/SilksongAndroid`](https://github.com/jakobkhansen/SilksongAndroid) | `2.5.0` (`b15d4a3`) | MIT © SilksongAndroid contributors | design reference. `scripts/m2_build_il2cpp.py` re-hosts its `tools/ondevice-il2cpp/build-il2cpp.sh` on the PC; `scripts/m2_push_assets.py` mirrors its `PlayerImage.retargetToAndroid` catalog poke; `scripts/m2_surgery.ps1` builds and drives its `tools/bundle-surgery` (`BundleSurgery.csproj`). Its sources are fetched into `refs/` (not committed) and remain under its own MIT licence |
| [`cocolinfff/HSL`](https://github.com/cocolinfff/HSL) | local `D:\HSL` checkout | MIT © 2026 HSL contributors | local tooling host: the proven hvigor `node_modules` template (`SILK_HOST_TEMPLATE`) and the HoKit signer `scripts/sign_hap_hokit.py` (`SILK_SIGN_SCRIPT`) are **read/invoked only** — nothing under `D:\HSL` is written, and no HSL code is redistributed here. Path defaults exist purely as a convenience; override them with the env vars above |
| [`AssetsTools.NET`](https://github.com/nesrak1/AssetsTools.NET) (NuGet) | `3.0.0` | MIT | pulled in at build time by `bundle-surgery` to read and rewrite the user's own Unity bundles in place; needs the `classdata.tpk` type-tree database shipped with the tool. No AssetsTools.NET binaries are committed |
| `Mono.Cecil` (NuGet) | `0.11.6` | MIT | pulled in at build time by `bundle-surgery` to rewrite the user's own `File.Replace` call sites; not committed |
| OpenHarmony NDK / DevEco Studio SDK | API 26 SDK, clang 15.0.4 (`--target=aarch64-linux-ohos`) | Huawei SDK terms; LLVM components Apache-2.0 with LLVM exception | cross-compiles every `.so` from source; build-time only, user-installed |
| `hvigor` / `@ohos/hvigor-ohos-plugin` | `6.26.22` | MIT / Apache-2.0 (Huawei) | HAP build; installed via `hap/package.json`, never committed (`node_modules/` is `.gitignore`d) |
| Node.js | 24.x | MIT | hvigor runtime, user-installed |
| .NET SDK | 8.0 | MIT | runs `il2cpp.dll` and builds `BundleSurgery`; user-installed |
| Python | 3.10+ | PSF-2.0 | all `scripts/*.py`, user-installed |
| [Pillow](https://python-pillow.org/) | 10.x | HPND | optional: `scripts/extract_icon.py` (DIB→PNG frames) and the screenshot re-encode used for `docs/assets/` |
| DepotDownloader (optional) | latest | MIT | fetching the user's own Steam Linux depot; user-installed |

## Build-time only

No component above is linked into or shipped with the HAP. The HAP this repository
builds contains only the user's locally compiled shims, the user's own `libunity.so`
(copied verbatim from Unity's Android player), and the user's own `libil2cpp.so` and
game data — none of which is committed, pushed, or distributed by this repository.
No signing certificate, private key, provisioning profile, account password or device
identifier is part of this repository.

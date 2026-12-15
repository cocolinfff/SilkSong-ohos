# SilkSong-Neon — 鸿蒙 PC 原生 AOT 移植初期可行性评估

## 1. 本机环境摸底结果

| 组件 | 状态 | 路径 / 详情 |
| :--- | :---: | :--- |
| DevEco OpenHarmony NDK | ✅ 就绪 | `C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony`（含 `clang.exe`、`ld.lld.exe`、`llvm-readelf.exe`、`llvm-nm.exe` 与 `aarch64-linux-ohos` sysroot） |
| `hdc` 调试工具 | ✅ 就绪 | `.../openharmony/toolchains/hdc.exe`（当前未连接设备） |
| .NET / Python / Git | ✅ 就绪 | `dotnet`、`python`、`git` 均可用 |
| 本机 Steam 游戏本体 | ✅ 就绪 | `D:\SteamLibrary\steamapps\common\Hollow Knight Silksong`（Windows Depot `1030301`，Unity `6000.0.61f1`，Mono 后端，9.19 GB） |
| 参考仓库 `SilksongAndroid` | ✅ 已拉取 | `D:\SilkSong-Neon\refs\SilksongAndroid` |
| Unity `6000.0.61f1` Android Player | ✅ 已提取并校验 | MD5 `0bf2ccdd763b2099183c20d6ee3f6023` 一致；已提取 `libunity.so` (25.68 MB)、`libmain.so`、`baselib.a` |
| M0 符号差集分析 | ✅ **通过（高度可行）** | 见 `docs/SYMBOL_GAP_REPORT.md`：总外部符号 428，鸿蒙原生直接命中 310 (72.4%)，仅缺 118 个（其中 67 个为视频解码可先 stub、15 个为传感器可 stub、bionic 仅 13 个） |
| Steam Linux Depot (`1030303`) | ⏳ 待拉取 | 自带原生 Vulkan SPIR-V Shader，避免 DXBC 转换 |

---

## 2. 源码级拆解 `SilksongAndroid` 后的关键利好发现

1. **无需安装完整 Unity Editor（~10 GB）**：
   `SilksongAndroid` 直接按 changeset (`74a0adb02c31`) 从 Unity CDN 流式拉取：
   - `UnitySetup-Android-Support-for-Editor-6000.0.61f1.pkg`（~644 MiB，仅取其中的 `arm64-v8a` `libunity.so`、`libmain.so`、`baselib.a`）；
   - `Unity-6000.0.61f1.tar.xz` 前 ~640 MiB（仅取 `il2cpp.dll` + `libil2cpp` 运行时源码 + `unityaot-linux` BCL）。
2. **`libil2cpp.so` 可探索直编纯血鸿蒙原生（重要架构减负）**：
   `tools/ondevice-il2cpp/build-il2cpp.sh` 明确展示了 `libil2cpp.so` 是由 IL2CPP 生成的 C++ 源码 + `libil2cpp/` 源码现场用 `clang` 编译链接的。
   这意味着：**整个游戏的 C# 逻辑（`libil2cpp.so`，100% AOT）有望直接用 DevEco 的 `--target=aarch64-linux-ohos` 编译为原生 musl `.so`**，需要做 bionic→musl / Android NDK Shim 的闭源二进制**仅剩 `libunity.so` 这一个文件**。
3. **绕开 HSL ELF 加载器与 CFI 坑**：
   由于 IL2CPP 全量 AOT 无 JIT，用 `patchelf --replace-needed` 将 `libunity.so` 的 Android 依赖重定向到鸿蒙 Shim 后，全部 `.so` 可直接打包进 HAP 的 `libs/arm64-v8a/` 走系统原生 `dlopen`，无需申请匿名可执行内存，也不会触发 `ld-musl` 的 OHAudio CFI shadow 崩溃。

---

## 3. 可实施性验证路线（3 个里程碑，逐步止损）

- **M0（符号摸底，当前阻塞在拉取 644 MiB pkg）**：
  拉取 `UnitySetup-Android-Support-for-Editor-6000.0.61f1.pkg` → 提取 `libunity.so` → 运行 `scripts/analyze_unity_symbols.py`，拿到 `libunity.so` 与鸿蒙 NDK 的**精确缺失符号表**（评估 Shim 工作量是否在可控范围内）。
- **M1（空壳黑屏/清屏验证）**：
  基于 M0 符号表编写最小 Shim（`libvulkan` → `vkCreateSurfaceOHOS`、`libandroid` 最小桩、`bionic` 差异符号），在鸿蒙 PC 真机上 `dlopen("libunity.so")` 成功并拉起 Vulkan 清屏帧。
- **M2（真实游戏 AOT 跑通）**：
  拉取 Steam Linux Depot (`1030303`) → 复用 `SilksongAndroid` 的 `bundle-surgery` 与 IL2CPP 管线编出《丝之歌》`libil2cpp.so` + 手术后资源 → 接入键鼠/手柄输入与 `OHAudio` 音频。

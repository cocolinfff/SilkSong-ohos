<div align="center">

# SilkSong-ohos

**《空洞骑士：丝之歌》（Hollow Knight: Silksong）HarmonyOS PC 原生 AOT 移植**

[![GitHub Release](https://img.shields.io/github/v/release/cocolinfff/SilkSong-ohos?style=flat-square&label=Releases)](https://github.com/cocolinfff/SilkSong-ohos/releases/latest)
[![HarmonyOS PC](https://img.shields.io/badge/HarmonyOS%20PC-ARM64%20%7C%20API%2026-0A59F7?style=flat-square)]()
[![Native AOT](https://img.shields.io/badge/IL2CPP-100%25%20AOT%20%7C%20-O2-2EA043?style=flat-square)]()
[![Vulkan](https://img.shields.io/badge/Vulkan-Native%20vkCreateSurfaceOHOS-ED3F3F?style=flat-square)]()
[![Audio](https://img.shields.io/badge/Audio-OHAudio%20(Native)-8957E5?style=flat-square)]()
[![License: MIT](https://img.shields.io/badge/License-MIT-2EA043?style=flat-square)](LICENSE)

**零模拟器 · 零串流 · 100% 原生 ARM64**：无 JIT / 无 ELF 装载器，全部原生编译并打包为
单 HAP（`com.silksong.ohos`，「空洞骑士：丝之歌 / Hollow Knight: Silksong」），
直接调用系统 Vulkan 与 `OHAudio`，在 **HUAWEI MateBook Pro S**（HarmonyOS 7.0.0.130 / API 26）上实机游玩稳定 **60.00 fps** 运行。

[项目概览](#项目概览) · [实机画面](#实机画面) · [如何快速玩到游戏](#如何快速玩到游戏quick-start) · [实机验证](#实机验证) · [架构](#架构总览) · [快速开始](#快速开始) · [完整构建流水线](#完整可复现构建流水线) · [渲染缩放与操作](#渲染缩放与操作速查) · [开发者文档](#开发者文档) · [合法边界](#发布自检与合法边界)

</div>

---

## 项目概览

SilkSong-Neon 将 Unity 6000.0.61f1 的《丝之歌》PC 版完整移植到 HarmonyOS PC，
核心思路是**用官方 OpenHarmony NDK 直接编译 IL2CPP 生成的 C++ 源码**，只对 Android
版 `libunity.so` 做最小依赖面 Shim，从而把整条运行链路留在 HarmonyOS 原生
`dlopen` + musl 体系内：

- **100% 原生 ARM64 IL2CPP AOT**：1,578 个编译单元（967 个生成 `.cpp`、203 个生成
  `.c`、363 个 `libil2cpp` 运行时 + GC/zlib/brotli/compat）使用 DevEco OpenHarmony
  clang 15.0.4（`--target=aarch64-linux-ohos`）以 `-O2` 编译链接为 `libil2cpp.so`，
  零 JIT、零可执行匿名内存、`DT_NEEDED` 仅 `libbionic_shim.so` + `libc.so`。
- **100% 原生 Vulkan**：保留官方 Android ARM64 `libunity.so`（未修改），通过
  `libvulkan.so` 拦截器把 `vkCreateAndroidSurfaceKHR` 转换为
  `VK_OHOS_surface` / `vkCreateSurfaceOHOS`；资源来自 Steam Linux Depot，本身自带
  Vulkan SPIR-V 着色器，无需 DXBC 转换。
- **原生音频**：`libaaudio.so` Shim 将 FMOD 的 27 个 AAudio 入口转译到 HarmonyOS
  `OHAudio`（`libohaudio.so`），实测 24000 Hz / 2ch / FAST 延迟模式正常出声。
- **原生输入桥**：`libentry.so` 接收 XComponent 键盘/鼠标/手柄事件，经
  `libfake_jni.so` 注入伪 `android.view.KeyEvent` / `MotionEvent`，按完整
  OHOS → Android keycode 表送给 Unity InputSystem。
- **原生过场动画（M4）**：`libmediandk.so` Shim 将 Unity 的 MediaCodec / VP8 请求接入
  HarmonyOS 原生 `AVCodec`，1080p 片头过场动画 2,389 帧完整播放。
- **设置持久化与存档互通（M4）**：`PlayerPrefs` 写入应用沙盒持久化（重启后保留语言、
  音量等设置，免重选语言）；Steam 存档零转换双向互通。
- **官方图标与包名**：`com.silksong.ohos`，label 为「Hollow Knight: Silksong」/「空洞骑士：丝之歌」，
  应用图标由 `scripts/extract_icon.py` 从用户正版 Steam EXE 提取 256×256 原版 Hornet 图标
  （提取产物不入库，已由 `.gitignore` 排除）。

| 项目 | 数值 / 状态 |
| :--- | :--- |
| 目标设备 | HUAWEI MateBook Pro S（`MOR-M1`），HarmonyOS `7.0.0.130`，API 26，`arm64-v8a`（10 大核 + 4 小核） |
| 包名 / Ability | `com.silksong.ohos` / `EntryAbility`（`versionName 0.3.0-m3`） |
| Unity 版本 | `6000.0.61f1`（IL2CPP 后端，Android ARM64 Player） |
| `libunity.so` | 26,926,696 B，原版 Android Player 直接 `dlopen(RTLD_NOW)` |
| `libil2cpp.so` | 351,991,080 B（`-O2`，1,578 TU，241 个 `il2cpp_*` 动态导出） |
| `global-metadata.dat` | 35,908,720 B（version 31，与 `-O2` 构建字节一致） |
| Shim 符号覆盖 | `libbionic_shim` 14 + `liblog` 4 + `libandroid` 33 + `libmediandk` 67 = **118 / 118**；`libaaudio.so` 导出 69（FMOD 所需 27 / 27） |
| 资源布局 | `data.apk` 67,878,546 B（29 个 STORED 条目）+ 2,226 个 Vulkan bundle（9.74 GB） |
| 帧率（0.5× 渲染缩放） | 实机 Moss Grotto 稳态 **60.00 fps**（min 59.70 / max 60.20，16.67 ms / 帧，连续 80,641 帧零掉帧） |
| 渲染分辨率 | 2090×1324 窗口 → 0.5× 缓冲 1040×656，由系统合成器上采样铺满 |
| 过场动画（M4） | 原生 AVCodec VP8 解码，1080p 2,389 帧完整播放 |
| 设置持久化（M4） | `PlayerPrefs` 持久化（免重选语言，重启后保留选项） |
| 存档互通（M4） | Steam 存档零转换互通（`scripts/sync_save.py` 双向同步） |

---

## 实机画面

以下为 **HUAWEI MateBook Pro S（MOR-M1，HarmonyOS 7.0.0.130 / API 26）** 真机整屏捕获，
均可看到 HarmonyOS PC 桌面、任务栏与应用窗口标题「空洞骑士：丝之歌」。原始日志与未压缩
捕获位于本地 `build/`（构建产物，不入库），以下 8 张已收录在
[`docs/assets/`](docs/assets/)。

<table width="100%">
  <tr>
    <td align="center" valign="top" width="50%">
      <img src="docs/assets/title-menu.jpg" alt="MateBook Pro S 实机：Silksong 标题主菜单（START GAME / OPTIONS / ACHIEVEMENTS / EXTRAS / QUIT GAME）" width="100%" />
      <br />
      <sub><b>标题 / 主菜单</b>（HarmonyOS PC 桌面 + Hornet 图标，0.5× 缩放，60 fps）</sub>
    </td>
    <td align="center" valign="top" width="50%">
      <img src="docs/assets/moss-grotto-60fps.jpg" alt="MateBook Pro S 实机：苔藓洞窟实机游玩，Hornet 纵身跃起，稳态 60.00 fps" width="100%" />
      <br />
      <sub><b>苔藓洞窟实机游玩</b>（Hornet 纵身跃起，0.5× 缩放，稳态 <b>60.00 fps</b>）</sub>
    </td>
  </tr>
  <tr>
    <td align="center" valign="top" width="50%">
      <img src="docs/assets/select-profile.jpg" alt="MateBook Pro S 实机：Select Profile 存档选择界面" width="100%" />
      <br />
      <sub><b>Select Profile</b>（4 个存档槽，键盘方向键 + Enter 导航）</sub>
    </td>
    <td align="center" valign="top" width="50%">
      <img src="docs/assets/language-select.jpg" alt="MateBook Pro S 实机：语言选择界面（English / 简体中文 / 繁體中文 / 日本語 等）" width="100%" />
      <br />
      <sub><b>语言选择</b>（English / 简体中文 / 繁體中文 / 日本語 等 11 种语言）</sub>
    </td>
  </tr>
  <tr>
    <td align="center" valign="top" width="50%">
      <img src="docs/assets/save-slots-zh.jpg" alt="MateBook Pro S 实机：简体中文存档选择（零转换导入 Steam 100% 进度存档）" width="100%" />
      <br />
      <sub><b>简体中文 · 选择存档</b>（零转换直接导入 PC Steam 100% 进度存档）</sub>
    </td>
    <td align="center" valign="top" width="50%">
      <img src="docs/assets/flea-festival-60fps.jpg" alt="MateBook Pro S 实机：100% 进度跳蚤节实机画面，稳态 60.00 fps" width="100%" />
      <br />
      <sub><b>100% 进度 · 跳蚤节实机</b>（读档直入，稳态 <b>60.00 fps</b>，设置自动持久化）</sub>
    </td>
  </tr>
  <tr>
    <td align="center" valign="top" width="50%">
      <img src="docs/assets/intro-cutscene.jpg" alt="MateBook Pro S 实机：鸿蒙原生 AVCodec 解码 1080p 片头过场动画" width="100%" />
      <br />
      <sub><b>原生 AVCodec 过场动画</b>（鸿蒙原生 VP8 1080p 解码，2,389 帧完整播放）</sub>
    </td>
    <td align="center" valign="top" width="50%">
      <img src="docs/assets/bench-bind.jpg" alt="MateBook Pro S 实机：苔藓洞窟长椅，交互提示 A Bind" width="100%" />
      <br />
      <sub><b>苔藓洞窟 · 长椅</b>（交互提示 <code>A Bind</code>，输入桥直通 Unity InputSystem）</sub>
    </td>
  </tr>
</table>

> 上述截图摄于维护者本人购买的正版副本，仅用于展示移植实际运行效果，画面版权归
> Team Cherry 所有，**不属于本仓库 MIT 协议授权的代码资产**，请勿当作游戏素材复用。

---

## 如何快速玩到游戏（Quick Start）

### 方案 A：极简 3 步开玩（推荐 · 直接使用 Release 预编译包）

> **免装 DevEco Studio、免下载 Unity、免 6 分钟 C++ 编译！**
> 只需要：**正版 Steam《Hollow Knight: Silksong》** + 一台已开启无线调试的 HarmonyOS PC + Windows 电脑（需 .NET 8 SDK 与 Python 3.10+）+ **[HoKit](https://github.com/yabi-zzh/HoKit)** 自签名工具。

#### 1. 下载 Release 并签名安装 HAP
从 [Releases (`v0.1.0`)](https://github.com/cocolinfff/SilkSong-ohos/releases/latest) 下载两个文件：
- **`silksong-ohos-v0.1.0-unsigned.hap`**（~198 MB，含原版图标、60fps Vulkan 引擎、`-O2` AOT、OHAudio、AVCodec 过场解码、持久化设置）
- **`data.apk`**（~65 MB，含元数据与重定向配置，**不是安卓安装包，无需安装**）

用 **[HoKit](https://github.com/yabi-zzh/HoKit)** 对 `silksong-ohos-v0.1.0-unsigned.hap` 完成个人调试签名并安装到你的鸿蒙 PC（桌面上会出现原版大黄蜂图标「空洞骑士：丝之歌」）。

#### 2. 拉取正版 Steam Linux 资源并执行 Vulkan 手术
在 Steam 客户端按 `Win+R` 输入 `steam://open/console` 打开控制台，下载 Linux Depot（自带原生 Vulkan Shader）：

```text
download_depot 1030300 1030303
```

克隆本仓库后，执行资源手术（仅需 ~2 分钟，不修改 Steam 原目录）并将 `data.apk` 与手术后的 2,226 个 Vulkan Bundle 推入鸿蒙 PC 沙盒：

```powershell
# 1) 对正版 Linux Depot 做 Vulkan Shader 手术
powershell -ExecutionPolicy Bypass -File scripts\m2_surgery.ps1 -DepotDir "C:\Program Files (x86)\Steam\steamapps\content\app_1030300\depot_1030303"

# 2) 指定你的鸿蒙 PC 无线调试 IP:端口，推送 data.apk 与游戏资源
$env:OHOS_DEVICE = "<DEVICE_IP>:<PORT>"
hdc -t $env:OHOS_DEVICE file send -b com.silksong.ohos path\to\data.apk data/storage/el2/base/files/silksong/data.apk
python -I scripts\m2_push_assets.py push --bundle com.silksong.ohos
```

#### 3. 点击桌面图标 60fps 开玩（可选：一键导入你的 Steam 存档）
直接在鸿蒙 PC 桌面点击 **「空洞骑士：丝之歌」** 图标即可原生 60fps 开玩！
如需无缝继承你的 PC Steam 存档（零格式转换）或调整渲染倍率：

```powershell
# 查看本机 Steam 存档并一键导入鸿蒙 PC
python -I scripts\sync_save.py list
python -I scripts\sync_save.py import <SteamID> --with-restore-points

# 动态调节渲染倍率（默认 0.5 稳态 60fps，支持 0.25 ~ 1.0）
python -I scripts\deploy_all.py --set-scale 0.5
```

---

### 方案 B：从零完整自编译（开发者 / 进阶）

> 如果希望 100% 自己从源码编译全部 Shim、`libil2cpp.so` 与 HAP，需额外安装 DevEco Studio（API 26 SDK）并按以下 5 步执行：

### Step 1：准备正版资源（Steam Linux Depot + 原版图标）

在 Steam 客户端按 `Win+R` 输入 `steam://open/console` 打开控制台，执行：

```text
download_depot 1030300 1030303
```

下载完成后，把 Depot 目录（默认为 `Steam\steamapps\content\depot_1030303`）复制/移动到
`D:\SilkSong-Neon\depot\1030303`，然后从本机正版 EXE 提取原版 Hornet 图标：

```bash
python -I scripts/extract_icon.py
```

### Step 2：拉取 Unity `6000.0.61f1` 构建组件（无需安装 Unity Editor）

```powershell
# Android ARM64 Player：libunity.so / libmain.so / baselib.a（MD5 校验）
powershell -ExecutionPolicy Bypass -File scripts\fetch_unity_android.ps1

# 从 Linux Editor 归档流式提取 il2cpp/ 与 unityaot-linux/（3 个 SHA-256 固定校验）
# 需先把 Unity-6000.0.61f1.tar.xz 放到仓库根目录（或用 -Archive 指定路径）
powershell -ExecutionPolicy Bypass -File scripts\m2_extract_il2cpp.ps1

# 下载 Unity.InputSystem 1.14.2 源码包并解压到 staging 源码目录
curl.exe -fL -o cache\com.unity.inputsystem-1.14.2.tgz "https://packages.unity.com/com.unity.inputsystem/-/com.unity.inputsystem-1.14.2.tgz"
mkdir build\m2-staging\inputsystem\src
tar -xzf cache\com.unity.inputsystem-1.14.2.tgz -C build\m2-staging\inputsystem\src --strip-components=1
```

### Step 3：一键资源手术 + 编译原生 AOT `libil2cpp.so`

```powershell
# 3.1 复制 Depot 到 staging 并把 bundle/着色器/catalog 重定向为 HarmonyOS Vulkan + Android 平台
powershell -ExecutionPolicy Bypass -File scripts\m2_surgery.ps1 `
  -DepotRoot D:\SilkSong-Neon\depot\1030303 `
  -StagingRoot D:\SilkSong-Neon\build\m2-staging -BuildTool

# 3.2 用 1.14.2 源码重编带 Android 手柄后端的 Unity.InputSystem.dll
powershell -ExecutionPolicy Bypass -File scripts\m2_build_inputsystem.ps1

# 3.3 IL2CPP 转 C++ 并用 OpenHarmony NDK 以 -O2 编译链接原生 libil2cpp.so（约 5.5 分钟 / 16 核）
python -I scripts/m2_build_il2cpp.py --opt=-O2
```

### Step 4：一键打包、HoKit 签名、安装与推送资产

确认 HarmonyOS PC 已开启无线调试，在「设置 → 开发者选项 → 无线调试」查看当前 `IP:端口`，
然后设置环境变量并运行统一部署入口：

```powershell
$env:OHOS_DEVICE = "<你的鸿蒙PC无线调试IP:端口>"
python -I scripts/deploy_all.py --all --sign --install --run
```

> Git Bash 下等价于 `export OHOS_DEVICE="<你的鸿蒙PC无线调试IP:端口>"`；也可以随时用
> `--device IP:PORT` 临时覆盖。首次部署若提示缺少 `data.apk`，再执行一次
> `python -I scripts/m2_push_assets.py build-apk --push` 即可（会生成 29 个条目的轻量
> `data.apk` 并经应用的调试数据通道推送到设备沙箱）。
>
> HoKit 首次为 `com.silksong.ohos` 申请 debug profile 需要登录并联网；之后 profile 会缓存，
> 可离线签名。

### Step 5（可选）：导入你的 Steam 进度存档 & 调整画质倍率

```bash
# 查看本机 Steam 存档槽位列表（可省略 --device，改用已设置的 OHOS_DEVICE）
python -I scripts/sync_save.py list

# 把指定 Steam 账号的存档零转换导入鸿蒙 PC（含 Restore Points，导入前自动备份设备存档）
python -I scripts/sync_save.py import <SteamID> --with-restore-points

# 调整渲染缩放倍率（0.25–1.0，默认 0.5× 稳态 60fps，重启应用后生效）
python -I scripts/deploy_all.py --set-scale 0.5
```

| 缩放 | 2090×1324 窗口 → 渲染缓冲 | 体验 |
| :---: | :---: | :--- |
| `1.0` | 1280×720（上限） | 最清晰，GPU 压力最大 |
| `0.5`（默认） | 1040×656 | 实测稳态 **60.00 fps**，画质与流畅度最佳平衡 |
| `0.25` | 528×336 | 最低负载、最省电 |

完成！桌面与开始菜单出现的「空洞骑士：丝之歌 / Hollow Knight: Silksong」图标即为已安装的原生应用。
更细的环境要求与分步调试命令见下一节 [快速开始](#快速开始) 与
[完整可复现构建流水线](#完整可复现构建流水线)。

---

## 实机验证

以下为 MateBook Pro S 真机实测结论（原始日志位于本地 `build/m3-playtest/`，属于
构建产物，不入库）：

已验证链路清单（详见 [docs/](docs/README.md)）：

- ✅ 应用安装、启动，XComponent Surface 创建（`libentry.so` 回调）
- ✅ `libunity.so` 无修改 `dlopen`，Vulkan 实例与 `vkCreateSurfaceOHOS` 表面创建、首帧渲染
- ✅ `libil2cpp.so` 原生 AOT 加载，托管代码执行，进入语言选择 → 主菜单 → 游戏画面
- ✅ `libaaudio.so` → `OHAudio` 音频流打开（24 kHz / 2ch / FAST）并回调输出 PCM
- ✅ 键鼠/手柄输入桥接通（注入 `KeyEvent` / `MotionEvent`，主菜单可键盘导航）
- ✅ 0.5× 渲染缩放（`render_scale.txt`）实机游玩稳态 **60.00 fps**（16.67 ms / 帧，连续 11+ 分钟零崩溃）
- ✅ 2,226 个 Addressables bundle 与轻量 `data.apk` 推送至应用沙箱并校验大小

---

## 架构总览

```text
┌─────────────────────────── HAP: com.silksong.ohos (单包) ───────────────────────────┐
│                                                                                      │
│   ArkUI EntryAbility → XComponent(id="silksong_surface", SURFACE, lib="entry")       │
│                                    │                                                 │
│                                    ▼                                                 │
│   libentry.so  (hap/entry/src/main/cpp/entry_probe.cpp)                              │
│     · OH_NativeXComponent 回调：Surface / Key / Mouse / Focus / Axis                 │
│     · 渲染线程 + 帧心跳线程、帧率探针、hilog 与沙箱日志                              │
│     · 构造 JavaVM/JNIEnv 交给 libfake_jni，按顺序 dlopen 引擎与游戏库               │
│                                    │                                                 │
│         ┌──────────────────────────┴──────────────────────────┐                      │
│         ▼                                                     ▼                      │
│   libfake_jni.so  (伪 JNI + 输入对象模型)              libvulkan.so (Shim)           │
│     · 完整 JNIEnv 表、ClassLoader.findLibrary         · 拦截 vkGetInstanceProcAddr   │
│     · KeyEvent / MotionEvent / InputDevice            · vkCreateAndroidSurfaceKHR    │
│                                                    → vkCreateSurfaceOHOS          │
│         │                                                     │                      │
│         ▼  (dlopen 依赖闭包)                                  │                      │
│   libbionic_shim.so   libandroid.so   liblog.so   libmediandk.so   libaaudio.so       │
│     · bionic/libc 差异  · ANativeWindow/  · HiLog   · 安全桩 67 符号  · AAudio→        │
│       (__errno 等)        Looper/Vsync  桥接                           OHAudio          │
│                                    │                                                 │
│                                    ▼                                                 │
│   libunity.so  (Unity 6000.0.61f1 Android ARM64, 26.9 MB, 原样保留)                  │
│        │  ClassLoader.findLibrary("il2cpp") → dlopen                                 │
│        ▼                                                                             │
│   libil2cpp.so (100% 原生 AOT, -O2, 1,578 TU, ~352 MB, NEEDED: bionic_shim + libc)   │
│                                                                                      │
└──────────────────────────────────────┬───────────────────────────────────────────────┘
                                       │ 读取应用沙箱（hdc file send -b com.silksong.ohos）
                                       ▼
   /data/storage/el2/base/files/silksong/          （hdc shell 视角: /data/app/el2/100/base/...）
   ├── data.apk                67.9 MB  轻量 Player 镜像（global-metadata.dat、Managed、首包资源）
   ├── aa/StandaloneLinux64/   2,226 个 *.bundle（9.74 GB，已重定向为 Vulkan + Android 平台）
   ├── render_scale.txt        0.25–1.0，默认 0.5（渲染缓冲缩放）
   └── m1_probe.log            探针日志
```

关键设计取舍：

- **不申请可执行匿名内存**：全部 `.so` 作为 HAP 内 `libs/arm64-v8a/` 普通 ELF 走系统
  `dlopen`，绕开 HarmonyOS 对 `mprotect(RW→X)` 的内核策略与 CFI shadow 问题。
- **由系统链接器完成依赖解析**：`libandroid.so` 重链时显式 `NEEDED` `libbionic_shim.so`
  与 `libfake_jni.so`，让 `libunity.so` 的传递依赖闭包能找到 `__errno`、`__sF` 等 bionic 符号。
- **Linux Depot 直接复用**：Linux 版资源自带 Vulkan SPIR-V 着色器，`bundle-surgery`
  只需做平台标记与着色器切片重定向，无需从 Windows DXBC 转换。

---

## 快速开始

### 1. 环境要求

| 组件 | 要求 |
| :--- | :--- |
| 操作系统 | Windows 11（脚本以 PowerShell 7 / Python 3.10+ / Git Bash 运行） |
| DevEco Studio | 已安装 API 26 OpenHarmony SDK（`native/llvm` clang 15.0.4 + `toolchains/hdc.exe`） |
| .NET SDK | 8.0（运行 `il2cpp.dll` 与编译 `BundleSurgery`） |
| 设备 | HarmonyOS PC（`arm64-v8a`），已开启无线调试；默认端点为 `<DEVICE_IP>:<PORT>`，可用 `--device IP:PORT` 或环境变量 `OHOS_DEVICE` 覆盖（兼容旧变量 `SILK_HDC_ENDPOINT`） |
| 正版游戏 | Steam 已购入《Hollow Knight: Silksong》（App `1030300`），并下载 **Linux Depot `1030303`** |
| 磁盘 | 构建缓存 + 资源约 20 GB；设备端需 ≥ 11 GB 可用空间 |
| 签名 | HoKit（首次为 `com.silksong.ohos` 申请 profile 需登录 + 联网；之后离线签名） |

> 脚本默认从 `D:\HSL` 复用 hvigor `node_modules` 模板与 HoKit 签名脚本（仅读取，不写入），
> 可通过 `SILK_HOST_TEMPLATE` / `SILK_SIGN_SCRIPT` 覆盖。

### 2. 一键状态检查与部署

```bash
# 检查设备连接、已装 bundle、设备端资源数量、data.apk 与渲染缩放
python -I scripts/deploy_all.py --status

# 全流程：stage 原生库 → 构建/签名/安装/启动 HAP → 增量推送 bundle
python -I scripts/deploy_all.py --all

# 或分步执行
python -I scripts/deploy_all.py --stage
python -I scripts/deploy_all.py --build --sign --install --run
python -I scripts/deploy_all.py --push-assets --jobs 4 --verify
python -I scripts/deploy_all.py --build-apk
```

`deploy_all.py` 是统一入口，封装 `stage_m1a.py`、`build_m1_hap.py`、`m2_push_assets.py`，
并额外提供 `--set-scale`、`--status` 与 `--dry-run`（只打印命令）。

---

## 完整可复现构建流水线

从零复现的完整顺序如下（所有脚本均位于 `scripts/`）。

### 步骤 0 — 工具链自检

```bash
python -I scripts/device_env.py check
```

校验 SDK / clang / hdc / Java / HoKit、自动 `hdc tconn` 并打印设备型号、系统、API 与 UDID。

### 步骤 0.5 — 从本机正版副本提取应用图标

图标图片不随仓库分发，干净克隆后需先生成一次（同时生成 `background.png` 与
`layered_image.json`；产物均已被 `.gitignore` 排除）：

```bash
python -I scripts/extract_icon.py
```

默认读取 `Hollow Knight Silksong.exe` 的 PE 图标资源，找不到时回退到 Steam
`librarycache/1030300*`；可用 `--exe PATH` 指定路径。

### 步骤 1 — 拉取 Steam Linux Depot `1030303`

在 Steam 控制台执行 `download_depot 1030300 1030303`，或使用 DepotDownloader：

```bat
DepotDownloader -app 1030300 -depot 1030303 -dir D:\SilkSong-Neon\depot\1030303
```

校验（确认是 Linux depot、文件完整、版本戳为 `6000.0.61f1`）：

```bash
python -I tools/m2_prep/check_depot.py D:\SilkSong-Neon\depot\1030303
```

### 步骤 2 — 获取 Unity `6000.0.61f1` 再分发组件

无需安装完整 Unity Editor，仅按 changeset `74a0adb02c31` 获取必要子集：

```powershell
# Android ARM64 Player（libunity.so / libmain.so / baselib.a，MD5 校验）
powershell -ExecutionPolicy Bypass -File scripts\fetch_unity_android.ps1

# 从 Linux Editor 归档流式提取 il2cpp/ 与 unityaot-linux/（3 个 SHA-256 固定校验）
powershell -ExecutionPolicy Bypass -File scripts\m2_extract_il2cpp.ps1

# 用 1.14.2 源码重编 Android 后端 Unity.InputSystem.dll（支持手柄）
powershell -ExecutionPolicy Bypass -File scripts\m2_build_inputsystem.ps1
```

### 步骤 3 — Depot 手术与资源重定向

```powershell
powershell -ExecutionPolicy Bypass -File scripts\m2_surgery.ps1 `
  -DepotRoot D:\SilkSong-Neon\depot\1030303 `
  -StagingRoot D:\SilkSong-Neon\build\m2-staging -BuildTool
```

将只读 Depot 复制到 staging，用 `bundle-surgery` 完成：图形 API 固定为 Vulkan(21)、
Unity 版本戳统一为 `6000.0.61f1`、所有 `.bundle` 着色器裁成 Vulkan 切片并重定向为
Android 平台、catalog 内容根重指向应用沙箱。

### 步骤 4 — 原生 AOT 编译 `libil2cpp.so`

```bash
python -I scripts/m2_build_il2cpp.py --opt=-O2
```

- IL→C++ 转换（约 947 `.cpp` + 197 `.c`）生成 `global-metadata.dat`；
- 使用 OpenHarmony NDK 以 `--target=aarch64-linux-ohos` 编译全部 1,578 个 TU 并链接
  `build/m2-il2cpp/out/arm64-v8a/libil2cpp.so`（`-Wl,--no-undefined`，仅依赖
  `libbionic_shim.so` + `libc.so`）；
- 支持内容哈希增量编译；改动 `--opt` 会自动清空 `obj/` 全量重编（约 5.5 分钟 / 16 核）。

### 步骤 5 — 生成并推送设备端资源

```bash
# 重建轻量 data.apk（29 个 STORED 条目）并推送
python -I scripts/m2_push_assets.py build-apk --push

# 增量推送 2,226 个 bundle（按远端文件大小跳过已存在文件）
python -I scripts/m2_push_assets.py push --jobs 4
```

### 步骤 6 — 组装 HAP 并部署

```bash
# 将 7 个自研 Shim/Host、libunity.so（原样）、libil2cpp.so（strip-debug）staging 进 HAP
python -I scripts/deploy_all.py --stage

# hvigor 构建 + HoKit 签名 + bm 安装 + 启动 EntryAbility
python -I scripts/deploy_all.py --build --sign --install --run
```

或直接 `python -I scripts/deploy_all.py --all` 串联步骤 6 与资源推送。

---

## 渲染缩放与操作速查

### 渲染缩放（`render_scale.txt`）

Unity 按 `ANativeWindow` 尺寸创建 Vulkan 交换链。`libandroid.so` 会把窗口缓冲几何
缩放到配置比例（16 像素对齐、上限 1280×720），再由 HarmonyOS 合成器上采样到完整
XComponent 表面：

```bash
# 推送缩放值（0.25–1.0，默认 0.5），重启应用后生效
python -I scripts/deploy_all.py --set-scale 0.5
```

| 缩放 | 2090×1324 窗口 → 渲染缓冲 | 说明 |
| :---: | :---: | :--- |
| `1.0` | 1280×720（上限） | 最清晰，GPU 压力最大 |
| `0.75` | 1280×720（上限） | 仍受 720p 上限约束 |
| `0.5`（默认） | 1040×656 | 实测苔藓洞窟稳态 **60.00 fps**（16.67 ms/帧），画质与流畅度最佳平衡 |
| `0.25` | 528×336 | 最低负载 |

文件位置（应用进程视角）：
`/data/storage/el2/base/files/silksong/render_scale.txt`。
数值在应用启动时读取一次，非法值回退为默认 `0.5`。

### 输入速查

输入桥把 OHOS XComponent 事件转换为 Unity InputSystem 可识别的 Android 输入对象：

| 设备 | 桥接方式 | 说明 |
| :--- | :--- | :--- |
| 键盘 | `KeyEvent`（deviceId 1），OHOS 键码 → Android `AKEYCODE_*` | 字母/数字/方向键/功能键、Shift/Ctrl/Alt 修饰与自动重复完整映射 |
| 鼠标 | `MotionEvent`（deviceId 2，`SOURCE_MOUSE`） | 左/右键对应主要/次要按键；移动产生 hover/move；滚轮走轴事件通道 |
| 手柄 | `KeyEvent`（按键）+ `MotionEvent`（摇杆/扳机，deviceId 3） | 按钮映射 `AKEYCODE_BUTTON_*`；双摇杆、十字键、LT/RT 映射为标准摇杆轴 |

游戏内操作沿用《丝之歌》PC 版默认键位（在游戏设置中可查看/调整）：常用如
`A/D` 或 `←/→` 移动、`W/S` 或 `↑/↓` 抬头/下蹲、`Space` 跳跃、`Esc` 暂停/返回，
菜单使用方向键 + `Enter`/`Space`。完整键码映射表见
[docs/M3_INPUT_DESIGN.md](docs/M3_INPUT_DESIGN.md)。

### 常用调试命令

```bash
# 实时 hilog（域 0x3301 / tag SilkSongM1 / AAudioShim）
hdc -t <DEVICE_IP>:<PORT> shell hilog | grep -E "SilkSongM1|AAudioShim"

# 读取探针日志（host 视角）
hdc -t <DEVICE_IP>:<PORT> shell "cat /data/app/el2/100/base/com.silksong.ohos/files/m1_probe.log"
```

---

## 开发者文档

| 文档 | 内容 |
| :--- | :--- |
| [docs/README.md](docs/README.md) | 文档索引、常用命令与真机路径速查 |
| [docs/FEASIBILITY.md](docs/FEASIBILITY.md) | 初期可行性评估与 M0–M2 路线 |
| [docs/SYMBOL_GAP_REPORT.md](docs/SYMBOL_GAP_REPORT.md) | `libunity.so` 符号缺口分析（428 未定义 / 118 需 Shim） |
| [docs/UNITY_BOOT_AND_VULKAN.md](docs/UNITY_BOOT_AND_VULKAN.md) | Unity Android Player 启动协议与 Vulkan 表面桥接 |
| [docs/DEVICE_AND_SIGNING.md](docs/DEVICE_AND_SIGNING.md) | 真机 hdc 链路、工具链矩阵与 HoKit 签名流程 |
| [docs/M2_PIPELINE_PLAN.md](docs/M2_PIPELINE_PLAN.md) | OHOS NDK 原生 `libil2cpp.so` 编译方案与 Depot 资源重定向 |
| [docs/M2_DEVICE_LAYOUT.md](docs/M2_DEVICE_LAYOUT.md) | 设备沙箱布局、`data.apk` 结构与 bundle 推送细则 |
| [docs/M3_INPUT_DESIGN.md](docs/M3_INPUT_DESIGN.md) | 输入桥 JNI 契约、键码表与鼠标/手柄映射 |
| [docs/M3_AUDIO_DESIGN.md](docs/M3_AUDIO_DESIGN.md) | `libaaudio.so` Shim 与 OHAudio 映射 |
| [docs/M3_PERF_ANALYSIS.md](docs/M3_PERF_ANALYSIS.md) | 性能瓶颈分析、`-O2` 重建与调度/日志/分辨率优化 |
| [LICENSE](LICENSE) | 本仓库原创代码的 MIT 许可（不含游戏与 Unity 资产） |
| [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) | 第三方组件清单、许可与「本仓库不包含什么」 |

### 仓库结构

```text
SilkSong-Neon/
├── README.md                 项目总览（本文件）
├── LICENSE                   MIT License（仅覆盖原创代码）
├── THIRD_PARTY_NOTICES.md    第三方组件与许可声明
├── .gitignore                构建产物 / 版权文件 / 签名材料排除规则
├── docs/                     设计与实测文档
│   └── assets/               真机实机截图（README 实机画面画廊）
├── hap/                      鸿蒙工程（ArkTS 页面 + entry_probe.cpp + 图标/资源）
├── native/
│   ├── host/                 fake_jni.c、input_bridge.c、vulkan_ohos_shim.c
│   └── shim/                 bionic / android / log / mediandk / aaudio shim
├── scripts/                  构建、staging、部署与设备脚本
└── tools/m2_prep/check_depot.py  Depot 完整性校验
```

---

## 发布自检与合法边界

- **BYOF（Bring Your Own Files）**：本仓库**不包含**任何 Team Cherry 游戏资产、
  美术/音频/文本资源、`Assembly-CSharp.dll`、`data.apk`、`.bundle` 或
  `global-metadata.dat`；同样**不包含** Unity 专有二进制（`libunity.so`、
  `libil2cpp.so`、`il2cpp.dll`、`baselib.a`、Unity Editor 归档等）。
- 运行时所需的全部游戏文件与 Unity 组件均由用户从**本人正版 Steam 游戏**与
  **官方 Unity 分发渠道**在本机生成/提取，且被 `.gitignore` 排除在版本库之外。
  请支持 Team Cherry 正版游戏。
- **图标不入库**：`app_icon.png` / `icon.png` / `foreground.png` / `background.png` /
  `layered_image.json` 等资源由 `scripts/extract_icon.py` 从用户本机的正版 EXE
  提取生成，即使生成也不入库；干净克隆后需先执行一次该脚本再构建 HAP。
- **无二进制 / 无签名材料 / 无密钥**：`.so`、`.hap`、`.apk`、`.pkg`、`.tar.xz`、
  `.tgz`、`.bundle`、`.p7b`、`.cer`、`.p12` 与 `hsl.env` / `*.env` 全部被
  `.gitignore` 排除；`build/`、`cache/`、`refs/`、`depot/` 也不入库。
- **截图说明**：[`docs/assets/`](docs/assets/) 下的 6 张真机截图是维护者本人在自己
  的正版副本上捕获的整屏画面，仅用于证明移植真实可运行；画面中游戏内容版权归
  Team Cherry 所有，不属于 MIT 协议授权的代码资产，不可当作游戏素材复用。
- **开源协议**：本仓库原创代码（`native/`、`hap/`、`scripts/`、`tools/`、文档与脚本）
  以 [MIT License](LICENSE) 开源；第三方组件与各自许可见
  [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
- `refs/`（如 `SilksongAndroid` 参考实现）为外部拉取的参考仓库，不随本仓库分发。
- 本项目仅用于个人学习与技术研究；与 Team Cherry、Unity Technologies、
  华为均无关联。

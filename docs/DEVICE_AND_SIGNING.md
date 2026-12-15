# DEVICE_AND_SIGNING — 鸿蒙 PC 真机链路（SilkSong-Neon）

> 实测时间：**2026-12-14**，本机（Windows 11）+ 用户的 HarmonyOS PC。
> 参考实现是同一台机器上的 `D:\HSL`（Hollow Knight: Silksong 的鸿蒙移植），
> 本文只记录**已在这台设备上验证过**的命令，以及 M1 测试 HAP 的最小可复用流程。
> HSL 的完整背景见 `D:\HSL\docs\building.md` §6/§8、`D:\HSL\docs\ohos-quirks.md`
> 与 `D:\HSL\LOCAL_NOTES.md` §1–§3（后两个含本机密钥，不入库）。

---

## 0. 结论速览

| 项 | 状态 |
|---|---|
| 设备可达 | ✅ `ping <DEVICE_IP>` 7–18 ms，0% 丢包 |
| hdc 连接 | ✅ `hdc tconn <DEVICE_IP>:<PORT>` → `Connect OK`；`shell echo` 有回显 |
| 设备身份 | MOR-M1 / HUAWEI MateBook Pro S / HarmonyOS `7.0.0.130(SP9C00E101R10P1)` / API 26 / `arm64-v8a` |
| 工具链 | ✅ DevEco API 26 SDK、clang 15.0.4、hdc 3.2.0f、hvigor 6.26.22、Node 24.14.1、JBR 25.0.2 |
| 签名材料 | ✅ HoKit keystore + debug 证书；已缓存 profile **只有** `com.sts2ohos.hsl`（有效期到 2027-11-30） |
| 新 bundle | ⚠️ 需要 HoKit 已登录 + 联网，由 `sign_hap_hokit.py` 向 AGC 申请（首次不能离线） |
| 需要用户提供 | 只在 DHCP 改地址 / 重新配对无线调试后：新的 `IP:PORT`（当前 `<DEVICE_IP>:<PORT>` 可用） |

---

## 1. 设备可达性与 hdc 现状

### 1.1 实测结果

```text
$ ping <DEVICE_IP>
  来自 <DEVICE_IP> 的回复: 字节=32 时间=18ms TTL=64
  来自 <DEVICE_IP> 的回复: 字节=32 时间=7ms  TTL=64
  丢失 = 0 (0%)

$ hdc list targets -v          # 会话开始时为空（没有 USB 设备）
$ hdc tconn <DEVICE_IP>:<PORT>
  Connect OK

$ hdc list targets -v
  10.x.x.x:<PORT>     TCP  Offline    unknown...  hdc
  10.x.x.x:10000     TCP  Offline    unknown...  hdc
  10.x.x.x:<PORT>     TCP  Offline    localhost   hdc
  10.x.x.x:5037      TCP  Offline    unknown...  hdc
  10.x.x.x:5555      TCP  Offline    unknown...  hdc
  10.x.x.x:8710      TCP  Offline    unknown...  hdc
  <DEVICE_IP>:<PORT>   TCP  Connected  localhost   hdc

$ hdc -t <DEVICE_IP>:<PORT> shell echo hstsping
  hstsping
```

设备参数：

| 参数 | 值 |
|---|---|
| `const.product.model` | `MOR-M1` |
| `const.product.name` | `HUAWEI MateBook Pro S` |
| `const.product.software.version` | `MOR-W52 7.0.0.130(SP9C00E101R10P1)` |
| `const.ohos.apiversion` | `26` |
| `const.product.cpu.abilist` | `arm64-v8a` |
| UDID（`bm get --udid`） | `<YOUR_DEVICE_UDID>` |
| `/data` 可用空间 | ≈ 353 GB |
| hdc 版本 | `Ver: 3.2.0f` |

说明：

- **没有做端口扫描。** 端口 `<PORT>` 来自 HSL 的实测记录（`D:\HSL\LOCAL_NOTES.md`
  §2.2「常用地址」与 `hsl.env` 的 `HSTS1_HDC_ENDPOINT`），不是猜的；`5555/8710`
  在本机 `list targets` 里只是历史残留的 Offline 行。
- 那 6 条 `10.x.x.x` 是 EasyTier 虚拟网地址的旧记录，**全是 Offline**，
  `device.py` 会逐条 `shell echo` 探活后跳过，不要被它们误导。
- **Git Bash 必须 `export MSYS_NO_PATHCONV=1`**，否则 `/data/local/tmp/...`
  会被 MSYS 改写成 Windows 路径。
- 无线调试地址/端口不是固定的：DHCP 可能换 IP，重新配对也可能换端口。若
  `tconn` 失败，让用户在 **设置 → 开发者选项 → 无线调试** 里看当前
  `IP:PORT` 并提供（见 §6）。

### 1.2 一键自检

```bash
cd /d/SilkSong-Neon
python -I scripts/device_env.py check
```

输出会列出全部工具路径、`hdc list targets`、自动 `tconn` 结果、UDID、设备参数
与已缓存的签名 profile。退出码：`1` = 工具缺失，`2` = 设备未连通，`0` = 全通。

---

## 2. 工具链矩阵（本机实测路径）

| 变量 | 路径 | 说明 |
|---|---|---|
| `OHOS_SDK` | `C:\Program Files\Huawei\DevEco Studio\sdk\default\openharmony` | API 26.0.1 SDK；hvigor 的 `compileSdkVersion` |
| `SYSROOT` | `…\openharmony\native\sysroot` | `aarch64-linux-ohos`；`libvulkan.so` / `libnative_window.so` / `libEGL.so` / `libz.so` 都在 |
| `CLANG` | `…\native\llvm\bin\clang.exe` | `OHOS (dev) clang version 15.0.4` |
| `CLANGXX` | `…\llvm\bin\clang++.exe` | 交叉编译 `.so` 用 `--target=aarch64-linux-ohos` |
| `READELF` | `…\llvm\bin\llvm-readelf.exe` | 查 `NEEDED` / `SONAME` |
| `NM` | `…\llvm\bin\llvm-nm.exe` | 查导出符号（M0 符号差集） |
| `STRIP` / `LLD` | `llvm-strip.exe` / `ld.lld.exe` | |
| `HDC` | `…\openharmony\toolchains\hdc.exe` | `Ver: 3.2.0f` |
| `JAVA` | `C:\Program Files\Huawei\DevEco Studio\jbr\bin\java.exe` | `OpenJDK 25.0.2`（JBR），跑 `hap-sign-tool.jar` |
| `HAP_SIGN_TOOL` | `%LOCALAPPDATA%\Programs\HoKit\resources\assets\tools\sign\libs\hap-sign-tool.jar` | HoKit 自带；SDK `toolchains\lib\hap-sign-tool.jar` 是后备 |
| Node | `C:\Program Files\Huawei\DevEco Studio\tools\node\node.exe` | **v24.14.1**；不要用系统 Node ≥ 26（hvigor 的 `fs.rmdirSync` 会炸） |
| hvigor | `@ohos/hvigor` 6.26.22 | 模板在 `D:\HSL\host-template\node_modules` |
| 签名 keystore | `%LOCALAPPDATA%\Programs\HoKit\resources\assets\tools\sign\store\ho-kit.p12` | alias `hokit`；口令在 `D:\HSL\hsl.env` 的 `HOKIT_P12_PWD` |
| 证书 | `%LOCALAPPDATA%\ho-kit\sign\certs\hokit_debug_2095032470943577536.cer` | |
| profile 缓存 | `D:\HSL\build\hokit-provision\<bundle>.p7b` | 当前只有 `com.sts2ohos.hsl.p7b` |

交叉编译最小命令（不需要 CMake 时）：

```bash
SDK="/c/Program Files/Huawei/DevEco Studio/sdk/default/openharmony"
"$SDK/native/llvm/bin/clang.exe" --target=aarch64-linux-ohos \
  --sysroot="$SDK/native/sysroot" -fPIC -shared -O2 \
  -o libshim_android.so shim_android.c -lc
```

---

## 3. 最小 M1 测试 HAP（EntryAbility + XComponent + `libs/arm64-v8a/`）

目标：一个能安装、能启动、能拿到 `OHNativeWindow*` 并 `dlopen("libunity.so")`
的空壳 HAP。**不**复用 HSL 的 300 MB 运行时，也不做 ELF 加载器。

### 3.1 模板来源

最省事的骨架是 HSL 的 **execmem-probe**（单 module、stage 模式、没有历史包袱）：

```bash
mkdir -p /d/SilkSong-Neon/m1-hap
cp -r /d/HSL/loader/execmem-probe/. /d/SilkSong-Neon/m1-hap/
# hvigor 依赖：离线复用 HSL 的 node_modules（6.26.22）
cp -r /d/HSL/host-template/node_modules /d/SilkSong-Neon/m1-hap/node_modules
cp /d/HSL/host-template/package.json /d/HSL/host-template/.npmrc /d/SilkSong-Neon/m1-hap/
cp /d/HSL/host-template/hvigor/hvigor-config.json5 /d/SilkSong-Neon/m1-hap/hvigor/
```

随后改这 6 个地方：

```text
m1-hap/
├─ AppScope/app.json5                     # bundleName / versionCode
├─ build-profile.json5                    # compile 26.0.1 / target 6.1.0(23) / compatible 6.0.0(20)
├─ local.properties                       # sdk.dir=C:/Program Files/Huawei/DevEco Studio/sdk
├─ entry/build-profile.json5              # nativeLib.collectAllLibs=true（关键）
├─ entry/src/main/module.json5            # EntryAbility + 权限
├─ entry/src/main/ets/...                 # EntryAbility.ets + pages/Index.ets（XComponent）
└─ entry/src/main/cpp/...                 # CMakeLists.txt + m1.cpp（NAPI surface 桥）
```

### 3.2 `AppScope/app.json5`

```json5
{
  "app": {
    "bundleName": "com.sts2ohos.silksong.m1",
    "vendor": "silksong-neon",
    "versionCode": 1,
    "versionName": "0.1.0-m1",
    "icon": "$media:app_icon",
    "label": "$string:app_name"
  }
}
```

> `bundleName` 决定签名 profile，见 §4.3。若想完全离线复用现有 profile，
> 把 bundle 改成 `com.sts2ohos.hsl` 且 `versionCode` 必须 **> 7000204**
> （设备上已装的 HSL 启动器是 `7000204 / 3.1.0`，降级会报 `9568263`），
> 代价是覆盖/顶替 HSL 启动器。

### 3.3 `build-profile.json5`（根）

```json5
{
  "app": {
    "signingConfigs": [],
    "products": [{
      "name": "default",
      "compileSdkVersion": "26.0.1",
      "targetSdkVersion": "6.1.0(23)",
      "compatibleSdkVersion": "6.0.0(20)",
      "runtimeOS": "HarmonyOS"
    }],
    "buildModeSet": [{ "name": "debug" }, { "name": "release" }]
  },
  "modules": [{
    "name": "entry", "srcPath": "./entry",
    "targets": [{ "name": "default", "applyToProducts": ["default"] }]
  }]
}
```

`26.0.1` 是 hvigor 的编译 SDK；`target/compatible` 用 HSL 真机验证过的
`6.1.0(23) / 6.0.0(20)`，与本机已装的 HSL HAP 一致
（`apiTargetVersion=60100023`、`apiCompatibleVersion=60000020`）。

### 3.4 `entry/build-profile.json5` — 预编译 `.so` 如何进 HAP

```json5
{
  "apiType": "stageMode",
  "buildOption": {
    "nativeLib": { "collectAllLibs": true, "debugSymbol": { "strip": true } },
    "externalNativeOptions": {
      "path": "./src/main/cpp/CMakeLists.txt",
      "arguments": "-DOHOS_STL=c++_static",
      "cppFlags": "",
      "abiFilters": ["arm64-v8a"]
    }
  },
  "targets": [{ "name": "default" }]
}
```

`collectAllLibs: true` 会把 `entry/libs/arm64-v8a/` 下的**所有** `.so`
原样打进 HAP。M1 需要放进去的文件：

```text
entry/libs/arm64-v8a/
├─ libunity.so        # D:\SilkSong-Neon\cache\android-player-6000.0.61f1\
│                     #   Variations\il2cpp\Release\Libs\arm64-v8a\libunity.so
├─ libmain.so         # 同目录（可选，M1 可先不用）
├─ libm1.so           # 本工程 CMake 构建的 NAPI 桥
├─ libandroid.so      # shim：libunity.so 的 DT_NEEDED，OHOS 没有
├─ liblog.so          # shim：同上（转发到 hilog）
└─ libmediandk.so     # shim：同上（M1 可先空实现）
```

**为什么必须打进 HAP**：OHOS 拒绝 `dlopen()` 一个不是随签名 HAP 一起到达的
`.so`（HSL `launcher/entry/src/main/cpp/CMakeLists.txt` 开头有实测注释）。
因此 M1 **不要**走“运行时下载 zip 再加载”的路线，直接把 Unity 库塞进
`libs/arm64-v8a/` 走系统原生 `dlopen`。

本机已核对 `libunity.so` 的依赖（`llvm-readelf -d`）：

```text
NEEDED  libandroid.so   ← OHOS sysroot 没有，必须 shim
NEEDED  liblog.so       ← OHOS sysroot 没有，必须 shim
NEEDED  libmediandk.so  ← OHOS sysroot 没有，必须 shim
NEEDED  libz.so         ← OHOS 有
NEEDED  libEGL.so       ← OHOS 有
NEEDED  libm.so / libdl.so / libc.so
SONAME  libunity.so
```

注意：`libunity.so` **不依赖 `libc++_shared.so`**（静态链接了 C++ 运行时），
所以不必把它塞进 `libs/`；自己写的 `libm1.so` 用
`target_link_libraries(m1 PUBLIC -static-libstdc++)`，避免工具链额外塞一份
`libc++_shared.so`（HSL 踩过的坑）。

### 3.5 `entry/src/main/module.json5`

```json5
{
  "module": {
    "name": "entry",
    "type": "entry",
    "description": "$string:module_desc",
    "mainElement": "EntryAbility",
    "deviceTypes": ["2in1", "tablet", "phone"],
    "deliveryWithInstall": true,
    "installationFree": false,
    "pages": "$profile:main_pages",
    "requestPermissions": [
      { "name": "ohos.permission.INTERNET" },
      { "name": "ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY" }
    ],
    "abilities": [{
      "name": "EntryAbility",
      "srcEntry": "./ets/entryability/EntryAbility.ets",
      "description": "$string:ability_desc",
      "icon": "$media:app_icon",
      "label": "$string:app_name",
      "startWindowIcon": "$media:app_icon",
      "startWindowBackground": "$color:start_window_background",
      "exported": true,
      "orientation": "landscape",
      "supportWindowMode": ["fullscreen", "floating"],
      "skills": [
        { "entities": ["entity.system.home"], "actions": ["action.system.home"] }
      ]
    }]
  }
}
```

`ALLOW_WRITABLE_CODE_MEMORY` 是**受限权限**，必须由 profile 的 ACL 授予（§4.4）。
M1 是纯 AOT + `dlopen`，理论上不需要可写可执行内存；但 Unity 运行时/驱动可能
调用 `mprotect`，建议**申请时先带上**——profile 的 ACL 申请后不能追加，漏了就得
删缓存重新向 AGC 申请。

### 3.6 XComponent 与 surface 桥（已验证的 API）

ArkTS 侧（与 `D:\HSL\launcher\entry\src\main\ets\pages\Game.ets:51-110` 同款）：

```ts
import m1 from 'libm1.so';

class M1Controller extends XComponentController {
  onSurfaceCreated(surfaceId: string): void {
    m1.setSurfaceId(BigInt(surfaceId));
  }
  onSurfaceChanged(surfaceId: string, rect: SurfaceRect): void {
    m1.resizeSurface(BigInt(surfaceId), rect.surfaceWidth, rect.surfaceHeight);
  }
  onSurfaceDestroyed(surfaceId: string): void {
    m1.destroySurface(BigInt(surfaceId));
  }
}

@Entry
@Component
struct Index {
  controller: XComponentController = new M1Controller();

  build() {
    Stack() {
      XComponent({
        id: 'window',
        type: XComponentType.SURFACE,
        controller: this.controller
      })
        .onLoad(() => {
          // 推迟一个宏任务：等 surface 真正 attach 再初始化 Unity
          setTimeout(() => m1.start(), 0);
        })
    }
    .width('100%')
    .height('100%')
  }
}
```

Native 侧（`D:\HSL\launcher\entry\src\main\cpp\napi_init.cpp:118-127`）：

```cpp
#include <native_window/external_window.h>   // OH_NativeWindow_CreateNativeWindowFromSurfaceId

static OHNativeWindow *g_window = nullptr;

static napi_value SetSurfaceId(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1] = { nullptr };
    napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);
    int64_t surfaceId = 0;
    bool lossless = true;
    napi_get_value_bigint_int64(env, args[0], &surfaceId, &lossless);
    OH_NativeWindow_CreateNativeWindowFromSurfaceId(surfaceId, &g_window);
    return nullptr;
}
```

`g_window` 就是后续交给 Unity（`ANativeWindow*` 语义）的 surface。
`CMakeLists.txt` 至少链接：

```cmake
target_link_libraries(m1 PUBLIC
    -static-libstdc++
    libace_napi.z.so
    libnative_window.so
    libhilog_ndk.z.so)
```

### 3.7 hvigor 构建（Git Bash）

```bash
export MSYS_NO_PATHCONV=1
export DEVECO_SDK_HOME="C:/Program Files/Huawei/DevEco Studio/sdk"
export OHOS_BASE_SDK_HOME="C:/Program Files/Huawei/DevEco Studio/sdk/default"
export PATH="/c/Program Files/Huawei/DevEco Studio/jbr/bin:$PATH"

NODE="/c/Program Files/Huawei/DevEco Studio/tools/node/node.exe"
cd /d/SilkSong-Neon/m1-hap
"$NODE" node_modules/@ohos/hvigor/bin/hvigor.js assembleHap \
  -p product=default -p buildMode=debug --no-daemon
```

产物：

```text
D:\SilkSong-Neon\m1-hap\entry\build\default\outputs\default\entry-default-unsigned.hap
```

`local.properties` 只需要一行（指向**含 `default/` 的 SDK 根**，不是
`.../default/openharmony`）：

```properties
sdk.dir=C:/Program Files/Huawei/DevEco Studio/sdk
```

### 3.8 产物自检

```bash
python - <<'PY'
import zipfile
hap = r"D:\SilkSong-Neon\m1-hap\entry\build\default\outputs\default\entry-default-unsigned.hap"
with zipfile.ZipFile(hap) as z:
    libs = [i.filename for i in z.infolist() if i.filename.startswith("libs/") and not i.is_dir()]
    print("\n".join(libs))
    import json
    mod = json.loads(z.read("module.json"))
    print(mod["app"]["bundleName"], mod["app"]["versionCode"])
PY
```

应看到 `libs/arm64-v8a/libunity.so`、`libm1.so`、三个 shim。

---

## 4. HoKit 签名

### 4.1 为什么不能直接装

SDK 自带的 OpenHarmony 社区证书在商用 HarmonyOS 设备上不被信任，安装报
`9568257 fail to verify pkcs7 file`。必须用**华为开发者调试 profile**，而
profile 与 `bundleName` **绑定**。HSL 的 `scripts/sign_hap_hokit.py` 已经
把这套流程自动化：解密本机 HoKit 的登录会话（DPAPI/safeStorage）→ 刷新
token → 向 AGC 申请 test debug profile → 用 `hap-sign-tool.jar` 签名 → 验证。

### 4.2 签名命令

```bash
export MSYS_NO_PATHCONV=1
export HOKIT_P12_PWD='<见 D:\HSL\hsl.env，勿写进仓库>'

cd /d/HSL
python -I scripts/sign_hap_hokit.py \
  --hap  D:/SilkSong-Neon/m1-hap/entry/build/default/outputs/default/entry-default-unsigned.hap \
  --bundle com.sts2ohos.silksong.m1 \
  --acl ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY \
  --connect <DEVICE_IP>:<PORT>
```

首次（没有 `--profile`）会访问 AGC，产物 profile 缓存到：

```text
D:\HSL\build\hokit-provision\com.sts2ohos.silksong.m1.p7b
```

之后可离线复用：

```bash
python -I scripts/sign_hap_hokit.py \
  --hap <unsigned.hap> \
  --bundle com.sts2ohos.silksong.m1 \
  --profile D:/HSL/build/hokit-provision/com.sts2ohos.silksong.m1.p7b
```

签名产物：`<steam>-hokit-signed.hap`（与原文件同目录）。

依赖：Python 的 `cryptography` 包（读 HoKit 会话）；HoKit 必须保持登录
（`%LOCALAPPDATA%\ho-kit\auth\user_info.json` 存在且未过期）。

### 4.3 bundle 选择（二选一）

| 方案 | 命令 | 优点 | 代价 |
|---|---|---|---|
| **A. 新 bundle**（推荐） | `--bundle com.sts2ohos.silksong.m1`，首次不带 `--profile` | 不碰 HSL，版本号自由 | 首次需 HoKit 登录 + 联网 + 约 1 次 AGC 申请 |
| **B. 复用** | `--bundle com.sts2ohos.hsl --profile D:/HSL/build/hokit-provision/com.sts2ohos.hsl.p7b` | 完全离线，profile 现成 | HAP 的 `versionCode` 必须 > **7000204**；会覆盖/顶替 HSL 启动器 |

缓存的 `com.sts2ohos.hsl.p7b` 实测：`type=debug`，有效期
`2026-11-30 → 2027-11-30`，ACL 含 `ALLOW_WRITABLE_CODE_MEMORY`。

### 4.4 ACL

受限权限 `ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY` 只能通过
profile 的 `acls.allowed-acls` 授予。`sign_hap_hokit.py --acl <perm>` 会在
申请时带上并校验；profile 已缓存后**不能追加**，要换 ACL 必须删掉对应
`.p7b` 重新申请。M1 建议先带上（见 §3.5）。

---

## 5. 安装、启动、日志

```bash
export MSYS_NO_PATHCONV=1
HDC="/c/Program Files/Huawei/DevEco Studio/sdk/default/openharmony/toolchains/hdc.exe"
T=<DEVICE_IP>:<PORT>

# 安装（HSL 实测路径：先推再 bm install；hdc install -r 也可）
"$HDC" -t $T file send /d/SilkSong-Neon/m1-hap/entry/build/default/outputs/default/entry-default-hokit-signed.hap /data/local/tmp/m1/
"$HDC" -t $T shell "bm install -r -g -p /data/local/tmp/m1/entry-default-hokit-signed.hap"
# 或：
# "$HDC" -t $T install -r <signed.hap>

# 启动
"$HDC" -t $T shell aa start -a EntryAbility -b com.sts2ohos.silksong.m1

# 日志（Unity / shim / 自己的 TAG）
"$HDC" -t $T shell hilog | grep -E "Silksong|SilkSong|Unity|M1|libunity|libm1"

# 确认已安装版本
"$HDC" -t $T shell "bm dump -n com.sts2ohos.silksong.m1" | grep -E '"(versionCode|versionName)"'

# 卸载
"$HDC" -t $T shell "bm uninstall -n com.sts2ohos.silksong.m1"
```

规则：

- **同一 bundle 的 `versionCode` 必须单调递增**，否则 `bm` 拒绝降级（`9568263`）。
  HSL 的 `_hsl_env.bump_versions()` 每次 +1，M1 手工改 `app.json5` 即可。
- `bm install -r -g` 的 `-g` 在安装时授予已声明的普通权限。
- `hdc install` 在本机 hdc 3.2.0f 上支持 `-r`（见 `hdc -h`）。

---

## 6. 还需要用户提供 / 确认的信息

1. **无线 hdc 端点**：当前 `<DEVICE_IP>:<PORT>` 已实测可用，**不需要现在提供**。
   只有以下情况才需要用户给新的 `IP:PORT`：
   - 路由器 DHCP 给 PC 换了地址；
   - 用户在「设置 → 开发者选项 → 无线调试」里重新配对（端口可能变）。
   获取方式：设备上直接看无线调试页的 `IP:PORT`，或 USB 连接后 `hdc list targets`。
2. **HoKit 登录状态**：新 bundle（方案 A）需要 HoKit 处于登录态并能访问 AGC。
   若 `sign_hap_hokit.py` 报 `user_info.json missing` / token 刷新失败，需要用户
   在 HoKit 里重新登录。
3. **bundle 命名决定**：新 bundle `com.sts2ohos.silksong.m1`，还是复用
   `com.sts2ohos.hsl`（离线但顶替 HSL）——建议新 bundle。
4. **ACL 决策**：M1 是否申请 `ALLOW_WRITABLE_CODE_MEMORY`（建议申请，见 §3.5）。
5. **网络**：首次为新 bundle 申请 profile 需要访问
   `connect-api.cloud.huawei.com` / `cn.devecostudio.huawei.com`。
6. **USB 备用**：目前 `hdc list targets` 在没有 `tconn` 时为空，说明没有
   USB 连接；如果无线调试不方便，用户可插线，届时设备会以 USB/串口 target 出现。

---

## 7. 速查

```bash
# 环境自检（工具 + 设备 + 签名）
python -I D:/SilkSong-Neon/scripts/device_env.py check

# 连接设备
export MSYS_NO_PATHCONV=1
HDC="/c/Program Files/Huawei/DevEco Studio/sdk/default/openharmony/toolchains/hdc.exe"
"$HDC" tconn <DEVICE_IP>:<PORT>

# 构建 M1 HAP
cd /d/SilkSong-Neon/m1-hap && \
"/c/Program Files/Huawei/DevEco Studio/tools/node/node.exe" \
  node_modules/@ohos/hvigor/bin/hvigor.js assembleHap \
  -p product=default -p buildMode=debug --no-daemon

# 签名（首次联网；之后加 --profile 离线）
cd /d/HSL && python -I scripts/sign_hap_hokit.py \
  --hap D:/SilkSong-Neon/m1-hap/entry/build/default/outputs/default/entry-default-unsigned.hap \
  --bundle com.sts2ohos.silksong.m1 \
  --acl ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY \
  --connect <DEVICE_IP>:<PORT>

# 安装 + 启动 + 看日志
"$HDC" -t <DEVICE_IP>:<PORT> install -r <signed.hap>
"$HDC" -t <DEVICE_IP>:<PORT> shell aa start -a EntryAbility -b com.sts2ohos.silksong.m1
"$HDC" -t <DEVICE_IP>:<PORT> shell hilog | grep -E "Silksong|Unity|M1"
```

相关文件：

- `D:\HSL\scripts\build_launcher.py` — hvigor 调用、HAP 内容校验、`--sign`
- `D:\HSL\scripts\sign_hap_hokit.py` — HoKit 会话 / profile / 签名 / 验签
- `D:\HSL\scripts\device.py` — `ensure_device()` / UDID / 探活
- `D:\HSL\launcher\entry\src\main\ets\pages\Game.ets` — XComponent 控制器
- `D:\HSL\launcher\entry\src\main\cpp\napi_init.cpp` — surface → `OHNativeWindow*`
- `D:\HSL\loader\execmem-probe` — 最小 stage 工程模板
- `D:\HSL\docs\building.md` §6/§8 — HAP 构建与签名安装原文
- `D:\HSL\docs\ohos-quirks.md` §1（`dlopen` 只认 HAP `libs/<abi>`）与 §12（`aa start` / 日志）

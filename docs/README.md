# SilkSong-Neon 开发者文档索引

本目录记录《空洞骑士：丝之歌》（Hollow Knight: Silksong）在 HarmonyOS PC（ARM64）
上的原生 AOT 移植设计、实测数据与真机链路。所有结论均以 MateBook Pro S
（`MOR-M1`，HarmonyOS `7.0.0.130`，API 26，`arm64-v8a`）实测为准。

## 文档一览

| 文档 | 一句话说明 |
| :--- | :--- |
| [FEASIBILITY.md](FEASIBILITY.md) | 初期可行性评估：本机环境摸底、`SilksongAndroid` 拆解与三阶段 M0–M2 路线。 |
| [SYMBOL_GAP_REPORT.md](SYMBOL_GAP_REPORT.md) | `libunity.so` 428 个未定义符号与 OHOS NDK 的差集（118 个缺失，按类别给出 Shim 归属）。 |
| [UNITY_BOOT_AND_VULKAN.md](UNITY_BOOT_AND_VULKAN.md) | Unity 6000.0.61f1 从 `dlopen` 到首帧 Vulkan 的启动协议、FakeJNI 应答序列与 `vkCreateAndroidSurfaceKHR → vkCreateSurfaceOHOS` 桥接。 |
| [DEVICE_AND_SIGNING.md](DEVICE_AND_SIGNING.md) | 鸿蒙 PC 真机链路实测：hdc 无线连接、工具链路径、HoKit 签名与最小 HAP 部署流程。 |
| [M2_PIPELINE_PLAN.md](M2_PIPELINE_PLAN.md) | M2 架构决策：用 OpenHarmony NDK/musl 直编 1,578 个 TU 的 `libil2cpp.so`，以及 Linux Depot `1030303` 资源重定向方案。 |
| [M2_DEVICE_LAYOUT.md](M2_DEVICE_LAYOUT.md) | 真机沙箱目录布局、`hdc file send -b` 权限规则、轻量 `data.apk` 结构与 2,226 个 Addressables bundle 推送。 |
| [M3_INPUT_DESIGN.md](M3_INPUT_DESIGN.md) | 输入桥设计：OHOS XComponent 键鼠/手柄事件 → 伪 `android.view.KeyEvent`/`MotionEvent` 的完整映射与 JNI 契约。 |
| [M3_AUDIO_DESIGN.md](M3_AUDIO_DESIGN.md) | 音频设计：`libaaudio.so` Shim 经 FMOD 的 27 个 AAudio 符号转译到 HarmonyOS `OHAudio`。 |
| [M3_PERF_ANALYSIS.md](M3_PERF_ANALYSIS.md) | M3 性能分析与优化：`-O2` 重建 `libil2cpp.so`、线程调度/日志治理与 0.5× 渲染缩放实测。 |

## 常用命令速查

```bash
# 设备 / 工具链自检
python -I scripts/device_env.py check

# 统一部署入口（状态 / 缩放 / 构建 / 推送资源）
python -I scripts/deploy_all.py --status
python -I scripts/deploy_all.py --set-scale 0.5
python -I scripts/deploy_all.py --build --sign --install --run
python -I scripts/deploy_all.py --all
```

## 真机路径速查（包名 `com.silksong.ohos`）

| 用途 | 应用进程视角 | `hdc shell` 视角 |
| :--- | :--- | :--- |
| 资源根目录 | `/data/storage/el2/base/files/silksong/` | `/data/app/el2/100/base/com.silksong.ohos/files/silksong/` |
| 渲染缩放 | `…/silksong/render_scale.txt` | 同上（host 视角） |
| Player 镜像 | `…/silksong/data.apk` | 同上 |
| Bundle 目录 | `…/silksong/aa/StandaloneLinux64/` | 同上 |
| 探针日志 | `…/m1_probe.log` | `/data/app/el2/100/base/com.silksong.ohos/files/m1_probe.log` |

## 法律与版权边界

本仓库与文档仅描述**自研 Shim / Host / 构建脚本**与**实测方法**，不包含任何
Team Cherry 游戏资产或 Unity 专有二进制。运行必须由用户自备正版 Steam 游戏
（BYOF）。

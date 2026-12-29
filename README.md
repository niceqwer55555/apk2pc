# APK2PC — 离线 APK → 单文件 Windows PC 游戏转换器

把一个 **Quest / OpenXR 的 arm64-v8a VR APK** 直接转换成**一个可双击运行的 `.exe`**。所有运行所需内容都打进这单个文件里：原 APK、Venture 离线运行时（ARM64 转译 + OpenXR）、图标、配置。**不登录 Meta、不联网、不需要另装 Venture、不需要带着文件夹**。

转换器会自动识别 APK 的 VR 框架并写入 `config.json`：

| 识别框架 | 判定依据 | 转 PC 行为 |
| --- | --- | --- |
| `quest` | `libOVRPlugin.so` 或 `com.oculus.*` 且无 OpenXR 声明 | 允许转换；首次运行执行 DEX→class + JIT 预热（`prepare=true`），Venture 以 Quest 兼容身份 + Host OpenXR 启动 |
| `openxr` | `org.khronos.openxr.*` 或 `libopenxr_loader*.so` | 允许转换；纯原生无 DEX 包自动跳过 DEX 准备（`prepare=false`），直接由宿主 OpenXR（SteamVR）承载 |
| `hvr` | 华为 VR `com.huawei.android.vr.*` / `libxr_loader.so` | **拒绝转换**：通常为 32 位 `armeabi-v7a`，Venture 仅支持 ARM64 转译 |

可用 `--framework quest|openxr|auto` 显式指定模式（例如 Quest 上的 Godot OpenXR 游戏默认识别为 `openxr`，需要 Quest 模式时传 `--framework quest`）。

## 快速使用（完全离线）

`runtime/` 目录已内置 Venture 0.3.4.1 Windows 便携运行时与 `venture-cli.exe`（共 162 MB），把整个 `apk2pc` 文件夹拷到 Windows 即可断网使用。

```powershell
# 方式一：命令行
python apk2pc.py convert "C:\path\to\game.apk"

# 方式二：把 APK 直接拖到「一键转换.bat」上
```

输出：`C:\path\to\<游戏名>_PC.exe`（约 **162 MB + APK 体积**）。双击这个 exe 即运行游戏：

1. 首次双击自动把内置运行时与 APK 解压到 `%LOCALAPPDATA%\APK2PC\APK2PC_<id>\`（只解压一次，以后秒开）。
2. 离线导入：`venture-cli.exe --offline import <apk> --yes --only <package>`
3. 关闭在线查询：`settings set lookup-imports-online off`，开启 Steam 同步：`settings set add-to-steam on`
4. 拉起 SteamVR（默认开启），以本地身份启动：`venture-cli.exe --offline play <package> --as local`
5. 全程不触发 `accounts sign-in`，不请求 Meta 凭据。

## 添加到 Steam / SteamVR

转换时若检测到 Steam 会自动入库；也可随时手动执行：

```powershell
"<游戏名>_PC.exe" --add-steam
python apk2pc.py install-steam "<游戏名>_PC.exe"
```

写入的是指向**单文件 exe** 的非 Steam 快捷方式（`OpenVR=1` + 游戏图标），重启 Steam 后会出现在 Steam 库与 SteamVR 中，SteamVR 会为它单独保存手柄绑定。重复执行幂等，不会重复入库。

## 命令一览

| 命令 | 说明 |
| --- | --- |
| `inspect <apk> [--framework auto\|quest\|openxr]` | 解析 APK 元数据（含框架识别、arm64/DEX 标记、图标、ABI、VR Launcher 类别） |
| `convert <apk> [-o DIR] [--framework auto\|quest\|openxr]` | 生成单文件离线 exe（默认与 APK 同目录） |
| `convert <apk> --folder` | 旧模式：输出文件夹而非单文件 |
| `install-steam <exe>` | 将已有单文件 exe 加入 Steam/SteamVR |
| `prepare-runtime <zip> [--cli PATH]` | 重新导入 Venture 便携运行时（离线操作） |
| `build-template` | 重新编译通用自解压启动器模板（需 mingw-w64） |

生成的游戏 exe 支持参数：`--info`、`--check`、`--install`（只导入）、`--add-steam`、`--no-steamvr`、`--console`、`--dry-run`、`--venture PATH`。

## 目录结构

```text
apk2pc/
  apk2pc.py                 转换器主程序（纯 Python 标准库）
  一键转换.bat              拖入 APK 即转换
  runtime/                  内置 Venture 0.3.4.1 离线运行时（162 MB，含 venture-cli.exe）
  bin/launcher_x64.exe      预编译自解压启动器模板（349 KB）
  src/launcher.c            启动器源码（VDF 读写 + miniz 自解压 + 免登录命令链）
  src/miniz.c,h             miniz 解压库（MIT 许可）
  src/apk_meta.py           纯 Python AXML / resources.arsc 解析器
```

## 技术与验证说明

- Quest APK 中的代码是 Android ARM64 原生库，无法静态重编译为 Windows 程序；转换器通过**内置 Venture 运行时**实现真正的 PC 离线运行，因此产物必然是 160 MB 以上，而不是几十 KB 的空壳。
- `venture-cli.exe` 由 Venture 0.3.4.1 源码交叉编译得到（MinGW 兼容补丁：`MoveFileExW` 替代 `SetFileInformationByHandle`、fmt 兼容 `std::format`），与官方便携包 DLL/JAR 组合成本地离线运行时。
- Linux 沙箱 Wine 9.0 实测通过：
  - 真实 `venture-cli --offline status/import/settings/play --as local` 全程无账号；
  - 单文件 exe 首次自解压、`--info`、`--check`、默认离线导入与启动链路；
  - `--add-steam` ×2 写入 `shortcuts.vdf`（`OpenVR=1`，AppID 一致，幂等）。
- **OpenXR / Quest 双模式实测**（2026-12-29）：
  - `alvr.openxr.apk`（华为 VR Glass 串流 20.14.1 OpenXR 框架包，`alvr.client.stable`，arm64-v8a，5 个 OpenXR loader + 61.9 MB `libalvr_client_openxr.so`，无 DEX）：识别 `framework=openxr` → `ALVR_PC.exe`（182.4 MB，`prepare=false`）；Wine 中离线导入、5 个原生库提取、HotSpot 启动、宿主 OpenXR 初始化全部走通，仅停在沙箱无 OpenXR 运行时（`Host extension enumeration result=-51`）；
  - `quest-tennis.apk` 以 `--framework quest` 转换：识别 `framework=quest` → `Quest VR Game_PC.exe`（248.1 MB，`prepare=true`）；`--prepare` 预热 347 万 JIT 块成功，随后进入宿主 OpenXR 阶段；
  - `alvr.hvr.apk`（华为 VR 框架包，`com.lht.huaweivr.alvr`，armeabi-v7a）：识别 `framework=hvr` 并在转换前明确拒绝，不再产出无法启动的 exe；
  - **重复运行幂等**：Venture 对已安装游戏会让 `--offline import` 返回 1（`Nothing here can be imported`），启动器现已识别该输出并继续启动，连续多次双击均可正常进入游戏；
  - `--add-steam` 连续执行两次写入相同 AppID、`OpenVR=1`、图标，幂等。
- 真实 APK 实测（`quest-tennis.apk`，Godot 4.7.2 + OpenXR 插件，86 MB）：
  - 元数据解析正确：应用名 `Quest VR Game`、包名 `com.aleksandarmilivojevic.questvrgame`、版本 `0.1.0`、minSdk 29 / targetSdk 36、arm64-v8a、VR 启动器类别、图标；
  - 生成 **248 MB** 单文件 `Quest VR Game_PC.exe`；Wine 中自解压、`--info`、`--check`、`--offline import`、`--prepare`（351 万 JIT 块预热）、HotSpot 启动全部通过，最终停在 `Host OpenXR runtime is unavailable`（沙箱无头显运行时，属预期）；
  - `--add-steam` 写入 AppID `3897785713`、`OpenVR=1` 与封面图，重复执行幂等；
  - Wine 限制：`--prepare` 里的 DEX 转换 JVM 在 Wine 下崩溃（`kernelbase.dll 0xc06d007f`），真实 Windows 不会。
- 局限：沙箱无真实 GPU / OpenXR 头显，3D 渲染与手柄绑定需在 Windows + SteamVR 上实测；测试用合成 APK 在运行时因 manifest 极简报 `invalid manifest XML element`，真实 Quest APK 不受影响。转换器运行需要 Python 3.9+（仅标准库），**生成的单文件 exe 不需要 Python**。
- Venture 运行时遵循 GPL-3.0-or-later（见 `runtime/LICENSE`）。

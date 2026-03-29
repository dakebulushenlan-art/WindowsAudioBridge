# Windows Audio Bridge（WAB130 虚拟 ASIO 桥接）

本仓库是 **Windows 音频桥接**（仓库名：**WindowsAudioBridge**）的起步实现：在特定工作流下，用虚拟 ASIO 端点替代 Dolby Audio Bridge 的窄场景用途。

- 向 DAW（例如 Pro Tools 播放引擎）暴露 **130 路 ASIO 输出**
- 向 Dolby Atmos Renderer 暴露 **130 路 ASIO 输入**
- 在输出与输入通道之间做 **音频转发**，不额外叠加其它功能

## 重要限制

- **Steinberg ASIO SDK**（`third_party/asio_sdk`，许可与分发需自行合规）
- **Pro Tools Studio + 第三方 ASIO**：Avid 对常见版本限制**同时约 64 路 I/O**；超出部分宿主不会 `ASIOCreateBuffers`，与驱动是否声明 130 路无关。满 130 路床到 Renderer 需 **Ultimate**（或文档中的 HD / DigiLink 等高路数方案）
- 生产级部署仍需在目标宿主版本上完成稳定性与延迟验证

当前阶段侧重：**架构说明**、核心路由与可选 **ASIO DLL**（`-DWAB_BUILD_ASIO_DRIVER=ON`）。

## 分阶段路线

1. **阶段 0 — 骨架（本仓库已具备）**
  目录结构、通道矩阵/环形缓冲核心、驱动抽象占位。
2. **阶段 1 — ASIO SDK 集成**
  接入真实 `IASIO` 实现，暴露 130 进/130 出及通道命名。
3. **阶段 2 — 回调与传输**
  稳定的缓冲切换、采样位置/时间信息、启停与复位行为。
4. **阶段 3 — 多客户端桥接**
  DAW → Renderer 工作流的可靠路由、锁策略与欠载处理。
5. **阶段 4 — 打包与部署**
  安装程序、注册、日志与兼容性测试矩阵。

## 构建（核心控制台工程）

```powershell
cmake -S . -B build -G "Visual Studio 17 2022"
cmake --build build --config Release
```

默认只构建核心库与控制台示例；加上 `-DWAB_BUILD_ASIO_DRIVER=ON` 时同时构建 `WabAsio130.dll`。

## 构建 ASIO 驱动 DLL

仓库提供首个 ASIO COM DLL 骨架目标：`wab_asio130`。

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -DWAB_BUILD_ASIO_DRIVER=ON
cmake --build build --config Release
```

预期生成：

```text
build/Release/WabAsio130.dll
```

**注册**（管理员 PowerShell / CMD）：

```powershell
regsvr32 build\Release\WabAsio130.dll
```

**注销**：

```powershell
regsvr32 /u build\Release\WabAsio130.dll
```

便捷脚本：

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\register-driver.ps1
powershell -ExecutionPolicy Bypass -File .\scripts\unregister-driver.ps1
```

### 不经过宿主、随时打开代理控制面板

构建并注册当前 `WabAsio130.dll` 后，可运行与 DLL 同目录的 **`wab130_panel.exe`**（CMake 目标 `wab130_panel`，构建后会自动复制 DLL 到其输出目录）。该程序通过导出函数 `Wab130_ShowConfigPanel` 以「仅配置」方式拉起面板：**不打开物理 ASIO 设备**，避免与正在使用声卡的 Pro Tools / Renderer 抢独占；可改路由、身份覆盖并查看跨进程宿主状态。面板内 **130 路 VU** 仅反映此次临时会话，**实时排障请在正在放音的宿主里打开 ASIO 控制面板**。

也可在快捷方式中指定：`"C:\path\to\wab130_panel.exe"`（须与已注册的 `WabAsio130.dll` 同目录或 PATH 可找到 DLL）。

## 功能自测清单（你的工作流）

1. 使用 `-DWAB_BUILD_ASIO_DRIVER=ON` 完成构建。
2. 以管理员身份注册 `WabAsio130.dll`。
3. 打开 Pro Tools，播放引擎选择 `**WAB130 ASIO Bridge**`。
4. 将会话输出路由到驱动的输出通道。
5. 打开 Dolby Atmos Renderer，输入设备选择 `**WAB130 ASIO Bridge**`。
6. 确认信号按通道号一一对应（`Out n → In n`）。

### 跨进程角色（防回环，满 130 路）

DAW 与 Dolby Atmos Renderer **各启一个进程**、都选同一虚拟驱动时，若两边都对共享内存 **读+写**，监听/渲染结果会回灌进「上传」平面，形成回环或弄脏 Object 通道。

**默认自适应（推荐）**：不设环境变量时，按**加载驱动的宿主exe 名**自动选择角色（均为不区分大小写的小写匹配）：

- **完整镜像路径**（小写匹配）含 **`pro tools`** 或 **`protools`** → **producer**（含 `Pro Tools.exe` 安装路径）
- **consumer**：路径含目录分隔的 **`\dolby\`** / **`/dolby/`**（解决仅有 `Renderer.exe`、文件名里无 dolby 的安装）；或 exe 名规则同前（`dolby`+`renderer`、`atmos`+`renderer`）；或文件名为 **`renderer.exe`**
- 其它宿主 → **bidirectional**（读+写 SHM；未映射输出指针不覆盖 SHM 中已有数据）
- 通道元数据：`channelGroup = 0`，`getChannelInfo.isActive` 对全部 130 路为真（便于在 I/O 列表里选用）
- **Producer** 写入 SHM 时，宿主未提供指针的输出通道**默认保留**共享内存原样；若需对这些通道写零，在 Producer 进程设置 **`WAB_PRODUCER_ZERO_NULL_OUT=1`**

仍可用 **`WAB_BRIDGE_ROLE`** 强制覆盖（在启动宿主**之前**生效）：

| 取值（不区分大小写） | 共享内存行为 |
| ------------------ | ------------ |
| `producer` / `upload` / `daw` | **只写** SHM；**不读** SHM |
| `consumer` / `renderer` / `dar` | **只读** SHM；**不写回** SHM |
| `auto` | 忽略其它取值逻辑，**仅按 exe 名**推断（与「未设置」相同） |
| `bidirectional` / `legacy` / `both` | **读+写** SHM |
| 未设置 | **按 exe 自适应**（见上） |

示例（仅当需要覆盖自动结果时）：

```powershell
$env:WAB_BRIDGE_ROLE = "producer"
$env:WAB_BRIDGE_ROLE = "consumer"
```

说明：

- 首帧信号会带有约 **一个 ASIO 缓冲** 的延迟（预期行为）。  
- 当前支持的采样率为 **44.1 kHz** 与 **48 kHz**。  
- 桥接路径刻意保持极简，**不做格式转换**。

## 代理（Proxy）模式

驱动支持用于 DAR 监听等的**代理路径**：

- 枚举本机已安装的 ASIO 驱动，并在后台加载**一台物理驱动**  
- 在可用时，以物理驱动的回调作为**主时钟源**  
- **默认只开一段主代理**（便于测回环：虚拟 **Out 1–16** 直送物理 **1–16**；在 DAR 里也可改跳到 111 起等）：  
  - 虚拟 **Out 1–16**（16 路，0-based 起始默认 `0`）→ 物理 ASIO 输出 **1–16**（`WAB_PROXY_MAIN_DST_START` 默认 `0`）  
  - 虚拟 **Out 127–128**（耳机）→ 默认 **0 路**（不在驱动里抢物理口；需要时用 `WAB_PROXY_HP_*` 或控制面板打开，最多 2 路）
- 跳线在 DAR 内完成，驱动不做矩阵跳线

### 控制面板（推荐）

在宿主中打开 **WAB130 ASIO Bridge** 的控制面板可：

- 用**下拉框**选择代理使用的物理 ASIO 声卡（Win32 组合框需正常「一行」高度；本 DLL 已嵌入 **ComCtl32 6.0** 清单以改善在宿主内的绘制）  
- 查看当前 **采样率** 与 **缓冲区大小（frames）**  
- 编辑**主总线 / 耳机**两段的「虚拟起始、物理起始、通道数」（0-based，与下表环境变量含义一致）  
- 点「确定」后写入注册表 `HKEY_CURRENT_USER\Software\WAB130\Proxy`：  
  - `DriverName`（`REG_SZ`）  
  - `MainVirtStart`、`MainHwDstStart`、`MainChannels`、`HpVirtStart`、`HpHwDstStart`、`HpChannels`（`REG_DWORD`）

**未在播放**时，确定后会**重新加载路由配置**、尝试立即切换物理驱动并重建代理缓冲；**正在播放**时仅写入注册表，需停止后重新加载驱动或重启宿主再生效。若设置了同名 `**WAB_PROXY_*` 环境变量**，其优先级仍高于注册表。

### 环境变量（可选，优先级高于注册表）

- `**WAB_PROXY_TARGET`**：物理 ASIO 驱动名称（子串匹配亦可）  
- 若未设置环境变量且注册表无记录，则自动选择**第一个非 WAB** 的 ASIO 驱动

示例：

```powershell
$env:WAB_PROXY_TARGET = "RME Fireface USB ASIO"
```

高级路由（可选，**索引均从 0 起算**）：


| 环境变量                       | 含义                             | 默认                                                      |
| -------------------------- | ------------------------------ | ------------------------------------------------------- |
| `WAB_PROXY_MAIN_SRC_START` | 主总线虚拟输出起始索引（0-based）           | `0`（即 Out 1 起 16 路）；Object 场景可设 `110`（Out 111）        |
| `WAB_PROXY_MAIN_DST_START` | 主总线物理输出起始索引                    | `0`（物理 Out 1）                                           |
| `WAB_PROXY_MAIN_CHANNELS`  | 主总线路数                          | `16`                                                    |
| `WAB_PROXY_HP_SRC_START`   | 耳机虚拟输出起始索引                     | `126`（即 Out 127）                                        |
| `WAB_PROXY_HP_DST_START`   | 耳机物理输出起始索引                     | `0`（物理 Out 1–2；与主代理前 two 路同目标时需改目标或关耳机代理） |
| `WAB_PROXY_HP_CHANNELS`    | 耳机路数（0 关闭）                     | `0`                                                     |


将耳机改到其它物理口（例如 17–18）的示例：

```powershell
$env:WAB_PROXY_HP_DST_START = "16"
```

## 关于 SDK 源码

- ASIO SDK 副本位于 `third_party/asio_sdk`  
- 发布或分发前请再次确认 **SDK 许可条款**  
- 当前 DLL 包含跨进程共享内存桥接与 **COM 注册导出**

## 更多文档

- [架构说明](docs/architecture.md)  
- [ASIO SDK 集成说明](src/asio/README_ASIO_SDK.md)


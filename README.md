# Windows Audio Bridge（WAB130 虚拟 ASIO 桥接）

本仓库是 **Windows 音频桥接**（仓库名：**WindowsAudioBridge**）的起步实现：在特定工作流下，用虚拟 ASIO 端点替代 Dolby Audio Bridge 的窄场景用途。

- 向 DAW（例如 Pro Tools 播放引擎）暴露 **130 路 ASIO 输出**
- 向 Dolby Atmos Renderer 暴露 **130 路 ASIO 输入**
- 在输出与输入通道之间做 **音频转发**，不额外叠加其它功能

## 重要限制

要交付**可用于生产的真实 ASIO 驱动**，本项目仍依赖以下条件（当前仓库未全部满足）：

- **Steinberg ASIO SDK**（需许可，通常需自行下载）
- **明确的 Windows 驱动策略**（纯用户态 ASIO DLL，或内核虚拟端点 + ASIO 包装等）
- 在**目标版本的 Pro Tools + Dolby Atmos Renderer** 上做兼容性验证

当前阶段侧重：**架构说明**、**可编译的核心路由引擎**，再逐步接入真实 ASIO。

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

当前构建会生成用于验证路由核心的**控制台程序**。真实 ASIO 驱动入口在接入 SDK 前有意保留为桩实现。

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

## 功能自测清单（你的工作流）

1. 使用 `-DWAB_BUILD_ASIO_DRIVER=ON` 完成构建。
2. 以管理员身份注册 `WabAsio130.dll`。
3. 打开 Pro Tools，播放引擎选择 `**WAB130 ASIO Bridge**`。
4. 将会话输出路由到驱动的输出通道。
5. 打开 Dolby Atmos Renderer，输入设备选择 `**WAB130 ASIO Bridge**`。
6. 确认信号按通道号一一对应（`Out n → In n`）。

### 跨进程角色（防回环，满 130 路）

DAW 与 Dolby Atmos Renderer **各启一个进程**、都选同一虚拟驱动时，若两边都对共享内存 **读+写**，监听/渲染结果会回灌进「上传」平面，形成回环或弄脏 Object 通道。若只希望 **DAW 单向供 130 路、Renderer 只取流并走自己的监听**，请为进程设置环境变量 **`WAB_BRIDGE_ROLE`**（在启动 DAW / DAR **之前** 生效）：

| 取值（不区分大小写） | 进程 | 共享内存行为 |
| ------------------ | ---- | ------------ |
| `producer`（或 `upload` / `daw`） | DAW（播放端） | **只写** 130 路输出到 SHM；**不读** SHM（输入走机内桥接矩阵，避免读到 Renderer） |
| `consumer`（或 `renderer` / `dar`） | Renderer | **只读** SHM 到 130 路输入；**不写回** SHM（监听仍可走下方「代理」到物理 ASIO） |
| 未设置或 `bidirectional` / `legacy` / `both` | 任意 | 与旧版相同：**读+写** SHM（单进程调试或特殊用途） |

示例（当前 PowerShell 会话先设角色再启动宿主；或写入系统/用户环境变量）：

```powershell
# Pro Tools / DAW 使用（发布 130 路到共享内存）
$env:WAB_BRIDGE_ROLE = "producer"

# Dolby Atmos Renderer 使用（从共享内存取 130 路，不把监听写回 SHM）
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
- **同时**两段代理（设备物理输出不足时按实际路数截断）：  
  - 虚拟 **Out 111–126**（16 路）→ 物理 ASIO 输出 **1–16**（0-based 目标起始默认 `0`，见 `WAB_PROXY_MAIN_DST_START`）  
  - 虚拟 **Out 127–128**（2 路耳机）→ 物理 ASIO 输出 **1–2**（0-based 目标起始默认 `0`，与其它口冲突时用 `WAB_PROXY_HP_DST_START` 改）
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
| `WAB_PROXY_MAIN_SRC_START` | 主总线虚拟输出起始索引（对应 1-based 通道号 +1） | `110`（即 Out 111）                                        |
| `WAB_PROXY_MAIN_DST_START` | 主总线物理输出起始索引                    | `0`（物理 Out 1）                                           |
| `WAB_PROXY_MAIN_CHANNELS`  | 主总线路数                          | `16`                                                    |
| `WAB_PROXY_HP_SRC_START`   | 耳机虚拟输出起始索引                     | `126`（即 Out 127）                                        |
| `WAB_PROXY_HP_DST_START`   | 耳机物理输出起始索引                     | `0`（物理 Out 1–2；与主总线 111–126 的前两路同目标，需用 DAR 调度或改此变量避免叠音） |
| `WAB_PROXY_HP_CHANNELS`    | 耳机路数                           | `2`                                                     |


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


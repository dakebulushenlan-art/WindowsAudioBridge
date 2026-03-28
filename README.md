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
3. 打开 Pro Tools，播放引擎选择 **`WAB130 ASIO Bridge`**。  
4. 将会话输出路由到驱动的输出通道。  
5. 打开 Dolby Atmos Renderer，输入设备选择 **`WAB130 ASIO Bridge`**。  
6. 确认信号按通道号一一对应（`Out n → In n`）。

说明：

- 首帧信号会带有约 **一个 ASIO 缓冲** 的延迟（预期行为）。  
- 当前支持的采样率为 **44.1 kHz** 与 **48 kHz**。  
- 桥接路径刻意保持极简，**不做格式转换**。

## 代理（Proxy）模式

驱动支持用于 DAR 监听等的**代理路径**：

- 枚举本机已安装的 ASIO 驱动，并在后台加载**一台物理驱动**  
- 在可用时，以物理驱动的回调作为**主时钟源**  
- 将虚拟驱动输出通道 **`1..12`** 转发到物理驱动输出 **`1..12`**

选择规则：

- 设置环境变量 **`WAB_PROXY_TARGET`** 为物理 ASIO 驱动名称  
- 若未设置，则自动选择**第一个非 WAB** 的 ASIO 驱动

示例：

```powershell
$env:WAB_PROXY_TARGET = "RME Fireface USB ASIO"
```

路由相关环境变量（均为可选，**从 0 起算**）：

- `WAB_PROXY_SRC_START`：虚拟输出起始通道索引（默认 `0`）  
- `WAB_PROXY_DST_START`：硬件输出起始通道索引（默认 `0`）  
- `WAB_PROXY_ROUTE_CHANNELS`：复制的通道数（默认 `12`）

将 DAR 耳机路径 127/128 映射到硬件输出 1/2 的示例：

```powershell
$env:WAB_PROXY_TARGET = "Universal Audio Volt"
$env:WAB_PROXY_SRC_START = "126"
$env:WAB_PROXY_DST_START = "0"
$env:WAB_PROXY_ROUTE_CHANNELS = "2"
```

可在宿主中打开驱动控制面板，查看检测到的驱动名称列表。

## 关于 SDK 源码

- ASIO SDK 副本位于 `third_party/asio_sdk`  
- 发布或分发前请再次确认 **SDK 许可条款**  
- 当前 DLL 包含跨进程共享内存桥接与 **COM 注册导出**

## 更多文档

- [架构说明](docs/architecture.md)  
- [ASIO SDK 集成说明](src/asio/README_ASIO_SDK.md)

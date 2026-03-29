# Windows Audio Bridge (WAB130 虚拟 ASIO 桥接)

本仓库提供了一个专为 Windows 环境设计的高性能虚拟 ASIO 桥接器（**WindowsAudioBridge**）。其核心目标是在特定工作流下，作为 macOS 上 Dolby Audio Bridge 的 Windows 替代方案。

- 向 DAW（如 Pro Tools）暴露 **130 路 ASIO 输出**。
- 向 Dolby Atmos Renderer (DAR) 暴露 **130 路 ASIO 输入**。
- 极简的音频转发：通过跨进程共享内存（Shared Memory）实现无锁路由，不包含任何多余的音频处理。

## ⚠️ 重要限制与已知问题

1. **Pro Tools 的 64 通道限制**：Avid 对 Pro Tools Studio 版本的第三方 ASIO 驱动施加了硬性的 ~64 I/O 通道限制。超出部分，宿主引擎不会调用 `ASIOCreateBuffers`，无论驱动声明了多少通道。**若要完整向 Renderer 传输 130 路（7.1.2 Bed + 118 Objects），必须使用 Pro Tools Ultimate**，或改用无此限制的 DAW（如 Cubase、Reaper）。
2. **ASIO SDK 依赖**：本项目依赖 Steinberg ASIO SDK (`third_party/asio_sdk`)。若要分发编译后的二进制文件，请务必自行确保符合 Steinberg 的许可协议。
3. **生产级验证**：当前处于起步阶段，投入高负载生产环境前需在目标宿主上完成严密的稳定性与延迟测试。

---

## 🏗 核心架构：跨进程路由与硬件代理

Dolby Atmos Renderer 强制要求输入和输出必须使用同一个 ASIO 驱动。为了防止音频回环（Loopback）并输出监听信号，WAB130 实现了基于**进程感知**的自动角色分配，以及底层的 **ASIO 硬件代理 (Proxy)**。

### 1. 跨进程角色 (防回环机制)

当 DAW 与 DAR **分别在独立进程中**加载本虚拟驱动时，驱动会根据宿主的 `exe` 名称自动推断自己的角色，避免读写冲突：

- **Producer (发送端)**：完整路径匹配 `pro tools`、`protools` 等。驱动**只写**共享内存，**不读**共享内存。未映射的输出通道默认保留原样（可通过 `WAB_PRODUCER_ZERO_NULL_OUT=1` 强制写零）。
- **Consumer (接收与代理端)**：路径匹配 `\dolby\` 或执行文件为 `renderer.exe` 等。驱动从共享内存**只读** 130 路数据供 DAR 渲染，**不写回**共享内存。
- **Bidirectional (双向)**：未能识别的宿主默认开启读写。

*(如需强制覆盖，请参考下文的* `WAB_BRIDGE_ROLE` *环境变量说明)*

### 2. 硬件代理模式 (Proxy Mode)

为了让 DAR 的监听信号（如 7.1.4）能够发声，处于 Consumer 角色的驱动会在后台动态加载**真实的物理 ASIO 驱动**：

- 物理驱动的回调将作为整个 WAB130 系统的**主时钟源 (Master Clock)**，确保零时钟漂移。
- DAR 的输出信号（如虚拟 Out 1-16）将被直接拦截，并无锁转发至物理声卡的 Out 1-16。
- 代理路由由驱动底层完成，不在 DAR 内部进行矩阵跳线。

---

## 🛠 构建与部署

本项目使用 CMake 构建，推荐使用 Visual Studio 2022。

### 1. 编译控制台工程与 DLL

默认情况下仅构建核心库与示例。加上 `-DWAB_BUILD_ASIO_DRIVER=ON` 参数以构建 ASIO COM DLL。

PowerShell

```
cmake -S . -B build -G "Visual Studio 17 2022" -DWAB_BUILD_ASIO_DRIVER=ON
cmake --build build --config Release

```

预期输出：`build/Release/WabAsio130.dll`

### 2. 注册与注销驱动

必须在**管理员权限**的 PowerShell / CMD 下运行：

PowerShell

```
# 注册驱动
regsvr32 build\Release\WabAsio130.dll
# 注销驱动
regsvr32 /u build\Release\WabAsio130.dll

```

*(或直接运行* `scripts/register-driver.ps1`*)*

---

## 🎛 控制面板与高级路由配置

### 独立控制面板 (`wab130_panel.exe`)

构建完成后，与 DLL 同目录下会生成 `wab130_panel.exe`。**强烈建议使用此面板进行配置**。 该面板通过导出函数 `Wab130_ShowConfigPanel` 以「仅配置」模式拉起，**不会抢占物理 ASIO 设备的独占权**。

功能包括：

- 通过下拉框选择作为 Proxy 目标的物理声卡。
- 配置主总线 / 耳机的通道映射。
- 监控 130 路信号活动（仅反映临时会话）。

> *注意：点击“确定”后配置将写入注册表。若音频引擎正在运行，需重启宿主或重新加载驱动方可生效。*

### 环境变量与路由映射表

除了控制面板，您也可以通过环境变量强制定义路由行为（优先级高于注册表）：

**进程身份覆盖** (`WAB_BRIDGE_ROLE`)：

- `producer` / `upload` / `daw`：强制为只写。
- `consumer` / `renderer` / `dar`：强制为只读并开启代理。
- `auto`：按 `exe` 名称自动推断（默认）。
- `bidirectional`：强制双向读写。

**硬件代理高级跳线**（索引均从 `0` 算起）： | 环境变量 | 含义 | 默认值 | | :--- | :--- | :--- | | `WAB_PROXY_TARGET` | 物理 ASIO 驱动名称 (支持子串) | 自动选择首个非 WAB 设备 | | `WAB_PROXY_MAIN_SRC_START` | 主总线：DAR 虚拟输出起始索引 | `0` (Out 1) | | `WAB_PROXY_MAIN_DST_START` | 主总线：物理声卡输出起始索引 | `0` (Out 1) | | `WAB_PROXY_MAIN_CHANNELS` | 主总线：路由通道总数 | `16` | | `WAB_PROXY_HP_SRC_START` | 耳机：虚拟输出起始索引 | `126` (Out 127) | | `WAB_PROXY_HP_DST_START` | 耳机：物理输出起始索引 | `0` (可能会与主总线冲突，需手动修改) | | `WAB_PROXY_HP_CHANNELS` | 耳机：通道总数 (设为 0 即关闭) | `0` |

---

## 🚦 功能自测清单 (推荐工作流)

1. 完成编译并以管理员身份注册 `WabAsio130.dll`。
2. 运行 `wab130_panel.exe`，选择你的物理声卡作为代理目标。
3. 打开 DAW（需支持 >64 通道），播放引擎选择 **WAB130 ASIO Bridge**，将轨道路由至虚拟输出。
4. 启动 Dolby Atmos Renderer，输入设备选择 **WAB130 ASIO Bridge**。
5. 验证 130 路通道对应关系 (`Out n -> In n`)，并确认 DAR 的监听信号已通过物理声卡正常输出。 *注：由于共享内存机制，首帧信号会有约 1 个 Buffer 的延迟。当前支持 44.1kHz 与 48kHz。*

## 🗺 开发阶段路线图

- [x] **阶段 0 — 骨架**：目录结构、通道矩阵、环形缓冲核心。
- [x] **阶段 1 — ASIO SDK 集成**：暴露 130 In/Out 及通道元数据。
- [x] **阶段 2 — 回调与传输**：稳定的 `bufferSwitch`、启停逻辑。
- [x] **阶段 3 — 多客户端桥接**：DAW/DAR 角色识别、物理 ASIO 代理路由。
- [ ] **阶段 4 — 打包与部署**：一键安装程序、自动化测试矩阵。

## 📚 更多参考文档

- [架构详细说明](https://www.google.com/search?q=docs/architecture.md)
- [ASIO SDK 集成说明](https://www.google.com/search?q=src/asio/README_ASIO_SDK.md)


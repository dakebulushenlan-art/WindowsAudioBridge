# ASIO SDK 集成说明

1. 可将 ASIO SDK 克隆到本仓库约定路径：

```powershell
git clone https://github.com/audiosdk/asio.git third_party/asio_sdk
```

2. 确认 CMake 能找到 SDK（默认路径即为 `third_party/asio_sdk`）：

```text
third_party/asio_sdk/
```

3. 构建 DLL 目标：

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -DWAB_BUILD_ASIO_DRIVER=ON
cmake --build build --config Release
```

4. 首版实现入口文件为：`src/asio/WabAsio130.cpp`。

本仓库**有意不内置** Steinberg 官方 SDK 源码；请自行遵守许可并取得合法副本。

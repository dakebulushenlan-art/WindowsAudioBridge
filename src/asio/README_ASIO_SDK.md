# ASIO SDK integration notes

1. ASIO SDK copy can be cloned with:

```powershell
git clone https://github.com/audiosdk/asio.git third_party/asio_sdk
```

2. Ensure CMake sees it (default path is already `third_party/asio_sdk`):

```text
third_party/asio_sdk/
```

3. Build DLL target with:

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -DWAB_BUILD_ASIO_DRIVER=ON
cmake --build build --config Release
```

4. The first implementation entry is `src/asio/WabAsio130.cpp`.

This repository intentionally avoids bundling Steinberg SDK code.

#include <windows.h>

using Wab130_ShowConfigPanelFn = HRESULT(WINAPI*)(HWND);

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    wchar_t path[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, path, MAX_PATH) == 0)
    {
        return 1;
    }
    wchar_t* slash = wcsrchr(path, L'\\');
    if (slash == nullptr)
    {
        slash = wcsrchr(path, L'/');
    }
    if (slash != nullptr)
    {
        slash[1] = L'\0';
    }
    else
    {
        path[0] = L'\0';
    }
    (void)wcscat_s(path, L"WabAsio130.dll");

    HMODULE mod = LoadLibraryW(path);
    if (mod == nullptr)
    {
        mod = LoadLibraryW(L"WabAsio130.dll");
    }
    if (mod == nullptr)
    {
        MessageBoxW(nullptr,
                    L"找不到 WabAsio130.dll。\n请将 wab130_panel.exe 与 DLL 放在同一目录，或把 DLL 所在目录加入 PATH。",
                    L"wab130_panel", MB_OK | MB_ICONERROR);
        return 2;
    }

    auto* fn = reinterpret_cast<Wab130_ShowConfigPanelFn>(GetProcAddress(mod, "Wab130_ShowConfigPanel"));
    if (fn == nullptr)
    {
        MessageBoxW(nullptr, L"DLL 中缺少导出符号 Wab130_ShowConfigPanel（请使用当前工程重新编译并注册）。", L"wab130_panel",
                    MB_OK | MB_ICONERROR);
        FreeLibrary(mod);
        return 3;
    }

    (void)fn(GetForegroundWindow());
    FreeLibrary(mod);
    return 0;
}

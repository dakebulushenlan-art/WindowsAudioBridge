#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "asiosys.h"
#include "rpc.h"
#include "rpcndr.h"
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <ole2.h>
#include <avrt.h>
#include <mmsystem.h>
#include <commctrl.h>
#include "asiolist.h"
#include "combase.h"
#include "iasiodrv.h"

#include "driver/AsioBridgeDriver.h"

namespace wab_asio_detail
{
constexpr long kNumInputs = 130;
constexpr long kNumOutputs = 130;
constexpr long kSharedMaxFrames = 2048;
/** 代理主总线：默认虚拟 Out 1–16（0-based 0–15）→ 物理输出自 MAIN_DST 起 16 路，便于对照回环测试；生产可改用 env/注册表改到 111 起。 */
constexpr long kProxyMainVirtStart = 0;
constexpr long kProxyMainChannels = 16;
constexpr long kDefaultProxyMainHwDst = 0;

/** 代理耳机：虚拟 Out 127–128（0-based 126–127）→ 物理输出自 HP_DST 起；默认 0 路，在 DAR 内自行跳线后可再打开。 */
constexpr long kProxyHpVirtStart = 126;
constexpr long kProxyHpChannelsMax = 2;
constexpr long kDefaultProxyHpChannels = 0;
constexpr long kDefaultProxyHpHwDst = 0;

static constexpr const char* kProxyRegSubkey = "Software\\WAB130\\Proxy";
static constexpr const char* kProxyRegValueDriver = "DriverName";
static constexpr const char* kRegMainVirt = "MainVirtStart";
static constexpr const char* kRegMainHwDst = "MainHwDstStart";
static constexpr const char* kRegMainCh = "MainChannels";
static constexpr const char* kRegHpVirt = "HpVirtStart";
static constexpr const char* kRegHpHwDst = "HpHwDstStart";
static constexpr const char* kRegHpCh = "HpChannels";
/** 0=自动检测, 1=Producer(DAW), 2=Consumer(Renderer), 3=Bidirectional */
static constexpr const char* kRegBridgeRoleOverride = "BridgeRoleOverride";

struct ProxyPanelResult
{
    bool accepted{false};
    std::string driverName;
    long mainVirtStart{kProxyMainVirtStart};
    long mainHwDstStart{kDefaultProxyMainHwDst};
    long mainChannels{kProxyMainChannels};
    long hpVirtStart{kProxyHpVirtStart};
    long hpHwDstStart{kDefaultProxyHpHwDst};
    long hpChannels{kDefaultProxyHpChannels};
    /** 0=auto, 1=Producer, 2=Consumer, 3=Bidirectional — HKCU\Software\WAB130\Proxy\BridgeRoleOverride */
    DWORD bridgeRoleOverride{0};
};

// {A2A51A2D-92B8-4B44-BB98-BE4AF124E84D}
CLSID IID_ASIO_DRIVER = {0xa2a51a2d, 0x92b8, 0x4b44, {0xbb, 0x98, 0xbe, 0x4a, 0xf1, 0x24, 0xe8, 0x4d}};

class WabAsio130;
static WabAsio130* g_activeDriver = nullptr;

struct SharedBridgeHeader
{
    uint32_t magic;
    uint32_t version;
    uint32_t channels;
    uint32_t maxFrames;
    uint32_t lastFrames;
    uint32_t reserved;
    uint64_t writeCounter;
};

class SharedBridgeMemory
{
public:
    bool open()
    {
        if (isReady())
        {
            return true;
        }
        constexpr std::size_t audioSamples =
            static_cast<std::size_t>(kNumOutputs) * static_cast<std::size_t>(kSharedMaxFrames);
        constexpr std::size_t bytes = sizeof(SharedBridgeHeader) + (audioSamples * sizeof(float));

        const char* mutexNames[] = {"Local\\WAB130_ASIO_BRIDGE_MUTEX", "WAB130_ASIO_BRIDGE_MUTEX",
                                    "Global\\WAB130_ASIO_BRIDGE_MUTEX"};
        const char* mapNames[] = {"Local\\WAB130_ASIO_BRIDGE_SHM", "WAB130_ASIO_BRIDGE_SHM", "Global\\WAB130_ASIO_BRIDGE_SHM"};

        for (int i = 0; i < 3; ++i)
        {
            m_mutex = CreateMutexA(nullptr, FALSE, mutexNames[i]);
            if (m_mutex == nullptr)
            {
                continue;
            }
            m_mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(bytes), mapNames[i]);
            if (m_mapping == nullptr)
            {
                CloseHandle(m_mutex);
                m_mutex = nullptr;
                continue;
            }
            m_view = MapViewOfFile(m_mapping, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
            if (m_view != nullptr)
            {
                break;
            }
            CloseHandle(m_mapping);
            m_mapping = nullptr;
            CloseHandle(m_mutex);
            m_mutex = nullptr;
        }

        if (m_view == nullptr)
        {
            close();
            return false;
        }

        m_header = static_cast<SharedBridgeHeader*>(m_view);
        m_audio = reinterpret_cast<float*>(m_header + 1);
        lock();
        if (m_header->magic != 0x57414231U || m_header->version != 1U)
        {
            std::memset(m_view, 0, bytes);
            m_header->magic = 0x57414231U;
            m_header->version = 1U;
            m_header->channels = static_cast<uint32_t>(kNumOutputs);
            m_header->maxFrames = static_cast<uint32_t>(kSharedMaxFrames);
        }
        unlock();
        return true;
    }

    void close()
    {
        if (m_view != nullptr)
        {
            UnmapViewOfFile(m_view);
            m_view = nullptr;
        }
        if (m_mapping != nullptr)
        {
            CloseHandle(m_mapping);
            m_mapping = nullptr;
        }
        if (m_mutex != nullptr)
        {
            CloseHandle(m_mutex);
            m_mutex = nullptr;
        }
        m_header = nullptr;
        m_audio = nullptr;
    }

    bool isReady() const { return m_header != nullptr && m_audio != nullptr && m_mutex != nullptr; }

    /** If zeroIfNoBuffer: nullptr host output clears that SHM channel; otherwise leaves prior samples. */
    void write(const std::vector<const float*>& outputs, std::size_t frames, bool zeroIfNoBuffer)
    {
        if (!isReady())
        {
            return;
        }
        const std::size_t maxFrames = static_cast<std::size_t>(kSharedMaxFrames);
        const std::size_t copyFrames = (frames < maxFrames) ? frames : maxFrames;
        lock();
        for (std::size_t ch = 0; ch < static_cast<std::size_t>(kNumOutputs); ++ch)
        {
            float* dst = m_audio + (ch * static_cast<std::size_t>(kSharedMaxFrames));
            if (outputs[ch] != nullptr)
            {
                std::memcpy(dst, outputs[ch], copyFrames * sizeof(float));
            }
            else if (zeroIfNoBuffer)
            {
                std::memset(dst, 0, copyFrames * sizeof(float));
            }
        }
        m_header->lastFrames = static_cast<uint32_t>(copyFrames);
        m_header->writeCounter++;
        unlock();
    }

    void read(std::vector<float*>& inputs, std::size_t frames)
    {
        if (!isReady())
        {
            return;
        }
        lock();
        const std::size_t available = static_cast<std::size_t>(m_header->lastFrames);
        const std::size_t copyFrames = (frames < available) ? frames : available;
        for (std::size_t ch = 0; ch < static_cast<std::size_t>(kNumInputs); ++ch)
        {
            if (inputs[ch] == nullptr)
            {
                continue;
            }
            const float* src = m_audio + (ch * static_cast<std::size_t>(kSharedMaxFrames));
            std::memcpy(inputs[ch], src, copyFrames * sizeof(float));
            if (copyFrames < frames)
            {
                std::memset(inputs[ch] + copyFrames, 0, (frames - copyFrames) * sizeof(float));
            }
        }
        unlock();
    }

private:
    void lock()
    {
        if (m_mutex != nullptr)
        {
            WaitForSingleObject(m_mutex, INFINITE);
        }
    }
    void unlock()
    {
        if (m_mutex != nullptr)
        {
            ReleaseMutex(m_mutex);
        }
    }

    HANDLE m_mutex{nullptr};
    HANDLE m_mapping{nullptr};
    void* m_view{nullptr};
    SharedBridgeHeader* m_header{nullptr};
    float* m_audio{nullptr};
};

static float clampFloat(float v)
{
    if (v > 1.0f)
    {
        return 1.0f;
    }
    if (v < -1.0f)
    {
        return -1.0f;
    }
    return v;
}

static long readEnvLong(const char* key, long fallback)
{
    const char* v = std::getenv(key);
    if (v == nullptr || *v == '\0')
    {
        return fallback;
    }
    char* end = nullptr;
    const long n = std::strtol(v, &end, 10);
    if (end == v)
    {
        return fallback;
    }
    return n;
}

static std::string toLower(std::string s)
{
    for (char& c : s)
    {
        if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return s;
}

/** Cross-process SHM semantics: avoid DAW↔Renderer loopback when both use WAB130. */
enum class WabBridgeRole
{
    /** Read + write shared audio (legacy / single-process tests). */
    Bidirectional,
    /** DAW / uplink: publish 130ch to SHM; inputs come from local bridge only, never read SHM. */
    Producer,
    /** Renderer / downlink: inputs from SHM; never write outputs back to SHM (monitor → hardware proxy only). */
    Consumer,
};

static std::wstring narrowToWideForPanel(const std::string& s);
static std::wstring utf8ToWideForPanel(const char* s);

#pragma pack(push, 8)
struct HostPresenceSlotData
{
    uint64_t tickLast;
    uint32_t pid;
    uint32_t active;
    uint8_t role;
    uint8_t _pad[3];
    char exeUtf8[56];
};
struct HostPresenceFileData
{
    uint32_t magic;
    uint32_t version;
    HostPresenceSlotData slots[8];
};
#pragma pack(pop)

class HostPresenceShm
{
public:
    static HostPresenceShm& instance()
    {
        static HostPresenceShm s;
        return s;
    }

    bool ensureOpen()
    {
        if (m_view != nullptr)
        {
            return true;
        }
        const char* mutexNames[] = {"Local\\WAB130_HOST_MUTEX", "WAB130_HOST_MUTEX", "Global\\WAB130_HOST_MUTEX"};
        const char* mapNames[] = {"Local\\WAB130_HOST_PRESENCE", "WAB130_HOST_PRESENCE", "Global\\WAB130_HOST_PRESENCE"};
        constexpr DWORD bytes = static_cast<DWORD>(sizeof(HostPresenceFileData));
        for (int i = 0; i < 3; ++i)
        {
            m_mutex = CreateMutexA(nullptr, FALSE, mutexNames[i]);
            if (m_mutex == nullptr)
            {
                continue;
            }
            m_mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, bytes, mapNames[i]);
            if (m_mapping == nullptr)
            {
                CloseHandle(m_mutex);
                m_mutex = nullptr;
                continue;
            }
            m_view = MapViewOfFile(m_mapping, FILE_MAP_ALL_ACCESS, 0, 0, bytes);
            if (m_view != nullptr)
            {
                break;
            }
            CloseHandle(m_mapping);
            m_mapping = nullptr;
            CloseHandle(m_mutex);
            m_mutex = nullptr;
        }
        if (m_view == nullptr)
        {
            return false;
        }
        WaitForSingleObject(m_mutex, INFINITE);
        auto* h = static_cast<HostPresenceFileData*>(m_view);
        if (h->magic != 0x57414248U || h->version != 1U)
        {
            std::memset(m_view, 0, sizeof(HostPresenceFileData));
            h->magic = 0x57414248U;
            h->version = 1U;
        }
        ReleaseMutex(m_mutex);
        return true;
    }

    int registerSlot(DWORD pid, WabBridgeRole role, const char* exeUtf8)
    {
        if (!ensureOpen())
        {
            return -1;
        }
        WaitForSingleObject(m_mutex, INFINITE);
        auto* h = static_cast<HostPresenceFileData*>(m_view);
        int slot = -1;
        for (int i = 0; i < 8; ++i)
        {
            if (h->slots[i].active != 0U && h->slots[i].pid == pid)
            {
                slot = i;
                break;
            }
        }
        if (slot < 0)
        {
            for (int i = 0; i < 8; ++i)
            {
                if (h->slots[i].active == 0U)
                {
                    slot = i;
                    break;
                }
            }
        }
        if (slot >= 0)
        {
            HostPresenceSlotData& s = h->slots[slot];
            s.pid = pid;
            s.active = 1U;
            s.role = static_cast<uint8_t>(role);
            std::memset(s.exeUtf8, 0, sizeof(s.exeUtf8));
            if (exeUtf8 != nullptr)
            {
                std::strncpy(s.exeUtf8, exeUtf8, sizeof(s.exeUtf8) - 1U);
            }
            s.tickLast = GetTickCount64();
        }
        ReleaseMutex(m_mutex);
        return slot;
    }

    void updateSlotRole(int slot, WabBridgeRole role)
    {
        if (!ensureOpen() || slot < 0 || slot >= 8)
        {
            return;
        }
        WaitForSingleObject(m_mutex, INFINITE);
        auto* h = static_cast<HostPresenceFileData*>(m_view);
        if (h->slots[slot].active != 0U)
        {
            h->slots[slot].role = static_cast<uint8_t>(role);
        }
        ReleaseMutex(m_mutex);
    }

    void unregisterSlot(int slot)
    {
        if (!ensureOpen() || slot < 0 || slot >= 8)
        {
            return;
        }
        WaitForSingleObject(m_mutex, INFINITE);
        auto* h = static_cast<HostPresenceFileData*>(m_view);
        std::memset(&h->slots[slot], 0, sizeof(HostPresenceSlotData));
        ReleaseMutex(m_mutex);
    }

    void pulse(int slot)
    {
        if (!ensureOpen() || slot < 0 || slot >= 8 || m_view == nullptr)
        {
            return;
        }
        auto* h = static_cast<HostPresenceFileData*>(m_view);
        if (h->slots[slot].active == 0U)
        {
            return;
        }
        (void)_InterlockedExchange64(reinterpret_cast<long long volatile*>(&h->slots[slot].tickLast),
                                     static_cast<long long>(GetTickCount64()));
    }

    static const wchar_t* roleLabelUi(WabBridgeRole r)
    {
        switch (r)
        {
        case WabBridgeRole::Producer:
            return L"Producer（发送/DAW）";
        case WabBridgeRole::Consumer:
            return L"Consumer（接收/Renderer）";
        default:
            return L"Bidirectional";
        }
    }

    std::wstring formatStatusLines(DWORD myPid, WabBridgeRole myRole, const wchar_t* myExeBase)
    {
        std::wstring out;
        const ULONGLONG now = GetTickCount64();
        if (ensureOpen())
        {
            WaitForSingleObject(m_mutex, INFINITE);
            const auto* h = static_cast<const HostPresenceFileData*>(m_view);
            for (int i = 0; i < 8; ++i)
            {
                const HostPresenceSlotData& s = h->slots[i];
                if (s.active == 0U || s.pid == 0U)
                {
                    continue;
                }
                if (now - s.tickLast > 5000ULL)
                {
                    continue;
                }
                const WabBridgeRole rr = static_cast<WabBridgeRole>(s.role);
                wchar_t line[160]{};
                const std::wstring exeW = utf8ToWideForPanel(s.exeUtf8);
                swprintf_s(line, L"PID %lu  %ls  →  %ls", static_cast<unsigned long>(s.pid), exeW.c_str(), roleLabelUi(rr));
                out += line;
                out += L"\r\n";
            }
            ReleaseMutex(m_mutex);
        }
        wchar_t me[256]{};
        swprintf_s(me, L"【本窗口】%ls  |  %ls", myExeBase != nullptr ? myExeBase : L"?", roleLabelUi(myRole));
        out += me;
        out += L"\r\n（其它进程 5s 内无心跳则不显示）";
        return out;
    }

    /** Comma-separated `exe (pid)` for live slots with this bridge role; `Idle` if none. */
    std::wstring formatActiveExeListForRole(WabBridgeRole want)
    {
        if (!ensureOpen())
        {
            return L"Idle";
        }
        WaitForSingleObject(m_mutex, INFINITE);
        const ULONGLONG now = GetTickCount64();
        std::wstring out;
        const auto* h = static_cast<const HostPresenceFileData*>(m_view);
        for (int i = 0; i < 8; ++i)
        {
            const HostPresenceSlotData& s = h->slots[i];
            if (s.active == 0U || s.pid == 0U)
            {
                continue;
            }
            if (now - s.tickLast > 5000ULL)
            {
                continue;
            }
            if (static_cast<WabBridgeRole>(s.role) != want)
            {
                continue;
            }
            const std::wstring exeW = utf8ToWideForPanel(s.exeUtf8);
            wchar_t chunk[100]{};
            swprintf_s(chunk, L"%ls (%lu)  ", exeW.c_str(), static_cast<unsigned long>(s.pid));
            out += chunk;
        }
        ReleaseMutex(m_mutex);
        while (!out.empty() && (out.back() == L' ' || out.back() == L'\t'))
        {
            out.pop_back();
        }
        if (out.empty())
        {
            return L"Idle";
        }
        return out;
    }

    void close()
    {
        if (m_view != nullptr)
        {
            UnmapViewOfFile(m_view);
            m_view = nullptr;
        }
        if (m_mapping != nullptr)
        {
            CloseHandle(m_mapping);
            m_mapping = nullptr;
        }
        if (m_mutex != nullptr)
        {
            CloseHandle(m_mutex);
            m_mutex = nullptr;
        }
    }

private:
    HostPresenceShm() = default;

    HANDLE m_mutex{nullptr};
    HANDLE m_mapping{nullptr};
    void* m_view{nullptr};
};

static bool readBridgeRoleOverrideRegistry(DWORD& out)
{
    HKEY key{};
    if (RegOpenKeyExA(HKEY_CURRENT_USER, kProxyRegSubkey, 0, KEY_READ, &key) != ERROR_SUCCESS)
    {
        return false;
    }
    DWORD t = 0;
    DWORD cb = sizeof(out);
    const LONG e =
        RegQueryValueExA(key, kRegBridgeRoleOverride, nullptr, &t, reinterpret_cast<BYTE*>(&out), &cb);
    RegCloseKey(key);
    return e == ERROR_SUCCESS && t == REG_DWORD && cb == sizeof(DWORD);
}

static void widePathToLowerAscii(std::wstring& s)
{
    for (wchar_t& c : s)
    {
        if (c < 128)
        {
            c = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(c)));
        }
    }
}

/** Explicit WAB_BRIDGE_ROLE or host image path: Pro Tools → producer; Dolby / Renderer installs → consumer. */
static WabBridgeRole detectBridgeRole()
{
    if (const char* r = std::getenv("WAB_BRIDGE_ROLE"); r != nullptr && r[0] != '\0')
    {
        const std::string s = toLower(std::string(r));
        if (s == "auto")
        {
            ; // fall through to host exe
        }
        else
        {
            if (s == "producer" || s == "upload" || s == "daw")
            {
                return WabBridgeRole::Producer;
            }
            if (s == "consumer" || s == "renderer" || s == "dar")
            {
                return WabBridgeRole::Consumer;
            }
            if (s == "bidirectional" || s == "legacy" || s == "both")
            {
                return WabBridgeRole::Bidirectional;
            }
            return WabBridgeRole::Bidirectional;
        }
    }

    DWORD bro = 0;
    if (readBridgeRoleOverrideRegistry(bro))
    {
        if (bro == 1U)
        {
            return WabBridgeRole::Producer;
        }
        if (bro == 2U)
        {
            return WabBridgeRole::Consumer;
        }
        if (bro == 3U)
        {
            return WabBridgeRole::Bidirectional;
        }
    }

    wchar_t pathW[1024]{};
    const DWORD n = GetModuleFileNameW(nullptr, pathW, static_cast<DWORD>(std::size(pathW)));
    if (n == 0 || n >= static_cast<DWORD>(std::size(pathW)))
    {
        return WabBridgeRole::Bidirectional;
    }
    std::wstring full(pathW);
    widePathToLowerAscii(full);

    const wchar_t* basePtr = pathW;
    for (wchar_t* p = pathW; *p != L'\0'; ++p)
    {
        if (*p == L'\\' || *p == L'/')
        {
            basePtr = p + 1;
        }
    }
    std::wstring exe(basePtr);
    widePathToLowerAscii(exe);

    if (full.find(L"pro tools") != std::wstring::npos || full.find(L"protools") != std::wstring::npos)
    {
        return WabBridgeRole::Producer;
    }
    /** `Renderer.exe` under `\\Dolby\\` must be consumer: bidirectional would write monitor outs into SHM. */
    if (full.find(L"\\dolby\\") != std::wstring::npos || full.find(L"/dolby/") != std::wstring::npos)
    {
        return WabBridgeRole::Consumer;
    }
    const bool hasDolby = exe.find(L"dolby") != std::wstring::npos;
    const bool hasAtmos = exe.find(L"atmos") != std::wstring::npos;
    const bool hasRenderer = exe.find(L"renderer") != std::wstring::npos;
    if ((hasDolby && hasRenderer) || (hasAtmos && hasRenderer))
    {
        return WabBridgeRole::Consumer;
    }
    if (exe == L"renderer.exe")
    {
        return WabBridgeRole::Consumer;
    }
    return WabBridgeRole::Bidirectional;
}

static bool readRegistryDriverName(std::string& out)
{
    HKEY key{};
    if (RegOpenKeyExA(HKEY_CURRENT_USER, kProxyRegSubkey, 0, KEY_READ, &key) != ERROR_SUCCESS)
    {
        return false;
    }
    char buf[256]{};
    DWORD n = sizeof(buf);
    DWORD t = 0;
    const LONG e = RegQueryValueExA(key, kProxyRegValueDriver, nullptr, &t, reinterpret_cast<BYTE*>(buf), &n);
    RegCloseKey(key);
    if (e != ERROR_SUCCESS || t != REG_SZ || n == 0)
    {
        return false;
    }
    if (n > 0 && buf[n - 1] == '\0')
    {
        --n;
    }
    out.assign(buf, n);
    return !out.empty();
}

static bool writeRegistryDriverName(const char* name)
{
    if (name == nullptr)
    {
        return false;
    }
    HKEY key{};
    if (RegCreateKeyExA(HKEY_CURRENT_USER, kProxyRegSubkey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) !=
        ERROR_SUCCESS)
    {
        return false;
    }
    const DWORD len = static_cast<DWORD>(std::strlen(name) + 1U);
    const LONG e = RegSetValueExA(key, kProxyRegValueDriver, 0, REG_SZ, reinterpret_cast<const BYTE*>(name), len);
    RegCloseKey(key);
    return e == ERROR_SUCCESS;
}

static bool readRegistryDword(const char* valueName, DWORD& out)
{
    HKEY key{};
    if (RegOpenKeyExA(HKEY_CURRENT_USER, kProxyRegSubkey, 0, KEY_READ, &key) != ERROR_SUCCESS)
    {
        return false;
    }
    DWORD t = 0;
    DWORD cb = sizeof(out);
    const LONG e = RegQueryValueExA(key, valueName, nullptr, &t, reinterpret_cast<BYTE*>(&out), &cb);
    RegCloseKey(key);
    return e == ERROR_SUCCESS && t == REG_DWORD && cb == sizeof(DWORD);
}

static long pickLong(const char* envKey, const char* regValue, long defaultVal)
{
    if (const char* ev = std::getenv(envKey); ev != nullptr && ev[0] != '\0')
    {
        char* end = nullptr;
        const long n = std::strtol(ev, &end, 10);
        if (end != ev)
        {
            return n;
        }
    }
    DWORD dw = 0;
    if (readRegistryDword(regValue, dw))
    {
        return static_cast<long>(dw);
    }
    return defaultVal;
}

static bool saveRegistryProxySettings(const ProxyPanelResult& r)
{
    HKEY key{};
    if (RegCreateKeyExA(HKEY_CURRENT_USER, kProxyRegSubkey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) !=
        ERROR_SUCCESS)
    {
        return false;
    }
    bool ok = true;
    const LONG eDriver =
        RegSetValueExA(key, kProxyRegValueDriver, 0, REG_SZ, reinterpret_cast<const BYTE*>(r.driverName.c_str()),
                       static_cast<DWORD>(r.driverName.size() + 1U));
    ok = ok && (eDriver == ERROR_SUCCESS);

    auto putDw = [&](const char* name, long v) {
        DWORD d = static_cast<DWORD>(v);
        return RegSetValueExA(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&d), sizeof(d)) == ERROR_SUCCESS;
    };
    ok = ok && putDw(kRegMainVirt, r.mainVirtStart);
    ok = ok && putDw(kRegMainHwDst, r.mainHwDstStart);
    ok = ok && putDw(kRegMainCh, r.mainChannels);
    ok = ok && putDw(kRegHpVirt, r.hpVirtStart);
    ok = ok && putDw(kRegHpHwDst, r.hpHwDstStart);
    ok = ok && putDw(kRegHpCh, r.hpChannels);
    ok = ok && putDw(kRegBridgeRoleOverride, static_cast<long>(r.bridgeRoleOverride));
    RegCloseKey(key);
    return ok;
}

class WabAsio130 final : public IASIO, public CUnknown
{
public:
    WabAsio130(LPUNKNOWN pUnk, HRESULT* phr)
        : CUnknown("WABASIO130", pUnk, phr)
    {
        std::strcpy(m_errorMessage, "No error");
        m_asioTime.timeInfo.speed = 1.0;
        m_asioTime.timeCode.speed = 1.0;
    }

    ~WabAsio130() override
    {
        stop();
        disposeBuffers();
        closeHardwareDriver();
        m_shared.close();
    }

    DECLARE_IUNKNOWN

    static CUnknown* CreateInstance(LPUNKNOWN pUnk, HRESULT* phr) { return static_cast<CUnknown*>(new WabAsio130(pUnk, phr)); }

    HRESULT STDMETHODCALLTYPE NonDelegatingQueryInterface(REFIID riid, void** ppvObject) override
    {
        if (riid == IID_ASIO_DRIVER)
        {
            return GetInterface(this, ppvObject);
        }
        return CUnknown::NonDelegatingQueryInterface(riid, ppvObject);
    }

    ASIOBool init(void* sysHandle) override
    {
        (void)sysHandle;
        loadProxyRoutingConfig();
        m_sharedEnabled = m_shared.open();
        m_bridgeRole = detectBridgeRole();
        const bool panelOnly = [] {
            const char* e = std::getenv("WAB_PANEL_ONLY");
            return e != nullptr && e[0] != '\0' && e[0] != '0';
        }();
        m_initPanelOnly = panelOnly;
        if (!panelOnly)
        {
            openHardwareDriver();
        }
        else
        {
            std::snprintf(m_errorMessage, sizeof(m_errorMessage), "Panel-only: physical ASIO not opened");
        }
        m_active = true;
        registerHostPresence();
        return ASIOTrue;
    }

    void getDriverName(char* name) override { std::strcpy(name, "WAB130 ASIO Bridge"); }
    long getDriverVersion() override { return 0x00020000; }
    void getErrorMessage(char* string) override { std::strcpy(string, m_errorMessage); }

    ASIOError start() override
    {
        if (!m_active || m_callbacks == nullptr || m_started)
        {
            return ASE_NotPresent;
        }

        if (!m_bridge.initialize(static_cast<std::size_t>(m_sampleRate), static_cast<std::size_t>(m_blockFrames)) || !m_bridge.start())
        {
            std::strcpy(m_errorMessage, "Bridge start failed");
            return ASE_HWMalfunction;
        }

        m_started = true;
        g_activeDriver = this;

        if (m_proxyReady && m_hwDriver != nullptr)
        {
            const ASIOError err = m_hwDriver->start();
            if (err != ASE_OK)
            {
                std::strcpy(m_errorMessage, "Physical ASIO start failed");
                m_started = false;
                g_activeDriver = nullptr;
                m_bridge.stop();
                return err;
            }
            m_proxyRunning = true;
            return ASE_OK;
        }

        // Fallback internal clock.
        m_shouldRun.store(true);
        m_audioThread = std::thread(&WabAsio130::runAudioLoop, this);
        std::strcpy(m_errorMessage, "No physical proxy, internal clock mode");
        return ASE_OK;
    }

    ASIOError stop() override
    {
        m_shouldRun.store(false);
        if (m_audioThread.joinable())
        {
            m_audioThread.join();
        }

        if (m_proxyRunning && m_hwDriver != nullptr)
        {
            m_hwDriver->stop();
        }
        m_proxyRunning = false;
        m_started = false;
        g_activeDriver = nullptr;
        m_bridge.stop();
        return ASE_OK;
    }

    ASIOError getChannels(long* numInputChannels, long* numOutputChannels) override
    {
        *numInputChannels = kNumInputs;
        *numOutputChannels = kNumOutputs;
        return ASE_OK;
    }

    ASIOError getLatencies(long* inputLatency, long* outputLatency) override
    {
        *inputLatency = m_inputLatency;
        *outputLatency = m_outputLatency;
        return ASE_OK;
    }

    ASIOError getBufferSize(long* minSize, long* maxSize, long* preferredSize, long* granularity) override
    {
        if (m_hwDriver != nullptr)
        {
            return m_hwDriver->getBufferSize(minSize, maxSize, preferredSize, granularity);
        }
        *minSize = 64;
        *maxSize = 2048;
        *preferredSize = m_blockFrames;
        *granularity = -1;
        return ASE_OK;
    }

    ASIOError canSampleRate(ASIOSampleRate sampleRate) override
    {
        if (m_hwDriver != nullptr)
        {
            return m_hwDriver->canSampleRate(sampleRate);
        }
        return (sampleRate == 44100.0 || sampleRate == 48000.0) ? ASE_OK : ASE_NoClock;
    }

    ASIOError getSampleRate(ASIOSampleRate* sampleRate) override
    {
        if (m_hwDriver != nullptr)
        {
            return m_hwDriver->getSampleRate(sampleRate);
        }
        *sampleRate = m_sampleRate;
        return ASE_OK;
    }

    ASIOError setSampleRate(ASIOSampleRate sampleRate) override
    {
        if (canSampleRate(sampleRate) != ASE_OK)
        {
            return ASE_NoClock;
        }
        m_sampleRate = sampleRate;
        if (m_hwDriver != nullptr)
        {
            m_hwDriver->setSampleRate(sampleRate);
        }
        if (m_callbacks && m_callbacks->sampleRateDidChange)
        {
            m_callbacks->sampleRateDidChange(sampleRate);
        }
        return ASE_OK;
    }

    ASIOError getClockSources(ASIOClockSource* clocks, long* numSources) override
    {
        if (clocks == nullptr || numSources == nullptr || *numSources <= 0)
        {
            return ASE_InvalidParameter;
        }
        clocks[0].index = 0;
        clocks[0].associatedChannel = -1;
        clocks[0].associatedGroup = -1;
        clocks[0].isCurrentSource = ASIOTrue;
        std::strcpy(clocks[0].name, m_proxyReady ? "ProxyHardwareClock" : "InternalClock");
        *numSources = 1;
        return ASE_OK;
    }

    ASIOError setClockSource(long reference) override { return (reference == 0) ? ASE_OK : ASE_NotPresent; }

    ASIOError getSamplePosition(ASIOSamples* sPos, ASIOTimeStamp* tStamp) override
    {
        if (sPos == nullptr || tStamp == nullptr)
        {
            return ASE_InvalidParameter;
        }
        const double currentPosition = m_samplePosition.load();
        constexpr double kTwoRaisedTo32 = 4294967296.0;
        sPos->hi = static_cast<unsigned long>(currentPosition / kTwoRaisedTo32);
        sPos->lo = static_cast<unsigned long>(currentPosition - (static_cast<double>(sPos->hi) * kTwoRaisedTo32));
        *tStamp = m_systemTime;
        return ASE_OK;
    }

    ASIOError getChannelInfo(ASIOChannelInfo* info) override
    {
        if (info == nullptr || info->channel < 0)
        {
            return ASE_InvalidParameter;
        }
        if (info->isInput && info->channel >= kNumInputs)
        {
            return ASE_InvalidParameter;
        }
        if (!info->isInput && info->channel >= kNumOutputs)
        {
            return ASE_InvalidParameter;
        }
        info->type = ASIOSTFloat32LSB;
        info->channelGroup = 0;
        info->isActive = ASIOTrue;
        std::snprintf(info->name, sizeof(info->name), "%s %ld", info->isInput ? "In" : "Out", info->channel + 1);
        return ASE_OK;
    }

    ASIOError createBuffers(ASIOBufferInfo* bufferInfos, long numChannels, long bufferSize, ASIOCallbacks* callbacks) override
    {
        if (bufferInfos == nullptr || callbacks == nullptr || bufferSize <= 0)
        {
            return ASE_InvalidParameter;
        }
        disposeBuffers();

        m_callbacks = callbacks;
        m_blockFrames = bufferSize;
        m_inputLatency = bufferSize;
        m_outputLatency = bufferSize * 2;

        for (long i = 0; i < numChannels; ++i)
        {
            ASIOBufferInfo& info = bufferInfos[i];
            if (info.isInput)
            {
                if (info.channelNum < 0 || info.channelNum >= kNumInputs || m_activeInputs >= kNumInputs)
                {
                    return ASE_InvalidParameter;
                }
                m_inMap[static_cast<std::size_t>(m_activeInputs)] = info.channelNum;
                auto buf = std::make_unique<float[]>(static_cast<std::size_t>(bufferSize) * 2U);
                std::memset(buf.get(), 0, static_cast<std::size_t>(bufferSize) * 2U * sizeof(float));
                info.buffers[0] = buf.get();
                info.buffers[1] = buf.get() + bufferSize;
                m_inputOwned[static_cast<std::size_t>(m_activeInputs)] = std::move(buf);
                ++m_activeInputs;
            }
            else
            {
                if (info.channelNum < 0 || info.channelNum >= kNumOutputs || m_activeOutputs >= kNumOutputs)
                {
                    return ASE_InvalidParameter;
                }
                m_outMap[static_cast<std::size_t>(m_activeOutputs)] = info.channelNum;
                auto buf = std::make_unique<float[]>(static_cast<std::size_t>(bufferSize) * 2U);
                std::memset(buf.get(), 0, static_cast<std::size_t>(bufferSize) * 2U * sizeof(float));
                info.buffers[0] = buf.get();
                info.buffers[1] = buf.get() + bufferSize;
                m_outputOwned[static_cast<std::size_t>(m_activeOutputs)] = std::move(buf);
                ++m_activeOutputs;
            }
        }

        m_timeInfoMode = callbacks->asioMessage(kAsioSupportsTimeInfo, 0, nullptr, 0) != 0;
        m_asioTime.timeInfo.flags = kSystemTimeValid | kSamplePositionValid | kSampleRateValid;
        m_asioTime.timeInfo.sampleRate = m_sampleRate;

        configureHardwareBuffers();
        return ASE_OK;
    }

    ASIOError disposeBuffers() override
    {
        stop();
        if (m_hwDriver != nullptr && m_hwBuffersCreated)
        {
            m_hwDriver->disposeBuffers();
            m_hwBuffersCreated = false;
        }
        for (auto& ptr : m_inputOwned)
        {
            ptr.reset();
        }
        for (auto& ptr : m_outputOwned)
        {
            ptr.reset();
        }
        m_activeInputs = 0;
        m_activeOutputs = 0;
        m_callbacks = nullptr;
        unregisterHostPresence();
        return ASE_OK;
    }

    ASIOError controlPanel() override
    {
        showProxyControlPanel();
        return ASE_OK;
    }

    void panelPingPresence();
    void panelReloadBridgeRoleFromRegistry();
    float panelGetVuPeak(std::size_t ch) const;

    ASIOError future(long selector, void* opt) override
    {
        (void)opt;
        switch (selector)
        {
        case kAsioEnableTimeCodeRead:
        case kAsioDisableTimeCodeRead:
        case kAsioCanTimeCode:
        case kAsioCanInputMonitor:
        case kAsioCanInputGain:
        case kAsioCanInputMeter:
        case kAsioCanOutputGain:
        case kAsioCanOutputMeter:
        case kAsioSetInputMonitor:
        case kAsioCanTimeInfo:
            return ASE_SUCCESS;
        default:
            return ASE_NotPresent;
        }
    }

    ASIOError outputReady() override
    {
        if (m_hwDriver != nullptr)
        {
            m_hwDriver->outputReady();
        }
        return ASE_OK;
    }

    bool panelIsPlaybackActive() const noexcept { return m_started; }
    bool panelIsStandaloneConfig() const noexcept { return m_initPanelOnly; }
    double panelSampleRate() const noexcept { return m_sampleRate; }
    long panelBlockFrames() const noexcept { return m_blockFrames; }

private:
    friend bool RunModalProxyPanel(HWND owner, WabAsio130* drv, ProxyPanelResult& result);
    void showProxyControlPanel();
    void registerHostPresence();
    void unregisterHostPresence();
    void updateVuPeaks();

    void loadProxyRoutingConfig()
    {
        m_mainVirtStart = pickLong("WAB_PROXY_MAIN_SRC_START", kRegMainVirt, kProxyMainVirtStart);
        m_mainHwDstStart = pickLong("WAB_PROXY_MAIN_DST_START", kRegMainHwDst, kDefaultProxyMainHwDst);
        m_mainChannels = pickLong("WAB_PROXY_MAIN_CHANNELS", kRegMainCh, kProxyMainChannels);

        m_hpVirtStart = pickLong("WAB_PROXY_HP_SRC_START", kRegHpVirt, kProxyHpVirtStart);
        m_hpHwDstStart = pickLong("WAB_PROXY_HP_DST_START", kRegHpHwDst, kDefaultProxyHpHwDst);
        m_hpChannels = pickLong("WAB_PROXY_HP_CHANNELS", kRegHpCh, kDefaultProxyHpChannels);

        if (m_mainVirtStart < 0)
        {
            m_mainVirtStart = 0;
        }
        if (m_mainVirtStart >= kNumOutputs)
        {
            m_mainVirtStart = kNumOutputs - 1;
        }
        if (m_mainHwDstStart < 0)
        {
            m_mainHwDstStart = 0;
        }
        if (m_mainChannels < 0)
        {
            m_mainChannels = 0;
        }
        if (m_mainChannels > kProxyMainChannels)
        {
            m_mainChannels = kProxyMainChannels;
        }

        if (m_hpVirtStart < 0)
        {
            m_hpVirtStart = 0;
        }
        if (m_hpVirtStart >= kNumOutputs)
        {
            m_hpVirtStart = kNumOutputs - 1;
        }
        if (m_hpHwDstStart < 0)
        {
            m_hpHwDstStart = 0;
        }
        if (m_hpChannels < 0)
        {
            m_hpChannels = 0;
        }
        if (m_hpChannels > kProxyHpChannelsMax)
        {
            m_hpChannels = kProxyHpChannelsMax;
        }
    }

    static void hardwareBufferSwitch(long doubleBufferIndex, ASIOBool directProcess)
    {
        (void)directProcess;
        if (g_activeDriver != nullptr)
        {
            g_activeDriver->onHardwareClock(doubleBufferIndex);
        }
    }

    static ASIOTime* hardwareBufferSwitchTimeInfo(ASIOTime* params, long doubleBufferIndex, ASIOBool directProcess)
    {
        (void)directProcess;
        if (g_activeDriver != nullptr)
        {
            g_activeDriver->onHardwareClock(doubleBufferIndex);
        }
        return params;
    }

    static void hardwareSampleRateDidChange(ASIOSampleRate sRate)
    {
        if (g_activeDriver != nullptr)
        {
            g_activeDriver->m_sampleRate = sRate;
            if (g_activeDriver->m_callbacks && g_activeDriver->m_callbacks->sampleRateDidChange)
            {
                g_activeDriver->m_callbacks->sampleRateDidChange(sRate);
            }
        }
    }

    static long hardwareAsioMessage(long selector, long value, void* message, double* opt)
    {
        (void)value;
        (void)message;
        (void)opt;
        if (selector == kAsioSelectorSupported)
        {
            return 1L;
        }
        return 0L;
    }

    void openHardwareDriver()
    {
        closeHardwareDriver();

        std::string requested;
        if (const char* env = std::getenv("WAB_PROXY_TARGET"); env != nullptr && env[0] != '\0')
        {
            requested = env;
        }
        else
        {
            (void)readRegistryDriverName(requested);
        }
        const std::string requestedLower = toLower(requested);

        const long num = m_hostList.asioGetNumDev();
        char name[128] = {};
        int candidate = -1;

        for (long i = 0; i < num; ++i)
        {
            m_hostList.asioGetDriverName(static_cast<int>(i), name, static_cast<int>(sizeof(name)));
            const std::string current(name);
            const std::string currentLower = toLower(current);
            if (current == "WAB 130 ASIO Bridge" || current == "WAB130 ASIO Bridge")
            {
                continue;
            }
            if (!requested.empty() &&
                (_stricmp(current.c_str(), requested.c_str()) == 0 || currentLower.find(requestedLower) != std::string::npos))
            {
                candidate = static_cast<int>(i);
                break;
            }
            if (candidate < 0)
            {
                candidate = static_cast<int>(i);
            }
        }

        if (candidate < 0)
        {
            std::strcpy(m_errorMessage, "No physical ASIO driver available");
            return;
        }

        void* driver = nullptr;
        if (m_hostList.asioOpenDriver(candidate, &driver) != 0 || driver == nullptr)
        {
            std::strcpy(m_errorMessage, "Physical ASIO open failed");
            return;
        }

        m_hwDriver = static_cast<IASIO*>(driver);
        m_hwDriverId = candidate;
        m_hostList.asioGetDriverName(candidate, name, static_cast<int>(sizeof(name)));
        m_hwDriverName = name;
        if (!m_hwDriver->init(GetDesktopWindow()))
        {
            std::strcpy(m_errorMessage, "Physical ASIO init failed");
            closeHardwareDriver();
            return;
        }
        std::snprintf(m_errorMessage, sizeof(m_errorMessage), "Proxy target: %s", m_hwDriverName.c_str());
    }

    void closeHardwareDriver()
    {
        m_proxyReady = false;
        m_proxyRunning = false;
        if (m_hwDriver != nullptr && m_hwBuffersCreated)
        {
            m_hwDriver->disposeBuffers();
            m_hwBuffersCreated = false;
        }
        if (m_hwDriver != nullptr && m_hwDriverId >= 0)
        {
            m_hostList.asioCloseDriver(m_hwDriverId);
        }
        m_hwDriver = nullptr;
        m_hwDriverId = -1;
        m_hwDriverName.clear();
    }

    void configureHardwareBuffers()
    {
        m_proxyReady = false;
        if (m_hwDriver == nullptr)
        {
            return;
        }

        long inCh = 0;
        long outCh = 0;
        if (m_hwDriver->getChannels(&inCh, &outCh) != ASE_OK || outCh <= 0)
        {
            return;
        }
        long maxHwEnd = 0;
        if (m_mainChannels > 0)
        {
            const long end = m_mainHwDstStart + m_mainChannels;
            if (end > maxHwEnd)
            {
                maxHwEnd = end;
            }
        }
        if (m_hpChannels > 0)
        {
            const long end = m_hpHwDstStart + m_hpChannels;
            if (end > maxHwEnd)
            {
                maxHwEnd = end;
            }
        }
        if (maxHwEnd <= 0)
        {
            return;
        }
        long activeOut = (maxHwEnd < outCh) ? maxHwEnd : outCh;
        if (activeOut <= 0)
        {
            return;
        }

        m_hwCallbacks.bufferSwitch = &WabAsio130::hardwareBufferSwitch;
        m_hwCallbacks.bufferSwitchTimeInfo = &WabAsio130::hardwareBufferSwitchTimeInfo;
        m_hwCallbacks.sampleRateDidChange = &WabAsio130::hardwareSampleRateDidChange;
        m_hwCallbacks.asioMessage = &WabAsio130::hardwareAsioMessage;

        if (m_hwBuffersCreated)
        {
            m_hwDriver->disposeBuffers();
            m_hwBuffersCreated = false;
        }

        m_hwBufferInfos.assign(static_cast<std::size_t>(activeOut), ASIOBufferInfo{});
        m_hwOutType.assign(static_cast<std::size_t>(activeOut), ASIOSTFloat32LSB);

        for (long i = 0; i < activeOut; ++i)
        {
            m_hwBufferInfos[static_cast<std::size_t>(i)].isInput = ASIOFalse;
            m_hwBufferInfos[static_cast<std::size_t>(i)].channelNum = i;
            m_hwBufferInfos[static_cast<std::size_t>(i)].buffers[0] = nullptr;
            m_hwBufferInfos[static_cast<std::size_t>(i)].buffers[1] = nullptr;
        }

        m_hwDriver->setSampleRate(m_sampleRate);
        if (m_hwDriver->createBuffers(m_hwBufferInfos.data(), activeOut, m_blockFrames, &m_hwCallbacks) != ASE_OK)
        {
            std::strcpy(m_errorMessage, "Physical ASIO createBuffers failed");
            return;
        }
        m_hwBuffersCreated = true;
        m_hwActiveOut = activeOut;

        for (long i = 0; i < activeOut; ++i)
        {
            ASIOChannelInfo info{};
            info.channel = i;
            info.isInput = ASIOFalse;
            info.isActive = ASIOTrue;
            if (m_hwDriver->getChannelInfo(&info) == ASE_OK)
            {
                m_hwOutType[static_cast<std::size_t>(i)] = info.type;
            }
            else
            {
                m_hwOutType[static_cast<std::size_t>(i)] = ASIOSTFloat32LSB;
            }
        }
        m_proxyReady = true;
    }

    void runAudioLoop()
    {
        timeBeginPeriod(1);
        DWORD taskIndex = 0;
        HANDLE avrtHandle = AvSetMmThreadCharacteristicsA("Pro Audio", &taskIndex);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        const auto period = std::chrono::duration<double>(static_cast<double>(m_blockFrames) / m_sampleRate);
        while (m_shouldRun.load())
        {
            onHardwareClock(m_toggle);
            std::this_thread::sleep_for(period);
            m_toggle = m_toggle ? 0 : 1;
        }
        if (avrtHandle != nullptr)
        {
            AvRevertMmThreadCharacteristics(avrtHandle);
        }
        timeEndPeriod(1);
    }

    void onHardwareClock(long doubleBufferIndex)
    {
        if (!m_started || m_callbacks == nullptr)
        {
            return;
        }

        const long offset = (doubleBufferIndex != 0) ? m_blockFrames : 0;
        for (auto& p : m_inputPtrs)
        {
            p = nullptr;
        }
        for (auto& p : m_outputPtrs)
        {
            p = nullptr;
        }

        for (long i = 0; i < m_activeOutputs; ++i)
        {
            const auto idx = static_cast<std::size_t>(i);
            m_outputPtrs[static_cast<std::size_t>(m_outMap[idx])] = m_outputOwned[idx].get() + offset;
        }
        for (long i = 0; i < m_activeInputs; ++i)
        {
            const auto idx = static_cast<std::size_t>(i);
            m_inputPtrs[static_cast<std::size_t>(m_inMap[idx])] = m_inputOwned[idx].get() + offset;
        }

        if (m_sharedEnabled && m_shared.isReady())
        {
            if (m_bridgeRole == WabBridgeRole::Producer)
            {
                m_bridge.fetchHostInputs(m_inputPtrs, static_cast<std::size_t>(m_blockFrames));
            }
            else
            {
                m_shared.read(m_inputPtrs, static_cast<std::size_t>(m_blockFrames));
            }
        }
        else
        {
            m_bridge.fetchHostInputs(m_inputPtrs, static_cast<std::size_t>(m_blockFrames));
        }

        const double nextPos = m_samplePosition.load() + static_cast<double>(m_blockFrames);
        m_samplePosition.store(nextPos);
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(now).count();
        const auto hundredNanos = static_cast<unsigned long long>(nanos / 100);
        m_systemTime.hi = static_cast<unsigned long>(hundredNanos >> 32);
        m_systemTime.lo = static_cast<unsigned long>(hundredNanos & 0xffffffffULL);

        if (m_timeInfoMode)
        {
            getSamplePosition(&m_asioTime.timeInfo.samplePosition, &m_asioTime.timeInfo.systemTime);
            m_asioTime.timeInfo.sampleRate = m_sampleRate;
            m_callbacks->bufferSwitchTimeInfo(&m_asioTime, doubleBufferIndex, ASIOFalse);
        }
        else
        {
            m_callbacks->bufferSwitch(doubleBufferIndex, ASIOFalse);
        }

        updateVuPeaks();

        m_bridge.processHostOutputs(m_outputPtrs, static_cast<std::size_t>(m_blockFrames));
        if (m_sharedEnabled && m_shared.isReady() && m_bridgeRole != WabBridgeRole::Consumer)
        {
            bool zeroNullOutputs = false;
            if (m_bridgeRole == WabBridgeRole::Producer)
            {
                const char* z = std::getenv("WAB_PRODUCER_ZERO_NULL_OUT");
                zeroNullOutputs = (z != nullptr && z[0] != '\0' && z[0] != '0');
            }
            m_shared.write(m_outputPtrs, static_cast<std::size_t>(m_blockFrames), zeroNullOutputs);
        }
        proxyToHardware(doubleBufferIndex);
        if (m_hostPresenceSlot >= 0)
        {
            HostPresenceShm::instance().pulse(m_hostPresenceSlot);
        }
    }

    void copyVirtualOutToHw(long srcCh, long dstCh, long doubleBufferIndex)
    {
        if (srcCh < 0 || srcCh >= kNumOutputs || dstCh < 0 || dstCh >= m_hwActiveOut)
        {
            return;
        }
        const float* src = m_outputPtrs[static_cast<std::size_t>(srcCh)];
        if (src == nullptr)
        {
            return;
        }
        void* dst = m_hwBufferInfos[static_cast<std::size_t>(dstCh)].buffers[doubleBufferIndex == 0 ? 0 : 1];
        if (dst == nullptr)
        {
            return;
        }

        const ASIOSampleType type = m_hwOutType[static_cast<std::size_t>(dstCh)];
        if (type == ASIOSTFloat32LSB)
        {
            std::memcpy(dst, src, static_cast<std::size_t>(m_blockFrames) * sizeof(float));
        }
        else if (type == ASIOSTInt32LSB || type == ASIOSTInt32LSB24 || type == ASIOSTInt32LSB20 || type == ASIOSTInt32LSB18 ||
                 type == ASIOSTInt32LSB16)
        {
            auto* out = static_cast<int32_t*>(dst);
            for (long frame = 0; frame < m_blockFrames; ++frame)
            {
                out[frame] = static_cast<int32_t>(clampFloat(src[frame]) * 2147483647.0f);
            }
        }
        else if (type == ASIOSTInt24LSB)
        {
            auto* out = static_cast<uint8_t*>(dst);
            for (long frame = 0; frame < m_blockFrames; ++frame)
            {
                const int32_t v = static_cast<int32_t>(clampFloat(src[frame]) * 8388607.0f);
                out[frame * 3 + 0] = static_cast<uint8_t>(v & 0xff);
                out[frame * 3 + 1] = static_cast<uint8_t>((v >> 8) & 0xff);
                out[frame * 3 + 2] = static_cast<uint8_t>((v >> 16) & 0xff);
            }
        }
        else if (type == ASIOSTInt16LSB)
        {
            auto* out = static_cast<int16_t*>(dst);
            for (long frame = 0; frame < m_blockFrames; ++frame)
            {
                out[frame] = static_cast<int16_t>(clampFloat(src[frame]) * 32767.0f);
            }
        }
        else
        {
            std::memset(dst, 0, static_cast<std::size_t>(m_blockFrames) * sizeof(float));
        }
    }

    void proxyRouteSegment(long virtStart, long hwDstStart, long count, long doubleBufferIndex)
    {
        if (count <= 0)
        {
            return;
        }
        const long maxVirt = kNumOutputs - virtStart;
        const long maxHw = m_hwActiveOut - hwDstStart;
        long n = count;
        if (n > maxVirt)
        {
            n = maxVirt;
        }
        if (n > maxHw)
        {
            n = maxHw;
        }
        if (n <= 0)
        {
            return;
        }
        for (long i = 0; i < n; ++i)
        {
            copyVirtualOutToHw(virtStart + i, hwDstStart + i, doubleBufferIndex);
        }
    }

    void proxyToHardware(long doubleBufferIndex)
    {
        if (!m_proxyReady || !m_proxyRunning)
        {
            return;
        }
        proxyRouteSegment(m_mainVirtStart, m_mainHwDstStart, m_mainChannels, doubleBufferIndex);
        proxyRouteSegment(m_hpVirtStart, m_hpHwDstStart, m_hpChannels, doubleBufferIndex);
    }

private:
    wab::AsioBridgeDriver m_bridge;
    SharedBridgeMemory m_shared;
    bool m_sharedEnabled{false};
    WabBridgeRole m_bridgeRole{WabBridgeRole::Bidirectional};
    int m_hostPresenceSlot{-1};
    std::array<std::atomic<float>, static_cast<std::size_t>(kNumOutputs)> m_vuPeak{};

    AsioDriverList m_hostList;
    IASIO* m_hwDriver{nullptr};
    int m_hwDriverId{-1};
    std::string m_hwDriverName;
    bool m_hwBuffersCreated{false};
    bool m_proxyReady{false};
    bool m_proxyRunning{false};
    long m_hwActiveOut{0};
    std::vector<ASIOBufferInfo> m_hwBufferInfos{};
    std::vector<ASIOSampleType> m_hwOutType{};
    ASIOCallbacks m_hwCallbacks{};
    long m_mainVirtStart{kProxyMainVirtStart};
    long m_mainHwDstStart{kDefaultProxyMainHwDst};
    long m_mainChannels{kProxyMainChannels};
    long m_hpVirtStart{kProxyHpVirtStart};
    long m_hpHwDstStart{kDefaultProxyHpHwDst};
    long m_hpChannels{kDefaultProxyHpChannels};

    bool m_active{false};
    bool m_initPanelOnly{false};
    bool m_started{false};
    bool m_timeInfoMode{false};
    ASIOCallbacks* m_callbacks{nullptr};

    ASIOTime m_asioTime{};
    ASIOTimeStamp m_systemTime{};
    std::atomic<double> m_samplePosition{0.0};
    ASIOSampleRate m_sampleRate{48000.0};
    long m_blockFrames{1024};
    long m_inputLatency{1024};
    long m_outputLatency{2048};
    long m_toggle{0};
    char m_errorMessage[128]{};

    std::array<long, static_cast<std::size_t>(kNumInputs)> m_inMap{};
    std::array<long, static_cast<std::size_t>(kNumOutputs)> m_outMap{};
    std::array<std::unique_ptr<float[]>, static_cast<std::size_t>(kNumInputs)> m_inputOwned{};
    std::array<std::unique_ptr<float[]>, static_cast<std::size_t>(kNumOutputs)> m_outputOwned{};
    std::vector<float*> m_inputPtrs{static_cast<std::size_t>(kNumInputs), nullptr};
    std::vector<const float*> m_outputPtrs{static_cast<std::size_t>(kNumOutputs), nullptr};
    long m_activeInputs{0};
    long m_activeOutputs{0};

    std::atomic<bool> m_shouldRun{false};
    std::thread m_audioThread;
};

void WabAsio130::registerHostPresence()
{
    wchar_t w[MAX_PATH]{};
    (void)GetModuleFileNameW(nullptr, w, MAX_PATH);
    const wchar_t* slash = wcsrchr(w, L'\\');
    const wchar_t* base = slash != nullptr ? slash + 1 : w;
    char utf8[96]{};
    (void)WideCharToMultiByte(CP_UTF8, 0, base, -1, utf8, static_cast<int>(sizeof(utf8)), nullptr, nullptr);
    m_hostPresenceSlot = HostPresenceShm::instance().registerSlot(GetCurrentProcessId(), m_bridgeRole, utf8);
}

void WabAsio130::unregisterHostPresence()
{
    if (m_hostPresenceSlot >= 0)
    {
        HostPresenceShm::instance().unregisterSlot(m_hostPresenceSlot);
        m_hostPresenceSlot = -1;
    }
}

void WabAsio130::updateVuPeaks()
{
    constexpr float decay = 0.91f;
    constexpr float eps = 1e-7f;
    for (std::size_t ch = 0; ch < m_outputPtrs.size(); ++ch)
    {
        float peak = 0.f;
        if (m_blockFrames > 0)
        {
            for (const float* p : {static_cast<const float*>(m_outputPtrs[ch]), static_cast<const float*>(m_inputPtrs[ch])})
            {
                if (p == nullptr)
                {
                    continue;
                }
                for (long f = 0; f < m_blockFrames; ++f)
                {
                    const float a = std::fabs(p[f]);
                    if (a > peak)
                    {
                        peak = a;
                    }
                }
            }
        }
        float prev = m_vuPeak[ch].load(std::memory_order_relaxed);
        float v = (peak > prev * decay) ? peak : (prev * decay);
        if (v < eps)
        {
            v = 0.f;
        }
        m_vuPeak[ch].store(v, std::memory_order_relaxed);
    }
}

void WabAsio130::panelPingPresence()
{
    if (m_hostPresenceSlot >= 0)
    {
        HostPresenceShm::instance().pulse(m_hostPresenceSlot);
    }
}

void WabAsio130::panelReloadBridgeRoleFromRegistry()
{
    m_bridgeRole = detectBridgeRole();
    if (m_hostPresenceSlot >= 0)
    {
        HostPresenceShm::instance().updateSlotRole(m_hostPresenceSlot, m_bridgeRole);
    }
}

float WabAsio130::panelGetVuPeak(std::size_t ch) const
{
    if (ch >= m_vuPeak.size())
    {
        return 0.f;
    }
    return m_vuPeak[ch].load(std::memory_order_relaxed);
}

enum PanelCtlIds : int
{
    IDC_PROXY_COMBO = 101,
    IDC_ED_MAIN_VIRT = 201,
    IDC_ED_MAIN_DST = 202,
    IDC_ED_MAIN_CH = 203,
    IDC_ED_HP_VIRT = 204,
    IDC_ED_HP_DST = 205,
    IDC_ED_HP_CH = 206,
    IDC_TX_DASH_MODE = 401,
    IDC_TX_DASH_PROD = 402,
    IDC_TX_DASH_CONS = 403,
    IDC_TX_DASH_ENG = 404,
    IDC_CHK_ROUTE_MAIN = 411,
    IDC_CHK_ROUTE_HP = 412,
    IDC_ROLE_AUTO = 311,
    IDC_ROLE_PRODUCER = 312,
    IDC_ROLE_CONSUMER = 313,
    IDC_ROLE_BIDIR = 314,
    IDC_VU_METER = 321,
};

struct PanelState
{
    std::vector<std::string> drivers;
    ProxyPanelResult* result{};
    WabAsio130* drv{};
    HWND combo{};
    HWND vuMeter{};
    HFONT fontDashEng{nullptr};
    ASIOSampleRate displaySampleRate{48000.0};
    long displayBlockFrames{1024};
    std::string currentDriverName;
    DWORD initBridgeRoleOverride{0};
    long initMainVirt{};
    long initMainDst{};
    long initMainCh{};
    long initHpVirt{};
    long initHpDst{};
    long initHpCh{};
};

static constexpr UINT_PTR kPanelTimerId = 1;

static std::wstring utf8ToWideForPanel(const char* s)
{
    if (s == nullptr || s[0] == '\0')
    {
        return L"";
    }
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    if (n <= 0)
    {
        return L"";
    }
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    if (!w.empty() && w.back() == L'\0')
    {
        w.pop_back();
    }
    return w;
}

static LRESULT CALLBACK VuMeterPanelWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (msg == WM_PAINT)
    {
        PAINTSTRUCT ps{};
        const HDC hdc = BeginPaint(hwnd, &ps);
        auto* drv = reinterpret_cast<WabAsio130*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        RECT rc{};
        GetClientRect(hwnd, &rc);
        constexpr int cols = 26;
        constexpr int rows = 5;
        constexpr int gap = 2;
        const int rw = static_cast<int>(rc.right - rc.left);
        const int rh = static_cast<int>(rc.bottom - rc.top);
        int cellW = (rw - gap * (cols - 1)) / cols;
        int cellH = (rh - gap * (rows - 1)) / rows;
        if (cellW < 2)
        {
            cellW = 2;
        }
        if (cellH < 2)
        {
            cellH = 2;
        }
        const int cell = (cellW < cellH) ? cellW : cellH;
        const HBRUSH dim = CreateSolidBrush(RGB(48, 48, 52));
        const HBRUSH lit = CreateSolidBrush(RGB(0, 200, 90));
        const HBRUSH bg = CreateSolidBrush(RGB(28, 28, 30));
        FillRect(hdc, &rc, bg);
        for (int i = 0; i < 130; ++i)
        {
            const int c = i % cols;
            const int r = i / cols;
            const int x = rc.left + c * (cell + gap);
            const int y = rc.top + r * (cell + gap);
            RECT cellRc{x, y, x + cell, y + cell};
            const float v = (drv != nullptr) ? drv->panelGetVuPeak(static_cast<std::size_t>(i)) : 0.f;
            FillRect(hdc, &cellRc, (v > 1e-4f) ? lit : dim);
        }
        DeleteObject(dim);
        DeleteObject(lit);
        DeleteObject(bg);
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static std::wstring narrowToWideForPanel(const std::string& s)
{
    if (s.empty())
    {
        return L"";
    }
    const int n = MultiByteToWideChar(CP_ACP, MB_PRECOMPOSED, s.c_str(), -1, nullptr, 0);
    if (n <= 0)
    {
        return L"";
    }
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_ACP, MB_PRECOMPOSED, s.c_str(), -1, w.data(), n);
    if (!w.empty() && w.back() == L'\0')
    {
        w.pop_back();
    }
    return w;
}

static bool parseEditLong(HWND ed, long minV, long maxV, long& outV)
{
    wchar_t buf[96]{};
    if (GetWindowTextW(ed, buf, static_cast<int>(std::size(buf))) <= 0)
    {
        return false;
    }
    wchar_t* end = nullptr;
    const long v = std::wcstol(buf, &end, 10);
    if (end == buf)
    {
        return false;
    }
    if (v < minV || v > maxV)
    {
        return false;
    }
    outV = v;
    return true;
}

static void setEditLong(HWND dlg, int id, long v)
{
    wchar_t buf[32];
    swprintf_s(buf, L"%ld", v);
    SetWindowTextW(GetDlgItem(dlg, id), buf);
}

/** Registry/driver uses 0-based channel indices; panel edits are 1-based for user display. */
static void setRouteStartEditUi(HWND dlg, int id, long zeroBased)
{
    setEditLong(dlg, id, zeroBased + 1);
}

static void panelSetMappingRowEnabled(HWND hwnd, bool mainOn, bool hpOn)
{
    const UINT mainIds[] = {IDC_ED_MAIN_VIRT, IDC_ED_MAIN_DST, IDC_ED_MAIN_CH};
    const UINT hpIds[] = {IDC_ED_HP_VIRT, IDC_ED_HP_DST, IDC_ED_HP_CH};
    for (UINT id : mainIds)
    {
        EnableWindow(GetDlgItem(hwnd, static_cast<int>(id)), mainOn ? TRUE : FALSE);
    }
    for (UINT id : hpIds)
    {
        EnableWindow(GetDlgItem(hwnd, static_cast<int>(id)), hpOn ? TRUE : FALSE);
    }
}

static void panelRefreshDashboard(HWND dlg, PanelState* ps)
{
    if (dlg == nullptr || ps == nullptr)
    {
        return;
    }
    WabAsio130* drv = ps->drv;
    HWND hm = GetDlgItem(dlg, IDC_TX_DASH_MODE);
    if (hm != nullptr)
    {
        if (drv != nullptr && drv->panelIsStandaloneConfig())
        {
            SetWindowTextW(hm, L"当前：独立配置窗口（非正在播放的 ASIO 宿主）");
            ShowWindow(hm, SW_SHOW);
        }
        else
        {
            SetWindowTextW(hm, L"");
            ShowWindow(hm, SW_HIDE);
        }
    }
    {
        std::wstring t = L"Producer（发送）： ";
        t += HostPresenceShm::instance().formatActiveExeListForRole(WabBridgeRole::Producer);
        SetWindowTextW(GetDlgItem(dlg, IDC_TX_DASH_PROD), t.c_str());
    }
    {
        std::wstring t = L"Consumer（接收）： ";
        t += HostPresenceShm::instance().formatActiveExeListForRole(WabBridgeRole::Consumer);
        SetWindowTextW(GetDlgItem(dlg, IDC_TX_DASH_CONS), t.c_str());
    }
    wchar_t eng[168]{};
    if (drv != nullptr)
    {
        const double sr = drv->panelSampleRate();
        long bf = drv->panelBlockFrames();
        if (bf <= 0)
        {
            bf = ps->displayBlockFrames;
        }
        swprintf_s(eng, L"%ls  %.0f Hz  ·  %ld frames", drv->panelIsPlaybackActive() ? L"●" : L"○", sr, bf);
    }
    else
    {
        wcscpy_s(eng, L"○  — Hz  ·  — frames");
    }
    SetWindowTextW(GetDlgItem(dlg, IDC_TX_DASH_ENG), eng);
}

static LRESULT CALLBACK ProxyPanelWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    PanelState* ps = reinterpret_cast<PanelState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg)
    {
    case WM_CREATE: {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* pst = reinterpret_cast<PanelState*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pst));
        ps = pst;
        const HINSTANCE inst = cs->hInstance;
        const HFONT uiFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));

        CreateWindowW(L"BUTTON", L"A — 全局状态 (Dashboard)", BS_GROUPBOX | WS_CHILD | WS_VISIBLE, 8, 4, 528, 112, hwnd, nullptr, inst,
                      nullptr);

        CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, 18, 18, 508, 14, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TX_DASH_MODE)), inst, nullptr);
        CreateWindowW(L"STATIC", L"Producer（发送）： Idle", WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 18, 34, 508, 16, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TX_DASH_PROD)), inst, nullptr);
        CreateWindowW(L"STATIC", L"Consumer（接收）： Idle", WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 18, 52, 508, 16, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TX_DASH_CONS)), inst, nullptr);
        CreateWindowW(L"STATIC", L"○  — Hz  ·  — frames", WS_CHILD | WS_VISIBLE | SS_NOPREFIX, 18, 72, 508, 28, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TX_DASH_ENG)), inst, nullptr);

        CreateWindowW(L"BUTTON", L"B — 物理声卡代理 (Hardware Proxy)", BS_GROUPBOX | WS_CHILD | WS_VISIBLE, 8, 122, 528, 210, hwnd,
                      nullptr, inst, nullptr);

        CreateWindowW(L"STATIC", L"ASIO 输出设备", WS_CHILD | WS_VISIBLE, 18, 140, 200, 16, hwnd, nullptr, inst, nullptr);
        pst->combo = CreateWindowW(
            L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | CBS_NOINTEGRALHEIGHT | WS_VSCROLL | WS_TABSTOP | CBS_AUTOHSCROLL, 18, 158, 508,
            200, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PROXY_COMBO)), inst, nullptr);
        SendMessageW(pst->combo, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), 20);

        CreateWindowW(L"STATIC", L"路由（界面为 1-based Out 编号；写入注册表为 0-based）", WS_CHILD | WS_VISIBLE, 18, 184, 420, 16, hwnd,
                      nullptr, inst, nullptr);

        CreateWindowW(L"BUTTON", L"主总线", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, 18, 204, 88, 20, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CHK_ROUTE_MAIN)), inst, nullptr);
        CreateWindowW(L"STATIC", L"虚拟 Out", WS_CHILD | WS_VISIBLE, 112, 206, 56, 16, hwnd, nullptr, inst, nullptr);
        CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | ES_RIGHT, 170, 202, 44, 22, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ED_MAIN_VIRT)), inst, nullptr);
        CreateWindowW(L"STATIC", L"物理 Out", WS_CHILD | WS_VISIBLE, 220, 206, 56, 16, hwnd, nullptr, inst, nullptr);
        CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | ES_RIGHT, 280, 202, 44, 22, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ED_MAIN_DST)), inst, nullptr);
        CreateWindowW(L"STATIC", L"路数", WS_CHILD | WS_VISIBLE, 330, 206, 36, 16, hwnd, nullptr, inst, nullptr);
        CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | ES_RIGHT, 368, 202, 40, 22, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ED_MAIN_CH)), inst, nullptr);

        CreateWindowW(L"BUTTON", L"耳机", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, 18, 232, 88, 20, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_CHK_ROUTE_HP)), inst, nullptr);
        CreateWindowW(L"STATIC", L"虚拟 Out", WS_CHILD | WS_VISIBLE, 112, 234, 56, 16, hwnd, nullptr, inst, nullptr);
        CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | ES_RIGHT, 170, 230, 44, 22, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ED_HP_VIRT)), inst, nullptr);
        CreateWindowW(L"STATIC", L"物理 Out", WS_CHILD | WS_VISIBLE, 220, 234, 56, 16, hwnd, nullptr, inst, nullptr);
        CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | ES_RIGHT, 280, 230, 44, 22, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ED_HP_DST)), inst, nullptr);
        CreateWindowW(L"STATIC", L"路数", WS_CHILD | WS_VISIBLE, 330, 234, 36, 16, hwnd, nullptr, inst, nullptr);
        CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | ES_RIGHT, 368, 230, 40, 22, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ED_HP_CH)), inst, nullptr);

        CreateWindowW(L"STATIC", L"桥接身份（本机 WAB 角色）", WS_CHILD | WS_VISIBLE, 18, 260, 200, 16, hwnd, nullptr, inst, nullptr);
        CreateWindowW(L"BUTTON", L"自动", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTORADIOBUTTON | WS_GROUP, 18, 278, 72, 18, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ROLE_AUTO)), inst, nullptr);
        CreateWindowW(L"BUTTON", L"Producer", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTORADIOBUTTON, 96, 278, 88, 18, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ROLE_PRODUCER)), inst, nullptr);
        CreateWindowW(L"BUTTON", L"Consumer", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTORADIOBUTTON, 190, 278, 96, 18, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ROLE_CONSUMER)), inst, nullptr);
        CreateWindowW(L"BUTTON", L"双向", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTORADIOBUTTON, 292, 278, 72, 18, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ROLE_BIDIR)), inst, nullptr);

        CreateWindowW(L"BUTTON", L"C — 130 路活动 (Signal Matrix)", BS_GROUPBOX | WS_CHILD | WS_VISIBLE, 8, 338, 528, 124, hwnd, nullptr,
                      inst, nullptr);
        pst->vuMeter =
            CreateWindowExW(WS_EX_CLIENTEDGE, L"Wab130ProxyVuMeter", L"", WS_CHILD | WS_VISIBLE, 18, 356, 508, 98, hwnd,
                            reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_VU_METER)), inst, nullptr);
        if (pst->drv != nullptr)
        {
            SetWindowLongPtrW(pst->vuMeter, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pst->drv));
        }

        CreateWindowW(L"STATIC", L"环境变量 WAB_PROXY_* / WAB_BRIDGE_ROLE 优先于注册表。", WS_CHILD | WS_VISIBLE, 8, 468, 528, 14, hwnd,
                      nullptr, inst, nullptr);

        CreateWindowW(L"BUTTON", L"确定", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 344, 488, 88, 26, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDOK)), inst, nullptr);
        CreateWindowW(L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE, 440, 488, 88, 26, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDCANCEL)), inst, nullptr);

        for (HWND ch = GetWindow(hwnd, GW_CHILD); ch != nullptr; ch = GetWindow(ch, GW_HWNDNEXT))
        {
            SendMessageW(ch, WM_SETFONT, reinterpret_cast<WPARAM>(uiFont), TRUE);
        }

        pst->fontDashEng =
            CreateFontW(-20, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                        CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
        if (pst->fontDashEng != nullptr)
        {
            SendMessageW(GetDlgItem(hwnd, IDC_TX_DASH_ENG), WM_SETFONT, reinterpret_cast<WPARAM>(pst->fontDashEng), TRUE);
        }

        if (pst->initBridgeRoleOverride == 1U)
        {
            CheckDlgButton(hwnd, IDC_ROLE_PRODUCER, BST_CHECKED);
        }
        else if (pst->initBridgeRoleOverride == 2U)
        {
            CheckDlgButton(hwnd, IDC_ROLE_CONSUMER, BST_CHECKED);
        }
        else if (pst->initBridgeRoleOverride == 3U)
        {
            CheckDlgButton(hwnd, IDC_ROLE_BIDIR, BST_CHECKED);
        }
        else
        {
            CheckDlgButton(hwnd, IDC_ROLE_AUTO, BST_CHECKED);
        }

        CheckDlgButton(hwnd, IDC_CHK_ROUTE_MAIN, pst->initMainCh > 0 ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(hwnd, IDC_CHK_ROUTE_HP, pst->initHpCh > 0 ? BST_CHECKED : BST_UNCHECKED);
        setRouteStartEditUi(hwnd, IDC_ED_MAIN_VIRT, pst->initMainVirt);
        setRouteStartEditUi(hwnd, IDC_ED_MAIN_DST, pst->initMainDst);
        setEditLong(hwnd, IDC_ED_MAIN_CH, pst->initMainCh > 0 ? pst->initMainCh : kProxyMainChannels);
        setRouteStartEditUi(hwnd, IDC_ED_HP_VIRT, pst->initHpVirt);
        setRouteStartEditUi(hwnd, IDC_ED_HP_DST, pst->initHpDst);
        setEditLong(hwnd, IDC_ED_HP_CH, pst->initHpCh > 0 ? pst->initHpCh : kProxyHpChannelsMax);
        panelSetMappingRowEnabled(hwnd, pst->initMainCh > 0, pst->initHpCh > 0);

        int sel = 0;
        bool found = false;
        for (std::size_t i = 0; i < pst->drivers.size(); ++i)
        {
            const std::wstring w = narrowToWideForPanel(pst->drivers[i]);
            const LRESULT idx = SendMessageW(pst->combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(w.c_str()));
            if (!found && idx >= 0 && pst->currentDriverName == pst->drivers[i])
            {
                sel = static_cast<int>(idx);
                found = true;
            }
        }
        if (!pst->drivers.empty())
        {
            SendMessageW(pst->combo, CB_SETCURSEL, static_cast<WPARAM>(found ? sel : 0), 0);
        }
#if defined(CB_SETMINVISIBLE)
        SendMessageW(pst->combo, CB_SETMINVISIBLE, 16, 0);
#endif

        panelRefreshDashboard(hwnd, pst);
        (void)SetTimer(hwnd, kPanelTimerId, 100, nullptr);
        return 0;
    }
    case WM_TIMER: {
        if (wParam != kPanelTimerId)
        {
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
        auto* pss = reinterpret_cast<PanelState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (pss != nullptr)
        {
            if (pss->drv != nullptr)
            {
                pss->drv->panelPingPresence();
            }
            panelRefreshDashboard(hwnd, pss);
            if (pss->vuMeter != nullptr && pss->drv != nullptr)
            {
                InvalidateRect(pss->vuMeter, nullptr, FALSE);
            }
        }
        return 0;
    }
    case WM_COMMAND: {
        if (ps == nullptr)
        {
            ps = reinterpret_cast<PanelState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        const int id = LOWORD(wParam);
        if (id == IDC_CHK_ROUTE_MAIN || id == IDC_CHK_ROUTE_HP)
        {
            const bool mainOn = IsDlgButtonChecked(hwnd, IDC_CHK_ROUTE_MAIN) == BST_CHECKED;
            const bool hpOn = IsDlgButtonChecked(hwnd, IDC_CHK_ROUTE_HP) == BST_CHECKED;
            panelSetMappingRowEnabled(hwnd, mainOn, hpOn);
            return 0;
        }
        if (id == IDOK)
        {
            if (ps == nullptr || ps->result == nullptr || ps->drivers.empty())
            {
                MessageBoxW(hwnd, L"未检测到可用的物理 ASIO 驱动。", L"WAB130", MB_OK | MB_ICONWARNING);
                return 0;
            }
            const LRESULT idx = SendMessageW(ps->combo, CB_GETCURSEL, 0, 0);
            if (idx == CB_ERR || idx < 0 || static_cast<std::size_t>(idx) >= ps->drivers.size())
            {
                MessageBoxW(hwnd, L"请从下拉列表中选择一块声卡。", L"WAB130", MB_OK | MB_ICONWARNING);
                return 0;
            }
            const bool mainOn = IsDlgButtonChecked(hwnd, IDC_CHK_ROUTE_MAIN) == BST_CHECKED;
            const bool hpOn = IsDlgButtonChecked(hwnd, IDC_CHK_ROUTE_HP) == BST_CHECKED;
            long mv = 0;
            long md = 0;
            long mc = 0;
            long hv = 0;
            long hd = 0;
            long hc = 0;
            if (mainOn)
            {
                long uiMv = 0;
                long uiMd = 0;
                long uiMc = 0;
                if (!parseEditLong(GetDlgItem(hwnd, IDC_ED_MAIN_VIRT), 1, kNumOutputs, uiMv) ||
                    !parseEditLong(GetDlgItem(hwnd, IDC_ED_MAIN_DST), 1, 256, uiMd) ||
                    !parseEditLong(GetDlgItem(hwnd, IDC_ED_MAIN_CH), 1, kProxyMainChannels, uiMc))
                {
                    MessageBoxW(hwnd,
                                L"主总线路由无效。虚拟/物理 Out 须为 ≥1 的整数；路数 1–16（界面为 1-based Out 编号）。",
                                L"WAB130", MB_OK | MB_ICONWARNING);
                    return 0;
                }
                mv = uiMv - 1;
                md = uiMd - 1;
                mc = uiMc;
            }
            if (hpOn)
            {
                long uiHv = 0;
                long uiHd = 0;
                long uiHc = 0;
                if (!parseEditLong(GetDlgItem(hwnd, IDC_ED_HP_VIRT), 1, kNumOutputs, uiHv) ||
                    !parseEditLong(GetDlgItem(hwnd, IDC_ED_HP_DST), 1, 256, uiHd) ||
                    !parseEditLong(GetDlgItem(hwnd, IDC_ED_HP_CH), 1, kProxyHpChannelsMax, uiHc))
                {
                    MessageBoxW(hwnd,
                                L"耳机路由无效。虚拟/物理 Out 须为 ≥1；路数 1–2（界面为 1-based Out 编号）。", L"WAB130",
                                MB_OK | MB_ICONWARNING);
                    return 0;
                }
                hv = uiHv - 1;
                hd = uiHd - 1;
                hc = uiHc;
            }
            if (!mainOn)
            {
                mv = 0;
                md = 0;
                mc = 0;
            }
            if (!hpOn)
            {
                hv = 0;
                hd = 0;
                hc = 0;
            }
            ps->result->driverName = ps->drivers[static_cast<std::size_t>(idx)];
            ps->result->mainVirtStart = mv;
            ps->result->mainHwDstStart = md;
            ps->result->mainChannels = mc;
            ps->result->hpVirtStart = hv;
            ps->result->hpHwDstStart = hd;
            ps->result->hpChannels = hc;
            DWORD brid = 0;
            if (IsDlgButtonChecked(hwnd, IDC_ROLE_PRODUCER) == BST_CHECKED)
            {
                brid = 1U;
            }
            else if (IsDlgButtonChecked(hwnd, IDC_ROLE_CONSUMER) == BST_CHECKED)
            {
                brid = 2U;
            }
            else if (IsDlgButtonChecked(hwnd, IDC_ROLE_BIDIR) == BST_CHECKED)
            {
                brid = 3U;
            }
            ps->result->bridgeRoleOverride = brid;
            ps->result->accepted = true;
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == IDCANCEL)
        {
            if (ps != nullptr && ps->result != nullptr)
            {
                ps->result->accepted = false;
            }
            DestroyWindow(hwnd);
            return 0;
        }
        return 0;
    }
    case WM_CLOSE: {
        if (ps == nullptr)
        {
            ps = reinterpret_cast<PanelState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (ps != nullptr && ps->result != nullptr)
        {
            ps->result->accepted = false;
        }
        DestroyWindow(hwnd);
        return 0;
    }
    case WM_DESTROY: {
        (void)KillTimer(hwnd, kPanelTimerId);
        auto* pst = reinterpret_cast<PanelState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (pst != nullptr && pst->fontDashEng != nullptr)
        {
            DeleteObject(pst->fontDashEng);
            pst->fontDashEng = nullptr;
        }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        delete pst;
        return 0;
    }
    default:
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

bool RunModalProxyPanel(HWND owner, WabAsio130* drv, ProxyPanelResult& result)
{
    result.accepted = false;
    if (drv == nullptr)
    {
        return false;
    }

    INITCOMMONCONTROLSEX icc{};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_STANDARD_CLASSES;
    (void)InitCommonControlsEx(&icc);

    char name[128] = {};
    const long num = drv->m_hostList.asioGetNumDev();
    auto* ps = new PanelState{};
    ps->result = &result;
    ps->drv = drv;
    ps->displaySampleRate = drv->m_sampleRate;
    ps->displayBlockFrames = drv->m_blockFrames;
    ps->currentDriverName = drv->m_hwDriverName;
    ps->initMainVirt = drv->m_mainVirtStart;
    ps->initMainDst = drv->m_mainHwDstStart;
    ps->initMainCh = drv->m_mainChannels;
    ps->initHpVirt = drv->m_hpVirtStart;
    ps->initHpDst = drv->m_hpHwDstStart;
    ps->initHpCh = drv->m_hpChannels;
    {
        DWORD bro = 0;
        if (readBridgeRoleOverrideRegistry(bro) && bro <= 3U)
        {
            ps->initBridgeRoleOverride = bro;
        }
    }

    for (long i = 0; i < num; ++i)
    {
        drv->m_hostList.asioGetDriverName(static_cast<int>(i), name, static_cast<int>(sizeof(name)));
        const std::string cur(name);
        if (cur == "WAB 130 ASIO Bridge" || cur == "WAB130 ASIO Bridge")
        {
            continue;
        }
        ps->drivers.push_back(cur);
    }

    HINSTANCE hi = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&ProxyPanelWndProc), &hi) == 0)
    {
        delete ps;
        return false;
    }

    static const wchar_t kClass[] = L"WabAsio130ProxyPanelWnd";
    static bool s_registered = false;
    if (!s_registered)
    {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = ProxyPanelWndProc;
        wc.hInstance = hi;
        wc.lpszClassName = kClass;
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        if (RegisterClassExW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            delete ps;
            return false;
        }
        s_registered = true;
    }

    static const wchar_t kVuClass[] = L"Wab130ProxyVuMeter";
    static bool s_vuReg = false;
    if (!s_vuReg)
    {
        WNDCLASSEXW vwc{};
        vwc.cbSize = sizeof(vwc);
        vwc.lpfnWndProc = VuMeterPanelWndProc;
        vwc.hInstance = hi;
        vwc.lpszClassName = kVuClass;
        vwc.hbrBackground = nullptr;
        if (RegisterClassExW(&vwc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        {
            delete ps;
            return false;
        }
        s_vuReg = true;
    }

    const int sw = GetSystemMetrics(SM_CXSCREEN);
    const int sh = GetSystemMetrics(SM_CYSCREEN);
    const int ww = 556;
    const int wh = 560;
    /** 不使用 WS_EX_CONTROLPARENT，避免部分宿主内下拉列表被错误裁剪或无法绘制。 */
    HWND h = CreateWindowExW(WS_EX_DLGMODALFRAME, kClass, L"WAB130 控制面板", WS_POPUP | WS_CAPTION | WS_SYSMENU,
                             (sw - ww) / 2, (sh - wh) / 2, ww, wh, owner, nullptr, hi, ps);

    if (h == nullptr)
    {
        delete ps;
        return false;
    }

    if (owner != nullptr)
    {
        EnableWindow(owner, FALSE);
    }
    ShowWindow(h, SW_SHOW);
    UpdateWindow(h);
    SetForegroundWindow(h);

    MSG msg{};
    while (IsWindow(h))
    {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != 0)
        {
            if (msg.message == WM_QUIT)
            {
                PostQuitMessage(static_cast<int>(msg.wParam));
                if (IsWindow(h))
                {
                    DestroyWindow(h);
                }
                goto panel_done;
            }
            if (!IsWindow(h))
            {
                goto panel_done;
            }
            if (IsDialogMessageW(h, &msg) == 0)
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        if (!IsWindow(h))
        {
            break;
        }
        WaitMessage();
    }

panel_done:
    if (owner != nullptr)
    {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    return true;
}

void WabAsio130::showProxyControlPanel()
{
    ProxyPanelResult panel{};
    const HWND owner = GetForegroundWindow();
    if (!RunModalProxyPanel(owner, this, panel) || !panel.accepted)
    {
        return;
    }
    if (!saveRegistryProxySettings(panel))
    {
        MessageBoxW(nullptr, L"写入注册表失败。", L"WAB130", MB_OK | MB_ICONWARNING);
        return;
    }

    if (m_started)
    {
        MessageBoxW(nullptr, L"正在播放：设置已写入注册表。停止音频后重新加载本驱动或重启宿主后生效。", L"WAB130",
                    MB_OK | MB_ICONINFORMATION);
        return;
    }

    panelReloadBridgeRoleFromRegistry();
    loadProxyRoutingConfig();
    closeHardwareDriver();
    openHardwareDriver();
    if (m_callbacks != nullptr)
    {
        configureHardwareBuffers();
    }
}

} // namespace wab_asio_detail

extern "C" HRESULT WINAPI Wab130_ShowConfigPanel(HWND owner)
{
    using namespace wab_asio_detail;
    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool didCo = (hrCo == S_OK || hrCo == S_FALSE);
    (void)_putenv_s("WAB_PANEL_ONLY", "1");
    IASIO* asio = nullptr;
    const HRESULT hr = CoCreateInstance(IID_ASIO_DRIVER, nullptr, CLSCTX_INPROC_SERVER, IID_ASIO_DRIVER,
                                        reinterpret_cast<void**>(&asio));
    if (FAILED(hr) || asio == nullptr)
    {
        MessageBoxW(owner, L"无法创建 WAB130 实例。请确认已用 regsvr32 注册 WabAsio130.dll。", L"WAB130", MB_OK | MB_ICONERROR);
        (void)_putenv_s("WAB_PANEL_ONLY", "");
        if (didCo)
        {
            CoUninitialize();
        }
        return hr;
    }
    asio->init(owner != nullptr ? owner : GetDesktopWindow());
    asio->controlPanel();
    asio->disposeBuffers();
    (void)_putenv_s("WAB_PANEL_ONLY", "");
    asio->Release();
    if (didCo)
    {
        CoUninitialize();
    }
    return S_OK;
}

extern LONG RegisterAsioDriver(CLSID, char*, char*, char*, char*);
extern LONG UnregisterAsioDriver(CLSID, char*, char*);

CFactoryTemplate g_Templates[1] = {
    {L"WABASIO130", &wab_asio_detail::IID_ASIO_DRIVER, wab_asio_detail::WabAsio130::CreateInstance},
};
int g_cTemplates = sizeof(g_Templates) / sizeof(g_Templates[0]);

HRESULT _stdcall DllRegisterServer()
{
    return RegisterAsioDriver(wab_asio_detail::IID_ASIO_DRIVER, const_cast<char*>("WabAsio130.dll"),
                              const_cast<char*>("WAB 130 ASIO Bridge"), const_cast<char*>("WAB 130 ASIO Bridge"),
                              const_cast<char*>("Apartment"))
               ? E_FAIL
               : S_OK;
}

HRESULT _stdcall DllUnregisterServer()
{
    return UnregisterAsioDriver(wab_asio_detail::IID_ASIO_DRIVER, const_cast<char*>("WabAsio130.dll"),
                                const_cast<char*>("WAB 130 ASIO Bridge"))
               ? E_FAIL
               : S_OK;
}

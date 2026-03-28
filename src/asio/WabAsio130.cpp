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
/** 代理主总线：虚拟 Out 111–126（0-based 110–125）→ 物理输出自 MAIN_DST 起 16 路。 */
constexpr long kProxyMainVirtStart = 110;
constexpr long kProxyMainChannels = 16;
constexpr long kDefaultProxyMainHwDst = 0;

/** 代理耳机：虚拟 Out 127–128（0-based 126–127）→ 物理输出自 HP_DST 起 2 路（默认与主总线同为物理 1–2，可改环境变量）。 */
constexpr long kProxyHpVirtStart = 126;
constexpr long kProxyHpChannels = 2;
constexpr long kDefaultProxyHpHwDst = 0;

static constexpr const char* kProxyRegSubkey = "Software\\WAB130\\Proxy";
static constexpr const char* kProxyRegValueDriver = "DriverName";
static constexpr const char* kRegMainVirt = "MainVirtStart";
static constexpr const char* kRegMainHwDst = "MainHwDstStart";
static constexpr const char* kRegMainCh = "MainChannels";
static constexpr const char* kRegHpVirt = "HpVirtStart";
static constexpr const char* kRegHpHwDst = "HpHwDstStart";
static constexpr const char* kRegHpCh = "HpChannels";

struct ProxyPanelResult
{
    bool accepted{false};
    std::string driverName;
    long mainVirtStart{kProxyMainVirtStart};
    long mainHwDstStart{kDefaultProxyMainHwDst};
    long mainChannels{kProxyMainChannels};
    long hpVirtStart{kProxyHpVirtStart};
    long hpHwDstStart{kDefaultProxyHpHwDst};
    long hpChannels{kProxyHpChannels};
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

    void write(const std::vector<const float*>& outputs, std::size_t frames)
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
            else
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

static WabBridgeRole detectBridgeRoleFromEnv()
{
    const char* r = std::getenv("WAB_BRIDGE_ROLE");
    if (r == nullptr || r[0] == '\0')
    {
        return WabBridgeRole::Bidirectional;
    }
    const std::string s = toLower(std::string(r));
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
        m_bridgeRole = detectBridgeRoleFromEnv();
        openHardwareDriver();
        m_active = true;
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
        info->isActive = ASIOFalse;
        const long channel = info->channel;
        if (info->isInput)
        {
            for (long i = 0; i < m_activeInputs; ++i)
            {
                if (m_inMap[static_cast<std::size_t>(i)] == channel)
                {
                    info->isActive = ASIOTrue;
                    break;
                }
            }
        }
        else
        {
            for (long i = 0; i < m_activeOutputs; ++i)
            {
                if (m_outMap[static_cast<std::size_t>(i)] == channel)
                {
                    info->isActive = ASIOTrue;
                    break;
                }
            }
        }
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
        return ASE_OK;
    }

    ASIOError controlPanel() override
    {
        showProxyControlPanel();
        return ASE_OK;
    }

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

private:
    friend bool RunModalProxyPanel(HWND owner, WabAsio130* drv, ProxyPanelResult& result);
    void showProxyControlPanel();

    void loadProxyRoutingConfig()
    {
        m_mainVirtStart = pickLong("WAB_PROXY_MAIN_SRC_START", kRegMainVirt, kProxyMainVirtStart);
        m_mainHwDstStart = pickLong("WAB_PROXY_MAIN_DST_START", kRegMainHwDst, kDefaultProxyMainHwDst);
        m_mainChannels = pickLong("WAB_PROXY_MAIN_CHANNELS", kRegMainCh, kProxyMainChannels);

        m_hpVirtStart = pickLong("WAB_PROXY_HP_SRC_START", kRegHpVirt, kProxyHpVirtStart);
        m_hpHwDstStart = pickLong("WAB_PROXY_HP_DST_START", kRegHpHwDst, kDefaultProxyHpHwDst);
        m_hpChannels = pickLong("WAB_PROXY_HP_CHANNELS", kRegHpCh, kProxyHpChannels);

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
        if (m_hpChannels > kProxyHpChannels)
        {
            m_hpChannels = kProxyHpChannels;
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

        m_bridge.processHostOutputs(m_outputPtrs, static_cast<std::size_t>(m_blockFrames));
        if (m_sharedEnabled && m_shared.isReady() && m_bridgeRole != WabBridgeRole::Consumer)
        {
            m_shared.write(m_outputPtrs, static_cast<std::size_t>(m_blockFrames));
        }
        proxyToHardware(doubleBufferIndex);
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
    long m_hpChannels{kProxyHpChannels};

    bool m_active{false};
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

enum PanelCtlIds : int
{
    IDC_PROXY_COMBO = 101,
    IDC_TX_SR_VAL = 102,
    IDC_TX_BUF_VAL = 103,
    IDC_ED_MAIN_VIRT = 201,
    IDC_ED_MAIN_DST = 202,
    IDC_ED_MAIN_CH = 203,
    IDC_ED_HP_VIRT = 204,
    IDC_ED_HP_DST = 205,
    IDC_ED_HP_CH = 206,
};

struct PanelState
{
    std::vector<std::string> drivers;
    ProxyPanelResult* result{};
    HWND combo{};
    ASIOSampleRate displaySampleRate{48000.0};
    long displayBlockFrames{1024};
    std::string currentDriverName;
    long initMainVirt{};
    long initMainDst{};
    long initMainCh{};
    long initHpVirt{};
    long initHpDst{};
    long initHpCh{};
};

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

        CreateWindowW(L"STATIC", L"采样率：", WS_CHILD | WS_VISIBLE, 12, 10, 72, 18, hwnd, nullptr, inst, nullptr);
        CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, 88, 10, 380, 18, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TX_SR_VAL)), inst, nullptr);

        CreateWindowW(L"STATIC", L"缓冲区（frames）：", WS_CHILD | WS_VISIBLE, 12, 34, 140, 18, hwnd, nullptr, inst, nullptr);
        CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, 158, 34, 310, 18, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_TX_BUF_VAL)), inst, nullptr);

        CreateWindowW(L"STATIC", L"物理 ASIO 声卡：", WS_CHILD | WS_VISIBLE, 12, 60, 220, 18, hwnd, nullptr, inst, nullptr);
        /** ComboBox 的创建高度必须是「收起时一行」的高度（约 21–26px）；过大将导致下拉框绘制异常。 */
        pst->combo =
            CreateWindowW(L"COMBOBOX", L"", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP | CBS_AUTOHSCROLL,
                          12, 80, 456, 26, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PROXY_COMBO)), inst, nullptr);
        SendMessageW(pst->combo, CB_SETITEMHEIGHT, static_cast<WPARAM>(-1), 18);

        CreateWindowW(L"STATIC", L"主总线代理（0-based：虚拟起始 / 物理起始 / 通道数，默认对应虚拟 Out 111 起 16 路）", WS_CHILD | WS_VISIBLE,
                      12, 112, 456, 28, hwnd, nullptr, inst, nullptr);
        CreateWindowW(L"STATIC", L"虚拟 src", WS_CHILD | WS_VISIBLE, 12, 144, 72, 18, hwnd, nullptr, inst, nullptr);
        CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | ES_RIGHT, 88, 142, 56, 22, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ED_MAIN_VIRT)), inst, nullptr);
        CreateWindowW(L"STATIC", L"物理 dst", WS_CHILD | WS_VISIBLE, 156, 144, 64, 18, hwnd, nullptr, inst, nullptr);
        CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | ES_RIGHT, 228, 142, 56, 22, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ED_MAIN_DST)), inst, nullptr);
        CreateWindowW(L"STATIC", L"通道", WS_CHILD | WS_VISIBLE, 296, 144, 40, 18, hwnd, nullptr, inst, nullptr);
        CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | ES_RIGHT, 340, 142, 48, 22, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ED_MAIN_CH)), inst, nullptr);

        CreateWindowW(L"STATIC", L"耳机代理（默认虚拟 Out 127–128）", WS_CHILD | WS_VISIBLE, 12, 174, 400, 18, hwnd, nullptr,
                      inst, nullptr);
        CreateWindowW(L"STATIC", L"虚拟 src", WS_CHILD | WS_VISIBLE, 12, 198, 72, 18, hwnd, nullptr, inst, nullptr);
        CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | ES_RIGHT, 88, 196, 56, 22, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ED_HP_VIRT)), inst, nullptr);
        CreateWindowW(L"STATIC", L"物理 dst", WS_CHILD | WS_VISIBLE, 156, 198, 64, 18, hwnd, nullptr, inst, nullptr);
        CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | ES_RIGHT, 228, 196, 56, 22, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ED_HP_DST)), inst, nullptr);
        CreateWindowW(L"STATIC", L"通道", WS_CHILD | WS_VISIBLE, 296, 198, 40, 18, hwnd, nullptr, inst, nullptr);
        CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL | ES_RIGHT, 340, 196, 48, 22, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_ED_HP_CH)), inst, nullptr);

        CreateWindowW(L"STATIC", L"提示：若设置了同名环境变量（WAB_PROXY_*），其优先级高于此处保存到注册表的值。", WS_CHILD | WS_VISIBLE,
                      12, 228, 456, 36, hwnd, nullptr, inst, nullptr);

        CreateWindowW(L"BUTTON", L"确定", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 268, 278, 88, 30, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDOK)), inst, nullptr);
        CreateWindowW(L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE, 368, 278, 88, 30, hwnd,
                      reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDCANCEL)), inst, nullptr);

        for (HWND ch = GetWindow(hwnd, GW_CHILD); ch != nullptr; ch = GetWindow(ch, GW_HWNDNEXT))
        {
            SendMessageW(ch, WM_SETFONT, reinterpret_cast<WPARAM>(uiFont), TRUE);
        }

        {
            wchar_t rate[64];
            swprintf_s(rate, L"%.1f Hz", pst->displaySampleRate);
            SetWindowTextW(GetDlgItem(hwnd, IDC_TX_SR_VAL), rate);
            wchar_t buf[64];
            swprintf_s(buf, L"%ld", pst->displayBlockFrames);
            SetWindowTextW(GetDlgItem(hwnd, IDC_TX_BUF_VAL), buf);
        }

        setEditLong(hwnd, IDC_ED_MAIN_VIRT, pst->initMainVirt);
        setEditLong(hwnd, IDC_ED_MAIN_DST, pst->initMainDst);
        setEditLong(hwnd, IDC_ED_MAIN_CH, pst->initMainCh);
        setEditLong(hwnd, IDC_ED_HP_VIRT, pst->initHpVirt);
        setEditLong(hwnd, IDC_ED_HP_DST, pst->initHpDst);
        setEditLong(hwnd, IDC_ED_HP_CH, pst->initHpCh);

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
        return 0;
    }
    case WM_COMMAND: {
        if (ps == nullptr)
        {
            ps = reinterpret_cast<PanelState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        const int id = LOWORD(wParam);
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
            long mv = 0;
            long md = 0;
            long mc = 0;
            long hv = 0;
            long hd = 0;
            long hc = 0;
            if (!parseEditLong(GetDlgItem(hwnd, IDC_ED_MAIN_VIRT), 0, kNumOutputs - 1, mv) ||
                !parseEditLong(GetDlgItem(hwnd, IDC_ED_MAIN_DST), 0, 256, md) ||
                !parseEditLong(GetDlgItem(hwnd, IDC_ED_MAIN_CH), 0, kProxyMainChannels, mc) ||
                !parseEditLong(GetDlgItem(hwnd, IDC_ED_HP_VIRT), 0, kNumOutputs - 1, hv) ||
                !parseEditLong(GetDlgItem(hwnd, IDC_ED_HP_DST), 0, 256, hd) ||
                !parseEditLong(GetDlgItem(hwnd, IDC_ED_HP_CH), 0, kProxyHpChannels, hc))
            {
                MessageBoxW(hwnd, L"路由参数无效。请填写整数：主通道数 0–16，耳机通道数 0–2，虚拟起点 0–129。", L"WAB130",
                            MB_OK | MB_ICONWARNING);
                return 0;
            }
            ps->result->driverName = ps->drivers[static_cast<std::size_t>(idx)];
            ps->result->mainVirtStart = mv;
            ps->result->mainHwDstStart = md;
            ps->result->mainChannels = mc;
            ps->result->hpVirtStart = hv;
            ps->result->hpHwDstStart = hd;
            ps->result->hpChannels = hc;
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
        auto* pst = reinterpret_cast<PanelState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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
    ps->displaySampleRate = drv->m_sampleRate;
    ps->displayBlockFrames = drv->m_blockFrames;
    ps->currentDriverName = drv->m_hwDriverName;
    ps->initMainVirt = drv->m_mainVirtStart;
    ps->initMainDst = drv->m_mainHwDstStart;
    ps->initMainCh = drv->m_mainChannels;
    ps->initHpVirt = drv->m_hpVirtStart;
    ps->initHpDst = drv->m_hpHwDstStart;
    ps->initHpCh = drv->m_hpChannels;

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

    const int sw = GetSystemMetrics(SM_CXSCREEN);
    const int sh = GetSystemMetrics(SM_CYSCREEN);
    const int ww = 492;
    const int wh = 360;
    /** 不使用 WS_EX_CONTROLPARENT，避免部分宿主内下拉列表被错误裁剪或无法绘制。 */
    HWND h = CreateWindowExW(WS_EX_DLGMODALFRAME, kClass, L"WAB130 代理输出", WS_POPUP | WS_CAPTION | WS_SYSMENU,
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

    loadProxyRoutingConfig();
    closeHardwareDriver();
    openHardwareDriver();
    if (m_callbacks != nullptr)
    {
        configureHardwareBuffers();
    }
}

} // namespace wab_asio_detail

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

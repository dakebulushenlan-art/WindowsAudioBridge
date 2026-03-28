#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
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
#include "asiolist.h"
#include "combase.h"
#include "iasiodrv.h"

#include "driver/AsioBridgeDriver.h"

namespace wab_asio_detail
{
constexpr long kNumInputs = 130;
constexpr long kNumOutputs = 130;
constexpr long kSharedMaxFrames = 2048;
constexpr long kDefaultProxySrcStart = 0;    // output channel 1
constexpr long kDefaultProxyDstStart = 0;    // hardware out 1
constexpr long kDefaultProxyRouteCount = 12; // first 12 channels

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
        std::string message = "Detected ASIO drivers:\n";
        const long num = m_hostList.asioGetNumDev();
        char name[128] = {};
        for (long i = 0; i < num; ++i)
        {
            m_hostList.asioGetDriverName(static_cast<int>(i), name, static_cast<int>(sizeof(name)));
            message += " - ";
            message += name;
            if (m_hwDriverId == i)
            {
                message += "  [selected]";
            }
            message += "\n";
        }
        message += "\nSet env WAB_PROXY_TARGET=<driver name>";
        message += "\nSet env WAB_PROXY_SRC_START=<0-based virtual out start>";
        message += "\nSet env WAB_PROXY_DST_START=<0-based hardware out start>";
        message += "\nSet env WAB_PROXY_ROUTE_CHANNELS=<channel count>";
        MessageBoxA(nullptr, message.c_str(), "WAB130 Proxy Driver List", MB_OK | MB_ICONINFORMATION);

        if (m_hwDriver != nullptr)
        {
            return m_hwDriver->controlPanel();
        }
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
    void loadProxyRoutingConfig()
    {
        m_proxySrcStart = readEnvLong("WAB_PROXY_SRC_START", kDefaultProxySrcStart);
        m_proxyDstStart = readEnvLong("WAB_PROXY_DST_START", kDefaultProxyDstStart);
        m_proxyRouteCount = readEnvLong("WAB_PROXY_ROUTE_CHANNELS", kDefaultProxyRouteCount);

        if (m_proxySrcStart < 0)
        {
            m_proxySrcStart = 0;
        }
        if (m_proxyDstStart < 0)
        {
            m_proxyDstStart = 0;
        }
        if (m_proxyRouteCount < 1)
        {
            m_proxyRouteCount = 1;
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

        const char* env = std::getenv("WAB_PROXY_TARGET");
        std::string requested = env ? std::string(env) : std::string();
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
        const long requiredOut = m_proxyDstStart + m_proxyRouteCount;
        long activeOut = outCh;
        if (requiredOut > 0)
        {
            activeOut = (requiredOut < outCh) ? requiredOut : outCh;
        }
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
            m_shared.read(m_inputPtrs, static_cast<std::size_t>(m_blockFrames));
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
        if (m_sharedEnabled && m_shared.isReady())
        {
            m_shared.write(m_outputPtrs, static_cast<std::size_t>(m_blockFrames));
        }
        proxyToHardware(doubleBufferIndex);
    }

    void proxyToHardware(long doubleBufferIndex)
    {
        if (!m_proxyReady || !m_proxyRunning)
        {
            return;
        }
        const long availableSrc = kNumOutputs - m_proxySrcStart;
        const long availableDst = m_hwActiveOut - m_proxyDstStart;
        if (availableSrc <= 0 || availableDst <= 0)
        {
            return;
        }
        long routeCount = m_proxyRouteCount;
        if (routeCount > availableSrc)
        {
            routeCount = availableSrc;
        }
        if (routeCount > availableDst)
        {
            routeCount = availableDst;
        }
        if (routeCount <= 0)
        {
            return;
        }

        for (long i = 0; i < routeCount; ++i)
        {
            const long srcCh = m_proxySrcStart + i;
            const long dstCh = m_proxyDstStart + i;

            const float* src = m_outputPtrs[static_cast<std::size_t>(srcCh)];
            if (src == nullptr)
            {
                continue;
            }
            void* dst = m_hwBufferInfos[static_cast<std::size_t>(dstCh)].buffers[doubleBufferIndex == 0 ? 0 : 1];
            if (dst == nullptr)
            {
                continue;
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
                for (long i = 0; i < m_blockFrames; ++i)
                {
                    out[i] = static_cast<int32_t>(clampFloat(src[i]) * 2147483647.0f);
                }
            }
            else if (type == ASIOSTInt24LSB)
            {
                auto* out = static_cast<uint8_t*>(dst);
                for (long i = 0; i < m_blockFrames; ++i)
                {
                    const int32_t v = static_cast<int32_t>(clampFloat(src[i]) * 8388607.0f);
                    out[i * 3 + 0] = static_cast<uint8_t>(v & 0xff);
                    out[i * 3 + 1] = static_cast<uint8_t>((v >> 8) & 0xff);
                    out[i * 3 + 2] = static_cast<uint8_t>((v >> 16) & 0xff);
                }
            }
            else if (type == ASIOSTInt16LSB)
            {
                auto* out = static_cast<int16_t*>(dst);
                for (long i = 0; i < m_blockFrames; ++i)
                {
                    out[i] = static_cast<int16_t>(clampFloat(src[i]) * 32767.0f);
                }
            }
            else
            {
                std::memset(dst, 0, static_cast<std::size_t>(m_blockFrames) * sizeof(float));
            }
        }
    }

private:
    wab::AsioBridgeDriver m_bridge;
    SharedBridgeMemory m_shared;
    bool m_sharedEnabled{false};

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
    long m_proxySrcStart{kDefaultProxySrcStart};
    long m_proxyDstStart{kDefaultProxyDstStart};
    long m_proxyRouteCount{kDefaultProxyRouteCount};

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

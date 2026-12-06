// ============================================================================
//  轻量录屏 ScreenRec
//  - 屏幕录制（GDI 抓屏，可选鼠标指针 / 全部显示器）
//  - 麦克风（输入声音）+ 系统播放声音（WASAPI Loopback）实时混音
//  - Media Foundation 硬件/系统编码 H.264 + AAC，输出单个分片式 MP4（fMP4，断电安全）
//  - 单文件 EXE，不依赖 ffmpeg 等第三方组件
// ============================================================================
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define WINVER 0x0A00
#define UNICODE
#define _UNICODE
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <wmcodecdsp.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiosessiontypes.h>
#include <mmreg.h>

#include <atomic>
#include <mutex>
#include <string>
#include <sstream>
#include <iomanip>
#include <vector>
#include <algorithm>
#include <stdint.h>
#include <cmath>
#include <fstream>

#include <memory>
#include <thread>
#include "muxer.h"

// ---------------------------------------------------------------- 常量补充
#ifndef AUDCLNT_STREAMFLAGS_LOOPBACK
#define AUDCLNT_STREAMFLAGS_LOOPBACK 0x00020000
#endif
#ifndef AUDCLNT_STREAMFLAGS_EVENTCALLBACK
#define AUDCLNT_STREAMFLAGS_EVENTCALLBACK 0x00040000
#endif
#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000
#endif

// Media Foundation 编码器 / 编解码接口（mingw 导入库未导出，本地定义）
static const GUID kCLSID_H264Encoder = {
    0x6ca50344, 0x051a, 0x4ded, {0x97, 0x79, 0xa4, 0x33, 0x05, 0x16, 0x5e, 0x35}};
static const GUID kCLSID_AACEncoder = {
    0x93af0c51, 0x2275, 0x45d2, {0xa3, 0x5b, 0xf2, 0xba, 0x21, 0xca, 0xed, 0x00}};
static const GUID kIID_ICodecAPI = {
    0x901db4c7, 0x31ce, 0x41a2, {0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda}};
static const GUID kAVEncMPVGOPSize = {
    0x95f31b26, 0x95a4, 0x41aa, {0x93, 0x03, 0x24, 0x6a, 0x7f, 0xc6, 0xee, 0xf1}};
static const GUID kAVEncMPVDefaultBPictureCount = {
    0x8d390aac, 0xdc5c, 0x4200, {0xb5, 0x7f, 0x81, 0x4d, 0x04, 0xba, 0xba, 0xb2}};

constexpr int64_t kAudioLagFrames = 2880;   // 音频读取滞后 60ms

static const GUID kSubPCM = {
    0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

// WASAPI 相关 GUID（mingw 导入库未导出，这里本地定义）
static const GUID kIID_IAudioClient = {
    0x1cb9ad4c, 0xdbfa, 0x4c32, {0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2}};
static const GUID kIID_IAudioCaptureClient = {
    0xc8adbd64, 0xe71e, 0x48a0, {0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17}};
static const GUID kCLSID_MMDeviceEnumerator = {
    0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};
static const GUID kIID_IMMDeviceEnumerator = {
    0xa95664d2, 0x9614, 0x4f35, {0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6}};

// ---------------------------------------------------------------- 小工具
static int64_t QpcNow() {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}
static int64_t QpcFreq() {
    LARGE_INTEGER li;
    QueryPerformanceFrequency(&li);
    return li.QuadPart;
}
static inline int16_t Clamp16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}
static inline uint8_t Clamp8(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}
static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string out((size_t)(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &out[0], n, nullptr, nullptr);
    return out;
}

static std::wstring HrStr(HRESULT hr) {
    wchar_t buf[32];
    swprintf(buf, 32, L"0x%08X", (unsigned)hr);
    return buf;
}
static std::wstring FormatHMS(int64_t sec) {
    if (sec < 0) sec = 0;
    std::wstringstream ss;
    ss << std::setfill(L'0') << std::setw(2) << (sec / 3600) << L":"
       << std::setw(2) << ((sec / 60) % 60) << L":" << std::setw(2) << (sec % 60);
    return ss.str();
}

// ============================================================================
//  音频混音器：两条采集流按“绝对采样位置”写入同一个环形缓冲区
//  位置单位 = 48000Hz 下的帧序号，从录制开始时刻算起
// ============================================================================
class Mixer {
public:
    static const int RATE = 48000;
    static const int64_t RING_FRAMES = 262144;      // 约 5.46 秒
    static const int64_t RING_MASK = RING_FRAMES - 1;

    ~Mixer() { if (ring_) free(ring_); }

    bool Init(int64_t startQpc, int64_t freq) {
        startQpc_ = startQpc;
        freq_ = freq > 0 ? freq : 1;
        ring_ = (int32_t*)calloc((size_t)RING_FRAMES * 2, sizeof(int32_t));
        return ring_ != nullptr;
    }

    // 正式开始录制前校准时间轴（此时采集线程尚未启动）
    void ResetClock(int64_t startQpc) {
        std::lock_guard<std::mutex> lk(m_);
        startQpc_ = startQpc;
        readPos_ = 0;
        if (ring_) memset(ring_, 0, sizeof(int32_t) * (size_t)RING_FRAMES * 2);
    }

    // 当前时刻对应的绝对帧位置
    int64_t FramesNow() const {
        int64_t d = QpcNow() - startQpc_;
        if (d < 0) d = 0;
        return d * RATE / freq_;
    }

    // 某一路采集数据写入（立体声 16bit）
    void Add(int64_t pos, const int16_t* data, uint32_t frames) {
        if (!data || frames == 0) return;
        std::lock_guard<std::mutex> lk(m_);
        if (pos < readPos_) {
            int64_t skip = readPos_ - pos;
            if (skip >= (int64_t)frames) return;
            data += skip * 2;
            frames -= (uint32_t)skip;
            pos = readPos_;
        }
        if (pos >= readPos_ + RING_FRAMES - 1024) return;   // 超前太多，丢弃
        for (uint32_t i = 0; i < frames; ++i) {
            int64_t idx = ((pos + (int64_t)i) & RING_MASK) * 2;
            ring_[idx] += data[i * 2];
            ring_[idx + 1] += data[i * 2 + 1];
        }
    }

    // 顺序读取并清零（缺数据的地方自然为静音）
    void Read(int64_t pos, int frames, int16_t* out) {
        std::lock_guard<std::mutex> lk(m_);
        for (int i = 0; i < frames; ++i) {
            int64_t idx = ((pos + i) & RING_MASK) * 2;
            out[i * 2] = Clamp16(ring_[idx]);
            out[i * 2 + 1] = Clamp16(ring_[idx + 1]);
            ring_[idx] = 0;
            ring_[idx + 1] = 0;
        }
        readPos_ = pos + frames;
    }

private:
    std::mutex m_;
    int32_t* ring_ = nullptr;
    int64_t readPos_ = 0;
    int64_t startQpc_ = 0;        // 时间轴起点
    int64_t freq_ = 1;
};

// ============================================================================
//  WASAPI 采集：loopback=true 抓系统播放声音，false 抓麦克风
// ============================================================================
class AudioSource {
public:
    AudioSource() = default;
    ~AudioSource() { Cleanup(); }

    bool Init(bool loopback, Mixer* mixer);
    void Start();
    void SetGate(std::atomic<bool>* g) { gate_ = g; }
    void DiscardPending();
    void StopAndWait();
    bool Ready() const { return ready_; }

private:
    static DWORD WINAPI ThreadProc(LPVOID p);
    void ThreadRun();
    void Cleanup();
    int64_t MapPos(uint64_t qpc, uint32_t frames);

    bool loopback_ = false;
    bool eventMode_ = true;
    bool ready_ = false;
    Mixer* mixer_ = nullptr;
    IMMDeviceEnumerator* devEnum_ = nullptr;
    IAudioClient* client_ = nullptr;
    IAudioCaptureClient* capture_ = nullptr;
    HANDLE ev_ = nullptr;
    HANDLE thread_ = nullptr;
    volatile LONG run_ = 0;
    int64_t anchor_ = INT64_MIN;
    int64_t lastEnd_ = -1;
    std::atomic<bool>* gate_ = nullptr;
    std::vector<int16_t> zeros_;
};

bool AudioSource::Init(bool loopback, Mixer* mixer) {
    loopback_ = loopback;
    mixer_ = mixer;

    HRESULT hr = CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL,
                                  kIID_IMMDeviceEnumerator, (void**)&devEnum_);
    if (FAILED(hr)) return false;

    IMMDevice* dev = nullptr;
    hr = devEnum_->GetDefaultAudioEndpoint(loopback ? eRender : eCapture,
                                           loopback ? eConsole : eCommunications, &dev);
    if (FAILED(hr) && !loopback)
        hr = devEnum_->GetDefaultAudioEndpoint(eCapture, eConsole, &dev);
    if (FAILED(hr) || !dev) return false;

    hr = dev->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr, (void**)&client_);
    dev->Release();
    if (FAILED(hr)) return false;

    WAVEFORMATEXTENSIBLE wf{};
    wf.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    wf.Format.nChannels = 2;
    wf.Format.nSamplesPerSec = Mixer::RATE;
    wf.Format.wBitsPerSample = 16;
    wf.Format.nBlockAlign = 4;
    wf.Format.nAvgBytesPerSec = Mixer::RATE * 4;
    wf.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    wf.Samples.wValidBitsPerSample = 16;
    wf.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    wf.SubFormat = kSubPCM;

    DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                  AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                  AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY |
                  (loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0);

    ev_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!ev_) return false;

    hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1000000, 0,
                             (WAVEFORMATEX*)&wf, nullptr);
    if (FAILED(hr)) {
        // 个别驱动不支持事件驱动，退化为轮询
        eventMode_ = false;
        flags &= ~AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1000000, 0,
                                 (WAVEFORMATEX*)&wf, nullptr);
    }
    if (FAILED(hr)) return false;

    if (eventMode_) {
        hr = client_->SetEventHandle(ev_);
        if (FAILED(hr)) return false;
    }

    hr = client_->GetService(kIID_IAudioCaptureClient, (void**)&capture_);
    if (FAILED(hr)) return false;

    hr = client_->Start();
    if (FAILED(hr)) return false;

    ready_ = true;
    return true;
}

int64_t AudioSource::MapPos(uint64_t qpc, uint32_t frames) {
    int64_t qpcFrames = (int64_t)(qpc * 48 / 10000);   // 100ns -> 48kHz 帧
    int64_t pos;
    if (qpc == 0 && lastEnd_ >= 0) {
        pos = lastEnd_;
    } else {
        if (anchor_ == INT64_MIN)
            anchor_ = mixer_->FramesNow() - qpcFrames;
        pos = qpcFrames + anchor_;
        if (lastEnd_ >= 0 && pos < lastEnd_ - Mixer::RATE) {
            // 位置突然回退（设备重启等），按连续位置修正
            pos = lastEnd_;
            anchor_ = pos - qpcFrames;
        }
    }
    if (pos < 0) pos = 0;
    lastEnd_ = pos + (int64_t)frames;
    return pos;
}

// 丢弃正式开始前已缓存的音频包，避免开头几十毫秒的错位
void AudioSource::DiscardPending() {
    if (!capture_) return;
    UINT32 packet = 0;
    while (SUCCEEDED(capture_->GetNextPacketSize(&packet)) && packet != 0) {
        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        UINT64 qpc = 0;
        if (FAILED(capture_->GetBuffer(&data, &frames, &flags, nullptr, &qpc))) break;
        capture_->ReleaseBuffer(frames);
    }
}

void AudioSource::ThreadRun() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    while (run_) {
        if (eventMode_)
            WaitForSingleObject(ev_, 30);
        else
            Sleep(8);

        while (run_) {
            UINT32 packet = 0;
            if (FAILED(capture_->GetNextPacketSize(&packet)) || packet == 0) break;

            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            UINT64 qpc = 0;
            if (FAILED(capture_->GetBuffer(&data, &frames, &flags, nullptr, &qpc)))
                break;

            if (frames > 0) {
                int64_t pos = MapPos(qpc, frames);
                const bool open = (!gate_ || gate_->load());
                if (open && !(flags & AUDCLNT_BUFFERFLAGS_SILENT) && data) {
                    mixer_->Add(pos, (const int16_t*)data, frames);
                } else {
                    zeros_.assign((size_t)frames * 2, 0);   // 关闭时写静音，保持时间轴对齐
                    mixer_->Add(pos, zeros_.data(), frames);
                }
            }
            capture_->ReleaseBuffer(frames);
        }
    }
    if (client_) client_->Stop();
    CoUninitialize();
}

DWORD WINAPI AudioSource::ThreadProc(LPVOID p) {
    ((AudioSource*)p)->ThreadRun();
    return 0;
}

void AudioSource::Start() {
    if (!ready_ || thread_) return;
    InterlockedExchange(&run_, 1);
    thread_ = CreateThread(nullptr, 0, ThreadProc, this, 0, nullptr);
    if (thread_) SetThreadPriority(thread_, THREAD_PRIORITY_ABOVE_NORMAL);
}

void AudioSource::StopAndWait() {
    if (!thread_) return;
    InterlockedExchange(&run_, 0);
    WaitForSingleObject(thread_, 3000);
    CloseHandle(thread_);
    thread_ = nullptr;
}

void AudioSource::Cleanup() {
    StopAndWait();
    if (capture_) { capture_->Release(); capture_ = nullptr; }
    if (client_) { client_->Release(); client_ = nullptr; }
    if (devEnum_) { devEnum_->Release(); devEnum_ = nullptr; }
    if (ev_) { CloseHandle(ev_); ev_ = nullptr; }
}

// ============================================================================
//  GDI 抓屏
// ============================================================================
class ScreenGrab {
public:
    ~ScreenGrab() { Release(); }

    bool Init(bool allMonitors) {
        Release();
        if (allMonitors) {
            rect_.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
            rect_.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
            rect_.right = rect_.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
            rect_.bottom = rect_.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
        } else {
            rect_.left = 0;
            rect_.top = 0;
            rect_.right = GetSystemMetrics(SM_CXSCREEN);
            rect_.bottom = GetSystemMetrics(SM_CYSCREEN);
        }
        int w = rect_.right - rect_.left;
        int h = rect_.bottom - rect_.top;
        if (w <= 0 || h <= 0) return false;
        w_ = w & ~1;      // H.264 需要偶数尺寸
        h_ = h & ~1;
        if (w_ <= 0 || h_ <= 0) return false;

        screenDC_ = GetDC(nullptr);
        if (!screenDC_) return false;
        memDC_ = CreateCompatibleDC(screenDC_);
        if (!memDC_) return false;

        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = w_;
        bi.bmiHeader.biHeight = h_;       // bottom-up（与 MF RGB32 默认方向一致）
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;

        bmp_ = CreateDIBSection(screenDC_, &bi, DIB_RGB_COLORS, (void**)&bits_,
                                nullptr, 0);
        if (!bmp_ || !bits_) return false;
        SelectObject(memDC_, bmp_);
        return true;
    }

    void Capture(bool drawCursor) {
        if (!memDC_ || !screenDC_) return;
        BitBlt(memDC_, 0, 0, w_, h_, screenDC_, rect_.left, rect_.top, SRCCOPY);
        if (drawCursor) DrawCursor();
    }

    int Width() const { return w_; }
    int Height() const { return h_; }
    BYTE* Bits() { return bits_; }

private:
    void DrawCursor() {
        CURSORINFO ci{};
        ci.cbSize = sizeof(ci);
        if (!GetCursorInfo(&ci) || !(ci.flags & CURSOR_SHOWING)) return;
        ICONINFO ii{};
        if (!GetIconInfo(ci.hCursor, &ii)) return;
        int x = ci.ptScreenPos.x - rect_.left - (int)ii.xHotspot;
        int y = ci.ptScreenPos.y - rect_.top - (int)ii.yHotspot;
        DrawIconEx(memDC_, x, y, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
    }

    void Release() {
        if (memDC_) { DeleteDC(memDC_); memDC_ = nullptr; }
        if (bmp_) { DeleteObject(bmp_); bmp_ = nullptr; }
        if (screenDC_) { ReleaseDC(nullptr, screenDC_); screenDC_ = nullptr; }
        bits_ = nullptr;
        w_ = h_ = 0;
    }

    HDC screenDC_ = nullptr;
    HDC memDC_ = nullptr;
    HBITMAP bmp_ = nullptr;
    BYTE* bits_ = nullptr;
    RECT rect_{};
    int w_ = 0;
    int h_ = 0;
};

// ============================================================================
//  BGRA -> NV12（备用输入格式）
// ============================================================================
static void BGRA2NV12(const BYTE* src, int w, int h, BYTE* dst) {
    BYTE* yplane = dst;
    BYTE* uv = dst + (int64_t)w * h;
    const int stride = w * 4;
    for (int y = 0; y < h; y += 2) {
        const BYTE* s0 = src + (int64_t)(h - 1 - y) * stride;   // 源为 bottom-up
        const BYTE* s1 = s0 - stride;
        BYTE* y0 = yplane + (int64_t)y * w;
        BYTE* y1 = y0 + w;
        BYTE* uvrow = uv + (int64_t)(y / 2) * w;
        for (int x = 0; x < w; x += 2) {
            int b0 = s0[x * 4 + 0], g0 = s0[x * 4 + 1], r0 = s0[x * 4 + 2];
            int b1 = s0[x * 4 + 4], g1 = s0[x * 4 + 5], r1 = s0[x * 4 + 6];
            int b2 = s1[x * 4 + 0], g2 = s1[x * 4 + 1], r2 = s1[x * 4 + 2];
            int b3 = s1[x * 4 + 4], g3 = s1[x * 4 + 5], r3 = s1[x * 4 + 6];
            y0[x]     = Clamp8(((66 * r0 + 129 * g0 + 25 * b0 + 128) >> 8) + 16);
            y0[x + 1] = Clamp8(((66 * r1 + 129 * g1 + 25 * b1 + 128) >> 8) + 16);
            y1[x]     = Clamp8(((66 * r2 + 129 * g2 + 25 * b2 + 128) >> 8) + 16);
            y1[x + 1] = Clamp8(((66 * r3 + 129 * g3 + 25 * b3 + 128) >> 8) + 16);

            int rb = (r0 + r1 + r2 + r3) >> 2;
            int gb = (g0 + g1 + g2 + g3) >> 2;
            int bb = (b0 + b1 + b2 + b3) >> 2;
            uvrow[x] = Clamp8(((-38 * rb - 74 * gb + 112 * bb + 128) >> 8) + 128);
            uvrow[x + 1] = Clamp8(((112 * rb - 94 * gb - 18 * bb + 128) >> 8) + 128);
        }
    }
}

// ============================================================================
//  H.264 / AAC 编码（Media Foundation 编码器）+ 自研 fMP4 封装
//  说明：不使用 MF 的 MP4 容器（SinkWriter），容器完全由 fmp4.h 自己写，
//        每个分片写完立即 flush+fsync，因此断电最多丢掉最后一个分片。
// ============================================================================
struct EncPacket {
    std::vector<uint8_t> data;
    bool sync = false;
};

static void AppendNal(const uint8_t* p, size_t n, std::vector<uint8_t>& out, bool& sync,
                      std::vector<uint8_t>& sps, std::vector<uint8_t>& pps) {
    if (n == 0) return;
    const int type = p[0] & 0x1F;
    if (type == 7) { sps.assign(p, p + n); return; }   // SPS → avcC
    if (type == 8) { pps.assign(p, p + n); return; }   // PPS → avcC
    if (type == 9) return;                             // AUD 丢掉
    if (type == 5) sync = true;
    out.push_back((uint8_t)((n >> 24) & 0xFF));
    out.push_back((uint8_t)((n >> 16) & 0xFF));
    out.push_back((uint8_t)((n >> 8) & 0xFF));
    out.push_back((uint8_t)(n & 0xFF));
    out.insert(out.end(), p, p + n);
}

// Annex B / 长度前缀 码流 → 4 字节长度前缀（AVCC），顺便抓 SPS/PPS
static bool ToAvcc(const uint8_t* p, size_t n, std::vector<uint8_t>& out, bool& sync,
                   std::vector<uint8_t>& sps, std::vector<uint8_t>& pps) {
    out.clear();
    sync = false;
    if (!p || n < 4) return false;
    const bool annexB = (p[0] == 0 && p[1] == 0 && (p[2] == 1 || (p[2] == 0 && p[3] == 1)));
    if (annexB) {
        size_t i = 0;
        while (i + 3 <= n) {
            size_t sc = 0;
            if (p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 1) {
                sc = 3;
            } else if (i + 4 <= n && p[i] == 0 && p[i + 1] == 0 && p[i + 2] == 0 && p[i + 3] == 1) {
                sc = 4;
            } else {
                ++i;
                continue;
            }
            const size_t start = i + sc;
            size_t end = n;
            for (size_t j = start; j + 3 <= n; ++j) {
                if (p[j] == 0 && p[j + 1] == 0 &&
                    (p[j + 2] == 1 || (p[j + 2] == 0 && j + 4 <= n && p[j + 3] == 1))) {
                    end = j;
                    break;
                }
            }
            if (end > start) AppendNal(p + start, end - start, out, sync, sps, pps);
            if (end <= i) break;
            i = end;
        }
        return !out.empty();
    }
    size_t i = 0;
    while (i + 4 <= n) {
        const size_t len = ((size_t)p[i] << 24) | ((size_t)p[i + 1] << 16) |
                           ((size_t)p[i + 2] << 8) | (size_t)p[i + 3];
        i += 4;
        if (len == 0 || i + len > n) break;
        AppendNal(p + i, len, out, sync, sps, pps);
        i += len;
    }
    return !out.empty();
}

static bool MakeSampleWithBuffer(DWORD size, IMFSample** out) {
    *out = nullptr;
    IMFSample* s = nullptr;
    if (FAILED(MFCreateSample(&s))) return false;
    IMFMediaBuffer* b = nullptr;
    if (FAILED(MFCreateMemoryBuffer(size, &b))) { s->Release(); return false; }
    s->AddBuffer(b);
    b->Release();
    *out = s;
    return true;
}

// ---------------------------------------------------------------- H.264
class H264Encoder {
public:
    ~H264Encoder() { Close(); }

    bool Ready() const { return mft_ != nullptr; }
    bool HasParamSets() const { return !sps_.empty() && !pps_.empty(); }
    const std::vector<uint8_t>& Sps() const { return sps_; }
    const std::vector<uint8_t>& Pps() const { return pps_; }
    const std::wstring& LastError() const { return err_; }

    bool Init(int w, int h, int fps, int bitrate, int gop) {
        Close();
        w_ = w; h_ = h; fps_ = fps;
        err_.clear();

        HRESULT hr = CoCreateInstance(kCLSID_H264Encoder, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_IMFTransform, (void**)&mft_);
        if (FAILED(hr) || !mft_) {
            err_ = L"系统没有 H.264 编码器（" + HrStr(hr) + L"）。请确认 mfh264enc.dll 已注册。";
            mft_ = nullptr;
            return false;
        }

        // 关键帧间隔 + 不要 B 帧（必须是 < 输出类型 之前设置）
        ICodecAPI* api = nullptr;
        if (SUCCEEDED(mft_->QueryInterface(kIID_ICodecAPI, (void**)&api)) && api) {
            VARIANT v;
            VariantInit(&v);
            v.vt = VT_UI4;
            v.ulVal = (ULONG)(gop > 0 ? gop : fps * 2);
            api->SetValue(&kAVEncMPVGOPSize, &v);
            v.ulVal = 0;
            api->SetValue(&kAVEncMPVDefaultBPictureCount, &v);
            api->Release();
        }

        IMFMediaType* ot = nullptr;
        if (FAILED(MFCreateMediaType(&ot))) { err_ = L"MFCreateMediaType 失败"; return Fail(); }
        ot->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        ot->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        ot->SetUINT32(MF_MT_AVG_BITRATE, (UINT32)bitrate);
        MFSetAttributeSize(ot, MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
        MFSetAttributeRatio(ot, MF_MT_FRAME_RATE, (UINT32)fps, 1);
        MFSetAttributeRatio(ot, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        ot->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        ot->SetUINT32(MF_MT_MPEG2_PROFILE, 77);   // Main
        hr = mft_->SetOutputType(0, ot, 0);
        ot->Release();
        if (FAILED(hr)) { err_ = L"设置 H.264 输出格式失败 " + HrStr(hr); return Fail(); }

        IMFMediaType* it = nullptr;
        if (FAILED(MFCreateMediaType(&it))) { err_ = L"MFCreateMediaType 失败"; return Fail(); }
        it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        it->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        MFSetAttributeSize(it, MF_MT_FRAME_SIZE, (UINT32)w, (UINT32)h);
        MFSetAttributeRatio(it, MF_MT_FRAME_RATE, (UINT32)fps, 1);
        MFSetAttributeRatio(it, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        it->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        it->SetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32)w);
        hr = mft_->SetInputType(0, it, 0);
        it->Release();
        if (FAILED(hr)) { err_ = L"设置 H.264 输入格式失败 " + HrStr(hr); return Fail(); }

        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }

    // 输入一帧 NV12（w*h*3/2），输出若干 AVCC 包（可能是 0 个，编码器有延迟）
    bool Encode(const uint8_t* nv12, int64_t ts, int64_t dur, std::vector<EncPacket>& out) {
        if (!mft_) return false;
        const DWORD need = (DWORD)((int64_t)w_ * h_ * 3 / 2);
        IMFSample* s = nullptr;
        if (!MakeSampleWithBuffer(need, &s)) { err_ = L"分配输入样本失败"; return false; }
        IMFMediaBuffer* b = nullptr;
        BYTE* dst = nullptr;
        if (FAILED(s->GetBufferByIndex(0, &b)) || FAILED(b->Lock(&dst, nullptr, nullptr))) {
            s->Release();
            err_ = L"锁定输入缓冲失败";
            return false;
        }
        memcpy(dst, nv12, need);
        b->Unlock();
        b->SetCurrentLength(need);
        b->Release();
        s->SetSampleTime(ts);
        s->SetSampleDuration(dur);

        HRESULT hr = mft_->ProcessInput(0, s, 0);
        s->Release();
        if (hr == MF_E_NOTACCEPTING) {
            if (!PullOutput(out)) return false;
            IMFSample* s2 = nullptr;
            if (!MakeSampleWithBuffer(need, &s2)) { err_ = L"分配输入样本失败"; return false; }
            IMFMediaBuffer* b2 = nullptr;
            BYTE* d2 = nullptr;
            if (FAILED(s2->GetBufferByIndex(0, &b2)) || FAILED(b2->Lock(&d2, nullptr, nullptr))) {
                s2->Release();
                err_ = L"锁定输入缓冲失败";
                return false;
            }
            memcpy(d2, nv12, need);
            b2->Unlock();
            b2->SetCurrentLength(need);
            b2->Release();
            s2->SetSampleTime(ts);
            s2->SetSampleDuration(dur);
            hr = mft_->ProcessInput(0, s2, 0);
            s2->Release();
        }
        if (FAILED(hr)) { err_ = L"ProcessInput " + HrStr(hr); return false; }
        return PullOutput(out);
    }

    bool Drain(std::vector<EncPacket>& out) {
        if (!mft_) return true;
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        return PullOutput(out, true);
    }

    void Close() {
        if (mft_) {
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            mft_->Release();
            mft_ = nullptr;
        }
    }

private:
    bool Fail() { Close(); return false; }

    bool PullOutput(std::vector<EncPacket>& out, bool draining = false) {
        for (;;) {
            MFT_OUTPUT_STREAM_INFO si = {};
            HRESULT hr = mft_->GetOutputStreamInfo(0, &si);
            if (FAILED(hr)) { err_ = L"GetOutputStreamInfo " + HrStr(hr); return false; }

            IMFSample* mine = nullptr;
            if (!(si.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
                if (si.cbSize == 0) si.cbSize = (DWORD)((int64_t)w_ * h_ * 3 / 2 + 65536);
                if (!MakeSampleWithBuffer(si.cbSize, &mine)) { err_ = L"分配输出样本失败"; return false; }
            }
            MFT_OUTPUT_DATA_BUFFER odb = {};
            odb.dwStreamID = 0;
            odb.pSample = mine;
            DWORD status = 0;
            hr = mft_->ProcessOutput(0, 1, &odb, &status);

            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                if (mine) mine->Release();
                if (odb.pEvents) odb.pEvents->Release();
                return true;
            }
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (mine) mine->Release();
                if (odb.pEvents) odb.pEvents->Release();
                if (!Renegotiate()) return false;
                continue;
            }
            if (FAILED(hr)) {
                if (mine) mine->Release();
                if (odb.pEvents) odb.pEvents->Release();
                if (draining && hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
                err_ = L"ProcessOutput " + HrStr(hr);
                return false;
            }

            IMFSample* got = odb.pSample ? odb.pSample : mine;
            const bool ok = got ? Convert(got, out) : true;
            if (odb.pSample) odb.pSample->Release();
            if (mine && mine != odb.pSample) mine->Release();
            if (odb.pEvents) odb.pEvents->Release();
            if (!ok) return false;
        }
    }

    bool Renegotiate() {
        IMFMediaType* mt = nullptr;
        HRESULT hr = mft_->GetOutputAvailableType(0, 0, &mt);
        if (FAILED(hr) || !mt) { err_ = L"GetOutputAvailableType " + HrStr(hr); return false; }
        hr = mft_->SetOutputType(0, mt, 0);
        if (FAILED(hr)) { mt->Release(); err_ = L"SetOutputType(new) " + HrStr(hr); return false; }

        // 编码器在此给出 SPS/PPS（Annex B）
        UINT32 blobSize = 0;
        if (SUCCEEDED(mt->GetBlobSize(MF_MT_MPEG_SEQUENCE_HEADER, &blobSize)) && blobSize > 0) {
            std::vector<uint8_t> blob(blobSize);
            UINT32 got = 0;
            if (SUCCEEDED(mt->GetBlob(MF_MT_MPEG_SEQUENCE_HEADER, blob.data(), blobSize, &got)) && got > 0) {
                std::vector<uint8_t> tmp;
                bool sync = false;
                ToAvcc(blob.data(), got, tmp, sync, sps_, pps_);
            }
        }
        mt->Release();
        return true;
    }

    bool Convert(IMFSample* s, std::vector<EncPacket>& out) {
        IMFMediaBuffer* buf = nullptr;
        if (FAILED(s->ConvertToContiguousBuffer(&buf)) || !buf) {
            err_ = L"ConvertToContiguousBuffer 失败";
            return false;
        }
        BYTE* p = nullptr;
        DWORD n = 0;
        if (FAILED(buf->Lock(&p, nullptr, &n))) {
            buf->Release();
            err_ = L"锁定码流缓冲失败";
            return false;
        }
        std::vector<uint8_t> avcc;
        bool sync = false;
        const bool ok = ToAvcc(p, n, avcc, sync, sps_, pps_);
        buf->Unlock();
        buf->Release();
        if (!ok) return true;   // 只有 SPS/PPS 的样本，正常跳过
        EncPacket pk;
        pk.data.swap(avcc);
        pk.sync = sync;
        out.push_back(std::move(pk));
        return true;
    }

    IMFTransform* mft_ = nullptr;
    int w_ = 0, h_ = 0, fps_ = 0;
    std::vector<uint8_t> sps_, pps_;
    std::wstring err_;
};

// ---------------------------------------------------------------- AAC
class AacEncoder {
public:
    ~AacEncoder() { Close(); }
    bool Ready() const { return mft_ != nullptr; }
    const std::wstring& LastError() const { return err_; }

    bool Init(int rate, int channels, int bitrate) {
        Close();
        rate_ = rate;
        ch_ = channels;
        err_.clear();
        HRESULT hr = CoCreateInstance(kCLSID_AACEncoder, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_IMFTransform, (void**)&mft_);
        if (FAILED(hr) || !mft_) {
            err_ = L"系统没有 AAC 编码器（" + HrStr(hr) + L"）。请确认 mfAACEnc.dll 已注册。";
            mft_ = nullptr;
            return false;
        }

        IMFMediaType* ot = nullptr;
        if (FAILED(MFCreateMediaType(&ot))) { err_ = L"MFCreateMediaType 失败"; return Fail(); }
        ot->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        ot->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        ot->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, (UINT32)rate);
        ot->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, (UINT32)channels);
        ot->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        ot->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, (UINT32)(bitrate / 8));
        ot->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);                       // 裸 AAC（无 ADTS）
        ot->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);  // AAC-LC
        ot->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
        hr = mft_->SetOutputType(0, ot, 0);
        ot->Release();
        if (FAILED(hr)) { err_ = L"设置 AAC 输出格式失败 " + HrStr(hr); return Fail(); }

        IMFMediaType* it = nullptr;
        if (FAILED(MFCreateMediaType(&it))) { err_ = L"MFCreateMediaType 失败"; return Fail(); }
        it->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        it->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        it->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, (UINT32)rate);
        it->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, (UINT32)channels);
        it->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        it->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, (UINT32)(channels * 2));
        it->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, (UINT32)(rate * channels * 2));
        hr = mft_->SetInputType(0, it, 0);
        it->Release();
        if (FAILED(hr)) { err_ = L"设置 AAC 输入格式失败 " + HrStr(hr); return Fail(); }

        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return true;
    }

    // frames 固定 1024（AAC 一帧）
    bool Encode(const int16_t* pcm, int frames, int64_t ts, int64_t dur, std::vector<EncPacket>& out) {
        if (!mft_) return false;
        const DWORD bytes = (DWORD)(frames * ch_ * 2);
        IMFSample* s = nullptr;
        if (!MakeSampleWithBuffer(bytes, &s)) { err_ = L"分配音频样本失败"; return false; }
        IMFMediaBuffer* b = nullptr;
        BYTE* dst = nullptr;
        if (FAILED(s->GetBufferByIndex(0, &b)) || FAILED(b->Lock(&dst, nullptr, nullptr))) {
            s->Release();
            err_ = L"锁定音频缓冲失败";
            return false;
        }
        memcpy(dst, pcm, bytes);
        b->Unlock();
        b->SetCurrentLength(bytes);
        b->Release();
        s->SetSampleTime(ts);
        s->SetSampleDuration(dur);

        HRESULT hr = mft_->ProcessInput(0, s, 0);
        s->Release();
        if (hr == MF_E_NOTACCEPTING) {
            if (!PullOutput(out)) return false;
            IMFSample* s2 = nullptr;
            if (!MakeSampleWithBuffer(bytes, &s2)) { err_ = L"分配音频样本失败"; return false; }
            IMFMediaBuffer* b2 = nullptr;
            BYTE* d2 = nullptr;
            if (FAILED(s2->GetBufferByIndex(0, &b2)) || FAILED(b2->Lock(&d2, nullptr, nullptr))) {
                s2->Release();
                err_ = L"锁定音频缓冲失败";
                return false;
            }
            memcpy(d2, pcm, bytes);
            b2->Unlock();
            b2->SetCurrentLength(bytes);
            b2->Release();
            s2->SetSampleTime(ts);
            s2->SetSampleDuration(dur);
            hr = mft_->ProcessInput(0, s2, 0);
            s2->Release();
        }
        if (FAILED(hr)) { err_ = L"ProcessInput(audio) " + HrStr(hr); return false; }
        return PullOutput(out);
    }

    bool Drain(std::vector<EncPacket>& out) {
        if (!mft_) return true;
        mft_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        return PullOutput(out);
    }

    void Close() {
        if (mft_) {
            mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0);
            mft_->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
            mft_->Release();
            mft_ = nullptr;
        }
    }

private:
    bool Fail() { Close(); return false; }

    bool PullOutput(std::vector<EncPacket>& out) {
        for (;;) {
            MFT_OUTPUT_STREAM_INFO si = {};
            HRESULT hr = mft_->GetOutputStreamInfo(0, &si);
            if (FAILED(hr)) { err_ = L"GetOutputStreamInfo " + HrStr(hr); return false; }
            IMFSample* mine = nullptr;
            if (!(si.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)) {
                if (si.cbSize == 0) si.cbSize = 8192;
                if (!MakeSampleWithBuffer(si.cbSize, &mine)) { err_ = L"分配输出样本失败"; return false; }
            }
            MFT_OUTPUT_DATA_BUFFER odb = {};
            odb.dwStreamID = 0;
            odb.pSample = mine;
            DWORD status = 0;
            hr = mft_->ProcessOutput(0, 1, &odb, &status);
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) {
                if (mine) mine->Release();
                if (odb.pEvents) odb.pEvents->Release();
                return true;
            }
            if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
                if (mine) mine->Release();
                if (odb.pEvents) odb.pEvents->Release();
                IMFMediaType* mt = nullptr;
                if (SUCCEEDED(mft_->GetOutputAvailableType(0, 0, &mt)) && mt) {
                    mft_->SetOutputType(0, mt, 0);
                    mt->Release();
                }
                continue;
            }
            if (FAILED(hr)) {
                if (mine) mine->Release();
                if (odb.pEvents) odb.pEvents->Release();
                err_ = L"ProcessOutput(audio) " + HrStr(hr);
                return false;
            }
            IMFSample* got = odb.pSample ? odb.pSample : mine;
            bool ok = true;
            if (got) {
                IMFMediaBuffer* buf = nullptr;
                if (SUCCEEDED(got->ConvertToContiguousBuffer(&buf)) && buf) {
                    BYTE* p = nullptr;
                    DWORD n = 0;
                    if (SUCCEEDED(buf->Lock(&p, nullptr, &n)) && n > 0) {
                        EncPacket pk;
                        pk.data.assign(p, p + n);
                        pk.sync = true;
                        out.push_back(std::move(pk));
                        buf->Unlock();
                    }
                    buf->Release();
                }
            }
            if (odb.pSample) odb.pSample->Release();
            if (mine && mine != odb.pSample) mine->Release();
            if (odb.pEvents) odb.pEvents->Release();
            if (!ok) return false;
        }
    }

    IMFTransform* mft_ = nullptr;
    int rate_ = 48000, ch_ = 2;
    std::wstring err_;
};

// ============================================================================
//  录制器
// ============================================================================
struct RecSettings {
    std::wstring dir;
    int fps = 20;
    int quality = 1;      // 0 流畅 / 1 标准 / 2 高清
    int format = 0;       // 0 mp4(分片) 1 mp4 2 mov 3 mkv 4 flv
    bool mic = true;
    bool sys = true;
    bool cursor = true;
    bool allMonitors = false;
};

static const wchar_t* kFormatExt[] = {L".mp4", L".mp4", L".mov", L".mkv", L".flv"};
static const wchar_t* kFormatName[] = {L"mp4（分片）", L"mp4", L"mov", L"mkv", L"flv"};
static const wchar_t* kFormatMenu[] = {L"mp4（分片·断电安全）", L"mp4（索引写在结尾）",
                                       L"mov", L"mkv（抗断电）", L"flv"};

class Recorder {
public:
    ~Recorder() {
        if (thread_) {
            stopReq_ = true;
            WaitForSingleObject(thread_, 10000);
            CloseHandle(thread_);
        }
    }

    bool Start(const RecSettings& s) {
        cfg_ = s;
        freq_ = QpcFreq();
        startQpc_ = QpcNow();
        running_ = true;
        thread_ = CreateThread(nullptr, 0, Proc, this, 0, nullptr);
        if (!thread_) running_ = false;
        return thread_ != nullptr;
    }

    void RequestStop() { stopReq_ = true; }
    void SetLive(bool mic, bool sys, bool cursor) {
        micOn_ = mic; sysOn_ = sys; cursorOn_ = cursor;
    }

    void Wait() {
        if (thread_) {
            WaitForSingleObject(thread_, 10000);
            CloseHandle(thread_);
            thread_ = nullptr;
        }
    }

    bool Finished() const { return finished_; }
    std::wstring Error() { std::lock_guard<std::mutex> lk(stMutex_); return err_; }
    std::wstring Warning() { std::lock_guard<std::mutex> lk(stMutex_); return warn_; }
    std::wstring CurrentFile() { std::lock_guard<std::mutex> lk(stMutex_); return curFile_; }
    int Width() const { return w_; }
    int Height() const { return h_; }
    int Fps() const { return cfg_.fps; }
    int64_t ElapsedSeconds() const {
        int64_t d = QpcNow() - startQpc_;
        return d > 0 ? d / freq_ : 0;
    }
    const RecSettings& Settings() const { return cfg_; }

private:
    static DWORD WINAPI Proc(LPVOID p) { ((Recorder*)p)->Run(); return 0; }
    void Run();
    bool OpenFile();
    bool WriteVideoFrame(int64_t ts, int64_t dur);
    bool WriteAudioBlock(int64_t absFrame, int validFrames);
    bool FlushAudioTo(int64_t untilAbsFrame);
    void SetError(const std::wstring& s) { std::lock_guard<std::mutex> lk(stMutex_); err_ = s; }
    void AddWarn(const std::wstring& s) {
        std::lock_guard<std::mutex> lk(stMutex_);
        if (!warn_.empty()) warn_ += L"；";
        warn_ += s;
    }
    void SetStatus(const std::wstring& s) { std::lock_guard<std::mutex> lk(stMutex_); status_ = s; }

    int64_t NowTicks() const { return (QpcNow() - mediaStartQpc_) * 10000000LL / freq_; }
    int64_t TicksToFrames(int64_t t) const { return t * 48 / 10000; }
    int64_t FramesToTicks(int64_t f) const { return f * 10000 / 48; }
    int64_t SegStartAbs() const { return 0; }
    int64_t SegEndAbs() const { return INT64_MAX / 4; }   // 单文件，无上限

    RecSettings cfg_;
    Mixer mixer_;
    AudioSource sysSrc_;
    AudioSource micSrc_;
    ScreenGrab grab_;
    H264Encoder venc_;
    AacEncoder aenc_;
    std::unique_ptr<IMuxWriter> mux_;
    std::vector<BYTE> nv12_;
    std::atomic<bool> micOn_{true}, sysOn_{true}, cursorOn_{true};

    std::atomic<bool> stopReq_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> finished_{false};
    HANDLE thread_ = nullptr;

    int64_t startQpc_ = 0;        // 界面计时用
    int64_t mediaStartQpc_ = 0;   // 音视频时间轴起点（初始化完成后）
    int64_t freq_ = 1;
    bool hasAudio_ = false;
    std::atomic<int> w_{0}, h_{0};

    int64_t audioPos_ = 0;
    int frameIdx_ = 0;
    int bitrate_ = 0;
    int fmt_ = 0;
    int64_t lastVidTs_ = -1;

    std::mutex stMutex_;
    std::wstring err_, warn_, curFile_, status_;
};

bool Recorder::OpenFile() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    std::wstring dir = cfg_.dir;
    if (dir.empty()) return false;

    const int fmt = (cfg_.format >= 0 && cfg_.format <= 4) ? cfg_.format : 0;
    std::wstringstream name;
    name << dir << L"\\ScreenRec_" << std::setfill(L'0')
         << std::setw(4) << st.wYear << std::setw(2) << st.wMonth
         << std::setw(2) << st.wDay << L"_"
         << std::setw(2) << st.wHour << std::setw(2) << st.wMinute
         << std::setw(2) << st.wSecond << kFormatExt[fmt];
    std::wstring path = name.str();

    MuxParams mp;
    mp.path = WideToUtf8(path);
    mp.w = w_;
    mp.h = h_;
    mp.fps = cfg_.fps;
    mp.hasAudio = hasAudio_;
    mp.format = (MuxFormat)fmt;

    mux_.reset(CreateMuxWriter(mp.format));
    if (!mux_ || !mux_->Open(mp)) {
        SetError(L"无法创建录像文件：" + path + L"\n请检查保存目录是否可写、磁盘空间是否充足。");
        return false;
    }
    fmt_ = fmt;
    {
        std::lock_guard<std::mutex> lk(stMutex_);
        curFile_ = path;
    }
    return true;
}

bool Recorder::WriteVideoFrame(int64_t ts, int64_t dur) {
    if (nv12_.empty()) nv12_.resize((size_t)w_ * h_ * 3 / 2);
    BGRA2NV12(grab_.Bits(), w_, h_, nv12_.data());

    std::vector<EncPacket> pkts;
    if (!venc_.Encode(nv12_.data(), ts, dur, pkts)) {
        SetError(L"视频编码失败：" + venc_.LastError());
        return false;
    }
    uint32_t vdur = 0;
    if (lastVidTs_ >= 0 && ts > lastVidTs_) vdur = (uint32_t)(ts - lastVidTs_);
    lastVidTs_ = ts;

    for (const auto& p : pkts) {
        if (venc_.HasParamSets()) {
            mux_->SetParamSets(venc_.Sps().data(), venc_.Sps().size(),
                               venc_.Pps().data(), venc_.Pps().size());
        }
        if (!mux_->AddVideo(p.data.data(), p.data.size(), p.sync, vdur)) {
            SetError(L"写入录像文件失败（视频）。");
            return false;
        }
    }
    return true;
}

// 固定编码 1024 帧（不足部分补静音），validFrames <= 1024
bool Recorder::WriteAudioBlock(int64_t absFrame, int validFrames) {
    if (validFrames < 0) validFrames = 0;
    if (validFrames > 1024) validFrames = 1024;
    int16_t buf[2048] = {};
    if (validFrames > 0) mixer_.Read(absFrame, validFrames, buf);

    const int64_t ts = absFrame * 10000000LL / Mixer::RATE;
    const int64_t dur = 1024LL * 10000000LL / Mixer::RATE;
    std::vector<EncPacket> pkts;
    if (!aenc_.Encode(buf, 1024, ts, dur, pkts)) {
        SetError(L"音频编码失败：" + aenc_.LastError());
        return false;
    }
    for (const auto& p : pkts) {
        if (!mux_->AddAudio(p.data.data(), p.data.size())) {
            SetError(L"写入录像文件失败（音频）。");
            return false;
        }
    }
    return true;
}

bool Recorder::FlushAudioTo(int64_t untilAbsFrame) {
    if (!hasAudio_) return true;
    int64_t end = SegEndAbs();
    if (untilAbsFrame > end) untilAbsFrame = end;
    while (untilAbsFrame - audioPos_ >= 1024) {
        if (!WriteAudioBlock(audioPos_, 1024)) return false;
        audioPos_ += 1024;
    }
    return true;
}

void Recorder::Run() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);

    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        SetError(L"无法初始化系统视频编码组件（Media Foundation）。");
        goto cleanup;
    }

    if (!grab_.Init(cfg_.allMonitors)) {
        SetError(L"无法获取屏幕画面。");
        MFShutdown();
        goto cleanup;
    }
    w_ = grab_.Width();
    h_ = grab_.Height();

    mediaStartQpc_ = QpcNow();
    if (!mixer_.Init(mediaStartQpc_, freq_)) {
        SetError(L"内存不足，无法初始化音频混音缓冲。");
        MFShutdown();
        goto cleanup;
    }

    sysSrc_.Init(true, &mixer_);
    if (!sysSrc_.Ready()) AddWarn(L"系统声音不可用（未检测到播放设备）");
    micSrc_.Init(false, &mixer_);
    if (!micSrc_.Ready()) AddWarn(L"麦克风不可用（未检测到录音设备）");

    micOn_ = cfg_.mic;
    sysOn_ = cfg_.sys;
    cursorOn_ = cfg_.cursor;
    sysSrc_.SetGate(&sysOn_);
    micSrc_.SetGate(&micOn_);
    hasAudio_ = sysSrc_.Ready() || micSrc_.Ready();

    {
        double bpp = cfg_.quality == 0 ? 0.06 : (cfg_.quality == 1 ? 0.10 : 0.15);
        int64_t br = (int64_t)w_ * h_ * cfg_.fps * bpp;
        if (br < 1200000) br = 1200000;
        if (br > 25000000) br = 25000000;
        bitrate_ = (int)br;
    }

    frameIdx_ = 0;
    lastVidTs_ = -1;
    audioPos_ = 0;

    if (hasAudio_) {
        if (!aenc_.Init(Mixer::RATE, 2, 192000)) {
            AddWarn(L"AAC 编码器不可用，本次不录声音");
            hasAudio_ = false;
        }
    }
    if (!venc_.Init(w_, h_, cfg_.fps, bitrate_, cfg_.fps)) {
        SetError(L"无法初始化 H.264 编码器。\n" + venc_.LastError());
        MFShutdown();
        goto cleanup;
    }
    if (!OpenFile()) {
        MFShutdown();
        goto cleanup;
    }

    mediaStartQpc_ = QpcNow();
    mixer_.ResetClock(mediaStartQpc_);

    if (sysSrc_.Ready()) { sysSrc_.DiscardPending(); sysSrc_.Start(); }
    if (micSrc_.Ready()) { micSrc_.DiscardPending(); micSrc_.Start(); }

    SetStatus(L"正在录制");
    {
        bool stopping = false;
        int64_t stopAt = 0;
        int64_t lastFlush = 0;
        int64_t framePeriod = 10000000LL / cfg_.fps;

        while (true) {
            int64_t now = NowTicks();
            if (stopReq_ && !stopping) {
                stopping = true;
                stopAt = now;
            }

            int64_t segCur = now;
            int64_t segEndAbs = SegEndAbs();

            // ---------------- 音频 ----------------
            int64_t audioUntil;
            int64_t realFrames = TicksToFrames(now);
            if (!stopping) {
                audioUntil = realFrames - kAudioLagFrames;   // 留 60ms 采集延迟
            } else {
                int64_t settled = TicksToFrames(stopAt) + 14400;   // 停止后等 300ms
                audioUntil = (realFrames < settled) ? realFrames - kAudioLagFrames
                                                   : TicksToFrames(stopAt);
            }
            if (audioUntil > segEndAbs) audioUntil = segEndAbs;
            if (audioUntil < audioPos_) audioUntil = audioPos_;
            if (audioUntil - audioPos_ > Mixer::RATE * 5)
                audioPos_ = audioUntil - 4800;             // 系统休眠等大跳变

            if (hasAudio_ && !FlushAudioTo(audioUntil)) break;

            // ---------------- 视频 ----------------
            int64_t vidLimit = segCur;
            if (stopping && stopAt < vidLimit) vidLimit = stopAt;
            if (vidLimit < 0) vidLimit = 0;

            if ((int64_t)frameIdx_ * framePeriod + 3000000 < vidLimit)
                frameIdx_ = (int)(vidLimit / framePeriod);   // 卡顿后跳帧

            while ((int64_t)frameIdx_ * framePeriod <= vidLimit) {
                grab_.Capture(cursorOn_.load());
                int64_t ts = (int64_t)frameIdx_ * framePeriod;
                if (!WriteVideoFrame(ts, framePeriod)) goto loopEnd;
                frameIdx_++;
            }

            // ---------------- 周期落盘 ----------------
            if (now - lastFlush > 10000000LL) {
                mux_->Flush();
                lastFlush = now;
            }

            // ---------------- 停止判定 ----------------
            if (stopping) {
                int64_t settled = TicksToFrames(stopAt) + 14400;
                int64_t want = std::min<int64_t>(TicksToFrames(stopAt), segEndAbs);
                if (realFrames >= settled && audioPos_ >= want) break;
            }

            Sleep(2);
        }
    loopEnd:;
    }

cleanup:
    // 收尾：先把音频写完，再停采集
    {
        int64_t endAbs = SegEndAbs();
        int64_t finalAbs = std::min<int64_t>(TicksToFrames(NowTicks()), endAbs);
        if (hasAudio_) {
            FlushAudioTo(finalAbs);
            const int64_t tail = finalAbs - audioPos_;
            if (tail > 0 && tail < 1024) WriteAudioBlock(audioPos_, (int)tail);
            audioPos_ = finalAbs;
        }
    }
    sysSrc_.StopAndWait();
    micSrc_.StopAndWait();
    {
        std::vector<EncPacket> pkts;
        if (venc_.Ready()) {
            venc_.Drain(pkts);
            for (const auto& p : pkts) {
                if (venc_.HasParamSets())
                    mux_->SetParamSets(venc_.Sps().data(), venc_.Sps().size(),
                                       venc_.Pps().data(), venc_.Pps().size());
                mux_->AddVideo(p.data.data(), p.data.size(), p.sync);
            }
            pkts.clear();
        }
        if (aenc_.Ready()) {
            aenc_.Drain(pkts);
            for (const auto& p : pkts) mux_->AddAudio(p.data.data(), p.data.size());
        }
        venc_.Close();
        aenc_.Close();
        if (mux_) mux_->Finish();
    }

    SetStatus(L"已停止");

    MFShutdown();
    CoUninitialize();
    SetThreadExecutionState(ES_CONTINUOUS);
    finished_ = true;
    running_ = false;
}

// ============================================================================
//  界面
// ============================================================================
static const int HOTKEY_ID = 0xB001;

enum {
    IDC_EDIT_DIR = 1001,
    IDC_BTN_BROWSE,
    IDC_CMB_FPS,
    IDC_CMB_QUAL,
    IDC_CHK_MIC,
    IDC_CHK_SYS,
    IDC_CHK_CURSOR,
    IDC_CHK_ALL,
    IDC_CMB_FORMAT,
    IDC_CMB_HOTKEY,
    IDC_BTN_FORMAT,
    IDC_BTN_FPS,
    IDC_BTN_QUAL,
    IDC_BTN_HOTKEY,
    IDC_BTN_START,
    IDC_BTN_OPEN,
    IDC_STATIC_STATUS,
    IDC_STATIC_HINT
};

static void RepairRecentFiles(const std::wstring& dir);

static HWND g_hwnd = nullptr;
static HWND g_edDir = nullptr, g_chkMic = nullptr, g_chkSys = nullptr;
static HWND g_btnFormat = nullptr, g_btnFps = nullptr, g_btnQual = nullptr, g_btnHotkey = nullptr;
static int g_selFps = 2, g_selQual = 1, g_selFormat = 0, g_selHotkey = 3;

static const COLORREF kBg     = RGB(22, 22, 26);
static const COLORREF kCard   = RGB(32, 32, 38);
static const COLORREF kField  = RGB(25, 25, 30);
static const COLORREF kText   = RGB(236, 236, 240);
static const COLORREF kDim    = RGB(148, 148, 160);
static const COLORREF kAccent = RGB(254, 44, 85);
static const COLORREF kBorder = RGB(58, 58, 68);
static HBRUSH g_brBg = nullptr, g_brCard = nullptr, g_brField = nullptr;
static HFONT g_fontB = nullptr;
static HWND g_chkCursor = nullptr, g_chkAll = nullptr;
static HWND g_btnStart = nullptr, g_btnOpen = nullptr, g_staticStatus = nullptr;
static HFONT g_font = nullptr;
static Recorder* g_rec = nullptr;
static std::wstring g_lastMessage;
static std::wstring g_defaultDir;
static const int g_fpsList[5] = {10, 15, 20, 25, 30};
static int g_savedFps = 20;
static int g_savedQual = 1;
static bool g_savedMic = true, g_savedSys = true, g_savedCursor = true, g_savedAll = false;
static int g_savedFormat = 0;
static int g_savedHotkey = VK_F9;
static const int kHotkeyVk[7] = {VK_F6, VK_F7, VK_F8, VK_F9, VK_F10, VK_F11, VK_F12};
static const wchar_t* kHotkeyName[7] = {L"F6", L"F7", L"F8", L"F9", L"F10", L"F11", L"F12"};

static int Dpi() {
    HDC dc = GetDC(nullptr);
    int dpi = GetDeviceCaps(dc, LOGPIXELSY);
    ReleaseDC(nullptr, dc);
    if (dpi <= 0) dpi = 96;
    return dpi;
}
static int PS(int v) { return MulDiv(v, Dpi(), 96); }

static void FillRound(HDC dc, const RECT& r, int rad, COLORREF fill, COLORREF border) {
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, 1, border);
    HGDIOBJ ob = SelectObject(dc, br), op = SelectObject(dc, pen);
    RoundRect(dc, r.left, r.top, r.right, r.bottom, rad, rad);
    SelectObject(dc, ob); SelectObject(dc, op);
    DeleteObject(br); DeleteObject(pen);
}

static bool IsCheckCtl(HWND h) {
    return h == g_chkMic || h == g_chkSys || h == g_chkCursor || h == g_chkAll;
}
static bool InCard(int id) {
    return id == IDC_BTN_BROWSE || id == IDC_BTN_FORMAT || id == IDC_BTN_FPS
        || id == IDC_BTN_QUAL || id == IDC_BTN_HOTKEY;
}

static void UseDarkTitleBar(HWND hwnd) {
    HMODULE dll = LoadLibraryW(L"dwmapi.dll");
    if (!dll) return;
    typedef HRESULT(WINAPI* PFN)(HWND, DWORD, LPCVOID, DWORD);
    PFN fn = (PFN)GetProcAddress(dll, "DwmSetWindowAttribute");
    if (fn) {
        BOOL on = TRUE;
        if (FAILED(fn(hwnd, 20, &on, sizeof(on)))) fn(hwnd, 19, &on, sizeof(on));
    }
    FreeLibrary(dll);
}

static bool g_micOn = true, g_sysOn = true, g_curOn = true, g_allOn = false;

static bool IsChecked(HWND h) {
    if (h == g_chkMic) return g_micOn;
    if (h == g_chkSys) return g_sysOn;
    if (h == g_chkCursor) return g_curOn;
    if (h == g_chkAll) return g_allOn;
    return false;
}
static void SetChecked(HWND h, bool on) {
    if (h == g_chkMic) g_micOn = on;
    else if (h == g_chkSys) g_sysOn = on;
    else if (h == g_chkCursor) g_curOn = on;
    else if (h == g_chkAll) g_allOn = on;
}

static std::wstring GetText(HWND h) {
    wchar_t buf[1024] = {0};
    GetWindowTextW(h, buf, 1024);
    return buf;
}

static std::wstring SettingsPath() {
    wchar_t appdata[MAX_PATH] = {0};
    GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
    if (!appdata[0]) return L"ScreenRec_settings.ini";
    std::wstring dir = std::wstring(appdata) + L"\\ScreenRec";
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    return dir + L"\\settings.ini";
}

static void LoadSettings() {
    const std::wstring ini = SettingsPath();
    wchar_t buf[MAX_PATH] = {0};
    GetPrivateProfileStringW(L"save", L"dir", L"", buf, MAX_PATH, ini.c_str());
    if (buf[0]) g_defaultDir = buf;
    int fps = (int)GetPrivateProfileIntW(L"rec", L"fps", 20, ini.c_str());
    int qual = (int)GetPrivateProfileIntW(L"rec", L"quality", 1, ini.c_str());
    g_savedFps = (fps == 10 || fps == 15 || fps == 20 || fps == 25 || fps == 30) ? fps : 20;
    g_savedQual = (qual >= 0 && qual <= 2) ? qual : 1;
    g_savedMic = GetPrivateProfileIntW(L"rec", L"mic", 1, ini.c_str()) != 0;
    g_savedSys = GetPrivateProfileIntW(L"rec", L"sys", 1, ini.c_str()) != 0;
    g_savedCursor = GetPrivateProfileIntW(L"rec", L"cursor", 1, ini.c_str()) != 0;
    g_savedAll = GetPrivateProfileIntW(L"rec", L"all", 0, ini.c_str()) != 0;
    g_savedFormat = (int)GetPrivateProfileIntW(L"rec", L"format", 0, ini.c_str());
    if (g_savedFormat < 0 || g_savedFormat > 4) g_savedFormat = 0;
    g_savedHotkey = (int)GetPrivateProfileIntW(L"rec", L"hotkey", VK_F9, ini.c_str());
    g_selFormat = g_savedFormat;
    g_selQual = g_savedQual;
    g_selFps = 2;
    for (int i = 0; i < 5; ++i) if (g_fpsList[i] == g_savedFps) g_selFps = i;
    g_selHotkey = 3;
    for (int i = 0; i < 7; ++i) if (kHotkeyVk[i] == g_savedHotkey) g_selHotkey = i;
}

static void SaveSettings() {
    const std::wstring ini = SettingsPath();
    if (g_edDir) WritePrivateProfileStringW(L"save", L"dir", GetText(g_edDir).c_str(), ini.c_str());
    wchar_t b[32];
    wsprintfW(b, L"%d", g_fpsList[(g_selFps >= 0 && g_selFps < 5) ? g_selFps : 2]);
    WritePrivateProfileStringW(L"rec", L"fps", b, ini.c_str());
    wsprintfW(b, L"%d", g_selQual < 0 ? 1 : g_selQual);
    WritePrivateProfileStringW(L"rec", L"quality", b, ini.c_str());
    WritePrivateProfileStringW(L"rec", L"mic", IsChecked(g_chkMic) ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"rec", L"sys", IsChecked(g_chkSys) ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"rec", L"cursor", IsChecked(g_chkCursor) ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"rec", L"all", IsChecked(g_chkAll) ? L"1" : L"0", ini.c_str());
    wsprintfW(b, L"%d", (g_selFormat >= 0 && g_selFormat <= 4) ? g_selFormat : 0);
    WritePrivateProfileStringW(L"rec", L"format", b, ini.c_str());
    wsprintfW(b, L"%d", kHotkeyVk[(g_selHotkey >= 0 && g_selHotkey <= 6) ? g_selHotkey : 3]);
    WritePrivateProfileStringW(L"rec", L"hotkey", b, ini.c_str());
}

static void SetDefaultDir() {
    wchar_t profile[MAX_PATH] = {0};
    GetEnvironmentVariableW(L"USERPROFILE", profile, MAX_PATH);
    if (profile[0]) {
        g_defaultDir = std::wstring(profile) + L"\\Videos\\ScreenRec";
    } else {
        g_defaultDir = L"ScreenRec";
    }
}

static std::wstring HotkeyLabel() {
    const int sel = (g_selHotkey >= 0 && g_selHotkey <= 6) ? g_selHotkey : 3;
    return kHotkeyName[sel];
}

static void RefreshSelectorText() {
    if (g_btnFormat) SetWindowTextW(g_btnFormat, (std::wstring(kFormatName[g_selFormat]) + L"  ▾").c_str());
    if (g_btnFps) { wchar_t b[16]; wsprintfW(b, L"%d  ▾", g_fpsList[g_selFps]); SetWindowTextW(g_btnFps, b); }
    if (g_btnQual) { const wchar_t* q[3] = {L"流畅  ▾", L"标准  ▾", L"高清  ▾"}; SetWindowTextW(g_btnQual, q[g_selQual]); }
    if (g_btnHotkey) SetWindowTextW(g_btnHotkey, (std::wstring(kHotkeyName[g_selHotkey]) + L"  ▾").c_str());
}

static std::wstring ButtonText(const wchar_t* act) {
    return std::wstring(act) + L"（" + HotkeyLabel() + L"）";
}

static void SetStartButtonText() {
    if (g_btnStart) SetWindowTextW(g_btnStart, ButtonText(L"开始录制").c_str());
}

static void RebindHotkey() {
    UnregisterHotKey(g_hwnd, HOTKEY_ID);
    g_savedHotkey = kHotkeyVk[(g_selHotkey >= 0 && g_selHotkey <= 6) ? g_selHotkey : 3];
    if (!RegisterHotKey(g_hwnd, HOTKEY_ID, 0, g_savedHotkey))
        MessageBoxW(g_hwnd, L"该快捷键被其他程序占用，请换一个。", L"快捷键冲突", MB_ICONWARNING);
    SetStartButtonText();
}

static void PickFromMenu(HWND btn, const wchar_t* const* items, int n, int* sel,
                         void (*onChange)()) {
    if (!btn || !IsWindowEnabled(btn)) return;
    RECT r{};
    GetWindowRect(btn, &r);
    HMENU m = CreatePopupMenu();
    for (int i = 0; i < n; ++i)
        AppendMenuW(m, MF_STRING | (i == *sel ? MF_CHECKED : 0), 100 + i, items[i]);
    SetForegroundWindow(g_hwnd);
    const int cmd = (int)TrackPopupMenu(m, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN,
                                         r.left, r.bottom + 2, 0, g_hwnd, nullptr);
    DestroyMenu(m);
    if (cmd >= 100 && cmd < 100 + n) {
        *sel = cmd - 100;
        RefreshSelectorText();
        if (onChange) onChange();
    }
}

static void OnFormatChanged();

static void BuildUI(HWND hwnd) {
    const int W = PS(560), H = PS(430);
    g_font = CreateFontW(-PS(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                         DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                         CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                         L"Microsoft YaHei UI");
    g_fontB = CreateFontW(-PS(15), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                          CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                          L"Microsoft YaHei UI");
    if (!g_brBg) g_brBg = CreateSolidBrush(kBg);
    if (!g_brCard) g_brCard = CreateSolidBrush(kCard);
    if (!g_brField) g_brField = CreateSolidBrush(kField);

    auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style,
                  int x, int y, int w, int h, int id) -> HWND {
        HWND hCtl = CreateWindowExW(0, cls, text, style | WS_CHILD | WS_VISIBLE,
                                    PS(x), PS(y), PS(w), PS(h), hwnd, (HMENU)(INT_PTR)id,
                                    GetModuleHandleW(nullptr), nullptr);
        SendMessageW(hCtl, WM_SETFONT, (WPARAM)g_font, TRUE);
        return hCtl;
    };

    // 第 1 行：保存位置
    mk(L"STATIC", L"保存位置", SS_LEFT, 34, 60, 64, 20, -1);
    g_edDir = mk(L"EDIT", L"", WS_BORDER | ES_AUTOHSCROLL, 104, 55, 330, 28, IDC_EDIT_DIR);
    mk(L"BUTTON", L"浏览", BS_OWNERDRAW | WS_TABSTOP, 444, 54, 84, 30, IDC_BTN_BROWSE);

    // 第 2 行：格式 / 帧率 / 画质
    mk(L"STATIC", L"录制格式", SS_LEFT, 34, 102, 64, 20, -1);
    g_btnFormat = mk(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 104, 94, 180, 30, IDC_BTN_FORMAT);
    mk(L"STATIC", L"帧率", SS_LEFT, 300, 102, 34, 20, -1);
    g_btnFps = mk(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 336, 94, 62, 30, IDC_BTN_FPS);
    mk(L"STATIC", L"画质", SS_LEFT, 412, 102, 34, 20, -1);
    g_btnQual = mk(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 448, 94, 78, 30, IDC_BTN_QUAL);

    // 第 3 行：音轨
    mk(L"STATIC", L"音轨", SS_LEFT, 34, 142, 34, 20, -1);
    g_chkSys = mk(L"BUTTON", L"系统声音", BS_OWNERDRAW | WS_TABSTOP, 76, 138, 96, 24, IDC_CHK_SYS);
    g_chkMic = mk(L"BUTTON", L"麦克风", BS_OWNERDRAW | WS_TABSTOP, 178, 138, 82, 24, IDC_CHK_MIC);
    g_chkCursor = mk(L"BUTTON", L"鼠标指针", BS_OWNERDRAW | WS_TABSTOP, 266, 138, 94, 24, IDC_CHK_CURSOR);
    g_chkAll = mk(L"BUTTON", L"全部显示器", BS_OWNERDRAW | WS_TABSTOP, 366, 138, 108, 24, IDC_CHK_ALL);

    // 第 4 行：快捷键
    mk(L"STATIC", L"快捷键", SS_LEFT, 34, 180, 54, 20, -1);
    g_btnHotkey = mk(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, 104, 174, 72, 28, IDC_BTN_HOTKEY);
    mk(L"STATIC", L"开始 / 停止都用这个键", SS_LEFT, 186, 180, 220, 20, -1);

    SetChecked(g_chkMic, g_savedMic);
    SetChecked(g_chkSys, g_savedSys);
    SetChecked(g_chkCursor, g_savedCursor);
    SetChecked(g_chkAll, g_savedAll);
    InvalidateRect(g_chkMic, nullptr, TRUE);
    InvalidateRect(g_chkSys, nullptr, TRUE);
    InvalidateRect(g_chkCursor, nullptr, TRUE);
    InvalidateRect(g_chkAll, nullptr, TRUE);
    RefreshSelectorText();

    g_btnStart = mk(L"BUTTON", ButtonText(L"开始录制").c_str(), BS_OWNERDRAW | WS_TABSTOP,
                    34, 232, 232, 50, IDC_BTN_START);
    g_btnOpen = mk(L"BUTTON", L"打开保存文件夹", BS_OWNERDRAW | WS_TABSTOP,
                   280, 232, 232, 50, IDC_BTN_OPEN);

    g_staticStatus = mk(L"STATIC", L"", SS_LEFT, 34, 296, 492, 96, IDC_STATIC_STATUS);
    mk(L"STATIC", L"提示：每秒落盘，断电最多丢最后 1 秒；mp4 / mov / flv 则可能整段打不开。",
       SS_LEFT, 34, 400, 500, 20, IDC_STATIC_HINT);

    SetWindowTextW(g_edDir, g_defaultDir.c_str());
    wchar_t buf[600];
    std::wstringstream ss;
    ss << L"就绪：保存位置默认在“视频\\ScreenRec”，可自行修改。\r\n"
       << L"采集：屏幕画面 + 麦克风 + 系统播放声音，输出单个断电安全 MP4。";
    wcsncpy(buf, ss.str().c_str(), 599);
    buf[599] = 0;
    SetWindowTextW(g_staticStatus, buf);

    OnFormatChanged();
    (void)W; (void)H;
}

static void OnFormatChanged() {
    int fs = g_selFormat;
    if (fs < 0 || fs > 4) fs = 0;
    std::wstring tip;
    if (fs == 0)
        tip = L"提示：录制中每秒落盘、每片自带索引；断电/蓝屏重启后照样能播，最多丢最后 1 秒。";
    else if (fs == 3)
        tip = L"提示：mkv 结构抗断电，中断后一般仍可播放（播放器会提示文件未正常结束）。";
    else
        tip = L"提示：mp4/mov/flv 的索引在停止时统一写入；录制中断电，文件可能无法播放。";
    SetWindowTextW(GetDlgItem(g_hwnd, IDC_STATIC_HINT), tip.c_str());
}

static void EnableConfig(bool enable) {
    EnableWindow(g_edDir, enable);
    EnableWindow(GetDlgItem(g_hwnd, IDC_BTN_BROWSE), enable);
    EnableWindow(g_btnFps, enable);
    EnableWindow(g_btnQual, enable);
    EnableWindow(g_chkMic, TRUE);      // 音轨随时可切
    EnableWindow(g_chkSys, TRUE);
    EnableWindow(g_chkCursor, TRUE);
    EnableWindow(g_chkAll, enable);
    EnableWindow(g_btnFormat, enable);
    EnableWindow(g_btnHotkey, enable);
}

static void ShowStatus(const std::wstring& s) {
    SetWindowTextW(g_staticStatus, s.c_str());
}

static volatile bool g_stopping = false;
static bool g_closeAfterStop = false;
static bool g_stopByError = false;

static void FinishStop() {
    if (!g_rec) { g_stopping = false; return; }
    std::wstring err = g_rec->Error();
    std::wstring dir = g_rec->Settings().dir;
    int64_t sec = g_rec->ElapsedSeconds();
    delete g_rec;
    g_rec = nullptr;

    KillTimer(g_hwnd, 1);
    EnableConfig(true);
    EnableWindow(g_btnStart, TRUE);
    SetStartButtonText();
    g_stopping = false;

    std::wstringstream ss;
    if (!err.empty()) {
        ss << L"录制已停止（出现错误）：\r\n" << err;
        MessageBoxW(g_hwnd, err.c_str(), L"录制出错", MB_ICONERROR);
    } else {
        ss << L"录制完成：时长 " << FormatHMS(sec) << L"。\r\n保存位置：" << dir;
        if (g_stopByError) ss << L"\r\n（因异常提前结束）";
    }
    g_lastMessage = ss.str();
    ShowStatus(g_lastMessage);
    if (g_closeAfterStop) { g_closeAfterStop = false; DestroyWindow(g_hwnd); }
}

static void StopRecording(bool byError) {
    if (!g_rec || g_stopping) return;
    g_stopping = true;
    g_stopByError = byError;
    g_rec->RequestStop();
    ShowStatus(L"正在收尾保存（把最后 1 秒写入磁盘）…");
    SetWindowTextW(g_btnStart, L"正在保存…");
    EnableWindow(g_btnStart, FALSE);
    Recorder* rec = g_rec;
    std::thread([rec]() {
        rec->Wait();
        PostMessageW(g_hwnd, WM_APP + 1, 0, 0);
    }).detach();
}

static void StartRecording() {
    std::wstring dir = GetText(g_edDir);
    // 去掉首尾空格与引号
    while (!dir.empty() && (dir.front() == L' ' || dir.front() == L'"'))
        dir.erase(dir.begin());
    while (!dir.empty() && (dir.back() == L' ' || dir.back() == L'"'))
        dir.pop_back();
    if (dir.empty()) {
        MessageBoxW(g_hwnd, L"请先选择保存文件夹。", L"提示", MB_ICONINFORMATION);
        return;
    }
    if (SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr) != ERROR_SUCCESS &&
        GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES) {
        MessageBoxW(g_hwnd, L"无法创建保存文件夹，请检查路径。", L"提示", MB_ICONERROR);
        return;
    }

    SaveSettings();

    RecSettings s;
    s.dir = dir;
    int fpss[] = {10, 15, 20, 25, 30};
    int fi = g_selFps;
    s.fps = fpss[fi < 0 ? 2 : fi];
    s.quality = g_selQual < 0 ? 1 : g_selQual;
    if (s.quality < 0) s.quality = 1;
    s.mic = IsChecked(g_chkMic);
    s.sys = IsChecked(g_chkSys);
    s.cursor = IsChecked(g_chkCursor);
    s.allMonitors = IsChecked(g_chkAll);
    s.format = (g_selFormat >= 0 && g_selFormat <= 4) ? g_selFormat : 0;

    g_rec = new Recorder();
    if (!g_rec->Start(s)) {
        delete g_rec;
        g_rec = nullptr;
        MessageBoxW(g_hwnd, L"无法启动录制线程。", L"错误", MB_ICONERROR);
        return;
    }

    EnableConfig(false);
    SetWindowTextW(g_btnStart, L"停止录制（F9）");
    SetTimer(g_hwnd, 1, 300, nullptr);
    ShowStatus(L"正在准备录制…");

    SetWindowPos(g_hwnd, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

static void ToggleRecording() {
    if (g_rec) StopRecording(false);
    else StartRecording();
}

static void UpdateStatus() {
    if (!g_rec) return;
    std::wstring err = g_rec->Error();
    if (!err.empty()) {
        StopRecording(true);
        return;
    }
    if (g_rec->Finished()) {
        StopRecording(false);
        return;
    }

    int64_t sec = g_rec->ElapsedSeconds();
    int wpx = g_rec->Width(), hpx = g_rec->Height();
    int fps = g_rec->Fps();
    std::wstring file = g_rec->CurrentFile();
    std::wstring warn = g_rec->Warning();

    std::wstringstream ss;
    ss << L"● 正在录制   " << FormatHMS(sec) << L"\r\n";
    if (wpx > 0)
        ss << wpx << L"×" << hpx << L" ｜ " << fps
           << L" fps ｜ 单文件 fMP4\r\n";
    else
        ss << L"正在打开编码器…\r\n";
    if (!file.empty()) ss << L"文件：" << file << L"\r\n";
    if (!warn.empty()) ss << L"注意：" << warn;
    ShowStatus(ss.str());
}

static void BrowseDir() {
    BROWSEINFOW bi{};
    bi.hwndOwner = g_hwnd;
    bi.lpszTitle = L"选择录像保存文件夹";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_USENEWUI;
    LPITEMIDLIST pidl = SHBrowseForFolderW(&bi);
    if (pidl) {
        wchar_t path[MAX_PATH] = {0};
        if (SHGetPathFromIDListW(pidl, path)) SetWindowTextW(g_edDir, path);
        CoTaskMemFree(pidl);
    }
}

static void OpenFolder() {
    std::wstring dir = GetText(g_edDir);
    if (dir.empty()) return;
    ShellExecuteW(g_hwnd, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE:
        g_hwnd = hwnd;
        SetDefaultDir();
        LoadSettings();
        RepairRecentFiles(g_defaultDir);
        BuildUI(hwnd);
        UseDarkTitleBar(hwnd);
        RegisterHotKey(hwnd, HOTKEY_ID, 0, g_savedHotkey);
        return 0;

    case WM_ERASEBKGND: {
        RECT rc; GetClientRect(hwnd, &rc);
        FillRect((HDC)wp, &rc, g_brBg);
        return 1;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        FillRect(dc, &rc, g_brBg);
        RECT card{PS(14), PS(12), rc.right - PS(14), PS(214)};
        FillRound(dc, card, PS(14), kCard, kBorder);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, kText);
        HFONT old = (HFONT)SelectObject(dc, g_fontB ? g_fontB : g_font);
        RECT tr{PS(34), PS(22), PS(300), PS(46)};
        DrawTextW(dc, L"录像设置", -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SetTextColor(dc, kDim);
        SelectObject(dc, g_font);
        RECT vr{rc.right - PS(220), PS(22), rc.right - PS(34), PS(46)};
        DrawTextW(dc, L"ScreenRec · 本地录制", -1, &vr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, old);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)wp;
        HWND h = (HWND)lp;
        if (h == g_staticStatus || GetDlgCtrlID(h) == IDC_STATIC_HINT) {
            SetTextColor(dc, kDim);
            SetBkColor(dc, kBg);
            return (LRESULT)g_brBg;
        }
        SetTextColor(dc, kText);
        SetBkColor(dc, kCard);
        return (LRESULT)g_brCard;
    }

    case WM_CTLCOLOREDIT: {
        HDC dc = (HDC)wp;
        SetTextColor(dc, kText);
        SetBkColor(dc, kField);
        return (LRESULT)g_brField;
    }

    case WM_DRAWITEM: {
        LPDRAWITEMSTRUCT d = (LPDRAWITEMSTRUCT)lp;
        if (!d || d->CtlType != ODT_BUTTON) break;
        wchar_t txt[128] = {0};
        GetWindowTextW(d->hwndItem, txt, 128);
        const RECT r = d->rcItem;
        const bool pressed = (d->itemState & ODS_SELECTED) != 0;
        const bool disabled = (d->itemState & ODS_DISABLED) != 0;
        SetBkMode(d->hDC, TRANSPARENT);

        if (IsCheckCtl(d->hwndItem)) {
            FillRect(d->hDC, &r, g_brCard);
            const int s = PS(16);
            RECT b{r.left + PS(2), r.top + (r.bottom - r.top - s) / 2,
                   r.left + PS(2) + s, r.top + (r.bottom - r.top - s) / 2 + s};
            const bool on = IsChecked(d->hwndItem);
            if (on) {
                FillRound(d->hDC, b, PS(4), kAccent, kAccent);
                HPEN pen = CreatePen(PS_SOLID, PS(2), RGB(255, 255, 255));
                HGDIOBJ op = SelectObject(d->hDC, pen);
                MoveToEx(d->hDC, b.left + PS(4), b.top + PS(8), nullptr);
                LineTo(d->hDC, b.left + PS(7), b.top + PS(12));
                LineTo(d->hDC, b.left + PS(13), b.top + PS(4));
                SelectObject(d->hDC, op);
                DeleteObject(pen);
            } else {
                FillRound(d->hDC, b, PS(4), kField, kBorder);
            }
            SetTextColor(d->hDC, disabled ? kDim : kText);
            RECT tr{r.left + PS(24), r.top, r.right, r.bottom};
            DrawTextW(d->hDC, txt, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            return TRUE;
        }

        const bool primary = (d->CtlID == IDC_BTN_START);
        FillRect(d->hDC, &r, InCard(d->CtlID) ? g_brCard : g_brBg);
        COLORREF fill;
        if (primary)
            fill = pressed ? RGB(214, 36, 72) : kAccent;
        else
            fill = pressed ? RGB(58, 58, 68) : RGB(44, 44, 54);
        FillRound(d->hDC, r, PS(10), fill, primary ? fill : kBorder);
        SetTextColor(d->hDC, primary ? RGB(255, 255, 255) : (disabled ? kDim : kText));
        HFONT old = (HFONT)SelectObject(d->hDC, primary ? g_fontB : g_font);
        DrawTextW(d->hDC, txt, -1, (RECT*)&r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(d->hDC, old);
        return TRUE;
    }

    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IDC_BTN_BROWSE: BrowseDir(); break;
        case IDC_BTN_START: ToggleRecording(); break;
        case IDC_BTN_OPEN: OpenFolder(); break;
        case IDC_BTN_FORMAT:
            PickFromMenu(g_btnFormat, kFormatMenu, 5, &g_selFormat, OnFormatChanged);
            break;
        case IDC_BTN_FPS: {
            static const wchar_t* kFpsName[5] = {L"10 帧/秒", L"15 帧/秒", L"20 帧/秒", L"25 帧/秒", L"30 帧/秒"};
            PickFromMenu(g_btnFps, kFpsName, 5, &g_selFps, nullptr);
            break;
        }
        case IDC_BTN_QUAL: {
            static const wchar_t* kQualName[3] = {L"流畅（文件小）", L"标准", L"高清"};
            PickFromMenu(g_btnQual, kQualName, 3, &g_selQual, nullptr);
            break;
        }
        case IDC_BTN_HOTKEY:
            PickFromMenu(g_btnHotkey, kHotkeyName, 7, &g_selHotkey, RebindHotkey);
            break;
        case IDC_CHK_SYS: case IDC_CHK_MIC: case IDC_CHK_CURSOR: case IDC_CHK_ALL: {
            HWND h = (HWND)lp;
            if (HIWORD(wp) == BN_CLICKED && h) {
                SetChecked(h, !IsChecked(h));
                InvalidateRect(h, nullptr, TRUE);
                if (g_rec) g_rec->SetLive(g_micOn, g_sysOn, g_curOn);
            }
            break;
        }
        }
        return 0;

    case WM_APP + 1:
        FinishStop();
        return 0;

    case WM_HOTKEY:
        if (wp == HOTKEY_ID) ToggleRecording();
        return 0;

    case WM_TIMER:
        if (wp == 1) UpdateStatus();
        return 0;

    case WM_CLOSE:
        if (g_rec) {
            g_closeAfterStop = true;
            StopRecording(false);
            return 0;
        }
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        SaveSettings();
        UnregisterHotKey(hwnd, HOTKEY_ID);
        if (g_font) { DeleteObject(g_font); g_font = nullptr; }
        if (g_fontB) { DeleteObject(g_fontB); g_fontB = nullptr; }
        if (g_brBg) { DeleteObject(g_brBg); g_brBg = nullptr; }
        if (g_brCard) { DeleteObject(g_brCard); g_brCard = nullptr; }
        if (g_brField) { DeleteObject(g_brField); g_brField = nullptr; }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}


// ============================================================================
//  自检模式：不抓屏、不采集音频，用合成画面/音频验证 MP4 编码链路
//  用法：ScreenRec.exe --selftest
//  结果写入 %TEMP%\ScreenRec_selftest.log，退出码 0 成功
// ============================================================================
static int RunSelfTest() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        std::ofstream log("C:\\ScreenRec_selftest_error.txt");
        log << "MFStartup failed\n";
        CoUninitialize();
        return 1;
    }

    wchar_t tempDir[MAX_PATH] = {0};
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring path = std::wstring(tempDir) + L"ScreenRec_selftest.mp4";
    std::wstring logPath = std::wstring(tempDir) + L"ScreenRec_selftest.log";

    const int W = 1280, H = 720, FPS = 20, SEC = 5;
    const int64_t frameDur = 10000000LL / FPS;

    H264Encoder venc;
    AacEncoder aenc;
    Fmp4Muxer mux;

    std::ofstream log(logPath.c_str());
    if (!venc.Init(W, H, FPS, 4000000, FPS)) {
        log << "h264-init=fail\n";
        std::wstring e = venc.LastError();
        log << "error-utf16:";
        for (wchar_t c : e) log << (int)c << ",";
        log << "\n";
        log.close();
        MFShutdown();
        CoUninitialize();
        return 2;
    }
    const bool aok = aenc.Init(Mixer::RATE, 2, 192000);
    log << "aac-init=" << (aok ? "ok" : "fail") << "\n";

    mux.SetFragmentFrames(FPS);
    const int need = WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string u8(need > 1 ? (size_t)need : 1, '\0');
    if (need > 1) WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, &u8[0], need, nullptr, nullptr);
    if (!mux.Open(u8.c_str(), W, H, FPS, aok)) {
        log << "mux-open=fail\n";
        log.close();
        MFShutdown();
        CoUninitialize();
        return 2;
    }

    std::vector<BYTE> bgra((size_t)W * H * 4);
    std::vector<BYTE> nv12((size_t)W * H * 3 / 2);
    std::vector<EncPacket> pkts;
    bool writeOk = true;
    double phase = 0.0;
    int64_t audioPos = 0;

    for (int i = 0; i < FPS * SEC && writeOk; ++i) {
        const uint32_t color = 0xFF000000u |
            ((uint32_t)(40 + (i * 3) % 120) << 16) |
            ((uint32_t)(80 + (i * 5) % 120) << 8) |
            (uint32_t)(120 + (i * 7) % 100);
        for (int y = 0; y < H; ++y) {
            uint32_t* row = (uint32_t*)(bgra.data() + (size_t)y * W * 4);
            for (int x = 0; x < W; ++x) row[x] = color;
        }
        const int bx = (i * 25) % (W - 240);
        const int by = (i * 15) % (H - 200);
        for (int y = by; y < by + 180; ++y) {
            uint32_t* row = (uint32_t*)(bgra.data() + (size_t)y * W * 4);
            for (int x = bx; x < bx + 220; ++x) row[x] = 0xFFFFFFFFu;
        }
        BGRA2NV12(bgra.data(), W, H, nv12.data());

        pkts.clear();
        if (!venc.Encode(nv12.data(), (int64_t)i * frameDur, frameDur, pkts)) {
            log << "encode-video=fail\n";
            writeOk = false;
            break;
        }
        for (const auto& p : pkts) {
            if (!mux.HasParamSets() && venc.HasParamSets())
                mux.SetParamSets(venc.Sps().data(), venc.Sps().size(),
                                 venc.Pps().data(), venc.Pps().size());
            if (!mux.AddVideo(p.data.data(), p.data.size(), p.sync)) writeOk = false;
        }

        // 每个视频帧 50ms → 2.4 个 AAC 块，这里按 1024 帧补齐
        if (aok) {
            const int64_t until = (int64_t)(i + 1) * 2400;
            while (audioPos + 1024 <= until) {
                int16_t pcm[2048];
                for (int n = 0; n < 1024; ++n) {
                    const int16_t v = (int16_t)(12000 * sin(phase));
                    phase += 2.0 * 3.14159265358979 * 440.0 / 48000.0;
                    if (phase > 6.28318530717959) phase -= 6.28318530717959;
                    pcm[n * 2] = v;
                    pcm[n * 2 + 1] = v;
                }
                pkts.clear();
                if (!aenc.Encode(pcm, 1024, audioPos * 10000000LL / Mixer::RATE,
                                 1024LL * 10000000LL / Mixer::RATE, pkts)) {
                    log << "encode-audio=fail\n";
                    writeOk = false;
                    break;
                }
                for (const auto& p : pkts) mux.AddAudio(p.data.data(), p.data.size());
                audioPos += 1024;
            }
        }
    }

    pkts.clear();
    if (venc.Ready()) {
        venc.Drain(pkts);
        for (const auto& p : pkts) {
            if (!mux.HasParamSets() && venc.HasParamSets())
                mux.SetParamSets(venc.Sps().data(), venc.Sps().size(),
                                 venc.Pps().data(), venc.Pps().size());
            mux.AddVideo(p.data.data(), p.data.size(), p.sync);
        }
    }
    pkts.clear();
    if (aenc.Ready()) {
        aenc.Drain(pkts);
        for (const auto& p : pkts) mux.AddAudio(p.data.data(), p.data.size());
    }
    venc.Close();
    aenc.Close();
    const uint64_t written = mux.BytesWritten();
    const bool finished = mux.Finish();

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    const BOOL got = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad);
    const int64_t size = got ? (((int64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow) : -1;

    const bool pass = writeOk && finished && size > 50000;
    log << "write=" << (writeOk ? "ok" : "fail") << "\n";
    log << "finish=" << (finished ? "ok" : "fail") << "\n";
    log << "size=" << size << " bytes-written=" << written << "\n";
    log << "result=" << (pass ? 0 : 3) << "\n";
    log << "file-utf16:";
    for (wchar_t c : path) log << (int)c << ",";
    log << "\n";
    log.close();

    MFShutdown();
    CoUninitialize();
    return pass ? 0 : 3;
}

// ============================================================================
//  断电残余修复：扫描顶层 box，把写到一半的尾部截掉
// ============================================================================
static bool RepairTruncatedMp4(const std::wstring& path, bool* repaired) {
    if (repaired) *repaired = false;
    {
        FILE* f = _wfopen(path.c_str(), L"rb");
        if (!f) return false;
        char head[65536];
        size_t n = fread(head, 1, sizeof(head), f);
        fclose(f);
        bool isFrag = false;
        for (size_t i = 0; i + 4 <= n; ++i)
            if (!memcmp(head + i, "mvex", 4)) { isFrag = true; break; }
        if (!isFrag) return false;   // 不是本程序的 fMP4
    }
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(h, &sz)) { CloseHandle(h); return false; }

    int64_t pos = 0;
    const int64_t total = sz.QuadPart;
    int64_t lastMoof = -1;
    bool bad = false;
    while (pos + 8 <= total) {
        BYTE hdr[16];
        LARGE_INTEGER off{};
        off.QuadPart = pos;
        if (!SetFilePointerEx(h, off, nullptr, FILE_BEGIN)) { bad = true; break; }
        DWORD got = 0;
        if (!ReadFile(h, hdr, 8, &got, nullptr) || got != 8) { bad = true; break; }
        uint64_t boxSize = ((uint64_t)hdr[0] << 24) | ((uint64_t)hdr[1] << 16) |
                           ((uint64_t)hdr[2] << 8) | hdr[3];
        for (int i = 4; i < 8; ++i) {
            if (hdr[i] < 0x20 || hdr[i] > 0x7E) { bad = true; break; }
        }
        if (bad) break;
        if (hdr[4] == 'm' && hdr[5] == 'o' && hdr[6] == 'o' && hdr[7] == 'f') lastMoof = pos;
        if (boxSize == 1) {
            if (!ReadFile(h, hdr + 8, 8, &got, nullptr) || got != 8) { bad = true; break; }
            boxSize = 0;
            for (int i = 0; i < 8; ++i) boxSize = (boxSize << 8) | hdr[8 + i];
        }
        if (boxSize == 0) { pos = total; break; }   // 延伸到文件尾，合法
        if (boxSize < 8) { bad = true; break; }
        if (pos + (int64_t)boxSize > total) { bad = true; break; }
        pos += (int64_t)boxSize;
    }
    if (!bad && pos >= total) { CloseHandle(h); return true; }   // 完好

    int64_t cutPos = pos;
    if (lastMoof >= 0 && lastMoof <= pos) cutPos = lastMoof;   // 整个丢掉写了一半的分片

    LARGE_INTEGER cut{};
    cut.QuadPart = cutPos;
    bool ok = SetFilePointerEx(h, cut, nullptr, FILE_BEGIN) != 0 &&
              SetEndOfFile(h) != 0;
    CloseHandle(h);
    if (ok && repaired) *repaired = true;
    return ok;
}

// 启动时修复保存目录里最近几天写到一半的文件
static void RepairRecentFiles(const std::wstring& dir);

static void RepairRecentFiles(const std::wstring& dir) {
    if (dir.empty()) return;
    WIN32_FIND_DATAW fd{};
    std::wstring pat = dir + L"\\ScreenRec_*.mp4";
    HANDLE hf = FindFirstFileW(pat.c_str(), &fd);
    if (hf == INVALID_HANDLE_VALUE) return;
    int n = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (fd.nFileSizeLow == 0 && fd.nFileSizeHigh == 0) continue;
        bool fixed = false;
        RepairTruncatedMp4(dir + L"\\" + fd.cFileName, &fixed);
        if (++n >= 30) break;
    } while (FindNextFileW(hf, &fd));
    FindClose(hf);
}

// 自动录制（无界面）：ScreenRec.exe --autorecord <秒> <输出目录>
// 用于验证"抓屏 + 声音 + 编码 + 封装"整条链路，结果写入 <输出目录>\autorecord.log
static int RunAutoRecord(int sec, const std::wstring& dir, int fmt) {
    if (sec < 1) sec = 1;
    if (sec > 600) sec = 600;
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    RecSettings s;
    s.dir = dir;
    s.fps = 20;
    s.quality = 1;
    s.mic = true;
    s.sys = true;
    s.cursor = true;
    s.allMonitors = false;
    s.format = (fmt >= 0 && fmt <= 4) ? fmt : 0;

    std::ofstream log(WideToUtf8(dir + L"\\autorecord.log").c_str());
    Recorder* r = new Recorder();
    if (!r->Start(s)) {
        log << "start=fail\n";
        log.close();
        delete r;
        CoUninitialize();
        return 2;
    }
    for (int i = 0; i < sec * 20; ++i) {
        Sleep(50);
        if (r->Finished()) break;
    }
    r->RequestStop();
    r->Wait();

    const std::wstring err = r->Error();
    const std::wstring warn = r->Warning();
    const std::wstring file = r->CurrentFile();
    const int64_t dur = r->ElapsedSeconds();
    delete r;
    CoUninitialize();

    log << "seconds=" << dur << "\n";
    log << "error-utf16=";
    for (wchar_t c : err) log << (int)c << ",";
    log << "\nwarning-utf16=";
    for (wchar_t c : warn) log << (int)c << ",";
    log << "\nfile-utf16=";
    for (wchar_t c : file) log << (int)c << ",";
    log << "\n";
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!file.empty() && GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &fad)) {
        log << "size=" << (((int64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow) << "\n";
    }
    log << "result=" << (err.empty() ? 0 : 3) << "\n";
    log.close();
    return err.empty() ? 0 : 3;
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int) {
    const std::wstring cmd = GetCommandLineW();
    if (wcsstr(cmd.c_str(), L"--selftest")) return RunSelfTest();
    if (wcsstr(cmd.c_str(), L"--autorecord")) {
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(cmd.c_str(), &argc);
        if (!argv || argc < 3) { if (argv) LocalFree(argv); return 2; }
        const int sec = _wtoi(argv[2]);
        std::wstring dir = (argc >= 4) ? argv[3] : L"";
        const int fmt = (argc >= 5) ? _wtoi(argv[4]) : 0;
        LocalFree(argv);
        return RunAutoRecord(sec, dir, fmt);
    }
    if (wcsstr(cmd.c_str(), L"--repair")) {
        // --repair <文件> ：把断电写到一半的尾部截掉
        int argc = 0;
        LPWSTR* argv = CommandLineToArgvW(cmd.c_str(), &argc);
        bool fixed = false;
        bool ok = false;
        if (argv && argc >= 3) ok = RepairTruncatedMp4(argv[2], &fixed);
        if (argv) LocalFree(argv);
        if (!ok) return 2;
        return fixed ? 0 : 1;
    }
    SetProcessDPIAware();
    InitCommonControls();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(hInst, MAKEINTRESOURCEW(101));
    wc.hIconSm = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(101), IMAGE_ICON, 16, 16, 0);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"ScreenRecWnd";
    RegisterClassExW(&wc);

    RECT rc{0, 0, PS(560), PS(430)};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX & ~WS_THICKFRAME, FALSE);
    int ww = rc.right - rc.left;
    int wh = rc.bottom - rc.top;
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"轻量录屏 · 单文件 MP4",
                                WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX & ~WS_THICKFRAME,
                                CW_USEDEFAULT, CW_USEDEFAULT, ww, wh,
                                nullptr, nullptr, hInst, nullptr);
    if (!hwnd) return 1;

    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

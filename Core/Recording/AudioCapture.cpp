#include "AudioCapture.h"

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <atomic>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>
#include <cstdio>
#include <cwchar>

namespace gupt {
namespace core {
namespace recording {

// Local copies of the GUIDs so no extra import library is needed.
static const CLSID kClsidMMDeviceEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const IID kIidIMMDeviceEnumerator   = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const IID kIidIAudioClient          = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
static const IID kIidIAudioCaptureClient   = {0xC8ADBD64, 0xE71E, 0x48A0, {0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17}};

namespace {

const size_t kMaxQueued  = AudioCapture::kSampleRate * 2 * 3 / 10;   // 300 ms of interleaved samples
const size_t kTrimTarget = AudioCapture::kSampleRate * 2 * 15 / 100; // trim down to 150 ms

struct Source {
    std::thread th;
    std::atomic<bool> run{false};
    std::atomic<int> state{0};          // 0 = starting, 1 = running, -1 = failed
    std::mutex m;
    std::deque<int16_t> q;
    std::string err;
};

template <typename T> void Rel(T*& p) { if (p) { p->Release(); p = nullptr; } }

std::string HrText(const char* what, HRESULT hr) {
    char b[160];
    if (hr == E_ACCESSDENIED || hr == static_cast<HRESULT>(0x80070005))
        snprintf(b, sizeof(b), "%s blocked by Windows privacy settings", what);
    else if (hr == static_cast<HRESULT>(0x80070490) /*E_NOTFOUND*/)
        snprintf(b, sizeof(b), "%s: no device found", what);
    else
        snprintf(b, sizeof(b), "%s unavailable (0x%08lX)", what, static_cast<unsigned long>(hr));
    return b;
}

void CaptureThread(Source* s, bool loopback) {
    const char* name = loopback ? "System audio" : "Microphone";
    const HRESULT com = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(com)) {
        { std::lock_guard<std::mutex> lk(s->m); s->err = HrText(name, com); }
        s->state = -1; return;
    }
    // Multimedia is the playback route used by most applications; capture uses
    // the console default. Reopen on device changes or WASAPI invalidation.
    const EDataFlow flow = loopback ? eRender : eCapture;
    const ERole role = loopback ? eMultimedia : eConsole;
    while (s->run) {
        IMMDeviceEnumerator* en = nullptr; IMMDevice* dev = nullptr;
        IAudioClient* ac = nullptr; IAudioCaptureClient* cc = nullptr;
        LPWSTR activeId = nullptr;
        HRESULT hr = CoCreateInstance(kClsidMMDeviceEnumerator, nullptr, CLSCTX_ALL, kIidIMMDeviceEnumerator, reinterpret_cast<void**>(&en));
        if (SUCCEEDED(hr)) hr = en->GetDefaultAudioEndpoint(flow, role, &dev);
        if (SUCCEEDED(hr)) hr = dev->GetId(&activeId);
        if (SUCCEEDED(hr)) hr = dev->Activate(kIidIAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&ac));
        if (SUCCEEDED(hr)) {
            WAVEFORMATEX f = {};
            f.wFormatTag = WAVE_FORMAT_PCM; f.nChannels = 2; f.nSamplesPerSec = AudioCapture::kSampleRate;
            f.wBitsPerSample = 16; f.nBlockAlign = 4; f.nAvgBytesPerSec = AudioCapture::kSampleRate * 4;
            DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY | (loopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0);
            hr = ac->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 2000000, 0, &f, nullptr);
        }
        if (SUCCEEDED(hr)) hr = ac->GetService(kIidIAudioCaptureClient, reinterpret_cast<void**>(&cc));
        if (SUCCEEDED(hr)) hr = ac->Start();

        if (FAILED(hr)) {
            { std::lock_guard<std::mutex> lk(s->m); s->err = HrText(name, hr); s->q.clear(); }
            s->state = -1;
        } else {
            { std::lock_guard<std::mutex> lk(s->m); s->err.clear(); s->q.clear(); }
            s->state = 1;
            uint64_t nextCheck = GetTickCount64() + 750;
            while (s->run) {
                Sleep(10);
                if (GetTickCount64() >= nextCheck) {
                    nextCheck = GetTickCount64() + 750;
                    IMMDevice* latest = nullptr; LPWSTR latestId = nullptr;
                    HRESULT check = en->GetDefaultAudioEndpoint(flow, role, &latest);
                    if (SUCCEEDED(check)) check = latest->GetId(&latestId);
                    bool changed = FAILED(check) || !latestId || !activeId || wcscmp(latestId, activeId) != 0;
                    if (latestId) CoTaskMemFree(latestId);
                    Rel(latest);
                    if (changed) break;
                }
                UINT32 packet = 0;
                bool failed = false;
                while (s->run) {
                    hr = cc->GetNextPacketSize(&packet);
                    if (FAILED(hr)) { failed = true; break; }
                    if (!packet) break;
                    BYTE* data = nullptr; UINT32 frames = 0; DWORD fl = 0;
                    hr = cc->GetBuffer(&data, &frames, &fl, nullptr, nullptr);
                    if (FAILED(hr)) { failed = true; break; }
                    {
                        std::lock_guard<std::mutex> lk(s->m);
                        if ((fl & AUDCLNT_BUFFERFLAGS_SILENT) || !data) s->q.insert(s->q.end(), static_cast<size_t>(frames) * 2, 0);
                        else { const int16_t* p = reinterpret_cast<const int16_t*>(data); s->q.insert(s->q.end(), p, p + static_cast<size_t>(frames) * 2); }
                        if (s->q.size() > kMaxQueued) s->q.erase(s->q.begin(), s->q.begin() + (s->q.size() - kTrimTarget));
                    }
                    if (FAILED(cc->ReleaseBuffer(frames))) { failed = true; break; }
                }
                if (failed) break;
            }
            ac->Stop();
            { std::lock_guard<std::mutex> lk(s->m); s->q.clear(); }
            s->state = -1;
        }
        if (activeId) CoTaskMemFree(activeId);
        Rel(cc); Rel(ac); Rel(dev); Rel(en);
        // Interruptible retry: no audio is captured until an endpoint opens.
        for (int i = 0; i < 25 && s->run; ++i) Sleep(20);
    }
    CoUninitialize();
}

} // namespace

struct AudioCapture::Impl {
    Source mic, sys;
    bool micUsed = false, sysUsed = false;
    std::string notes;
};

AudioCapture::AudioCapture() : m_Impl(new Impl) {}
AudioCapture::~AudioCapture() { Stop(); delete m_Impl; }

bool AudioCapture::Start(bool microphone, bool systemAudio, bool waitForDevices) {
    Stop();
    Impl& d = *m_Impl;
    d.notes.clear();
    d.micUsed = microphone; d.sysUsed = systemAudio;
    for (Source* s : {&d.mic, &d.sys}) { s->state = 0; s->err.clear(); s->q.clear(); }

    if (microphone)  { d.mic.run = true; d.mic.th = std::thread(CaptureThread, &d.mic, false); }
    if (systemAudio) { d.sys.run = true; d.sys.th = std::thread(CaptureThread, &d.sys, true); }

    // Wait (briefly) for each source to either start or fail.
    for (int i = 0; waitForDevices && i < 150; ++i) {
        bool pending = (microphone && d.mic.state == 0) || (systemAudio && d.sys.state == 0);
        if (!pending) break;
        Sleep(20);
    }

    bool micOk = microphone && d.mic.state == 1, sysOk = systemAudio && d.sys.state == 1;
    // Keep requested but temporarily unavailable sources retrying; a false
    // result means neither source has opened yet, not that the workers stopped.
    if (microphone && !micOk) { std::lock_guard<std::mutex> lk(d.mic.m); d.notes += d.mic.err.empty() ? "Microphone unavailable; retrying. " : d.mic.err + "; retrying. "; }
    if (systemAudio && !sysOk) { std::lock_guard<std::mutex> lk(d.sys.m); d.notes += d.sys.err.empty() ? "System audio unavailable; retrying. " : d.sys.err + "; retrying. "; }
    return micOk || sysOk;
}

void AudioCapture::Stop() {
    Impl& d = *m_Impl;
    d.mic.run = false; d.sys.run = false;
    if (d.mic.th.joinable()) d.mic.th.join();
    if (d.sys.th.joinable()) d.sys.th.join();
    { std::lock_guard<std::mutex> lk(d.mic.m); d.mic.q.clear(); }
    { std::lock_guard<std::mutex> lk(d.sys.m); d.sys.q.clear(); }
    d.micUsed = d.sysUsed = false;
}

void AudioCapture::Flush() {
    Impl& d = *m_Impl;
    { std::lock_guard<std::mutex> lk(d.mic.m); d.mic.q.clear(); }
    { std::lock_guard<std::mutex> lk(d.sys.m); d.sys.q.clear(); }
}

void AudioCapture::Pull(int16_t* out, uint32_t frames) {
    Impl& d = *m_Impl;
    const size_t total = static_cast<size_t>(frames) * 2;
    std::vector<int32_t> acc(total, 0);
    for (Source* s : {&d.mic, &d.sys}) {
        if (s == &d.mic ? !d.micUsed : !d.sysUsed) continue;
        std::lock_guard<std::mutex> lk(s->m);
        size_t n = s->q.size() < total ? s->q.size() : total;
        for (size_t i = 0; i < n; ++i) acc[i] += s->q[i];
        s->q.erase(s->q.begin(), s->q.begin() + n);
    }
    for (size_t i = 0; i < total; ++i) {
        int32_t v = acc[i];
        out[i] = static_cast<int16_t>(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
    }
}

std::string AudioCapture::Notes() const { return m_Impl->notes; }

} // namespace recording
} // namespace core
} // namespace gupt

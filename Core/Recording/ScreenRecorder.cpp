#include "ScreenRecorder.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <cstdio>
#include <cstring>
#include <algorithm>

namespace gupt {
namespace core {
namespace recording {

template <typename T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }

static const UINT32 kH264ProfileMain = 77; // eAVEncH264VProfile_Main

ScreenRecorder::~ScreenRecorder() { if (m_Active) Stop(); }

void ScreenRecorder::Fail(const char* what, long hr) {
    char buf[160];
    snprintf(buf, sizeof(buf), "%s (0x%08lX)", what, static_cast<unsigned long>(hr));
    m_LastError = buf;
}

bool ScreenRecorder::Start(const std::wstring& path, uint32_t width, uint32_t height, uint32_t fps, bool withAudio) {
    if (m_Active) return false;
    m_LastError.clear();

    width &= ~1u; height &= ~1u;
    if (width < 16 || height < 16 || width > 4096 || height > 4096) {
        Fail("Unsupported frame size", 0);
        return false;
    }
    if (fps == 0) fps = 15;

    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) { Fail("MFStartup failed", hr); return false; }
    m_MfStarted = true;

    IMFAttributes* attrs = nullptr;
    IMFSinkWriter* writer = nullptr;
    IMFMediaType* outType = nullptr;
    IMFMediaType* inType = nullptr;
    IMFMediaType* aOut = nullptr;
    IMFMediaType* aIn = nullptr;
    DWORD stream = 0, audioStream = 0;

    do {
        hr = MFCreateAttributes(&attrs, 2);
        if (FAILED(hr)) { Fail("MFCreateAttributes failed", hr); break; }
        // Keep Media Foundation's backpressure enabled. A slow encoder should
        // throttle only the recording worker rather than build a large queue.
        attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING, FALSE);
        attrs->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);

        hr = MFCreateSinkWriterFromURL(path.c_str(), nullptr, attrs, &writer);
        if (FAILED(hr)) { Fail("Could not create the output file", hr); break; }

        uint64_t bitrate = static_cast<uint64_t>(width) * height * fps * 12 / 100; // ~0.12 bit/pixel
        bitrate = std::min<uint64_t>(std::max<uint64_t>(bitrate, 1500000), 16000000);

        hr = MFCreateMediaType(&outType);
        if (FAILED(hr)) { Fail("MFCreateMediaType failed", hr); break; }
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        outType->SetUINT32(MF_MT_AVG_BITRATE, static_cast<UINT32>(bitrate));
        outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        outType->SetUINT32(MF_MT_MPEG2_PROFILE, kH264ProfileMain);
        MFSetAttributeSize(outType, MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(outType, MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(outType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = writer->AddStream(outType, &stream);
        if (FAILED(hr)) { Fail("H.264 encoder unavailable", hr); break; }

        hr = MFCreateMediaType(&inType);
        if (FAILED(hr)) { Fail("MFCreateMediaType failed", hr); break; }
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(inType, MF_MT_FRAME_SIZE, width, height);
        MFSetAttributeRatio(inType, MF_MT_FRAME_RATE, fps, 1);
        MFSetAttributeRatio(inType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = writer->SetInputMediaType(stream, inType, nullptr);
        if (FAILED(hr)) { Fail("Encoder rejected the input format", hr); break; }

        if (withAudio) {
            const UINT32 rate = 48000, ch = 2, bits = 16;
            hr = MFCreateMediaType(&aOut);
            if (FAILED(hr)) { Fail("MFCreateMediaType failed", hr); break; }
            aOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            aOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
            aOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, bits);
            aOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
            aOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ch);
            aOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 20000);   // 160 kbit/s
            aOut->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 1);
            aOut->SetUINT32(MF_MT_AAC_AUDIO_PROFILE_LEVEL_INDICATION, 0x29);
            aOut->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
            hr = writer->AddStream(aOut, &audioStream);
            if (FAILED(hr)) { Fail("AAC encoder unavailable", hr); break; }

            hr = MFCreateMediaType(&aIn);
            if (FAILED(hr)) { Fail("MFCreateMediaType failed", hr); break; }
            aIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            aIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            aIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, bits);
            aIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
            aIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ch);
            aIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, ch * bits / 8);
            aIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, rate * ch * bits / 8);
            hr = writer->SetInputMediaType(audioStream, aIn, nullptr);
            if (FAILED(hr)) { Fail("Encoder rejected the audio format", hr); break; }
        }

        hr = writer->BeginWriting();
        if (FAILED(hr)) { Fail("BeginWriting failed", hr); break; }
    } while (false);

    SafeRelease(attrs);
    SafeRelease(outType);
    SafeRelease(inType);
    SafeRelease(aOut);
    SafeRelease(aIn);

    if (FAILED(hr)) {
        SafeRelease(writer);
        DeleteFileW(path.c_str());
        MFShutdown(); m_MfStarted = false;
        return false;
    }

    m_Writer = writer;
    m_Stream = stream;
    m_AudioStream = audioStream;
    m_HasAudio = withAudio;
    m_AudioFrames = 0;
    m_Width = width; m_Height = height; m_Fps = fps;
    m_Path = path;
    m_StartTick = GetTickCount64();
    m_LastTime = 0; m_HasLast = false; m_Frames = 0;
    m_Active = true;
    return true;
}

bool ScreenRecorder::WriteFrame(const uint8_t* bgra, uint32_t srcWidth, uint32_t srcHeight) {
    if (!m_Active || !bgra) return false;
    if (srcWidth < m_Width || srcHeight < m_Height) { Fail("Frame smaller than recording size", 0); return false; }

    LONGLONG t = static_cast<LONGLONG>(GetTickCount64() - m_StartTick) * 10000LL; // 100-ns units
    if (m_HasLast && t <= m_LastTime) return true; // never go backwards

    const DWORD rowBytes = m_Width * 4;
    const DWORD size = rowBytes * m_Height;

    IMFMediaBuffer* buf = nullptr;
    IMFSample* sample = nullptr;
    HRESULT hr = MFCreateMemoryBuffer(size, &buf);
    if (FAILED(hr)) { Fail("Out of memory for frame", hr); return false; }

    BYTE* dst = nullptr;
    hr = buf->Lock(&dst, nullptr, nullptr);
    if (SUCCEEDED(hr)) {
        // RGB32 input is bottom-up by Media Foundation convention; our frames are top-down, so flip rows.
        for (uint32_t r = 0; r < m_Height; ++r)
            std::memcpy(dst + static_cast<size_t>(r) * rowBytes,
                        bgra + static_cast<size_t>(m_Height - 1 - r) * srcWidth * 4, rowBytes);
        buf->Unlock();
        buf->SetCurrentLength(size);
        hr = MFCreateSample(&sample);
    }
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buf);
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(t);
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(10000000LL / m_Fps);
    if (SUCCEEDED(hr)) hr = static_cast<IMFSinkWriter*>(m_Writer)->WriteSample(m_Stream, sample);

    SafeRelease(sample);
    SafeRelease(buf);

    if (FAILED(hr)) { Fail("Writing a frame failed", hr); return false; }
    m_LastTime = t; m_HasLast = true; ++m_Frames;
    return true;
}

bool ScreenRecorder::WriteAudio(const int16_t* stereo, uint32_t frames) {
    if (!m_Active || !m_HasAudio || !stereo || frames == 0) return false;
    const DWORD size = frames * 4;
    IMFMediaBuffer* buf = nullptr;
    IMFSample* sample = nullptr;
    HRESULT hr = MFCreateMemoryBuffer(size, &buf);
    if (FAILED(hr)) { Fail("Out of memory for audio", hr); return false; }
    BYTE* dst = nullptr;
    hr = buf->Lock(&dst, nullptr, nullptr);
    if (SUCCEEDED(hr)) {
        std::memcpy(dst, stereo, size);
        buf->Unlock();
        buf->SetCurrentLength(size);
        hr = MFCreateSample(&sample);
    }
    if (SUCCEEDED(hr)) hr = sample->AddBuffer(buf);
    if (SUCCEEDED(hr)) hr = sample->SetSampleTime(static_cast<LONGLONG>(m_AudioFrames) * 10000000LL / 48000);
    if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(static_cast<LONGLONG>(frames) * 10000000LL / 48000);
    if (SUCCEEDED(hr)) hr = static_cast<IMFSinkWriter*>(m_Writer)->WriteSample(m_AudioStream, sample);
    SafeRelease(sample);
    SafeRelease(buf);
    if (FAILED(hr)) { Fail("Writing audio failed", hr); return false; }
    m_AudioFrames += frames;
    return true;
}

bool ScreenRecorder::Stop() {
    if (!m_Active) return false;
    m_Active = false;

    IMFSinkWriter* writer = static_cast<IMFSinkWriter*>(m_Writer);
    HRESULT hr = S_OK;
    if (writer && m_Frames > 0) hr = writer->Finalize();
    SafeRelease(writer);
    m_Writer = nullptr;
    if (m_MfStarted) { MFShutdown(); m_MfStarted = false; }

    if (m_Frames == 0) { DeleteFileW(m_Path.c_str()); return false; }
    if (FAILED(hr)) { Fail("Finalising the file failed", hr); return false; }
    return true;
}

} // namespace recording
} // namespace core
} // namespace gupt

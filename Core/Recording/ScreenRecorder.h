#pragma once
// Records a stream of BGRA frames into an H.264 MP4 file using Windows Media Foundation.
// Used by the client to record the remote screen. Video only.

#include <cstdint>
#include <string>

namespace gupt {
namespace core {
namespace recording {

class ScreenRecorder {
public:
    ScreenRecorder() = default;
    ~ScreenRecorder();
    ScreenRecorder(const ScreenRecorder&) = delete;
    ScreenRecorder& operator=(const ScreenRecorder&) = delete;

    // width/height are rounded down to even numbers (H.264 requirement).
    // The calling thread must have COM initialised.
    // withAudio adds an AAC track (48 kHz, 16-bit, stereo) fed through WriteAudio().
    bool Start(const std::wstring& path, uint32_t width, uint32_t height, uint32_t fps, bool withAudio = false);

    // bgra: top-down 32-bit pixels, srcWidth x srcHeight (must be >= the size passed to Start;
    // the top-left region is used). Timestamps come from the wall clock.
    bool WriteFrame(const uint8_t* bgra, uint32_t srcWidth, uint32_t srcHeight);

    // Interleaved 16-bit stereo PCM at 48 kHz. Timestamps follow the number of frames written so far,
    // so the caller should feed audio in step with the wall clock (see StartTick()).
    bool WriteAudio(const int16_t* stereo, uint32_t frames);

    // Finalises the MP4. Returns false (and deletes the file) if no frame was written.
    bool Stop();

    bool IsActive() const { return m_Active; }
    bool HasAudio() const { return m_HasAudio; }
    uint64_t AudioFrames() const { return m_AudioFrames; }
    uint64_t StartTick() const { return m_StartTick; } // GetTickCount64() value at the start
    uint32_t Width() const { return m_Width; }
    uint32_t Height() const { return m_Height; }
    const std::wstring& Path() const { return m_Path; }
    const std::string& LastError() const { return m_LastError; }

private:
    void Fail(const char* what, long hr);

    void* m_Writer = nullptr;      // IMFSinkWriter*
    unsigned long m_Stream = 0;
    unsigned long m_AudioStream = 0;
    bool m_HasAudio = false;
    uint64_t m_AudioFrames = 0;
    bool m_Active = false;
    bool m_MfStarted = false;
    bool m_HasLast = false;
    uint32_t m_Width = 0, m_Height = 0, m_Fps = 15;
    uint64_t m_StartTick = 0;
    int64_t m_LastTime = 0;
    uint64_t m_Frames = 0;
    std::wstring m_Path;
    std::string m_LastError;
};

} // namespace recording
} // namespace core
} // namespace gupt

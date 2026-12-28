#pragma once
// Captures local audio on the client PC with WASAPI and delivers it as one mixed
// 48 kHz / 16-bit / stereo stream:
//   - microphone  (default capture device)
//   - system audio ("loopback" of the default playback device, i.e. what the PC is playing)

#include <cstdint>
#include <string>

namespace gupt {
namespace core {
namespace recording {

class AudioCapture {
public:
    AudioCapture();
    ~AudioCapture();
    AudioCapture(const AudioCapture&) = delete;
    AudioCapture& operator=(const AudioCapture&) = delete;

    // Starts the requested sources. Returns true if at least one started.
    // Notes() describes initial device status; waitForDevices=false starts retrying workers without waiting.
    bool Start(bool microphone, bool systemAudio, bool waitForDevices = true);
    void Stop();
    void Flush();                                   // drop anything buffered so far

    // Writes exactly `frames` stereo frames (frames*2 samples) into out, mixing the sources.
    // Missing data is filled with silence, so the caller can drive this from a wall clock.
    void Pull(int16_t* out, uint32_t frames);

    std::string Notes() const;

    static const uint32_t kSampleRate = 48000;

private:
    struct Impl;
    Impl* m_Impl;
};

} // namespace recording
} // namespace core
} // namespace gupt

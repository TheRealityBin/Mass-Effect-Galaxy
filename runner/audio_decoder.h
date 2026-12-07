// Compressed-audio decoder interface used by the AudioQueue HLE. One implementation today (FFmpeg's libavcodec, audio_decoder_ffmpeg.cpp);
// the interface exists so a different backend (e.g. Windows Media Foundation) can replace it without touching coreaudio_backend.cpp.
#pragma once
#include <cstdint>
#include <memory>
#include <vector>

namespace hle {
class AudioDecoder {
public:
    virtual ~AudioDecoder() = default;
    // Decode one packet and APPEND interleaved float samples (range about -1..1) to `out`. Returns false on a decode error.
    virtual bool decode(const uint8_t* pkt, size_t n, std::vector<float>& out) = 0;
    virtual void reset() = 0;                   // drop decoder state (after a seek or a queue reset)
    virtual unsigned channels() const = 0;
};
// codec: 'aac ' (0x61616320). config: the AudioSpecificConfig. Returns nullptr when the codec or the decoder library is unavailable.
std::unique_ptr<AudioDecoder> make_audio_decoder(uint32_t codec, double rate, unsigned channels, const std::vector<uint8_t>& config);
const char* audio_decoder_backend();           // for log lines
}

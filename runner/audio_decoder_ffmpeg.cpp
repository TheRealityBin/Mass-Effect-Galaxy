// AudioDecoder on FFmpeg's libavcodec (AAC-LC today; the same library will decode the H.264 cutscenes).
// Built only when CMake finds libavcodec (MEG_HAVE_FFMPEG); otherwise make_audio_decoder returns nullptr and music stays silent.
#include "audio_decoder.h"
#include <cstdio>
#ifdef MEG_HAVE_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
}
#include <cstring>

namespace hle {
namespace {
class FfmpegDecoder : public AudioDecoder {
public:
    AVCodecContext* ctx = nullptr; AVPacket* pkt = nullptr; AVFrame* frm = nullptr; unsigned ch = 0;
    std::vector<uint8_t> config; double rate = 0; const AVCodec* codec = nullptr;
    ~FfmpegDecoder() override { close(); }
    void close() { avcodec_free_context(&ctx); av_packet_free(&pkt); av_frame_free(&frm); }
    bool open() {
        if (!(ctx = avcodec_alloc_context3(codec)) || !(pkt = av_packet_alloc()) || !(frm = av_frame_alloc())) return false;
        ctx->sample_rate = (int)rate; av_channel_layout_default(&ctx->ch_layout, (int)ch);
        if (!config.empty()) {
            ctx->extradata = (uint8_t*)av_mallocz(config.size() + AV_INPUT_BUFFER_PADDING_SIZE);
            std::memcpy(ctx->extradata, config.data(), config.size()); ctx->extradata_size = (int)config.size();
        }
        return avcodec_open2(ctx, codec, nullptr) == 0;
    }
    bool decode(const uint8_t* data, size_t n, std::vector<float>& out) override {
        if (av_new_packet(pkt, (int)n) < 0) return false;
        std::memcpy(pkt->data, data, n);
        int r = avcodec_send_packet(ctx, pkt); av_packet_unref(pkt);
        if (r < 0) return false;
        while ((r = avcodec_receive_frame(ctx, frm)) == 0) {
            unsigned fch = (unsigned)frm->ch_layout.nb_channels, ns = (unsigned)frm->nb_samples; size_t base = out.size();
            out.resize(base + (size_t)ns * ch, 0.0f);
            for (unsigned c = 0; c < ch && c < fch; c++)
                for (unsigned i = 0; i < ns; i++) {
                    float v;
                    switch (frm->format) {
                    case AV_SAMPLE_FMT_FLTP: v = ((const float*)frm->extended_data[c])[i]; break;
                    case AV_SAMPLE_FMT_FLT:  v = ((const float*)frm->extended_data[0])[i * fch + c]; break;
                    case AV_SAMPLE_FMT_S16P: v = ((const int16_t*)frm->extended_data[c])[i] / 32768.0f; break;
                    case AV_SAMPLE_FMT_S16:  v = ((const int16_t*)frm->extended_data[0])[i * fch + c] / 32768.0f; break;
                    default: return false;
                    }
                    out[base + (size_t)i * ch + c] = v;
                }
            av_frame_unref(frm);
        }
        return r == AVERROR(EAGAIN) || r == AVERROR_EOF;
    }
    void reset() override { if (ctx) avcodec_flush_buffers(ctx); }
    unsigned channels() const override { return ch; }
};
}
std::unique_ptr<AudioDecoder> make_audio_decoder(uint32_t codec, double rate, unsigned channels, const std::vector<uint8_t>& config) {
    if (codec != 0x61616320 /* 'aac ' */) return nullptr;
    auto d = std::make_unique<FfmpegDecoder>();
    d->codec = avcodec_find_decoder(AV_CODEC_ID_AAC); d->rate = rate; d->ch = channels ? channels : 2; d->config = config;
    if (!d->codec || !d->open()) { std::fprintf(stderr, "[audio] FFmpeg could not open an AAC decoder\n"); return nullptr; }
    return d;
}
const char* audio_decoder_backend() { return "FFmpeg libavcodec " LIBAVCODEC_IDENT; }
}
#else
namespace hle {
std::unique_ptr<AudioDecoder> make_audio_decoder(uint32_t, double, unsigned, const std::vector<uint8_t>&) { return nullptr; }
const char* audio_decoder_backend() { return "none (built without FFmpeg)"; }
}
#endif

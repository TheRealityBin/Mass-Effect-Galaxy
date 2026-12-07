// Cutscene playback for the MPMoviePlayerController HLE (hle_uikit.cpp): FFmpeg demuxes and decodes the .m4v (H.264 + AAC), video
// frames are drawn straight to the window (gl_movie_frame in gl_backend.cpp) while the game's own frames are hidden, as the full-screen
// movie view hid them on the device, and the soundtrack goes to an OpenAL streaming source. Driven by movie_tick() from the run loop,
// so it follows the run loop's clock: virtual time headless, the wall clock with --realtime.
// All 14 game videos are 480x320 H.264 Constrained Baseline 30 fps, yuv420p BT.601 limited range, with AAC-LC 44.1 kHz stereo.
#include "hle.h"
#include "objc_internal.h"
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <vector>
#ifdef MEG_HAVE_FFMPEG
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}
#endif

namespace hle {
bool gl_movie_frame(const uint8_t* rgb, int w, int h, const std::string& dumpName);   // gl_backend.cpp
extern bool g_movieHidesGame;                                                          // gl_backend.cpp: present() shows nothing while set
void movie_post_finished(uint32_t player);                                             // hle_uikit.cpp: queue the finished notification
std::string host_path(const std::string& guest);
extern std::string g_movieDumpDir;                                                     // gl_backend.cpp: set from --dump-frames

// BT.601 limited range -> RGB, integer (16.16), the same arithmetic as the reference check in tests/video_check.py.
void yuv420_to_rgb(const uint8_t* Y, int ys, const uint8_t* U, int us, const uint8_t* V, int vs, int w, int h, uint8_t* out) {
    for (int y = 0; y < h; y++) {
        const uint8_t* yr = Y + (size_t)y * ys; const uint8_t* ur = U + (size_t)(y >> 1) * us; const uint8_t* vr = V + (size_t)(y >> 1) * vs;
        uint8_t* o = out + (size_t)y * w * 3;
        for (int x = 0; x < w; x++) {
            int c = (yr[x] - 16) * 76309, d = ur[x >> 1] - 128, e = vr[x >> 1] - 128;   // 76309 = 1.164 * 65536
            int r = (c + 104597 * e + 32768) >> 16, g = (c - 25675 * d - 53279 * e + 32768) >> 16, b = (c + 132201 * d + 32768) >> 16;
            o[3 * x] = (uint8_t)(r < 0 ? 0 : r > 255 ? 255 : r); o[3 * x + 1] = (uint8_t)(g < 0 ? 0 : g > 255 ? 255 : g); o[3 * x + 2] = (uint8_t)(b < 0 ? 0 : b > 255 ? 255 : b);
        }
    }
}

#ifdef MEG_HAVE_FFMPEG
namespace {
struct VFrame { double pts; std::vector<uint8_t> rgb; };
struct Movie {
    uint32_t player = 0; std::string name; bool skippable = true;
    AVFormatContext* fmt = nullptr; AVCodecContext* vdec = nullptr; AVCodecContext* adec = nullptr; int vi = -1, ai = -1;
    AVPacket* pkt = nullptr; AVFrame* frm = nullptr; int w = 0, h = 0; double duration = 0, vtb = 0, atb = 0;
    std::deque<VFrame> vq; bool demuxEof = false; double start = -1, shownPts = -1; uint64_t shown = 0, decoded = 0, dumped = 0;
    uint32_t alSrc = 0; double audioPushed = 0; bool skipRequested = false;
    std::chrono::steady_clock::time_point wallStart = std::chrono::steady_clock::now();
    ~Movie() { avcodec_free_context(&vdec); avcodec_free_context(&adec); avformat_close_input(&fmt); av_packet_free(&pkt); av_frame_free(&frm); al_stream_free(alSrc); }
};
Movie* g_movie = nullptr;

AVCodecContext* open_decoder(AVStream* st) {
    const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id); if (!codec) return nullptr;
    AVCodecContext* d = avcodec_alloc_context3(codec);
    if (!d || avcodec_parameters_to_context(d, st->codecpar) < 0 || avcodec_open2(d, codec, nullptr) < 0) { avcodec_free_context(&d); return nullptr; }
    return d;
}
void take_audio(Movie& m) {                                 // decoded AAC (planar float) -> interleaved s16 -> OpenAL
    unsigned ch = (unsigned)m.frm->ch_layout.nb_channels, n = (unsigned)m.frm->nb_samples;
    if (!m.alSrc || !n || ch == 0 || ch > 2) return;
    std::vector<int16_t> s(n * ch);
    for (unsigned c = 0; c < ch; c++) for (unsigned i = 0; i < n; i++) {
        float v = m.frm->format == AV_SAMPLE_FMT_FLTP ? ((const float*)m.frm->extended_data[c])[i] : m.frm->format == AV_SAMPLE_FMT_FLT ? ((const float*)m.frm->extended_data[0])[i * ch + c] : 0.f;
        v *= 32768.f; s[i * ch + c] = (int16_t)(v >= 32767.f ? 32767 : v <= -32768.f ? -32768 : (int)lrintf(v));
    }
    al_stream_push(m.alSrc, s.data(), n, ch, (unsigned)m.frm->sample_rate);
    m.audioPushed += (double)n / m.frm->sample_rate;
}
// Read packets until at least `want` video frames are queued (or the file ends).
void fill(Movie& m, size_t want) {
    for (int guard = 0; guard < 400 && m.vq.size() < want && !m.demuxEof; guard++) {
        int r = av_read_frame(m.fmt, m.pkt);
        if (r < 0) { m.demuxEof = true; if (m.vdec) avcodec_send_packet(m.vdec, nullptr); }   // flush the video decoder's delayed frames
        else {
            AVCodecContext* d = m.pkt->stream_index == m.vi ? m.vdec : m.pkt->stream_index == m.ai ? m.adec : nullptr;
            if (d) avcodec_send_packet(d, m.pkt);
            if (d == m.adec && d) while (avcodec_receive_frame(d, m.frm) == 0) { take_audio(m); av_frame_unref(m.frm); }
            av_packet_unref(m.pkt);
            if (d != m.vdec || !d) continue;
        }
        while (m.vdec && avcodec_receive_frame(m.vdec, m.frm) == 0) {
            VFrame f; int64_t ts = m.frm->best_effort_timestamp != AV_NOPTS_VALUE ? m.frm->best_effort_timestamp : m.frm->pts;
            f.pts = ts == AV_NOPTS_VALUE ? (m.decoded / 30.0) : ts * m.vtb;
            f.rgb.resize((size_t)m.w * m.h * 3);
            yuv420_to_rgb(m.frm->data[0], m.frm->linesize[0], m.frm->data[1], m.frm->linesize[1], m.frm->data[2], m.frm->linesize[2], m.w, m.h, f.rgb.data());
            m.vq.push_back(std::move(f)); m.decoded++; av_frame_unref(m.frm);
        }
    }
}
void finish(Movie* m, const char* why) {
    double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - m->wallStart).count();
    std::fprintf(stderr, "[media] cutscene '%s' %s: %llu frames shown (%.1f s of video), %.1f s of audio, %.1f s wall clock\n", m->name.c_str(), why, (unsigned long long)m->shown, m->shownPts + 1.0 / 30, m->audioPushed, wall);
    uint32_t player = m->player;
    g_movie = nullptr; g_movieHidesGame = false; delete m;
    movie_post_finished(player);
}
}  // namespace

bool movie_start(uint32_t player, const std::string& guestPath, bool skippable) {
    if (g_movie) finish(g_movie, "replaced by another movie");
    auto* m = new Movie; m->player = player; m->skippable = skippable;
    m->name = guestPath.substr(guestPath.find_last_of('/') + 1);
    std::string path = host_path(guestPath);
    if (avformat_open_input(&m->fmt, path.c_str(), nullptr, nullptr) < 0 || avformat_find_stream_info(m->fmt, nullptr) < 0) {
        std::fprintf(stderr, "[media] cannot open '%s' -> skipped\n", path.c_str()); delete m; return false;
    }
    m->vi = av_find_best_stream(m->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    m->ai = av_find_best_stream(m->fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if (m->vi >= 0) { m->vdec = open_decoder(m->fmt->streams[m->vi]); m->vtb = av_q2d(m->fmt->streams[m->vi]->time_base); }
    if (m->ai >= 0) { m->adec = open_decoder(m->fmt->streams[m->ai]); m->atb = av_q2d(m->fmt->streams[m->ai]->time_base); }
    if (!m->vdec || m->vdec->pix_fmt != AV_PIX_FMT_YUV420P) { std::fprintf(stderr, "[media] '%s': no usable video stream -> skipped\n", m->name.c_str()); delete m; return false; }
    m->w = m->vdec->width; m->h = m->vdec->height;
    m->duration = m->fmt->duration > 0 ? m->fmt->duration / (double)AV_TIME_BASE : 0;
    m->pkt = av_packet_alloc(); m->frm = av_frame_alloc();
    if (m->adec) m->alSrc = al_stream_new(true);     // private context: the game's own context is muted while a movie plays
    std::fprintf(stderr, "[media] cutscene '%s': %dx%d, %.1f s, audio %s, %s\n", m->name.c_str(), m->w, m->h, m->duration,
                 m->adec ? (m->alSrc ? "-> OpenAL" : "decoded, no OpenAL output") : "none", skippable ? "skippable (click, Esc, Enter, Space, gamepad A/B/Start)" : "not skippable (controls hidden)");
    g_movie = m; g_movieHidesGame = true;
    return true;
}
bool movie_active() { return g_movie != nullptr; }
bool movie_request_skip() { if (!g_movie || !g_movie->skippable) return false; g_movie->skipRequested = true; return true; }
void movie_stop(uint32_t player) { if (g_movie && g_movie->player == player) finish(g_movie, "stopped by the game"); }

void movie_tick(Cpu*, double vnow) {
    Movie* m = g_movie; if (!m) return;
    input_pump_sdl();               // the game does not present during a movie, so pump window events here (close, skip presses)
    if (!g_movie) return;
    if (m->skipRequested) { finish(m, "skipped by the player"); return; }
    if (m->start < 0) m->start = vnow;
    double t = vnow - m->start;
    fill(*m, 8);
    // keep ~0.5 s of soundtrack queued ahead of the picture
    for (int guard = 0; guard < 50 && m->adec && !m->demuxEof && m->audioPushed < t + 0.5 && m->vq.size() < 32; guard++) fill(*m, m->vq.size() + 1);
    if (m->alSrc) al_stream_reap(m->alSrc);
    const VFrame* show = nullptr;
    while (!m->vq.empty() && m->vq.front().pts <= t) { if (m->vq.size() >= 2 && m->vq[1].pts <= t) { m->vq.pop_front(); continue; } show = &m->vq.front(); break; }
    if (show && show->pts != m->shownPts) {
        std::string dump;
        if (!g_movieDumpDir.empty() && m->dumped < 40 && (m->shown % 30) == 0) {
            char b[96]; std::snprintf(b, sizeof b, "/movie_%s_%05llu.ppm", m->name.substr(0, m->name.find('.')).c_str(), (unsigned long long)(show->pts * 30 + 0.5));
            dump = g_movieDumpDir + b; m->dumped++;
        }
        gl_movie_frame(show->rgb.data(), m->w, m->h, dump);
        m->shownPts = show->pts; m->shown++;
        m->vq.pop_front();
    }
    double end = m->duration > 0 ? m->duration : (m->shownPts + 1.0 / 30);
    if (m->demuxEof && m->vq.empty() && t >= end) finish(m, "finished");
}
#else
bool movie_start(uint32_t, const std::string&, bool) { return false; }
bool movie_active() { return false; }
bool movie_request_skip() { return false; }
void movie_stop(uint32_t) {}
void movie_tick(Cpu*, double) {}
#endif
}

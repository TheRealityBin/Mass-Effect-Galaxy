// Decodes a CAF with runner/caf.h and writes raw s16le PCM. Used by caf_test.py to compare against FFmpeg.
#include "../runner/caf.h"
#include <cstdio>
int main(int argc, char** argv) {
    if (argc < 3) return 2;
    FILE* f = std::fopen(argv[1], "rb"); if (!f) return 3; std::vector<uint8_t> d; uint8_t buf[65536]; size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) d.insert(d.end(), buf, buf + n); std::fclose(f);
    caf::File c; if (!c.parse(d)) { std::fprintf(stderr, "parse failed\n"); return 4; }
    std::vector<int16_t> pcm; if (!c.decode_pcm16(pcm)) { std::fprintf(stderr, "unsupported codec %s\n", c.fmt.id); return 5; }
    std::printf("%s rate=%g ch=%u frames=%lld samples=%zu\n", c.fmt.id, c.fmt.sampleRate, c.fmt.channels, (long long)c.length_frames(), pcm.size());
    FILE* o = std::fopen(argv[2], "wb"); std::fwrite(pcm.data(), 2, pcm.size(), o); std::fclose(o); return 0;
}

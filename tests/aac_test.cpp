// Decode a CAF/AAC file with runner/caf.h + the runner's AudioDecoder, trimming priming/remainder frames as the game asks the queue to.
// Writes interleaved float32 to stdout-named file for tests/aac_test.py.   usage: aac_test in.caf out.f32
#include "../runner/caf.h"
#include "../runner/audio_decoder.h"
#include <cstdio>
#include <fstream>
#include <iterator>
int main(int argc, char** argv) {
    std::ifstream in(argv[1], std::ios::binary); std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    caf::File f; if (!f.parse(d)) return 2;
    auto dec = hle::make_audio_decoder(0x61616320, f.fmt.sampleRate, f.fmt.channels, f.audio_specific_config()); if (!dec) return 3;
    std::vector<float> pcm;
    for (size_t i = 0; i < f.packet_count(); i++) if (!dec->decode(&f.audio[f.pktOffset[i]], f.pktSize[i], pcm)) { std::fprintf(stderr, "decode error at packet %zu\n", i); return 4; }
    size_t ch = f.fmt.channels, frames = pcm.size() / ch, a = f.primingFrames, b = frames - f.remainderFrames;
    std::fprintf(stderr, "%s: decoded %zu frames, kept %zu (pakt says %lld valid)\n", argv[1], frames, b - a, (long long)f.validFrames);
    FILE* o = std::fopen(argv[2], "wb"); std::fwrite(&pcm[a * ch], 4, (b - a) * ch, o); std::fclose(o);
}

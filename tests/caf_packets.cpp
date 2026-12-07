// Dump a CAF file's packet table and AudioSpecificConfig, for tests/caf_packets.py to compare against FFmpeg's CAF demuxer.
#include "../runner/caf.h"
#include <cstdio>
#include <fstream>
#include <iterator>
int main(int argc, char** argv) {
    for (int a = 1; a < argc; a++) {
        std::ifstream in(argv[a], std::ios::binary); std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        caf::File f; if (!f.parse(d)) { std::printf("FAIL %s\n", argv[a]); continue; }
        std::printf("FILE %s %s %.0f %u %u %lld %lld %d %d\nASC ", argv[a], f.fmt.id, f.fmt.sampleRate, f.fmt.channels, f.fmt.framesPerPacket,
                    (long long)f.numPackets, (long long)f.validFrames, f.primingFrames, f.remainderFrames);
        for (uint8_t b : f.audio_specific_config()) std::printf("%02x", b);
        std::printf("\nSIZES");
        for (size_t i = 0; i < f.packet_count(); i++) std::printf(" %u", f.pktSize[i]);
        std::printf("\n");
    }
}

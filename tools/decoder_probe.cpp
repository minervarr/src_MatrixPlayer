// decoder_probe: opens a file with Matrix_Player's own Decoder (the same one the player uses: magic bytes, dr_wav for WAV, the
// engine's DSF/DFF parsers, the .nava decoder), decodes it to the end and prints what it found. Exit code 0 only if it opened,
// reported a valid format and delivered every frame it announced. Used by musicAudioCreator to prove that Matrix_Player opens
// each exported file (its release goal, docs/21 point 4).
//   matrix_decoder_probe file [file...]
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>

#include "core/decoder.h"

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "uso: matrix_decoder_probe archivo [archivo...]\n"); return 2; }
    int failures = 0;
    for (int a = 1; a < argc; ++a) {
        Decoder d;
        if (!d.open(argv[a])) { std::printf("FALLA  %s: no abre\n", argv[a]); ++failures; continue; }
        std::atomic<std::int64_t> samples{0};
        std::atomic<bool> done{false};
        d.setDoneCallback([&] { done = true; });
        d.startAsyncInt32([&](const std::int32_t*, int n) { samples += n; });
        while (!done && d.isRunning()) std::this_thread::sleep_for(std::chrono::milliseconds(20));
        d.stop();
        const std::int64_t frames = d.channels() > 0 ? samples.load() / d.channels() : 0;
        const bool ok = d.channels() == 2 && frames > 0 && (d.totalFrames() == 0 || frames >= d.totalFrames() - d.sampleRate() / 100);
        std::printf("%s %s: %s, %d Hz, %d canales, %d bits%s%s, %lld cuadros anunciados, %lld entregados\n", ok ? "OK    " : "FALLA ", argv[a],
                    d.codecName().c_str(), d.sampleRate(), d.channels(), d.bitsPerSample(), d.isFloat() ? " flotante" : "", d.isDsd() ? " DSD" : "",
                    static_cast<long long>(d.totalFrames()), static_cast<long long>(frames));
        if (!ok) ++failures;
        d.close();
    }
    return failures == 0 ? 0 : 1;
}

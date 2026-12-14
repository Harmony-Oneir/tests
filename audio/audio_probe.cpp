// Copyright (c) 2026 Harmony-Oneir
// audio_probe: синус через AudioRenderer (клиент -> audio_server -> HAL -> ALSA).
// Запуск: audio_probe [частота_Гц=440] [секунды=2]
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "audio_renderer.h"

using namespace OHOS::AudioStandard;

int main(int argc, char **argv)
{
    double freq = argc > 1 ? atof(argv[1]) : 440.0;
    int secs = argc > 2 ? atoi(argv[2]) : 2;

    AudioRendererOptions o;
    o.streamInfo.samplingRate = SAMPLE_RATE_44100;
    o.streamInfo.encoding = ENCODING_PCM;
    o.streamInfo.format = SAMPLE_S16LE;
    o.streamInfo.channels = STEREO;
    o.rendererInfo.contentType = CONTENT_TYPE_MUSIC;
    o.rendererInfo.streamUsage = STREAM_USAGE_MUSIC;
    o.rendererInfo.rendererFlags = 0;

    auto r = AudioRenderer::Create(o);
    if (r == nullptr) { printf("FAIL Create\n"); return 1; }
    if (!r->Start()) { printf("FAIL Start\n"); r->Release(); return 2; }

    size_t bufLen = 0;
    r->GetBufferSize(bufLen);
    if (bufLen == 0) bufLen = 4096;
    printf("OK started: buffer %zu bytes, %.0f Hz, %d s\n", bufLen, freq, secs);

    const int rate = 44100;
    size_t frames = bufLen / 4;                 // S16 stereo = 4 байта на кадр
    std::vector<int16_t> buf(frames * 2);
    long total = (long)rate * secs, n = 0;
    double ph = 0, step = 2 * M_PI * freq / rate;
    while (n < total) {
        for (size_t i = 0; i < frames; i++) {
            int16_t s = (int16_t)(8000 * sin(ph));   // ~ -12 dBFS
            ph += step;
            buf[2 * i] = s;
            buf[2 * i + 1] = s;
        }
        int32_t w = r->Write(reinterpret_cast<uint8_t *>(buf.data()), bufLen);
        if (w < 0) { printf("FAIL Write %d at frame %ld\n", w, n); break; }
        n += frames;
    }
    r->Drain();
    r->Stop();
    r->Release();
    printf("done: %ld frames\n", n);
    return 0;
}

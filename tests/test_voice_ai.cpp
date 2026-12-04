// SPDX-License-Identifier: MPL-2.0
// Pruebas de la parte portable de las voces con IA (voice_ai.h): cuadros y volumen de las voces.
#include <cmath>
#include <cstdio>
#include <vector>

#include "voice_ai.h"

static int fails = 0;
#define CHECK(c, ...)                                \
    do {                                             \
        if (!(c)) {                                  \
            std::printf("FALLA: " __VA_ARGS__);      \
            std::printf("  (línea %d)\n", __LINE__); \
            ++fails;                                 \
        }                                            \
    } while (0)

static float rms(const std::vector<float>& v, size_t from) {
    double e = 0;
    for (size_t i = from; i < v.size(); ++i) e += double(v[i]) * v[i];
    return float(std::sqrt(e / double(v.size() - from)));
}

int main() {
    // Cuadros: pedazos de cualquier tamaño salen en cuadros enteros, en orden y sin perder nada
    {
        ds5::FrameProcessor fp;
        int calls = 0;
        fp.setup(480, [&](float* in, float* out) {
            ++calls;
            for (int i = 0; i < 480; ++i) out[i] = in[i] * 2.0f;   // "IA" de prueba
        });
        std::vector<float> x(4800), out;
        for (size_t i = 0; i < x.size(); ++i) x[i] = float(i);
        size_t pos = 0;
        const size_t sizes[] = {7, 441, 1000, 13, 480, 2859};
        for (size_t s : sizes) { fp.process(&x[pos], s, out); pos += s; }
        CHECK(pos == 4800, "suma de pedazos");
        CHECK(calls == 10 && out.size() == 4800, "10 cuadros (%d, %zu)", calls, out.size());
        bool same = true;
        for (size_t i = 0; i < out.size(); ++i) same = same && out[i] == 2.0f * float(i);
        CHECK(same, "en orden y sin perder muestras");
        std::vector<float> few;
        fp.process(x.data(), 100, few);
        CHECK(few.empty(), "un pedazo chico espera al cuadro completo");
    }
    {
        ds5::FrameProcessor fp;   // sin configurar: no hace nada
        std::vector<float> x(1000, 1.0f), out;
        fp.process(x.data(), x.size(), out);
        CHECK(out.empty() && !fp.ready(), "sin IA no sale nada");
    }
    // Volumen: una voz baja sube, una alta no satura, el silencio no se levanta
    {
        const float kPi = 3.14159265f;
        for (float amp : {0.02f, 0.3f}) {
            ds5::VoiceLeveler lv;
            std::vector<float> y(48000 * 4);
            for (size_t i = 0; i < y.size(); ++i) y[i] = lv.run(amp * std::sin(2 * kPi * 220.0f * float(i) / 48000.0f));
            const float r = rms(y, 48000 * 2);
            CHECK(r > 0.12f && r < 0.35f, "voz a %.2f -> nivel parejo (rms %.3f)", amp, r);
            float pk = 0;
            for (float v : y) pk = std::max(pk, std::fabs(v));
            CHECK(pk < 1.0f, "nunca pasa de 1 (%.3f)", pk);
        }
        ds5::VoiceLeveler lv;
        std::vector<float> y(48000 * 2);
        for (size_t i = 0; i < y.size(); ++i) y[i] = lv.run(0.0003f * std::sin(float(i) * 0.1f));
        CHECK(rms(y, 48000) < 0.003f, "ruido de fondo casi mudo (%.4f)", rms(y, 48000));
        // Banda de la voz: un chasquido muy agudo (9 kHz) casi no pasa; la voz (300 Hz) sí
        {
            ds5::VoiceLeveler va, vb;
            std::vector<float> ya(48000 * 2), yb(48000 * 2);
            for (size_t i = 0; i < ya.size(); ++i) {
                ya[i] = va.run(0.1f * std::sin(2 * kPi * 300.0f * float(i) / 48000.0f));
                yb[i] = vb.run(0.1f * std::sin(2 * kPi * 9000.0f * float(i) / 48000.0f));
            }
            CHECK(rms(yb, 48000) < rms(ya, 48000) * 0.25f, "agudo de 9 kHz recortado (%.3f vs voz %.3f)", rms(yb, 48000), rms(ya, 48000));
        }
        // Pausas cortas entre sílabas (80 ms): la compuerta no recorta el sonido al volver
        {
            ds5::VoiceLeveler vg;
            float minAfter = 1;
            for (int s = 0; s < 20; ++s) {
                for (int i = 0; i < 9600; ++i) {   // 200 ms de voz
                    const float y = std::fabs(vg.run(0.05f * std::sin(2 * kPi * 250.0f * float(i) / 48000.0f)));
                    (void)y;
                }
                for (int i = 0; i < 3840; ++i) vg.run(0.0f);   // 80 ms de pausa
                std::vector<float> y(2400);
                for (int i = 0; i < 2400; ++i) y[i] = vg.run(0.05f * std::sin(2 * kPi * 250.0f * float(i) / 48000.0f));
                if (s > 5) minAfter = std::min(minAfter, rms(y, 480));
            }
            CHECK(minAfter > 0.1f, "la sílaba que sigue a una pausa corta suena entera (%.3f)", minAfter);
        }
        // Ganancia del perfil (parlante = 0.5)
        ds5::VoiceLeveler a, b;
        b.setGain(0.5f);
        std::vector<float> ya(48000 * 3), yb(48000 * 3);
        for (size_t i = 0; i < ya.size(); ++i) {
            const float v = 0.05f * std::sin(2 * kPi * 300.0f * float(i) / 48000.0f);
            ya[i] = a.run(v), yb[i] = b.run(v);
        }
        CHECK(rms(yb, 48000) < rms(ya, 48000) * 0.65f, "parlante = 0.5 baja el volumen (%.3f vs %.3f)", rms(yb, 48000), rms(ya, 48000));
    }
    if (fails) { std::printf("%d prueba(s) fallaron\n", fails); return 1; }
    std::printf("OK: voces con IA (cuadros y volumen) correctas\n");
    return 0;
}

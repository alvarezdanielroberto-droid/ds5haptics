// SPDX-License-Identifier: MPL-2.0
// Pruebas de la separación de efectos (effects_sep.h): pasan los golpes, no la música sostenida.
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "effects_sep.h"

static int fails = 0;
#define CHECK(c, ...)                                \
    do {                                             \
        if (!(c)) {                                  \
            std::printf("FALLA: " __VA_ARGS__);      \
            std::printf("  (línea %d)\n", __LINE__); \
            ++fails;                                 \
        }                                            \
    } while (0)

static const float kPi = 3.14159265f;

static double energy(const std::vector<float>& v, size_t a, size_t b) {
    double e = 0;
    for (size_t i = a; i < b && i < v.size(); ++i) e += double(v[i]) * v[i];
    return e;
}

static std::vector<float> separate(const std::vector<float>& x, size_t chunk = 441) {
    ds5::EffectsSeparator sep;
    std::vector<float> out;
    for (size_t p = 0; p < x.size(); p += chunk) sep.process(&x[p], std::min(chunk, x.size() - p), out);
    return out;
}

int main() {
    const size_t n = 48000 * 3;
    // Silencio -> silencio, y sale lo mismo que entra (en cantidad)
    {
        std::vector<float> x(n, 0.0f);
        auto y = separate(x);
        CHECK(y.size() == n, "misma cantidad de muestras (%zu)", y.size());
        CHECK(energy(y, 0, n) < 1e-9, "silencio");
    }
    // Música sostenida (acorde) -> casi nada
    std::vector<float> chord(n);
    for (size_t i = 0; i < n; ++i) {
        const float t = float(i) / 48000.0f;
        chord[i] = 0.2f * (std::sin(2 * kPi * 220 * t) + std::sin(2 * kPi * 277 * t) + std::sin(2 * kPi * 330 * t) + 0.5f * std::sin(2 * kPi * 880 * t));
    }
    {
        auto y = separate(chord);
        const double ein = energy(chord, 48000, n), eout = energy(y, 48000, n);
        CHECK(eout < ein * 0.03, "acorde sostenido casi no pasa (%.1f%%)", 100.0 * eout / ein);
    }
    // Golpes (ráfagas cortas de ruido) -> pasan
    std::vector<float> hits(n, 0.0f);
    std::srand(7);
    for (size_t h = 24000; h + 2400 < n; h += 14400)   // cada 300 ms, 50 ms de golpe que decae
        for (size_t i = 0; i < 2400; ++i) hits[h + i] = 0.5f * std::exp(-float(i) / 500.0f) * (float(std::rand()) / RAND_MAX * 2 - 1);
    {
        auto y = separate(hits);
        const double ein = energy(hits, 0, n), eout = energy(y, 0, n);
        CHECK(eout > ein * 0.4, "golpes pasan (%.1f%%)", 100.0 * eout / ein);
    }
    // Golpes encima de la música -> pasan los golpes, el acorde mucho menos
    {
        std::vector<float> mix(n);
        for (size_t i = 0; i < n; ++i) mix[i] = chord[i] + hits[i];
        auto y = separate(mix);
        // Entre golpes (de 150 a 280 ms después de cada uno) casi silencio; en los golpes, fuerte
        double between = 0, during = 0, chordBetween = 0;
        for (size_t h = 24000 + 14400; h + 14400 < n; h += 14400) {
            during += energy(y, h + 1024, h + 1024 + 1200);
            between += energy(y, h + 7200, h + 13400);
            chordBetween += energy(chord, h + 7200, h + 13400);
        }
        CHECK(between < chordBetween * 0.05, "entre golpes la música casi no pasa (%.1f%%)", 100.0 * between / chordBetween);
        CHECK(during > between * 10, "los golpes se destacan sobre la música (x%.0f)", during / (between + 1e-12));
    }
    // Volumen de los efectos: golpe fuerte suena, música sola con la compuerta queda muda
    {
        ds5::EffectsLeveler lv;
        auto y = separate(chord);
        double e = 0;
        for (size_t i = 0; i < n; ++i) {
            const float o = lv.run(chord[i], y[i]);
            if (i > 48000) e += double(o) * o;
        }
        CHECK(e / double(n - 48000) < 1e-4, "música sola: efectos mudos (%.6f)", e / double(n - 48000));
        ds5::EffectsLeveler lv2;
        auto yh = separate(hits);
        double pk = 0;
        for (size_t i = 0; i < n; ++i) pk = std::max(pk, double(std::fabs(lv2.run(hits[i], yh[i]))));
        CHECK(pk > 0.2 && pk < 1.0, "golpes: se escuchan sin pasarse (pico %.2f)", pk);
    }
    // Voces: con lo que separa la IA (acá, la voz misma, 35 ms tarde), los arranques de sílaba no
    // pasan como efectos; los golpes sí
    {
        std::vector<float> voice(n, 0.0f), mix(n);
        double ph = 0;
        for (size_t i = 0; i < n; ++i) {
            const double t = double(i) / 48000.0;
            const double f0 = 140.0 * (1.0 + 0.03 * std::sin(2 * 3.14159265 * 5.0 * t));   // vibrato
            ph += 2 * 3.14159265 * f0 / 48000.0;
            const double syl = std::fmod(t, 0.24);   // sílabas de 180 ms, pausas de 60 ms
            if (syl >= 0.18) continue;
            float v = 0;
            for (int h = 2; h <= 25; ++h) v += float(std::sin(ph * h) / h);
            voice[i] = 0.25f * v;
        }
        for (size_t i = 0; i < n; ++i) mix[i] = voice[i] + hits[i];
        auto run = [&](bool useVoice) {
            ds5::EffectsSeparator sep;
            ds5::VoiceSpectrum vs;
            if (useVoice) sep.setVoice(&vs.magnitudes());
            const size_t delay = 1680, chunk = 480;
            std::vector<float> out, late(chunk);
            for (size_t p = 0; p < n; p += chunk) {
                const size_t c = std::min(chunk, n - p);
                for (size_t i = 0; i < c; ++i) late[i] = p + i >= delay ? voice[p + i - delay] : 0.0f;
                vs.process(late.data(), c);
                sep.process(&mix[p], c, out);
            }
            return out;
        };
        auto plain = run(false), clean = run(true);
        double leakPlain = 0, leakClean = 0, hitPlain = 0, hitClean = 0;
        for (size_t h = 24000 + 14400; h + 14400 < n; h += 14400) {
            hitPlain += energy(plain, h + 512, h + 512 + 1200);
            hitClean += energy(clean, h + 512, h + 512 + 1200);
            leakPlain += energy(plain, h + 4800, h + 14000);
            leakClean += energy(clean, h + 4800, h + 14000);
        }
        CHECK(leakClean < leakPlain * 0.3, "sin voces: los arranques de sílaba casi no pasan (%.0f%% de lo que pasaba)", 100.0 * leakClean / (leakPlain + 1e-12));
        CHECK(hitClean > hitPlain * 0.5, "sin voces: los golpes siguen pasando (%.0f%%)", 100.0 * hitClean / (hitPlain + 1e-12));
    }
    if (fails) { std::printf("%d prueba(s) fallaron\n", fails); return 1; }
    std::printf("OK: separación de efectos (golpes sí, música sostenida no) correcta\n");
    return 0;
}

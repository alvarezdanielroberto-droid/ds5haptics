// SPDX-License-Identifier: MPL-2.0
// This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
// If a copy of the MPL was not distributed with this file, You can obtain one at
// https://mozilla.org/MPL/2.0/.
//
// effects_sep.h — EXPERIMENTAL: separa los "golpes" del sonido del juego (pisadas, disparos,
// impactos, puertas, mecanismos) de lo que suena sostenido (la música, los acordes, los
// zumbidos), para mandarlos al parlante del mando junto con las voces de la IA (portable).
//
// Cómo: separación armónica/percusiva (HPSS, Fitzgerald 2010) en tiempo real. El sonido se
// pasa a frecuencias en ventanas de 10,7 ms cada 2,7 ms; en cada frecuencia se compara el
// momento actual con la mediana de los últimos ~150 ms:
//   - lo que ya venía sonando igual (una nota, un acorde, un colchón de música) es "armónico";
//   - lo que aparece de golpe en muchas frecuencias a la vez (un golpe, un paso) es "percusivo".
// Solo pasa lo percusivo. Mira solo hacia atrás: no agrega espera (solo los 10,7 ms de la ventana).
//
// Límite: la batería de la música también es percusiva, así que puede pasar bajita.
#pragma once
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstddef>
#include <vector>

#include "voice_ai.h"   // VoiceBiquad

namespace ds5 {

// FFT de base 2 en el lugar (tw = giros e^(-2*pi*i*k/n), k < n/2)
inline void fftRadix2(std::vector<std::complex<float>>& a, const std::vector<std::complex<float>>& tw, bool inverse) {
    const size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; ++i) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        const size_t step = n / len;
        for (size_t i = 0; i < n; i += len)
            for (size_t j = 0; j < len / 2; ++j) {
                std::complex<float> w = tw[j * step];
                if (inverse) w = std::conj(w);
                const std::complex<float> u = a[i + j], v = a[i + j + len / 2] * w;
                a[i + j] = u + v;
                a[i + j + len / 2] = u - v;
            }
    }
}

class EffectsSeparator {
public:
    static constexpr size_t kN = 512;        // ventana: 10,7 ms a 48 kHz (menos demora)
    static constexpr size_t kHop = 128;      // 2,7 ms
    static constexpr size_t kBins = kN / 2 + 1;
    static constexpr size_t kTime = 57;      // historia para lo "sostenido": ~150 ms
    static constexpr size_t kFreq = 9;       // vecinos en frecuencia para lo "de golpe"

    EffectsSeparator() {
        win_.resize(kN);
        for (size_t i = 0; i < kN; ++i) win_[i] = float(std::sqrt(0.5 - 0.5 * std::cos(2.0 * 3.14159265358979 * double(i) / double(kN))));
        in_.assign(kN, 0.0f);
        ola_.assign(kN, 0.0f);
        hist_.assign(kTime * kBins, 0.0f);
        spec_.resize(kN);
        mag_.resize(kBins);
        tmp_.resize(std::max(kTime, kFreq));
        // Tabla de giros para la FFT
        tw_.resize(kN / 2);
        for (size_t k = 0; k < kN / 2; ++k) tw_[k] = std::polar(1.0f, float(-2.0 * 3.14159265358979 * double(k) / double(kN)));
    }

    // Voces a sacar de los efectos (de VoiceSpectrum): por cada frecuencia, cuánto de lo que
    // suena es voz. nullptr = no sacar voces.
    void setVoice(const std::vector<float>* voiceMag) { voice_ = voiceMag; }

    // Mono a 48 kHz. Agrega a 'out' exactamente n muestras (la parte "de golpe", 10,7 ms después).
    void process(const float* x, size_t n, std::vector<float>& out) {
        for (size_t i = 0; i < n; ++i) {
            in_[fill_++] = x[i];
            out.push_back(ola_[outPos_]);
            ola_[outPos_] = 0.0f;
            if (++outPos_ == kHop) {
                // Correr la salida un salto
                std::copy(ola_.begin() + kHop, ola_.end(), ola_.begin());
                std::fill(ola_.end() - kHop, ola_.end(), 0.0f);
                outPos_ = 0;
            }
            if (fill_ == kN) {
                frame();
                std::copy(in_.begin() + kHop, in_.end(), in_.begin());
                fill_ = kN - kHop;
            }
        }
    }

private:
    void frame() {
        for (size_t i = 0; i < kN; ++i) spec_[i] = std::complex<float>(in_[i] * win_[i], 0.0f);
        fft(spec_, false);
        for (size_t k = 0; k < kBins; ++k) mag_[k] = std::abs(spec_[k]);
        // Guardar en la historia (anillo) y calcular las máscaras
        float* row = &hist_[histPos_ * kBins];
        std::copy(mag_.begin(), mag_.end(), row);
        histPos_ = (histPos_ + 1) % kTime;
        if (histCount_ < kTime) ++histCount_;
        for (size_t k = 0; k < kBins; ++k) {
            // Sostenido: mediana en el tiempo de esta frecuencia
            for (size_t t = 0; t < histCount_; ++t) tmp_[t] = hist_[t * kBins + k];
            std::nth_element(tmp_.begin(), tmp_.begin() + histCount_ / 2, tmp_.begin() + histCount_);
            const float h = tmp_[histCount_ / 2];
            // De golpe: mediana en frecuencia del momento actual
            const size_t a = k >= kFreq / 2 ? k - kFreq / 2 : 0, b = std::min(kBins, k + kFreq / 2 + 1);
            for (size_t j = a; j < b; ++j) tmp_[j - a] = mag_[j];
            std::nth_element(tmp_.begin(), tmp_.begin() + (b - a) / 2, tmp_.begin() + (b - a));
            const float p = tmp_[(b - a) / 2];
            // Máscara suave (Wiener), más estricta con lo sostenido (así no se cuela la música)
            const float p2 = p * p, h2 = 5.0f * h * h;
            float m = p2 + h2 > 1e-12f ? p2 / (p2 + h2) : 0.0f;
            // Sin las voces: donde la voz explica casi todo lo que suena, esa frecuencia se apaga
            if (voice_ && k < voice_->size()) {
                const float v = (*voice_)[k], m2 = mag_[k] * mag_[k] + 1e-12f;
                m *= std::max(0.0f, 1.0f - kVoiceBeta * v * v / m2);
            }
            spec_[k] *= m;
            if (k > 0 && k < kN / 2) spec_[kN - k] = std::conj(spec_[k]);
        }
        fft(spec_, true);
        // Sumar con superposición (ventana raíz de Hann en los dos lados, 75 %: suma 2)
        const float s = 0.5f / float(kN);
        for (size_t i = 0; i < kN; ++i) ola_[i] += spec_[i].real() * win_[i] * s;
    }

    void fft(std::vector<std::complex<float>>& a, bool inverse) { fftRadix2(a, tw_, inverse); }

    static constexpr float kVoiceBeta = 2.5f;   // qué tan a fondo se borra la voz
    std::vector<float> win_, in_, ola_, hist_, mag_, tmp_;
    std::vector<std::complex<float>> spec_, tw_;
    size_t fill_ = kN - kHop, outPos_ = 0, histPos_ = 0, histCount_ = 0;
    const std::vector<float>* voice_ = nullptr;
};

// Cuánto suena la voz en cada frecuencia, a partir de las voces que separa la IA. La IA las
// entrega ~30-40 ms tarde; para no atrasar los efectos, se usa lo último que se sabe y se
// "sostiene" ~120 ms (una sílaba dura más que eso), así la voz se borra de los efectos sin
// esperarla. Solo se escapa el arranque de cada frase.
class VoiceSpectrum {
public:
    static constexpr size_t kN = EffectsSeparator::kN, kHop = EffectsSeparator::kHop, kBins = kN / 2 + 1;

    VoiceSpectrum() {
        win_.resize(kN);
        for (size_t i = 0; i < kN; ++i) win_[i] = float(std::sqrt(0.5 - 0.5 * std::cos(2.0 * 3.14159265358979 * double(i) / double(kN))));
        in_.assign(kN, 0.0f);
        mag_.assign(kBins, 0.0f);
        spec_.resize(kN);
        tw_.resize(kN / 2);
        for (size_t k = 0; k < kN / 2; ++k) tw_[k] = std::polar(1.0f, float(-2.0 * 3.14159265358979 * double(k) / double(kN)));
    }

    // Voces separadas por la IA (mono, 48 kHz)
    void process(const float* x, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            in_[fill_++] = x[i];
            if (fill_ == kN) {
                frame();
                std::copy(in_.begin() + kHop, in_.end(), in_.begin());
                fill_ = kN - kHop;
            }
        }
    }

    const std::vector<float>& magnitudes() const { return mag_; }

private:
    void frame() {
        for (size_t i = 0; i < kN; ++i) spec_[i] = std::complex<float>(in_[i] * win_[i], 0.0f);
        fftRadix2(spec_, tw_, false);
        for (size_t k = 0; k < kBins; ++k) {
            // Un poco más ancho (la voz de ahora no está justo en las mismas frecuencias que hace 30 ms)
            float a = std::abs(spec_[k]);
            if (k > 0) a = std::max(a, 0.7f * std::abs(spec_[k - 1]));
            if (k + 1 < kBins) a = std::max(a, 0.7f * std::abs(spec_[k + 1]));
            mag_[k] = a > mag_[k] ? a : mag_[k] * kRelease;
        }
    }

    static constexpr float kRelease = 0.972f;   // ~120 ms (un cuadro cada 2,7 ms)
    std::vector<float> win_, in_, mag_;
    std::vector<std::complex<float>> spec_, tw_;
    size_t fill_ = kN - kHop;
};

// Volumen de los efectos: relativo al volumen general del juego (no se suben los golpes
// chiquitos que quedan de la música), banda 250 Hz - 9 kHz, con compuerta suave.
class EffectsLeveler {
public:
    EffectsLeveler() {
        hp_.highpass(48000.0f, 250.0f);   // el parlante no da graves: así no pasan los bajos de la música
        lp_.lowpass(48000.0f, 9000.0f);
    }
    void setGain(float g) { gain_ = g; }

    // full = el sonido completo del juego (mono); e = la parte "de golpe"
    float run(float full, float e) {
        e = lp_.run(hp_.run(e));
        ef_ += (full * full - ef_) * kAvg;
        const float lf = std::sqrt(ef_);
        ref_ = lf > ref_ ? ref_ + (lf - ref_) * kAtk : std::max(ref_ * kRel, kRefMin);
        ee_ += (e * e - ee_) * kAvg;
        const float le = std::sqrt(ee_);
        // Compuerta: solo golpes que se destacan del resto del sonido
        if (le > kFloor && le > ref_ * kRatio) hold_ = kHold;
        else if (hold_ > 0) --hold_;
        const float gt = hold_ > 0 ? 1.0f : 0.0f;
        gate_ += (gt - gate_) * (gt > gate_ ? kGateOpen : kGateClose);
        return std::tanh(e * (kTarget / ref_) * gate_ * gain_);
    }

private:
    static constexpr float kTarget = 0.35f;
    static constexpr float kRefMin = 0.02f;       // amplificación máxima ~17x
    static constexpr float kFloor = 0.002f;
    static constexpr float kRatio = 0.16f;        // el golpe tiene que ser >16 % del nivel general
    static constexpr float kAvg = 0.0007f;        // ~30 ms
    static constexpr float kAtk = 0.00007f;       // ~0,3 s
    static constexpr float kRel = 0.999993f;      // ~3 s
    static constexpr int kHold = 4800;            // 100 ms
    static constexpr float kGateOpen = 0.01f;     // ~2 ms: los golpes empiezan de golpe
    static constexpr float kGateClose = 0.0002f;  // ~100 ms
    VoiceBiquad hp_, lp_;
    float ef_ = 0, ee_ = 0, ref_ = kRefMin, gain_ = 1.0f, gate_ = 0;
    int hold_ = 0;
};

}  // namespace ds5

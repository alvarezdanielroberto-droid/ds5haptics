// SPDX-License-Identifier: MPL-2.0
// This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
// If a copy of the MPL was not distributed with this file, You can obtain one at
// https://mozilla.org/MPL/2.0/.
//
// voice_ai.h — EXPERIMENTAL: saca las voces del sonido del juego con IA (DeepFilterNet 3,
// MIT/Apache-2.0, de Hendrik Schröter) para el parlante del mando, sin la música ni los efectos.
//
// DeepFilterNet es una red chica hecha para limpiar la voz en tiempo real: procesa cuadros de
// 10 ms (480 muestras a 48 kHz, mono) con ~30-40 ms de atraso, en un solo núcleo.
//
//   FrameProcessor: junta el sonido en cuadros del tamaño que pide la IA (portable).
//   VoiceLeveler:   nivela el volumen de las voces (el juego puede tenerlas bajas) (portable).
//   DeepFilter:     carga deepfilter.dll y su modelo SOLO si se pide (Windows). Si no están,
//                   ds5haptics sigue igual que siempre.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace ds5 {

class FrameProcessor {
public:
    using Fn = std::function<void(float* in, float* out)>;

    void setup(size_t hop, Fn fn) {
        hop_ = hop;
        fn_ = std::move(fn);
        in_.clear();
        tmp_.assign(hop_, 0.0f);
    }
    bool ready() const { return hop_ > 0 && static_cast<bool>(fn_); }

    // Mono; agrega a 'out' un cuadro procesado por cada cuadro completo que entra
    void process(const float* x, size_t n, std::vector<float>& out) {
        if (!ready()) return;
        for (size_t i = 0; i < n; ++i) {
            in_.push_back(x[i]);
            if (in_.size() == hop_) {
                fn_(in_.data(), tmp_.data());
                out.insert(out.end(), tmp_.begin(), tmp_.end());
                in_.clear();
            }
        }
    }

private:
    size_t hop_ = 0;
    Fn fn_;
    std::vector<float> in_, tmp_;
};

// Filtro de 2.º orden (RBJ), para recortar lo que no es voz después de la IA
class VoiceBiquad {
public:
    void highpass(float fs, float fc) { set(fs, fc, true); }
    void lowpass(float fs, float fc) { set(fs, fc, false); }
    float run(float x) {
        const float y = b0_ * x + z1_;
        z1_ = b1_ * x - a1_ * y + z2_;
        z2_ = b2_ * x - a2_ * y;
        return y;
    }

private:
    void set(float fs, float fc, bool hp) {
        const float w = 2.0f * 3.14159265f * fc / fs, c = std::cos(w), al = std::sin(w) / (2.0f * 0.70710678f);
        const float a0 = 1.0f + al;
        b0_ = (hp ? (1.0f + c) : (1.0f - c)) / 2.0f / a0;
        b1_ = (hp ? -(1.0f + c) : (1.0f - c)) / a0;
        b2_ = b0_;
        a1_ = -2.0f * c / a0;
        a2_ = (1.0f - al) / a0;
    }
    float b0_ = 1, b1_ = 0, b2_ = 0, a1_ = 0, a2_ = 0, z1_ = 0, z2_ = 0;
};

// Después de la IA: deja solo la banda de la voz (150 Hz - 4,5 kHz, así no pasan los
// chasquidos muy agudos) y la lleva a un volumen parejo, sin cortes bruscos:
//   - compuerta suave: se abre en 5 ms, espera 200 ms y se cierra en ~150 ms, así no recorta
//     el final de las sílabas ni deja pasar el siseo de fondo entre frases;
//   - volumen: sube despacio (~0,3 s) hasta 12x si la voz está baja, sin saturar.
class VoiceLeveler {
public:
    VoiceLeveler() {
        hp_.highpass(48000.0f, 150.0f);
        lp1_.lowpass(48000.0f, 4500.0f);
        lp2_.lowpass(48000.0f, 4500.0f);
    }
    void setGain(float g) { gain_ = g; }

    float run(float v) {
        v = lp2_.run(lp1_.run(hp_.run(v)));
        e_ += (v * v - e_) * kAvg;
        const float lvl = std::sqrt(e_);
        // Compuerta
        if (lvl > kFloor) hold_ = kHold;
        else if (hold_ > 0) --hold_;
        const float gt = hold_ > 0 ? 1.0f : 0.0f;
        gate_ += (gt - gate_) * (gt > gate_ ? kGateOpen : kGateClose);
        // Volumen: referencia = nivel de la voz de los últimos segundos
        if (hold_ > 0) ref_ = lvl > ref_ ? ref_ + (lvl - ref_) * kAtk : std::max(ref_ * kRel, kRefMin);
        const float g = kTarget / ref_;
        return std::tanh(v * g * gate_ * gain_);
    }

private:
    static constexpr float kTarget = 0.3f;
    static constexpr float kRefMin = 0.025f;     // amplificación máxima 12x
    static constexpr float kFloor = 0.002f;
    static constexpr float kAvg = 0.0007f;       // ~30 ms a 48 kHz
    static constexpr float kAtk = 0.00007f;      // ~0,3 s
    static constexpr float kRel = 0.999993f;     // ~3 s
    static constexpr int kHold = 9600;           // 200 ms
    static constexpr float kGateOpen = 0.004f;   // ~5 ms
    static constexpr float kGateClose = 0.00014f;   // ~150 ms
    VoiceBiquad hp_, lp1_, lp2_;
    float e_ = 0, ref_ = kRefMin, gain_ = 1.0f, gate_ = 0;
    int hold_ = 0;
};

}  // namespace ds5

#ifdef _WIN32
#include <windows.h>

namespace ds5 {

// deepfilter.dll (DeepFilterNet libDF, compilado con la función "capi")
class DeepFilter {
public:
    ~DeepFilter() { unload(); }

    // dir = carpeta del programa. Devuelve false (con el motivo en error()) si falta algo.
    bool load(const std::wstring& dir) {
        if (st_) return true;
        const std::wstring dll = dir + L"\\deepfilter.dll", model = dir + L"\\DeepFilterNet3_onnx.tar.gz";
        if (GetFileAttributesW(dll.c_str()) == INVALID_FILE_ATTRIBUTES) { err_ = "falta deepfilter.dll"; return false; }
        // Sin el modelo, la librería se cerraría sola (no puede avisar): revisarlo antes
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (!GetFileAttributesExW(model.c_str(), GetFileExInfoStandard, &fa)) { err_ = "falta DeepFilterNet3_onnx.tar.gz"; return false; }
        if (fa.nFileSizeHigh == 0 && fa.nFileSizeLow < 100 * 1024) { err_ = "DeepFilterNet3_onnx.tar.gz incompleto"; return false; }
        mod_ = LoadLibraryW(dll.c_str());
        if (!mod_) { err_ = "no se pudo cargar deepfilter.dll"; return false; }
        create_ = reinterpret_cast<CreateFn>(reinterpret_cast<void*>(GetProcAddress(mod_, "df_create")));
        frameLen_ = reinterpret_cast<FrameLenFn>(reinterpret_cast<void*>(GetProcAddress(mod_, "df_get_frame_length")));
        process_ = reinterpret_cast<ProcessFn>(reinterpret_cast<void*>(GetProcAddress(mod_, "df_process_frame")));
        free_ = reinterpret_cast<FreeFn>(reinterpret_cast<void*>(GetProcAddress(mod_, "df_free")));
        setAtten_ = reinterpret_cast<AttenFn>(reinterpret_cast<void*>(GetProcAddress(mod_, "df_set_atten_lim")));
        if (!create_ || !frameLen_ || !process_ || !free_) { err_ = "deepfilter.dll no tiene las funciones esperadas"; unload(); return false; }
        // Ruta del modelo en UTF-8 (la librería es de Rust)
        std::string m8;
        {
            int n = WideCharToMultiByte(CP_UTF8, 0, model.c_str(), -1, nullptr, 0, nullptr, nullptr);
            m8.resize(n > 0 ? size_t(n) : 0);
            if (n > 0) WideCharToMultiByte(CP_UTF8, 0, model.c_str(), -1, &m8[0], n, nullptr, nullptr);
        }
        st_ = create_(m8.c_str(), 100.0f, "error");   // 100 dB: deja solo la voz
        if (!st_) { err_ = "DeepFilterNet no pudo abrir el modelo"; unload(); return false; }
        if (setAtten_) setAtten_(st_, 100.0f);
        hop_ = frameLen_(st_);
        if (hop_ == 0 || hop_ > 4800) { err_ = "tamaño de cuadro inesperado"; unload(); return false; }
        return true;
    }

    // Cuánto (dB) se baja lo que no es voz
    void setAttenuation(float db) {
        if (st_ && setAtten_) setAtten_(st_, db);
    }

    size_t hop() const { return hop_; }
    bool loaded() const { return st_ != nullptr; }
    const std::string& error() const { return err_; }

    // Un cuadro de hop() muestras mono a 48 kHz
    void process(float* in, float* out) {
        if (st_) process_(st_, in, out);
    }

    void unload() {
        if (st_ && free_) free_(st_);
        st_ = nullptr;
        if (mod_) FreeLibrary(mod_);
        mod_ = nullptr;
        hop_ = 0;
    }

private:
    typedef void* (*CreateFn)(const char*, float, const char*);
    typedef size_t (*FrameLenFn)(void*);
    typedef float (*ProcessFn)(void*, float*, float*);
    typedef void (*FreeFn)(void*);
    typedef void (*AttenFn)(void*, float);

    HMODULE mod_ = nullptr;
    void* st_ = nullptr;
    CreateFn create_ = nullptr;
    FrameLenFn frameLen_ = nullptr;
    ProcessFn process_ = nullptr;
    FreeFn free_ = nullptr;
    AttenFn setAtten_ = nullptr;
    size_t hop_ = 0;
    std::string err_;
};

}  // namespace ds5
#endif

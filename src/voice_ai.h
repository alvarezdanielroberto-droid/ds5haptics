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

// Lleva las voces a un volumen parejo: sube rápido si la voz está baja (hasta 30x) y no
// amplifica el silencio
class VoiceLeveler {
public:
    void setGain(float g) { gain_ = g; }

    float run(float v) {
        // nivel de la voz: RMS con ~30 ms; referencia: el pico de los últimos ~3 s
        e_ += (v * v - e_) * kAvg;
        const float lvl = std::sqrt(e_);
        ref_ = lvl > ref_ ? ref_ + (lvl - ref_) * kAtk : std::max(ref_ * kRel, kRefMin);
        float g = kTarget / ref_;
        if (lvl < kFloor) g *= lvl / kFloor;   // silencio: no levantar el ruido de fondo
        return std::tanh(v * g * gain_);
    }

private:
    static constexpr float kTarget = 0.35f;
    static constexpr float kRefMin = 0.0117f;   // amplificación máxima ~30x
    static constexpr float kFloor = 0.0015f;
    static constexpr float kAvg = 0.0007f;      // ~30 ms a 48 kHz
    static constexpr float kAtk = 0.0004f;      // ~50 ms
    static constexpr float kRel = 0.999993f;    // ~3 s
    float e_ = 0, ref_ = kRefMin, gain_ = 1.0f;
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

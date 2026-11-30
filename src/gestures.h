// SPDX-License-Identifier: MPL-2.0
// This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
// If a copy of the MPL was not distributed with this file, You can obtain one at
// https://mozilla.org/MPL/2.0/.
//
// gestures.h — Gestos del mando que usa ds5haptics (portable):
//   - Toque del botón de micrófono (para mostrar u ocultar las estadísticas).
//   - Agitar el mando con fuerza (para cambiar de modo).
//
// Trabaja sobre el reporte de entrada en formato USB (0x01, 64 bytes):
//   byte 10, bit 2 = botón de micrófono; bytes 22..27 = acelerómetro X/Y/Z (int16, ~8192 por g).
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>

namespace ds5 {

class Gestures {
public:
    struct Events {
        bool micPressed = false;  // el botón de micrófono se acaba de apretar
        bool shaken = false;      // se agitó el mando
        bool playing = false;     // el jugador está usando el mando (botones, palancas o gatillos)
    };

    // Llamar al (re)conectar: durante un rato no se cuentan los botones
    void reset(uint32_t nowMs) {
        micDown_ = true;
        ignoreUntil_ = nowMs + 1500;
        peaks_ = 0;
        lastPeak_ = 0;
        firstPeak_ = 0;
        lastSign_ = 0;
        cooldownUntil_ = nowMs + 1500;
    }

    Events feed(const uint8_t usb[64], uint32_t nowMs) {
        Events ev;
        // ---- botón de micrófono: flanco de subida ----
        bool mic = (usb[10] & 0x04) != 0;
        if (mic && !micDown_ && int32_t(nowMs - ignoreUntil_) >= 0) ev.micPressed = true;
        micDown_ = mic;

        // ---- ¿está jugando? algún botón apretado, una palanca movida o un gatillo apretado ----
        {
            auto off = [](uint8_t v) { return v > 128 ? v - 128 : 128 - v; };
            const bool sticks = off(usb[1]) > 48 || off(usb[2]) > 48 || off(usb[3]) > 48 || off(usb[4]) > 48;
            const bool trig = usb[5] > 40 || usb[6] > 40;
            const bool buttons = (usb[8] & 0xF0) || (usb[8] & 0x0F) != 8 || usb[9] || (usb[10] & 0x03);
            ev.playing = sticks || trig || buttons;
        }

        // ---- sacudida: varios picos de aceleración fuertes, en sentidos alternados, en poco tiempo ----
        float ax = s16(usb + 22) / kPerG, ay = s16(usb + 24) / kPerG, az = s16(usb + 26) / kPerG;
        float mag = std::sqrt(ax * ax + ay * ay + az * az);
        float dev = mag - 1.0f;   // en reposo la gravedad da ~1 g
        if (firstPeak_ && nowMs - firstPeak_ > kWindowMs) { peaks_ = 0; firstPeak_ = 0; lastSign_ = 0; }
        if (int32_t(nowMs - cooldownUntil_) >= 0 && std::fabs(dev) > kPeakG && nowMs - lastPeak_ >= kMinGapMs) {
            // Sentido del pico: el eje con más aceleración (al agitar, va y viene)
            float big = ax;
            if (std::fabs(ay) > std::fabs(big)) big = ay;
            if (std::fabs(az) > std::fabs(big)) big = az;
            int sign = big >= 0 ? 1 : -1;
            if (sign != lastSign_) {
                if (!peaks_) firstPeak_ = nowMs;
                ++peaks_;
                lastSign_ = sign;
                lastPeak_ = nowMs;
                if (peaks_ >= kPeaksNeeded) {
                    ev.shaken = true;
                    peaks_ = 0;
                    firstPeak_ = 0;
                    lastSign_ = 0;
                    cooldownUntil_ = nowMs + kCooldownMs;
                }
            }
        }
        return ev;
    }

    static constexpr float kPerG = 8192.0f;
    static constexpr float kPeakG = 1.6f;        // pico: 1,6 g por encima o por debajo de la gravedad
    static constexpr uint32_t kMinGapMs = 60;    // entre picos
    static constexpr uint32_t kWindowMs = 1200;  // todos los picos dentro de 1,2 s
    static constexpr int kPeaksNeeded = 5;       // ida y vuelta, ida y vuelta, ida
    static constexpr uint32_t kCooldownMs = 2500;

private:
    static int16_t s16(const uint8_t* p) { return int16_t(uint16_t(p[0]) | uint16_t(p[1]) << 8); }

    bool micDown_ = true;
    uint32_t ignoreUntil_ = 0;
    int peaks_ = 0;
    uint32_t lastPeak_ = 0, firstPeak_ = 0, cooldownUntil_ = 0;
    int lastSign_ = 0;
};

}  // namespace ds5

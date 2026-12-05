// SPDX-License-Identifier: MPL-2.0
// This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
// If a copy of the MPL was not distributed with this file, You can obtain one at
// https://mozilla.org/MPL/2.0/.
//
// usb_audio.h — Con el DualSense conectado por cable, Windows lo ve como una placa de sonido
// de 4 canales: 1 y 2 van a los auriculares / el parlante, 3 y 4 a los actuadores de la
// háptica. UsbAudioOut manda sonido directo a esa placa (WASAPI, modo compartido, con el búfer
// más chico que permita Windows), sin Bluetooth ni Opus de por medio: mucha menos demora.
// Solo Windows. Incluir después de <windows.h> y de wasapi_capture.h (usa Com<>).
#pragma once
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <endpointvolume.h>
#include <mmreg.h>
#include <propidl.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace ds5 {

class UsbAudioOut {
public:
    // Llena 'frames' frames de 4 canales float (intercalados: 1,2,3,4,1,2,...)
    using Fill = std::function<void(float* out4, size_t frames)>;

    ~UsbAudioOut() { stop(); }

    // Salida de audio del DualSense conectado por cable ("Altavoces (DualSense Wireless
    // Controller)"). Devuelve el id de WASAPI, o "" si no hay. 'name' recibe el nombre.
    static std::wstring findController(std::wstring* name = nullptr) {
        std::wstring found;
        Com<IMMDeviceEnumerator> en;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    __uuidof(IMMDeviceEnumerator), en.putVoid()))) return found;
        Com<IMMDeviceCollection> col;
        if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, col.put()))) return found;
        UINT n = 0;
        col->GetCount(&n);
        for (UINT i = 0; i < n && found.empty(); ++i) {
            Com<IMMDevice> dev;
            if (FAILED(col->Item(i, dev.put()))) continue;
            std::wstring nm = endpointName(dev.get()), low = nm;
            for (auto& c : low) c = wchar_t(std::towlower(c));
            if (low.find(L"dualsense") == std::wstring::npos && low.find(L"wireless controller") == std::wstring::npos) continue;
            LPWSTR s = nullptr;
            if (SUCCEEDED(dev->GetId(&s)) && s) { found = s; CoTaskMemFree(s); }
            if (name) *name = nm;
        }
        return found;
    }

    // Todas las salidas de audio que parecen de un DualSense (el real por cable y, en modo ps5,
    // también el virtual de ds5haptics)
    static std::vector<std::wstring> findAllControllers() {
        std::vector<std::wstring> all;
        Com<IMMDeviceEnumerator> en;
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    __uuidof(IMMDeviceEnumerator), en.putVoid()))) return all;
        Com<IMMDeviceCollection> col;
        if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, col.put()))) return all;
        UINT n = 0;
        col->GetCount(&n);
        for (UINT i = 0; i < n; ++i) {
            Com<IMMDevice> dev;
            if (FAILED(col->Item(i, dev.put()))) continue;
            std::wstring low = endpointName(dev.get());
            for (auto& c : low) c = wchar_t(std::towlower(c));
            if (low.find(L"dualsense") == std::wstring::npos && low.find(L"wireless controller") == std::wstring::npos) continue;
            LPWSTR id = nullptr;
            if (SUCCEEDED(dev->GetId(&id)) && id) { all.push_back(id); CoTaskMemFree(id); }
        }
        return all;
    }

    // Abre la salida y arranca el hilo que la va llenando. false (y error()) si no se pudo.
    bool start(const std::wstring& id, Fill fill) {
        stop();
        id_ = id;
        fill_ = std::move(fill);
        running_ = true;
        ready_ = 0;
        thread_ = std::thread([this] { run(); });
        while (ready_ == 0) Sleep(5);
        return ready_ > 0;
    }

    void stop() {
        running_ = false;
        if (thread_.joinable()) thread_.join();
    }

    bool running() const { return running_ && ready_ > 0; }
    const std::string& error() const { return err_; }
    // Descripción del formato y la demora (para el registro)
    const std::string& description() const { return desc_; }
    double latencyMs() const { return latencyMs_; }
    unsigned underruns() const { return underruns_; }

private:
    static std::wstring endpointName(IMMDevice* dev) {
        static const PROPERTYKEY kName = {{0xa45c254e, 0xdf1c, 0x4efd, {0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0}}, 14};
        std::wstring r;
        Com<IPropertyStore> props;
        if (FAILED(dev->OpenPropertyStore(STGM_READ, props.put()))) return r;
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(props->GetValue(kName, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) r = pv.pwszVal;
        PropVariantClear(&pv);
        return r;
    }

    void fail(const char* what, HRESULT hr) {
        char b[160];
        std::snprintf(b, sizeof(b), "%s (0x%08lX)", what, (unsigned long)hr);
        err_ = b;
        if (ready_ == 0) ready_ = -1;
    }

    void run() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        session();
        running_ = false;
        CoUninitialize();
    }

    void session() {
        Com<IMMDeviceEnumerator> en;
        Com<IMMDevice> dev;
        Com<IAudioClient> client;
        Com<IAudioRenderClient> render;
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), en.putVoid());
        if (FAILED(hr)) return fail("CoCreateInstance", hr);
        if (FAILED(hr = en->GetDevice(id_.c_str(), dev.put()))) return fail("GetDevice", hr);
        if (FAILED(hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.putVoid()))) return fail("Activate", hr);
        WAVEFORMATEX* wfx = nullptr;
        if (FAILED(hr = client->GetMixFormat(&wfx)) || !wfx) return fail("GetMixFormat", hr);
        const unsigned rate = wfx->nSamplesPerSec, ch = wfx->nChannels, bits = wfx->wBitsPerSample, block = wfx->nBlockAlign;
        bool isFloat = wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
        if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22)
            isFloat = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(wfx)->SubFormat.Data1 == 3;
        REFERENCE_TIME defPeriod = 0, minPeriod = 0;
        client->GetDevicePeriod(&defPeriod, &minPeriod);
        // Período corto (Windows 10+, IAudioClient3): el motor de audio de Windows trabaja de a
        // ~3 ms en vez de 10 ms para esta salida. Si no se puede, el modo compartido de siempre.
        bool lowLat = false;
        {
            Com<IAudioClient3> c3;
            if (SUCCEEDED(client->QueryInterface(__uuidof(IAudioClient3), c3.putVoid())) && c3) {
                UINT32 defF = 0, fundF = 0, minF = 0, maxF = 0;
                if (SUCCEEDED(c3->GetSharedModeEnginePeriod(wfx, &defF, &fundF, &minF, &maxF)) && fundF && minF && minF < defF) {
                    UINT32 want = std::max<UINT32>(minF, rate * 3 / 1000);   // al menos 3 ms
                    want = (want + fundF - 1) / fundF * fundF;
                    want = std::min(want, defF);
                    if (SUCCEEDED(c3->InitializeSharedAudioStream(AUDCLNT_STREAMFLAGS_EVENTCALLBACK, want, wfx, nullptr))) {
                        lowLat = true;
                        defPeriod = REFERENCE_TIME(double(want) * 1e7 / double(rate));
                    }
                }
            }
        }
        // Si no: búfer de 2 períodos del motor de audio (en general 2 x 10 ms), con aviso por evento
        hr = lowLat ? S_OK : client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, wfx, nullptr);
        CoTaskMemFree(wfx);
        if (FAILED(hr)) return fail("Initialize", hr);
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!ev || FAILED(hr = client->SetEventHandle(ev))) { if (ev) CloseHandle(ev); return fail("SetEventHandle", hr); }
        if (FAILED(hr = client->GetService(__uuidof(IAudioRenderClient), render.putVoid()))) { CloseHandle(ev); return fail("GetService", hr); }
        UINT32 bufFrames = 0;
        client->GetBufferSize(&bufFrames);
        REFERENCE_TIME lat = 0;
        client->GetStreamLatency(&lat);
        latencyMs_ = double(lat) / 10000.0 + double(defPeriod) / 10000.0;
        {
            char b[200];
            std::snprintf(b, sizeof(b), "%u Hz, %u canales, %s; búfer %u frames (%.1f ms), período %.1f ms%s, demora ~%.0f ms",
                          rate, ch, isFloat ? "float" : (std::to_string(bits) + " bits").c_str(), bufFrames,
                          bufFrames * 1000.0 / rate, defPeriod / 10000.0, lowLat ? " (corto)" : "", latencyMs_);
            desc_ = b;
        }
        if (rate != 48000 || ch < 4 || (!isFloat && bits != 16 && bits != 32)) {
            CloseHandle(ev);
            err_ = "formato inesperado: " + desc_;
            if (ready_ == 0) ready_ = -1;
            return;
        }
        std::vector<float> tmp;
        // Arrancar con el búfer en silencio
        BYTE* data = nullptr;
        if (SUCCEEDED(render->GetBuffer(bufFrames, &data))) render->ReleaseBuffer(bufFrames, AUDCLNT_BUFFERFLAGS_SILENT);
        if (FAILED(hr = client->Start())) { CloseHandle(ev); return fail("Start", hr); }
        ready_ = 1;
        while (running_) {
            if (WaitForSingleObject(ev, 200) != WAIT_OBJECT_0) continue;
            UINT32 pad = 0;
            if (FAILED(client->GetCurrentPadding(&pad))) break;
            if (pad == 0) ++underruns_;
            const UINT32 n = bufFrames - pad;
            if (!n) continue;
            if (FAILED(render->GetBuffer(n, &data)) || !data) break;
            tmp.assign(size_t(n) * 4, 0.0f);
            if (fill_) fill_(tmp.data(), n);
            for (UINT32 i = 0; i < n; ++i) {
                BYTE* f = data + size_t(i) * block;
                for (unsigned c = 0; c < ch; ++c) {
                    const float v = c < 4 ? std::max(-1.0f, std::min(1.0f, tmp[size_t(i) * 4 + c])) : 0.0f;
                    if (isFloat) std::memcpy(f + c * 4, &v, 4);
                    else if (bits == 16) { const int16_t s = int16_t(v * 32767.0f); std::memcpy(f + c * 2, &s, 2); }
                    else { const int32_t s = int32_t(double(v) * 2147483647.0); std::memcpy(f + c * 4, &s, 4); }
                }
            }
            render->ReleaseBuffer(n, 0);
        }
        client->Stop();
        CloseHandle(ev);
    }

    std::wstring id_;
    Fill fill_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<int> ready_{0};
    std::atomic<unsigned> underruns_{0};
    std::string err_, desc_;
    double latencyMs_ = 0;
};

// Reporte de salida USB (0x02, 48 bytes) que prende el parlante del mando a todo volumen y
// deja la háptica en manos del audio (canales 3 y 4). Copia lo que mandan los juegos de PS5
// (02 A0 40 .. .. .. 64 .. 3C): volumen del parlante 0x64 y control de audio 0x3C; además
// saca el silencio / ahorro de energía del audio (byte 10) y pone la potencia de los motores
// al máximo (byte 37). path = ruta de salida (bits 4-5 del control de audio): 3 = parlante.
inline void buildUsbSpeakerReport(uint8_t out[48], uint8_t path, bool unmute = true, uint8_t volume = 0x64) {
    std::memset(out, 0, 48);
    out[0] = 0x02;
    out[1] = 0x20 | 0x80;                          // valid_flag0: volumen del parlante + control de audio
    out[2] = 0x40;                                 // valid_flag1: potencia de los motores (byte 37)
    out[6] = volume;                               // volumen del parlante
    out[8] = uint8_t(((path & 3) << 4) | 0x0C);    // control de audio: ruta + cancelación de eco/ruido
    if (unmute) {
        out[2] |= 0x02;                            // valid_flag1: silencios / ahorro de energía (byte 10)
        out[10] = 0x00;                            // nada silenciado, sin ahorro de energía
    }
}

// Volumen de Windows de esa salida (0..1) y si está silenciada. -1 si no se pudo leer.
inline float endpointVolume(const std::wstring& id, bool* muted) {
    float v = -1;
    Com<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), en.putVoid()))) return v;
    Com<IMMDevice> dev;
    if (FAILED(en->GetDevice(id.c_str(), dev.put()))) return v;
    Com<IAudioEndpointVolume> vol;
    if (FAILED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, vol.putVoid()))) return v;
    float s = 0;
    BOOL m = FALSE;
    if (SUCCEEDED(vol->GetMasterVolumeLevelScalar(&s))) v = s;
    if (muted && SUCCEEDED(vol->GetMute(&m))) *muted = m != FALSE;
    return v;
}

}  // namespace ds5

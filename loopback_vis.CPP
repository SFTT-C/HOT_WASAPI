// loopback_vis.cpp  (build as a DLL)
// Exposes simple audio metrics to QB64:
// - AudioInit(): start loopback capture thread
// - AudioGetBands8(b0..b7): 8 band energies 0..1000
// - AudioGetRmsPeak(rms, peak): 0..1000 each
// - AudioShutdown(): stop thread and release COM/WASAPI

#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <stdint.h>
#include <math.h>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "avrt.lib")

static HANDLE gThread = NULL;
static HANDLE gStopEvent = NULL;

static volatile LONG gBands[8] = {0};
static volatile LONG gRms = 0;
static volatile LONG gPeak = 0;

// Very small utility
static inline float clamp01(float x) { return x < 0 ? 0 : (x > 1 ? 1 : x); }

// Simple Goertzel for 8 bins (cheap-ish “spectrum”)
// We compute magnitudes at 8 target frequencies (Hz) per block.
static void compute_goertzel_8(const float* x, int N, int sampleRate, float* outMag8)
{
    // Log-ish spaced targets (tweak if you want)
    const float freqs[8] = { 60.f, 120.f, 250.f, 500.f, 1000.f, 2000.f, 4000.f, 8000.f };

    for (int k = 0; k < 8; k++) {
        float f = freqs[k];
        float w = 2.0f * 3.1415926535f * (f / (float)sampleRate);
        float cosw = cosf(w);
        float coeff = 2.0f * cosw;

        float s0 = 0.f, s1 = 0.f, s2 = 0.f;
        for (int n = 0; n < N; n++) {
            s0 = x[n] + coeff * s1 - s2;
            s2 = s1;
            s1 = s0;
        }
        // magnitude^2 ~= s1^2 + s2^2 - coeff*s1*s2
        float mag2 = s1*s1 + s2*s2 - coeff*s1*s2;
        if (mag2 < 0) mag2 = 0;
        outMag8[k] = sqrtf(mag2) / (float)N; // normalize a bit
    }
}

static DWORD WINAPI CaptureThread(LPVOID)
{
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr)) return 0;

    IMMDeviceEnumerator* pEnum = NULL;
    IMMDevice* pDevice = NULL;
    IAudioClient* pClient = NULL;
    IAudioCaptureClient* pCapture = NULL;
    WAVEFORMATEX* pwfx = NULL;

    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL,
                          __uuidof(IMMDeviceEnumerator), (void**)&pEnum);
    if (FAILED(hr)) goto done;

    hr = pEnum->GetDefaultAudioEndpoint(eRender, eConsole, &pDevice);
    if (FAILED(hr)) goto done;

    hr = pDevice->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void**)&pClient);
    if (FAILED(hr)) goto done;

    hr = pClient->GetMixFormat(&pwfx);
    if (FAILED(hr)) goto done;

    // Buffer duration ~ 50ms
    REFERENCE_TIME hnsBufferDuration = 50 * 10000;

    hr = pClient->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_LOOPBACK,
        hnsBufferDuration,
        0,
        pwfx,
        NULL
    );
    if (FAILED(hr)) goto done;

    hr = pClient->GetService(__uuidof(IAudioCaptureClient), (void**)&pCapture);
    if (FAILED(hr)) goto done;

    // Start capture
    hr = pClient->Start();
    if (FAILED(hr)) goto done;

    // Ask MMCSS for better timing
    DWORD taskIndex = 0;
    HANDLE hTask = AvSetMmThreadCharacteristicsA("Pro Audio", &taskIndex);

    // Processing buffers
    const int MAX_BLOCK = 2048;
    float monoBlock[MAX_BLOCK];

    int sampleRate = pwfx->nSamplesPerSec;
    int channels = pwfx->nChannels;
    bool isFloat =
        (pwfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) ||
        (pwfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
         ((WAVEFORMATEXTENSIBLE*)pwfx)->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);

    // Main loop
    while (WaitForSingleObject(gStopEvent, 0) == WAIT_TIMEOUT) {
        UINT32 packetLength = 0;
        hr = pCapture->GetNextPacketSize(&packetLength);
        if (FAILED(hr)) break;

        while (packetLength != 0) {
            BYTE* pData = NULL;
            UINT32 numFrames = 0;
            DWORD flags = 0;

            hr = pCapture->GetBuffer(&pData, &numFrames, &flags, NULL, NULL);
            if (FAILED(hr)) break;

            // Convert to mono float in monoBlock (cap to MAX_BLOCK)
            int N = (int)numFrames;
            if (N > MAX_BLOCK) N = MAX_BLOCK;

            float peak = 0.f;
            double sumsq = 0.0;

            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                for (int i = 0; i < N; i++) monoBlock[i] = 0.f;
            } else {
                if (isFloat) {
                    float* f = (float*)pData;
                    for (int i = 0; i < N; i++) {
                        float s = 0.f;
                        for (int ch = 0; ch < channels; ch++) {
                            s += f[i*channels + ch];
                        }
                        s /= (float)channels;
                        monoBlock[i] = s;
                        float a = fabsf(s);
                        if (a > peak) peak = a;
                        sumsq += (double)s * (double)s;
                    }
                } else {
                    // Assume 16-bit PCM if not float
                    int16_t* s16 = (int16_t*)pData;
                    for (int i = 0; i < N; i++) {
                        float s = 0.f;
                        for (int ch = 0; ch < channels; ch++) {
                            s += (float)s16[i*channels + ch] / 32768.f;
                        }
                        s /= (float)channels;
                        monoBlock[i] = s;
                        float a = fabsf(s);
                        if (a > peak) peak = a;
                        sumsq += (double)s * (double)s;
                    }
                }
            }

            float rms = (N > 0) ? (float)sqrt(sumsq / (double)N) : 0.f;

            // Compute 8 “bands”
            float mags[8];
            compute_goertzel_8(monoBlock, N, sampleRate, mags);

            // Basic normalization/compression (tweakable)
            // Convert to 0..1000 with mild log-ish compression
            for (int k = 0; k < 8; k++) {
                float v = mags[k] * 35.f;      // gain
                v = v / (1.f + v);            // soft-saturate to 0..1
                LONG out = (LONG)(clamp01(v) * 1000.f);
                InterlockedExchange((LONG*)&gBands[k], out);
            }

            LONG outRms  = (LONG)(clamp01(rms  * 2.2f) * 1000.f);
            LONG outPeak = (LONG)(clamp01(peak * 2.2f) * 1000.f);
            InterlockedExchange((LONG*)&gRms, outRms);
            InterlockedExchange((LONG*)&gPeak, outPeak);

            pCapture->ReleaseBuffer(numFrames);
            hr = pCapture->GetNextPacketSize(&packetLength);
            if (FAILED(hr)) { packetLength = 0; break; }
        }

        Sleep(5);
    }

    if (hTask) AvRevertMmThreadCharacteristics(hTask);
    pClient->Stop();

done:
    if (pwfx) CoTaskMemFree(pwfx);
    if (pCapture) pCapture->Release();
    if (pClient) pClient->Release();
    if (pDevice) pDevice->Release();
    if (pEnum) pEnum->Release();

    CoUninitialize();
    return 0;
}

extern "C" {

__declspec(dllexport) int __stdcall AudioInit()
{
    if (gThread) return 1;

    gStopEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!gStopEvent) return 0;

    gThread = CreateThread(NULL, 0, CaptureThread, NULL, 0, NULL);
    if (!gThread) {
        CloseHandle(gStopEvent);
        gStopEvent = NULL;
        return 0;
    }
    return 1;
}

__declspec(dllexport) void __stdcall AudioGetBands8(
    int* b0,int* b1,int* b2,int* b3,int* b4,int* b5,int* b6,int* b7)
{
    if (b0) *b0 = (int)gBands[0];
    if (b1) *b1 = (int)gBands[1];
    if (b2) *b2 = (int)gBands[2];
    if (b3) *b3 = (int)gBands[3];
    if (b4) *b4 = (int)gBands[4];
    if (b5) *b5 = (int)gBands[5];
    if (b6) *b6 = (int)gBands[6];
    if (b7) *b7 = (int)gBands[7];
}

__declspec(dllexport) void __stdcall AudioGetRmsPeak(int* rms, int* peak)
{
    if (rms) *rms = (int)gRms;
    if (peak) *peak = (int)gPeak;
}

__declspec(dllexport) void __stdcall AudioShutdown()
{
    if (!gThread) return;

    SetEvent(gStopEvent);
    WaitForSingleObject(gThread, 2000);

    CloseHandle(gThread);
    gThread = NULL;

    CloseHandle(gStopEvent);
    gStopEvent = NULL;
}

} // extern "C"

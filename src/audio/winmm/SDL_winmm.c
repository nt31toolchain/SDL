/*
  Simple DirectMedia Layer
  Copyright (C) 1997-2026 Sam Lantinga <slouken@libsdl.org>

  This software is provided 'as-is', without any express or implied
  warranty.  In no event will the authors be held liable for any damages
  arising from the use of this software.

  Permission is granted to anyone to use this software for any purpose,
  including commercial applications, and to alter it and redistribute it
  freely, subject to the following restrictions:

  1. The origin of this software must not be misrepresented; you must not
     claim that you wrote the original software. If you use this software
     in a product, an acknowledgment in the product documentation would be
     appreciated but is not required.
  2. Altered source versions must be plainly marked as such, and must not be
     misrepresented as being the original software.
  3. This notice may not be removed or altered from any source distribution.
*/
/* Altered source version (NT 3.1 SDK toolchain port; not part of upstream
   SDL): playback through waveOut of winmm.dll, for Windows NT 3.x, which
   has neither DirectSound nor WASAPI. */
#include "SDL_internal.h"

#ifdef SDL_AUDIO_DRIVER_WINMM

#include "../../core/windows/SDL_windows.h"
#include <mmsystem.h>

#include "../SDL_sysaudio.h"
#include "SDL_winmm.h"

// A buffer is done. CALLBACK_EVENT is newer than Windows NT 3.1.
static void CALLBACK WINMM_Callback(HWAVEOUT wave, UINT message, DWORD_PTR instance, DWORD_PTR parameter1,
                                    DWORD_PTR parameter2)
{
    if (message == WOM_DONE) {
        SetEvent((HANDLE)instance);
    }
}

static bool WINMM_WaitDevice(SDL_AudioDevice *device)
{
    struct SDL_PrivateAudioData *hidden = device->hidden;
    while (!SDL_GetAtomicInt(&device->shutdown)) {
        if (!(hidden->headers[hidden->next].dwFlags & WHDR_INQUEUE)) {
            return true;
        }
        WaitForSingleObject(hidden->event, 100);
    }
    return true;
}

static Uint8 *WINMM_GetDeviceBuf(SDL_AudioDevice *device, int *buffer_size)
{
    return (Uint8 *)device->hidden->headers[device->hidden->next].lpData;
}

static bool WINMM_PlayDevice(SDL_AudioDevice *device, const Uint8 *buffer, int buflen)
{
    struct SDL_PrivateAudioData *hidden = device->hidden;
    WAVEHDR *header = &hidden->headers[hidden->next];
    header->dwBufferLength = (DWORD)buflen;
    header->dwFlags &= ~WHDR_DONE;
    if (waveOutWrite(hidden->wave, header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
        return SDL_SetError("waveOutWrite failed");
    }
    hidden->next = (hidden->next + 1) % NUM_BUFFERS;
    return true;
}

static void WINMM_CloseDevice(SDL_AudioDevice *device)
{
    struct SDL_PrivateAudioData *hidden = device->hidden;
    int i;
    if (!hidden) {
        return;
    }
    if (hidden->wave) {
        waveOutReset(hidden->wave);
        for (i = 0; i < NUM_BUFFERS; i++) {
            if (hidden->headers[i].dwFlags & WHDR_PREPARED) {
                waveOutUnprepareHeader(hidden->wave, &hidden->headers[i], sizeof(WAVEHDR));
            }
        }
        waveOutClose(hidden->wave);
    }
    if (hidden->event) {
        CloseHandle(hidden->event);
    }
    SDL_free(hidden->mixbuf);
    SDL_free(hidden);
    device->hidden = NULL;
}

static bool WINMM_TryFormat(SDL_AudioDevice *device, WAVEFORMATEX *format)
{
    SDL_zerop(format);
    format->wFormatTag = WAVE_FORMAT_PCM;
    format->nChannels = (WORD)device->spec.channels;
    format->nSamplesPerSec = (DWORD)device->spec.freq;
    format->wBitsPerSample = (WORD)SDL_AUDIO_BITSIZE(device->spec.format);
    format->nBlockAlign = (WORD)(format->nChannels * (format->wBitsPerSample / 8));
    format->nAvgBytesPerSec = format->nSamplesPerSec * format->nBlockAlign;
    return waveOutOpen(NULL, WAVE_MAPPER, format, 0, 0, WAVE_FORMAT_QUERY) == MMSYSERR_NOERROR;
}

static bool WINMM_OpenDevice(SDL_AudioDevice *device)
{
    static const int rates[] = { 44100, 22050, 11025 };
    struct SDL_PrivateAudioData *hidden;
    WAVEFORMATEX format;
    bool found = false;
    int i;

    if (waveOutGetNumDevs() == 0) {
        return SDL_SetError("waveOut: the system has no output device");
    }
    hidden = (struct SDL_PrivateAudioData *)SDL_calloc(1, sizeof(*hidden));
    if (!hidden) {
        return false;
    }
    device->hidden = hidden;

    // waveOut of Windows NT 3.x has PCM with 8 or 16 bits and one or two channels.
    device->spec.format = SDL_AUDIO_BITSIZE(device->spec.format) == 8 ? SDL_AUDIO_U8 : SDL_AUDIO_S16;
    device->spec.channels = SDL_min(device->spec.channels, 2);
    found = WINMM_TryFormat(device, &format);
    for (i = 0; !found && i < (int)SDL_arraysize(rates); i++) {
        device->spec.freq = rates[i];
        found = WINMM_TryFormat(device, &format);
    }
    if (!found && device->spec.channels == 2) {
        device->spec.channels = 1;
        found = WINMM_TryFormat(device, &format);
    }
    if (!found && device->spec.format == SDL_AUDIO_S16) {
        device->spec.format = SDL_AUDIO_U8;
        found = WINMM_TryFormat(device, &format);
    }
    if (!found) {
        return SDL_SetError("waveOut: no supported format");
    }
    SDL_UpdatedAudioDeviceFormat(device);

    hidden->event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!hidden->event) {
        return WIN_SetError("CreateEvent");
    }
    if (waveOutOpen(&hidden->wave, WAVE_MAPPER, &format, (DWORD_PTR)WINMM_Callback, (DWORD_PTR)hidden->event,
                    CALLBACK_FUNCTION) !=
        MMSYSERR_NOERROR) {
        hidden->wave = NULL;
        return SDL_SetError("waveOutOpen failed");
    }

    hidden->mixbuf = (Uint8 *)SDL_malloc((size_t)device->buffer_size * NUM_BUFFERS);
    if (!hidden->mixbuf) {
        return false;
    }
    SDL_memset(hidden->mixbuf, device->silence_value, (size_t)device->buffer_size * NUM_BUFFERS);
    for (i = 0; i < NUM_BUFFERS; i++) {
        hidden->headers[i].lpData = (LPSTR)(hidden->mixbuf + (size_t)device->buffer_size * i);
        hidden->headers[i].dwBufferLength = (DWORD)device->buffer_size;
        if (waveOutPrepareHeader(hidden->wave, &hidden->headers[i], sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            return SDL_SetError("waveOutPrepareHeader failed");
        }
    }
    return true;
}

// Without an output device the driver starts, as WASAPI does; opening fails.
static bool WINMM_Init(SDL_AudioDriverImpl *impl)
{
    impl->OpenDevice = WINMM_OpenDevice;
    impl->WaitDevice = WINMM_WaitDevice;
    impl->PlayDevice = WINMM_PlayDevice;
    impl->GetDeviceBuf = WINMM_GetDeviceBuf;
    impl->CloseDevice = WINMM_CloseDevice;
    impl->OnlyHasDefaultPlaybackDevice = true;
    return true;
}

AudioBootStrap WINMM_bootstrap = {
    "winmm", "Windows Waveform Audio", WINMM_Init, false, false
};

#endif // SDL_AUDIO_DRIVER_WINMM

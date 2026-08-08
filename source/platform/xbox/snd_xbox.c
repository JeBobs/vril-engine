/*
Copyright (C) 1996-1997 Id Software, Inc.
Copyright (C) 2025 NZ:P Team

This program is free software; you can redistribute it and/or
modify it under the terms of the GNU General Public License
as published by the Free Software Foundation; either version 2
of the License, or (at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.

See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307, USA.

*/
// snd_xbox.c -- DirectSound output for the Original Xbox
// The IDirectSoundBuffer_* free-function forms are used because the XDK only
// exposes the method syntax under __cplusplus, and this is C.

#include <stdio.h>
#include <xtl.h>
#include <dsound.h>
#include "../../nzportable_def.h"

#define SAMPLE_RATE		22050
#define NUM_SAMPLES		2048
#define SAMPLE_SIZE		4			// 16-bit stereo
#define BUFFER_SIZE		(NUM_SAMPLES * SAMPLE_SIZE)

static int sound_initialized = 0;

static LPDIRECTSOUND		ds_device;
static LPDIRECTSOUNDBUFFER	ds_buffer;
static byte					*audio_buffer;

qboolean SNDDMA_Init(void)
{
	WAVEFORMATEX	wfx;
	DSBUFFERDESC	dsbd;

	sound_initialized = 0;
	ds_device = NULL;
	ds_buffer = NULL;
	audio_buffer = NULL;

	if (FAILED(DirectSoundCreate(NULL, &ds_device, NULL)))
	{
		Con_Printf("SNDDMA_Init: DirectSoundCreate failed\n");
		return false;
	}

	// Physically contiguous and write-combined: the APU reads this by DMA and
	// we only ever write to it, never read back.
	audio_buffer = (byte *)XPhysicalAlloc(BUFFER_SIZE, MAXULONG_PTR, 0,
										  PAGE_READWRITE | PAGE_WRITECOMBINE);

	if (!audio_buffer)
	{
		Con_Printf("SNDDMA_Init: XPhysicalAlloc(%d) failed\n", BUFFER_SIZE);
		SNDDMA_Shutdown();
		return false;
	}

	memset(audio_buffer, 0, BUFFER_SIZE);

	memset(&wfx, 0, sizeof(wfx));
	wfx.wFormatTag		= WAVE_FORMAT_PCM;
	wfx.nChannels		= 2;
	wfx.nSamplesPerSec	= SAMPLE_RATE;
	wfx.wBitsPerSample	= 16;
	wfx.nBlockAlign		= (WORD)(wfx.nChannels * wfx.wBitsPerSample / 8);
	wfx.nAvgBytesPerSec	= wfx.nSamplesPerSec * wfx.nBlockAlign;
	wfx.cbSize			= 0;

	memset(&dsbd, 0, sizeof(dsbd));
	dsbd.dwSize			= sizeof(dsbd);
	dsbd.dwFlags		= DSBCAPS_CTRLVOLUME;
	dsbd.dwBufferBytes	= BUFFER_SIZE;
	dsbd.lpwfxFormat	= &wfx;

	if (FAILED(IDirectSound_CreateSoundBuffer(ds_device, &dsbd, &ds_buffer, NULL)))
	{
		Con_Printf("SNDDMA_Init: CreateSoundBuffer failed\n");
		SNDDMA_Shutdown();
		return false;
	}

	// Point the hardware at our memory rather than letting DirectSound own it.
	// This is what makes the persistent-ring model work on Xbox.
	if (FAILED(IDirectSoundBuffer_SetBufferData(ds_buffer, audio_buffer, BUFFER_SIZE)))
	{
		Con_Printf("SNDDMA_Init: SetBufferData failed\n");
		SNDDMA_Shutdown();
		return false;
	}

	// Loop the whole buffer; without this Play(DSBPLAY_LOOPING) has no region.
	IDirectSoundBuffer_SetLoopRegion(ds_buffer, 0, BUFFER_SIZE);

	shm = &sn;
	shm->splitbuffer = 0;
	shm->samplebits = 16;
	shm->speed = SAMPLE_RATE;
	shm->channels = 2;
	shm->samples = BUFFER_SIZE / 2;		// total 16-bit samples across channels
	shm->samplepos = 0;
	shm->submission_chunk = 1;
	shm->buffer = audio_buffer;

	IDirectSoundBuffer_SetVolume(ds_buffer, DSBVOLUME_MAX);
	IDirectSoundBuffer_Play(ds_buffer, 0, 0, DSBPLAY_LOOPING);

	sound_initialized = 1;

	return true;
}

int SNDDMA_GetDMAPos(void)
{
	DWORD play, write;

	if (!sound_initialized)
		return 0;

	if (FAILED(IDirectSoundBuffer_GetCurrentPosition(ds_buffer, &play, &write)))
		return shm->samplepos;

	// play is a byte offset; the mixer counts in 16-bit samples (both channels).
	shm->samplepos = play / (shm->samplebits / 8);

	return shm->samplepos;
}

void SNDDMA_Shutdown(void)
{
	if (ds_buffer)
	{
		IDirectSoundBuffer_Stop(ds_buffer);
		IDirectSoundBuffer_Release(ds_buffer);
		ds_buffer = NULL;
	}

	if (ds_device)
	{
		IDirectSound_Release(ds_device);
		ds_device = NULL;
	}

	// Freed only after the buffer is stopped and released - the APU must not
	// still be streaming from these pages when they go back to the allocator.
	if (audio_buffer)
	{
		XPhysicalFree(audio_buffer);
		audio_buffer = NULL;
	}

	sound_initialized = 0;
}

void SNDDMA_Submit(void)
{
	// The hardware loops over our buffer continuously, so there is nothing to
	// hand over. DirectSoundDoWork services the XDK's internal notification
	// and voice-management queues and must be pumped once a frame.
	//
	// music_update refills the ADPCM stream's packets; shared code never calls
	// it, so this is its only caller. Submit first, then let DoWork run.
	if (sound_initialized)
	{
		music_update();
		DirectSoundDoWork();
	}
}

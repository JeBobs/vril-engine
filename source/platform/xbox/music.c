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
// music.c -- streamed Xbox ADPCM music
//
// The console has no MP3 decoder, so nzpbuild transcodes tracks/*.mp3 to Xbox
// ADPCM .wav at stage time and this streams them - the APU decodes ADPCM in
// hardware, so playback costs no CPU. music_start_play still receives the
// hardcoded .mp3 path from snd_music.c and swaps the extension itself.

#include <xtl.h>
#include <dsound.h>

#include "../../nzportable_def.h"

volatile int	music_job_started = 0;
int				music_volume = 0;
qboolean		music_paused = false;

// 8 packets of ~1.3s each - enough depth that ordinary frame hitches never
// starve the stream, and a level-load stall just goes quiet and recovers.
// 65520 is the largest multiple of both mono (36) and stereo (72) ADPCM block
// sizes under 64K.
#define MUSIC_PACKETS		8
#define MUSIC_PACKET_BYTES	65520

typedef enum
{
	MUS_IDLE = 0,
	MUS_PLAYING,		// data left in the file
	MUS_DRAINING		// file exhausted, waiting for queued packets to finish
} music_state_t;

static music_state_t		mus_state = MUS_IDLE;

static LPDIRECTSOUNDSTREAM	mus_stream;
static FILE					*mus_file;
static unsigned int			mus_remaining;		// bytes of the data chunk left
static unsigned int			mus_blockalign;

// One physically contiguous arena, sliced into per-packet buffers. The APU
// DMA-reads these, same as the SFX ring in snd_xbox.c - so XPhysicalAlloc,
// write-combined, and freed only after the stream is released.
static byte					*mus_arena;
static DWORD				mus_status[MUSIC_PACKETS];

static float				mus_applied_volume = -1.0f;

/*
===============
Music_ParseWav

Positions the file at the start of the data chunk. Only Xbox ADPCM produced by
the stage-time transcode is accepted; anything else plays as silence with a
console line saying why.
===============
*/
static qboolean Music_ParseWav (FILE *f, XBOXADPCMWAVEFORMAT *fmt, unsigned int *data_size)
{
	byte			hdr[12];
	byte			chunk[8];
	unsigned int	size;
	qboolean		have_fmt = false;

	if (fread(hdr, 1, 12, f) != 12 ||
		memcmp(hdr, "RIFF", 4) || memcmp(hdr + 8, "WAVE", 4))
		return false;

	while (fread(chunk, 1, 8, f) == 8)
	{
		size = chunk[4] | (chunk[5] << 8) | (chunk[6] << 16) | (chunk[7] << 24);

		if (!memcmp(chunk, "fmt ", 4))
		{
			unsigned int take = size < sizeof(*fmt) ? size : sizeof(*fmt);

			memset(fmt, 0, sizeof(*fmt));
			if (fread(fmt, 1, take, f) != take)
				return false;
			if (fseek(f, (long)(size - take + (size & 1)), SEEK_CUR))
				return false;

			if (fmt->wfx.wFormatTag != WAVE_FORMAT_XBOX_ADPCM ||
				fmt->wSamplesPerBlock != 64 ||
				fmt->wfx.nChannels < 1 || fmt->wfx.nChannels > 2 ||
				fmt->wfx.nBlockAlign != 36 * fmt->wfx.nChannels)
				return false;

			have_fmt = true;
		}
		else if (!memcmp(chunk, "data", 4))
		{
			if (!have_fmt || size < fmt->wfx.nBlockAlign)
				return false;

			*data_size = size;
			return true;		// file is positioned at the first sample
		}
		else
		{
			if (fseek(f, (long)(size + (size & 1)), SEEK_CUR))
				return false;
		}
	}

	return false;
}

/*
===============
Music_ApplyVolume

bgmvolume is linear 0..1; the stream wants hundredths of a dB.
===============
*/
static void Music_ApplyVolume (void)
{
	float	v = cur_bgmvolume;
	LONG	db;

	if (v == mus_applied_volume || !mus_stream)
		return;
	mus_applied_volume = v;

	if (v <= 0.001f)
		db = DSBVOLUME_MIN;
	else
	{
		db = (LONG)(2000.0f * log10f(v));
		if (db < DSBVOLUME_MIN)	db = DSBVOLUME_MIN;
		if (db > DSBVOLUME_MAX)	db = DSBVOLUME_MAX;
	}

	IDirectSoundStream_SetVolume(mus_stream, db);
}

/*
===============
Music_SubmitPacket

Reads up to one packet's worth of whole blocks into slot and queues it.
Returns false once the file is exhausted.
===============
*/
static qboolean Music_SubmitPacket (int slot)
{
	XMEDIAPACKET	pkt;
	unsigned int	want, got;

	want = (MUSIC_PACKET_BYTES / mus_blockalign) * mus_blockalign;
	if (want > mus_remaining)
		want = mus_remaining;
	if (!want)
		return false;

	got = (unsigned int)fread(mus_arena + slot * MUSIC_PACKET_BYTES, 1, want, mus_file);
	got -= got % mus_blockalign;	// a torn tail block would play as noise
	if (!got)
	{
		mus_remaining = 0;			// short read = treat as end of track
		return false;
	}
	mus_remaining -= got;

	memset(&pkt, 0, sizeof(pkt));
	pkt.pvBuffer  = mus_arena + slot * MUSIC_PACKET_BYTES;
	pkt.dwMaxSize = got;
	pkt.pdwStatus = &mus_status[slot];

	if (FAILED(IDirectSoundStream_Process(mus_stream, &pkt, NULL)))
	{
		mus_remaining = 0;
		return false;
	}

	return true;
}

static void Music_Finish (void)
{
	if (mus_stream)
	{
		IDirectSoundStream_Release(mus_stream);
		mus_stream = NULL;
	}

	if (mus_file)
	{
		fclose(mus_file);
		mus_file = NULL;
	}

	mus_state = MUS_IDLE;
	music_job_started = 0;		// snd_music.c sees this and handles looping
}

int music_init (void)
{
	music_job_started = 0;
	music_paused = false;
	mus_state = MUS_IDLE;

	mus_arena = (byte *)XPhysicalAlloc(MUSIC_PACKETS * MUSIC_PACKET_BYTES,
									   MAXULONG_PTR, 0,
									   PAGE_READWRITE | PAGE_WRITECOMBINE);
	if (!mus_arena)
		Con_Printf("music_init: XPhysicalAlloc failed; music disabled\n");

	// never 0 - Music_Init treats that as fatal and Sys_Errors out of
	// Host_Init. no arena just means every start_play reports "not found".
	return 1;
}

void music_deinit (void)
{
	music_stop();

	if (mus_arena)
	{
		XPhysicalFree(mus_arena);	// only after the stream is released
		mus_arena = NULL;
	}
}

int music_start_play (char *fname, int pos)
{
	char				path[MAX_OSPATH];
	XBOXADPCMWAVEFORMAT	fmt;
	DSSTREAMDESC		desc;
	unsigned int		data_size;
	int					len, i;

	(void)pos;		// always 0 from shared code

	music_stop();

	if (!mus_arena)
		return 2;

	// snd_music.c hardcodes ".mp3"; the staged asset is the transcoded .wav
	len = (int)strlen(fname);
	if (len >= (int)sizeof(path))
		return 2;
	strcpy(path, fname);
	if (len > 4 && !strcasecmp(path + len - 4, ".mp3"))
		memcpy(path + len - 4, ".wav", 4);

	mus_file = fopen(path, "rb");
	if (!mus_file)
	{
		Con_Printf("music: no track %s\n", path);
		return 2;
	}

	if (!Music_ParseWav(mus_file, &fmt, &data_size))
	{
		Con_Printf("music: %s is not an Xbox ADPCM wav\n", path);
		fclose(mus_file);
		mus_file = NULL;
		return 2;
	}

	mus_remaining  = data_size;
	mus_blockalign = fmt.wfx.nBlockAlign;

	memset(&desc, 0, sizeof(desc));
	desc.dwFlags              = DSSTREAMCAPS_CTRLVOLUME;
	desc.dwMaxAttachedPackets = MUSIC_PACKETS;
	desc.lpwfxFormat          = &fmt.wfx;

	if (FAILED(DirectSoundCreateStream(&desc, &mus_stream)))
	{
		Con_Printf("music: DirectSoundCreateStream failed\n");
		mus_stream = NULL;
		fclose(mus_file);
		mus_file = NULL;
		return 2;
	}

	mus_applied_volume = -1.0f;		// force one SetVolume before audio starts
	Music_ApplyVolume();

	for (i = 0; i < MUSIC_PACKETS; i++)
	{
		mus_status[i] = XMEDIAPACKET_STATUS_SUCCESS;
		if (!Music_SubmitPacket(i))
			break;
	}

	mus_state = mus_remaining ? MUS_PLAYING : MUS_DRAINING;
	music_paused = false;
	music_job_started = 1;

	return 1;
}

/*
===============
music_update

The pump. Never called by shared code - SNDDMA_Submit calls it once per frame,
just before DirectSoundDoWork services the queues. Everything music runs on
the main thread, so there is no locking anywhere in this file.
===============
*/
void music_update (void)
{
	int		i, refilled = 0;
	int		pending = 0;

	if (mus_state == MUS_IDLE)
		return;

	Music_ApplyVolume();

	if (music_paused)
		return;

	for (i = 0; i < MUSIC_PACKETS; i++)
	{
		if (mus_status[i] == XMEDIAPACKET_STATUS_PENDING)
		{
			pending++;
			continue;
		}

		// two refills a frame caps file I/O yet still recovers ~2.6s of
		// buffer per frame after a stall
		if (mus_state == MUS_PLAYING && refilled < 2)
		{
			if (Music_SubmitPacket(i))
			{
				pending++;
				refilled++;
			}
			else
				mus_state = MUS_DRAINING;
		}
	}

	if (mus_state == MUS_DRAINING && !pending)
		Music_Finish();
}

void music_pause (void)
{
	if (mus_stream)
		IDirectSoundStream_Pause(mus_stream, DSSTREAMPAUSE_PAUSE);

	music_paused = true;
}

void music_resume (void)
{
	if (mus_stream)
		IDirectSoundStream_Pause(mus_stream, DSSTREAMPAUSE_RESUME);

	music_paused = false;
}

void music_stop (void)
{
	if (mus_stream)
	{
		int	i, spins;

		IDirectSoundStream_Flush(mus_stream);

		// flush completion needs DoWork pumping; bounded so a wedged DSound
		// cannot hang the frame loop
		for (spins = 0; spins < 1000; spins++)
		{
			int busy = 0;

			DirectSoundDoWork();

			for (i = 0; i < MUSIC_PACKETS; i++)
				if (mus_status[i] == XMEDIAPACKET_STATUS_PENDING)
					busy++;

			if (!busy)
				break;
		}
	}

	Music_Finish();
	music_paused = false;
}

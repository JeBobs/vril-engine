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
// sys_xbox.c -- for the Original Xbox

#include "../../nzportable_def.h"
#include "../../_build_info.h"
#include <errno.h>

#include <xtl.h>

#include "xbox_net.h"
#include "xbox_remote.h"
#include "xbox_crash.h"
#include "xbox_launch.h"

// 64 MB unified, no swap, and the GPU carves its surfaces out of the same pool,
// so the hunk cannot just be most of RAM
#define QUAKE_HUNK_MB	32

// the kernel points D: at the launching image's own directory - DVD root from
// disc, the XBE's folder from HDD. Sys_ResolveBaseDir verifies it anyway
#define XBOX_FALLBACK_DRIVE	"D:\\"

// Verified at startup. Normally "D:\".
static char	xbox_basedir[MAX_OSPATH] = XBOX_FALLBACK_DRIVE;

const char *Sys_BaseDir (void)
{
	return xbox_basedir;
}

/*
===============
Sys_SaveDir

T: is the per-title data area on the HDD (E:\TDATA\<titleid>), mapped by the
kernel before main() now that the XBE carries a real title ID and is no longer
built /DONTMODIFYHD. Settings and saves there survive data re-deploys - the
old beside-the-XBE config was overwritten by every push - and persist even
when D: is a read-only disc.

Falls back to the game directory when T: never appeared (emulators, odd
BIOSes), which is simply the old behaviour.
===============
*/
const char *Sys_SaveDir (void)
{
	static char		savedir[MAX_OSPATH];
	static qboolean	resolved = false;

	if (!resolved)
	{
		DWORD	attrs = GetFileAttributes("T:\\");

		resolved = true;

		if (attrs != (DWORD)-1 && (attrs & FILE_ATTRIBUTE_DIRECTORY))
			Q_strcpy (savedir, "T:");
		else
			Q_strcpy (savedir, com_gamedir);	// callers run after COM_Init

		Sys_BootLog("Sys_SaveDir: %s\n", savedir);
	}

	return savedir;
}

qboolean isDedicated;

static double	sys_perf_freq;
static LARGE_INTEGER sys_perf_base;

/*
===============================================================================

	BOOT LOG

	A hang during Host_Init leaves nothing to talk to: the RemoteControl
	listener needs the net stack, the net stack needs the engine far enough
	along, and the screen is black the whole time. So every boot milestone is
	appended to a file next to the XBE and flushed immediately -- power-cycle
	the console, go back to the launcher, and read it over FTP.

===============================================================================
*/
// RAM first, disk second. the file sink needs a writable path, and getting that
// wrong truncates the log exactly when it is needed. BOOTLOG serves the buffer.
#define BOOTLOG_CAP	16384

static char	bootlog_buf[BOOTLOG_CAP];
static int	bootlog_len = 0;

const char *Sys_BootLogText (void)
{
	return bootlog_buf;
}

int Sys_BootLogSize (void)
{
	return bootlog_len;
}

void Sys_BootLog (char *fmt, ...)
{
	va_list	argptr;
	char	text[512];
	char	path[MAX_OSPATH];
	int		len;
	FILE	*f;

	va_start (argptr, fmt);
	_vsnprintf (text, sizeof(text) - 1, fmt, argptr);
	va_end (argptr);

	text[sizeof(text) - 1] = '\0';
	len = (int)strlen(text);

	OutputDebugString (text);

	// Primary sink: cannot fail, needs no filesystem, survives to be queried.
	if (bootlog_len + len < BOOTLOG_CAP - 1)
	{
		memcpy (bootlog_buf + bootlog_len, text, len);
		bootlog_len += len;
		bootlog_buf[bootlog_len] = '\0';
	}

	// Secondary sink: on disk, so it survives a power cycle. D:\ is the launch
	// directory here and is writable; before the base dir is verified this is
	// where it goes, which is also where it should end up.
	_snprintf (path, sizeof(path) - 1, "%snzp_boot.log", xbox_basedir);
	path[sizeof(path) - 1] = '\0';

	// Reopened per line so a hard fault cannot cost earlier lines.
	f = fopen (path, "a");
	if (f)
	{
		fputs (text, f);
		fflush (f);
		fclose (f);
	}
}

/*
===============================================================================

	BASE DIRECTORY

	The kernel knows the full path of the running image, as a device path like
	"\Device\Harddisk0\Partition6\Games\nzportable\default.xbe". Map the
	partition back onto its drive letter and strip the filename and that is the
	game directory, whether the XBE was started from DVD, from a dashboard, or
	from another title.

===============================================================================
*/
typedef struct
{
	unsigned short	Length;
	unsigned short	MaximumLength;
	char			*Buffer;
} XBOX_ANSI_STRING;

extern XBOX_ANSI_STRING *XeImageFileName;

/*
===============
Sys_DirHasGame

Direct test of the only thing we actually care about: is the game data here?
Guessing at drive letters and trusting the guess is what cost several rounds --
a candidate is only adopted if it can be proven.
===============
*/
static qboolean Sys_DirHasGame (const char *dir)
{
	char	probe[MAX_OSPATH];
	FILE	*f;

	_snprintf (probe, sizeof(probe) - 1, "%s%s\\progs.dat", dir, GAMENAME);
	probe[sizeof(probe) - 1] = '\0';

	f = fopen (probe, "rb");

	if (f)
	{
		fclose (f);
		return true;
	}

	return false;
}

static void Sys_ResolveBaseDir (void)
{
	// conventional drive letters for those partitions. a hint only - which ones
	// exist depends on the BIOS and dashboard, so results are validated
	static const struct { const char *device; const char *drive; } devmap[] =
	{
		{ "\\Device\\Harddisk0\\Partition2",	"C:" },
		{ "\\Device\\Harddisk0\\Partition1",	"E:" },
		{ "\\Device\\Harddisk0\\Partition6",	"F:" },
		{ "\\Device\\Harddisk0\\Partition7",	"G:" },
		{ "\\Device\\CdRom0",					"D:" },
	};

	char	dev[MAX_OSPATH];
	char	candidate[MAX_OSPATH];
	int		len, i;
	char	*slash;

	// D:\ first, and it usually wins: the kernel points D: at the launching
	// image's own directory, whether that is a DVD or a folder on the HDD.
	// The device-path route below is the fallback for setups where it does not.
	if (Sys_DirHasGame (XBOX_FALLBACK_DRIVE))
	{
		Q_strcpy (xbox_basedir, XBOX_FALLBACK_DRIVE);
		Sys_BootLog("  basedir %s (verified)\n", xbox_basedir);
		return;
	}

	Sys_BootLog("  no game data under %s, trying the image path\n", XBOX_FALLBACK_DRIVE);

	if (!XeImageFileName || !XeImageFileName->Buffer || !XeImageFileName->Length)
	{
		Sys_BootLog("  XeImageFileName unavailable, keeping %s\n", xbox_basedir);
		return;
	}

	len = XeImageFileName->Length;
	if (len >= (int)sizeof(dev))
		len = sizeof(dev) - 1;

	// Counted, not necessarily NUL-terminated.
	memcpy (dev, XeImageFileName->Buffer, len);
	dev[len] = '\0';

	Sys_BootLog("  image: %s\n", dev);

	for (i = 0; i < (int)(sizeof(devmap) / sizeof(devmap[0])); i++)
	{
		int devlen = (int)strlen(devmap[i].device);

		if (Q_strncasecmp(dev, (char *)devmap[i].device, devlen))
			continue;

		_snprintf (candidate, sizeof(candidate) - 1, "%s%s",
				   devmap[i].drive, dev + devlen);
		candidate[sizeof(candidate) - 1] = '\0';

		// Strip "default.xbe", keeping the trailing separator.
		slash = strrchr (candidate, '\\');
		if (slash)
			*(slash + 1) = '\0';

		if (Sys_DirHasGame (candidate))
		{
			Q_strcpy (xbox_basedir, candidate);
			Sys_BootLog("  basedir %s (verified)\n", xbox_basedir);
			return;
		}

		Sys_BootLog("  %s has no game data, ignoring\n", candidate);
		break;
	}

	Sys_BootLog("  could not verify any candidate, keeping %s\n", xbox_basedir);
}

/*
===============================================================================

FILE IO

===============================================================================
*/

#define MAX_HANDLES             10
FILE    *sys_handles[MAX_HANDLES];

int             findhandle (void)
{
	int             i;

	for (i=1 ; i<MAX_HANDLES ; i++)
		if (!sys_handles[i])
			return i;
	Sys_Error ("out of handles");
	return -1;
}

/*
================
filelength
================
*/
int filelength (FILE *f)
{
	int             pos;
	int             end;

	pos = ftell (f);
	fseek (f, 0, SEEK_END);
	end = ftell (f);
	fseek (f, pos, SEEK_SET);

	return end;
}

int Sys_FileOpenRead (char *path, int *hndl)
{
	FILE    *f;
	int             i;

	i = findhandle ();

	f = fopen(path, "rb");
	if (!f)
	{
		*hndl = -1;
		return -1;
	}
	sys_handles[i] = f;
	*hndl = i;

	return filelength(f);
}

int Sys_FileOpenWrite (char *path)
{
	FILE    *f;
	int             i;

	i = findhandle ();

	f = fopen(path, "wb");
	if (!f)
		Sys_Error ("Error opening %s: %s", path,strerror(errno));
	sys_handles[i] = f;

	return i;
}

void Sys_FileClose (int handle)
{
	fclose (sys_handles[handle]);
	sys_handles[handle] = NULL;
}

void Sys_FileSeek (int handle, int position)
{
	fseek (sys_handles[handle], position, SEEK_SET);
}

int Sys_FileRead (int handle, void *dest, int count)
{
	return fread (dest, 1, count, sys_handles[handle]);
}

int Sys_FileWrite (int handle, void *data, int count)
{
	return fwrite (data, 1, count, sys_handles[handle]);
}

int     Sys_FileTime (char *path)
{
	// only ever tested for "does the file exist", as on 3DS/PSP. GetFileAttributes
	// tolerates forward slashes but fopen does not, so both sides must normalise
	// identically or this reports files the open cannot handle
	char	fixed[MAX_OSPATH * 2];
	DWORD	attr;

	Sys_FixPath (path, fixed, sizeof(fixed));

	attr = GetFileAttributes(fixed);

	if (attr != (DWORD)-1 && !(attr & FILE_ATTRIBUTE_DIRECTORY))
		return 1;

	return -1;
}

void Sys_mkdir (char *path)
{
	char fixed[MAX_OSPATH * 2];

	Sys_FixPath (path, fixed, sizeof(fixed));

	CreateDirectory (fixed, NULL);
}

void Sys_MakeCodeWriteable (unsigned long startaddr, unsigned long length)
{
}

void Sys_PrintSystemInfo(void)
{
	MEMORYSTATUS stat;

	Con_Printf ("Xbox NZP v%4.1f (XBE: "__TIME__" "__DATE__")\n", (double)(VERSION));

	GlobalMemoryStatus(&stat);
	Con_Printf ("System Memory: %lu KB total, %lu KB free\n",
				(unsigned long)(stat.dwTotalPhys / 1024),
				(unsigned long)(stat.dwAvailPhys / 1024));
}

void Sys_SystemError(char *error)
{
	// record first, act second. Sys_Error can fire during Host_Init, where
	// Host_Shutdown would tear down subsystems that were never brought up
	Sys_BootLog("*** Sys_Error: %s\n", error);

	if (host_initialized)
	{
		Sys_BootLog("shutting down host...\n");
		Host_Shutdown();
	}
	else
	{
		Sys_BootLog("host not initialized -- skipping Host_Shutdown\n");
	}

	// Serve the remote channel long enough to be interrogated, then hand back to
	// the launcher so FTP returns and the next build can be deployed without
	// anyone touching the console. See Sys_FatalLingerThenReturn.
	Sys_FatalLingerThenReturn ();
}

void Sys_Printf (char *fmt, ...)
{
	va_list         argptr;
	char            text[1024];

	va_start (argptr,fmt);
	_vsnprintf (text, sizeof(text) - 1, fmt, argptr);
	va_end (argptr);

	text[sizeof(text) - 1] = '\0';

	// stdout goes nowhere on Xbox; the debug channel is the only sink.
	OutputDebugString (text);
}

void Sys_Quit (void)
{
	Host_Shutdown();

	// returning from main() reboots to a black screen, so hand control over
	// explicitly. the launcher, not the dashboard - it serves FTP
	Sys_ReturnToLauncher();

	exit(0);
}

double Sys_FloatTime (void)
{
	LARGE_INTEGER now;

	QueryPerformanceCounter(&now);

	return (double)(now.QuadPart - sys_perf_base.QuadPart) / sys_perf_freq;
}

char *Sys_ConsoleInput (void)
{
	return NULL;
}

void Sys_Sleep (void)
{
}

/*
===============
Sys_DefaultConfig

The Xbox 360 Call of Duty layout, which is what muscle memory expects from a
Zombies game on a controller.

	A          jump                    B          change stance
	X          use / reload            Y          swap weapon
	RT         fire                    LT         aim down sights
	Black (RB) primary grenade         White (LB) secondary grenade
	R3         melee                   L3         sprint
	Back       scoreboard              Start      menu

NOTE ON KEY NAMES: these must be the names keys.c actually knows, which for the
faces are BOTTOMFACE/RIGHTFACE/LEFTFACE/TOPFACE and for the two extra shoulder
buttons ZRTRIGGER (Black) and ZLTRIGGER (White). The previous defaults here used
ABUTTON/BBUTTON/XBUTTON/YBUTTON/WHITE/BLACK, none of which exist in the keynames
table -- so every one of those binds silently did nothing and the pad came up
almost entirely unbound.

X DOES DOUBLE DUTY, as it does in Call of Duty, where one button both reloads
and interacts by context. NZ:P keeps those as two separate commands, so
+usereload (cl_input.c) drives both and the game ignores whichever does not
apply.

That is a real command rather than an alias on purpose: Quake aliases are handed
their body with Cbuf_InsertText, which DROPS the arguments -- losing the key
number -- and inserts at the FRONT of the buffer, so a press and release in
flight can invert and strand both buttons held down.
===============
*/
void Sys_DefaultConfig(void)
{
	// X = use + reload, the way CoD's contextual action button behaves.

	Cbuf_AddText ("bind BOTTOMFACE +jump\n");			// A
	Cbuf_AddText ("bind RIGHTFACE \"impulse 30\"\n");	// B  - change stance
	Cbuf_AddText ("bind LEFTFACE +usereload\n");		// X  - use / reload
	Cbuf_AddText ("bind TOPFACE +switch\n");			// Y  - swap weapon

	Cbuf_AddText ("bind RTRIGGER +attack\n");			// RT - fire
	Cbuf_AddText ("bind LTRIGGER +aim\n");				// LT - ADS

	Cbuf_AddText ("bind ZRTRIGGER +grenade\n");			// Black / RB - lethal
	Cbuf_AddText ("bind ZLTRIGGER \"impulse 33\"\n");	// White / LB - tactical

	Cbuf_AddText ("bind AUX1 \"impulse 23\"\n");		// L3 - sprint
	Cbuf_AddText ("bind AUX2 +knife\n");				// R3 - melee

	Cbuf_AddText ("bind SELECT +showscores\n");			// Back
	Cbuf_AddText ("bind START togglemenu\n");			// Start

	// The d-pad is unused by CoD's Zombies layout, so it keeps the weapon-cycle
	// shortcuts rather than sitting idle.
	Cbuf_AddText ("bind UPARROW \"impulse 10\"\n");
	Cbuf_AddText ("bind DOWNARROW \"impulse 12\"\n");
}

void Sys_SendKeyEvents (void)
{
	// Gamepad polling lives with the rest of the input code.
	IN_ProcessEvents ();

	// Pumped here rather than from main() so it keeps running through the
	// blocking load path - that is exactly when a wedged build needs
	// inspecting. Never blocks.
	RemoteControl_Poll ();
}

void Sys_HighFPPrecision (void)
{
}

void Sys_LowFPPrecision (void)
{
}

void Sys_CaptureScreenshot(void)
{
	// Writes beside the XBE - a dev artifact, not player data, so it does not
	// go to T:. The RemoteControl SCREENSHOT command is usually the better
	// route on a dev box; this exists for the -condebug / test-mode path.
	static int	shot_index = 0;
	char		path[MAX_OSPATH];
	FILE		*f;
	int			width = vid.width;
	int			height = vid.height;
	int			row_bytes = ((width * 3) + 3) & ~3;
	int			pixel_bytes = row_bytes * height;
	byte		hdr[54];
	byte		*px;
	int			y;

	if (width <= 0 || height <= 0)
		return;

	px = (byte *)malloc(pixel_bytes);
	if (!px)
		return;

	// Bottom-up rows, which is what BMP wants - no flip needed.
	glReadPixels(0, 0, width, height, GL_RGB, GL_UNSIGNED_BYTE, px);

	if (row_bytes != width * 3)
	{
		for (y = height - 1; y >= 0; y--)
			memmove(px + y * row_bytes, px + y * (width * 3), width * 3);
	}

	for (y = 0; y < height; y++)
	{
		byte	*row = px + y * row_bytes;
		int		x;

		for (x = 0; x < width; x++)
		{
			byte t = row[x * 3 + 0];
			row[x * 3 + 0] = row[x * 3 + 2];
			row[x * 3 + 2] = t;
		}
	}

	memset(hdr, 0, sizeof(hdr));
	hdr[0] = 'B'; hdr[1] = 'M';
	*(int *)(hdr +  2) = 54 + pixel_bytes;
	*(int *)(hdr + 10) = 54;
	*(int *)(hdr + 14) = 40;
	*(int *)(hdr + 18) = width;
	*(int *)(hdr + 22) = height;
	*(short *)(hdr + 26) = 1;
	*(short *)(hdr + 28) = 24;
	*(int *)(hdr + 34) = pixel_bytes;

	_snprintf(path, sizeof(path) - 1, "%snzp%04d.bmp", xbox_basedir, shot_index++);
	path[sizeof(path) - 1] = '\0';

	f = fopen(path, "wb");
	if (f)
	{
		fwrite(hdr, 1, sizeof(hdr), f);
		fwrite(px, 1, pixel_bytes, f);
		fclose(f);
		Con_Printf("Wrote %s\n", path);
	}

	free(px);
}

//=============================================================================

bool game_running;

static int Sys_Run (int argc, char **argv)
{
	static float time, oldtime;
	static quakeparms_t parms;
	LARGE_INTEGER freq;

	// Timebase first - Sys_FloatTime is called during Host_Init.
	QueryPerformanceFrequency(&freq);
	sys_perf_freq = (double)freq.QuadPart;
	QueryPerformanceCounter(&sys_perf_base);

	Sys_BootLog("--- boot %s %s (%s) ---\n", GIT_HASH, GIT_BRANCH, BUILD_DATE);

	// FIRST, before anything that can fail. XNet needs no filesystem and no
	// engine state, so this is the one diagnostic channel that is available for
	// the whole run - including while Host_Init is dying.
	Sys_BootLog("RemoteControl_Init...\n");
	RemoteControl_Init ();
	RemoteControl_Poll ();
	Sys_BootLog("  listening, address %s\n", XboxNet_GetAddressString());

	// Everything that touches the filesystem, including the on-disk half of
	// this log, hangs off the answer.
	Sys_BootLog("resolving base directory...\n");
	Sys_ResolveBaseDir();

	Sys_BootLog("XInitDevices...\n");
	XInitDevices(0, NULL);			// must precede any XInput use
	Sys_BootLog("  ok\n");

	// no XMountUtilityDrive yet - it mounts the cache partitions (X:, Y:, Z:),
	// and the kernel reformats them when they belong to another title. that
	// bit us while the title ID was still zero (shared with every homebrew);
	// with a real ID it is safe, and this call comes back when the on-console
	// usermap mp3 -> ADPCM cache lands. until then nothing uses X:/Y:/Z:.

	Sys_BootLog("hunk alloc %d MB...\n", QUAKE_HUNK_MB);
	parms.memsize = QUAKE_HUNK_MB * 1024 * 1024;
	parms.membase = malloc(parms.memsize);

	if (!parms.membase)
	{
		Sys_BootLog("  FAILED\n");
		Sys_Error("Failed to allocate %d MB for the hunk", QUAKE_HUNK_MB);
	}
	Sys_BootLog("  ok at %p\n", parms.membase);

	parms.basedir = xbox_basedir;

	COM_InitArgv (argc, argv);

	parms.argc = com_argc;
	parms.argv = com_argv;

	Sys_BootLog("Host_Init...\n");
	Host_Init (&parms);
	Sys_BootLog("  ok\n");

	oldtime = Sys_FloatTime();

	Sys_BootLog("entering main loop\n");

	game_running = true;
	while (game_running)
	{
		time = Sys_FloatTime();
		Host_Frame (time - oldtime);
		oldtime = time;
	}

	Sys_BootLog("clean exit\n");

	RemoteControl_Shutdown ();
	XboxNet_Shutdown ();

	return 0;
}

int main (int argc, char **argv)
{
	// A retail console has no debugger: without this, a fault is just a black
	// screen. The filter writes registers and a stack trace to D:\nzp_crash.log
	// before we go. See xbox_crash.c.
	__try
	{
		return Sys_Run (argc, argv);
	}
	__except (Sys_CrashFilter (GetExceptionCode(), GetExceptionInformation()))
	{
		Sys_BootLog("terminated by unhandled exception -- see nzp_crash.log\n");
	}

	return 1;
}

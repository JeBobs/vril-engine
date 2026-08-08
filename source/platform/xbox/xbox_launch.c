/*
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
// xbox_launch.c -- launching another XBE by absolute path

#include "../../nzportable_def.h"

#include <xtl.h>

#include "xbox_crash.h"
#include "fakeglx/fakeglx.h"
#include "xbox_launch.h"
#include "xbox_net.h"
#include "xbox_remote.h"

#define DEVICE_PATH_CAP		256

// Kernel object-manager pieces, none of which the retail XDK headers declare.
typedef struct
{
	unsigned short	Length;
	unsigned short	MaximumLength;
	char			*Buffer;
} KANSI_STRING;

typedef struct
{
	char			*RootDirectory;
	KANSI_STRING	*ObjectName;
	unsigned long	Attributes;
} KOBJECT_ATTRIBUTES;

#define KOBJ_CASE_INSENSITIVE	0x00000040

extern long __stdcall NtOpenSymbolicLinkObject (HANDLE *Handle, KOBJECT_ATTRIBUTES *Attributes);
extern long __stdcall NtQuerySymbolicLinkObject (HANDLE Handle, KANSI_STRING *Target, unsigned long *Returned);
extern long __stdcall NtClose (HANDLE Handle);
extern long __stdcall IoCreateSymbolicLink (KANSI_STRING *Link, KANSI_STRING *Target);
extern long __stdcall IoDeleteSymbolicLink (KANSI_STRING *Link);

#define NT_OK(s)	((s) >= 0)

static KANSI_STRING Sys_MakeKString (char *s)
{
	KANSI_STRING k;

	k.Length = (unsigned short)strlen(s);
	k.MaximumLength = (unsigned short)(k.Length + 1);
	k.Buffer = s;

	return k;
}

/*
===============
Sys_QueryDTarget

What does D: currently point at? Needed so it can be restored if the launch
fails -- the game directory and every log path are relative to it.
===============
*/
static long Sys_QueryDTarget (char *out, int size)
{
	char				link[] = "\\??\\D:";
	KANSI_STRING		name = Sys_MakeKString(link);
	KOBJECT_ATTRIBUTES	attr;
	KANSI_STRING		target;
	HANDLE				h = NULL;
	long				status, closed;
	unsigned int		len;

	memset(&attr, 0, sizeof(attr));
	attr.ObjectName = &name;
	attr.Attributes = KOBJ_CASE_INSENSITIVE;

	status = NtOpenSymbolicLinkObject(&h, &attr);
	if (!NT_OK(status))
		return status;

	memset(&target, 0, sizeof(target));
	target.MaximumLength = (unsigned short)size;
	target.Buffer = out;

	status = NtQuerySymbolicLinkObject(h, &target, NULL);
	closed = NtClose(h);

	if (!NT_OK(status))
		return status;
	if (!NT_OK(closed))
		return closed;

	len = target.Length;
	if (len >= (unsigned int)size)
		len = size - 1;
	out[len] = '\0';

	return 0;
}

static long Sys_DeleteDLink (void)
{
	char			link[] = "\\??\\D:";
	KANSI_STRING	name = Sys_MakeKString(link);

	return IoDeleteSymbolicLink(&name);
}

static long Sys_CreateDLink (char *target)
{
	char			link[] = "\\??\\D:";
	KANSI_STRING	name = Sys_MakeKString(link);
	KANSI_STRING	tgt  = Sys_MakeKString(target);

	return IoCreateSymbolicLink(&name, &tgt);
}

static qboolean Sys_IsAbsoluteXBEPath (const char *path)
{
	int len;

	if (!path || !path[0] || path[1] != ':' || path[2] != '\\' || !path[3])
		return false;

	len = (int)strlen(path);

	return (path[len - 1] != '\\');
}

/*
===============
Sys_BuildLaunchPaths

"F:\Games\x\default.xbe" becomes
    D: target = "\Device\Harddisk0\Partition6\Games\x"
    XAPI path = "D:\default.xbe"
===============
*/
static qboolean Sys_BuildLaunchPaths (const char *path,
									  char *dtarget, int dtarget_size,
									  char *xapi, int xapi_size)
{
	const char	*device;
	char		*filename;

	if (!Sys_IsAbsoluteXBEPath(path))
		return false;

	switch (path[0])
	{
	case 'C': case 'c': device = "\\Device\\Harddisk0\\Partition2"; break;
	case 'E': case 'e': device = "\\Device\\Harddisk0\\Partition1"; break;
	case 'F': case 'f': device = "\\Device\\Harddisk0\\Partition6"; break;
	case 'G': case 'g': device = "\\Device\\Harddisk0\\Partition7"; break;
	default: return false;
	}

	if (_snprintf(dtarget, dtarget_size, "%s%s", device, path + 2) < 0)
		return false;
	dtarget[dtarget_size - 1] = '\0';

	filename = strrchr(dtarget, '\\');
	if (!filename || !filename[1])
		return false;

	*filename++ = '\0';		// dtarget is now the directory

	if (_snprintf(xapi, xapi_size, "D:\\%s", filename) < 0)
		return false;
	xapi[xapi_size - 1] = '\0';

	return true;
}

/*
===============
Sys_LaunchXBE

Does not return on success.
===============
*/
qboolean Sys_LaunchXBE (const char *path)
{
	char	dtarget[DEVICE_PATH_CAP];
	char	xapi[MAX_OSPATH];
	char	original[DEVICE_PATH_CAP];
	long	status;
	DWORD	err;

	// XLaunchNewImage is a warm reboot and doesn't reset the video encoder, so
	// the gamma ramp we've been driving becomes the launcher's and survives
	// every soft reset after that. here rather than in a caller because every
	// launch path funnels through this and a crash exit skips VID_Shutdown
	d3dRestoreGammaRamp ();

	if (!Sys_IsAbsoluteXBEPath(path))
	{
		Sys_BootLog("launch: not an absolute XBE path: %s\n", path ? path : "(null)");
		return false;
	}

	// Already relative to our own D:, nothing to remap.
	if (path[0] == 'D' || path[0] == 'd')
	{
		err = XLaunchNewImage(path, NULL);
		Sys_BootLog("launch: XLaunchNewImage(%s) returned %lu\n", path, err);
		return false;
	}

	if (!Sys_BuildLaunchPaths(path, dtarget, sizeof(dtarget), xapi, sizeof(xapi)))
	{
		Sys_BootLog("launch: unsupported path %s\n", path);
		return false;
	}

	status = Sys_QueryDTarget(original, sizeof(original));
	if (!NT_OK(status))
	{
		Sys_BootLog("launch: cannot read current D: target (0x%08X)\n", status);
		return false;
	}

	Sys_BootLog("launch: D: '%s' -> '%s', then %s\n", original, dtarget, xapi);

	status = Sys_DeleteDLink();
	if (!NT_OK(status))
	{
		Sys_BootLog("launch: cannot unmap D: (0x%08X)\n", status);
		return false;
	}

	status = Sys_CreateDLink(dtarget);
	if (!NT_OK(status))
	{
		Sys_BootLog("launch: cannot map D: to '%s' (0x%08X), restoring\n", dtarget, status);

		if (!NT_OK(Sys_CreateDLink(original)))
			Sys_BootLog("launch: D: RESTORE FAILED -- reboot the console\n");

		return false;
	}

	err = XLaunchNewImage(xapi, NULL);	// does not return on success

	Sys_BootLog("launch: XLaunchNewImage(%s) returned %lu, restoring D:\n", xapi, err);

	Sys_DeleteDLink();

	if (!NT_OK(Sys_CreateDLink(original)))
		Sys_BootLog("launch: D: RESTORE FAILED -- reboot the console\n");

	return false;
}

/*
===============
Sys_ReturnToLauncher

Where to go when the game gives up. Reads a path from launcher.txt beside the
XBE so a differently-laid-out console can be told, and otherwise tries the
conventional NXLauncher locations before giving up and asking the dashboard.
===============
*/
void Sys_ReturnToLauncher (void)
{
	static const char *fallbacks[] =
	{
		// the conventional spots a launcher gets installed to. order only
		// matters in that the first one that launches wins
		"E:\\DEVKIT\\0_NXLauncher\\default.xbe",
		"F:\\DEVKIT\\0_NXLauncher\\default.xbe",
		"E:\\Apps\\NXLauncher\\default.xbe",
		"F:\\Apps\\NXLauncher\\default.xbe",
		"C:\\DEVKIT\\0_NXLauncher\\default.xbe",
	};

	char	path[MAX_OSPATH];
	char	cfg[MAX_OSPATH];
	FILE	*f;
	int		i;

	// Configured path wins.
	_snprintf(cfg, sizeof(cfg) - 1, "%slauncher.txt", Sys_BaseDir());
	cfg[sizeof(cfg) - 1] = '\0';

	f = fopen(cfg, "r");
	if (f)
	{
		if (fgets(path, sizeof(path), f))
		{
			char *nl = strpbrk(path, "\r\n");
			if (nl)
				*nl = '\0';

			fclose(f);

			if (path[0])
			{
				Sys_BootLog("returning to launcher from launcher.txt: %s\n", path);
				Sys_LaunchXBE(path);
			}
		}
		else
		{
			fclose(f);
		}
	}

	// attempt each candidate directly rather than probing with fopen first.
	// that probe was itself the bug: fopen("E:\\...") needs E: mounted as a DOS
	// drive, which it isn't here, so a perfectly launchable path got skipped and
	// the fallback dumped us at the MS dashboard. Sys_LaunchXBE doesn't care -
	// it remaps D: to the partition device either way. a failed launch is cheap
	// and puts D: back, so trying beats testing
	for (i = 0; i < (int)(sizeof(fallbacks) / sizeof(fallbacks[0])); i++)
	{
		Sys_BootLog("trying launcher: %s\n", fallbacks[i]);
		Sys_LaunchXBE(fallbacks[i]);	// does not return on success
	}

	// last resort. XLaunchNewImage(NULL) goes to C:\xboxdash.xbe, the Microsoft
	// dashboard, which serves neither FTP nor RemoteControl - so the console
	// drops off the network and has to be picked up by hand. rebooting is no
	// better on a box whose BIOS boots the same dashboard. getting here means
	// every candidate failed, which is a launcher.txt problem rather than a
	// normal outcome
	Sys_BootLog("*** no launcher could be launched -- falling back to the dashboard.\n");
	Sys_BootLog("*** set the correct path in %slauncher.txt to avoid this.\n", Sys_BaseDir());

	d3dRestoreGammaRamp ();
	XLaunchNewImage(NULL, NULL);
}

/*
===============
Sys_FatalLingerThenReturn

The compromise between the two failure modes this port has already been through:
quitting immediately left nothing to read, and halting forever left the console
unable to take a new build without someone walking over to it. Serve the remote
channel long enough to be interrogated, then hand back to the launcher, which
restores FTP and makes the next deploy possible without touching the hardware.
===============
*/
void Sys_FatalLingerThenReturn (void)
{
	int ticks;

	Sys_BootLog("*** holding %d seconds on %s:%d for inspection, then returning to the launcher\n",
				XBOX_FATAL_LINGER_SEC, XboxNet_GetAddressString(), XBOX_REMOTE_PORT);

	for (ticks = 0; ticks < XBOX_FATAL_LINGER_SEC * 100; ticks++)
	{
		RemoteControl_Poll ();
		Sleep (10);
	}

	Sys_BootLog("*** linger expired, returning to launcher\n");

	Sys_ReturnToLauncher ();

	// Only reached if every launch route failed.
	for ( ;; )
	{
		RemoteControl_Poll ();
		Sleep (10);
	}
}

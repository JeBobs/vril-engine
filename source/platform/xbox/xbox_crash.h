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
// xbox_crash.h -- fault capture. See xbox_crash.c.

#ifndef XBOX_CRASH_H
#define XBOX_CRASH_H

struct _EXCEPTION_POINTERS;

// Directory the XBE was actually launched from, with a trailing separator.
// Resolved from the kernel's XeImageFileName - NOT assumed to be D:\.
const char *Sys_BaseDir (void);

// SEH filter. Writes nzp_crash.log beside the XBE and returns
// EXCEPTION_EXECUTE_HANDLER.
int Sys_CrashFilter (unsigned long code, struct _EXCEPTION_POINTERS *info);

// Milestone log to nzp_boot.log beside the XBE, flushed per line.
// Defined in sys_xbox.c.
void Sys_BootLog (char *fmt, ...);

// The same log, in RAM. Serves RemoteControl's BOOTLOG command - this is the
// sink that works when no writable path is known.
const char *Sys_BootLogText (void);
int         Sys_BootLogSize (void);

// The crash dump, in RAM. Serves RemoteControl's CRASH command, so a dump can
// be read from the console still sitting in the fault - no reboot, and no risk
// of mistaking a leftover file on disk for a fresh one.
const char *Sys_CrashLogText (void);
int         Sys_CrashLogSize (void);

#endif // XBOX_CRASH_H

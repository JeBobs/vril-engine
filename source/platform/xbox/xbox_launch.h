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
// xbox_launch.h -- launching another XBE. See xbox_launch.c.

#ifndef XBOX_LAUNCH_H
#define XBOX_LAUNCH_H

// Launch an XBE by absolute DOS path ("F:\Games\x\default.xbe"). Handles the
// D: remap XLaunchNewImage requires for anything outside the running title's
// own drive. Does not return on success; returns false on failure with the
// original D: mapping restored.
qboolean Sys_LaunchXBE (const char *path);

// Hand control back to the homebrew launcher: launcher.txt beside the XBE if
// present, otherwise the conventional NXLauncher locations, otherwise the
// dashboard. Does not return unless everything failed.
void Sys_ReturnToLauncher (void);

// Serve the RemoteControl channel for this many seconds after a fatal error or
// crash, so the boot log and dump can be pulled, THEN return to the launcher.
// Halting forever leaves the console unable to accept a new build without a
// physical reboot; quitting instantly leaves nothing to read.
#define XBOX_FATAL_LINGER_SEC	45

void Sys_FatalLingerThenReturn (void);

#endif // XBOX_LAUNCH_H

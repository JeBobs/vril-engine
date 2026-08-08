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
// xbox_remote.h -- RemoteControl channel for on-hardware testing
//
// See xbox_remote.c for the protocol.

#ifndef XBOX_REMOTE_H
#define XBOX_REMOTE_H

#define XBOX_REMOTE_PORT	1001

// Creates the listener. Safe to call before the link is up - it retries from
// RemoteControl_Poll until XNet answers.
void RemoteControl_Init (void);

// Pumped once per frame from the host loop. Never blocks.
void RemoteControl_Poll (void);

// Called from GL_EndRendering BEFORE the swap. Takes a pending screenshot while
// the finished frame is still in the render target - Present discards it, so
// this is the only valid moment to read it back.
void RemoteControl_CaptureFrame (void);

void RemoteControl_Shutdown (void);

#endif // XBOX_REMOTE_H

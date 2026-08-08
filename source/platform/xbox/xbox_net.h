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
// xbox_net.h -- Xbox network stack bring-up
// XNetStartup runs once per boot, so anything wanting a socket comes here first.

#ifndef XBOX_NET_H
#define XBOX_NET_H

// Brings up XNet + winsock if they are not already up. Idempotent.
// Returns false if the stack could not start; the caller may retry later.
qboolean XboxNet_EnsureStarted (void);

qboolean XboxNet_IsStarted (void);

void XboxNet_Shutdown (void);

// Dotted-quad address of this console, or "0.0.0.0" if the link is not up yet.
// Printed at boot so a dev knows where to point the remote tooling.
const char *XboxNet_GetAddressString (void);

// True when an ethernet cable is connected and the link is up. Only meaningful
// after XNetStartup, so it returns false until the stack is up - gating
// XboxNet_EnsureStarted() on this reports "no link" forever.
qboolean XboxNet_HasLink (void);

#endif // XBOX_NET_H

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
// xbox_net.c -- Xbox network stack bring-up

#include "../../nzportable_def.h"

#include <xtl.h>
#include <winsockx.h>

#include "xbox_net.h"

static qboolean	net_started = false;
static char		net_address[24] = "0.0.0.0";

qboolean XboxNet_EnsureStarted (void)
{
	XNetStartupParams	params;
	WSADATA				wsa;
	INT					result;

	if (net_started)
		return true;

	memset(&params, 0, sizeof(params));
	params.cfgSizeOfStruct				= sizeof(XNetStartupParams);

	// BYPASS_SECURITY is what lets an untrusted host - a dev PC on the LAN --
	// talk to us at all. It is silently ignored unless the build links the
	// DEVKIT xnet libs: the 's' (secure) variants drop every PC packet without
	// reporting an error, which looks exactly like a firewall problem. See the
	// AdditionalDependencies in nzportable.vcxproj.
	params.cfgFlags						= XNET_STARTUP_BYPASS_SECURITY;
	params.cfgPrivatePoolSizeInPages	= 64;
	params.cfgEnetReceiveQueueLength	= 16;
	params.cfgIpFragMaxSimultaneous		= 16;
	params.cfgIpFragMaxPacketDiv256		= 32;
	params.cfgSockMaxSockets			= 64;
	params.cfgSockDefaultRecvBufsizeInK	= 64;
	params.cfgSockDefaultSendBufsizeInK	= 64;

	result = XNetStartup(&params);
	if (result != 0)
	{
		Con_Printf("XNetStartup failed: %d\n", result);
		return false;
	}

	result = WSAStartup(MAKEWORD(2, 2), &wsa);
	if (result != 0)
	{
		Con_Printf("WSAStartup failed: %d\n", result);
		XNetCleanup();
		return false;
	}

	net_started = true;

	// Cache our address for the boot banner. The link may not have finished
	// DHCP yet, in which case this stays 0.0.0.0 and the caller can re-ask.
	{
		XNADDR	addr;
		DWORD	state = XNetGetTitleXnAddr(&addr);

		if (state != XNET_GET_XNADDR_PENDING && addr.ina.s_addr != 0)
		{
			unsigned char *ip = (unsigned char *)&addr.ina.s_addr;
			_snprintf(net_address, sizeof(net_address) - 1, "%u.%u.%u.%u",
					  ip[0], ip[1], ip[2], ip[3]);
			net_address[sizeof(net_address) - 1] = '\0';
		}
	}

	Con_Printf("Xbox net stack up (XNet + winsock), address %s\n", net_address);

	return true;
}

qboolean XboxNet_IsStarted (void)
{
	return net_started;
}

const char *XboxNet_GetAddressString (void)
{
	// Re-resolve if we started before DHCP settled.
	if (net_started && net_address[0] == '0' && net_address[1] == '.')
	{
		XNADDR	addr;
		DWORD	state = XNetGetTitleXnAddr(&addr);

		if (state != XNET_GET_XNADDR_PENDING && addr.ina.s_addr != 0)
		{
			unsigned char *ip = (unsigned char *)&addr.ina.s_addr;
			_snprintf(net_address, sizeof(net_address) - 1, "%u.%u.%u.%u",
					  ip[0], ip[1], ip[2], ip[3]);
			net_address[sizeof(net_address) - 1] = '\0';
		}
	}

	return net_address;
}

qboolean XboxNet_HasLink (void)
{
	// XNetGetEthernetLinkStatus only reports meaningfully once the stack is up.
	// Asked beforehand it can answer "no link" forever, so callers that gate
	// initialisation on it never initialise at all - hence the guard rather
	// than a bare call.
	if (!net_started)
		return false;

	return (XNetGetEthernetLinkStatus() & XNET_ETHERNET_LINK_ACTIVE) ? true : false;
}

void XboxNet_Shutdown (void)
{
	if (!net_started)
		return;

	WSACleanup();
	XNetCleanup();

	net_started = false;
}

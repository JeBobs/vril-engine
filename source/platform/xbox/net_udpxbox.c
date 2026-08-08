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
// net_udpxbox.c -- UDP LAN driver for the Original Xbox
// Forked from platform/ctr/net_udpctr.c; XNet exposes a Winsock-shaped BSD
// sockets layer, so it is the 3DS driver with the POSIX-isms swapped out.

#include "../../nzportable_def.h"

#include <xtl.h>
#include <winsockx.h>

#include "xbox_net.h"
#include "net_udp.h"

extern cvar_t hostname;

static int net_acceptsocket = -1;		// socket for fielding new connections
static int net_controlsocket;
static int net_broadcastsocket = 0;
static struct qsockaddr broadcastaddr;

static unsigned long myAddr;

//=============================================================================

/*
================
UDP_Error

WSAEWOULDBLOCK is the normal "nothing to do" answer on a non-blocking socket,
not a failure. Everything else is worth surfacing.
================
*/
static qboolean UDP_WouldBlock (void)
{
	return (WSAGetLastError() == WSAEWOULDBLOCK);
}

//=============================================================================

int UDP_Init (void)
{
	struct qsockaddr addr;
	char *colon;

	if (COM_CheckParm ("-noudp"))
		return -1;

	// Brings up XNet + winsock if the RemoteControl listener has not already
	// done it. Idempotent, and safe with no cable plugged in.
	if (!XboxNet_EnsureStarted())
	{
		Con_Printf("UDP_Init: network stack unavailable\n");
		return -1;
	}

	// XNetGetTitleXnAddr returns PENDING until DHCP settles. That is not fatal
	// here - binding to INADDR_ANY works regardless, and myAddr is only used to
	// fill in the local part of a partially-typed address.
	{
		XNADDR	xna;
		DWORD	state = XNetGetTitleXnAddr(&xna);

		if (state != XNET_GET_XNADDR_PENDING)
			myAddr = xna.ina.s_addr;
		else
			myAddr = 0;
	}

	// if the quake hostname isn't set, set it to the machine name
	if (strcmp(hostname.string, "UNNAMED") == 0)
		Cvar_Set ("hostname", "XBOX");

	// Unlike the 3DS - where passing 0 makes the socket service fail - the
	// Xbox is happy to hand out an ephemeral port, so this is stock Quake.
	if ((net_controlsocket = UDP_OpenSocket (0)) == -1)
	{
		Con_Printf("UDP_Init: unable to open control socket\n");
		return -1;
	}

	((struct sockaddr_in *)&broadcastaddr)->sin_family = AF_INET;
	((struct sockaddr_in *)&broadcastaddr)->sin_addr.s_addr = INADDR_BROADCAST;
	((struct sockaddr_in *)&broadcastaddr)->sin_port = htons((unsigned short)net_hostport);

	UDP_GetSocketAddr (net_controlsocket, &addr);
	Q_strcpy(my_tcpip_address,  UDP_AddrToString (&addr));
	colon = Q_strrchr (my_tcpip_address, ':');
	if (colon)
		*colon = 0;

	Con_Printf("UDP Initialized (%s)\n", XboxNet_GetAddressString());
	tcpipAvailable = true;

	return net_controlsocket;
}

//=============================================================================

void UDP_Shutdown (void)
{
	UDP_Listen (false);
	UDP_CloseSocket (net_controlsocket);

	// Deliberately NOT XboxNet_Shutdown() - the RemoteControl listener shares
	// this stack and outlives the net driver. sys_xbox.c tears it down at exit.
}

//=============================================================================

void UDP_Listen (qboolean state)
{
	// enable listening
	if (state)
	{
		if (net_acceptsocket != -1)
			return;
		if ((net_acceptsocket = UDP_OpenSocket (net_hostport)) == -1)
			Sys_Error ("Unable to open accept socket\n");
		return;
	}

	// disable listening
	if (net_acceptsocket == -1)
		return;
	UDP_CloseSocket (net_acceptsocket);
	net_acceptsocket = -1;
}

//=============================================================================

int UDP_OpenSocket (int port)
{
	SOCKET				newsocket;
	struct sockaddr_in	address;
	unsigned long		nonblocking = 1;

	newsocket = socket (AF_INET, SOCK_DGRAM, IPPROTO_UDP);

	// winsock reports failure as INVALID_SOCKET (~0), not -1. SOCKET is a 32-bit
	// unsigned here so the cast below happens to land on -1, but say it outright
	// rather than leaning on that.
	if (newsocket == INVALID_SOCKET)
		return -1;

	if (ioctlsocket (newsocket, FIONBIO, &nonblocking) == SOCKET_ERROR)
		goto ErrorReturn;

	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_ANY);
	address.sin_port = htons((unsigned short)port);

	if (bind (newsocket, (struct sockaddr *)&address, sizeof(address)) == SOCKET_ERROR)
		goto ErrorReturn;

	return (int)newsocket;

ErrorReturn:
	closesocket (newsocket);
	return -1;
}

//=============================================================================

int UDP_CloseSocket (int socket)
{
	if (socket == net_broadcastsocket)
		net_broadcastsocket = 0;

	return closesocket ((SOCKET)socket);
}


//=============================================================================
/*
============
PartialIPAddress

this lets you type only as much of the net address as required, using
the local network components to fill in the rest
============
*/
static int PartialIPAddress (char *in, struct qsockaddr *hostaddr)
{
	char buff[256];
	char *b;
	int addr;
	int num;
	int mask;
	int run;
	int port;

	buff[0] = '.';
	b = buff;
	strcpy(buff+1, in);
	if (buff[1] == '.')
		b++;

	addr = 0;
	mask=-1;
	while (*b == '.')
	{
		b++;
		num = 0;
		run = 0;
		while (!( *b < '0' || *b > '9'))
		{
		  num = num*10 + *b++ - '0';
		  if (++run > 3)
		  	return -1;
		}
		if ((*b < '0' || *b > '9') && *b != '.' && *b != ':' && *b != 0)
			return -1;
		if (num < 0 || num > 255)
			return -1;
		mask<<=8;
		addr = (addr<<8) + num;
	}

	if (*b++ == ':')
		port = Q_atoi(b);
	else
		port = net_hostport;

	hostaddr->sa_family = AF_INET;
	((struct sockaddr_in *)hostaddr)->sin_port = htons((short)port);
	((struct sockaddr_in *)hostaddr)->sin_addr.s_addr = (myAddr & htonl(mask)) | htonl(addr);

	return 0;
}
//=============================================================================

int UDP_Connect (int socket, struct qsockaddr *addr)
{
	return 0;
}

//=============================================================================

int UDP_CheckNewConnections (void)
{
	unsigned long	available = 0;

	if (net_acceptsocket == -1)
		return -1;

	// XNet has no MSG_PEEK - <winsockx.h> defines MSG_PARTIAL and nothing else -
	// so the stock recvfrom(..., MSG_PEEK, ...) probe won't build. FIONREAD
	// answers the same question without consuming the datagram, which matters
	// because _Datagram_CheckNewConnections does the real read right after
	if (ioctlsocket ((SOCKET)net_acceptsocket, FIONREAD, &available) == SOCKET_ERROR)
		return -1;

	if (available > 0)
		return net_acceptsocket;

	return -1;
}

//=============================================================================

int UDP_Read (int socket, byte *buf, int len, struct qsockaddr *addr)
{
	int addrlen = sizeof (struct qsockaddr);
	int ret;

	ret = recvfrom ((SOCKET)socket, (char *)buf, len, 0, (struct sockaddr *)addr, &addrlen);
	if (ret == SOCKET_ERROR)
		return UDP_WouldBlock() ? 0 : -1;
	return ret;
}

//=============================================================================

int UDP_MakeSocketBroadcastCapable (int socket)
{
	int i = 1;

	// the 3DS driver returns -1 here unconditionally, which quietly disables
	// UDP_Broadcast and with it all LAN host discovery. XNet supports
	// SO_BROADCAST properly, and the coop server browser depends on it
	if (setsockopt ((SOCKET)socket, SOL_SOCKET, SO_BROADCAST, (char *)&i, sizeof(i)) == SOCKET_ERROR)
		return -1;

	net_broadcastsocket = socket;

	return 0;
}


//=============================================================================

int UDP_Broadcast (int socket, byte *buf, int len)
{
	int ret;

	if (socket != net_broadcastsocket)
	{
		if (net_broadcastsocket != 0)
			Sys_Error("Attempted to use multiple broadcasts sockets\n");
		ret = UDP_MakeSocketBroadcastCapable (socket);
		if (ret == -1)
		{
			Con_Printf("Unable to make socket broadcast capable\n");
			return ret;
		}
	}

	return UDP_Write (socket, buf, len, &broadcastaddr);
}

//=============================================================================

int UDP_Write (int socket, byte *buf, int len, struct qsockaddr *addr)
{
	int ret;

	ret = sendto ((SOCKET)socket, (const char *)buf, len, 0, (struct sockaddr *)addr, sizeof(struct qsockaddr));
	if (ret == SOCKET_ERROR)
		return UDP_WouldBlock() ? 0 : -1;
	return ret;
}

//=============================================================================

char *UDP_AddrToString (struct qsockaddr *addr)
{
	static char buffer[22];
	int haddr;

	haddr = ntohl(((struct sockaddr_in *)addr)->sin_addr.s_addr);
	sprintf(buffer, "%d.%d.%d.%d:%d", (haddr >> 24) & 0xff, (haddr >> 16) & 0xff, (haddr >> 8) & 0xff, haddr & 0xff, ntohs(((struct sockaddr_in *)addr)->sin_port));
	return buffer;
}

//=============================================================================

int UDP_StringToAddr (char *string, struct qsockaddr *addr)
{
	int ha1, ha2, ha3, ha4, hp;
	int ipaddr;

	sscanf(string, "%d.%d.%d.%d:%d", &ha1, &ha2, &ha3, &ha4, &hp);
	ipaddr = (ha1 << 24) | (ha2 << 16) | (ha3 << 8) | ha4;

	addr->sa_family = AF_INET;
	((struct sockaddr_in *)addr)->sin_addr.s_addr = htonl(ipaddr);
	((struct sockaddr_in *)addr)->sin_port = htons((unsigned short)hp);
	return 0;
}

//=============================================================================

int UDP_GetSocketAddr (int socket, struct qsockaddr *addr)
{
	int addrlen = sizeof(struct qsockaddr);
	unsigned int a;

	Q_memset(addr, 0, sizeof(struct qsockaddr));
	getsockname((SOCKET)socket, (struct sockaddr *)addr, &addrlen);

	// A socket bound to INADDR_ANY reports 0.0.0.0; substitute the address the
	// console actually answers on so the value is usable by a remote peer.
	a = ((struct sockaddr_in *)addr)->sin_addr.s_addr;
	if (a == 0 || a == htonl(INADDR_LOOPBACK))
		((struct sockaddr_in *)addr)->sin_addr.s_addr = myAddr;

	return 0;
}

//=============================================================================

int UDP_GetNameFromAddr (struct qsockaddr *addr, char *name)
{
	// XNet has no reverse resolver (and a LAN game has no DNS worth asking), so
	// the dotted quad is the name.
	Q_strcpy (name, UDP_AddrToString (addr));
	return 0;
}

//=============================================================================

int UDP_GetAddrFromName(char *name, struct qsockaddr *addr)
{
	// Numeric only. XNet exposes no gethostbyname; XNetDnsLookup exists but is
	// asynchronous and pointless for LAN play, where every address the browser
	// or the direct-connect screen produces is already a dotted quad.
	if (name[0] >= '0' && name[0] <= '9')
		return PartialIPAddress (name, addr);

	return -1;
}

//=============================================================================

int UDP_AddrCompare (struct qsockaddr *addr1, struct qsockaddr *addr2)
{
	if (addr1->sa_family != addr2->sa_family)
		return -1;

	if (((struct sockaddr_in *)addr1)->sin_addr.s_addr != ((struct sockaddr_in *)addr2)->sin_addr.s_addr)
		return -1;

	if (((struct sockaddr_in *)addr1)->sin_port != ((struct sockaddr_in *)addr2)->sin_port)
		return 1;

	return 0;
}

//=============================================================================

int UDP_GetSocketPort (struct qsockaddr *addr)
{
	return ntohs(((struct sockaddr_in *)addr)->sin_port);
}


int UDP_SetSocketPort (struct qsockaddr *addr, int port)
{
	((struct sockaddr_in *)addr)->sin_port = htons((unsigned short)port);
	return 0;
}

//=============================================================================

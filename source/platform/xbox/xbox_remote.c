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
// xbox_remote.c -- RemoteControl channel (TCP 1001) for on-hardware testing
//
//     PING                 -> "OK GAME"
//     STATUS               -> "STATUS <state> map="..." fps=N ..."
//     SCREENSHOT           -> "200 BMP <n>\r\n" + a 24bpp BMP from the framebuffer
//     CONSOLE [lines]      -> "200 CONSOLE <n>\r\n" + console scrollback
//     CMD <text>           -> runs <text> as a console command
//     LOAD <map>           -> shorthand for CMD map <map>
//     EXIT                 -> back to the dashboard
//     REBOOT               -> cold boot the console

#include "../../nzportable_def.h"

#include <xtl.h>
#include <winsockx.h>

#include "xbox_net.h"
#include "xbox_remote.h"
#include "xbox_crash.h"
#include "xbox_launch.h"
#include "fakeglx/fakeglx.h"

const char *IN_KeyLogText (void);
int         IN_KeyLogSize (void);
void        IN_KeyLogReset (void);

#define MAX_REMOTE_CONNS	2			// a dev box plus a spare
#define REMOTE_REQ_CAP		512			// commands are short lines
#define REMOTE_CONSOLE_CAP	(16 * 1024)

// HalReturnToFirmware is exported by xboxkrnl.lib but not declared in the
// retail XDK headers (it is a kernel-level entry point), so declare it here.
// Routine 2 is a cold reboot; the dashboard route is XLaunchNewImage(NULL,NULL).
#define HAL_REBOOT_ROUTINE	2
VOID WINAPI HalReturnToFirmware (DWORD Routine);

typedef struct
{
	SOCKET	sock;
	int		fill;
	char	buf[REMOTE_REQ_CAP];
} remote_conn_t;

static SOCKET			remote_listen = INVALID_SOCKET;
static remote_conn_t	remote_conns[MAX_REMOTE_CONNS];
static qboolean			remote_enabled = false;

// Screenshot scratch. Allocated on first use and kept - a 640x480 24bpp BMP is
// ~900 KB and we would rather not churn the 64 MB heap once a frame.
static byte				*remote_shot = NULL;
static int				remote_shot_size = 0;

// A capture spans frames: requested here, taken at the swap, replied to later.
typedef enum
{
	SHOT_IDLE = 0,
	SHOT_REQUESTED,		// waiting for the next GL_EndRendering
	SHOT_READY			// bytes in remote_shot, waiting to be sent
} shot_state_t;

static shot_state_t	remote_shot_state = SHOT_IDLE;
static SOCKET		remote_shot_sock  = INVALID_SOCKET;
static int			remote_shot_bytes = 0;
static int			remote_shot_wait  = 0;

// Set by a command that wants its connection held open past the usual
// one-command-per-connection close.
static qboolean		remote_keep_open = false;

// A client that vanishes mid-request must not pin the capture slot forever.
#define SHOT_WAIT_LIMIT		600		// polls, not frames -- see RemoteControl_Poll

extern int	con_totallines;
extern int	con_current;
extern int	con_linewidth;
extern char	*con_text;

/*
===============
RemoteControl_SetNonBlocking
===============
*/
static void RemoteControl_SetNonBlocking (SOCKET sock)
{
	DWORD mode = 1;
	ioctlsocket(sock, FIONBIO, &mode);
}

/*
===============
RemoteControl_CloseConn
===============
*/
static void RemoteControl_CloseConn (int idx)
{
	if (idx < 0 || idx >= MAX_REMOTE_CONNS)
		return;

	if (remote_conns[idx].sock != INVALID_SOCKET)
	{
		closesocket(remote_conns[idx].sock);
		remote_conns[idx].sock = INVALID_SOCKET;
	}

	remote_conns[idx].fill = 0;
}

/*
===============
RemoteControl_SendAll

Bounded spin on WOULDBLOCK. A stalled client gets dropped rather than being
allowed to hold the frame hostage.
===============
*/
static qboolean RemoteControl_SendAll (SOCKET sock, const void *data, int len)
{
	const char	*p = (const char *)data;
	int			sent = 0;
	int			stalls = 0;

	while (sent < len)
	{
		int n = send(sock, p + sent, len - sent, 0);

		if (n > 0)
		{
			sent += n;
			stalls = 0;
			continue;
		}

		if (n == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK)
		{
			if (++stalls > 20000)
				return false;

			Sleep(1);
			continue;
		}

		return false;
	}

	return true;
}

static qboolean RemoteControl_SendLine (SOCKET sock, const char *line)
{
	return RemoteControl_SendAll(sock, line, (int)strlen(line));
}

/*
===============
RemoteControl_BuildBMP

Grabs the live frame and wraps it in a 24bpp bottom-up BMP -- the format
remote_control.py's bmp_to_ppm expects. glReadPixels already returns rows
bottom-up, which is the same order BMP stores them, so no flip is needed.
===============
*/
static int RemoteControl_BuildBMP (void)
{
	int		width = vid.width;
	int		height = vid.height;
	int		row_bytes = ((width * 3) + 3) & ~3;
	int		pixel_bytes = row_bytes * height;
	int		total = 54 + pixel_bytes;
	byte	*px;
	byte	*hdr;
	int		y;

	if (width <= 0 || height <= 0)
		return 0;

	if (remote_shot_size < total)
	{
		if (remote_shot)
			free(remote_shot);

		remote_shot = (byte *)malloc(total);
		remote_shot_size = remote_shot ? total : 0;

		if (!remote_shot)
			return 0;
	}

	hdr = remote_shot;
	px  = remote_shot + 54;

	// glReadPixels packs rows tightly; BMP rows are 4-byte aligned. Read into
	// the tail of the buffer and expand in place, back to front, when they
	// differ - avoids a second large allocation.
	glReadPixels(0, 0, width, height, GL_RGB, GL_UNSIGNED_BYTE, px);

	if (row_bytes != width * 3)
	{
		for (y = height - 1; y >= 0; y--)
			memmove(px + y * row_bytes, px + y * (width * 3), width * 3);
	}

	// BMP stores BGR, glReadPixels gave us RGB.
	for (y = 0; y < height; y++)
	{
		byte *row = px + y * row_bytes;
		int   x;

		for (x = 0; x < width; x++)
		{
			byte t = row[x * 3 + 0];
			row[x * 3 + 0] = row[x * 3 + 2];
			row[x * 3 + 2] = t;
		}
	}

	memset(hdr, 0, 54);
	hdr[0] = 'B'; hdr[1] = 'M';
	*(int *)(hdr +  2) = total;
	*(int *)(hdr + 10) = 54;			// pixel data offset
	*(int *)(hdr + 14) = 40;			// BITMAPINFOHEADER size
	*(int *)(hdr + 18) = width;
	*(int *)(hdr + 22) = height;		// positive => bottom-up
	*(short *)(hdr + 26) = 1;			// planes
	*(short *)(hdr + 28) = 24;			// bpp
	*(int *)(hdr + 34) = pixel_bytes;

	return total;
}

/*
===============
RemoteControl_CaptureFrame

Called from GL_EndRendering, after the scene is drawn and before the swap. This
is the only moment the finished frame is readable: Present discards the back
buffer, so anything sampling it later gets undefined contents -- black, in
practice, for a 3D scene.

Does nothing unless a capture was actually asked for, so the cost on an ordinary
frame is one comparison.
===============
*/
void RemoteControl_CaptureFrame (void)
{
	if (remote_shot_state != SHOT_REQUESTED)
		return;

	remote_shot_bytes = RemoteControl_BuildBMP();
	remote_shot_state = SHOT_READY;
}

/*
===============
RemoteControl_ServicePendingShot

Sends a completed capture and closes the connection it was requested on.
===============
*/
static void RemoteControl_ServicePendingShot (void)
{
	char reply[64];

	if (remote_shot_state == SHOT_REQUESTED)
	{
		// The frame has not come round yet. Give up eventually rather than
		// holding the slot - a game stuck before its first swap would
		// otherwise block every future capture.
		if (++remote_shot_wait > SHOT_WAIT_LIMIT)
		{
			if (remote_shot_sock != INVALID_SOCKET)
				RemoteControl_SendLine(remote_shot_sock, "504 CAPTURE TIMEOUT\r\n");

			remote_shot_state = SHOT_IDLE;
			remote_shot_sock  = INVALID_SOCKET;
		}
		return;
	}

	if (remote_shot_state != SHOT_READY)
		return;

	if (remote_shot_sock != INVALID_SOCKET)
	{
		if (remote_shot_bytes <= 0)
		{
			RemoteControl_SendLine(remote_shot_sock, "500 CAPTURE FAILED\r\n");
		}
		else
		{
			_snprintf(reply, sizeof(reply) - 1, "200 BMP %d\r\n", remote_shot_bytes);
			reply[sizeof(reply) - 1] = '\0';

			if (RemoteControl_SendLine(remote_shot_sock, reply))
				RemoteControl_SendAll(remote_shot_sock, remote_shot, remote_shot_bytes);
		}

		closesocket(remote_shot_sock);
	}

	remote_shot_state = SHOT_IDLE;
	remote_shot_sock  = INVALID_SOCKET;
	remote_shot_bytes = 0;
}

/*
===============
RemoteControl_SendConsole

Flattens the console scrollback, newest `lines` lines, and ships it. This is
the only way to read Con_Printf output on a retail console.
===============
*/
static void RemoteControl_SendConsole (SOCKET sock, int lines)
{
	static char	out[REMOTE_CONSOLE_CAP];
	int			len = 0;
	int			i;
	char		header[64];

	if (!con_text || con_linewidth <= 0)
	{
		RemoteControl_SendLine(sock, "204 NO CONSOLE\r\n");
		return;
	}

	if (lines <= 0 || lines > con_totallines)
		lines = con_totallines;

	for (i = con_current - lines + 1; i <= con_current; i++)
	{
		char	*src = con_text + (i % con_totallines) * con_linewidth;
		int		last = con_linewidth - 1;

		if (i < 0)
			continue;

		while (last >= 0 && src[last] == ' ')
			last--;

		if (last >= 0)
		{
			int copy = last + 1;

			if (len + copy + 2 >= REMOTE_CONSOLE_CAP)
				break;

			memcpy(out + len, src, copy);
			len += copy;
		}

		if (len + 2 >= REMOTE_CONSOLE_CAP)
			break;

		out[len++] = '\r';
		out[len++] = '\n';
	}

	_snprintf(header, sizeof(header) - 1, "200 CONSOLE %d\r\n", len);
	header[sizeof(header) - 1] = '\0';

	if (RemoteControl_SendLine(sock, header) && len > 0)
		RemoteControl_SendAll(sock, out, len);
}

/*
===============
RemoteControl_Execute

Handles one complete command line. `line` is NUL-terminated and stripped.
===============
*/
static void RemoteControl_Execute (SOCKET sock, char *line)
{
	char reply[256];

	while (*line == ' ' || *line == '\t')
		line++;

	if (!Q_strncasecmp(line, "PING", 4))
	{
		RemoteControl_SendLine(sock, "OK GAME\r\n");
		return;
	}

	if (!Q_strncasecmp(line, "STATUS", 6))
	{
		// informational only. the draw accounting rides along because it turns
		// out to separate a scene that isn't being drawn from one that is drawn
		// and then transformed off-screen, which look identical from the couch
		{
			unsigned dc = 0, dp = 0, df = 0;
			d3dGetDrawStats(&dc, &dp, &df);

			_snprintf(reply, sizeof(reply) - 1,
					  "STATUS %s map=\"%s\" level=\"%s\" %dx%d draws=%u prims=%u failed=%u\r\n",
					  (cls.state == ca_connected) ? "INGAME" : "IDLE",
					  sv.name[0] ? sv.name : "",
					  cl.levelname[0] ? cl.levelname : "",
					  vid.width, vid.height, dc, dp, df);
			reply[sizeof(reply) - 1] = '\0';
			RemoteControl_SendLine(sock, reply);
			return;
		}

		_snprintf(reply, sizeof(reply) - 1,
				  "STATUS %s map=\"%s\" level=\"%s\" %dx%d\r\n",
				  (cls.state == ca_connected) ? "INGAME" : "IDLE",
				  sv.name[0] ? sv.name : "",
				  cl.levelname[0] ? cl.levelname : "",
				  vid.width, vid.height);
		reply[sizeof(reply) - 1] = '\0';
		RemoteControl_SendLine(sock, reply);
		return;
	}

	// Deferred: the finished frame only exists between the draw and the swap, and
	// this runs before both. Register the request, let the frame complete, and
	// RemoteControl_CaptureFrame fills the buffer at the right moment; the poll
	// loop sends the reply once it is ready. Capturing here read back a black
	// screen in-game, because Present had already discarded the buffer.
	if (!Q_strncasecmp(line, "SCREENSHOT", 10))
	{
		if (remote_shot_state != SHOT_IDLE)
		{
			RemoteControl_SendLine(sock, "503 CAPTURE BUSY\r\n");
			return;
		}

		remote_shot_state = SHOT_REQUESTED;
		remote_shot_sock  = sock;
		remote_shot_wait  = 0;
		remote_keep_open  = true;		// reply goes out when the frame lands
		return;
	}

	if (!Q_strncasecmp(line, "CONSOLE", 7))
	{
		int lines = Q_atoi(line + 7);
		RemoteControl_SendConsole(sock, lines > 0 ? lines : 40);
		return;
	}

	// The boot milestones, straight out of RAM. Unlike CONSOLE this needs no
	// engine state at all, so it answers even when Host_Init never finished --
	// which is the whole reason it exists.
	if (!Q_strncasecmp(line, "BOOTLOG", 7))
	{
		int size = Sys_BootLogSize();

		_snprintf(reply, sizeof(reply) - 1, "200 BOOTLOG %d\r\n", size);
		reply[sizeof(reply) - 1] = '\0';

		if (RemoteControl_SendLine(sock, reply) && size > 0)
			RemoteControl_SendAll(sock, Sys_BootLogText(), size);
		return;
	}

	// The key edges the pad has produced since the last reset. Lets a report
	// like "this button also does that" be checked against what the hardware
	// layer actually emitted. KEYLOG CLEAR starts a fresh capture.
	if (!Q_strncasecmp(line, "KEYLOG", 6))
	{
		int size;

		if (!Q_strncasecmp(line + 6, " CLEAR", 6))
		{
			IN_KeyLogReset();
			RemoteControl_SendLine(sock, "200 KEYLOG CLEARED\r\n");
			return;
		}

		size = IN_KeyLogSize();

		_snprintf(reply, sizeof(reply) - 1, "200 KEYLOG %d\r\n", size);
		reply[sizeof(reply) - 1] = '\0';

		if (RemoteControl_SendLine(sock, reply) && size > 0)
			RemoteControl_SendAll(sock, IN_KeyLogText(), size);
		return;
	}

	// The transforms currently on the device. With geometry confirmed submitted
	// and accepted but invisible, this is the remaining unknown.
	if (!Q_strncasecmp(line, "MATRIX", 6))
	{
		float w[16], v[16], p[16];
		char  buf[1024];
		int   n = 0, i;

		d3dGetMatrices(w, v, p);

		n += _snprintf(buf + n, sizeof(buf) - n - 1, "200 MATRIX\r\n");

		for (i = 0; i < 4; i++)
			n += _snprintf(buf + n, sizeof(buf) - n - 1, "world %8.3f %8.3f %8.3f %8.3f\n",
						   w[i*4+0], w[i*4+1], w[i*4+2], w[i*4+3]);
		for (i = 0; i < 4; i++)
			n += _snprintf(buf + n, sizeof(buf) - n - 1, "view  %8.3f %8.3f %8.3f %8.3f\n",
						   v[i*4+0], v[i*4+1], v[i*4+2], v[i*4+3]);
		for (i = 0; i < 4; i++)
			n += _snprintf(buf + n, sizeof(buf) - n - 1, "proj  %8.3f %8.3f %8.3f %8.3f\n",
						   p[i*4+0], p[i*4+1], p[i*4+2], p[i*4+3]);

		buf[sizeof(buf) - 1] = '\0';
		RemoteControl_SendLine(sock, buf);
		return;
	}

	// The crash dump, also from RAM, served by the console that is still parked
	// in the fault. Answers 204 when nothing has crashed, so an empty reply is
	// never ambiguous the way a leftover file on disk is.
	if (!Q_strncasecmp(line, "CRASH", 5))
	{
		int size = Sys_CrashLogSize();

		if (size <= 0)
		{
			RemoteControl_SendLine(sock, "204 NO CRASH\r\n");
			return;
		}

		_snprintf(reply, sizeof(reply) - 1, "200 CRASH %d\r\n", size);
		reply[sizeof(reply) - 1] = '\0';

		if (RemoteControl_SendLine(sock, reply))
			RemoteControl_SendAll(sock, Sys_CrashLogText(), size);
		return;
	}

	if (!Q_strncasecmp(line, "CMD", 3))
	{
		char *arg = line + 3;

		while (*arg == ' ' || *arg == '\t')
			arg++;

		if (!*arg)
		{
			RemoteControl_SendLine(sock, "ERR usage: CMD <console command>\r\n");
			return;
		}

		// Queued rather than executed inline: Cbuf_Execute runs at a defined
		// point in the frame, and a `map` from inside a socket poll would tear
		// down state the caller is still standing on.
		Cbuf_AddText(va("%s\n", arg));
		RemoteControl_SendLine(sock, "200 QUEUED\r\n");
		return;
	}

	if (!Q_strncasecmp(line, "LOAD", 4))
	{
		char *arg = line + 4;

		while (*arg == ' ' || *arg == '\t')
			arg++;

		// A bare LOAD is the client's role probe: "usage" identifies a GAME,
		// "not game" a launcher. Keep this wording.
		if (!*arg)
		{
			RemoteControl_SendLine(sock, "ERR usage: LOAD <map>\r\n");
			return;
		}

		Cbuf_AddText(va("map %s\n", arg));
		RemoteControl_SendLine(sock, "200 QUEUED\r\n");
		return;
	}

	if (!Q_strncasecmp(line, "EXIT", 4))
	{
		RemoteControl_SendLine(sock, "200 EXITING\r\n");

		// not through Cbuf - Host_Quit_f bails unless key_dest is key_console,
		// and after a fatal error nothing drains the buffer anyway.
		if (host_initialized)
			Sys_Quit();
		else
			Sys_ReturnToLauncher();

		return;
	}

	if (!Q_strncasecmp(line, "REBOOT", 6))
	{
		RemoteControl_SendLine(sock, "200 REBOOTING\r\n");

		// Warm reboot: the video encoder keeps whatever gamma ramp is loaded,
		// so give it back before handing over. See d3dRestoreGammaRamp.
		d3dRestoreGammaRamp();

		HalReturnToFirmware(HAL_REBOOT_ROUTINE);
		return;
	}

	RemoteControl_SendLine(sock, "ERR unknown command\r\n");
}

/*
===============
RemoteControl_Init
===============
*/
void RemoteControl_Init (void)
{
	int i;

	for (i = 0; i < MAX_REMOTE_CONNS; i++)
	{
		remote_conns[i].sock = INVALID_SOCKET;
		remote_conns[i].fill = 0;
	}

	remote_enabled = true;	// the listener itself is created lazily in Poll
}

/*
===============
RemoteControl_CreateListener

Deferred: XNet may not be up at Host_Init time (DHCP), so this is retried from
Poll until it succeeds.
===============
*/
static qboolean RemoteControl_CreateListener (void)
{
	struct sockaddr_in	addr;
	BOOL				reuse = TRUE;

	if (!XboxNet_EnsureStarted())
		return false;

	remote_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (remote_listen == INVALID_SOCKET)
		return false;

	RemoteControl_SetNonBlocking(remote_listen);

	setsockopt(remote_listen, SOL_SOCKET, SO_REUSEADDR,
			   (const char *)&reuse, sizeof(reuse));

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(XBOX_REMOTE_PORT);
	addr.sin_addr.s_addr = INADDR_ANY;	// the client is a PC on the LAN

	if (bind(remote_listen, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR)
	{
		closesocket(remote_listen);
		remote_listen = INVALID_SOCKET;
		return false;
	}

	if (listen(remote_listen, MAX_REMOTE_CONNS) == SOCKET_ERROR)
	{
		closesocket(remote_listen);
		remote_listen = INVALID_SOCKET;
		return false;
	}

	Con_Printf("RemoteControl listening on %s:%d\n",
			   XboxNet_GetAddressString(), XBOX_REMOTE_PORT);

	return true;
}

/*
===============
RemoteControl_Poll
===============
*/
void RemoteControl_Poll (void)
{
	// A capture requested on an earlier poll may have completed at the last swap.
	RemoteControl_ServicePendingShot ();

	static int	retry_countdown = 0;
	int			i;

	if (!remote_enabled)
		return;

	if (remote_listen == INVALID_SOCKET)
	{
		// Retry roughly once a second rather than every frame - XNetStartup is
		// not free and the link can take a while to come up after a cold boot.
		if (--retry_countdown > 0)
			return;

		retry_countdown = 60;

		if (!RemoteControl_CreateListener())
			return;
	}

	// Accept whatever is pending.
	for (;;)
	{
		SOCKET	s = accept(remote_listen, NULL, NULL);
		int		slot = -1;

		if (s == INVALID_SOCKET)
			break;			// WSAEWOULDBLOCK: nothing waiting

		for (i = 0; i < MAX_REMOTE_CONNS; i++)
		{
			if (remote_conns[i].sock == INVALID_SOCKET)
			{
				slot = i;
				break;
			}
		}

		if (slot < 0)
		{
			closesocket(s);	// refuse rather than queue unbounded
			continue;
		}

		RemoteControl_SetNonBlocking(s);
		remote_conns[slot].sock = s;
		remote_conns[slot].fill = 0;
	}

	// Accumulate and dispatch. A command may arrive split across frames.
	for (i = 0; i < MAX_REMOTE_CONNS; i++)
	{
		remote_conn_t	*c = &remote_conns[i];
		int				n, j;

		if (c->sock == INVALID_SOCKET)
			continue;

		n = recv(c->sock, c->buf + c->fill, REMOTE_REQ_CAP - 1 - c->fill, 0);

		if (n > 0)
		{
			c->fill += n;
		}
		else if (n == 0)
		{
			RemoteControl_CloseConn(i);		// peer closed
			continue;
		}
		else if (WSAGetLastError() != WSAEWOULDBLOCK)
		{
			RemoteControl_CloseConn(i);
			continue;
		}

		// Look for a complete line.
		for (j = 0; j < c->fill; j++)
		{
			if (c->buf[j] == '\n')
			{
				int end = j;

				while (end > 0 && (c->buf[end - 1] == '\r' || c->buf[end - 1] == ' '))
					end--;

				c->buf[end] = '\0';

				remote_keep_open = false;
				RemoteControl_Execute(c->sock, c->buf);

				if (remote_keep_open)
				{
					// SCREENSHOT: the socket now belongs to the pending capture,
					// which closes it once the frame lands. Drop our reference
					// without closing, or the reply would go to a dead socket.
					c->sock = INVALID_SOCKET;
					c->fill = 0;
					remote_keep_open = false;
				}
				else
				{
					// One command per connection, as the client expects.
					RemoteControl_CloseConn(i);
				}
				break;
			}
		}

		// Overlong garbage: drop rather than grow.
		if (c->sock != INVALID_SOCKET && c->fill >= REMOTE_REQ_CAP - 1)
			RemoteControl_CloseConn(i);
	}
}

/*
===============
RemoteControl_Shutdown
===============
*/
void RemoteControl_Shutdown (void)
{
	int i;

	for (i = 0; i < MAX_REMOTE_CONNS; i++)
		RemoteControl_CloseConn(i);

	if (remote_listen != INVALID_SOCKET)
	{
		closesocket(remote_listen);
		remote_listen = INVALID_SOCKET;
	}

	if (remote_shot)
	{
		free(remote_shot);
		remote_shot = NULL;
		remote_shot_size = 0;
	}

	remote_enabled = false;
}

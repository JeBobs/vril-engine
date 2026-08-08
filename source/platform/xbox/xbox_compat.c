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
// xbox_compat.c -- symbols the linker wants that the XDK's libcmt lacks
// (xbox_compat.h covers the ones the compiler needs to see)

#include <xtl.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>

#include "../../nzportable_def.h"
#include "xbox_crash.h"

/*
===============================================================================

	__ftol2_sse

	MSVC compiled with /arch:SSE emits calls to __ftol2_sse for every
	float-to-integer conversion. The XDK CRT only ships the older _ftol, so
	without this every one of the ~30 objects that does a cast fails to link.

	Truncation toward zero is what C requires, and what cvttsd2si does.

===============================================================================
*/
// _ftol2_sse, not __ftol2_sse - 32-bit MSVC prepends the underscore itself.
// argument on the x87 stack, 64-bit result in edx:eax. C wants truncation
// toward zero and the default x87 mode is round-to-nearest, hence the control
// word shuffle around the fistp.
__declspec(naked) void _ftol2_sse (void)
{
	__asm
	{
		sub		esp, 12
		fnstcw	word ptr [esp+8]		// save caller's control word
		mov		cx, word ptr [esp+8]
		or		cx, 0C00h				// RC = 11b, round toward zero
		mov		word ptr [esp+10], cx
		fldcw	word ptr [esp+10]
		fistp	qword ptr [esp]			// convert and pop
		fldcw	word ptr [esp+8]		// restore caller's control word
		mov		eax, dword ptr [esp]
		mov		edx, dword ptr [esp+4]
		add		esp, 12
		ret
	}
}

/*
===============================================================================

	POSIX file descriptors

	Only console.c's Con_DebugLog uses these, and only for -condebug. Backing
	them with stdio keeps the shared file untouched; a full fd layer would be
	far more than this one caller needs.

===============================================================================
*/
#define XBOX_MAX_FDS	8

static FILE *xbox_fds[XBOX_MAX_FDS];

int open (const char *path, int flags, ...)
{
	const char *mode;
	int i;

	for (i = 1; i < XBOX_MAX_FDS; i++)
		if (!xbox_fds[i])
			break;

	if (i == XBOX_MAX_FDS)
		return -1;

	if (flags & O_APPEND)
		mode = "ab";
	else if (flags & O_WRONLY)
		mode = "wb";
	else
		mode = "rb";

	xbox_fds[i] = fopen(path, mode);

	if (!xbox_fds[i])
		return -1;

	return i;
}

int write (int fd, const void *buf, unsigned int count)
{
	if (fd <= 0 || fd >= XBOX_MAX_FDS || !xbox_fds[fd])
		return -1;

	return (int)fwrite(buf, 1, count, xbox_fds[fd]);
}

int close (int fd)
{
	if (fd <= 0 || fd >= XBOX_MAX_FDS || !xbox_fds[fd])
		return -1;

	fclose(xbox_fds[fd]);
	xbox_fds[fd] = NULL;

	return 0;
}

int unlink (const char *path)
{
	return DeleteFile(path) ? 0 : -1;
}

/*
===============================================================================

	Path separators

	Quake builds paths with forward slashes; the Xbox filesystem takes only
	backslashes. xbox_compat.h redirects fopen here so every call site is
	covered, shared code included. See the header for how the mismatch presented.

===============================================================================
*/
#undef fopen	// we are the implementation; call the real one below

void Sys_FixPath (const char *in, char *out, int size)
{
	int i;

	for (i = 0; i < size - 1 && in[i]; i++)
		out[i] = (in[i] == '/') ? '\\' : in[i];

	out[i] = '\0';
}

FILE *Sys_fopen (const char *path, const char *mode)
{
	char fixed[MAX_OSPATH * 2];

	if (!path)
		return NULL;

	Sys_FixPath (path, fixed, sizeof(fixed));

	return fopen (fixed, mode);
}

/*
===============================================================================

	Misc CRT gaps

===============================================================================
*/

// stb_image (source/images.c) calls fopen_s when it sees a modern _MSC_VER.
// Returns plain int rather than errno_t: the XDK's stdio.h shadows MSVC's and
// never defines that typedef.
int fopen_s (FILE **f, const char *name, const char *mode)
{
	if (!f)
		return 1;

	*f = fopen(name, mode);

	return (*f) ? 0 : 1;
}

// sv_phys.c guards against NaN velocities/origins leaking out of QuakeC.
int isnanf (float x)
{
	return _isnan((double)x);
}

// BSD string functions. newlib gives the other backends these for free; MSVC
// has no equivalent, so route them at the OpenBSD copies in bsp_strlcpy.c.
size_t strlcpy (char *dst, const char *src, size_t siz)
{
	return q_strlcpy(dst, src, siz);
}

size_t strlcat (char *dst, const char *src, size_t siz)
{
	return q_strlcat(dst, src, siz);
}

/*
===============================================================================

	GLU

	gl_rmain.c calls gluPerspective. fakeglx implements GL only, and this is
	the single GLU entry point the renderer uses -- note gl_rmain.c already
	carries its own MYgluPerspective for other paths, so this just mirrors it.

===============================================================================
*/
void gluPerspective (GLdouble fovy, GLdouble aspect, GLdouble zNear, GLdouble zFar)
{
	GLdouble xmin, xmax, ymin, ymax;

	ymax = zNear * tan(fovy * M_PI / 360.0);
	ymin = -ymax;

	xmin = ymin * aspect;
	xmax = ymax * aspect;

	// the projection matrix reaching D3D came out every-element infinity, which
	// makes every vertex NaN - the 3D scene was black while the HUD on its own
	// ortho matrix drew fine. log the inputs and the frustum they produce so the
	// infinity traces back to a specific term
	{
		static int logged = 0;

		if (logged < 3)
		{
			logged++;
			Sys_BootLog("gluPerspective%d: fovy=%f aspect=%f near=%f far=%f\n",
						logged, (double)fovy, (double)aspect, (double)zNear, (double)zFar);
			Sys_BootLog("  -> frustum x[%f .. %f] y[%f .. %f]\n",
						(double)xmin, (double)xmax, (double)ymin, (double)ymax);
		}
	}

	glFrustum(xmin, xmax, ymin, ymax, zNear, zFar);
}

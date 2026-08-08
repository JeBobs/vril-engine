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
// xbox_compat.h -- CRT gap fillers for the Original Xbox
// A modern MSVC toolset against the XDK's 2003-era libcmt, which predates C99.

#ifndef XBOX_COMPAT_H
#define XBOX_COMPAT_H

#include <math.h>
#include <float.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// C99 names the XDK CRT spells differently
#define vsnprintf	_vsnprintf
#define snprintf	_snprintf
#define strdup		_strdup
#define strcasecmp	_stricmp
#define strncasecmp	_strnicmp

// isnan is C99 and this math.h predates it, but the CRT does export the
// classifier under Microsoft's spelling (float.h declares _isnan(double)).
// SV_CheckVelocity is the caller; a float argument just widens.
#ifndef isnan
#define isnan		_isnan
#endif

// POSIX types
// ssize_t is POSIX rather than C, so no Microsoft CRT declares it. Con_DebugLog
// in shared code uses it for a write() result. int is the right width on a
// 32-bit target, matching the SSIZE_T the Win32 headers would have given us.
// Guarded with MSVC's own name in case a future SDK header gets there first.
#ifndef _SSIZE_T_DEFINED
#define _SSIZE_T_DEFINED
typedef int ssize_t;
#endif

// Path separators
// backslashes only here, and Quake builds paths with forward slashes. not
// obviously fatal either: GetFileAttributes tolerates '/', so Sys_FileTime says
// the file exists, the fopen after it fails, and COM_FindFile uses the -1 as a
// handle. intercepting fopen covers every call site, shared code included.
void  Sys_FixPath (const char *in, char *out, int size);
FILE *Sys_fopen (const char *path, const char *mode);
#define fopen	Sys_fopen

// GLU
// needs declaring before use. without a prototype the literals in
// gluPerspective(fov, aspect, 4, 4096) go in as 4-byte ints where the
// definition reads doubles, so zNear/zFar arrive 0.0 and the whole projection
// matrix comes out infinity. plain double because GLdouble isn't in scope.
void gluPerspective (double fovy, double aspect, double zNear, double zFar);

// C99 float math
static __inline float fabsf  (float x)           { return (float)fabs(x); }
static __inline float sqrtf  (float x)           { return (float)sqrt(x); }
static __inline float sinf   (float x)           { return (float)sin(x); }
static __inline float cosf   (float x)           { return (float)cos(x); }
static __inline float tanf   (float x)           { return (float)tan(x); }
static __inline float asinf  (float x)           { return (float)asin(x); }
static __inline float acosf  (float x)           { return (float)acos(x); }
static __inline float atanf  (float x)           { return (float)atan(x); }
static __inline float atan2f (float y, float x)  { return (float)atan2(y, x); }
static __inline float expf   (float x)           { return (float)exp(x); }
static __inline float logf   (float x)           { return (float)log(x); }
static __inline float log10f (float x)           { return (float)log10(x); }
static __inline float powf   (float x, float y)  { return (float)pow(x, y); }
static __inline float floorf (float x)           { return (float)floor(x); }
static __inline float ceilf  (float x)           { return (float)ceil(x); }
static __inline float fmodf  (float x, float y)  { return (float)fmod(x, y); }
static __inline float sinhf  (float x)           { return (float)sinh(x); }
static __inline float coshf  (float x)           { return (float)cosh(x); }
static __inline float tanhf  (float x)           { return (float)tanh(x); }
static __inline float hypotf (float x, float y)  { return (float)_hypot(x, y); }

// C99 additions the old CRT lacks in any width.
static __inline float roundf (float x)           { return (x >= 0.0f) ? (float)floor(x + 0.5) : (float)ceil(x - 0.5); }
static __inline float fminf  (float x, float y)  { return (x < y) ? x : y; }
static __inline float fmaxf  (float x, float y)  { return (x > y) ? x : y; }
static __inline float truncf (float x)           { return (x >= 0.0f) ? (float)floor(x) : (float)ceil(x); }

static __inline double round (double x)          { return (x >= 0.0) ? floor(x + 0.5) : ceil(x - 0.5); }
static __inline double fmin  (double x, double y){ return (x < y) ? x : y; }
static __inline double fmax  (double x, double y){ return (x > y) ? x : y; }
static __inline double trunc (double x)          { return (x >= 0.0) ? floor(x) : ceil(x); }

// C99 <math.h> constants the old CRT does not define.
#ifndef INFINITY
#define INFINITY	((float)(1e300 * 1e300))
#endif
#ifndef NAN
#define NAN			((float)(INFINITY * 0.0f))
#endif

#endif // XBOX_COMPAT_H

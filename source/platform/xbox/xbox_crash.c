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
// xbox_crash.c -- fault capture for the Original Xbox
// Only covers faults; a hang raises no exception, so Sys_BootLog catches those.

#include "../../nzportable_def.h"
#include "../../_build_info.h"

#include <xtl.h>

#include "xbox_crash.h"
#include "xbox_remote.h"
#include "xbox_launch.h"


#define MAX_STACK_FRAMES	24

extern void Sys_BootLog (char *fmt, ...);

static FILE *crash_file;

// RAM first, same reasoning as the boot log. Reading the dump off the HDD means
// rebooting to the launcher for FTP, and a stale file from an earlier run looks
// exactly like a fresh one - which cost a round of misdiagnosis. CRASH serves
// this buffer, so the dump reads back off a console still sitting in the fault.
#define CRASHLOG_CAP	4096

static char	crashlog_buf[CRASHLOG_CAP];
static int	crashlog_len = 0;

const char *Sys_CrashLogText (void)
{
	return crashlog_buf;
}

int Sys_CrashLogSize (void)
{
	return crashlog_len;
}

static void Crash_Print (char *fmt, ...)
{
	va_list	argptr;
	char	text[512];
	int		len;

	va_start (argptr, fmt);
	_vsnprintf (text, sizeof(text) - 1, fmt, argptr);
	va_end (argptr);

	text[sizeof(text) - 1] = '\0';
	len = (int)strlen(text);

	OutputDebugString (text);

	if (crashlog_len + len < CRASHLOG_CAP - 1)
	{
		memcpy (crashlog_buf + crashlog_len, text, len);
		crashlog_len += len;
		crashlog_buf[crashlog_len] = '\0';
	}

	if (crash_file)
	{
		fputs (text, crash_file);
		fflush (crash_file);	// the next line may be the one that faults
	}
}

/*
===============
Crash_DescribeCode
===============
*/
static const char *Crash_DescribeCode (DWORD code)
{
	switch (code)
	{
	case EXCEPTION_ACCESS_VIOLATION:		return "ACCESS_VIOLATION";
	case EXCEPTION_DATATYPE_MISALIGNMENT:	return "DATATYPE_MISALIGNMENT";
	case EXCEPTION_ILLEGAL_INSTRUCTION:		return "ILLEGAL_INSTRUCTION";
	case EXCEPTION_INT_DIVIDE_BY_ZERO:		return "INT_DIVIDE_BY_ZERO";
	case EXCEPTION_FLT_DIVIDE_BY_ZERO:		return "FLT_DIVIDE_BY_ZERO";
	case EXCEPTION_FLT_INVALID_OPERATION:	return "FLT_INVALID_OPERATION";
	case EXCEPTION_STACK_OVERFLOW:			return "STACK_OVERFLOW";
	case EXCEPTION_PRIV_INSTRUCTION:		return "PRIV_INSTRUCTION";
	case EXCEPTION_IN_PAGE_ERROR:			return "IN_PAGE_ERROR";
	case EXCEPTION_BREAKPOINT:				return "BREAKPOINT";
	default:								return "UNKNOWN";
	}
}

/*
===============
Crash_Readable

The Xbox address space is small and flat. Anything outside RAM is not worth
dereferencing inside a fault handler.
===============
*/
static qboolean Crash_Readable (DWORD addr)
{
	// address-range checks were wrong here: the first real dump had its stack at
	// 0xD003xxxx, well outside the 64 MB RAM window, so every frame was rejected
	// and the walk produced nothing but the faulting eip. rather than enumerate
	// what the kernel happens to use, try the read and let SEH judge it
	volatile DWORD probe;

	if (addr < 0x1000 || (addr & 3))
		return false;

	__try
	{
		probe = *(volatile DWORD *)addr;
		(void)probe;
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

/*
===============
Crash_WalkStack

Follows the saved-EBP chain. The build does not use /Oy (frame pointer omission
is off by default at /O2 for this project's settings), so most frames are
walkable; a broken link just ends the trace rather than faulting, because every
read is bounds-checked first.
===============
*/
static void Crash_WalkStack (DWORD eip, DWORD ebp)
{
	int		frame;
	DWORD	*fp;

	Crash_Print ("\nstack (raw addresses -- symbolicate against nzportable.map):\n");
	Crash_Print ("  [00] %08X   <- faulting eip\n", eip);

	fp = (DWORD *)ebp;

	for (frame = 1; frame < MAX_STACK_FRAMES; frame++)
	{
		DWORD next, ret;

		if (!Crash_Readable((DWORD)fp) || ((DWORD)fp & 3))
			break;

		next = fp[0];
		ret  = fp[1];

		if (!Crash_Readable(ret))
			break;

		Crash_Print ("  [%02d] %08X\n", frame, ret);

		// The chain must climb; anything else is a corrupt or hand-rolled frame.
		if (next <= (DWORD)fp || !Crash_Readable(next))
			break;

		fp = (DWORD *)next;
	}
}

/*
===============
Sys_CrashFilter

Runs as the SEH filter, so this is the only place the full register set exists.
Everything here is deliberately minimal and allocation-free.
===============
*/
int Sys_CrashFilter (unsigned long code, struct _EXCEPTION_POINTERS *info)
{
	CONTEXT			*ctx;
	MEMORYSTATUS	mem;

	{
		char path[MAX_OSPATH];
		_snprintf (path, sizeof(path) - 1, "%snzp_crash.log", Sys_BaseDir());
		path[sizeof(path) - 1] = '\0';
		crash_file = fopen (path, "w");
	}

	Crash_Print ("=== NZ:P Xbox crash ===\n");
	Crash_Print ("build: %s %s (%s)\n", GIT_HASH, GIT_BRANCH, BUILD_DATE);
	Crash_Print ("exception %s (0x%08lX)\n", Crash_DescribeCode(code), code);

	if (info && info->ExceptionRecord)
	{
		Crash_Print ("at address %08X\n",
					 (unsigned int)info->ExceptionRecord->ExceptionAddress);

		if (code == EXCEPTION_ACCESS_VIOLATION &&
			info->ExceptionRecord->NumberParameters >= 2)
		{
			Crash_Print ("  %s address %08X\n",
						 info->ExceptionRecord->ExceptionInformation[0] ? "writing" : "reading",
						 (unsigned int)info->ExceptionRecord->ExceptionInformation[1]);
		}
	}

	GlobalMemoryStatus (&mem);
	Crash_Print ("memory: %lu KB total, %lu KB free\n",
				 (unsigned long)(mem.dwTotalPhys / 1024),
				 (unsigned long)(mem.dwAvailPhys / 1024));

	if (info && info->ContextRecord)
	{
		ctx = info->ContextRecord;

		Crash_Print ("\nregisters:\n");
		Crash_Print ("  eip=%08lX esp=%08lX ebp=%08lX eflags=%08lX\n",
					 ctx->Eip, ctx->Esp, ctx->Ebp, ctx->EFlags);
		Crash_Print ("  eax=%08lX ebx=%08lX ecx=%08lX edx=%08lX\n",
					 ctx->Eax, ctx->Ebx, ctx->Ecx, ctx->Edx);
		Crash_Print ("  esi=%08lX edi=%08lX cs=%04lX ss=%04lX\n",
					 ctx->Esi, ctx->Edi, ctx->SegCs, ctx->SegSs);

		Crash_WalkStack (ctx->Eip, ctx->Ebp);
	}

	// Engine state, best-effort. If the heap is what died this may itself fault,
	// which is why it comes last - everything above is already flushed.
	Crash_Print ("\nengine:\n");
	Crash_Print ("  map: %s\n", sv.name[0] ? sv.name : "(none)");
	Crash_Print ("  host_frametime: %f\n", (double)host_frametime);

	Crash_Print ("\n=== end ===\n");

	if (crash_file)
	{
		fclose (crash_file);
		crash_file = NULL;
	}

	// returning from here unwinds to main and ends the process, taking the only
	// channel that can report the crash with it. linger so the dump can be read,
	// then go back to the launcher rather than sit on a console nobody can
	// redeploy to
	Sys_FatalLingerThenReturn ();

	return EXCEPTION_EXECUTE_HANDLER;
}

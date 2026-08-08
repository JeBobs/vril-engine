/*
Copyright (C) 2025-2026 NZ:P Team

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
// menu_firstrun.c -- first-boot display setup
// Shown once, before the main menu, when there is no saved configuration.

#include "../nzportable_def.h"
#include "menu_defs.h"

// Safe zone is an Xbox-only feature (only its GL backend insets the 2D
// viewport), so the whole screen is too. Everything below compiles away on the
// other platforms rather than offering a setup step that configures nothing.
#ifdef _XBOX

extern cvar_t	scr_safezone;
extern cvar_t	scr_setup_done;

// corner brackets rather than a full rectangle - a continuous 1px border is
// easy to lose against a bright background and hard to judge when it's only
// partly cut off. four corners give four unambiguous targets
#define FR_BRACKET_LEN		28		// arm length, UI units
#define FR_BRACKET_THICK	3

static void Menu_FirstRun_DrawBracket (int x, int y, int dx, int dy, int r, int g, int b)
{
	// Horizontal arm, then vertical, growing inward from the corner.
	Menu_DrawFill (dx > 0 ? x : x - FR_BRACKET_LEN, y,
				   FR_BRACKET_LEN, FR_BRACKET_THICK, r, g, b, 255);

	Menu_DrawFill (x - (dx > 0 ? 0 : FR_BRACKET_THICK),
				   dy > 0 ? y : y - FR_BRACKET_LEN,
				   FR_BRACKET_THICK, FR_BRACKET_LEN, r, g, b, 255);
}

void Menu_FirstRun_Continue (void)
{
	Menu_SetSound (MENU_SND_ENTER);

	Cvar_SetValue ("scr_setup_done", 1);

	// write immediately. a console gets switched off at the plug, and if that
	// happens before anything else saves the setup runs again next boot with
	// the safe zone they just dialled in gone
	Host_WriteConfiguration ();

	Menu_Main_Set ();
}

void Menu_FirstRun_Set (void)
{
	Menu_ResetMenuButtons ();

	key_dest = key_menu;
	m_previous_state = m_start;
	m_state = m_start;
}

/*
=======================
Menu_FirstRun_Check_f

"checksetup" - show the setup screen if this console has never been set up.

A command rather than a check at the end of Host_Init because the configs run
through Cbuf, so scr_setup_done would still read its compiled default there and
the setup would reappear on every boot.
=======================
*/
void Menu_FirstRun_Check_f (void)
{
	if (scr_setup_done.value)
		return;

	Con_Printf ("no saved configuration; starting first-run display setup\n");
	Menu_FirstRun_Set ();
}

void Menu_FirstRun_Init (void)
{
	Cmd_AddCommand ("checksetup", Menu_FirstRun_Check_f);
}

void Menu_FirstRun_Draw (void)
{
	int	ui_w = (int)(vid.width  / vid.scale);
	int	ui_h = (int)(vid.height / vid.scale);

	Menu_DrawCustomBackground (true);

	Menu_DrawTitle ("DISPLAY SETUP", MENU_COLOR_WHITE);

	// drawn at the very edge of the 2D space. GL_Set2D insets the viewport and
	// leaves the ortho range alone, so that edge already IS the safe-zone
	// boundary - these need no knowledge of the inset and track it exactly
	Menu_FirstRun_DrawBracket (0,     0,     +1, +1, 255, 200, 0);
	Menu_FirstRun_DrawBracket (ui_w,  0,     -1, +1, 255, 200, 0);
	Menu_FirstRun_DrawBracket (0,     ui_h,  +1, -1, 255, 200, 0);
	Menu_FirstRun_DrawBracket (ui_w,  ui_h,  -1, -1, 255, 200, 0);

	UI_SetAlignment (UI_ANCHOR_CENTER, UI_ANCHOR_TOP);
	Menu_DrawStringCentered (0, 46, "Many televisions cut off the edge of the picture.",
							 255, 255, 255, 255);
	UI_SetAlignment (UI_ANCHOR_CENTER, UI_ANCHOR_TOP);
	Menu_DrawStringCentered (0, 58, "Adjust until all four corner markers are visible.",
							 255, 255, 255, 255);

	// Same clamp the Video menu applies: GL_Set2D refuses to inset past a
	// quarter, so the handle stops where the effect does instead of running on
	// through three quarters of a bar that does nothing.
	if (scr_safezone.value > 0.25f) {
		Cvar_SetValue ("scr_safezone", 0.25f);
	}

	Menu_DrawButton (6, 0, "SAFE ZONE", "Left and Right adjust the border.", NULL);
	Menu_DrawOptionSlider (6, 0, 0, 1, scr_safezone, "scr_safezone", false, true, 0.01f);

	Menu_DrawButton (8, 1, "CONTINUE", "Save and start playing.", Menu_FirstRun_Continue);
}

#endif // _XBOX

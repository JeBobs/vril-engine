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
#include "../nzportable_def.h"
#include "menu_defs.h"

//=============================================================================
/* VIDEO MENU */

char* fps_string;
char* particles_string;
char* retro_string;
char* dithering_string;

qboolean platform_supports_dithering;

extern cvar_t show_fps;
extern cvar_t cl_maxfps;
extern cvar_t scr_fov;
extern cvar_t v_gamma;
extern cvar_t r_runqmbparticles;
extern cvar_t r_retro;
extern cvar_t r_dithering;

// gated rather than externed unconditionally: scr_safezone lives in the xbox
// gl_draw.c and no other backend insets its 2D viewport, so an unguarded extern
// fails to link on the four platforms that build this same file
#ifdef _XBOX
extern cvar_t scr_safezone;
extern cvar_t vid_maxres;
#endif

void Menu_Video_ApplyShowFPS (void)
{
    float current_showfps = show_fps.value;

    current_showfps += 1;
    if (current_showfps > 1) {
        current_showfps = 0;
    }

    Cvar_SetValue ("show_fps", current_showfps);
}

void Menu_Video_ApplyParticles (void)
{
    float current_particles = r_runqmbparticles.value;

    current_particles += 1;
    if (current_particles > 1) {
        current_particles = 0;
    }

    Cvar_SetValue ("r_runqmbparticles", current_particles);
}

void Menu_Video_ApplyTextureFiltering (void)
{
    float current_filter = r_retro.value;

    current_filter += 1;
    if (current_filter > 1) {
        current_filter = 0;
    }

    Cvar_SetValue ("r_retro", current_filter);
}

void Menu_Video_ApplyDithering (void)
{
    float current_dithering = r_dithering.value;

    current_dithering += 1;
    if (current_dithering > 1) {
        current_dithering = 0;
    }

    Cvar_SetValue ("r_dithering", current_dithering);
}

void Menu_Configuration_ApplySettings (void)
{
	Menu_ApplySettings();
}

/*
===============
Menu_Video_Set
===============
*/
void Menu_Video_Set (void)
{
#ifdef RENDERER_SUPPORTS_DITHERING
    platform_supports_dithering = true;
#else
    platform_supports_dithering = false;
#endif

    Menu_ResetMenuButtons();

    m_previous_state = m_state;
	m_state = m_video;
}

void Menu_Video_SetStrings (void)
{
    if ((int)show_fps.value == 1) {
        fps_string = "ENABLED";
    } else {
        fps_string = "DISABLED";
    }

    if ((int)r_runqmbparticles.value == 1) {
        particles_string = "ENABLED";
    } else {
        particles_string = "DISABLED";
    }

    if ((int)r_retro.value == 1) {
        retro_string = "NEAREST";
    } else {
        retro_string = "LINEAR";
    }

    if ((int)r_dithering.value == 1) {
        dithering_string = "ENABLED";
    } else {
        dithering_string = "DISABLED";
    }
}

/*
===============
Menu_Video_Draw
===============
*/
void Menu_Video_Draw (void)
{
    int video_items = 0;

	// Background
	Menu_DrawCustomBackground (true);

	// Header
	Menu_DrawTitle ("VIDEO OPTIONS", MENU_COLOR_WHITE);
    // Map panel makes the background darker
    Menu_DrawMapPanel();
    // Set value strings
    Menu_Video_SetStrings();

    // Show FPS
    Menu_DrawButton (1, video_items++, "SHOW FPS", "Toggles display of FPS Values.", Menu_Video_ApplyShowFPS); ;
    Menu_DrawOptionButton (1, fps_string);

    // Max FPS
    Menu_DrawButton (2, video_items++, "MAX FPS", "Sets the max FPS Value.", NULL);
    Menu_DrawOptionSlider (2, video_items-1, 5, 60, cl_maxfps, "cl_maxfps", true, true, 5.0f);

    // Field of View
    Menu_DrawButton (3, video_items++, "FIELD OF VIEW", "Change Camera Field of View", NULL);
    Menu_DrawOptionSlider (3, video_items-1, 60, 160, scr_fov, "fov", false, true, 10.0f);

    // Gamma
    Menu_DrawButton (4, video_items++, "GAMMA", "Adjust game Black Level.", NULL);
    Menu_DrawOptionSlider (4, video_items-1, 0, 1, v_gamma, "gamma", false, false, 0.1f);

    // Particles 
    Menu_DrawButton (5, video_items++, "PARTICLES", "Trade Particle Effects for Performance.", Menu_Video_ApplyParticles);
    Menu_DrawOptionButton (5, particles_string);

    // Retro (texture filtering)
    Menu_DrawButton (6, video_items++, "TEXTURE FILTERING", "Choose 3D Environment Filtering Mode.", Menu_Video_ApplyTextureFiltering);
    Menu_DrawOptionButton (6, retro_string);

    // Rows past this point are conditional, so the position is counted out
    // rather than written in -- otherwise a hidden row leaves a gap, or two
    // optional rows land on top of each other.
    int order = 7;

    // Dithering
    if (platform_supports_dithering) {
        Menu_DrawButton (order, video_items++, "DITHERING", "Toggle Decrease in Color Banding", Menu_Video_ApplyDithering);
        Menu_DrawOptionButton (order, dithering_string);
        order++;
    }

#ifdef _XBOX
    // Safe zone, for TVs that overscan and crop the HUD off the edges. The
    // useful range is only about 0.00-0.10, hence the 0.01 increment and the
    // value drawn alongside - five presses covers a normal TV. Clamped at
    // GL_Set2D's own 0.25 limit so the handle has a real stop rather than three
    // quarters of a bar where the number moves and nothing happens.
    if (scr_safezone.value > 0.25f) {
        Cvar_SetValue ("scr_safezone", 0.25f);
    }

    Menu_DrawButton (order, video_items++, "SAFE ZONE", "Shrink the HUD inward to fit TVs that crop the edges.", NULL);
    Menu_DrawOptionSlider (order, video_items-1, 0, 1, scr_safezone, "scr_safezone", false, true, 0.01f);
    order++;

    // ceiling, not a demand - VID_DetectMode still checks the AV pack. 480 and
    // 720 only; 1080i boots back to the launcher. two stops 240 apart, so no
    // snapping needed.
    Menu_DrawButton (order, video_items++, "MAX RESOLUTION", "Highest video mode to use. Applies on next launch.", NULL);
    Menu_DrawOptionSlider (order, video_items-1, 480, 720, vid_maxres, "vid_maxres", false, true, 240.0f);

    // A config written while 1080 was still selectable still holds it. The
    // engine clamps on read so the console boots, but the menu would otherwise
    // keep showing a value it can no longer reach.
    if (vid_maxres.value > 720) {
        Cvar_SetValue ("vid_maxres", 720);
    }

    order++;
#endif

    Menu_DrawDivider(-2.5);
	Menu_DrawButton(-2, video_items++, "APPLY", "Save & Apply Settings.", Menu_Configuration_ApplySettings);
	Menu_DrawButton(-1, video_items, "BACK", "Return to Main Menu.", Menu_Configuration_Set);
}
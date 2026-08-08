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
// gl_vidxbox.c -- video setup for the Original Xbox (NV2A via D3D8)
// fakeglx translates GL to D3D8, so creating a context creates the D3D8 device.

#include <xtl.h>
#include "../fakeglx/fakeglx.h"
#include "../../../nzportable_def.h"
#include "../xbox_crash.h"
#include "../xbox_remote.h"

unsigned	d_8to24table[256];
unsigned char d_15to8table[65536];

int		texture_mode = GL_LINEAR;

double	gldepthmin, gldepthmax;

cvar_t	gl_ztrick = {"gl_ztrick","0"};

// "r_noalphatest 1" suppresses GL_ALPHA_TEST. Lets a textured draw
// that is being discarded for its alpha be distinguished, live, from one that
// is not sampling a texture at all.
cvar_t	r_noalphatest = {"r_noalphatest","0"};

// "r_cullmode" 1=NONE 2=CW 3=CCW, 0=the GL translation. Xbox winding
// vs GL winding depends on projection handedness, so this is settled on hardware.
cvar_t	r_cullmode = {"r_cullmode","0"};

// Defined in gl_draw.c; the frame clear below depends on it.
extern cvar_t scr_safezone;

// ceiling, not a demand - the AV pack and dashboard still have to agree.
// 480 and 720 only; 1080i wants 20 MB of surfaces out of 64 and dies after
// CreateDevice succeeds. applies next boot.
#define VID_MAXRES_CEILING	720

cvar_t	vid_maxres = {"vid_maxres", "480", true};

static float vid_gamma = 1.0;

qboolean isPermedia = true;
qboolean gl_mtexable = false;

// Resolved by VID_DetectMode() before the device is created.
static int	xbox_width  = 640;
static int	xbox_height = 480;
static int	xbox_vmode  = 0;		// 0 = 480i/p, 1 = progressive/HD
static HGLRC	xbox_context = NULL;

/*
===============
VID_ReadSavedMaxRes

Reads vid_maxres out of config.cfg by hand, before the cvar system has it.

This looks like it should be vid_maxres.value and can't be: the configs run
through Cbuf, which doesn't happen until after VID_Init has picked a mode and
created the device, so at the only moment the answer matters every archived
cvar still holds its compiled default. Same ordering that made checkbinds and
checksetup queued commands, except a video mode can't be deferred.

A missing file is a first boot, not an error, and 480 is right for one.
===============
*/
static int VID_ReadSavedMaxRes (void)
{
	FILE	*f;
	char	line[256];
	int		result = 480;

	// T: first, then the pre-T: location beside the game data
	f = fopen (va("%s/config.cfg", Sys_SaveDir()), "r");
	if (!f)
		f = fopen (va("%s/config.cfg", com_gamedir), "r");
	if (!f)
		return result;

	while (fgets(line, sizeof(line), f))
	{
		char	*p = strstr(line, "vid_maxres");

		if (!p)
			continue;

		// Cvar_WriteVariables emits: vid_maxres "720"
		p = strchr(p, '"');
		if (p)
			result = atoi(p + 1);
	}

	fclose (f);

	// clamped rather than trusted. a config written while 1080 was still on the
	// menu still asks for it, and that mode boots straight back to the launcher,
	// so without this the update that removes 1080 can't reach the consoles that
	// actually need it
	if (result >= VID_MAXRES_CEILING)
		return VID_MAXRES_CEILING;
	return 480;
}

/*
===============
VID_DetectMode

The AV pack says what cable is plugged in, the video flags are the dashboard
selections. 720p only when both agree.
===============
*/
static void VID_DetectMode (void)
{
	DWORD	flags   = XGetVideoFlags();
	DWORD	av_pack = XGetAVPack();
	int		cap     = VID_ReadSavedMaxRes();

	// Standard definition is the floor and the fallback: it is the only mode
	// every Xbox can produce down every cable.
	xbox_width  = 640;
	xbox_height = 480;
	xbox_vmode  = 0;

	// Everything above 480 needs component, which is what the HDTV AV pack is.
	// The dashboard flags are the user's own declaration of what their display
	// accepts, so a mode missing from them is not offered even if asked for.
	if (av_pack == XC_AV_PACK_HDTV)
	{
		if (cap >= 720 && (flags & XC_VIDEO_FLAGS_HDTV_720p))
		{
			xbox_width  = 1280;
			xbox_height = 720;
			xbox_vmode  = 1;
		}
		else if (flags & XC_VIDEO_FLAGS_HDTV_480p)
		{
			// 480p costs nothing over 480i and removes the interlace shimmer.
			xbox_vmode = 1;
		}
	}

	Sys_BootLog("  VID_DetectMode: cap=%d avpack=%lu flags=0x%lx -> %dx%d vmode=%d\n",
				cap, (unsigned long)av_pack, (unsigned long)flags,
				xbox_width, xbox_height, xbox_vmode);
}

/*
===============
GL_Init
===============
*/
void GL_Init (void)
{
	// D3D8 device creation is the single most likely place for a silent hang on
	// this platform, so each step is logged before it runs - the last line in
	// nzp_boot.log then names whatever did not come back.
	Sys_BootLog("  GL_Init: d3dSetMode %dx%d vmode=%d...\n",
				xbox_width, xbox_height, xbox_vmode);

	// Creates the D3D8 device behind fakeglx. Nothing GL may be called before this.
	d3dSetMode(xbox_width, xbox_height, 32, 24, xbox_vmode);

	Sys_BootLog("  GL_Init: wglCreateContext...\n");
	xbox_context = wglCreateContext();
	if (!xbox_context)
		Sys_Error("GL_Init: wglCreateContext failed (no D3D8 device)");

	Sys_BootLog("  GL_Init: wglMakeCurrent...\n");
	if (!wglMakeCurrent())
		Sys_Error("GL_Init: wglMakeCurrent failed");

	Sys_BootLog("  GL_Init: context up, setting initial state\n");

	// Screenshots are taken inside the swap, between EndScene and Present.
	d3dSetCaptureHook (RemoteControl_CaptureFrame);

	glViewport (0, 0, xbox_width, xbox_height);

	glClearDepth (1.0f);
	glClearColor ((float)(16/255),(float)(32/255),(float)(64/255),1);
	glCullFace(GL_FRONT);
	glEnable(GL_TEXTURE_2D);

	glEnable(GL_ALPHA_TEST);
	glAlphaFunc(GL_GREATER, 0.666);

	glPolygonMode (GL_FRONT_AND_BACK, GL_FILL);
	glShadeModel (GL_FLAT);

	glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
	glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);

	glBlendFunc (GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

	glTexEnvf(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);

	glClear(GL_COLOR_BUFFER_BIT);
}


void GL_BeginRendering (int *x, int *y, int *width, int *height)
{
	// Cheap enough to push every frame, and it makes the cvar live.
	d3dSetDisableAlphaTest ((int)r_noalphatest.value);
	d3dSetCullModeOverride ((int)r_cullmode.value);

	// only on change - clearing every frame hung the console on level load.
	// counted for vid.numpages so both buffers get it.
	{
		static qboolean	safezone_known = false;
		static float	last_safezone = 0.0f;
		static int		clear_frames = 0;

		if (!safezone_known)
		{
			// latch the starting value rather than compare against a sentinel,
			// so boot doesn't count as a change. those first frames are exactly
			// where the old unconditional clear hung, and there's nothing stale
			// to clean up then anyway
			safezone_known = true;
			last_safezone = scr_safezone.value;
		}
		else if (scr_safezone.value != last_safezone)
		{
			last_safezone = scr_safezone.value;
			clear_frames = (vid.numpages > 0) ? vid.numpages : 2;
		}

		if (clear_frames > 0)
		{
			clear_frames--;

			// widen the viewport first. glClear is bounded by it, and the last
			// thing the previous frame did was GL_Set2D, which leaves it inset -
			// so clearing through that scrubs everything except the margin.
			// leaving it full size is fine; R_SetupGL and GL_Set2D both set it
			glViewport (0, 0, xbox_width, xbox_height);
			glClearColor (0.0f, 0.0f, 0.0f, 1.0f);
			glClear (GL_COLOR_BUFFER_BIT);
		}
	}

	*x = *y = 0;
	*width  = xbox_width;
	*height = xbox_height;
}


void GL_EndRendering (void)
{
	// fakeglx owns BeginScene/EndScene/Present internally.
	FakeSwapBuffers();
}

void	VID_SetPalette (unsigned char *palette)
{
	byte	*pal;
	unsigned r,g,b;
	unsigned v;
	int     r1,g1,b1;
	int		k;
	unsigned short i;
	unsigned	*table;
	int dist, bestdist;

//
// 8 8 8 encoding
//
	pal = palette;
	table = d_8to24table;
	for (i=0 ; i<256 ; i++)
	{
		r = pal[0];
		g = pal[1];
		b = pal[2];
		pal += 3;

		v = (255<<24) + (r<<0) + (g<<8) + (b<<16);
		*table++ = v;
	}
	d_8to24table[255] &= 0xffffff;	// 255 is transparent

	// JACK: 3D distance calcs - k is last closest, l is the distance.
	for (i=0; i < (1<<15); i++) {
		/* Maps
		000000000000000
		000000000011111 = Red  = 0x1F
		000001111100000 = Blue = 0x03E0
		111110000000000 = Grn  = 0x7C00
		*/
		r = ((i & 0x1F) << 3)+4;
		g = ((i & 0x03E0) >> 2)+4;
		b = ((i & 0x7C00) >> 7)+4;
		pal = (unsigned char *)d_8to24table;
		for (v=0,k=0,bestdist=10000*10000; v<256; v++,pal+=4) {
			r1 = (int)r - (int)pal[0];
			g1 = (int)g - (int)pal[1];
			b1 = (int)b - (int)pal[2];
			dist = (r1*r1)+(g1*g1)+(b1*b1);
			if (dist < bestdist) {
				k=v;
				bestdist = dist;
			}
		}
		d_15to8table[i]=k;
	}
}

/*
===============
VID_ShiftPalette

Applies the "gamma" cvar. Called from V_UpdatePalette, which runs at the end of
every SCR_UpdateScreen -- menus included -- but only does real work when a
colour shift or the gamma value has actually changed.

Every GL backend in the tree inherited this as an empty stub with a commented-out
VID_SetPalette call, which is why the gamma slider appeared to do nothing on any
of them. Shifting the palette is a software-renderer technique: it re-tints
host_basepal, and a GL/D3D renderer has already uploaded its textures as RGBA, so
nothing downstream ever looks at that palette again.

The right lever on this hardware is the display gamma ramp, applied at scanout
over the whole framebuffer. fakeglx already had the plumbing for it
(d3dSetGammaRamp -> IDirect3DDevice8::SetGammaRamp); nothing had ever called it.

view.c's gammatable is exactly the 256-entry byte ramp that wants, and
V_CheckGamma has already rebuilt it by the time we get here.

Colour shifts (damage flashes, powerups, being underwater) are NOT handled here:
gl_rmain.c draws them as a blended fullscreen quad from v_blend. Feeding them
into the ramp as well would apply every tint twice.
===============
*/
void	VID_ShiftPalette (unsigned char *palette)
{
	d3dSetGammaRamp (gammatable);
}

static void Check_Gamma (unsigned char *pal)
{
	float	f, inf;
	unsigned char	palette[768];
	int		i;

	if ((i = COM_CheckParm("-gamma")) == 0)
		vid_gamma = 0.7;
	else
		vid_gamma = Q_atof(com_argv[i+1]);

	for (i=0 ; i<768 ; i++)
	{
		f = powf ( (pal[i]+1)/256.0 , vid_gamma );
		inf = f*255 + 0.5f;
		if (inf < 0)
			inf = 0;
		if (inf > 255)
			inf = 255;
		palette[i] = inf;
	}

	memcpy (pal, palette, sizeof(palette));
}

void	VID_Init (unsigned char *palette)
{
	int i;

	VID_DetectMode();

	Cvar_RegisterVariable (&gl_ztrick);
	Cvar_RegisterVariable (&r_noalphatest);
	Cvar_RegisterVariable (&r_cullmode);

	// Registered so the menu can show and change it, and so it gets archived.
	// The value that chose THIS boot's mode came from VID_ReadSavedMaxRes above,
	// because the config had not executed yet when the device was created.
	Cvar_RegisterVariable (&vid_maxres);

	vid.maxwarpwidth = xbox_width;
	vid.maxwarpheight = xbox_height;
	vid.colormap = host_colormap;
	vid.fullbright = 256 - LittleLong (*((int *)vid.colormap + 2048));

	vid.conwidth = 640;

	vid.conwidth &= 0xfff8; // make it a multiple of eight

	if (vid.conwidth < 320)
		vid.conwidth = 320;

	// pick a conheight that matches with correct aspect
	vid.conheight = vid.conwidth*3 / 4;

	if ((i = COM_CheckParm("-conheight")) != 0)
		vid.conheight = Q_atoi(com_argv[i+1]);
	if (vid.conheight < 200)
		vid.conheight = 200;

	if (vid.conheight > xbox_height)
		vid.conheight = xbox_height;
	if (vid.conwidth > xbox_width)
		vid.conwidth = xbox_width;

	vid.width = xbox_width;
	vid.height = xbox_height;

	vid.aspect = ((float)vid.height / (float)vid.width) *
				(320.0f / 240.0f);
	vid.scale = vid.height/STD_UI_HEIGHT;
	vid.numpages = 2;

	GL_Init();

	Check_Gamma(palette);
	VID_SetPalette(palette);

	Con_SafePrintf ("Video mode %dx%d initialized.\n", xbox_width, xbox_height);

	vid.recalc_refdef = 1;				// force a surface cache flush
}

void	VID_Shutdown (void)
{
	// hand the gamma ramp back before the device goes. VID_ShiftPalette drives
	// the video encoder rather than our device, and a warm reboot leaves it
	// exactly as we set it, so a title that just exits tints the whole machine
	d3dRestoreGammaRamp ();

	if (xbox_context)
	{
		wglDeleteContext();
		xbox_context = NULL;
	}
}

void	VID_Update (vrect_t *rects)
{
}

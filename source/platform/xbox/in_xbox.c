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
// in_xbox.c - for the original Xbox

#include "../../nzportable_def.h"
#include <xtl.h>

extern int bind_grab;

extern bool croshhairmoving;
extern float crosshair_opacity;

extern cvar_t in_mlook; //Heffo - mlook cvar
extern cvar_t in_anub_mode;

// stick calibration - the shared cvars come from the PSP's single nub, so the
// dual analog settings are specific to xbox and held as percentages because
// Menu_DrawOptionSlider only takes int bounds

// deadzone % - 30 seems to be standard for most Xbox titles
cvar_t	in_deadzone = {"in_deadzone", "30", true};

// dead zone for the move stick so you don't walk off a ledge
#define IN_MOVE_DEADZONE_SCALE	1.35f

// saturation % - full rotation at 90% which also seems to be standard for most Xbox titles
cvar_t	in_saturation = {"in_saturation", "90", true};

// vertical look sensitivity, same 0..10 scale as sensitivity (horizontal here).
// lower on purpose - the vertical fov is smaller, and pitch has hard stops
// where yaw wraps. replaces a fixed 0.78 multiplier that could not be tuned
cvar_t	in_sens_vertical = {"in_sens_vertical", "1", true};

// most face buttons report 0-255, so something has to decide where "pressed" begins.
// I used a threshold of 30, but there were issues with the ADS input being dropped at
// that point, so now it's a little higher
#define XBOX_ANALOG_PRESS		(XINPUT_GAMEPAD_MAX_CROSSTALK + 18)	// 48

#define XBOX_TRIGGER_RELEASE	16
#define XBOX_BUTTON_RELEASE		XINPUT_GAMEPAD_MAX_CROSSTALK		// 30

// bAnalogButtons indices 6 and 7 are the triggers; 0-5 are the matrix buttons.
#define XBOX_IS_TRIGGER(i)		((i) == XINPUT_GAMEPAD_LEFT_TRIGGER || \
								 (i) == XINPUT_GAMEPAD_RIGHT_TRIGGER)

static HANDLE	xbox_pad = NULL;
static int	xbox_pad_port = -1;

static WORD	old_buttons = 0;

// true once a pad has ever been seen, so the overlay doesn't accuse the player
// at startup while the ports are still being probed
static qboolean xbox_pad_seen = false;

// logical state, not the last raw reading - the hysteresis needs to know which
// threshold applies, and a raw value can't say
static qboolean	analog_down[8];

/*
===============
IN_OpenPad

Find the first connected gamepad. Called at init and again whenever we lose the
pad, so hot-plugging a controller mid-game recovers instead of dead-sticking.
===============
*/
static void IN_OpenPad (void)
{
	DWORD	present;
	int	i;

	present = XGetDevices(XDEVICE_TYPE_GAMEPAD);

	for (i = 0; i < XGetPortCount(); i++)
	{
		if (present & (1 << i))
		{
			xbox_pad = XInputOpen(XDEVICE_TYPE_GAMEPAD, i, XDEVICE_NO_SLOT, NULL);

			if (xbox_pad)
			{
				xbox_pad_seen = true;
				xbox_pad_port = i;
				return;
			}
		}
	}

	xbox_pad = NULL;
	xbox_pad_port = -1;
}

void Sys_DefaultConfig (void);	// sys_xbox.c

/*
===============
IN_WriteConfig_f

"writeconfig" - save bindings and archived cvars now. The engine only wrote
config.cfg from Host_Shutdown, which a console never reaches: it gets switched
off rather than quit.
===============
*/
void IN_WriteConfig_f (void)
{
	Host_WriteConfiguration ();
	Con_Printf ("config written\n");
}

/*
===============
IN_ResetBinds_f

"resetbinds" - put the pad back to the Call of Duty layout. nzp.rc execs
config.cfg after default.cfg, so stale saved binds outrank the shipped ones and
the controls come up reverted. The write is queued because Sys_DefaultConfig
queues its binds through Cbuf.
===============
*/
void IN_ResetBinds_f (void)
{
	Sys_DefaultConfig ();
	Cbuf_AddText ("writeconfig\n");

	Con_Printf ("controls reset to the Call of Duty layout\n");
}

/*
===============
IN_CheckBinds_f

"checkbinds" - apply the default layout if the configs did not supply one.
Queued by Host_Init to run after nzp.rc, so the configs have had their say
first. The layout used to live only in nzp/default.cfg, so replacing the game
data with a copy that lacked those edits left the pad unbound with no menu to
fix it from. +attack is the test: nothing stock leaves it unset.
===============
*/
void IN_CheckBinds_f (void)
{
	int		i;

	for (i = 0; i < 256; i++)
	{
		if (keybindings[i] && !Q_strncasecmp(keybindings[i], "+attack", 7))
			return;		// a usable scheme is already in place
	}

	Con_Printf ("no control scheme in the config; applying defaults\n");
	Sys_DefaultConfig ();
}

void IN_Init (void)
{
	memset(analog_down, 0, sizeof(analog_down));
	old_buttons = 0;

	IN_OpenPad();

	Cvar_RegisterVariable (&in_deadzone);
	Cvar_RegisterVariable (&in_saturation);
	Cvar_RegisterVariable (&in_sens_vertical);

	Cmd_AddCommand ("writeconfig", IN_WriteConfig_f);
	Cmd_AddCommand ("resetbinds", IN_ResetBinds_f);
	Cmd_AddCommand ("checkbinds", IN_CheckBinds_f);

	// Xbox is a true dual-analog pad: look on the right stick always.
	Cvar_SetValue ("in_anub_mode", 1);
}

void IN_Shutdown (void)
{
	if (xbox_pad)
	{
		XInputClose(xbox_pad);
		xbox_pad = NULL;
		xbox_pad_port = -1;
	}
}

/*
===============
IN_PadConnected

False while the pad is unplugged. Only meaningful once one has been seen, so a
build that never finds a controller does not sit behind the overlay forever.
===============
*/
qboolean IN_PadConnected (void)
{
	return (xbox_pad != NULL) || !xbox_pad_seen;
}

void IN_Commands (void)
{

}

/*
===============
IN_ProcessEvents

Called from Sys_SendKeyEvents once per frame. Turns the pad's digital and
analog-button state into Key_Event edges.
===============
*/
// Same order as analog_key[] below. IN_ClearStates needs it after that table
// has gone out of scope, and keeping one definition means they cannot drift.
static const int analog_key_release[8] =
{
	K_BOTTOMFACE,	// XINPUT_GAMEPAD_A
	K_RIGHTFACE,	// XINPUT_GAMEPAD_B
	K_LEFTFACE,		// XINPUT_GAMEPAD_X
	K_TOPFACE,		// XINPUT_GAMEPAD_Y
	K_ZRTRIGGER,	// XINPUT_GAMEPAD_BLACK
	K_ZLTRIGGER,	// XINPUT_GAMEPAD_WHITE
	K_LTRIGGER,		// XINPUT_GAMEPAD_LEFT_TRIGGER
	K_RTRIGGER,		// XINPUT_GAMEPAD_RIGHT_TRIGGER
};

/*
===============
IN_LogKey

Records the key edges the pad actually produces, so a "pressing X also does Y"
report can be checked against what the hardware layer emitted rather than
guessed at. Bounded, and read over RemoteControl with KEYLOG.
===============
*/
#define KEYLOG_CAP	2048

static char	keylog_buf[KEYLOG_CAP];
static int	keylog_len = 0;

const char *IN_KeyLogText (void) { return keylog_buf; }
int         IN_KeyLogSize (void) { return keylog_len; }

void IN_KeyLogReset (void)
{
	keylog_len = 0;
	keylog_buf[0] = '\0';
}

static void IN_LogKey (const char *src, int key, qboolean down)
{
	char	line[96];
	int		len;

	_snprintf (line, sizeof(line) - 1, "%s %s %s\n",
			   src, Key_KeynumToString(key), down ? "down" : "up");
	line[sizeof(line) - 1] = '\0';

	len = (int)strlen(line);

	if (keylog_len + len < KEYLOG_CAP - 1)
	{
		memcpy (keylog_buf + keylog_len, line, len);
		keylog_len += len;
		keylog_buf[keylog_len] = '\0';
	}
}

void IN_ProcessEvents (void)
{
	XINPUT_STATE	state;
	WORD		buttons;
	WORD		changed;
	int		i;

	static const struct { WORD mask; int key; } digital[] =
	{
		{ XINPUT_GAMEPAD_DPAD_UP,		K_UPARROW },
		{ XINPUT_GAMEPAD_DPAD_DOWN,		K_DOWNARROW },
		{ XINPUT_GAMEPAD_DPAD_LEFT,		K_LEFTARROW },
		{ XINPUT_GAMEPAD_DPAD_RIGHT,	K_RIGHTARROW },
		{ XINPUT_GAMEPAD_START,			K_START },
		{ XINPUT_GAMEPAD_BACK,			K_SELECT },
		{ XINPUT_GAMEPAD_LEFT_THUMB,	K_AUX1 },
		{ XINPUT_GAMEPAD_RIGHT_THUMB,	K_AUX2 },
	};

	// Analog buttons, indexed by the XINPUT_GAMEPAD_* offsets. Xbox A sits
	// where the 3DS B sits, so A is the "bottom" face button and confirms --
	// this is why the xbox build must NOT set PLATFORM_CONFIRM_FLIPPED.
	static const int analog_key[8] =
	{
		K_BOTTOMFACE,	// XINPUT_GAMEPAD_A
		K_RIGHTFACE,	// XINPUT_GAMEPAD_B
		K_LEFTFACE,		// XINPUT_GAMEPAD_X
		K_TOPFACE,		// XINPUT_GAMEPAD_Y
		K_ZRTRIGGER,	// XINPUT_GAMEPAD_BLACK
		K_ZLTRIGGER,	// XINPUT_GAMEPAD_WHITE
		K_LTRIGGER,		// XINPUT_GAMEPAD_LEFT_TRIGGER
		K_RTRIGGER,		// XINPUT_GAMEPAD_RIGHT_TRIGGER
	};

	if (!xbox_pad)
	{
		// Cheap enough to retry each frame; XGetDevices is a register read.
		IN_OpenPad();

		if (!xbox_pad)
			return;
	}

	if (XInputGetState(xbox_pad, &state) != ERROR_SUCCESS)
	{
		// Controller was yanked. Release everything so nothing sticks down.
		IN_ClearStates();
		XInputClose(xbox_pad);
		xbox_pad = NULL;
		xbox_pad_port = -1;
		return;
	}

	buttons = state.Gamepad.wButtons;
	changed = buttons ^ old_buttons;

	for (i = 0; i < (int)(sizeof(digital)/sizeof(digital[0])); i++)
	{
		if (changed & digital[i].mask)
		{
			qboolean down = (buttons & digital[i].mask) ? true : false;

			IN_LogKey ("digital", digital[i].key, down);
			Key_Event(digital[i].key, down);
		}
	}

	old_buttons = buttons;

	for (i = 0; i < 8; i++)
	{
		BYTE		value   = state.Gamepad.bAnalogButtons[i];
		int			release = XBOX_IS_TRIGGER(i) ? XBOX_TRIGGER_RELEASE
												 : XBOX_BUTTON_RELEASE;
		qboolean	now     = analog_down[i];

		// the band between the two thresholds is where a held button is left
		// alone rather than re-judged every frame
		if (!now && value > XBOX_ANALOG_PRESS)
			now = true;
		else if (now && value <= release)
			now = false;

		if (now != analog_down[i])
		{
			analog_down[i] = now;

			IN_LogKey ("analog", analog_key[i], now);
			Key_Event(analog_key[i], now);
		}
	}
}

void IN_ClearStates (void)
{
	int i;

	for (i = 0; i < 8; i++)
	{
		// release what is logically held - with hysteresis the raw value can
		// sit between the thresholds in either state
		if (analog_down[i])
		{
			// same table the press came from. K_BOTTOMFACE + i released the
			// WRONG key: keys.c orders them BOTTOM, LEFT, TOP, RIGHT while
			// XINPUT is A, B, X, Y
			Key_Event(analog_key_release[i], false);
		}

		analog_down[i] = false;
	}

	old_buttons = 0;
}

/*
===============
IN_CalcInput

Takes a stick axis already normalised to [-1, 1], applies the dead zone and
response curve, and scales by speed. Same shape as the 3DS/Vita version, but
those take raw counts -- the Xbox pad reports a SHORT, so normalisation happens
at the call site.
===============
*/
float IN_CalcInput(float value, float speed, float tolerance, float acceleration) {

	float abs_value;

	if (value == 0.0f) {
		return 0.0f;
	}

	abs_value = fabsf(value);

	if (abs_value < tolerance) {
		return 0.0f;
	}

	abs_value -= tolerance;
	abs_value /= (1.0f - tolerance);
	abs_value = powf(abs_value, acceleration);
	abs_value *= speed;

	if (value < 0.0f) {
		value = -abs_value;
	} else {
		value = abs_value;
	}
	return value;
}

/*
===============================================================================

	ANALOG STICKS

	A thumbstick is a two-axis device and has to be treated as one. Processing
	the axes independently -- which is what the per-axis IN_CalcInput above
	does -- produces three distinct problems, all of which are felt rather than
	seen:

	  * The dead zone becomes a SQUARE. Straight pushes clear it at 0.25 of
	    travel but a diagonal needs 0.35, so the stick feels sticky and snaps
	    to the axes near centre.

	  * Diagonals run fast. Each axis is normalised on its own, so a corner
	    push yields (1,1): a magnitude of 1.41, i.e. 41% more speed diagonally
	    than straight ahead.

	  * The response curve distorts DIRECTION. powf() applied per axis scales
	    the two components by different factors unless they happen to be equal,
	    so the character does not travel where the stick points.

	Handling the stick radially fixes all three: take the magnitude, dead-zone
	and curve THAT, and project the result back along the original direction.
	Direction is then never altered, only how far along it you are.

===============================================================================
*/
typedef struct
{
	float	x;
	float	y;
} stickvec_t;

// IN_LOOK_DEADZONE_SCALE and IN_PITCH_SCALE used to live here. both were the
// code guessing at values it had no way to ask about; in_deadzone and
// in_sens_vertical are those decisions handed over, so the constants are gone
// rather than stacking on top of the settings that replaced them

// longest frame that may go into one look step - a hitch would otherwise be
// applied as a single huge turn
#define IN_MAX_LOOK_STEP		0.05f

// fixed response curve, NOT the acceleration cvar. gentle near centre for fine
// aim, full speed at the edge. movement stays closer to linear
#define IN_LOOK_CURVE			1.45f
#define IN_MOVE_CURVE			1.15f

// look acceleration. the acceleration cvar used to be a raw powf() exponent,
// which is why it felt like it did nothing: powf(1, n) == 1, so at full
// deflection - where turn speed is actually judged - it changed nothing.
// what a player means by it is a function of time, not deflection, so it needs
// state. the cvar (0..1) scales how much extra rate is reached
#define IN_ACCEL_MAX			2.25f	// multiplier at full ramp, cvar 1.0
#define IN_ACCEL_RAMP_TIME		0.55f	// seconds of held stick to get there
#define IN_ACCEL_ENGAGE			0.72f	// deflection that counts as "held over"
#define IN_ACCEL_DECAY			4.0f	// how fast it falls back, per second

// ramp progress, 0..1. persists across frames - that's the point
static float look_accel = 0.0f;

// turn rate endpoints, degrees per second at full deflection. the old code did
// (sensitivity + 8) * 30, so the slider only spanned 240 to 540: the +8 was a
// floor, and 0 felt no gentler than the middle. top is unchanged, bottom drops
// to something genuinely slow
#define IN_LOOK_RATE_MIN	100.0f
#define IN_LOOK_RATE_MAX	540.0f
#define IN_SENS_SLIDER_MAX	10.0f

static float IN_LookRate (float sens)
{
	if (sens < 0.0f)
		sens = 0.0f;

	// not clamped to the slider, so a config with a larger value keeps scaling
	return IN_LOOK_RATE_MIN
		 + (sens / IN_SENS_SLIDER_MAX) * (IN_LOOK_RATE_MAX - IN_LOOK_RATE_MIN);
}

/*
===============
IN_ReadStick

Raw pair -> dead-zoned, curved, direction-preserving vector of magnitude 0..1.
deadzone and saturation are the inner and outer edges of the useful travel, as
fractions of full deflection; curve is the response exponent.

The dead zone is radial, not per-axis -- a per-axis one leaves a cross-shaped
hole around centre, which is what makes a stick snap to the compass points.
===============
*/
static stickvec_t IN_ReadStick (SHORT rawX, SHORT rawY, float deadzone, float saturation, float curve)
{
	stickvec_t	out;
	float		x, y, mag, dirx, diry, t;

	out.x = 0.0f;
	out.y = 0.0f;

	// Negative extreme is -32768, positive is 32767; dividing both by 32767
	// keeps the axes symmetric at the cost of clamping one LSB of travel.
	x = (float)rawX / 32767.0f;
	y = (float)rawY / 32767.0f;

	mag = sqrtf(x * x + y * y);

	// Below the hardware's own crosstalk floor there is no signal, only noise.
	if (mag < (float)XINPUT_GAMEPAD_MAX_CROSSTALK / 32767.0f)
		return out;

	dirx = x / mag;
	diry = y / mag;

	// The gate is square, so a corner reads ~1.41. Clamp before the dead zone
	// so full deflection means the same in every direction.
	if (mag > 1.0f)
		mag = 1.0f;

	// a hand-edited config can put saturation at or below the dead zone, which
	// would divide by zero below and leave the stick reading as pinned
	if (saturation <= deadzone)
		saturation = deadzone + 0.01f;

	if (mag <= deadzone)
		return out;

	// rescale to a full 0..1 so it starts from zero at the dead zone edge and
	// reaches full at saturation rather than only in the corners
	t = (mag - deadzone) / (saturation - deadzone);

	if (t > 1.0f)
		t = 1.0f;

	if (curve != 1.0f)
		t = powf(t, curve);

	out.x = dirx * t;
	out.y = diry * t;

	return out;
}

extern cvar_t scr_fov;
extern int original_fov, final_fov;

void IN_Move (usercmd_t *cmd)
{
	float	left_x, left_y;
	float	speed, speed_y;
	float	deadZone, saturation;
	float	moveCurve, lookCurve;
	float	look_x, look_y;
	float	move_x, move_y;
	float	frametime;
	bool	invertPitch;
	float	pitchScale;
	stickvec_t	move, look;
	XINPUT_STATE state;

	if (!xbox_pad)
		return;

	if (XInputGetState(xbox_pad, &state) != ERROR_SUCCESS)
		return;

	V_StopPitchDrift();

	lookCurve = IN_LOOK_CURVE;
	moveCurve = IN_MOVE_CURVE;

	// Both cvars are percentages; the maths wants fractions. Clamped here rather
	// than trusted, since a config file can hold anything.
	deadZone   = in_deadzone.value   * 0.01f;
	saturation = in_saturation.value * 0.01f;

	if (deadZone < 0.0f)   deadZone = 0.0f;
	if (deadZone > 0.9f)   deadZone = 0.9f;
	if (saturation > 1.0f) saturation = 1.0f;

	// The movement stick takes a wider dead zone than the look stick. Both are
	// driven from the one setting the player controls; see
	// IN_MOVE_DEADZONE_SCALE for why movement wants the extra margin.
	{
		float	moveDeadZone = deadZone * IN_MOVE_DEADZONE_SCALE;

		// Must still leave usable travel if someone sets the dead zone near the
		// top of its range. Without this, a high in_deadzone scaled up could
		// meet the saturation point and the stick would stop responding.
		if (moveDeadZone > saturation - 0.05f)
			moveDeadZone = saturation - 0.05f;

		move = IN_ReadStick(state.Gamepad.sThumbLX, state.Gamepad.sThumbLY,
							moveDeadZone, saturation, moveCurve);
	}

	look = IN_ReadStick(state.Gamepad.sThumbRX, state.Gamepad.sThumbRY,
						deadZone, saturation, lookCurve);

	left_x  = move.x;
	left_y  = move.y;

	// degrees per second at full deflection, so the ADS and aim assist factors
	// below read as fractions of turn speed. horizontal and vertical are
	// independent; they used to share a rate with a fixed pitch multiplier.
	speed   = IN_LookRate(sensitivity.value);
	speed_y = IN_LookRate(in_sens_vertical.value);

	// Everything that scales turn speed has to scale BOTH axes, so it is
	// gathered into one multiplier rather than applied twice and left to drift
	// apart the next time one of them is edited.
	{
		float	modifier = 1.0f;

		// cut look speed in half when facing enemy, unless mag is empty
		if ((in_aimassist.value) && (sv_player->v.facingenemy == 1) && cl.stats[STAT_CURRENTMAG] > 0) {
			modifier *= 0.5f;
		}
		// additionally, slice look speed when ADS/scopes
		if (cl.stats[STAT_ZOOM] == 1)
			modifier *= 0.5f;
		else if (cl.stats[STAT_ZOOM] == 2)
			modifier *= 0.25f;

		// ramp while the stick is held over, bleed off when it recentres, so a
		// held turn keeps speeding up while small corrections are untouched
		{
			float	mag = sqrtf(look.x * look.x + look.y * look.y);
			float	amount = in_acceleration.value;
			float	dt = (float)host_frametime;

			if (amount < 0.0f) amount = 0.0f;
			if (amount > 1.0f) amount = 1.0f;

			if (dt > IN_MAX_LOOK_STEP)
				dt = IN_MAX_LOOK_STEP;

			if (mag >= IN_ACCEL_ENGAGE && amount > 0.0f)
				look_accel += dt / IN_ACCEL_RAMP_TIME;
			else
				look_accel -= dt * IN_ACCEL_DECAY;

			if (look_accel < 0.0f) look_accel = 0.0f;
			if (look_accel > 1.0f) look_accel = 1.0f;

			modifier *= 1.0f + (IN_ACCEL_MAX - 1.0f) * amount * look_accel;
		}

		speed   *= modifier;
		speed_y *= modifier;
	}

	// Dual analog: right stick looks, left stick moves. The stick vector is
	// already dead-zoned and curved, so this is purely a rate.
	look_x = look.x * speed;
	look_y = look.y * speed_y;

	// degrees per second, so integrate over the frame. clamp the frame time
	// first or a hitch gets applied as one enormous turn
	frametime = (float)host_frametime;

	if (frametime > IN_MAX_LOOK_STEP)
		frametime = IN_MAX_LOOK_STEP;

	cl.viewangles[YAW] -= look_x * frametime;

	// Set the pitch. The rate is already vertical-specific - speed_y came from
	// in_sens_vertical above - so all that is left here is the invert flag.
	invertPitch = m_pitch.value > 0;
	pitchScale = invertPitch ? 1.0f : -1.0f;

	cl.viewangles[PITCH] += pitchScale * look_y * frametime;

	// Don't look too far up or down.
	if (cl.viewangles[PITCH] > 80.0f)
		cl.viewangles[PITCH] = 80.0f;
	if (cl.viewangles[PITCH] < -70.0f)
		cl.viewangles[PITCH] = -70.0f;

	cl_backspeed = cl_forwardspeed = cl_sidespeed = sv_player->v.maxspeed;
	cl_sidespeed *= 0.8f;
	cl_backspeed *= 0.7f;

	// Movement keeps the vector's direction; only the per-direction speed caps
	// differ, so scale the already-normalised components rather than
	// re-deriving them per axis.
	move_x = move.x * cl_sidespeed;
	move_y = move.y * ((move.y > 0) ? cl_forwardspeed : cl_backspeed);

	// cypress -- explicitly setting instead of adding so we always prioritize
	// analog movement over standard bindings if both are at play
	if (move_x != 0 || move_y != 0) {
		cmd->sidemove = move_x;
		cmd->forwardmove = move_y;
	}

	// crosshair stuff
	if (fabsf(left_x) < 0.15f && fabsf(left_y) < 0.15f) {
		croshhairmoving = false;

		crosshair_opacity += 22;

		if (crosshair_opacity >= 255)
			crosshair_opacity = 255;
	} else {
		croshhairmoving = true;
		crosshair_opacity -= 8;
		if (crosshair_opacity <= 128)
			crosshair_opacity = 128;
	}
}

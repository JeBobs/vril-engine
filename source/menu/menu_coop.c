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
/* COOPERATIVE MENU */

// Very little of the multiplayer logic is new - the join screen drives
// NET_Slist_f and renders hostcache[], and hosting is three console commands in
// the right order. See Menu_LoadMap in menu_helper.c.

// 4 needs no restart: it is what svs.maxclientslimit already floors at, and
// what SPAWN_PLR_1..4 provides
#define COOP_MIN_PLAYERS	2
#define COOP_MAX_PLAYERS	4

int			coop_maxplayers = COOP_MAX_PLAYERS;

// Direct-connect address
static int	coop_ip[4] = { 192, 168, 1, 2 };
static int	coop_ip_field = 0;

// Set while the direct-connect address is being edited; Menu_KeyInput checks
// this before its normal cursor handling, the same way it defers to in_bind.
qboolean	menu_coop_editing_ip = false;

// Buttons keep the pointer they are handed, so the strings behind the server
// list have to outlive the frame that built them.
static char	coop_server_name[HOSTCACHESIZE][32];
static char	coop_server_desc[HOSTCACHESIZE][80];
static char	coop_players_string[8];
static char	coop_address_string[32];

static char	*coop_status_line;

// the search is asynchronous, so hostCacheCount grows after the buttons have
// already been bound. without a rebuild the rows keep the callbacks REFRESH and
// BACK were given while the list was empty, and picking a server runs one of
// those instead
static int	coop_built_rows = -1;

/*
=======================
Menu_Coop_Available

Coop needs a LAN driver registered. net_numlandrivers is 0 on the loopback-only
platforms (NSPIRE, and Xbox before net_xbox.c replaced net_none.c), so gating on
it enables the feature exactly where transport exists rather than naming
platforms one by one.
=======================
*/
qboolean Menu_Coop_Available (void)
{
	return (net_numlandrivers > 0);
}

//=============================================================================
/* CREATE GAME */

void Menu_Coop_ApplyPlayers (void)
{
	coop_maxplayers++;

	if (coop_maxplayers > COOP_MAX_PLAYERS)
		coop_maxplayers = COOP_MIN_PLAYERS;
}

void Menu_Coop_CreateGame (void)
{
	// From here the existing solo flow is reused wholesale: map select, then
	// the pre-game lobby, then Menu_LoadMap - which reads menu_is_solo to
	// decide whether to bring maxplayers/coop up before loading.
	menu_is_solo = false;
	Menu_StockMaps_Set();
}

void Menu_Coop_SetBack (void)
{
	menu_is_solo = true;
	Menu_Main_Set();
}

void Menu_Coop_Set (void)
{
	Menu_ResetMenuButtons();

	menu_coop_editing_ip = false;

	key_dest = key_menu;
	m_previous_state = m_main;
	m_state = m_net;
}

void Menu_Coop_Draw (void)
{
	// Background
	Menu_DrawCustomBackground (true);
	// Title
	Menu_DrawTitle ("COOPERATIVE", MENU_COLOR_WHITE);
	// Map panel makes the background darker
	Menu_DrawMapPanel ();

	sprintf (coop_players_string, "%i", coop_maxplayers);

	Menu_DrawButton (1, 0, "CREATE GAME", "Host a Game on your Network.", Menu_Coop_CreateGame);

	Menu_DrawButton (2, 1, "PLAYERS", "How many Players may join your Game.", Menu_Coop_ApplyPlayers);
	Menu_DrawOptionButton (2, coop_players_string);

	Menu_DrawDivider (3);

	// Row 3, not the 3.25 used elsewhere in the menu: Menu_DrawButton takes an
	// int, so the fraction was always discarded. Menu_DrawDivider is the one
	// that is really float, and it already offsets itself half a character up.
	Menu_DrawButton (3, 2, "JOIN GAME", "Find a Game on your Network.", Menu_Coop_Join_Set);

	Menu_DrawButton (-1, 3, "BACK", "Return to Main Menu.", Menu_Coop_SetBack);
}

//=============================================================================
/* JOIN GAME */

/*
=======================
Menu_Coop_Refresh

NET_Slist_f broadcasts a CCREQ_SERVER_INFO and collects the replies over the
next few seconds into hostcache[]. It is asynchronous -- slistInProgress stays
true until the poll procedure times out -- so the draw function just reports
progress rather than blocking here.
=======================
*/
void Menu_Coop_Refresh (void)
{
	if (slistInProgress)
		return;

	Menu_ResetMenuButtons();
	NET_Slist_f ();
}

/*
=======================
Menu_Coop_JoinSelected

The button table has no per-button userdata, so the row is identified by the
cursor -- which is the same value that was passed as button_index when the row
was drawn.
=======================
*/
void Menu_Coop_JoinSelected (void)
{
	int	index = current_menu.cursor;

	if (index < 0 || index >= hostCacheCount)
		return;

	Menu_Coop_Connect (hostcache[index].cname);
}

void Menu_Coop_Connect (char *address)
{
	char	connect_command[80];

	if (!address || !address[0])
		return;

	menu_coop_editing_ip = false;

	// Joining a game means we are not the server, so nothing here touches
	// maxplayers or coop - the host already decided both, and SV_SpawnServer
	// sends them along in the serverinfo.
	key_dest = key_game;
	if (sv.active)
		Cbuf_AddText ("disconnect\n");

	Cbuf_AddText ("cd stop\n");

	snprintf (connect_command, sizeof(connect_command), "connect %s\n", address);
	Cbuf_AddText (connect_command);

	loadingScreen = 1;
}

void Menu_Coop_DirectConnect (void)
{
	// Hand control to the octet spinner rather than connecting immediately;
	// Menu_Coop_IPKey commits with CONFIRM and cancels with BACK.
	menu_coop_editing_ip = true;
	coop_ip_field = 0;
}

void Menu_Coop_Join_SetBack (void)
{
	Menu_Coop_Set();
}

void Menu_Coop_Join_Set (void)
{
	Menu_ResetMenuButtons();

	menu_coop_editing_ip = false;
	coop_built_rows = -1;

	key_dest = key_menu;
	m_previous_state = m_net;
	m_state = m_slist;

	// Look for hosts as soon as the screen opens; waiting for the user to press
	// REFRESH on an empty list is a worse first impression than a short wait.
	if (Menu_Coop_Available())
		Menu_Coop_Refresh();
}

/*
=======================
Menu_Coop_IPKey

Direct-connect editor. Left/right pick an octet, up/down change it, CONFIRM
connects and BACK returns to the list. Called from Menu_KeyInput before it does
anything else, so the normal cursor keys do not fight the spinner.
=======================
*/
void Menu_Coop_IPKey (int key)
{
	if (key == K_LEFTARROW) {
		Menu_SetSound (MENU_SND_NAVIGATE);
		if (--coop_ip_field < 0)
			coop_ip_field = 3;
		return;
	}

	if (key == K_RIGHTARROW) {
		Menu_SetSound (MENU_SND_NAVIGATE);
		if (++coop_ip_field > 3)
			coop_ip_field = 0;
		return;
	}

	if (key == K_UPARROW) {
		Menu_SetSound (MENU_SND_NAVIGATE);
		if (++coop_ip[coop_ip_field] > 255)
			coop_ip[coop_ip_field] = 0;
		return;
	}

	if (key == K_DOWNARROW) {
		Menu_SetSound (MENU_SND_NAVIGATE);
		if (--coop_ip[coop_ip_field] < 0)
			coop_ip[coop_ip_field] = 255;
		return;
	}

	if (key == MENU_KEY_CONFIRM) {
		sprintf (coop_address_string, "%i.%i.%i.%i",
				 coop_ip[0], coop_ip[1], coop_ip[2], coop_ip[3]);
		Menu_SetSound (MENU_SND_ENTER);
		Menu_Coop_Connect (coop_address_string);
		return;
	}

	if (key == MENU_KEY_BACK) {
		menu_coop_editing_ip = false;
		Menu_ResetMenuButtons();
		return;
	}
}

static void Menu_Coop_DrawIPEditor (void)
{
	int		i;
	int		x_pos;
	int		y_pos;
	char	octet[8];

	UI_SetAlignment (UI_ANCHOR_CENTER, UI_ANCHOR_TOP);
	Menu_DrawStringCentered (0, 60, "ENTER HOST ADDRESS", 255, 255, 255, 255);

	// Four octets laid out from the centre, the selected one in red.
	x_pos = -(_CHAR_WIDTH * 8);
	y_pos = 80;

	for (i = 0; i < 4; i++) {
		sprintf (octet, "%i", coop_ip[i]);

		UI_SetAlignment (UI_ANCHOR_CENTER, UI_ANCHOR_TOP);
		if (i == coop_ip_field)
			Menu_DrawStringCentered (x_pos, y_pos, octet, 255, 0, 0, 255);
		else
			Menu_DrawStringCentered (x_pos, y_pos, octet, 255, 255, 255, 255);

		if (i < 3) {
			UI_SetAlignment (UI_ANCHOR_CENTER, UI_ANCHOR_TOP);
			Menu_DrawStringCentered (x_pos + (_CHAR_WIDTH * 3), y_pos, ".", 255, 255, 255, 255);
		}

		x_pos += (_CHAR_WIDTH * 6);
	}

	UI_SetAlignment (UI_ANCHOR_CENTER, UI_ANCHOR_BOTTOM);
	Menu_DrawStringCentered (0, big_bar_height - _CHAR_HEIGHT,
							 "Up/Down changes a number, Left/Right moves between them.",
							 255, 255, 255, 255);
}

void Menu_Coop_Join_Draw (void)
{
	int		i;
	int		button_index;
	int		row;

	// Background
	Menu_DrawCustomBackground (true);
	// Title
	Menu_DrawTitle ("JOIN GAME", MENU_COLOR_WHITE);
	// Map panel makes the background darker
	Menu_DrawMapPanel ();

	if (menu_coop_editing_ip) {
		Menu_Coop_DrawIPEditor();
		return;
	}

	if (!Menu_Coop_Available()) {
		coop_status_line = "Networking is not available on this system.";
	} else if (slistInProgress) {
		coop_status_line = "Searching the Network..";
	} else if (hostCacheCount == 0) {
		coop_status_line = "No Games found. Make sure the Host is on the same Network.";
	} else {
		coop_status_line = NULL;
	}

	if (coop_status_line) {
		UI_SetAlignment (UI_ANCHOR_CENTER, UI_ANCHOR_TOP);
		Menu_DrawStringCentered (0, 70, coop_status_line, 255, 255, 255, 255);
	}

	// Hosts answer the broadcast one at a time, so the row count changes under
	// us. Rebind the whole table whenever it moves, or the rows keep whatever
	// callbacks the buttons below them were built with.
	if (coop_built_rows != hostCacheCount) {
		Menu_ResetMenuButtons();
		coop_built_rows = hostCacheCount;
	}

	// one row per responding host. HOSTCACHESIZE is 8 and MAX_MENU_BUTTONS 11,
	// so a full list plus REFRESH, DIRECT CONNECT and BACK still fits. rows are
	// ints here; the fractional offsets elsewhere in the menu only ever mattered
	// to Menu_DrawDivider, which really is float
	button_index = 0;
	row = 1;

	for (i = 0; i < hostCacheCount && i < HOSTCACHESIZE; i++) {
		// The hostcache fields are fixed-size char arrays filled by Q_strcpy
		// and are not guaranteed to be terminated when the source exactly
		// fills them, so every one is read with an explicit precision.
		snprintf (coop_server_name[i], sizeof(coop_server_name[i]), "%.15s", hostcache[i].name);

		if (hostcache[i].maxusers)
			snprintf (coop_server_desc[i], sizeof(coop_server_desc[i]), "%.15s  -  %i/%i Players  -  %.31s",
					  hostcache[i].map, hostcache[i].users, hostcache[i].maxusers, hostcache[i].cname);
		else
			snprintf (coop_server_desc[i], sizeof(coop_server_desc[i]), "%.15s  -  %.31s",
					  hostcache[i].map, hostcache[i].cname);

		Menu_DrawButton (row, button_index, coop_server_name[i], coop_server_desc[i], Menu_Coop_JoinSelected);

		button_index++;
		row++;
	}

	if (hostCacheCount > 0)
		Menu_DrawDivider ((float)row);

	Menu_DrawButton (row, button_index++, "REFRESH", "Search the Network again.", Menu_Coop_Refresh);
	row++;

	Menu_DrawButton (row, button_index++, "DIRECT CONNECT", "Type the Host's address yourself.", Menu_Coop_DirectConnect);

	Menu_DrawButton (-1, button_index, "BACK", "Return to Cooperative Menu.", Menu_Coop_Join_SetBack);
}

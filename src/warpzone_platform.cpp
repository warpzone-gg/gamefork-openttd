/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/**
 * @file warpzone_platform.cpp Warpzone build: the platforms besides the desktop.
 *
 * Steam Deck (detected by Steam's SteamDeck=1 or the board name) and
 * PortMaster handhelds (WARPZONE_HANDHELD=1 from the port's launch script):
 * fullscreen, a GUI scale for the small screen and OpenTTD's on-screen
 * keyboard on a single click, so names can be typed with the controller.
 * Handhelds without sticks (WARPZONE_DPAD_CURSOR=1) move the cursor with the
 * d-pad.
 *
 * Android: fullscreen, the map follows a dragged finger, a long press is a
 * right click and two fingers pinch to zoom; the back button is Esc.
 */

#include "stdafx.h"
#include "warpzone_platform.h"
#include "debug.h"
#include "gfx_func.h"
#include "settings_type.h"
#include "zoom_func.h"
#include "viewport_func.h"
#include "window_func.h"
#include "window_gui.h"

#include <chrono>
#include <fstream>

#ifdef WITH_SDL2
#	include <SDL.h>
#endif

#include "safeguards.h"

extern int _gui_scale_cfg;

static std::string ReadLine(const char *path)
{
	std::ifstream in(path);
	std::string line;
	std::getline(in, line);
	return line;
}

WarpzonePlatformKind WarpzonePlatform()
{
#ifdef __ANDROID__
	return WarpzonePlatformKind::Android;
#else
	static int kind = -1;
	if (kind < 0) {
		const char *handheld = std::getenv("WARPZONE_HANDHELD");
		const char *deck = std::getenv("SteamDeck");
		std::string board = ReadLine("/sys/devices/virtual/dmi/id/board_name");
		std::string vendor = ReadLine("/sys/devices/virtual/dmi/id/board_vendor");
		if (handheld != nullptr && std::string_view(handheld) == "1") {
			kind = static_cast<int>(WarpzonePlatformKind::Handheld);
		} else if ((deck != nullptr && std::string_view(deck) == "1") || (vendor == "Valve" && (board == "Jupiter" || board == "Galileo"))) {
			kind = static_cast<int>(WarpzonePlatformKind::Deck);
		} else {
			kind = static_cast<int>(WarpzonePlatformKind::Desktop);
		}
	}
	return static_cast<WarpzonePlatformKind>(kind);
#endif
}

static bool _platform_first_run = false;

void WarpzoneReapplyPlatformDefaults()
{
	int scale = _gui_scale_cfg;
	WarpzoneApplyPlatformDefaults(_platform_first_run);
	/* The screen is up already: a new GUI scale needs the windows laid out again. */
	if (scale != _gui_scale_cfg && AdjustGUIZoom(false)) ReInitAllWindows(true);
}

void WarpzoneApplyPlatformDefaults(bool first_run)
{
	_platform_first_run = first_run;
	WarpzonePlatformKind kind = WarpzonePlatform();
	if (kind == WarpzonePlatformKind::Desktop) return;
	Debug(misc, 1, "[warpzone] platform {}{}", static_cast<int>(kind), first_run ? ", first start: its defaults" : "");
	/* Always fullscreen: there is no desktop to go back to. */
	_fullscreen = true;
	if (!first_run) return;
	_settings_client.gui.osk_activation = 2; // single click: the on-screen keyboard for pads and touch
	switch (kind) {
		case WarpzonePlatformKind::Deck:
			_gui_scale_cfg = 150; // 1280x800 on 7 inches
			break;
		case WarpzonePlatformKind::Android:
			_settings_client.gui.scroll_mode = VSM_MAP_LMB; // the map follows the finger
			_settings_client.gui.hover_delay_ms = 0;
			break;
		default:
			break;
	}
}

bool WarpzoneDpadCursor()
{
	static int on = -1;
	if (on < 0) {
		const char *v = std::getenv("WARPZONE_DPAD_CURSOR");
		on = v != nullptr && std::string_view(v) == "1" ? 1 : 0;
	}
	return on == 1;
}

/* ---- touch (Android) ------------------------------------------------------ */

#if defined(WITH_SDL2) && defined(__ANDROID__)
static int _fingers = 0;
static bool _press_armed = false; ///< One finger down and still: a long press becomes a right click.
static bool _pinching = false;
static float _press_x = 0, _press_y = 0, _pinch_acc = 0;
static std::chrono::steady_clock::time_point _press_start;

bool WarpzoneTouchEvent(const void *sdl_event)
{
	const SDL_Event &ev = *static_cast<const SDL_Event *>(sdl_event);
	switch (ev.type) {
		case SDL_FINGERDOWN:
			_fingers++;
			if (_fingers == 1) {
				_press_armed = true;
				_press_start = std::chrono::steady_clock::now();
				_press_x = ev.tfinger.x * _screen.width;
				_press_y = ev.tfinger.y * _screen.height;
			} else {
				/* A second finger: pinch, no more dragging with the first. */
				_press_armed = false;
				_pinching = true;
				_pinch_acc = 0;
				_left_button_down = false;
				_left_button_clicked = false;
			}
			return false;

		case SDL_FINGERUP:
			_fingers = std::max(0, _fingers - 1);
			_press_armed = false;
			if (_fingers == 0) _pinching = false;
			return false;

		case SDL_FINGERMOTION:
			if (_press_armed && std::hypot(ev.tfinger.x * _screen.width - _press_x, ev.tfinger.y * _screen.height - _press_y) > ScaleGUITrad(8)) _press_armed = false;
			return false;

		case SDL_MULTIGESTURE: {
			if (ev.mgesture.numFingers < 2) return true;
			_pinch_acc += ev.mgesture.dDist;
			if (std::abs(_pinch_acc) < 0.04f) return true;
			int x = static_cast<int>(ev.mgesture.x * _screen.width);
			int y = static_cast<int>(ev.mgesture.y * _screen.height);
			_cursor.UpdateCursorPosition(x, y);
			Window *w = FindWindowFromPt(x, y);
			if (w != nullptr && w->viewport != nullptr) ZoomInOrOutToCursorWindow(_pinch_acc > 0, w);
			_pinch_acc = 0;
			return true;
		}

		case SDL_MOUSEMOTION:
			return _pinching && ev.motion.which == SDL_TOUCH_MOUSEID;

		case SDL_MOUSEBUTTONDOWN:
		case SDL_MOUSEBUTTONUP:
			return _pinching && ev.button.which == SDL_TOUCH_MOUSEID;

		default:
			return false;
	}
}

void WarpzoneTouchTick()
{
	if (!_press_armed || std::chrono::steady_clock::now() - _press_start < std::chrono::milliseconds(550)) return;
	_press_armed = false;
	_left_button_down = false;
	_left_button_clicked = false;
	_right_button_down = true;
	_right_button_clicked = true;
	HandleMouseEvents();
	_right_button_down = false;
}
#else
bool WarpzoneTouchEvent(const void *) { return false; }
void WarpzoneTouchTick() {}
#endif

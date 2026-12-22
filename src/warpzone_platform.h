/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/** @file warpzone_platform.h Warpzone build: Steam Deck, PortMaster handhelds and Android (touch). */

#ifndef WARPZONE_PLATFORM_H
#define WARPZONE_PLATFORM_H

/** Where the game runs. */
enum class WarpzonePlatformKind : uint8_t {
	Desktop,
	Deck, ///< Steam Deck (the Linux build).
	Handheld, ///< A PortMaster handheld (aarch64 Linux).
	Android,
};

WarpzonePlatformKind WarpzonePlatform();
void WarpzoneApplyPlatformDefaults(bool first_run);
void WarpzoneReapplyPlatformDefaults();
bool WarpzoneDpadCursor();

/* Touch on Android (video/sdl2_v.cpp): the event as an SDL_Event. */
bool WarpzoneTouchEvent(const void *sdl_event);
void WarpzoneTouchTick();

#endif /* WARPZONE_PLATFORM_H */

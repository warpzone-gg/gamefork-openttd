/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/** @file warpzone_warp.h Warpzone build: warp mode, the warp menu and switching games. */

#ifndef WARPZONE_WARP_H
#define WARPZONE_WARP_H

/** Warp mode: straight into the game, START/Esc opens the warp menu. */
extern bool _warpzone_warp_mode;

#ifdef WITH_WARPZONE_KIT
void WarpzoneWarpParseLaunch(int argc, const char *const *argv);
bool WarpzoneWarpPrepareStart();
void WarpzoneWarpFromMenu();
void WarpzoneWarpGameStarted();
void WarpzoneShowWarpMenu(const char *tab);
bool WarpzoneWarpMenuOpen();
/** A controller's button presses (warpzone_pad.cpp PadButton bits) while the menu is open; \a held for repeats. */
void WarpzoneWarpMenuPad(int pad, uint32_t pressed, uint32_t held, float lx, float ly, float dt);
void WarpzoneWarpDevicesChanged();
#else
inline bool WarpzoneWarpPrepareStart() { return false; }
inline void WarpzoneWarpGameStarted() {}
inline bool WarpzoneWarpMenuOpen() { return false; }
#endif

#endif /* WARPZONE_WARP_H */

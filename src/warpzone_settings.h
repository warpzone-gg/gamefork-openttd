/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/** @file warpzone_settings.h Warpzone build: the launcher's common settings (display, resolution, volumes). */

#ifndef WARPZONE_SETTINGS_H
#define WARPZONE_SETTINGS_H

/** Fullscreen means a borderless window at the desktop resolution (the launcher's "Borderless"). */
extern bool _warpzone_borderless;
/** Exclusive fullscreen at the desktop resolution, for the first window only (the launcher's "Fullscreen" + "Desktop"). */
extern bool _warpzone_desktop_resolution;

void WarpzoneApplyCommonSettings();
void WarpzoneApplyCommonVolumes();

#endif /* WARPZONE_SETTINGS_H */

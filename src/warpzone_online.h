/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/** @file warpzone_online.h Warpzone build: mods from the Warpzone mod repository, online play over Warpzone rooms. */

#ifndef WARPZONE_ONLINE_H
#define WARPZONE_ONLINE_H

#ifdef WITH_WARPZONE_KIT
#include <string>

struct wz_event;
struct wz_client;

/* warpzone_mods.cpp: the active Warpzone mod set, mirrored into content_download/<type>/warpzone/. */
void WarpzoneModsMirror();
void WarpzoneModsRescan();
void WarpzoneModsApplySynced();
std::string WarpzoneModsActiveHash();
void ShowWarpzoneMods();

/* warpzone_online.cpp: OpenTTD servers behind Warpzone rooms, the tunnel, the ladder, remote views. */
void WarpzoneOnlineParseLaunch(int argc, const char *const *argv);
bool WarpzoneOnlineEvent(const wz_event &ev);
void WarpzoneOnlineTick();
void WarpzoneOnlineShutdown();
void WarpzoneOnlineJoin(const std::string &room, const std::string &code);
bool WarpzoneOnlineActive();
void ShowWarpzoneOnline();
bool WarpzoneOnlineRemoteViews();
void WarpzoneOnlineToggleRemoteViews();

/* warpzone_social.cpp: the one Warpzone client of this process. */
wz_client *WarpzoneSocialClient();
bool WarpzoneSocialWatching();
void WarpzoneSocialAdoptRoom(const std::string &room_id);
void WarpzoneSocialReleaseRoom();
#endif

#endif /* WARPZONE_ONLINE_H */

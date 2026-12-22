/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/** @file warpzone_sync.h Warpzone build: sync per account, leaderboards and achievements. */

#ifndef WARPZONE_SYNC_H
#define WARPZONE_SYNC_H

#include "fios.h"

#ifdef WITH_WARPZONE_KIT
void WarpzoneSyncTick();
void WarpzoneRequestExit();
void WarpzoneSyncShutdown();
void WarpzoneSyncAddCloudSaves(FileList &list);
bool WarpzoneSyncIsCloudSave(const FiosItem &item);
void WarpzoneSyncDownloadCloudSave(const FiosItem &item);
#else
#include "openttd.h"
inline void WarpzoneSyncTick() {}
inline void WarpzoneRequestExit() { _exit_game = true; }
inline void WarpzoneSyncShutdown() {}
inline void WarpzoneSyncAddCloudSaves(FileList &) {}
inline bool WarpzoneSyncIsCloudSave(const FiosItem &) { return false; }
inline void WarpzoneSyncDownloadCloudSave(const FiosItem &) {}
#endif

#endif /* WARPZONE_SYNC_H */

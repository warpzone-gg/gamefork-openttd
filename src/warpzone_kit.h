/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/** @file warpzone_kit.h Warpzone build: libwarpzone accounts, one per seat, with their own savegames. */

#ifndef WARPZONE_KIT_H
#define WARPZONE_KIT_H

#include "fileio_type.h"

/** The accounts the launcher passed with --warpzone-players (comma separated, seat order). */
extern std::string _warpzone_players;
/** Bumped whenever the save folder changes, so cached save/autosave paths are looked up again. */
extern uint _warpzone_save_generation;

/** One account of this machine, as the picker shows it. */
struct WarpzoneAccount {
	std::string id; ///< "primary" or a local id.
	std::string name; ///< Its name (pending until the server has claimed it).
	bool pending; ///< The name is not registered yet (offline).
	bool conflict; ///< The name turned out to be taken: ask for another.
};

#ifdef WITH_WARPZONE_KIT
void WarpzoneKitInit();
void WarpzoneKitApplyAccountSettings();
void WarpzoneKitShutdown();
std::optional<std::string> WarpzoneSaveDirFor(Subdirectory subdir);
std::vector<WarpzoneAccount> WarpzoneAccounts();
const std::string &WarpzoneCurrentAccount();
std::string WarpzoneCurrentAccountName();
bool WarpzoneSelectAccount(const std::string &id);
std::string WarpzoneCreateAccount(const std::string &name);
std::string WarpzoneRenameAccount(const std::string &id, const std::string &name);
std::string WarpzoneLinkAccount(const std::string &code);
#else
inline void WarpzoneKitInit() {}
inline void WarpzoneKitApplyAccountSettings() {}
inline void WarpzoneKitShutdown() {}
inline std::optional<std::string> WarpzoneSaveDirFor(Subdirectory) { return std::nullopt; }
#endif

#endif /* WARPZONE_KIT_H */

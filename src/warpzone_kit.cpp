/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/**
 * @file warpzone_kit.cpp Warpzone build: libwarpzone accounts.
 *
 * One controller, one player, one Warpzone account: OpenTTD has one local
 * company, so there is one seat, and its account is picked in the main menu
 * (the first row: every account on this machine, "Enter link code",
 * "New account"). The launcher's party (--warpzone-players a,b,...) or its
 * current player decides the account at start.
 *
 * Per account: the savegames (save/ and save/autosave/ live in
 * wz_accounts_save_dir; the old shared save folder is copied to the first
 * account once) and the player settings (player name, starting company
 * colours), which sync with the account and are applied as soon as the
 * account is picked.
 *
 * Offline cache: accounts are created and used offline (libwarpzone keeps
 * them in the Warpzone home); names are claimed on the server by a background
 * reconcile whenever one can be reached.
 */

#include "stdafx.h"
#include "warpzone_kit.h"
#include "3rdparty/nlohmann/json.hpp"
#include "debug.h"
#include "fileio_func.h"
#include "settings_type.h"
#include "window_func.h"

#include <atomic>
#include <mutex>
#include <thread>

#ifdef WITH_WARPZONE_KIT
#	include <warpzone.h>
#endif

#include "safeguards.h"

std::string _warpzone_players;
uint _warpzone_save_generation = 0;

#ifdef WITH_WARPZONE_KIT

static constexpr const char *WARPZONE_GAME = "transport-tycoon-deluxe";

/** Serialises libwarpzone's account store between the game and the reconcile thread. */
static std::mutex _wz_mutex;
static std::atomic<bool> _wz_reconciling{false};
static bool _wz_active = false;
static std::string _wz_account; ///< The seat's account id.
static std::string _wz_save_dir; ///< Its save folder, with a trailing separator.
static std::vector<WarpzoneAccount> _wz_cached_accounts; ///< For the picker while the store is busy.

/** Take a string libwarpzone allocated. */
static std::string WzTake(char *s)
{
	if (s == nullptr) return {};
	std::string r(s);
	wz_string_free(s);
	return r;
}

static std::string WzError()
{
	const char *e = wz_last_error();
	return (e != nullptr && *e != '\0') ? std::string(e) : std::string("unknown error");
}

static WarpzoneAccount ParseAccount(const nlohmann::json &a)
{
	WarpzoneAccount r;
	r.id = a.value("id", "");
	if (a.contains("username") && a["username"].is_string()) {
		r.name = a["username"].get<std::string>();
		r.pending = false;
	} else if (a.contains("pending_name") && a["pending_name"].is_string()) {
		r.name = a["pending_name"].get<std::string>();
		r.pending = true;
	} else {
		r.pending = false;
	}
	r.conflict = a.contains("name_conflict") && a["name_conflict"].is_boolean() && a["name_conflict"].get<bool>();
	return r;
}

/** The accounts on this machine; the caller holds _wz_mutex. */
static std::vector<WarpzoneAccount> LoadAccounts()
{
	std::vector<WarpzoneAccount> list;
	std::string s = WzTake(wz_accounts_list());
	try {
		auto j = nlohmann::json::parse(s);
		for (const auto &a : j) list.push_back(ParseAccount(a));
	} catch (const std::exception &e) {
		Debug(misc, 0, "[warpzone] account list: {}", e.what());
	}
	return list;
}

/** Claim pending names on the server in the background; offline it simply finds nothing to do. */
static void StartReconcile()
{
	if (_wz_reconciling.exchange(true)) return;
	std::thread([] {
		{
			std::lock_guard<std::mutex> lock(_wz_mutex);
			std::string r = WzTake(wz_accounts_reconcile(nullptr));
			Debug(misc, 1, "[warpzone] reconcile: {}", r.empty() ? WzError() : r);
		}
		_wz_reconciling = false;
	}).detach();
}

/** Save the seat's player settings to its account; the caller holds _wz_mutex. */
static void StoreAccountSettings()
{
	if (_wz_account.empty()) return;
	nlohmann::json j = {
		{"client_name", _settings_client.network.client_name},
		{"starting_colour", static_cast<int>(_settings_client.gui.starting_colour)},
		{"starting_colour_secondary", static_cast<int>(_settings_client.gui.starting_colour_secondary)},
	};
	if (wz_accounts_set_settings(_wz_account.c_str(), WARPZONE_GAME, j.dump().c_str()) != 0) {
		Debug(misc, 0, "[warpzone] saving player settings: {}", WzError());
	}
}

/** Apply the account's player settings; the caller holds _wz_mutex. */
static void ApplyAccountSettings()
{
	std::string s = WzTake(wz_accounts_settings(_wz_account.c_str(), WARPZONE_GAME));
	nlohmann::json j;
	try {
		j = nlohmann::json::parse(s.empty() ? "null" : s);
	} catch (const std::exception &) {
		j = nullptr;
	}
	if (j.is_object()) {
		if (j.contains("client_name") && j["client_name"].is_string()) _settings_client.network.client_name = j["client_name"].get<std::string>();
		auto colour = [&](const char *key, Colours &out) {
			if (j.contains(key) && j[key].is_number_integer()) {
				int c = j[key].get<int>();
				if (c >= 0 && c < COLOUR_END) out = static_cast<Colours>(c);
			}
		};
		colour("starting_colour", _settings_client.gui.starting_colour);
		colour("starting_colour_secondary", _settings_client.gui.starting_colour_secondary);
		return;
	}
	/* First time in this game: play under the account's name. */
	for (const auto &a : LoadAccounts()) {
		if (a.id == _wz_account && !a.name.empty()) _settings_client.network.client_name = a.name;
	}
}

/** Point the save folders at the account's; the caller holds _wz_mutex. */
static bool UseAccount(const std::string &id)
{
	std::string dir = WzTake(wz_accounts_save_dir(id.c_str(), WARPZONE_GAME));
	if (dir.empty()) {
		Debug(misc, 0, "[warpzone] save folder of {}: {}", id, WzError());
		return false;
	}
	/* The first account gets a copy of the saves from before accounts, once. */
	std::string legacy = _personal_dir + "save" + PATHSEP;
	int adopted = wz_accounts_adopt_legacy_saves(id.c_str(), WARPZONE_GAME, legacy.c_str());
	Debug(misc, adopted == 1 ? 0 : 1, "[warpzone] saves from before accounts in {}: {}", legacy, adopted == 1 ? "copied" : adopted == 0 ? "nothing to do" : WzError());
	if (!dir.ends_with(PATHSEPCHAR)) dir += PATHSEPCHAR;
	FioCreateDirectory(dir);
	FioCreateDirectory(dir + "autosave" + PATHSEP);
	_wz_account = id;
	_wz_save_dir = dir;
	_warpzone_save_generation++;
	wz_accounts_touch(id.c_str());
	Debug(misc, 1, "[warpzone] account {}, saves in {}", id, dir);
	return true;
}

void WarpzoneKitInit()
{
	std::lock_guard<std::mutex> lock(_wz_mutex);
	std::vector<WarpzoneAccount> accounts = LoadAccounts();
	_wz_cached_accounts = accounts;

	/* Seat 1: the launcher's party first, else the machine's current player. */
	std::string id = _warpzone_players.substr(0, _warpzone_players.find(','));
	bool known = false;
	for (const auto &a : accounts) known |= (a.id == id);
	if (!known) id = WzTake(wz_accounts_active());
	if (id.empty()) id = "primary";

	_wz_active = UseAccount(id);
	if (_wz_active) StartReconcile();
}

void WarpzoneKitApplyAccountSettings()
{
	if (!_wz_active) return;
	std::lock_guard<std::mutex> lock(_wz_mutex);
	ApplyAccountSettings();
}

void WarpzoneKitShutdown()
{
	if (!_wz_active) return;
	std::lock_guard<std::mutex> lock(_wz_mutex);
	StoreAccountSettings();
}

std::optional<std::string> WarpzoneSaveDirFor(Subdirectory subdir)
{
	if (_wz_save_dir.empty()) return std::nullopt;
	if (subdir == SAVE_DIR) return _wz_save_dir;
	if (subdir == AUTOSAVE_DIR) return _wz_save_dir + "autosave" + PATHSEP;
	return std::nullopt;
}

std::vector<WarpzoneAccount> WarpzoneAccounts()
{
	std::unique_lock<std::mutex> lock(_wz_mutex, std::try_to_lock);
	if (lock.owns_lock()) _wz_cached_accounts = LoadAccounts();
	return _wz_cached_accounts;
}

const std::string &WarpzoneCurrentAccount()
{
	return _wz_account;
}

std::string WarpzoneCurrentAccountName()
{
	for (const auto &a : _wz_cached_accounts) {
		if (a.id == _wz_account) return a.name;
	}
	return {};
}

bool WarpzoneSelectAccount(const std::string &id)
{
	if (!_wz_active || id == _wz_account) return true;
	std::lock_guard<std::mutex> lock(_wz_mutex);
	StoreAccountSettings();
	if (!UseAccount(id)) return false;
	/* The launcher and the next game follow this player. */
	wz_accounts_set_active(id.c_str());
	ApplyAccountSettings();
	_wz_cached_accounts = LoadAccounts();
	InvalidateWindowClassesData(WC_SAVELOAD);
	return true;
}

/** @return An error message, or empty when it worked. */
std::string WarpzoneCreateAccount(const std::string &name)
{
	std::string id;
	{
		std::lock_guard<std::mutex> lock(_wz_mutex);
		std::string s = WzTake(wz_accounts_create(name.c_str()));
		if (s.empty()) return WzError();
		try {
			id = nlohmann::json::parse(s).value("id", "");
		} catch (const std::exception &e) {
			return e.what();
		}
	}
	if (!WarpzoneSelectAccount(id)) return WzError();
	StartReconcile();
	return {};
}

/** Another name for an account whose name was taken. @return An error message, or empty. */
std::string WarpzoneRenameAccount(const std::string &id, const std::string &name)
{
	{
		std::lock_guard<std::mutex> lock(_wz_mutex);
		if (WzTake(wz_accounts_rename(id.c_str(), name.c_str())).empty()) return WzError();
		_wz_cached_accounts = LoadAccounts();
	}
	StartReconcile();
	return {};
}

/** Add the account of a link code (talks to the server). @return An error message, or empty. */
std::string WarpzoneLinkAccount(const std::string &code)
{
	std::string id;
	{
		std::lock_guard<std::mutex> lock(_wz_mutex);
		std::string s = WzTake(wz_accounts_link(code.c_str(), nullptr));
		if (s.empty()) return WzError();
		try {
			id = nlohmann::json::parse(s).value("id", "");
		} catch (const std::exception &e) {
			return e.what();
		}
	}
	if (!WarpzoneSelectAccount(id)) return WzError();
	return {};
}

#endif /* WITH_WARPZONE_KIT */

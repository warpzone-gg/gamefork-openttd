/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/**
 * @file warpzone_bots.cpp Warpzone build: bots.
 *
 * The package bundles a few AIs from BaNaNaS (GPL v2, ai/ *.tar) and a pool
 * of bots made of them (ai/warpzone-bots.json: an AI plus settings). The pool
 * is rated with headless bot-vs-bot matches (scripts/warpzone/bot-ladder.py
 * runs this binary with WARPZONE_BOT_MATCH and the null video driver) and the
 * ratings sort the bots into strength levels: the warp menu's "AI opponents"
 * and "AI · Easy" pick a level, the level picks the bot.
 */

#include "stdafx.h"
#include "warpzone_bots.h"
#include "ai/ai.hpp"
#include "ai/ai_config.hpp"
#include "command_func.h"
#include "company_base.h"
#include "company_cmd.h"
#include "company_func.h"
#include "debug.h"
#include "fileio_func.h"
#include "settings_type.h"
#include "network/network.h"
#include "timer/timer_game_calendar.h"
#include "3rdparty/nlohmann/json.hpp"

#ifdef WITH_WARPZONE_KIT
#include <warpzone.h>
#endif

#include <filesystem>
#include <fstream>
#include <map>

#include "safeguards.h"

using json = nlohmann::json;

int _warpzone_bot_level = 2;
static bool _ai_ready = false; ///< OpenTTD has scanned the AIs: configs can name them.
static std::map<CompanyID, int> _own_level; ///< Companies with their own level.

static std::vector<WarpzoneBot> LoadPool()
{
	std::vector<WarpzoneBot> pool;
	std::string path = FioFindFullPath(AI_DIR, "warpzone-bots.json");
	if (path.empty()) return pool;
	std::ifstream in(std::filesystem::path(OTTD2FS(path)));
	try {
		json j = json::parse(in);
		for (const json &b : j.at("bots")) {
			WarpzoneBot bot;
			bot.id = b.value("id", "");
			bot.ai = b.value("ai", "");
			bot.rating = b.value("rating", 1000.0);
			bot.matches = b.value("matches", 0);
			if (b.contains("settings")) {
				for (const auto &[k, v] : b["settings"].items()) bot.settings.emplace_back(k, v.get<int>());
			}
			if (!bot.id.empty() && !bot.ai.empty()) pool.push_back(std::move(bot));
		}
	} catch (const std::exception &e) {
		Debug(misc, 0, "[warpzone] {}: {}", path, e.what());
		pool.clear();
	}
	std::stable_sort(pool.begin(), pool.end(), [](const WarpzoneBot &a, const WarpzoneBot &b) { return a.rating < b.rating; });
	return pool;
}

const std::vector<WarpzoneBot> &WarpzoneBotPool()
{
	static std::vector<WarpzoneBot> pool = LoadPool();
	return pool;
}

/** One level per bot, at most seven (the kit's Beginner .. Master). */
static int LevelCount()
{
	size_t n = WarpzoneBotPool().size();
	return static_cast<int>(std::clamp<size_t>(n, 3, 7));
}

std::vector<std::string> WarpzoneBotLevelNames()
{
	static const char *const KEYS[] = {"wz-bot-beginner", "wz-bot-easy", "wz-bot-normal", "wz-bot-tricky", "wz-bot-hard", "wz-bot-expert", "wz-bot-master"};
	static const char *const EN[] = {"Beginner", "Easy", "Normal", "Tricky", "Hard", "Expert", "Master"};
	int n = LevelCount();
	/* Five levels read best as Beginner, Easy, Normal, Hard, Expert. */
	static const int FIVE[] = {0, 1, 2, 4, 5};
	std::vector<std::string> names;
	for (int i = 0; i < n; i++) {
		int k = n == 5 ? FIVE[i] : (n == 3 ? i * 2 : i);
#ifdef WITH_WARPZONE_KIT
		char buf[128];
		size_t len = wz_i18n_text(KEYS[k], nullptr, buf, sizeof(buf));
		names.emplace_back(len > 0 && len < sizeof(buf) ? std::string(buf, len) : EN[k]);
#else
		names.emplace_back(EN[k]);
#endif
	}
	return names;
}

const WarpzoneBot *WarpzoneBotForLevel(int level)
{
	const auto &pool = WarpzoneBotPool();
	if (pool.empty()) return nullptr;
	int n = LevelCount();
	level = std::clamp(level, 0, n - 1);
	size_t i = n == 1 ? 0 : static_cast<size_t>(std::lround(static_cast<double>(level) * (pool.size() - 1) / (n - 1)));
	return &pool[std::min(i, pool.size() - 1)];
}

/** Put \a bot into an AI config (nullptr: OpenTTD picks a random AI). */
static void Configure(AIConfig *config, const WarpzoneBot *bot)
{
	if (config == nullptr || !_ai_ready) return;
	if (bot == nullptr) {
		config->Change(std::nullopt);
		return;
	}
	config->Change(bot->ai, -1, false);
	if (config->GetInfo() == nullptr) {
		Debug(misc, 0, "[warpzone] bot {}: AI {} is not installed", bot->id, bot->ai);
		config->Change(std::nullopt);
		return;
	}
	for (const auto &[name, value] : bot->settings) config->SetSetting(name, value);
}

int WarpzoneBotOwnLevel(CompanyID c)
{
	auto it = _own_level.find(c);
	return it == _own_level.end() ? -1 : it->second;
}

int WarpzoneBotLevelOf(CompanyID c)
{
	int own = WarpzoneBotOwnLevel(c);
	return own >= 0 ? own : _warpzone_bot_level;
}

/** Restart the script of an AI company with the bot of its level (AIs run on the server only). */
static void Restart(CompanyID c)
{
	if (_networking && !_network_server) return;
	Company *co = Company::GetIfValid(c);
	if (co == nullptr || !co->is_ai) return;
	AI::Stop(c);
	Configure(AIConfig::GetConfig(c, AIConfig::SSS_FORCE_GAME), WarpzoneBotForLevel(WarpzoneBotLevelOf(c)));
	AI::StartNew(c);
}

void WarpzoneBotSetLevel(CompanyID c, int level)
{
	int before = WarpzoneBotLevelOf(c);
	if (level < 0) {
		_own_level.erase(c);
	} else {
		_own_level[c] = level;
	}
	if (WarpzoneBotLevelOf(c) != before) Restart(c);
}

void WarpzoneBotSetLevelAll(int level)
{
	if (level == _warpzone_bot_level) return;
	_warpzone_bot_level = level;
	for (const Company *c : Company::Iterate()) {
		if (c->is_ai && WarpzoneBotOwnLevel(c->index) < 0) Restart(c->index);
	}
	WarpzoneBotsConfigureNewgame();
}

bool WarpzoneBotNewCompany(int level)
{
	if (_networking && !_network_server) return false;
	CompanyID slot = CompanyID::Invalid();
	for (CompanyID c = CompanyID::Begin(); c < MAX_COMPANIES; ++c) {
		if (!Company::IsValidID(c)) {
			slot = c;
			break;
		}
	}
	if (slot == CompanyID::Invalid()) return false;
	if (level >= 0) {
		_own_level[slot] = level;
	} else {
		_own_level.erase(slot);
	}
	Configure(AIConfig::GetConfig(slot, AIConfig::SSS_FORCE_GAME), WarpzoneBotForLevel(WarpzoneBotLevelOf(slot)));
	return Command<CMD_COMPANY_CTRL>::Post(CCA_NEW_AI, slot, CRR_NONE, INVALID_CLIENT_ID);
}

void WarpzoneBotsConfigureNewgame()
{
	if (WarpzoneBotPool().empty()) return;
	const WarpzoneBot *bot = WarpzoneBotForLevel(_warpzone_bot_level);
	for (CompanyID c = CompanyID::Begin(); c < MAX_COMPANIES; ++c) {
		Configure(AIConfig::GetConfig(c, AIConfig::SSS_FORCE_NEWGAME), bot);
	}
}

void WarpzoneBotsDefaults(bool first_run)
{
	if (WarpzoneBotPool().empty()) return;
	/* Opponents from the start: three bots, once (also for players from before the bot pool). */
	std::string marker = _personal_dir + "warpzone-bots-defaults";
	if (first_run || !FileExists(marker)) {
		if (_settings_newgame.difficulty.max_no_competitors == 0) _settings_newgame.difficulty.max_no_competitors = 3;
		std::ofstream(std::filesystem::path(OTTD2FS(marker))) << "3 AI opponents set once\n";
	}
}

void WarpzoneBotsAIsScanned()
{
	_ai_ready = true;
	WarpzoneBotsConfigureNewgame();
}

void WarpzoneBotsGameStarted()
{
	for (auto it = _own_level.begin(); it != _own_level.end();) {
		if (!Company::IsValidID(it->first) || !Company::Get(it->first)->is_ai) {
			it = _own_level.erase(it);
		} else {
			++it;
		}
	}
	/* AIs of a loaded game keep their script; new ones get the level's bot. */
	for (CompanyID c = CompanyID::Begin(); c < MAX_COMPANIES; ++c) {
		if (!Company::IsValidID(c)) Configure(AIConfig::GetConfig(c, AIConfig::SSS_FORCE_GAME), WarpzoneBotForLevel(_warpzone_bot_level));
	}
	if (WarpzoneBotMatchActive()) WarpzoneBotMatchStart();
}

/* ---- headless bot matches ------------------------------------------------- */

/**
 * WARPZONE_BOT_MATCH=<file>: {"bots":["simple","admiral",...],"out":"<file>"}.
 * Run with -g -G <seed> -v null:ticks=<n> -s null -m null: the bots start in
 * slots 0.. at once, and when the ticks are done the out file gets every
 * company's bot, value and performance.
 */
static json _match;
static std::map<CompanyID, std::string> _match_bots;

bool WarpzoneBotMatchActive()
{
	static int active = -1;
	if (active < 0) {
		active = 0;
		const char *path = std::getenv("WARPZONE_BOT_MATCH");
		if (path != nullptr && *path != '\0') {
			std::ifstream in(path);
			try {
				_match = json::parse(in);
				active = 1;
			} catch (const std::exception &e) {
				Debug(misc, 0, "[warpzone] bot match {}: {}", path, e.what());
			}
		}
	}
	return active == 1;
}

void WarpzoneBotMatchStart()
{
	static bool started = false;
	if (started) return;
	started = true;
	_settings_game.difficulty.max_no_competitors = 0;
	CompanyID slot = CompanyID::Begin();
	for (const json &id : _match.value("bots", json::array())) {
		const WarpzoneBot *bot = nullptr;
		for (const WarpzoneBot &b : WarpzoneBotPool()) {
			if (b.id == id.get<std::string>()) bot = &b;
		}
		if (bot == nullptr) {
			Debug(misc, 0, "[warpzone] bot match: no bot {}", id.dump());
			continue;
		}
		Configure(AIConfig::GetConfig(slot, AIConfig::SSS_FORCE_GAME), bot);
		if (Command<CMD_COMPANY_CTRL>::Post(CCA_NEW_AI, slot, CRR_NONE, INVALID_CLIENT_ID)) _match_bots[slot] = bot->id;
		++slot;
	}
	Debug(misc, 0, "[warpzone] bot match: {} bots", _match_bots.size());
}

void WarpzoneBotMatchReport()
{
	if (!WarpzoneBotMatchActive()) return;
	json out = json::object();
	json companies = json::array();
	for (const auto &[slot, id] : _match_bots) {
		const Company *c = Company::GetIfValid(slot);
		json r = {{"slot", slot.base()}, {"bot", id}};
		if (c == nullptr) {
			r["bankrupt"] = true;
			r["value"] = 0;
			r["performance"] = 0;
		} else {
			r["value"] = static_cast<int64_t>(CalculateCompanyValue(c));
			r["performance"] = c->num_valid_stat_ent > 0 ? c->old_economy[0].performance_history : 0;
		}
		companies.push_back(r);
	}
	out["companies"] = companies;
	out["year"] = TimerGameCalendar::year.base();
	std::string path = _match.value("out", "");
	if (path.empty()) return;
	std::ofstream f(path);
	f << out.dump(1) << "\n";
}

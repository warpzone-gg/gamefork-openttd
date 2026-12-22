/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/**
 * @file warpzone_warp.cpp Warpzone build: warp mode, the warp menu and switching games.
 *
 * Warp mode (the launcher's ⚡ button, --warpzone-warp, or the main menu's
 * Warp button) skips the menus: the players' last game goes on where it
 * stopped, else a new game starts with the last settings (OpenTTD keeps them
 * in openttd.cfg; the warp menu's options write them there too). START or Esc
 * opens the warp menu: libwarpzone's model of it (wz_warpui_*,
 * docs/warp-menu.md) drawn here in OpenTTD's look. Its tabs map onto OpenTTD
 * like this: figures are companies (seat id = company index), players are the
 * local seats (warpzone_seats.cpp, player id = seat), AI figures are AI
 * companies whose strength picks a bot (warpzone_bots.cpp), saves are
 * savegames in the account's save folder (warp/), and "Switch game" hands the
 * players to another Warpzone game.
 */

#include "stdafx.h"
#include "warpzone_warp.h"
#include "warpzone_bots.h"
#include "warpzone_kit.h"
#include "warpzone_seats.h"
#include "warpzone_sync.h"
#include "warpzone_replay.h"
#include "command_func.h"
#include "company_base.h"
#include "company_cmd.h"
#include "company_func.h"
#include "debug.h"
#include "error.h"
#include "fileio_func.h"
#include "genworld.h"
#include "gfx_func.h"
#include "livery.h"
#include "misc_cmd.h"
#include "openttd.h"
#include "palette_func.h"
#include "saveload/saveload.h"
#include "settings_internal.h"
#include "settings_type.h"
#include "strings_func.h"
#include "timer/timer_game_calendar.h"
#include "window_func.h"
#include "window_gui.h"
#include "zoom_func.h"
#include "core/utf8.hpp"
#include "core/backup_type.hpp"
#include "network/network.h"
#include "table/strings.h"
#include "3rdparty/nlohmann/json.hpp"

bool _warpzone_warp_mode = false;

#ifdef WITH_WARPZONE_KIT

#include <warpzone.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <charconv>

#include "safeguards.h"

using json = nlohmann::json;

static constexpr const char *GAME_ID = "transport-tycoon-deluxe";

void WarpzoneDrawGlyphText(const std::string &glyph, const std::string &text, int left, int right, int top, int height, TextColour tc); // warpzone_pad.cpp
bool WarpzonePadHintsActive();
void ShowWarpzoneFriends(); // warpzone_social.cpp
CompanyID WarpzoneSeatCompanyOf(int seat); // warpzone_seats.cpp
void WarpzoneSeatSetCompanyOf(int seat, CompanyID c);
int WarpzoneSeatPadOf(int seat);
bool WarpzonePadConnected(int pad); // warpzone_pad.cpp

/** Take a string the library allocated or wrote. */
static json ParseOr(const std::string &s, json fallback = nullptr)
{
	if (s.empty()) return fallback;
	json j = json::parse(s, nullptr, false);
	return j.is_discarded() ? fallback : j;
}

template <typename F>
static std::string Buf(F f)
{
	std::string out(4096, '\0');
	for (int i = 0; i < 4; i++) {
		size_t n = f(out.data(), out.size());
		if (n < out.size()) {
			out.resize(n);
			return out;
		}
		out.assign(n + 1, '\0');
	}
	return {};
}

/* ---- launch ------------------------------------------------------------------ */

static json _launch = json::object();

void WarpzoneWarpParseLaunch(int argc, const char *const *argv)
{
	std::string s = Buf([&](char *b, size_t c) { return wz_warp_launch_json(argc, argv, b, c); });
	_launch = ParseOr(s, json::object());
	if (!_launch.is_object()) _launch = json::object();
	_warpzone_warp_mode = _launch.value("warp", false);
	if (_warpzone_players.empty() && _launch.contains("players") && _launch["players"].is_array()) {
		std::string csv;
		for (const json &p : _launch["players"]) {
			if (!p.is_string()) continue;
			if (!csv.empty()) csv += ",";
			csv += p.get<std::string>();
		}
		_warpzone_players = csv;
	}
	if (_warpzone_warp_mode) Debug(misc, 1, "[warpzone] warp mode");
}

/* ---- saves of the warp menu ----------------------------------------------------- */

static wz_warp_saves *_saves = nullptr;
static std::string _saves_dir;

static std::string WarpDir()
{
	std::string base = WarpzoneSaveDirFor(SAVE_DIR).value_or(FioGetDirectory(SP_PERSONAL_DIR, SAVE_DIR));
	if (!base.empty() && base.back() != PATHSEPCHAR) base += PATHSEPCHAR;
	return base + "warp" PATHSEP;
}

static wz_warp_saves *Saves()
{
	std::string dir = WarpDir();
	if (_saves != nullptr && dir == _saves_dir) return _saves;
	if (_saves != nullptr) wz_warp_saves_free(_saves);
	FioCreateDirectory(dir);
	_saves_dir = dir;
	_saves = wz_warp_saves_open(dir.c_str());
	return _saves;
}

/** The accounts playing here, for "the last game of exactly these players". */
static std::string PlayerSet()
{
	std::string acc = WarpzoneCurrentAccount();
	if (acc.empty()) acc = "primary";
	return Buf([&](char *b, size_t c) { return wz_warp_player_set_key(acc.c_str(), b, c); });
}

static std::string SaveSummary()
{
	int humans = 0, ai = 0;
	for (const Company *c : Company::Iterate()) (c->is_ai ? ai : humans)++;
	static const StringID CLIMATES[] = {STR_CLIMATE_TEMPERATE_LANDSCAPE, STR_CLIMATE_SUB_ARCTIC_LANDSCAPE, STR_CLIMATE_SUB_TROPICAL_LANDSCAPE, STR_CLIMATE_TOYLAND_LANDSCAPE};
	return GetString(STR_WARPZONE_WARP_SAVE_SUMMARY, CLIMATES[to_underlying(_settings_game.game_creation.landscape) % 4], humans, ai, TimerGameCalendar::year);
}

static std::string TempSave()
{
	return WarpDir() + "transfer.sav";
}

/** Save the running game into the warp saves. \a reason: the kit's AutoReason, or null for a named save. */
static bool SaveWarp(const json &reason, const std::optional<std::string> &name)
{
	if (_game_mode != GM_NORMAL || _networking) return false;
	wz_warp_saves *s = Saves();
	if (s == nullptr) return false;
	std::string tmp = TempSave();
	if (SaveOrLoad(tmp, SLO_SAVE, DFT_GAME_FILE, NO_DIRECTORY, false) != SL_OK) return false;
	std::ifstream in(std::filesystem::path(OTTD2FS(tmp)), std::ios::binary);
	std::vector<uint8_t> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	in.close();
	std::error_code ec;
	std::filesystem::remove(OTTD2FS(tmp), ec);
	int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	json entry = {{"name", name.has_value() ? json(*name) : json(nullptr)}, {"summary", SaveSummary()}, {"created", now},
		{"auto", reason}, {"seats", json::array()}, {"player_set", PlayerSet()}};
	char id[128];
	if (wz_warp_saves_add(s, entry.dump().c_str(), data.data(), data.size(), id, sizeof(id)) != 0) {
		const char *e = wz_last_error();
		Debug(misc, 0, "[warpzone] warp save: {}", e != nullptr ? e : "?");
		return false;
	}
	return true;
}

/** Load a warp save (at the next frame). */
static bool LoadWarp(const std::string &id)
{
	wz_warp_saves *s = Saves();
	if (s == nullptr) return false;
	int64_t n = wz_warp_saves_read(s, id.c_str(), nullptr, 0);
	if (n <= 0) return false;
	std::vector<uint8_t> data(static_cast<size_t>(n));
	if (wz_warp_saves_read(s, id.c_str(), data.data(), data.size()) != n) return false;
	std::string tmp = TempSave();
	{
		std::ofstream out(std::filesystem::path(OTTD2FS(tmp)), std::ios::binary);
		out.write(reinterpret_cast<const char *>(data.data()), data.size());
	}
	_file_to_saveload.SetMode(FIOS_TYPE_FILE, SLO_LOAD);
	_file_to_saveload.name = tmp;
	_file_to_saveload.title = {};
	_switch_mode = SM_LOAD_GAME;
	return true;
}

/** The newest save of exactly these players, if there is one. */
static std::optional<std::string> LastSaveOfSet()
{
	wz_warp_saves *s = Saves();
	if (s == nullptr) return std::nullopt;
	json list = ParseOr(Buf([&](char *b, size_t c) { return wz_warp_saves_list_json(s, b, c); }), json::array());
	std::string set = PlayerSet();
	std::optional<std::string> best;
	int64_t best_t = -1;
	for (const json &e : list) {
		if (e.value("player_set", "") != set) continue;
		int64_t t = e.value("created", 0LL);
		if (t > best_t) {
			best_t = t;
			best = e.value("id", "");
		}
	}
	return best;
}

/** Resume the players' last game, else a new one with the last settings. */
static void BeginRound()
{
	_warpzone_warp_mode = true;
	if (auto id = LastSaveOfSet(); id.has_value() && LoadWarp(*id)) {
		Debug(misc, 1, "[warpzone] warp: resuming {}", *id);
		return;
	}
	Debug(misc, 1, "[warpzone] warp: new game with the last settings");
	WarpzoneBotsConfigureNewgame();
	_settings_newgame.game_creation.generation_seed = GENERATE_NEW_SEED;
	_switch_mode = SM_NEWGAME;
}

bool WarpzoneWarpPrepareStart()
{
	if (!_warpzone_warp_mode || _switch_mode != SM_MENU || _network_dedicated) return false;
	BeginRound();
	return true;
}

void WarpzoneWarpFromMenu()
{
	BeginRound();
	if (_switch_mode == SM_NEWGAME) StartNewGameWithoutGUI(GENERATE_NEW_SEED);
}

/* ---- the options of the Game mode tab ------------------------------------------- */

struct WarpOption {
	std::string id; ///< Its id in the kit: the setting's name, or our own.
	std::vector<int32_t> values; ///< Empty: the setting's own range.
};

/** OpenTTD settings in the Game mode tab, by submenu. */
static const std::vector<std::pair<StringID, std::vector<WarpOption>>> &OptionGroups()
{
	static const std::vector<std::pair<StringID, std::vector<WarpOption>>> groups = {
		{STR_WARPZONE_WARP_GROUP_ECONOMY, {
			{"difficulty.vehicle_breakdowns", {}}, {"economy.inflation", {}}, {"economy.type", {}},
			{"difficulty.disasters", {}}, {"difficulty.subsidy_multiplier", {}}, {"economy.fund_buildings", {}},
		}},
		{STR_CONFIG_SETTING_VEHICLES, {
			{"vehicle.train_acceleration_model", {}}, {"vehicle.plane_speed", {}}, {"vehicle.plane_crashes", {}},
		}},
		{STR_CONFIG_SETTING_ENVIRONMENT_TOWNS, {
			{"economy.town_growth_rate", {}}, {"difficulty.town_council_tolerance", {}},
		}},
		{STR_WARPZONE_WARP_GROUP_NEWMAP, {
			{"game_creation.landscape", {}}, {"mapsize", {6, 7, 8, 9, 10, 11}}, {"difficulty.number_towns", {}},
			{"difficulty.industry_density", {}}, {"difficulty.terrain_type", {}}, {"difficulty.quantity_sea_lakes", {}},
			{"game_creation.starting_year", {1930, 1950, 1970, 1990, 2010, 2030}}, {"difficulty.max_loan", {100000, 300000, 500000, 1000000}},
			{"difficulty.vehicle_costs", {}}, {"difficulty.construction_cost", {}}, {"difficulty.initial_interest", {}},
		}},
	};
	return groups;
}

static const IntSettingDesc *Setting(const std::string &id)
{
	const SettingDesc *sd = GetSettingFromName(id);
	return sd != nullptr && sd->IsIntSetting() ? sd->AsIntSetting() : nullptr;
}

/** "Vehicle breakdowns: {value}" without the value. */
static std::string SettingLabel(const IntSettingDesc *sd)
{
	std::string s = GetString(sd->GetTitle(), STR_EMPTY, 0, 0);
	while (!s.empty() && (s.back() == ' ' || s.back() == ':')) s.pop_back();
	return s;
}

static std::string SettingValueText(const IntSettingDesc *sd, int32_t v)
{
	auto [p1, p2] = sd->GetValueParams(v);
	return GetString(STR_JUST_STRING1, p1, p2);
}

static bool NewgameOnly(const IntSettingDesc *sd)
{
	return sd->flags.Test(SettingFlag::NewgameOnly);
}

static json OptionNode(const WarpOption &o)
{
	json values = json::array();
	std::string label, help, def;
	bool at_start = true;
	if (o.id == "mapsize") {
		label = GetString(STR_WARPZONE_WARP_MAPSIZE);
		for (int32_t v : o.values) values.push_back({{"id", fmt::format("{}", v)}, {"label", fmt::format("{} × {}", 1 << v, 1 << v)}});
		def = "8";
	} else {
		const IntSettingDesc *sd = Setting(o.id);
		if (sd == nullptr) return nullptr;
		label = SettingLabel(sd);
		help = GetString(sd->GetHelp());
		std::vector<int32_t> vs = o.values;
		if (vs.empty()) {
			auto [min, max] = sd->GetRange();
			for (int64_t v = min; v <= static_cast<int64_t>(max) && vs.size() < 16; v += std::max<int32_t>(1, sd->interval)) vs.push_back(static_cast<int32_t>(v));
		}
		for (int32_t v : vs) values.push_back({{"id", fmt::format("{}", v)}, {"label", SettingValueText(sd, v)}});
		def = fmt::format("{}", sd->GetDefaultValue());
		at_start = NewgameOnly(sd);
	}
	return {{"option", {{"id", o.id}, {"label", label}, {"help", help}, {"values", values}, {"default", def},
		{"applies", at_start ? "at_start" : "now"}, {"per_player", false}, {"map", false}, {"when", json::array()}}}};
}

static json SpeedNode()
{
	json values = json::array();
	values.push_back({{"id", "100"}, {"label", GetString(STR_WARPZONE_WARP_SPEED_NORMAL)}});
	for (int v : {200, 400, 800}) values.push_back({{"id", fmt::format("{}", v)}, {"label", fmt::format("{}%", v)}});
	values.push_back({{"id", "0"}, {"label", GetString(STR_WARPZONE_WARP_SPEED_MAX)}});
	return {{"option", {{"id", "speed"}, {"label", GetString(STR_WARPZONE_WARP_SPEED)}, {"help", GetString(STR_WARPZONE_WARP_SPEED_HELP)},
		{"values", values}, {"default", "100"}, {"applies", "now"}, {"per_player", false}, {"map", false}, {"when", json::array()}}}};
}

static json ReplaysNode()
{
	json values = json::array({{{"id", "1"}, {"label", GetString(STR_CONFIG_SETTING_ON)}}, {{"id", "0"}, {"label", GetString(STR_CONFIG_SETTING_OFF)}}});
	return {{"option", {{"id", "replays"}, {"label", GetString(STR_WARPZONE_WARP_RECORD)}, {"help", GetString(STR_WARPZONE_WARP_RECORD_HELP)},
		{"values", values}, {"default", "1"}, {"applies", "now"}, {"per_player", false}, {"map", false}, {"when", json::array()}}}};
}


static std::string CurrentValue(const std::string &id)
{
	if (id == "speed") return _game_speed == 100 ? "100" : fmt::format("{}", _settings_client.gui.fast_forward_speed_limit);
	if (id == "replays") return WarpzoneReplaysEnabled() ? "1" : "0";
	if (id == "mapsize") return fmt::format("{}", _settings_newgame.game_creation.map_x);
	const IntSettingDesc *sd = Setting(id);
	if (sd == nullptr) return {};
	const GameSettings &gs = (_game_mode == GM_NORMAL && !NewgameOnly(sd)) ? _settings_game : _settings_newgame;
	return fmt::format("{}", sd->Read(&gs));
}

static json OptionValues()
{
	json v = json::object();
	v["speed"] = CurrentValue("speed");
	v["replays"] = CurrentValue("replays");
	for (const auto &[_, opts] : OptionGroups()) {
		for (const WarpOption &o : opts) v[o.id] = CurrentValue(o.id);
	}
	return {{"values", v}};
}

/** Apply one option at once (and keep it for the next game). */
static void ApplyOption(const std::string &id, const std::string &value)
{
	int32_t v = 0;
	auto [p, ec] = std::from_chars(value.data(), value.data() + value.size(), v);
	if (ec != std::errc{}) return;
	if (id == "speed") {
		if (v == 100) {
			ChangeGameSpeed(false);
		} else if (!_networking) {
			_settings_client.gui.fast_forward_speed_limit = static_cast<uint16_t>(v);
			ChangeGameSpeed(true);
		}
		return;
	}
	if (id == "replays") {
		WarpzoneReplaysSetEnabled(v != 0);
		return;
	}
	if (id == "mapsize") {
		_settings_newgame.game_creation.map_x = static_cast<uint8_t>(v);
		_settings_newgame.game_creation.map_y = static_cast<uint8_t>(v);
		return;
	}
	const IntSettingDesc *sd = Setting(id);
	if (sd == nullptr) return;
	if (_game_mode == GM_NORMAL && !NewgameOnly(sd)) SetSettingValue(sd, v, false);
	SetSettingValue(sd, v, true);
}

/* ---- the model ---------------------------------------------------------------- */

static wz_warpui *_ui = nullptr;
static bool _menu_paused = false; ///< The menu paused the game (and resumes it).
static std::map<CompanyID, bool> _idle_to_ai; ///< "When nobody controls it": AI takes over.
static std::string _toast_override;

static json Setup()
{
	json nodes = json::array();
	nodes.push_back(SpeedNode());
	for (const auto &[label, opts] : OptionGroups()) {
		json children = json::array();
		for (const WarpOption &o : opts) {
			json n = OptionNode(o);
			if (!n.is_null()) children.push_back(n);
		}
		std::string sid = fmt::format("g{}", static_cast<uint32_t>(label));
		nodes.push_back({{"submenu", {{"id", sid}, {"label", GetString(label)}, {"children", children}}}});
	}
	nodes.push_back({{"submenu", {{"id", "replays-menu"}, {"label", GetString(STR_WARPZONE_WARP_GROUP_REPLAYS)}, {"children", json::array({ReplaysNode()})}}}});
	json colours = json::array();
	for (int i = 0; i < COLOUR_END; i++) colours.push_back({{"id", fmt::format("{}", i)}, {"label", GetString(STR_COLOUR_DARK_BLUE + i)}});
	return {
		{"game", GAME_ID},
		{"tree", {{"nodes", nodes}, {"summary", json::array({"game_creation.landscape", "mapsize"})}}},
		{"figure_options", json::array({{{"id", "colour"}, {"label", GetString(STR_WARPZONE_WARP_COLOUR)}, {"values", colours}, {"place", "look"}, {"unique", true}}})},
		{"ai_levels", WarpzoneBotLevelNames()},
		{"main_account_holds", json::array({GetString(STR_WARPZONE_WARP_HOLDS_SAVES), GetString(STR_WARPZONE_WARP_HOLDS_SETTINGS)})},
		{"machine", 0},
	};
}

static wz_warpui *Ui()
{
	if (_ui == nullptr) {
		std::string setup = Setup().dump();
		_ui = wz_warpui_new(setup.c_str());
		if (_ui == nullptr) {
			const char *e = wz_last_error();
			Debug(misc, 0, "[warpzone] warp menu: {}", e != nullptr ? e : "?");
		}
	}
	return _ui;
}

static std::string SeatPlayerName(int seat)
{
	if (seat == 0) {
		std::string n = WarpzoneCurrentAccountName();
		if (!n.empty()) return n;
	}
	return GetString(STR_WARPZONE_SEATS_PLAYER_NAME, seat + 1);
}

/** The seat model the kit draws the Players tab from. */
static json SeatsJson()
{
	json seats = json::array();
	json players = json::object();
	int next_seat = 0;
	std::map<CompanyID, std::vector<int>> on;
	for (int i = 0; i < WARPZONE_MAX_SEATS; i++) {
		if (!WarpzoneSeatUsed(i) && i != 0) continue;
		players[fmt::format("{}", i)] = {{"id", i}, {"machine", 0}, {"slot", i}, {"account", i == 0 ? WarpzoneCurrentAccount() : std::string{}}, {"name", SeatPlayerName(i)}, {"connected", true}};
		CompanyID c = WarpzoneSeatCompanyOf(i);
		if (Company::IsValidID(c)) on[c].push_back(i);
	}
	for (const Company *c : Company::Iterate()) {
		json control;
		if (on.contains(c->index)) {
			control = {{"players", on[c->index]}};
		} else if (c->is_ai) {
			control = {{"ai", {{"level", WarpzoneBotLevelOf(c->index)}}}};
		} else {
			control = "idle";
		}
		int own = WarpzoneBotOwnLevel(c->index);
		bool to_ai = _idle_to_ai.contains(c->index) ? _idle_to_ai[c->index] : c->is_ai;
		seats.push_back({{"id", c->index.base()}, {"control", control}, {"merge", "any_press"}, {"last_writer", nullptr}, {"reserved", json::array()},
			{"when_idle", to_ai ? "ai" : "stand_still"}, {"ai", own >= 0 ? json({{"own", own}}) : json("shared")}});
		next_seat = std::max(next_seat, c->index.base() + 1);
	}
	json config = {{"max_seats", MAX_COMPANIES}, {"max_players", 0}, {"pause_on_lost", true}, {"lost_policy", "wait"}, {"join_takes_ai", true},
		{"join_adds_seats", false}, {"default_merge", "any_press"}, {"ai_level", _warpzone_bot_level}};
	return {{"config", config}, {"seats", seats}, {"players", players}, {"pause", json::array()}, {"next_seat", next_seat}, {"next_player", WARPZONE_MAX_SEATS}};
}

static json InputsJson()
{
	std::string device = GetString(STR_WARPZONE_WARP_THIS_DEVICE);
	json inputs = json::array();
	inputs.push_back({{"key", "keyboard"}, {"machine", 0}, {"device", device}, {"label", GetString(STR_WARPZONE_WARP_KEYBOARD)}, {"kind", "keyboard_mouse"}, {"main", true}, {"here", true}, {"player", 0}});
	for (int pad = 0; pad < WARPZONE_MAX_SEATS; pad++) {
		int seat = -1;
		for (int s = 0; s < WARPZONE_MAX_SEATS; s++) {
			if ((WarpzoneSeatUsed(s) || s == 0) && WarpzoneSeatPadOf(s) == pad) seat = s;
		}
		bool connected = WarpzonePadConnected(pad);
		if (!connected && seat < 0) continue;
		inputs.push_back({{"key", fmt::format("pad:{}", pad)}, {"machine", 0}, {"device", device}, {"label", GetString(STR_WARPZONE_WARP_CONTROLLER, pad + 1)},
			{"kind", "pad"}, {"here", true}, {"player", seat >= 0 ? json(seat) : json(nullptr)}, {"connected", connected}});
	}
	return inputs;
}

static json FiguresJson()
{
	json f = json::object();
	for (const Company *c : Company::Iterate()) {
		f[fmt::format("{}", c->index.base())] = {{"name", GetString(STR_COMPANY_NAME, c->index)},
			{"stats", json::array({GetString(STR_JUST_CURRENCY_SHORT, c->money)})}};
	}
	return f;
}

static json FigureValuesJson()
{
	json f = json::object();
	for (const Company *c : Company::Iterate()) f[fmt::format("{}", c->index.base())] = {{"colour", fmt::format("{}", c->colour)}};
	return f;
}

static json SwitchJson()
{
	json names = json::array();
	for (int i = 0; i < WARPZONE_MAX_SEATS; i++) {
		if (i == 0 || WarpzoneSeatUsed(i)) names.push_back(SeatPlayerName(i));
	}
	json machines = json::array({{{"players", names}}});
	std::string list = Buf([&](char *b, size_t c) { return wz_warpui_switch_list_json(machines.dump().c_str(), GAME_ID, "[]", b, c); });
	return {{"list", ParseOr(list, json::object())}, {"columns", 4}};
}

static void Set(const char *what, const json &j)
{
	if (wz_warpui_set_json(Ui(), what, j.dump().c_str()) != 0) {
		const char *e = wz_last_error();
		Debug(misc, 0, "[warpzone] warp menu {}: {}", what, e != nullptr ? e : "?");
	}
}

/** Tell the model what the game looks like now. \a full: also the slow parts (switch list, saves). */
static void Feed(bool full)
{
	if (Ui() == nullptr) return;
	Set("seats", SeatsJson());
	Set("inputs", InputsJson());
	Set("figures", FiguresJson());
	Set("figure_values", FigureValuesJson());
	Set("accounts", json::array({{{"id", WarpzoneCurrentAccount().empty() ? "primary" : WarpzoneCurrentAccount()}, {"name", SeatPlayerName(0)}}}));
	Set("main", 0);
	Set("options", OptionValues());
	if (full) {
		if (wz_warp_saves *s = Saves(); s != nullptr) Set("saves", ParseOr(Buf([&](char *b, size_t c) { return wz_warp_saves_list_json(s, b, c); }), json::array()));
		Set("switch", SwitchJson());
	}
}

/* ---- carrying out what the menu decided ------------------------------------------- */

static void Toast(const std::string &text)
{
	if (_ui != nullptr) wz_warpui_toast(_ui, text.c_str());
}

static void Pause(bool on)
{
	if (_networking && !_network_server) return;
	if (on) {
		if (!_pause_mode.Test(PauseMode::Normal)) {
			Command<CMD_PAUSE>::Post(PauseMode::Normal, true);
			_menu_paused = true;
		}
	} else if (_menu_paused) {
		_menu_paused = false;
		if (_pause_mode.Test(PauseMode::Normal)) Command<CMD_PAUSE>::Post(PauseMode::Normal, false);
	}
}

/** Nobody plays company \a c any more: what its "when nobody controls it" says. */
static void Released(CompanyID c)
{
	for (int i = 0; i < WARPZONE_MAX_SEATS; i++) {
		if ((i == 0 || WarpzoneSeatUsed(i)) && WarpzoneSeatCompanyOf(i) == c) return;
	}
	const Company *co = Company::GetIfValid(c);
	if (co == nullptr || co->is_ai || _networking) return;
	if (_idle_to_ai.contains(c) && _idle_to_ai[c]) Command<CMD_COMPANY_CTRL>::Post(CCA_WARPZONE_TO_AI, c, CRR_NONE, INVALID_CLIENT_ID);
}

static void Take(int player, CompanyID c)
{
	if (_networking) {
		Toast(GetString(STR_WARPZONE_WARP_OFFLINE_ONLY));
		return;
	}
	const Company *co = Company::GetIfValid(c);
	if (co == nullptr) return;
	if (co->is_ai) {
		_idle_to_ai[c] = true;
		Command<CMD_COMPANY_CTRL>::Post(CCA_WARPZONE_FROM_AI, c, CRR_NONE, INVALID_CLIENT_ID);
	}
	CompanyID before = WarpzoneSeatCompanyOf(player);
	WarpzoneSeatSetCompanyOf(player, c);
	if (before != c && Company::IsValidID(before)) Released(before);
}

static void LetGo(int player)
{
	CompanyID before = WarpzoneSeatCompanyOf(player);
	WarpzoneSeatSetCompanyOf(player, COMPANY_SPECTATOR);
	if (Company::IsValidID(before)) Released(before);
}

static void NewLocalCompany(int player)
{
	if (_networking) {
		Toast(GetString(STR_WARPZONE_WARP_OFFLINE_ONLY));
		return;
	}
	std::vector<CompanyID> before;
	for (const Company *c : Company::Iterate()) before.push_back(c->index);
	if (!Command<CMD_COMPANY_CTRL>::Post(CCA_WARPZONE_LOCAL, CompanyID::Invalid(), CRR_NONE, INVALID_CLIENT_ID)) return;
	for (const Company *c : Company::Iterate()) {
		if (std::find(before.begin(), before.end(), c->index) == before.end()) {
			if (player >= 0) Take(player, c->index);
			return;
		}
	}
}

static void RemoveCompany(CompanyID c)
{
	if (_networking || !Company::IsValidID(c)) return;
	for (int i = 0; i < WARPZONE_MAX_SEATS; i++) {
		if ((i == 0 || WarpzoneSeatUsed(i)) && WarpzoneSeatCompanyOf(i) == c) WarpzoneSeatSetCompanyOf(i, COMPANY_SPECTATOR);
	}
	Command<CMD_COMPANY_CTRL>::Post(CCA_DELETE, c, CRR_MANUAL, INVALID_CLIENT_ID);
}

static void SeatCommand(const json &cmd)
{
	auto seat = [](const json &o) { return static_cast<CompanyID>(o.value("seat", 0)); };
	if (cmd.is_string()) {
		std::string s = cmd.get<std::string>();
		if (s == "add_shared_ai") {
			if (!WarpzoneBotNewCompany(-1)) Toast(GetString(STR_WARPZONE_WARP_NO_COMPANY));
		} else if (s == "resume") {
			Pause(false);
		}
		return;
	}
	if (!cmd.is_object() || cmd.empty()) return;
	const std::string &k = cmd.begin().key();
	const json &a = cmd.begin().value();
	if (k == "pause") {
		Pause(true);
	} else if (k == "close_menu") {
		Pause(false);
	} else if (k == "take" || k == "take_also" || k == "share") {
		Take(a.value("player", 0), seat(a));
	} else if (k == "let_go" || k == "release") {
		LetGo(a.value("player", 0));
	} else if (k == "set_idle") {
		CompanyID c = seat(a);
		for (int i = 0; i < WARPZONE_MAX_SEATS; i++) {
			if ((i == 0 || WarpzoneSeatUsed(i)) && WarpzoneSeatCompanyOf(i) == c) WarpzoneSeatSetCompanyOf(i, COMPANY_SPECTATOR);
		}
		if (Company::IsValidAiID(c) && !_networking) {
			_idle_to_ai[c] = false;
			Command<CMD_COMPANY_CTRL>::Post(CCA_WARPZONE_FROM_AI, c, CRR_NONE, INVALID_CLIENT_ID);
		}
	} else if (k == "set_ai") {
		CompanyID c = seat(a);
		int level = a.value("level", _warpzone_bot_level);
		if (Company::IsValidID(c) && !Company::Get(c)->is_ai && !_networking) {
			for (int i = 0; i < WARPZONE_MAX_SEATS; i++) {
				if ((i == 0 || WarpzoneSeatUsed(i)) && WarpzoneSeatCompanyOf(i) == c) WarpzoneSeatSetCompanyOf(i, COMPANY_SPECTATOR);
			}
			_idle_to_ai[c] = true;
			Command<CMD_COMPANY_CTRL>::Post(CCA_WARPZONE_TO_AI, c, CRR_NONE, INVALID_CLIENT_ID);
		}
		WarpzoneBotSetLevel(c, level);
	} else if (k == "set_ai_shared") {
		WarpzoneBotSetLevel(seat(a), -1);
	} else if (k == "set_ai_all") {
		WarpzoneBotSetLevelAll(a.value("level", _warpzone_bot_level));
	} else if (k == "add_seat") {
		const json &control = a.contains("control") ? a["control"] : json("idle");
		if (control.is_object() && control.contains("ai")) {
			if (!WarpzoneBotNewCompany(control["ai"].value("level", -1))) Toast(GetString(STR_WARPZONE_WARP_NO_COMPANY));
		} else {
			NewLocalCompany(-1);
		}
	} else if (k == "remove_seat") {
		RemoveCompany(seat(a));
	} else if (k == "set_when_idle") {
		_idle_to_ai[seat(a)] = a.value("when", "") == "ai";
	} else {
		Debug(misc, 1, "[warpzone] warp menu: seat command {} not carried out", k);
	}
}

static void Action(const json &act)
{
	if (act.is_string()) {
		if (act.get<std::string>() == "invite") {
			/* Friends, watching and joining are in the Friends window: the menu makes room for it. */
			wz_warpui_input(_ui, "keyboard", "start", 1);
			ShowWarpzoneFriends();
		}
		return;
	}
	if (!act.is_object() || act.empty()) return;
	const std::string &k = act.begin().key();
	const json &a = act.begin().value();
	if (k == "seat") {
		SeatCommand(a);
	} else if (k == "give_figure") {
		NewLocalCompany(a.value("player", 0));
	} else if (k == "assign_input") {
		/* Our keyboard is the first seat's: an account picked for it becomes the seat's account. */
		const json &h = a.contains("holder") ? a["holder"] : json();
		if (a.value("input", "") == "keyboard" && h.is_object() && h.contains("account")) {
			WarpzoneSelectAccount(h["account"].get<std::string>());
		} else {
			Toast(GetString(STR_WARPZONE_WARP_USE_PLAYER_ROW));
		}
	} else if (k == "new_account" || k == "link_code" || k == "ask_main" || k == "switch_main" || k == "remap") {
		Toast(GetString(STR_WARPZONE_WARP_USE_PLAYER_ROW));
	}
}

static void SetFigure(CompanyID c, const std::string &id, const std::string &value)
{
	if (id != "colour" || !Company::IsValidID(c)) return;
	int v = -1;
	std::from_chars(value.data(), value.data() + value.size(), v);
	if (v < 0 || v >= COLOUR_END) return;
	if (_networking && c != _local_company) return;
	Backup<CompanyID> cur(_current_company, c);
	Command<CMD_SET_COMPANY_COLOUR>::Post(LS_DEFAULT, true, static_cast<Colours>(v));
	cur.Restore();
	if (c == WarpzoneSeatCompanyOf(0)) _settings_client.gui.starting_colour = static_cast<Colours>(v);
}

static void Warp(const std::string &to)
{
	json players = json::array({{{"account", WarpzoneCurrentAccount().empty() ? "primary" : WarpzoneCurrentAccount()}, {"device", "keyboard"}, {"seat", 0}}});
	std::string inputs = _launch.contains("inputs") ? _launch["inputs"].dump() : std::string("[]");
	if (wz_warp_switch_with_inputs(GAME_ID, to.c_str(), players.dump().c_str(), nullptr, inputs.c_str()) == 0) {
		Debug(misc, 1, "[warpzone] warp to {}", to);
		_exit_game = true;
		return;
	}
	const char *e = wz_last_error();
	std::string why = e != nullptr ? e : to;
	Debug(misc, 0, "[warpzone] warp to {}: {}", to, why);
	/* The menu has closed for the warp: say it outside and play on. */
	ShowErrorMessage(GetEncodedString(STR_WARPZONE_WARP_FAILED, why), {}, WL_WARNING);
	Pause(false);
}

static void CloseMenu();

/** Carry out everything the model decided. */
static void HandleEvents()
{
	if (_ui == nullptr) return;
	bool changed = false;
	for (;;) {
		std::string s = Buf([](char *b, size_t c) { return wz_warpui_next_event(_ui, b, c); });
		if (s.empty()) break;
		json ev = ParseOr(s);
		Debug(misc, 2, "[warpzone] warp menu event {}", s);
		changed = true;
		if (ev.is_string()) {
			std::string e = ev.get<std::string>();
			if (e == "resume") {
				CloseMenu();
			} else if (e == "restart") {
				int ai = 0;
				for (const Company *c : Company::Iterate()) ai += c->is_ai;
				_settings_newgame.difficulty.max_no_competitors = ai;
				WarpzoneBotsConfigureNewgame();
				CloseMenu();
				StartNewGameWithoutGUI(GENERATE_NEW_SEED);
			} else if (e == "main_menu") {
				CloseMenu();
				_warpzone_warp_mode = false;
				_switch_mode = SM_MENU;
			} else if (e == "quit") {
				CloseMenu();
				WarpzoneRequestExit();
			}
			continue;
		}
		if (!ev.is_object() || ev.empty()) continue;
		const std::string &k = ev.begin().key();
		const json &a = ev.begin().value();
		if (k == "seat") {
			SeatCommand(a);
		} else if (k == "option") {
			if (a.contains("game")) ApplyOption(a["game"].value("id", ""), a["game"].value("value", ""));
			wz_warpui_apply_option(_ui, a.dump().c_str());
		} else if (k == "figure") {
			SetFigure(static_cast<CompanyID>(a.value("seat", 0)), a.value("id", ""), a.value("value", ""));
		} else if (k == "autosave") {
			SaveWarp(a, std::nullopt);
		} else if (k == "save") {
			std::optional<std::string> name;
			if (a.contains("name") && a["name"].is_string()) name = a["name"].get<std::string>();
			if (!SaveWarp(nullptr, name)) Toast(GetString(STR_WARPZONE_WARP_SAVE_FAILED));
		} else if (k == "load") {
			if (LoadWarp(a.value("save", ""))) CloseMenu();
		} else if (k == "rename") {
			wz_warp_saves_rename(Saves(), a.value("save", "").c_str(), a.value("name", "").c_str());
		} else if (k == "delete") {
			wz_warp_saves_delete(Saves(), a.value("save", "").c_str());
		} else if (k == "warp") {
			Warp(a.value("game", ""));
		} else if (k == "action") {
			Action(a);
		} else if (k == "remove_seat") {
			RemoveCompany(static_cast<CompanyID>(a.value("seat", 0)));
		}
	}
	if (changed && _ui != nullptr) Feed(true);
}

/* ---- the window ------------------------------------------------------------------ */

enum WarpzoneWarpWidgets : WidgetID {
	WID_WZW_BODY,
};

static constexpr std::initializer_list<NWidgetPart> _nested_warp_widgets = {
	NWidget(WWT_EMPTY, INVALID_COLOUR, WID_WZW_BODY), SetMinimalSize(320, 180), SetResize(1, 1),
};

static WindowDesc _warp_desc(
	WDP_MANUAL, {}, 0, 0,
	WC_WARPZONE_WARP, WC_NONE,
	WindowDefaultFlag::NoFocus,
	_nested_warp_widgets
);

/** A held direction repeats: first after 320 ms, then every 140 ms. */
struct Repeat {
	std::string intent;
	float left = 0;
};

struct WarpMenuWindow : Window {
	json view;
	struct Hit {
		Rect r;
		json target; ///< For wz_warpui_click; null: none.
		std::string intent; ///< Or an intent to send (cards).
	};
	mutable std::vector<Hit> hits;
	mutable int scroll = 0; ///< First row shown.
	uint refresh_acc = 0;

	WarpMenuWindow() : Window(_warp_desc)
	{
		this->InitNested(0);
		this->FitScreen();
		this->Refresh();
	}

	void FitScreen()
	{
		if (this->width != _screen.width || this->height != _screen.height) ResizeWindow(this, _screen.width - this->width, _screen.height - this->height, false);
		this->left = 0;
		this->top = 0;
	}

	void Refresh()
	{
		if (_ui == nullptr) return;
		this->view = ParseOr(Buf([](char *b, size_t c) { return wz_warpui_view_json(_ui, b, c); }), json::object());
		if (!this->view.value("open", false)) {
			this->Close();
			return;
		}
		this->SetDirty();
	}

	void Close(int data = 0) override
	{
		this->Window::Close(data);
	}

	/* -- drawing -- */

	int Fh() const { return GetCharacterHeight(FS_NORMAL); }
	int Pad() const { return ScaleGUITrad(4); }

	void AddHit(const Rect &r, json target, std::string intent = {}) const
	{
		this->hits.push_back({r, std::move(target), std::move(intent)});
	}

	static TextColour Tc(bool focused, bool enabled, bool dashed)
	{
		if (!enabled || dashed) return focused ? TC_SILVER : TC_GREY;
		return focused ? TC_WHITE : TC_BLACK;
	}

	void DrawButton(const Rect &r, const std::string &text, bool focused, bool enabled, Colours colour = COLOUR_ORANGE, const std::string &glyph = {}) const
	{
		DrawFrameRect(r, colour, focused ? FrameFlags{FrameFlag::Lowered} : FrameFlags{});
		if (focused) GfxFillRect(r.Shrink(ScaleGUITrad(2)), PC_DARK_BLUE, FILLRECT_CHECKER);
		int ty = r.top + (r.Height() - this->Fh()) / 2;
		if (!glyph.empty() && WarpzonePadHintsActive()) {
			WarpzoneDrawGlyphText(glyph, text, r.left + this->Pad(), r.right - this->Pad(), r.top, r.Height(), enabled ? (focused ? TC_WHITE : TC_BLACK) : TC_GREY);
		} else {
			DrawString(r.left + this->Pad(), r.right - this->Pad(), ty, text, enabled ? (focused ? TC_WHITE : TC_BLACK) : TC_GREY, SA_HOR_CENTER);
		}
	}

	/** One cell of a row: what it is decides how it looks. */
	void DrawCell(const Rect &r, const json &cell, int row, int index, bool show_focus) const
	{
		std::string kind = cell.value("kind", "");
		std::string label = cell.value("label", "");
		std::string detail = cell.value("detail", "");
		bool focused = show_focus && cell.value("focused", false);
		bool enabled = cell.value("enabled", true);
		bool dashed = cell.value("dashed", false);
		json click = {{"row", row}, {"cell", index}};

		if (kind == "value" || kind == "ai_count" || kind == "ai_all") {
			if (focused) GfxFillRect(r, PC_DARK_BLUE);
			int mid = r.left + r.Width() / 2;
			int ty = r.top + (r.Height() - this->Fh()) / 2;
			DrawString(r.left + this->Pad(), mid - this->Pad(), ty, label, Tc(focused, enabled, false));
			int aw = GetStringBoundingBox("‹").width + 2 * this->Pad();
			Rect lr{mid, r.top, mid + aw, r.bottom};
			Rect rr{r.right - aw, r.top, r.right, r.bottom};
			Rect vr{lr.right, r.top, rr.left, r.bottom};
			DrawString(lr.left, lr.right, ty, "‹", focused ? TC_WHITE : TC_ORANGE, SA_HOR_CENTER);
			DrawString(rr.left, rr.right, ty, "›", focused ? TC_WHITE : TC_ORANGE, SA_HOR_CENTER);
			DrawString(vr.left, vr.right, ty, detail, focused ? TC_YELLOW : TC_DARK_BLUE, SA_HOR_CENTER);
			this->AddHit(lr, {{"step", {{"row", row}, {"forward", false}}}});
			this->AddHit(rr, {{"step", {{"row", row}, {"forward", true}}}});
			this->AddHit(vr, click);
			this->AddHit(r, click);
			return;
		}
		if (kind == "submenu") {
			if (focused) GfxFillRect(r, PC_DARK_BLUE);
			GfxFillRect(r.left, r.top + 1, r.left + ScaleGUITrad(4), r.bottom - 1, PC_ORANGE);
			int ty = r.top + (r.Height() - this->Fh()) / 2;
			std::string more = GetString(STR_WARPZONE_WARP_SUBMENU);
			int mw = GetStringBoundingBox(more).width + 2 * this->Pad();
			DrawString(r.left + ScaleGUITrad(10), r.right - mw - this->Pad(), ty, label, Tc(focused, enabled, false));
			DrawString(r.left, r.right - mw - this->Pad(), ty, detail, focused ? TC_YELLOW : TC_DARK_BLUE, SA_RIGHT);
			Rect br{r.right - mw, r.top + ScaleGUITrad(2), r.right - ScaleGUITrad(2), r.bottom - ScaleGUITrad(2)};
			DrawFrameRect(br, COLOUR_ORANGE, {});
			DrawString(br.left, br.right, br.top + (br.Height() - this->Fh()) / 2, more, TC_BLACK, SA_HOR_CENTER);
			this->AddHit(r, click);
			return;
		}
		if (kind == "up") {
			if (focused) GfxFillRect(r, PC_DARK_BLUE);
			DrawString(r.left + this->Pad(), r.right, r.top + (r.Height() - this->Fh()) / 2, label, Tc(focused, enabled, false));
			this->AddHit(r, click);
			return;
		}
		if (kind == "chain" || kind == "load" || kind == "free_slots" || kind == "hidden_cover" || kind == "cover") {
			/* A box with a name and a second line. */
			Colours c = kind == "cover" ? COLOUR_ORANGE : (kind == "hidden_cover" ? COLOUR_GREY : COLOUR_GREY);
			if (dashed) {
				DrawFrameRect(r, COLOUR_GREY, {FrameFlag::BorderOnly});
			} else {
				DrawFrameRect(r, c, {});
			}
			if (focused) GfxFillRect(r.Shrink(ScaleGUITrad(2)), PC_DARK_BLUE);
			int lines = detail.empty() ? 1 : 2;
			int ty = r.top + (r.Height() - lines * this->Fh()) / 2;
			DrawString(r.left + this->Pad(), r.right - this->Pad(), ty, label, Tc(focused, enabled, dashed), kind == "cover" || kind == "hidden_cover" ? SA_HOR_CENTER : SA_LEFT);
			if (!detail.empty()) DrawString(r.left + this->Pad(), r.right - this->Pad(), ty + this->Fh(), detail, focused ? TC_LIGHT_BLUE : (dashed ? TC_GREY : TC_DARK_BLUE), kind == "cover" || kind == "hidden_cover" ? SA_HOR_CENTER : SA_LEFT);
			if (enabled) this->AddHit(r, click);
			return;
		}
		if (kind == "name_field") {
			DrawFrameRect(r, COLOUR_GREY, {FrameFlag::Lowered, FrameFlag::Darkened});
			if (focused) GfxFillRect(r.Shrink(ScaleGUITrad(2)), PC_DARK_BLUE);
			bool empty = label.empty();
			DrawString(r.left + this->Pad(), r.right - this->Pad(), r.top + (r.Height() - this->Fh()) / 2, empty ? detail : label + (focused ? "_" : ""), empty ? TC_GREY : TC_WHITE);
			this->AddHit(r, click);
			return;
		}
		/* Everything else is a button: + Player, Save, Rename, Delete, hidden toggle ... */
		this->DrawButton(r, label, focused, enabled, kind == "delete" ? COLOUR_RED : COLOUR_ORANGE);
		if (enabled) this->AddHit(r, click);
	}

	/** Column widths of a row, as fractions. */
	static std::vector<int> Split(const json &row, int width)
	{
		size_t n = row["cells"].size();
		std::vector<int> w;
		if (n == 0) return w;
		std::string first = row["cells"][0].value("kind", "");
		std::vector<int> pct;
		if (first == "load" && n == 3) pct = {60, 20, 20};
		else if (first == "name_field" && n == 2) pct = {70, 30};
		else if (first == "chain" && n == 3) pct = {30, 35, 35};
		if (pct.empty()) pct.assign(n, 100 / static_cast<int>(n));
		for (size_t i = 0; i < n; i++) w.push_back(width * pct[i] / 100);
		return w;
	}

	int RowHeight(const json &row) const
	{
		bool two = false;
		for (const json &c : row["cells"]) {
			std::string k = c.value("kind", "");
			if ((k == "chain" || k == "load" || k == "cover" || k == "hidden_cover" || k == "free_slots") && !c.value("detail", "").empty()) two = true;
		}
		return (two ? 2 * this->Fh() : this->Fh()) + 2 * this->Pad() + ScaleGUITrad(2);
	}

	void DrawRows(const Rect &area) const
	{
		const json &rows = this->view["rows"];
		bool show_focus = this->view.value("show_focus", true);
		int n = static_cast<int>(rows.size());
		int focus_row = -1;
		for (int i = 0; i < n; i++) {
			for (const json &c : rows[i]["cells"]) {
				if (c.value("focused", false)) focus_row = i;
			}
		}
		/* Keep the focused row in sight. */
		auto height_of = [&](int i) { return this->RowHeight(rows[i]) + (rows[i].value("heading", "").empty() ? 0 : this->Fh() + this->Pad()); };
		if (focus_row >= 0) {
			if (focus_row < this->scroll) this->scroll = focus_row;
			for (;;) {
				int h = 0;
				for (int i = this->scroll; i <= focus_row; i++) h += height_of(i);
				if (h <= area.Height() || this->scroll >= focus_row) break;
				this->scroll++;
			}
		}
		this->scroll = std::clamp(this->scroll, 0, std::max(0, n - 1));
		int y = area.top;
		for (int i = this->scroll; i < n; i++) {
			const json &row = rows[i];
			int h = height_of(i);
			if (y + h > area.bottom + 1) break;
			std::string heading = row.value("heading", "");
			if (!heading.empty()) {
				DrawString(area.left, area.right, y + this->Pad() / 2, heading, TC_GOLD);
				y += this->Fh() + this->Pad();
			}
			int rh = this->RowHeight(row);
			std::vector<int> w = Split(row, area.Width());
			int x = area.left;
			for (size_t c = 0; c < w.size(); c++) {
				Rect r{x + 1, y + 1, x + w[c] - 2, y + rh - 2};
				this->DrawCell(r, row["cells"][c], i, static_cast<int>(c), show_focus);
				x += w[c];
			}
			y += rh;
		}
		if (this->scroll > 0) DrawString(area.left, area.right, area.top - this->Fh(), "...", TC_ORANGE, SA_RIGHT);
	}

	void DrawDialog(const Rect &m) const
	{
		const json &d = this->view["dialog"];
		const json &choices = d["choices"];
		int fh = this->Fh(), pad = this->Pad();
		int w = m.Width() * 6 / 10;
		int text_h = d.value("text", "").empty() ? 0 : GetStringHeight(d.value("text", ""), w - 4 * pad) + pad;
		int table_h = static_cast<int>(d["table"].size()) * (fh + pad);
		int bh = fh + 3 * pad;
		int h = fh * 2 + 3 * pad + text_h + table_h + static_cast<int>(choices.size() + 1) * (bh + pad);
		h = std::min(h, m.Height() - 2 * pad);
		Rect r{m.left + (m.Width() - w) / 2, m.top + (m.Height() - h) / 2, 0, 0};
		r.right = r.left + w;
		r.bottom = r.top + h;
		GfxFillRect(m, PC_BLACK, FILLRECT_CHECKER);
		DrawFrameRect(r, COLOUR_BROWN, {});
		int y = r.top + pad;
		DrawString(r.left + pad, r.right - pad, y, d.value("title", ""), TC_WHITE, SA_HOR_CENTER, false, FS_LARGE);
		y += GetCharacterHeight(FS_LARGE) + pad;
		if (text_h > 0) y = DrawStringMultiLine(r.left + 2 * pad, r.right - 2 * pad, y, r.bottom, d.value("text", ""), TC_WHITE, SA_HOR_CENTER) + pad;
		for (const json &t : d["table"]) {
			int cw = (w - 2 * pad) / 3;
			for (int c = 0; c < 3; c++) DrawString(r.left + pad + c * cw, r.left + pad + (c + 1) * cw, y, t[c].get<std::string>(), c == 0 ? TC_GOLD : TC_WHITE);
			y += fh + pad;
		}
		int selected = d.value("selected", 0);
		for (size_t i = 0; i < choices.size() && y + bh < r.bottom; i++) {
			const json &c = choices[i];
			Rect br{r.left + 2 * pad, y, r.right - 2 * pad, y + bh};
			std::string label = c.value("label", "");
			if (c.value("current", false)) label = "» " + label;
			if (!c.value("detail", "").empty()) label += " · " + c.value("detail", "");
			this->DrawButton(br, label, static_cast<int>(i) == selected, c.value("enabled", true));
			if (c.value("enabled", true)) this->AddHit(br, {{"choice", i}});
			y += bh + pad;
		}
		Rect cr{r.left + 2 * pad, y, r.right - 2 * pad, std::min(y + bh, r.bottom - pad)};
		this->DrawButton(cr, d.value("cancel", "Cancel"), false, true, COLOUR_GREY, "east");
		this->AddHit(cr, {{"choice", nullptr}});
	}

	void DrawList(const Rect &m) const
	{
		const json &l = this->view["list"];
		const json &items = l["items"];
		int fh = this->Fh(), pad = this->Pad();
		int rh = fh + 2 * pad;
		int w = m.Width() * 5 / 10;
		int visible = std::max(1, (m.Height() - 3 * rh) / rh);
		int n = static_cast<int>(items.size());
		int h = std::min(n, visible) * rh + 3 * rh;
		Rect r{m.left + (m.Width() - w) / 2, m.top + (m.Height() - h) / 2, 0, 0};
		r.right = r.left + w;
		r.bottom = r.top + h;
		GfxFillRect(m, PC_BLACK, FILLRECT_CHECKER);
		DrawFrameRect(r, COLOUR_BROWN, {});
		DrawString(r.left + pad, r.right - pad, r.top + pad, l.value("title", ""), TC_WHITE, SA_HOR_CENTER);
		int sel = l.value("selected", 0);
		int first = std::clamp(sel - visible / 2, 0, std::max(0, n - visible));
		int y = r.top + rh;
		for (int i = first; i < n && i < first + visible; i++) {
			const json &it = items[i];
			std::string label = it[0].get<std::string>();
			bool taken = it[1].get<bool>(), current = it[2].get<bool>();
			Rect ir{r.left + pad, y, r.right - pad, y + rh - 1};
			if (i == sel) GfxFillRect(ir, PC_DARK_BLUE);
			if (current) label = "» " + label;
			if (taken) label += " · " + GetString(STR_WARPZONE_WARP_TAKEN);
			DrawString(ir.left + pad, ir.right - pad, y + pad, label, taken ? TC_GREY : (i == sel ? TC_WHITE : TC_BLACK));
			if (!taken) this->AddHit(ir, {{"choice", i}});
			y += rh;
		}
		Rect cr{r.left + 2 * pad, r.bottom - rh - pad / 2, r.right - 2 * pad, r.bottom - pad};
		this->DrawButton(cr, l.value("cancel", "Cancel"), false, true, COLOUR_GREY, "east");
		this->AddHit(cr, {{"choice", nullptr}});
	}

	void DrawKeyboard(const Rect &m) const
	{
		const json &k = this->view["keyboard"];
		const json &rows = k["rows"];
		int fh = this->Fh(), pad = this->Pad();
		int kh = fh + 2 * pad;
		int h = static_cast<int>(rows.size() + 1) * (kh + pad) + 2 * pad;
		Rect r{m.left + m.Width() / 8, m.bottom - h - pad, m.right - m.Width() / 8, m.bottom - pad};
		DrawFrameRect(r, COLOUR_BROWN, {});
		Rect tr{r.left + pad, r.top + pad, r.right - pad, r.top + pad + kh};
		DrawFrameRect(tr, COLOUR_GREY, {FrameFlag::Lowered, FrameFlag::Darkened});
		DrawString(tr.left + pad, tr.right - pad, tr.top + pad, k.value("text", "") + "_", TC_WHITE);
		int cy = k["cursor"][0].get<int>(), cx = k["cursor"][1].get<int>();
		bool upper = k.value("upper", false);
		int y = tr.bottom + pad;
		for (size_t ri = 0; ri < rows.size(); ri++) {
			const json &row = rows[ri];
			int n = static_cast<int>(row.size());
			int kw = (r.Width() - 2 * pad) / std::max(n, 1);
			for (int i = 0; i < n; i++) {
				const json &key = row[i];
				std::string label;
				if (key.is_object() && key.contains("char")) {
					label = key["char"].get<std::string>();
					if (upper) std::transform(label.begin(), label.end(), label.begin(), [](char c) { return static_cast<char>(std::toupper(static_cast<unsigned char>(c))); });
				} else if (key.is_string()) {
					std::string s = key.get<std::string>();
					label = s == "shift" ? "Shift" : s == "space" ? "Space" : s == "backspace" ? "<-" : GetString(STR_WARPZONE_WARP_OSK_DONE);
				}
				Rect kr{r.left + pad + i * kw, y, r.left + pad + (i + 1) * kw - 2, y + kh};
				this->DrawButton(kr, label, static_cast<int>(ri) == cy && i == cx, true);
			}
			y += kh + pad;
		}
	}

	void DrawCards(const Rect &m) const
	{
		const json &cv = this->view["cards"];
		const json &cards = cv["cards"];
		int fh = this->Fh(), pad = this->Pad();
		Rect back{m.left + pad, m.top + pad, m.left + pad + static_cast<int>(GetStringBoundingBox(cv.value("back", "")).width) + 4 * pad, m.top + pad + fh + 2 * pad};
		this->DrawButton(back, cv.value("back", ""), false, true);
		this->AddHit(back, nullptr, "start");
		int x0 = back.right + 2 * pad;
		for (const json &cur : cv["cursors"]) {
			std::string tag = fmt::format("P{} {}", cur.value("number", 0), cur.value("label", ""));
			std::string st = cur.value("state", "");
			if (st == "done") tag += " »";
			DrawString(x0, m.right, m.top + 2 * pad, tag, st == "editing" ? TC_WHITE : TC_GREY);
			x0 += GetStringBoundingBox(tag).width + 3 * pad;
		}
		Rect area{m.left + pad, back.bottom + pad, m.right - pad, m.bottom - pad};
		uint32_t cols = 1, rows = 1;
		wz_warpui_fit_grid(static_cast<uint32_t>(cards.size()), static_cast<float>(area.Width()), static_cast<float>(area.Height()), 0.5f, &cols, &rows);
		cols = std::max<uint32_t>(cols, 1);
		rows = std::max<uint32_t>(rows, 1);
		int cw = area.Width() / static_cast<int>(cols), ch = area.Height() / static_cast<int>(rows);
		for (size_t i = 0; i < cards.size(); i++) {
			const json &card = cards[i];
			int col = static_cast<int>(i % cols), row = static_cast<int>(i / cols);
			Rect r{area.left + col * cw + 1, area.top + row * ch + 1, area.left + (col + 1) * cw - 2, area.top + (row + 1) * ch - 2};
			DrawFrameRect(r, card.value("done", false) ? COLOUR_GREY : COLOUR_BROWN, {});
			int y = r.top + pad;
			uint32_t seat = card.value("seat", 0U);
			if (Company::IsValidID(seat)) {
				const Company *c = Company::Get(seat);
				GfxFillRect(r.left + pad, y, r.left + pad + fh, y + fh, GetColourGradient(c->colour, SHADE_NORMAL));
			}
			DrawString(r.left + 2 * pad + fh, r.right - pad, y, card.value("title", ""), TC_WHITE);
			y += fh + pad / 2;
			DrawString(r.left + pad, r.right - pad, y, card.value("controller", ""), TC_GOLD);
			y += fh + pad;
			const json &crows = card["rows"];
			for (size_t ri = 0; ri < crows.size() && y + fh < r.bottom; ri++) {
				const json &cr = crows[ri];
				if (cr["row"] == "header") continue;
				bool here = false;
				for (const json &cur : cv["cursors"]) here |= cur.value("seat", 0U) == seat && cur.value("row", 0U) == ri;
				Rect rr{r.left + pad, y, r.right - pad, y + fh + pad};
				if (here) GfxFillRect(rr, PC_DARK_BLUE);
				int indent = cr.value("depth", 0) * 2 * pad;
				std::string label = cr.value("label", "");
				if (cr.contains("open")) label = (cr["open"].get<bool>() ? "- " : "+ ") + label;
				DrawString(rr.left + indent, rr.right, y + pad / 2, label, here ? TC_WHITE : TC_BLACK);
				DrawString(rr.left, rr.right, y + pad / 2, cr.value("value", ""), here ? TC_YELLOW : TC_DARK_BLUE, SA_RIGHT);
				y += fh + pad;
			}
			if (card.contains("list")) {
				const json &l = card["list"];
				int sel = l.value("selected", 0);
				for (size_t li = 0; li < l["items"].size() && y + fh < r.bottom; li++) {
					const json &it = l["items"][li];
					std::string label = it[0].get<std::string>();
					if (it[2].get<bool>()) label = "» " + label;
					Rect lr{r.left + 3 * pad, y, r.right - pad, y + fh + pad / 2};
					if (static_cast<int>(li) == sel) GfxFillRect(lr, PC_DARK_BLUE);
					DrawString(lr.left + pad, lr.right, y, label, it[1].get<bool>() ? TC_GREY : (static_cast<int>(li) == sel ? TC_WHITE : TC_BLACK));
					y += fh + pad / 2;
				}
			}
		}
	}

	void DrawWidget(const Rect &screen, WidgetID) const override
	{
		this->hits.clear();
		if (!this->view.is_object()) return;
		int fh = this->Fh(), pad = this->Pad();
		GfxFillRect(screen, PC_BLACK, FILLRECT_CHECKER);
		/* The menu: a 16:9 box over the game. */
		int margin = ScaleGUITrad(8);
		int w = std::min(screen.Width() - 2 * margin, (screen.Height() - 2 * margin) * 16 / 9);
		int h = std::min(screen.Height() - 2 * margin, w * 9 / 16);
		Rect m{screen.left + (screen.Width() - w) / 2, screen.top + (screen.Height() - h) / 2, 0, 0};
		m.right = m.left + w;
		m.bottom = m.top + h;
		DrawFrameRect(m, COLOUR_BROWN, {});
		Rect in = m.Shrink(pad);

		if (this->view.contains("cards") && !this->view["cards"].is_null()) {
			this->DrawCards(in);
			return;
		}

		bool compact = h < 24 * fh;
		/* Tabs, with their mini summaries unless the picture is small. */
		const json &tabs = this->view["tabs"];
		int th = compact ? fh + 2 * pad : 2 * fh + 3 * pad;
		bool pad_mode = WarpzonePadHintsActive();
		int glyph_w = pad_mode ? fh * 2 : 0;
		int tw = tabs.empty() ? 0 : (in.Width() - 2 * glyph_w) / static_cast<int>(tabs.size());
		if (pad_mode) {
			WarpzoneDrawGlyphText("lb", "", in.left, in.left + glyph_w, in.top, th, TC_WHITE);
			WarpzoneDrawGlyphText("rb", "", in.right - glyph_w, in.right, in.top, th, TC_WHITE);
		}
		for (size_t i = 0; i < tabs.size(); i++) {
			const json &t = tabs[i];
			bool active = t.value("active", false);
			Rect r{in.left + glyph_w + static_cast<int>(i) * tw, in.top, in.left + glyph_w + static_cast<int>(i + 1) * tw - 2, in.top + th};
			DrawFrameRect(r, active ? COLOUR_YELLOW : COLOUR_ORANGE, active ? FrameFlags{FrameFlag::Lowered} : FrameFlags{});
			DrawString(r.left + pad, r.right - pad, r.top + pad, t.value("title", ""), TC_BLACK, SA_HOR_CENTER);
			if (!compact) DrawString(r.left + pad, r.right - pad, r.top + pad + fh, t.value("summary", ""), TC_DARK_BLUE, SA_HOR_CENTER);
			this->AddHit(r, {{"tab", t.value("tab", "")}});
		}
		int y = in.top + th + pad;

		/* Footer and hint line at the bottom. */
		int fbh = fh + 3 * pad;
		Rect footer{in.left, in.bottom - fbh, in.right, in.bottom};
		static const json no_hints = json::array();
		const json &hints = WarpzonePadHintsActive() ? this->view["hints"] : no_hints;
		Rect hint_line{in.left, footer.top - (hints.empty() ? 0 : fh + 2 * pad), in.right, footer.top - pad};
		std::string help;
		for (const json &row : this->view["rows"]) {
			for (const json &c : row["cells"]) {
				if (c.value("focused", false) && !row.value("help", "").empty()) help = row.value("help", "");
			}
		}
		int help_h = help.empty() ? 0 : fh + pad;

		const json &path = this->view["path"];
		if (!path.empty()) {
			std::string p;
			for (const json &s : path) p += (p.empty() ? "" : " › ") + s.get<std::string>();
			DrawString(in.left + pad, in.right, y, p, TC_GOLD);
			y += fh + pad;
		}
		Rect content{in.left, y, in.right, hint_line.top - help_h - pad};
		DrawFrameRect(content, COLOUR_GREY, {FrameFlag::Lowered});
		Rect rows_area = content.Shrink(pad);
		if (this->view["rows"].empty() && this->view.value("tab", "") == "switch") {
			DrawString(rows_area.left, rows_area.right, rows_area.top + pad, STR_WARPZONE_WARP_NO_GAMES, TC_BLACK, SA_HOR_CENTER);
		}
		this->DrawRows(rows_area);
		if (!help.empty()) DrawString(in.left + pad, in.right - pad, content.bottom + pad / 2, help, TC_LIGHT_BLUE);

		/* Hints: glyph + text, controller mode only. */
		int hx = in.left + pad;
		for (const json &hnt : hints) {
			std::string g = hnt[0].get<std::string>(), t = hnt[1].get<std::string>();
			int hw = GetStringBoundingBox(t).width + fh * 2 + 3 * pad;
			WarpzoneDrawGlyphText(g, t, hx, hx + hw, hint_line.top, hint_line.Height(), TC_WHITE);
			hx += hw;
		}

		const json &foot = this->view["footer"];
		int n = static_cast<int>(foot.size());
		for (int i = 0; i < n; i++) {
			const json &f = foot[i];
			std::string action = f.value("action", "");
			Rect r{in.left + i * in.Width() / n + 1, footer.top, in.left + (i + 1) * in.Width() / n - 2, footer.bottom};
			Colours c = action == "resume" ? COLOUR_GREEN : (action == "quit" ? COLOUR_RED : COLOUR_ORANGE);
			this->DrawButton(r, f.value("label", ""), false, true, c, f.value("glyph", ""));
			this->AddHit(r, {{"footer", action}});
		}

		/* Overlays: dialog, value list, keyboard, toast. */
		if (!this->view["dialog"].is_null()) this->DrawDialog(m);
		if (!this->view["list"].is_null()) this->DrawList(m);
		if (!this->view["keyboard"].is_null()) this->DrawKeyboard(m);
		std::string toast = this->view["toast"].is_string() ? this->view["toast"].get<std::string>() : std::string{};
		if (!toast.empty()) {
			int tw2 = std::min(m.Width() - 4 * pad, static_cast<int>(GetStringBoundingBox(toast).width) + 6 * pad);
			Rect r{m.left + (m.Width() - tw2) / 2, footer.top - fh - 5 * pad, 0, 0};
			r.right = r.left + tw2;
			r.bottom = r.top + fh + 2 * pad;
			DrawFrameRect(r, COLOUR_DARK_BLUE, {});
			DrawString(r.left + pad, r.right - pad, r.top + pad, toast, TC_WHITE, SA_HOR_CENTER);
		}
	}

	/* -- input -- */

	void Input(const std::string &controller, const std::string &intent, int source)
	{
		if (_ui == nullptr) return;
		wz_warpui_input(_ui, controller.c_str(), intent.c_str(), source);
		HandleEvents();
		if (FindWindowById(WC_WARPZONE_WARP, 0) == this) this->Refresh();
	}

	void OnClick(Point pt, WidgetID, int) override
	{
		if (_ui == nullptr) return;
		int x = pt.x, y = pt.y; // widget rects are drawn relative to the window
		for (auto it = this->hits.rbegin(); it != this->hits.rend(); ++it) {
			if (x < it->r.left || x > it->r.right || y < it->r.top || y > it->r.bottom) continue;
			if (!it->intent.empty()) {
				this->Input("mouse", it->intent, 2);
				return;
			}
			if (it->target.is_null()) return;
			wz_warpui_click(_ui, it->target.dump().c_str());
			HandleEvents();
			if (FindWindowById(WC_WARPZONE_WARP, 0) == this) this->Refresh();
			return;
		}
	}

	bool Typing() const
	{
		if (!this->view["keyboard"].is_null()) return true;
		for (const json &row : this->view["rows"]) {
			for (const json &c : row["cells"]) {
				if (c.value("focused", false) && c.value("kind", "") == "name_field") return true;
			}
		}
		return false;
	}

	EventState OnKeyPress(char32_t key, uint16_t keycode) override
	{
		if (_ui == nullptr) return ES_NOT_HANDLED;
		bool typing = this->Typing();
		switch (keycode) {
			case WKC_UP: this->Input("keyboard", "up", 1); return ES_HANDLED;
			case WKC_DOWN: this->Input("keyboard", "down", 1); return ES_HANDLED;
			case WKC_LEFT: this->Input("keyboard", "left", 1); return ES_HANDLED;
			case WKC_RIGHT: this->Input("keyboard", "right", 1); return ES_HANDLED;
			case WKC_RETURN: case WKC_NUM_ENTER: this->Input("keyboard", "accept", 1); return ES_HANDLED;
			case WKC_ESC: this->Input("keyboard", "back", 1); return ES_HANDLED;
			case WKC_BACKSPACE:
				if (typing) {
					wz_warpui_backspace(_ui);
					HandleEvents();
					this->Refresh();
				}
				return ES_HANDLED;
			default: break;
		}
		if (key >= 0x20) {
			if (typing) {
				auto [buf, n] = EncodeUtf8(key);
				wz_warpui_type_text(_ui, std::string(buf, n).c_str());
				HandleEvents();
				this->Refresh();
				return ES_HANDLED;
			}
			if (key == 'q' || key == 'Q') {
				this->Input("keyboard", "prev_tab", 1);
				return ES_HANDLED;
			}
			if (key == 'e' || key == 'E') {
				this->Input("keyboard", "next_tab", 1);
				return ES_HANDLED;
			}
			if (key == ' ') {
				this->Input("keyboard", "accept", 1);
				return ES_HANDLED;
			}
		}
		return ES_HANDLED; // the menu owns the keyboard while it is open
	}

	void OnRealtimeTick(uint delta_ms) override
	{
		this->FitScreen();
		if (_ui == nullptr) return;
		wz_warpui_tick(_ui, delta_ms);
		HandleEvents();
		this->refresh_acc += delta_ms;
		if (this->refresh_acc >= 500) {
			this->refresh_acc = 0;
			Feed(false);
		}
		if (FindWindowById(WC_WARPZONE_WARP, 0) == this) this->Refresh();
	}
};

static void CloseMenu()
{
	CloseWindowById(WC_WARPZONE_WARP, 0);
}

void WarpzoneShowWarpMenu(const char *tab)
{
	if (_game_mode != GM_NORMAL || Ui() == nullptr) return;
	Feed(true);
	if (!wz_warpui_is_open(_ui)) {
		wz_warpui_open(_ui, _warpzone_active_seat, tab);
		HandleEvents();
	}
	if (FindWindowById(WC_WARPZONE_WARP, 0) == nullptr) new WarpMenuWindow();
}

bool WarpzoneWarpMenuOpen()
{
	return FindWindowById(WC_WARPZONE_WARP, 0) != nullptr;
}

/* Controller buttons (warpzone_pad.cpp's PadButton order). */
enum : uint8_t { B_SOUTH, B_EAST, B_WEST, B_NORTH, B_LB, B_RB, B_VIEW, B_MENU, B_LS, B_RS, B_UP, B_DOWN, B_LEFT, B_RIGHT };

static std::array<Repeat, WARPZONE_MAX_SEATS> _repeat;

void WarpzoneWarpMenuPad(int pad, uint32_t pressed, uint32_t held, float lx, float ly, float dt)
{
	WarpMenuWindow *w = dynamic_cast<WarpMenuWindow *>(FindWindowById(WC_WARPZONE_WARP, 0));
	if (w == nullptr || pad < 0 || pad >= WARPZONE_MAX_SEATS) return;
	std::string key = fmt::format("pad:{}", pad);
	static const std::pair<uint8_t, const char *> BUTTONS[] = {
		{B_SOUTH, "accept"}, {B_EAST, "back"}, {B_WEST, "restart"}, {B_NORTH, "main_menu"},
		{B_LB, "prev_tab"}, {B_RB, "next_tab"}, {B_VIEW, "view"}, {B_MENU, "start"},
	};
	for (const auto &[bit, intent] : BUTTONS) {
		if (HasBit(pressed, bit)) {
			w->Input(key, intent, 0);
			if (FindWindowById(WC_WARPZONE_WARP, 0) != w) return;
		}
	}
	/* D-pad and left stick, with repeat. */
	std::string dir;
	if (HasBit(held, B_UP) || ly < -0.6f) dir = "up";
	else if (HasBit(held, B_DOWN) || ly > 0.6f) dir = "down";
	else if (HasBit(held, B_LEFT) || lx < -0.6f) dir = "left";
	else if (HasBit(held, B_RIGHT) || lx > 0.6f) dir = "right";
	Repeat &r = _repeat[pad];
	if (dir.empty()) {
		r.intent.clear();
		return;
	}
	if (dir != r.intent) {
		r.intent = dir;
		r.left = 0.32f;
		w->Input(key, dir, 0);
		return;
	}
	r.left -= dt;
	if (r.left <= 0) {
		r.left = 0.14f;
		w->Input(key, dir, 0);
	}
}

void WarpzoneWarpDevicesChanged()
{
	if (!_warpzone_warp_mode || _game_mode != GM_NORMAL) return;
	if (WarpzoneWarpMenuOpen()) {
		Feed(false);
		return;
	}
	WarpzoneShowWarpMenu("players");
}

void WarpzoneWarpGameStarted()
{
	_menu_paused = false;
	_idle_to_ai.clear();
	for (const Company *c : Company::Iterate()) _idle_to_ai[c->index] = c->is_ai;
	if (_ui != nullptr && wz_warpui_is_open(_ui)) {
		/* A load or restart from the menu: it is closed now. */
		wz_warpui_input(_ui, "keyboard", "start", 1);
		std::string s;
		while (!(s = Buf([](char *b, size_t c) { return wz_warpui_next_event(_ui, b, c); })).empty()) {}
	}
}

#endif /* WITH_WARPZONE_KIT */

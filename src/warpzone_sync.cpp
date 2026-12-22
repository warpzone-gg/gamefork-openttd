/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/**
 * @file warpzone_sync.cpp Warpzone build: what follows the player's account.
 *
 * Sync (libwarpzone wz_sync_*, per account of seat 1):
 *   - on start and after an account switch the store is fetched on the
 *     network thread; newer remote progress/settings ask "Use the newer
 *     progress from <device>?" (Use newer / Keep mine / Always newest);
 *   - key "progress": games played, time played, best company value and
 *     performance rating; key "settings": a few interface settings (queued
 *     at once, no prompt);
 *   - when a game ends (back to the menu, or quit) the session's savegames
 *     (manual saves written during it and the newest autosave) are stored as
 *     blobs, then "Upload your progress?" (Upload / Not now / Always);
 *   - the load dialog lists the account's saves from other computers
 *     ("(cloud)"); picking one downloads it into the account's save folder.
 * Leaderboards (descriptor [[leaderboards]]): company-value, performance
 * (score, seasonal), goals.<game script> (count = days until every goal was
 * completed); submitted every in-game year and at the end of a game, only
 * for unmodified play (no NewGRFs, no cheats).
 * Achievements (descriptor [[achievements]]): checked every 2 s of real
 * time, unlocked on the seat's account (offline too), shown as a toast.
 *
 * Blocking libwarpzone calls run on one network thread; their results come
 * back to the game thread through a queue that WarpzoneSyncTick() empties.
 */

#include "stdafx.h"
#include "warpzone_sync.h"
#include "warpzone_replay.h"
#include "warpzone_kit.h"
#include "warpzone_pad.h"
#include "3rdparty/nlohmann/json.hpp"
#include "cheat_type.h"
#include "company_base.h"
#include "company_func.h"
#include "debug.h"
#include "fileio_func.h"
#include "goal_base.h"
#include "newgrf_config.h"
#include "openttd.h"
#include "progress.h"
#include "settings_type.h"
#include "strings_func.h"
#include "vehicle_base.h"
#include "window_func.h"
#include "game/game.hpp"
#include "game/game_info.hpp"
#include "network/network.h"
#include "timer/timer_game_economy.h"
#include "table/strings.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <set>
#include <thread>

#ifdef WITH_WARPZONE_KIT
#	include <warpzone.h>
#endif

#include "safeguards.h"

#ifdef WITH_WARPZONE_KIT

using json = nlohmann::json;

static constexpr const char *WZ_GAME = "transport-tycoon-deluxe";
#ifdef WARPZONE_VERSION
static constexpr const char *WZ_VERSION = WARPZONE_VERSION;
#else
static constexpr const char *WZ_VERSION = "dev";
#endif

static std::string Take(char *s)
{
	if (s == nullptr) return {};
	std::string r(s);
	wz_string_free(s);
	return r;
}

static json ParseOr(const std::string &s, json fallback = nullptr)
{
	if (s.empty()) return fallback;
	try {
		return json::parse(s);
	} catch (const std::exception &) {
		return fallback;
	}
}

/* ---- the network thread -------------------------------------------------- */

static std::mutex _net_mutex;
static std::condition_variable _net_cv;
static std::deque<std::function<void()>> _net_jobs; ///< Run on the network thread.
static std::deque<std::function<void()>> _main_jobs; ///< Results for the game thread.
static std::deque<std::pair<std::string, int64_t>> _scores; ///< Board, value: sent once logged in.
static std::string _net_account; ///< Who the leaderboard client signs in as.
static std::thread _net_thread;
static std::atomic<bool> _net_stop{false};
static std::atomic<bool> _net_busy{false};

static void PostMain(std::function<void()> &&f)
{
	std::lock_guard<std::mutex> lock(_net_mutex);
	_main_jobs.push_back(std::move(f));
}

static void NetThread()
{
	wz_client *client = nullptr;
	std::string client_account;
	bool logged_in = false;
	auto next_create = std::chrono::steady_clock::now();
	auto next_flush = std::chrono::steady_clock::now() + std::chrono::seconds(20);

	while (!_net_stop) {
		std::function<void()> job;
		std::string want_account;
		bool have_scores;
		{
			std::unique_lock<std::mutex> lock(_net_mutex);
			_net_cv.wait_for(lock, std::chrono::milliseconds(client != nullptr ? 100 : 1000), [] { return _net_stop || !_net_jobs.empty(); });
			if (!_net_jobs.empty()) {
				job = std::move(_net_jobs.front());
				_net_jobs.pop_front();
			}
			want_account = _net_account;
			have_scores = !_scores.empty();
		}
		if (_net_stop) break;
		if (job) {
			_net_busy = true;
			job();
			_net_busy = false;
		}

		/* The leaderboard client: only while there is something to send. */
		if (client != nullptr && client_account != want_account) {
			wz_destroy(client);
			client = nullptr;
			logged_in = false;
		}
		auto now = std::chrono::steady_clock::now();
		if (client == nullptr && have_scores && !want_account.empty() && now >= next_create) {
			wz_config cfg{WZ_ABI_VERSION, nullptr, WZ_GAME, WZ_VERSION, nullptr, 0};
			client = want_account == "primary" ? wz_create(&cfg) : wz_create_as(&cfg, want_account.c_str());
			client_account = want_account;
			if (client == nullptr) {
				const char *e = wz_last_error();
				Debug(misc, 1, "[warpzone] leaderboard client: {}", e != nullptr ? e : "?");
				next_create = now + std::chrono::minutes(2);
			}
		}
		if (client != nullptr) {
			wz_poll(client);
			wz_event ev;
			while (wz_next_event(client, &ev)) {
				std::string body = ev.json != nullptr ? ev.json : "{}";
				switch (ev.type) {
					case WZ_EVENT_LOGGED_IN:
						logged_in = !ParseOr(body, json::object()).value("account", json()).is_null();
						Debug(misc, 1, "[warpzone] leaderboard client logged in: {}", logged_in ? "with an account" : "no account yet");
						break;
					case WZ_EVENT_SCORE:
						Debug(misc, 1, "[warpzone] score: {}", body);
						break;
					case WZ_EVENT_ERROR:
						Debug(misc, 1, "[warpzone] server: {}", body);
						break;
					default:
						break;
				}
			}
			if (logged_in) {
				std::lock_guard<std::mutex> lock(_net_mutex);
				for (const auto &[board, value] : _scores) wz_submit_score(client, board.c_str(), value, "stock", nullptr);
				_scores.clear();
			}
		}
		if (now >= next_flush) {
			next_flush = now + std::chrono::minutes(5);
			int left = wz_achievements_flush(WZ_GAME, nullptr);
			Debug(misc, 2, "[warpzone] achievements waiting: {}", left);
		}
	}
	if (client != nullptr) {
		wz_poll(client);
		wz_destroy(client);
	}
}

static void RunOnNet(std::function<void()> &&f)
{
	{
		std::lock_guard<std::mutex> lock(_net_mutex);
		_net_jobs.push_back(std::move(f));
	}
	if (!_net_thread.joinable()) _net_thread = std::thread(NetThread);
	_net_cv.notify_all();
}

static void SubmitScore(const std::string &board, int64_t value)
{
	if (_warpzone_replay_playing) return; // a replay or a watched game scores nothing
	Debug(misc, 1, "[warpzone] leaderboard {}: {}", board, value);
	{
		std::lock_guard<std::mutex> lock(_net_mutex);
		for (auto &s : _scores) {
			if (s.first == board) {
				s.second = value;
				return;
			}
		}
		_scores.emplace_back(board, value);
	}
	if (!_net_thread.joinable()) _net_thread = std::thread(NetThread);
}

/* ---- sync: fetch and the "newer progress" prompt -------------------------- */

static std::string _account; ///< The account whose store is in use.

static json Prefs(const std::string &account)
{
	json st = ParseOr(Take(wz_sync_status(account.c_str(), WZ_GAME)), json::object());
	json p = st.contains("prefs") && st["prefs"].is_object() ? st["prefs"] : json::object();
	if (!p.contains("download")) p["download"] = "ask";
	if (!p.contains("upload")) p["upload"] = "ask";
	return p;
}

static void SetPref(const std::string &account, const char *which, const char *value)
{
	json p = Prefs(account);
	p[which] = value;
	wz_sync_set_prefs(account.c_str(), WZ_GAME, p.dump().c_str());
}

/** Interface settings that follow the player (not the display: that is the machine's). */
static json CollectSettings()
{
	const auto &g = _settings_client.gui;
	return {
		{"autosave", static_cast<int>(g.autosave_interval)},
		{"measure_tooltip", g.measure_tooltip},
		{"left_mouse_btn_scrolling", g.scroll_mode},
		{"autoscroll", static_cast<int>(g.auto_scrolling)},
		{"timetable_mode", static_cast<int>(g.timetable_mode)},
	};
}

static void ApplySettings(const json &j)
{
	if (!j.is_object()) return;
	auto &g = _settings_client.gui;
	auto num = [&](const char *k, auto &out) {
		if (j.contains(k) && j[k].is_number_integer()) out = static_cast<std::remove_reference_t<decltype(out)>>(j[k].get<int>());
	};
	auto flag = [&](const char *k, bool &out) {
		if (j.contains(k) && j[k].is_boolean()) out = j[k].get<bool>();
	};
	num("autosave", g.autosave_interval);
	flag("measure_tooltip", g.measure_tooltip);
	num("left_mouse_btn_scrolling", g.scroll_mode);
	num("autoscroll", g.auto_scrolling);
	num("timetable_mode", g.timetable_mode);
}

static std::string _settings_stored; ///< What "settings" holds, to write only changes.

static void StoreSettings()
{
	if (_account.empty()) return;
	std::string s = CollectSettings().dump();
	if (s == _settings_stored) return;
	_settings_stored = s;
	wz_sync_set(_account.c_str(), WZ_GAME, "settings", s.c_str(), 1);
}

static void LoadSettings()
{
	json j = ParseOr(Take(wz_sync_get(_account.c_str(), WZ_GAME, "settings")));
	ApplySettings(j);
	_settings_stored = j.is_object() ? CollectSettings().dump() : std::string();
}

static std::string AgoText(int64_t unix_seconds)
{
	if (unix_seconds <= 0) return "?";
	time_t t = static_cast<time_t>(unix_seconds);
	std::tm tm{};
#ifdef _WIN32
	localtime_s(&tm, &t);
#else
	localtime_r(&t, &tm);
#endif
	char buf[32];
	strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tm);
	return buf;
}

static void OnFetched(const std::string &account, const std::string &report)
{
	if (account != _account) return;
	if (report.empty()) {
		Debug(misc, 1, "[warpzone] sync fetch: offline, playing on with the local copy");
		return;
	}
	json r = ParseOr(report, json::object());
	Debug(misc, 1, "[warpzone] sync fetch: applied {}, pending {}", r.value("applied", json::array()).dump(), r.value("pending", json::array()).size());
	LoadSettings();
	InvalidateWindowClassesData(WC_SAVELOAD);
	if (!r.value("needs_prompt", false)) return;

	json np = r.value("newest_pending", json::object());
	std::string device = np.contains("remote_device") && np["remote_device"].is_string() ? np["remote_device"].get<std::string>() : GetString(STR_WARPZONE_SYNC_OTHER_DEVICE);
	int64_t when = np.contains("remote_updated_at") && np["remote_updated_at"].is_number() ? np["remote_updated_at"].get<int64_t>() : 0;
	/* Unix seconds; milliseconds tolerated. */
	if (when > 100000000000LL) when /= 1000;
	WarpzoneShowPrompt(GetString(STR_WARPZONE_SYNC_DOWNLOAD_CAPTION), GetString(STR_WARPZONE_SYNC_DOWNLOAD_TEXT, device, AgoText(when)),
			GetString(STR_WARPZONE_SYNC_USE_REMOTE), GetString(STR_WARPZONE_SYNC_KEEP_LOCAL), GetString(STR_WARPZONE_SYNC_ALWAYS_NEWEST),
			[account](WarpzonePromptAnswer a) {
				if (account != _account) return;
				const char *choice = a == WZPA_YES ? "use_remote" : a == WZPA_ALWAYS ? "newest" : "keep_local";
				int rc = wz_sync_resolve(account.c_str(), WZ_GAME, choice, nullptr);
				if (a == WZPA_ALWAYS) SetPref(account, "download", "always");
				Debug(misc, 1, "[warpzone] sync resolve {}: {}", choice, rc);
				LoadSettings();
				InvalidateWindowClassesData(WC_SAVELOAD);
			});
}

static void StartFetch()
{
	std::string account = _account;
	RunOnNet([account] {
		std::string r = Take(wz_sync_fetch(account.c_str(), WZ_GAME, nullptr));
		PostMain([account, r] { OnFetched(account, r); });
	});
}

/* ---- sessions ----------------------------------------------------------- */

/** What the running game has reached, refreshed every 2 s. */
struct Session {
	bool active = false;
	bool eligible = false; ///< Unmodified play: counts for leaderboards and achievements.
	std::string account;
	std::filesystem::file_time_type started_file; ///< Saves newer than this belong to the session.
	std::chrono::steady_clock::time_point started;
	int64_t value = 0;
	int rating = 0;
	TimerGameEconomy::Year last_year{};
	bool goals_sent = false;
};
static Session _session;
static bool _exit_requested = false; ///< Quitting: the game still runs behind the upload prompt, but no new session.

static bool UnmodifiedPlay()
{
	for (const auto &c : _grfconfig) {
		if (!c->flags.Test(GRFConfigFlag::Static)) return false;
	}
	const Cheats &ch = _cheats;
	for (const Cheat *c : {&ch.magic_bulldozer, &ch.switch_company, &ch.money, &ch.crossing_tunnels, &ch.no_jetcrash, &ch.change_date, &ch.setup_prod, &ch.edit_max_hl, &ch.station_rating}) {
		if (c->been_used) return false;
	}
	return true;
}

static std::string Slug(std::string_view s)
{
	std::string r;
	for (char c : s) {
		if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
		if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
			r += c;
		} else if (!r.empty() && r.back() != '-') {
			r += '-';
		}
		if (r.size() >= 40) break;
	}
	while (!r.empty() && r.back() == '-') r.pop_back();
	return r;
}

/** Every goal for the local company (or everyone) completed: true; no goals: false. */
static bool AllGoalsCompleted()
{
	bool any = false;
	for (const Goal *g : Goal::Iterate()) {
		if (g->company != CompanyID::Invalid() && g->company != _local_company) continue;
		any = true;
		if (!g->completed) return false;
	}
	return any;
}

/* ---- achievements ------------------------------------------------------- */

struct AchievementDef {
	const char *id;
	const char *name; ///< English, as in the descriptor.
};

static const AchievementDef _achievements[] = {
	{"first-delivery", "First delivery"},
	{"ten-trains", "Railway company"},
	{"fleet-50", "Fleet of fifty"},
	{"all-modes", "All four modes"},
	{"debt-free", "Debt free"},
	{"millionaire", "Millionaire"},
	{"ten-million", "Ten million"},
	{"hundred-million", "Tycoon"},
	{"rating-500", "Respectable"},
	{"rating-900", "Top performer"},
	{"fifty-years", "Half a century"},
	{"goals-complete", "Mission accomplished"},
};

static std::set<std::string> _unlocked; ///< "<account>/<id>" already unlocked on this run: no store access every 2 s.

static void Unlock(const char *id)
{
	if (!_unlocked.insert(_session.account + "/" + id).second) return;
	int r = wz_achievement_unlock(WZ_GAME, _session.account.c_str(), id);
	if (r != 1) return;
	for (const auto &a : _achievements) {
		if (std::string_view(a.id) == id) {
			Debug(misc, 0, "[warpzone] achievement {}", id);
			WarpzoneToast(GetString(STR_WARPZONE_ACHIEVEMENT, std::string(a.name)));
		}
	}
}

static void CheckGame()
{
	const Company *c = Company::GetIfValid(_local_company);
	if (c == nullptr) return;
	_session.eligible = UnmodifiedPlay();
	_session.value = std::max<int64_t>(_session.value, CalculateCompanyValue(c).base());
	_session.rating = std::max<int>(_session.rating, c->old_economy[0].performance_history);
	if (!_session.eligible) return;

	uint counts[VEH_COMPANY_END] = {};
	uint total = 0;
	for (const Vehicle *v : Vehicle::Iterate()) {
		if (v->owner != _local_company || !v->IsPrimaryVehicle() || v->type >= VEH_COMPANY_END) continue;
		counts[v->type]++;
		total++;
	}
	uint delivered = c->cur_economy.delivered_cargo.GetSum<uint>() + c->old_economy[0].delivered_cargo.GetSum<uint>();
	int age = (TimerGameEconomy::year - c->inaugurated_year).base();

	if (delivered > 0) Unlock("first-delivery");
	if (counts[VEH_TRAIN] >= 10) Unlock("ten-trains");
	if (total >= 50) Unlock("fleet-50");
	if (counts[VEH_TRAIN] > 0 && counts[VEH_ROAD] > 0 && counts[VEH_SHIP] > 0 && counts[VEH_AIRCRAFT] > 0) Unlock("all-modes");
	if (c->current_loan == 0 && age >= 1) Unlock("debt-free");
	if (_session.value >= 1'000'000) Unlock("millionaire");
	if (_session.value >= 10'000'000) Unlock("ten-million");
	if (_session.value >= 100'000'000) Unlock("hundred-million");
	if (_session.rating >= 500) Unlock("rating-500");
	if (_session.rating >= 900) Unlock("rating-900");
	if (age >= 50) Unlock("fifty-years");

	bool goals = AllGoalsCompleted();
	if (goals) Unlock("goals-complete");
	if (goals && !_session.goals_sent && Game::GetInfo() != nullptr) {
		_session.goals_sent = true;
		std::string slug = Slug(Game::GetInfo()->GetName());
		TimerGameEconomy::Date start = TimerGameEconomy::ConvertYMDToDate(c->inaugurated_year, 0, 1);
		if (!slug.empty()) SubmitScore("goals." + slug, (TimerGameEconomy::date - start).base());
	}

	/* Every new year the standing so far. */
	if (_session.last_year != TimerGameEconomy::year) {
		bool first = _session.last_year == TimerGameEconomy::Year{};
		_session.last_year = TimerGameEconomy::year;
		if (!first) {
			SubmitScore("company-value", _session.value);
			if (_session.rating > 0) SubmitScore("performance", _session.rating);
		}
	}
}

static void StartSession()
{
	_session = {};
	_session.active = true;
	_session.account = _account;
	_session.started = std::chrono::steady_clock::now();
	_session.started_file = std::filesystem::file_time_type::clock::now() - std::chrono::seconds(10);
	_session.last_year = TimerGameEconomy::year;
	Debug(misc, 1, "[warpzone] game started for {}", _account);
}

static std::string BlobName(std::string_view file)
{
	std::string r;
	for (char c : file) {
		bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
		r += ok ? c : '_';
	}
	while (!r.empty() && r[0] == '.') r.erase(0, 1);
	if (r.size() > 64) r = r.substr(r.size() - 64);
	return r.empty() ? std::string("save.sav") : r;
}

/** Store the session's saves as blobs; how many. */
static int PutSessionSaves(const Session &s, uint64_t played)
{
	int n = 0;
	std::string progress = fmt::format("Company value £{}, rating {}", s.value, s.rating);
	auto put = [&](const std::filesystem::path &path, const std::string &file) {
		json meta = {{"title", file.substr(0, file.size() - 4)}, {"playtime", played}, {"progress", progress}, {"file", file}};
		std::string name = BlobName(file);
		if (wz_sync_put_blob(s.account.c_str(), WZ_GAME, name.c_str(), FS2OTTD(path.native()).c_str(), meta.dump().c_str()) == 0) {
			n++;
		} else {
			const char *e = wz_last_error();
			Debug(misc, 0, "[warpzone] storing save {}: {}", file, e != nullptr ? e : "?");
		}
	};
	std::error_code ec;
	auto save_dir = WarpzoneSaveDirFor(SAVE_DIR);
	if (save_dir.has_value()) {
		for (const auto &e : std::filesystem::directory_iterator(OTTD2FS(*save_dir), ec)) {
			if (!e.is_regular_file() || e.path().extension() != ".sav") continue;
			if (e.last_write_time(ec) < s.started_file) continue;
			put(e.path(), FS2OTTD(e.path().filename().native()));
		}
	}
	auto auto_dir = WarpzoneSaveDirFor(AUTOSAVE_DIR);
	if (auto_dir.has_value()) {
		std::filesystem::path newest;
		std::filesystem::file_time_type newest_time = s.started_file;
		for (const auto &e : std::filesystem::directory_iterator(OTTD2FS(*auto_dir), ec)) {
			if (!e.is_regular_file() || e.path().extension() != ".sav") continue;
			auto t = e.last_write_time(ec);
			if (t >= newest_time) {
				newest_time = t;
				newest = e.path();
			}
		}
		if (!newest.empty()) put(newest, "autosave.sav");
	}
	return n;
}

static void OfferUpload(const std::string &account, int saves, bool can_ask, std::function<void()> &&then)
{
	auto upload = [account] {
		RunOnNet([account] {
			std::string r = Take(wz_sync_upload(account.c_str(), WZ_GAME, nullptr));
			Debug(misc, 1, "[warpzone] upload: {}", r.empty() ? "offline, queued for later" : r);
		});
	};
	if (wz_sync_has_local_changes(account.c_str(), WZ_GAME) != 1) {
		if (then) then();
		return;
	}
	bool always = Prefs(account).value("upload", "ask") == "always";
	if (always) upload();
	if (always || !can_ask) {
		/* Not asked (the game is closing): the changes stay local and are offered next time. */
		if (then) then();
		return;
	}
	auto done = std::make_shared<std::function<void()>>(std::move(then));
	WarpzoneShowPrompt(GetString(STR_WARPZONE_SYNC_UPLOAD_CAPTION), GetString(STR_WARPZONE_SYNC_UPLOAD_TEXT, saves),
			GetString(STR_WARPZONE_SYNC_UPLOAD), GetString(STR_WARPZONE_SYNC_NOT_NOW), GetString(STR_WARPZONE_SYNC_ALWAYS),
			[account, upload, done](WarpzonePromptAnswer a) {
				if (a == WZPA_ALWAYS) SetPref(account, "upload", "always");
				if (a != WZPA_NO) upload();
				if (*done) (*done)();
			});
}

/** The game ended: progress, scores, saves, then offer the upload. */
static void EndSession(std::function<void()> &&then, bool can_ask = true)
{
	if (!_session.active) {
		if (then) then();
		return;
	}
	Session s = _session;
	_session.active = false;
	uint64_t played = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - s.started).count());
	Debug(misc, 1, "[warpzone] game ended: {} s, value {}, rating {}", played, s.value, s.rating);

	json p = ParseOr(Take(wz_sync_get(s.account.c_str(), WZ_GAME, "progress")), json::object());
	if (!p.is_object()) p = json::object();
	p["games"] = p.value("games", 0) + 1;
	p["play_seconds"] = p.value("play_seconds", static_cast<uint64_t>(0)) + played;
	p["best_value"] = std::max<int64_t>(p.value("best_value", static_cast<int64_t>(0)), s.value);
	p["best_rating"] = std::max<int>(p.value("best_rating", 0), s.rating);
	wz_sync_set(s.account.c_str(), WZ_GAME, "progress", p.dump().c_str(), 0);
	StoreSettings();

	if (s.eligible && played >= 60) {
		if (s.value > 0) SubmitScore("company-value", s.value);
		if (s.rating > 0) SubmitScore("performance", s.rating);
	}

	int saves = PutSessionSaves(s, played);
	OfferUpload(s.account, saves, can_ask, std::move(then));
}

/* ---- the game thread's hooks --------------------------------------------- */

void WarpzoneSocialTick(); // warpzone_social.cpp
void WarpzoneSocialShutdown();
void WarpzoneOnlineTick(); // warpzone_online.cpp
void WarpzoneOnlineShutdown();

/** Watching a replay or a friend's game earns nothing. */
void WarpzoneAchievementsMute(bool mute)
{
	wz_achievements_mute(WZ_GAME, mute ? 1 : 0);
}

void WarpzoneSyncTick()
{
	WarpzoneSocialTick();
	WarpzoneOnlineTick();

	/* Results of the network thread. */
	std::deque<std::function<void()>> jobs;
	{
		std::lock_guard<std::mutex> lock(_net_mutex);
		jobs.swap(_main_jobs);
	}
	for (auto &j : jobs) j();

	/* Seat 1's account: the first, or the player switched it in the menu. */
	const std::string &account = WarpzoneCurrentAccount();
	if (account != _account && !account.empty()) {
		if (_session.active) EndSession(nullptr);
		_account = account;
		{
			std::lock_guard<std::mutex> lock(_net_mutex);
			_net_account = account;
		}
		LoadSettings();
		StartFetch();
	}
	if (_account.empty()) return;

	bool playing = _game_mode == GM_NORMAL && !HasModalProgress() && !_network_dedicated;
	if (playing && !_session.active && !_exit_requested) StartSession();
	if (!playing && _session.active && _game_mode != GM_NORMAL) EndSession(nullptr);

	static auto next_check = std::chrono::steady_clock::now();
	auto now = std::chrono::steady_clock::now();
	if (now < next_check) return;
	next_check = now + std::chrono::seconds(2);
	if (_session.active && playing) CheckGame();
}

void WarpzoneRequestExit()
{
	_exit_requested = true;
	if (_session.active) {
		if (_game_mode == GM_NORMAL) CheckGame();
		EndSession([] { _exit_game = true; });
		return;
	}
	_exit_game = true;
}

void WarpzoneSyncShutdown()
{
	WarpzoneOnlineShutdown();
	WarpzoneSocialShutdown();
	if (_session.active) EndSession(nullptr, false);
	if (!_account.empty()) {
		StoreSettings();
		std::string account = _account;
		/* Queued writes (settings, an upload the player agreed to) go now if the server answers. */
		RunOnNet([account] { Take(wz_sync_flush(account.c_str(), WZ_GAME, nullptr)); });
	}
	if (!_net_thread.joinable()) return;
	/* Give running uploads and the last scores some time, but never hang on a dead network. */
	auto until = std::chrono::steady_clock::now() + std::chrono::seconds(15);
	while (std::chrono::steady_clock::now() < until) {
		bool idle;
		{
			std::lock_guard<std::mutex> lock(_net_mutex);
			idle = _net_jobs.empty() && _scores.empty() && !_net_busy;
		}
		if (idle) break;
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	_net_stop = true;
	_net_cv.notify_all();
	if (std::chrono::steady_clock::now() < until) {
		_net_thread.join();
	} else {
		_net_thread.detach();
	}
}

/* ---- cloud saves in the load dialog -------------------------------------- */

static constexpr std::string_view CLOUD_PREFIX = "wzcloud:";

void WarpzoneSyncAddCloudSaves(FileList &list)
{
	if (_account.empty()) return;
	auto save_dir = WarpzoneSaveDirFor(SAVE_DIR);
	if (!save_dir.has_value()) return;
	json saves = ParseOr(Take(wz_sync_saves(_account.c_str(), WZ_GAME)), json::array());
	if (!saves.is_array()) return;
	for (const auto &s : saves) {
		std::string state = s.value("state", "");
		std::string name = s.value("name", "");
		json meta = s.value("meta", json::object());
		std::string file = meta.is_object() && meta.contains("file") && meta["file"].is_string() ? meta["file"].get<std::string>() : name;
		if (file.find('/') != std::string::npos || file.find('\\') != std::string::npos || file.starts_with(".")) file = name;
		if (!file.ends_with(".sav")) file += ".sav";
		bool local_exists = FileExists(*save_dir + file);
		bool show = state == "cloud" || state == "cloud_newer" || (state == "synced" && !local_exists);
		if (!show) continue;
		FiosItem &item = list.emplace_back();
		item.type = FIOS_TYPE_FILE;
		item.mtime = meta.is_object() ? meta.value("updated_at", static_cast<int64_t>(0)) : 0;
		item.name = std::string(CLOUD_PREFIX) + name;
		item.title = GetEncodedString(state == "cloud_newer" ? STR_WARPZONE_SYNC_CLOUD_NEWER : STR_WARPZONE_SYNC_CLOUD_SAVE, file.substr(0, file.size() - 4));
	}
}

bool WarpzoneSyncIsCloudSave(const FiosItem &item)
{
	return item.name.starts_with(CLOUD_PREFIX);
}

void WarpzoneSyncDownloadCloudSave(const FiosItem &item)
{
	std::string name = item.name.substr(CLOUD_PREFIX.size());
	auto save_dir = WarpzoneSaveDirFor(SAVE_DIR);
	if (_account.empty() || !save_dir.has_value()) return;

	std::string file = name, src;
	json saves = ParseOr(Take(wz_sync_saves(_account.c_str(), WZ_GAME)), json::array());
	for (const auto &s : saves) {
		if (s.value("name", "") != name) continue;
		json meta = s.value("meta", json::object());
		if (meta.is_object() && meta.contains("file") && meta["file"].is_string()) file = meta["file"].get<std::string>();
		if (s.value("state", "") == "synced" && s.contains("local") && s["local"].is_string()) src = s["local"].get<std::string>();
	}
	if (file.find('/') != std::string::npos || file.find('\\') != std::string::npos || file.starts_with(".")) file = name;
	if (!file.ends_with(".sav")) file += ".sav";

	std::string error;
	if (src.empty()) {
		/* The player waits for this one: a savegame is a few MB at most. */
		std::string r = Take(wz_sync_download_blob(_account.c_str(), WZ_GAME, name.c_str(), nullptr));
		json j = ParseOr(r);
		if (j.is_string()) {
			src = j.get<std::string>();
		} else if (j.is_object() && j.contains("path") && j["path"].is_string()) {
			src = j["path"].get<std::string>();
		} else {
			const char *e = wz_last_error();
			error = e != nullptr && *e != '\0' ? e : "offline";
		}
	}
	if (error.empty()) {
		std::error_code ec;
		std::filesystem::copy_file(OTTD2FS(src), OTTD2FS(*save_dir + file), std::filesystem::copy_options::overwrite_existing, ec);
		if (ec) error = ec.message();
	}
	if (!error.empty()) {
		Debug(misc, 0, "[warpzone] downloading save {}: {}", name, error);
		WarpzoneToast(GetString(STR_WARPZONE_SYNC_DOWNLOAD_FAILED, file, error));
		return;
	}
	Debug(misc, 1, "[warpzone] downloaded save {} as {}", name, file);
	WarpzoneToast(GetString(STR_WARPZONE_SYNC_DOWNLOADED, file));
}

#endif /* WITH_WARPZONE_KIT */

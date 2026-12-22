/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/**
 * @file warpzone_social.cpp Warpzone build: friends, their games, spectating.
 *
 * The Friends window (main menu, and "Invite online" in the warp menu) lists
 * the account's friends and requests, its friend code, and the games friends
 * share: "Let friends watch" hosts a friends-only Warpzone room whose
 * spectators get the game's command log (the replay stream, delayed) through
 * Warpzone's relay and simulate it themselves; "Watch" joins such a room as
 * a spectator. A game that is an OpenTTD server puts its invite code into the
 * room, so friends can also "Join" it as players (OpenTTD's own multiplayer,
 * where they may also stay spectators).
 */

#include "stdafx.h"
#include "warpzone_kit.h"
#include "warpzone_replay.h"
#include "warpzone_online.h"
#include "company_base.h"
#include "company_func.h"
#include "debug.h"
#include "error.h"
#include "gfx_func.h"
#include "openttd.h"
#include "querystring_gui.h"
#include "strings_func.h"
#include "textbuf_gui.h"
#include "timer/timer_game_calendar.h"
#include "window_func.h"
#include "window_gui.h"
#include "zoom_func.h"
#include "network/network.h"
#include "network/network_func.h"
#include "network/network_internal.h"
#include "table/strings.h"
#include "3rdparty/nlohmann/json.hpp"

#ifdef WITH_WARPZONE_KIT

#include <warpzone.h>
#include <mutex>
#include <thread>

#include "safeguards.h"

using json = nlohmann::json;

static constexpr const char *GAME_ID = "transport-tycoon-deluxe";

/* ---- blocking calls off the game thread -------------------------------------- */

static std::mutex _mutex;
static json _friends = json::object(); ///< FriendList.
static std::string _friend_code;
static std::string _status; ///< A line for the window.
static bool _busy = false;

static std::string Account()
{
	std::string a = WarpzoneCurrentAccount();
	return a.empty() ? std::string("primary") : a;
}

static std::string Take(char *s)
{
	if (s == nullptr) return {};
	std::string r(s);
	wz_string_free(s);
	return r;
}

static void Background(std::function<void()> f)
{
	{
		std::lock_guard<std::mutex> lock(_mutex);
		if (_busy) return;
		_busy = true;
	}
	std::thread([f = std::move(f)] {
		f();
		std::lock_guard<std::mutex> lock(_mutex);
		_busy = false;
	}).detach();
}

static void Refresh()
{
	std::string account = Account();
	Background([account] {
		json list = json::parse(Take(wz_friends_list(account.c_str(), nullptr)), nullptr, false);
		json code = json::parse(Take(wz_friends_code(account.c_str(), 0, nullptr)), nullptr, false);
		const char *err = list.is_discarded() ? wz_last_error() : nullptr;
		std::lock_guard<std::mutex> lock(_mutex);
		if (!list.is_discarded() && list.is_object()) _friends = list;
		if (!code.is_discarded() && code.is_object()) _friend_code = code.value("code", "");
		_status = err != nullptr ? std::string(err) : std::string{};
	});
}

/* ---- the client: rooms, watching, presence ------------------------------------- */

static wz_client *_client = nullptr;
static json _rooms = json::array(); ///< Friends' rooms of this game.
static bool _hosting = false; ///< We host a room friends may watch.
static std::string _room_id;
static wz_spectator_feed *_feed = nullptr;
static bool _watching = false;
static bool _adopted = false; ///< Our room is the online room of warpzone_online.cpp: it leaves it and keeps its metadata.
static std::string _shared_invite; ///< The OpenTTD invite code in our room's metadata.

static wz_client *Client()
{
	if (_client != nullptr) return _client;
	wz_config cfg{WZ_ABI_VERSION, nullptr, GAME_ID, WARPZONE_VERSION, nullptr, 1}; // ranked matches join their room by themselves
	std::string account = Account();
	_client = account == "primary" ? wz_create(&cfg) : wz_create_as(&cfg, account.c_str());
	if (_client == nullptr) {
		const char *e = wz_last_error();
		std::lock_guard<std::mutex> lock(_mutex);
		_status = e != nullptr ? e : "offline";
		return nullptr;
	}
	wz_set_presence(_client, GAME_ID);
	return _client;
}

static std::string RoomTitle()
{
	std::string who = WarpzoneCurrentAccountName();
	std::string company = Company::IsValidID(_local_company) ? GetString(STR_COMPANY_NAME, _local_company) : std::string{};
	return GetString(STR_WARPZONE_FRIENDS_ROOM_TITLE, who, company, TimerGameCalendar::year);
}

static json Metadata()
{
	json m = {{"title", RoomTitle()}};
	if (_network_server && !_network_server_invite_code.empty()) m["invite"] = _network_server_invite_code;
	return m;
}

static void StopHosting()
{
	if (_feed != nullptr) wz_spectator_feed_free(_feed);
	_feed = nullptr;
	if (_hosting && !_adopted && _client != nullptr) wz_leave(_client);
	_hosting = false;
	_adopted = false;
	_room_id.clear();
}

static void StartHosting()
{
	if (_game_mode != GM_NORMAL || _warpzone_replay_playing) return;
	wz_client *c = Client();
	if (c == nullptr) return;
	json opts = {{"max_players", 2}, {"visibility", "friends"}, {"entry", "open"}, {"spectators", "friends"}, {"spectator_delay_s", 0},
		{"max_spectators", 16}, {"metadata", Metadata()}};
	wz_host(c, opts.dump().c_str());
	_hosting = true;
	_shared_invite = _network_server_invite_code;
}

wz_client *WarpzoneSocialClient()
{
	return Client();
}

bool WarpzoneSocialWatching()
{
	return _watching;
}

/** The online room (warpzone_online.cpp) is also the one friends watch. */
void WarpzoneSocialAdoptRoom(const std::string &room_id)
{
	StopHosting();
	_hosting = true;
	_adopted = true;
	_room_id = room_id;
	wz_replay_writer *w = WarpzoneReplayStreamWriter();
	if (w != nullptr) _feed = wz_spectator_feed_new(w, 0);
	SetWindowDirty(WC_WARPZONE_FRIENDS, 0);
}

void WarpzoneSocialReleaseRoom()
{
	StopHosting();
	SetWindowDirty(WC_WARPZONE_FRIENDS, 0);
}

void WarpzoneSocialStopWatching()
{
	if (_watching && _client != nullptr) wz_leave(_client);
	_watching = false;
	WarpzoneSpectateEnd();
}

static void Watch(const std::string &room)
{
	wz_client *c = Client();
	if (c == nullptr) return;
	StopHosting();
	WarpzoneSpectateBegin();
	_watching = true;
	wz_join_spectator(c, room.c_str(), nullptr, nullptr);
}

static void Join(const std::string &invite)
{
	if (invite.empty() || !_network_available) return;
	NetworkClientConnectGame(invite, COMPANY_NEW_COMPANY);
}

/** Every frame: the client's traffic, the spectator feed, and the room's metadata. */
void WarpzoneSocialTick()
{
	if (_client == nullptr) return;
	wz_poll(_client);
	wz_event ev;
	while (wz_next_event(_client, &ev)) {
		if (WarpzoneOnlineEvent(ev)) continue;
		std::string body = ev.json != nullptr ? ev.json : "{}";
		switch (ev.type) {
			case WZ_EVENT_ROOM_LIST: {
				json list = json::parse(body, nullptr, false);
				if (list.is_array()) _rooms = list;
				SetWindowDirty(WC_WARPZONE_FRIENDS, 0);
				break;
			}
			case WZ_EVENT_ROOM_HOSTED: {
				json j = json::parse(body, nullptr, false);
				if (j.is_object()) _room_id = j["room"].value("id", "");
				wz_replay_writer *w = WarpzoneReplayStreamWriter();
				if (w != nullptr && _feed == nullptr) _feed = wz_spectator_feed_new(w, 0);
				Debug(misc, 1, "[warpzone] friends can watch: room {}", _room_id);
				SetWindowDirty(WC_WARPZONE_FRIENDS, 0);
				break;
			}
			case WZ_EVENT_SPECTATOR_JOINED:
				if (_feed != nullptr) wz_spectator_feed_add(_feed, ev.peer);
				ShowErrorMessage(GetEncodedString(STR_WARPZONE_FRIENDS_WATCHER_JOINED, std::string(json::parse(body, nullptr, false).value("username", "?"))), {}, WL_INFO);
				break;
			case WZ_EVENT_SPECTATOR_LEFT:
				if (_feed != nullptr) wz_spectator_feed_remove(_feed, ev.peer);
				break;
			case WZ_EVENT_PEER_DATA:
				if (_watching && ev.channel == WZ_SPECTATOR_CHANNEL) WarpzoneSpectateData(ev.data, ev.len);
				break;
			case WZ_EVENT_ROOM_CLOSED:
			case WZ_EVENT_KICKED:
				if (_watching) {
					_watching = false;
					WarpzoneSpectateEnd();
					ShowErrorMessage(GetEncodedString(STR_WARPZONE_FRIENDS_WATCH_ENDED), {}, WL_INFO);
				}
				break;
			case WZ_EVENT_FRIEND_REQUEST:
			case WZ_EVENT_FRIEND_ACCEPTED:
			case WZ_EVENT_FRIEND_PRESENCE:
				Refresh();
				SetWindowDirty(WC_WARPZONE_FRIENDS, 0);
				break;
			case WZ_EVENT_ERROR: {
				Debug(misc, 1, "[warpzone] social: {}", body);
				std::lock_guard<std::mutex> lock(_mutex);
				_status = json::parse(body, nullptr, false).value("message", body);
				SetWindowDirty(WC_WARPZONE_FRIENDS, 0);
				break;
			}
			default:
				break;
		}
	}
	if (_hosting && _feed != nullptr) {
		wz_replay_writer *w = WarpzoneReplayStreamWriter();
		if (w == nullptr || _game_mode != GM_NORMAL) {
			StopHosting();
		} else {
			wz_spectator_feed_pump(_feed, w, _client);
			if (!_adopted && _shared_invite != _network_server_invite_code) {
				_shared_invite = _network_server_invite_code;
				wz_set_metadata(_client, json(Metadata()).dump().c_str());
			}
		}
	}
}

/* ---- the window ------------------------------------------------------------------- */

enum WarpzoneFriendsWidgets : WidgetID {
	WID_WZF_CODE,
	WID_WZF_ADD,
	WID_WZF_LIST,
	WID_WZF_SHARE,
	WID_WZF_REFRESH,
};

static constexpr std::initializer_list<NWidgetPart> _nested_friends_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, COLOUR_BROWN),
		NWidget(WWT_CAPTION, COLOUR_BROWN), SetStringTip(STR_WARPZONE_FRIENDS_CAPTION),
	EndContainer(),
	NWidget(WWT_PANEL, COLOUR_BROWN),
		NWidget(WWT_EMPTY, INVALID_COLOUR, WID_WZF_CODE), SetMinimalSize(400, 14), SetFill(1, 0), SetPadding(WidgetDimensions::unscaled.framerect),
		NWidget(WWT_EMPTY, INVALID_COLOUR, WID_WZF_LIST), SetMinimalSize(400, 200), SetFill(1, 1), SetPadding(WidgetDimensions::unscaled.framerect),
	EndContainer(),
	NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
		NWidget(WWT_PUSHTXTBTN, COLOUR_ORANGE, WID_WZF_ADD), SetStringTip(STR_WARPZONE_FRIENDS_ADD), SetFill(1, 0),
		NWidget(WWT_TEXTBTN, COLOUR_ORANGE, WID_WZF_SHARE), SetStringTip(STR_WARPZONE_FRIENDS_SHARE), SetFill(1, 0),
		NWidget(WWT_PUSHTXTBTN, COLOUR_ORANGE, WID_WZF_REFRESH), SetStringTip(STR_WARPZONE_FRIENDS_REFRESH), SetFill(1, 0),
	EndContainer(),
};

static WindowDesc _friends_desc(
	WDP_CENTER, {}, 0, 0,
	WC_WARPZONE_FRIENDS, WC_NONE,
	{},
	_nested_friends_widgets
);

struct WarpzoneFriendsWindow : Window {
	struct Row {
		std::string text;
		TextColour colour = TC_WHITE;
		std::vector<std::pair<std::string, std::function<void()>>> buttons;
	};
	std::vector<Row> rows;
	mutable std::vector<std::pair<Rect, std::function<void()>>> hits;
	uint acc = 0;

	WarpzoneFriendsWindow() : Window(_friends_desc)
	{
		this->InitNested(0);
		this->Update();
		Refresh();
		if (wz_client *c = Client(); c != nullptr) wz_list_rooms(c, 0);
	}

	void Update()
	{
		this->rows.clear();
		json friends;
		{
			std::lock_guard<std::mutex> lock(_mutex);
			friends = _friends;
		}
		auto add = [this](std::string text, TextColour c = TC_WHITE) { this->rows.push_back({std::move(text), c, {}}); };
		/* Games of friends first: what one came here for. */
		add(GetString(STR_WARPZONE_FRIENDS_GAMES), TC_GOLD);
		int games = 0;
		for (const json &r : _rooms) {
			if (!r.is_object() || r.value("game", GAME_ID) != GAME_ID) continue;
			std::string id = r.value("id", "");
			if (id == _room_id) continue;
			json meta = r.contains("metadata") && r["metadata"].is_object() ? r["metadata"] : json::object();
			Row row{meta.value("title", id), TC_WHITE, {}};
			row.buttons.emplace_back(GetString(STR_WARPZONE_FRIENDS_WATCH), [id]() { CloseWindowById(WC_WARPZONE_FRIENDS, 0); Watch(id); });
			std::string invite = meta.value("invite", "");
			if (meta.value("online", "") == "1") {
				row.buttons.emplace_back(GetString(STR_WARPZONE_FRIENDS_JOIN), [id]() { CloseWindowById(WC_WARPZONE_FRIENDS, 0); WarpzoneOnlineJoin(id, {}); });
			} else if (!invite.empty()) row.buttons.emplace_back(GetString(STR_WARPZONE_FRIENDS_JOIN), [invite]() { CloseWindowById(WC_WARPZONE_FRIENDS, 0); Join(invite); });
			this->rows.push_back(std::move(row));
			games++;
		}
		if (games == 0) add(GetString(STR_WARPZONE_FRIENDS_NO_GAMES), TC_GREY);

		std::string account = Account();
		if (friends.contains("incoming") && !friends["incoming"].empty()) {
			add(GetString(STR_WARPZONE_FRIENDS_REQUESTS), TC_GOLD);
			for (const json &q : friends["incoming"]) {
				int64_t id = q.value("id", 0LL);
				Row row{q.value("username", "?"), TC_WHITE, {}};
				row.buttons.emplace_back(GetString(STR_WARPZONE_FRIENDS_ACCEPT), [account, id]() { Background([account, id] { wz_friends_answer(account.c_str(), id, 1, nullptr); }); });
				row.buttons.emplace_back(GetString(STR_WARPZONE_FRIENDS_DECLINE), [account, id]() { Background([account, id] { wz_friends_answer(account.c_str(), id, 0, nullptr); }); });
				this->rows.push_back(std::move(row));
			}
		}
		add(GetString(STR_WARPZONE_FRIENDS_LIST), TC_GOLD);
		int n = 0;
		for (const json &f : friends.value("friends", json::array())) {
			bool online = f.value("online", false);
			std::string game = f.contains("game") && f["game"].is_string() ? f["game"].get<std::string>() : std::string{};
			std::string state = !online ? GetString(STR_WARPZONE_FRIENDS_OFFLINE) : (game.empty() ? GetString(STR_WARPZONE_FRIENDS_ONLINE) : GetString(STR_WARPZONE_FRIENDS_PLAYING, game));
			std::string text = f.value("username", "?") + " · " + state;
			add(text, online ? TC_WHITE : TC_GREY);
			n++;
		}
		for (const json &o : friends.value("outgoing", json::array())) {
			add(o.value("username", "?") + " · " + GetString(STR_WARPZONE_FRIENDS_SENT), TC_GREY);
			n++;
		}
		if (n == 0) add(GetString(STR_WARPZONE_FRIENDS_NONE), TC_GREY);
		this->SetWidgetLoweredState(WID_WZF_SHARE, _hosting);
		this->SetWidgetDisabledState(WID_WZF_SHARE, _game_mode != GM_NORMAL || _warpzone_replay_playing || WarpzoneOnlineActive());
		this->SetDirty();
	}

	int RowHeight() const { return GetCharacterHeight(FS_NORMAL) + ScaleGUITrad(6); }

	void UpdateWidgetSize(WidgetID widget, Dimension &size, const Dimension &, Dimension &, Dimension &) override
	{
		if (widget == WID_WZF_LIST) size.height = std::max<uint>(size.height, 14 * this->RowHeight());
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		if (widget == WID_WZF_CODE) {
			std::string code, status;
			{
				std::lock_guard<std::mutex> lock(_mutex);
				code = _friend_code;
				status = _status;
			}
			std::string line = code.empty() ? GetString(STR_WARPZONE_FRIENDS_CODE_WAIT) : GetString(STR_WARPZONE_FRIENDS_CODE, code);
			if (_hosting) line += " · " + GetString(_room_id.empty() ? STR_WARPZONE_FRIENDS_SHARING_WAIT : STR_WARPZONE_FRIENDS_SHARING);
			if (!status.empty()) line += " · " + status;
			DrawString(r.left, r.right, r.top, line, TC_WHITE);
			return;
		}
		if (widget != WID_WZF_LIST) return;
		this->hits.clear();
		int y = r.top;
		int h = this->RowHeight();
		for (const Row &row : this->rows) {
			if (y + h > r.bottom) break;
			int right = r.right;
			for (auto it = row.buttons.rbegin(); it != row.buttons.rend(); ++it) {
				int bw = GetStringBoundingBox(it->first).width + ScaleGUITrad(12);
				Rect br{right - bw, y + 1, right, y + h - 2};
				DrawFrameRect(br, COLOUR_ORANGE, {});
				DrawString(br.left, br.right, y + ScaleGUITrad(3), it->first, TC_BLACK, SA_HOR_CENTER);
				this->hits.emplace_back(br, it->second);
				right = br.left - ScaleGUITrad(4);
			}
			DrawString(r.left, right, y + ScaleGUITrad(3), row.text, row.colour);
			y += h;
		}
	}

	void OnClick(Point pt, WidgetID widget, int) override
	{
		switch (widget) {
			case WID_WZF_ADD:
				ShowQueryString({}, STR_WARPZONE_FRIENDS_ADD_CAPTION, 33, this, CS_ALPHANUMERAL, {});
				return;
			case WID_WZF_SHARE:
				if (_hosting) {
					StopHosting();
				} else {
					StartHosting();
				}
				this->Update();
				return;
			case WID_WZF_REFRESH:
				Refresh();
				if (wz_client *c = Client(); c != nullptr) wz_list_rooms(c, 0);
				return;
			case WID_WZF_LIST: {
				int x = pt.x, y = pt.y; // widget rects are drawn relative to the window
				Debug(misc, 2, "[warpzone] friends click {},{} ({} buttons)", x, y, this->hits.size());
				for (auto &[rect, f] : this->hits) {
					if (x >= rect.left && x <= rect.right && y >= rect.top && y <= rect.bottom) {
						auto act = f;
						act();
						return;
					}
				}
				return;
			}
		}
	}

	void OnQueryTextFinished(std::optional<std::string> str) override
	{
		if (!str.has_value() || str->empty()) return;
		std::string account = Account(), text = *str;
		/* A friend code has 12 characters and no lower case; anything else is a name. */
		bool code = text.size() == 12 && std::none_of(text.begin(), text.end(), [](char c) { return std::islower(static_cast<unsigned char>(c)); });
		Background([account, text, code] {
			std::string r = Take(wz_friends_request(account.c_str(), code ? nullptr : text.c_str(), code ? text.c_str() : nullptr, nullptr));
			const char *e = r.empty() ? wz_last_error() : nullptr;
			std::lock_guard<std::mutex> lock(_mutex);
			_status = e != nullptr ? std::string(e) : GetString(STR_WARPZONE_FRIENDS_REQUEST_SENT);
		});
	}

	void OnRealtimeTick(uint delta_ms) override
	{
		this->acc += delta_ms;
		if (this->acc < 1000) return;
		this->acc = 0;
		static int n = 0;
		if (++n % 10 == 0) {
			Refresh();
			if (_client != nullptr) wz_list_rooms(_client, 0);
		}
		this->Update();
	}
};

void ShowWarpzoneFriends()
{
	CloseWindowById(WC_WARPZONE_FRIENDS, 0);
	new WarpzoneFriendsWindow();
}

void WarpzoneSocialShutdown()
{
	StopHosting();
	if (_client != nullptr) {
		wz_set_presence(_client, nullptr);
		wz_poll(_client);
		wz_destroy(_client);
		_client = nullptr;
	}
}

#endif /* WITH_WARPZONE_KIT */

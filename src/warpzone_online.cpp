/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/**
 * @file warpzone_online.cpp Warpzone build: online play over Warpzone rooms.
 *
 * The game stays OpenTTD's own multiplayer: the host is an OpenTTD server
 * (started from "Host game", OpenTTD's server setup), and while it runs a
 * Warpzone room stands in front of it (public, or friends-only for an
 * invite-only server; up to 32 players). Guests join the room (Online
 * window, a friend's game, a code, or the launcher's Join), sync the room's
 * mod set, and their OpenTTD client connects to 127.0.0.1:<port>: a local
 * listener whose TCP stream goes over Warpzone's encrypted peer channel to
 * the host — directly, or through Warpzone's relay when there is no direct
 * route — where it is handed to the OpenTTD server on 127.0.0.1. OpenTTD's
 * server list, invite codes and direct IPs keep working as before.
 *
 * Tunnel (channel 1, reliable): [type][conn id u16][payload]; OPEN, DATA, CLOSE.
 * Control (channel 2, reliable JSON): "ready" (host → guest: the server is
 * up, connect now), "view" (guest → host: where its main view looks),
 * "views" (host → all: everybody's), "result" (host → all: the ranked
 * match's placements, which everybody reports).
 *
 * Remote views: a toggle in the Online window splits the screen into the
 * own view and one view per other player, following where they look.
 *
 * Ranked: the queues of the descriptor's [[ladder]]; the matched host starts
 * a server with fixed rules (256x256, temperate, 1950, no AIs) and after
 * RANKED_YEARS game years the company values decide the placements.
 */

#include "stdafx.h"
#include "warpzone_online.h"
#include "warpzone_kit.h"
#include "command_func.h"
#include "company_base.h"
#include "company_func.h"
#include "debug.h"
#include "error.h"
#include "gfx_func.h"
#include "misc_cmd.h"
#include "openttd.h"
#include "querystring_gui.h"
#include "settings_type.h"
#include "strings_func.h"
#include "textbuf_gui.h"
#include "timer/timer_game_calendar.h"
#include "viewport_func.h"
#include "window_func.h"
#include "window_gui.h"
#include "zoom_func.h"
#include "genworld.h"
#include "progress.h"
#include "network/network_gui.h"
#include "network/network.h"
#include "network/network_func.h"
#include "network/network_internal.h"
#include "network/core/os_abstraction.h"
#include "table/strings.h"
#include "3rdparty/nlohmann/json.hpp"

#ifdef WITH_WARPZONE_KIT

#include <warpzone.h>

#include "safeguards.h"

using json = nlohmann::json;

static constexpr const char *GAME_ID = "transport-tycoon-deluxe";
static constexpr uint8_t CH_TUNNEL = 1;
static constexpr uint8_t CH_CTRL = 2;
static constexpr uint8_t T_OPEN = 1, T_DATA = 2, T_CLOSE = 3;
static constexpr size_t MAX_PAYLOAD = WZ_MAX_DATAGRAM - 3;
static constexpr int RANKED_YEARS = 3;
static constexpr int MAX_ROOM_PLAYERS = 32;

void WarpzoneShowStartServer(); // network_gui.cpp
static std::string RoomTitle();

/* ---- state ------------------------------------------------------------------------- */

enum class Role : uint8_t { None, Joining, Guest, Host };

struct Peer {
	std::string name;
	int64_t account = -1;
	bool connected = false;
	bool relayed = false;
	bool ready_sent = false;
	json view;
};

struct Conn {
	wz_peer peer;
	uint16_t id;
	SOCKET s;
	std::string out;
	bool closing = false;
	bool dead = false;
};

static Role _role = Role::None;
static json _room = json::object();
static std::string _room_code;
static std::map<wz_peer, Peer> _peers;
static std::vector<Conn> _conns;
static std::string _status;
static bool _host_requested = false; ///< "Host game": put a room in front of the next server, also a LAN one.
static bool _host_declined = false; ///< The player left the room of this server: no new one until it stops.

/* Guest. */
static wz_peer _host_peer = 0;
static bool _host_ready = false;
static bool _syncing = false;
static bool _ottd_connecting = false;
static SOCKET _listener = INVALID_SOCKET;
static uint16_t _listen_port = 0;
static uint16_t _next_conn = 1;

/* Who we are. */
static int64_t _my_account = -1;
static std::string _my_name;

/* Room list. */
static json _rooms = json::array();

/* Ladder. */
static std::string _queue;
static json _queue_status = json::object();
static std::string _match_id;
static bool _match_host = false;
static bool _match_starting = false;
static int32_t _match_end_year = 0;
static bool _match_reported = false;
static std::unique_ptr<GameSettings> _match_newgame_backup;
static std::string _match_result_text;

/* Remote views. */
static bool _remote_views = false;
static json _views = json::array();
static uint _view_acc = 0;

/* Launch. */
static std::vector<std::string> _launch_args;
static bool _launch_done = false;

bool WarpzoneOnlineActive()
{
	return _role != Role::None;
}

static void Dirty()
{
	SetWindowClassesDirty(WC_WARPZONE_ONLINE);
}

static void SetStatus(std::string s)
{
	_status = std::move(s);
	Dirty();
}

/* ---- sockets ----------------------------------------------------------------------- */

static void Send(wz_peer peer, uint8_t channel, const void *data, size_t len)
{
	wz_client *c = WarpzoneSocialClient();
	if (c != nullptr) wz_send(c, peer, channel, data, len, 1);
}

static void SendCtrl(wz_peer peer, const json &j)
{
	std::string s = j.dump();
	if (s.size() <= WZ_MAX_DATAGRAM) Send(peer, CH_CTRL, s.data(), s.size());
}

static void SendTunnel(wz_peer peer, uint8_t type, uint16_t id, const char *data = nullptr, size_t len = 0)
{
	char buf[WZ_MAX_DATAGRAM];
	buf[0] = static_cast<char>(type);
	buf[1] = static_cast<char>(id >> 8);
	buf[2] = static_cast<char>(id & 0xFF);
	if (len > 0) std::copy_n(data, len, buf + 3);
	Send(peer, CH_TUNNEL, buf, 3 + len);
}

static void CloseSocket(SOCKET &s)
{
	if (s != INVALID_SOCKET) closesocket(s);
	s = INVALID_SOCKET;
}

static void CloseConns(std::optional<wz_peer> peer = std::nullopt)
{
	for (Conn &c : _conns) {
		if (peer.has_value() && c.peer != *peer) continue;
		CloseSocket(c.s);
		c.dead = true;
	}
	std::erase_if(_conns, [](const Conn &c) { return c.dead; });
}

static Conn *FindConn(wz_peer peer, uint16_t id)
{
	for (Conn &c : _conns) {
		if (c.peer == peer && c.id == id && !c.dead) return &c;
	}
	return nullptr;
}

static sockaddr_in Loopback(uint16_t port)
{
	sockaddr_in a{};
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	a.sin_port = htons(port);
	return a;
}

/** Guest: the local port OpenTTD's client connects to. */
static bool OpenListener()
{
	if (_listener != INVALID_SOCKET) return true;
	SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
	if (s == INVALID_SOCKET) return false;
	sockaddr_in a = Loopback(0);
	socklen_t len = sizeof(a);
	if (bind(s, reinterpret_cast<sockaddr *>(&a), sizeof(a)) != 0 || listen(s, 4) != 0 ||
			getsockname(s, reinterpret_cast<sockaddr *>(&a), &len) != 0) {
		closesocket(s);
		return false;
	}
	SetNonBlocking(s);
	_listener = s;
	_listen_port = ntohs(a.sin_port);
	Debug(net, 1, "[warpzone] tunnel listens on 127.0.0.1:{}", _listen_port);
	return true;
}

/** Host: a guest's connection to our OpenTTD server. */
static void OpenToServer(wz_peer peer, uint16_t id)
{
	SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in a = Loopback(_settings_client.network.server_port);
	if (s == INVALID_SOCKET || connect(s, reinterpret_cast<sockaddr *>(&a), sizeof(a)) != 0) {
		if (s != INVALID_SOCKET) closesocket(s);
		Debug(net, 0, "[warpzone] tunnel: server port {} refused", _settings_client.network.server_port);
		SendTunnel(peer, T_CLOSE, id);
		return;
	}
	SetNonBlocking(s);
	SetNoDelay(s);
	_conns.push_back({peer, id, s});
	Debug(net, 2, "[warpzone] tunnel: peer {} conn {} open", peer, id);
}

static void OnTunnel(wz_peer peer, const uint8_t *data, size_t len)
{
	if (len < 3) return;
	uint8_t type = data[0];
	uint16_t id = static_cast<uint16_t>((data[1] << 8) | data[2]);
	switch (type) {
		case T_OPEN:
			if (_role == Role::Host) OpenToServer(peer, id);
			break;
		case T_DATA:
			if (Conn *c = FindConn(peer, id); c != nullptr) c->out.append(reinterpret_cast<const char *>(data + 3), len - 3);
			break;
		case T_CLOSE:
			if (Conn *c = FindConn(peer, id); c != nullptr) c->closing = true;
			break;
	}
}

/** Move bytes between the sockets and the peers. */
static void PumpSockets()
{
	if (_listener != INVALID_SOCKET && _role == Role::Guest && _host_ready) {
		for (;;) {
			SOCKET s = accept(_listener, nullptr, nullptr);
			if (s == INVALID_SOCKET) break;
			SetNonBlocking(s);
			SetNoDelay(s);
			uint16_t id = _next_conn++;
			_conns.push_back({_host_peer, id, s});
			SendTunnel(_host_peer, T_OPEN, id);
			Debug(net, 2, "[warpzone] tunnel: conn {} to the host", id);
		}
	}
	char buf[MAX_PAYLOAD];
	for (Conn &c : _conns) {
		if (c.dead) continue;
		while (!c.out.empty()) {
			ssize_t n = send(c.s, c.out.data(), static_cast<int>(std::min<size_t>(c.out.size(), 1 << 16)), 0);
			if (n > 0) {
				c.out.erase(0, n);
				continue;
			}
			if (n < 0 && NetworkError::GetLast().WouldBlock()) break;
			c.dead = true;
			break;
		}
		for (int i = 0; i < 1024 && !c.dead; i++) {
			ssize_t n = recv(c.s, buf, sizeof(buf), 0);
			if (n > 0) {
				SendTunnel(c.peer, T_DATA, c.id, buf, n);
				continue;
			}
			if (n < 0 && NetworkError::GetLast().WouldBlock()) break;
			c.dead = true; // closed or failed here: tell the other side
		}
		if (c.closing && c.out.empty()) c.dead = true;
		if (c.dead) {
			if (!c.closing) SendTunnel(c.peer, T_CLOSE, c.id);
			CloseSocket(c.s);
		}
	}
	std::erase_if(_conns, [](const Conn &c) { return c.dead; });
}

/* ---- rooms ------------------------------------------------------------------------- */

static std::string RoomTitle()
{
	std::string who = WarpzoneCurrentAccountName();
	if (who.empty()) who = _settings_client.network.client_name;
	std::string name = _settings_client.network.server_name.empty() ? who : _settings_client.network.server_name;
	return name;
}

static json Metadata()
{
	int companies = 0;
	for ([[maybe_unused]] const Company *c : Company::Iterate()) companies++;
	json m = {
		{"title", RoomTitle()},
		{"online", "1"},
		{"map", fmt::format("{}x{}", Map::SizeX(), Map::SizeY())},
		{"year", fmt::format("{}", TimerGameCalendar::year.base())},
		{"companies", fmt::format("{}", companies)},
	};
	if (!_network_server_invite_code.empty()) m["invite"] = _network_server_invite_code;
	if (!_match_id.empty()) m["ranked"] = "1";
	return m;
}

static void Leave()
{
	wz_client *c = WarpzoneSocialClient();
	CloseConns();
	CloseSocket(_listener);
	_listen_port = 0;
	if (_role == Role::Host) WarpzoneSocialReleaseRoom();
	if (_role != Role::None && c != nullptr) wz_leave(c);
	_role = Role::None;
	_room = json::object();
	_room_code.clear();
	_peers.clear();
	_host_ready = false;
	_syncing = false;
	_ottd_connecting = false;
	_views = json::array();
	_match_id.clear();
	_match_host = false;
	_match_starting = false;
	Dirty();
}

static void Host()
{
	wz_client *c = WarpzoneSocialClient();
	if (c == nullptr) return;
	WarpzoneSocialReleaseRoom(); // a "Let friends watch" room becomes this one
	bool friends = _settings_client.network.server_game_type == SERVER_GAME_TYPE_INVITE_ONLY;
	json opts = {
		{"max_players", Clamp<int>(_settings_client.network.max_clients, 2, MAX_ROOM_PLAYERS)},
		{"visibility", friends ? "friends" : "public"},
		{"entry", "open"},
		{"spectators", "friends"}, {"spectator_delay_s", 0}, {"max_spectators", 16},
		{"metadata", Metadata()},
	};
	std::string lockfile = WarpzoneModsActiveHash();
	if (!lockfile.empty()) opts["lockfile"] = lockfile;
	wz_host(c, opts.dump().c_str());
	_role = Role::Host;
	_host_requested = false;
	SetStatus(GetString(STR_WARPZONE_ONLINE_OPENING));
}

void WarpzoneOnlineJoin(const std::string &room, const std::string &code)
{
	wz_client *c = WarpzoneSocialClient();
	if (c == nullptr || !_network_available) return;
	if (_role != Role::None) Leave();
	_role = Role::Joining;
	if (!code.empty()) {
		wz_join_code(c, code.c_str());
	} else {
		wz_join(c, room.c_str(), nullptr, nullptr);
	}
	SetStatus(GetString(STR_WARPZONE_ONLINE_JOINING));
	ShowWarpzoneOnline();
}

/** Ranked: the matched host starts a server with the fixed rules. */
static void StartMatchServer()
{
	_match_newgame_backup = std::make_unique<GameSettings>(_settings_newgame);
	_settings_newgame.game_creation.map_x = 8;
	_settings_newgame.game_creation.map_y = 8;
	_settings_newgame.game_creation.landscape = LandscapeType::Temperate;
	_settings_newgame.game_creation.starting_year = TimerGameCalendar::Year{1950};
	_settings_newgame.difficulty.max_no_competitors = 0;
	_settings_client.network.server_game_type = SERVER_GAME_TYPE_LOCAL;
	if (_settings_client.network.server_name.empty()) _settings_client.network.server_name = RoomTitle();
	_match_starting = true;
	_match_reported = false;
	_match_result_text.clear();
	if (_networking) NetworkDisconnect();
	_is_network_server = true;
	StartNewGameWithoutGUI(GENERATE_NEW_SEED);
	SetStatus(GetString(STR_WARPZONE_ONLINE_MATCH_STARTING));
}

/** Ranked: company values decide; players sharing a company tie, players without one come last. */
static void FinishMatch()
{
	struct Entry { int64_t account; std::string name; Money value; bool has; };
	std::vector<Entry> players;
	auto add = [&](int64_t account, const std::string &name, int company) {
		const Company *c = (company >= 0 && company < MAX_COMPANIES) ? Company::GetIfValid(static_cast<CompanyID>(company)) : nullptr;
		players.push_back({account, name, c != nullptr ? CalculateCompanyValue(c) : Money(0), c != nullptr});
	};
	add(_my_account, _my_name, _local_company.base());
	for (auto &[id, p] : _peers) add(p.account, p.name, p.view.is_object() ? p.view.value("company", -1) : -1);
	std::sort(players.begin(), players.end(), [](const Entry &a, const Entry &b) {
		if (a.has != b.has) return a.has;
		return a.value > b.value;
	});
	json placements = json::array();
	std::string text;
	for (size_t i = 0; i < players.size(); i++) {
		bool tie = i > 0 && players[i].has == players[i - 1].has && (players[i].value == players[i - 1].value || !players[i].has);
		if (tie) {
			placements.back().push_back(players[i].account);
		} else {
			placements.push_back(json::array({players[i].account}));
		}
		text += fmt::format("{}{}. {}", text.empty() ? "" : ", ", placements.size(), players[i].name);
	}
	json result = {{"t", "result"}, {"match", _match_id}, {"placements", placements}, {"text", text}};
	for (auto &[id, p] : _peers) SendCtrl(id, result);
	wz_client *c = WarpzoneSocialClient();
	if (c != nullptr && _my_account >= 0) wz_report_match(c, _match_id.c_str(), json({{"placements", placements}}).dump().c_str());
	_match_reported = true;
	_match_result_text = text;
	Command<CMD_PAUSE>::Post(PauseMode::Normal, true);
	ShowErrorMessage(GetEncodedString(STR_WARPZONE_ONLINE_MATCH_OVER, text), {}, WL_INFO);
	Dirty();
}

/* ---- remote views ------------------------------------------------------------------ */

enum WarpzoneRemoteViewWidgets : WidgetID {
	WID_WZRV_CAPTION,
	WID_WZRV_VIEWPORT,
};

static constexpr std::initializer_list<NWidgetPart> _nested_remote_view_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, COLOUR_GREY),
		NWidget(WWT_CAPTION, COLOUR_GREY, WID_WZRV_CAPTION),
	EndContainer(),
	NWidget(WWT_PANEL, COLOUR_GREY),
		NWidget(NWID_VIEWPORT, INVALID_COLOUR, WID_WZRV_VIEWPORT), SetPadding(1, 1, 1, 1), SetMinimalSize(120, 80), SetResize(1, 1), SetFill(1, 1),
	EndContainer(),
};

static WindowDesc _remote_view_desc(
	WDP_MANUAL, {}, 0, 0,
	WC_WARPZONE_REMOTE_VIEW, WC_NONE,
	{},
	_nested_remote_view_widgets
);

struct WarpzoneRemoteViewWindow : Window {
	std::string who;
	int last_x = INT_MIN, last_y = INT_MIN;

	WarpzoneRemoteViewWindow(int number, std::string who) : Window(_remote_view_desc), who(std::move(who))
	{
		this->InitNested(number);
		this->GetWidget<NWidgetViewport>(WID_WZRV_VIEWPORT)->InitializeViewport(this, TileIndex{0}, ScaleZoomGUI(ZoomLevel::Viewport));
	}

	std::string GetWidgetString(WidgetID widget, StringID stringid) const override
	{
		if (widget == WID_WZRV_CAPTION) return GetString(STR_WARPZONE_ONLINE_VIEW_OF, this->who);
		return this->Window::GetWidgetString(widget, stringid);
	}

	void Follow(int x, int y)
	{
		if (x == this->last_x && y == this->last_y) return;
		this->last_x = x;
		this->last_y = y;
		this->viewport->dest_scrollpos_x = x - this->viewport->virtual_width / 2;
		this->viewport->dest_scrollpos_y = y - this->viewport->virtual_height / 2;
		this->viewport->follow_vehicle = VehicleID::Invalid();
	}

	void OnResize() override
	{
		if (this->viewport != nullptr) this->GetWidget<NWidgetViewport>(WID_WZRV_VIEWPORT)->UpdateViewportCoordinates(this);
	}

	void OnScroll(Point delta) override
	{
		this->viewport->scrollpos_x += ScaleByZoom(delta.x, this->viewport->zoom);
		this->viewport->scrollpos_y += ScaleByZoom(delta.y, this->viewport->zoom);
		this->viewport->dest_scrollpos_x = this->viewport->scrollpos_x;
		this->viewport->dest_scrollpos_y = this->viewport->scrollpos_y;
	}

	bool OnRightClick(Point, WidgetID widget) override { return widget == WID_WZRV_VIEWPORT; }

	void OnMouseWheel(int wheel, WidgetID widget) override
	{
		if (widget == WID_WZRV_VIEWPORT) ZoomInOrOutToCursorWindow(wheel < 0, this);
	}
};

/** Everybody but us. */
static std::vector<json> OtherViews()
{
	std::vector<json> out;
	for (const json &v : _views) {
		if (!v.is_object()) continue;
		if (_my_account >= 0 && v.value("account", int64_t(-1)) == _my_account) continue;
		if (_my_account < 0 && v.value("name", "") == _settings_client.network.client_name) continue;
		out.push_back(v);
	}
	return out;
}

static void CloseRemoteViews()
{
	CloseWindowByClass(WC_WARPZONE_REMOTE_VIEW);
}

/** Split screen: the own view in the first cell, one cell per other player. */
static void LayoutRemoteViews()
{
	std::vector<json> others = OtherViews();
	int have = 0;
	for (Window *w : Window::Iterate()) {
		if (w->window_class == WC_WARPZONE_REMOTE_VIEW) have++;
	}
	if (have != static_cast<int>(others.size())) {
		CloseRemoteViews();
		int cells = static_cast<int>(others.size()) + 1;
		int cols = 1;
		while (cols * cols < cells) cols++;
		int rows = (cells + cols - 1) / cols;
		int top = GetMainViewTop(), height = GetMainViewBottom() - top;
		int cw = _screen.width / cols, ch = height / rows;
		for (int i = 0; i < static_cast<int>(others.size()); i++) {
			int cell = i + 1;
			auto *w = new WarpzoneRemoteViewWindow(i, others[i].value("name", "?"));
			w->left = (cell % cols) * cw;
			w->top = top + (cell / cols) * ch;
			ResizeWindow(w, cw - w->width, ch - w->height);
			w->SetDirty();
		}
	}
	for (Window *w : Window::Iterate()) {
		if (w->window_class != WC_WARPZONE_REMOTE_VIEW) continue;
		size_t i = w->window_number;
		if (i >= others.size()) continue;
		static_cast<WarpzoneRemoteViewWindow *>(w)->who = others[i].value("name", "?");
		static_cast<WarpzoneRemoteViewWindow *>(w)->Follow(others[i].value("x", 0), others[i].value("y", 0));
		w->SetWidgetDirty(WID_WZRV_CAPTION);
	}
}

bool WarpzoneOnlineRemoteViews()
{
	return _remote_views;
}

static void ToggleRemoteViews()
{
	_remote_views = !_remote_views;
	if (_remote_views) {
		LayoutRemoteViews();
	} else {
		CloseRemoteViews();
	}
	Dirty();
}

static json MyView()
{
	json v = {{"name", _settings_client.network.client_name}, {"account", _my_account}, {"company", _local_company.base()}};
	const Window *w = GetMainWindow();
	if (w != nullptr && w->viewport != nullptr) {
		v["x"] = w->viewport->scrollpos_x + w->viewport->virtual_width / 2;
		v["y"] = w->viewport->scrollpos_y + w->viewport->virtual_height / 2;
	}
	return v;
}

/* ---- events -------------------------------------------------------------------------- */

static void OnCtrl(wz_peer peer, const uint8_t *data, size_t len)
{
	json j = json::parse(std::string_view(reinterpret_cast<const char *>(data), len), nullptr, false);
	if (!j.is_object()) return;
	std::string t = j.value("t", "");
	if (t == "ready" && _role == Role::Guest) {
		_host_peer = peer;
		_host_ready = true;
		Dirty();
	} else if (t == "view" && _role == Role::Host) {
		auto it = _peers.find(peer);
		if (it == _peers.end()) return;
		j["account"] = it->second.account; // the room says who it is, not the message
		it->second.view = j;
	} else if (t == "views" && _role == Role::Guest) {
		_views = j.value("list", json::array());
		if (_remote_views) LayoutRemoteViews();
	} else if (t == "result" && _role == Role::Guest && j.value("match", "") == _match_id && !_match_reported) {
		wz_client *c = WarpzoneSocialClient();
		if (c != nullptr) wz_report_match(c, _match_id.c_str(), json({{"placements", j["placements"]}}).dump().c_str());
		_match_reported = true;
		_match_result_text = j.value("text", "");
		ShowErrorMessage(GetEncodedString(STR_WARPZONE_ONLINE_MATCH_OVER, _match_result_text), {}, WL_INFO);
		Dirty();
	}
}

bool WarpzoneOnlineEvent(const wz_event &ev)
{
	std::string body = ev.json != nullptr ? ev.json : "{}";
	json j = json::parse(body, nullptr, false);
	if (!j.is_object() && !j.is_array()) j = json::object();
	switch (ev.type) {
		case WZ_EVENT_LOGGED_IN:
			if (j.is_object() && j.contains("account") && j["account"].is_object()) {
				_my_account = j["account"].value("id", int64_t(-1));
				_my_name = j["account"].value("username", "");
			}
			return false;

		case WZ_EVENT_REGISTERED:
			if (j.is_object()) {
				_my_account = j.value("id", int64_t(-1));
				_my_name = j.value("username", "");
			}
			return false;

		case WZ_EVENT_ROOM_LIST:
			if (j.is_array()) _rooms = j;
			Dirty();
			return false; // the Friends window lists them too

		case WZ_EVENT_ROOM_HOSTED:
			if (_role != Role::Host) return false;
			_room = j.value("room", json::object());
			_room_code = j.contains("code") && j["code"].is_string() ? j["code"].get<std::string>() : std::string{};
			WarpzoneSocialAdoptRoom(_room.value("id", ""));
			SetStatus(GetString(STR_WARPZONE_ONLINE_HOSTING));
			Debug(net, 1, "[warpzone] room {} (code {}) in front of the server", _room.value("id", ""), _room_code);
			return true;

		case WZ_EVENT_ROOM_JOINED: {
			if (WarpzoneSocialWatching()) return false;
			_room = j.value("room", json::object());
			if (j.value("host", false)) {
				_role = Role::Host;
				if (!_match_id.empty() && _match_host) StartMatchServer();
				return true;
			}
			_role = Role::Guest;
			_host_ready = false;
			_ottd_connecting = false;
			std::string lockfile = _room.contains("lockfile") && _room["lockfile"].is_string() ? _room["lockfile"].get<std::string>() : std::string{};
			if (!lockfile.empty() && lockfile != WarpzoneModsActiveHash()) {
				_syncing = true;
				wz_sync_mods(WarpzoneSocialClient(), lockfile.c_str());
				SetStatus(GetString(STR_WARPZONE_ONLINE_SYNCING_MODS));
			} else {
				SetStatus(GetString(STR_WARPZONE_ONLINE_WAITING_HOST));
			}
			Debug(net, 1, "[warpzone] joined room {}", _room.value("id", ""));
			return true;
		}

		case WZ_EVENT_KNOCKING:
			if (_role != Role::Joining) return false;
			SetStatus(GetString(STR_WARPZONE_ONLINE_KNOCKING));
			return true;

		case WZ_EVENT_KNOCK_DENIED:
			if (_role != Role::Joining) return false;
			Leave();
			SetStatus(GetString(STR_WARPZONE_ONLINE_DENIED));
			return true;

		case WZ_EVENT_KNOCK:
			if (_role != Role::Host) return false;
			wz_answer_knock(WarpzoneSocialClient(), j.value("knock", "").c_str(), 1);
			return true;

		case WZ_EVENT_PEER_JOINED:
			if (_role == Role::None) return false;
			_peers[ev.peer].name = j.value("username", "?");
			_peers[ev.peer].account = j.value("account", int64_t(-1));
			Dirty();
			return true;

		case WZ_EVENT_PEER_CONNECTED:
		case WZ_EVENT_PEER_PATH:
			if (_role == Role::None) return false;
			_peers[ev.peer].connected = true;
			_peers[ev.peer].relayed = j.value("relayed", false);
			Debug(net, 1, "[warpzone] peer {} {} ({})", ev.peer, _peers[ev.peer].name, _peers[ev.peer].relayed ? "relayed" : "direct");
			Dirty();
			return true;

		case WZ_EVENT_PEER_DATA:
			if (ev.channel == CH_TUNNEL && _role != Role::None) {
				OnTunnel(ev.peer, ev.data, ev.len);
				return true;
			}
			if (ev.channel == CH_CTRL && _role != Role::None) {
				OnCtrl(ev.peer, ev.data, ev.len);
				return true;
			}
			return false;

		case WZ_EVENT_PEER_LEFT:
			if (_role == Role::None) return false;
			CloseConns(ev.peer);
			_peers.erase(ev.peer);
			Dirty();
			return true;

		case WZ_EVENT_ROOM_CLOSED:
		case WZ_EVENT_KICKED: {
			if (_role == Role::None) return false;
			/* Not ours: e.g. the friends-watch room this one replaced. */
			std::string closed = j.is_object() && j.contains("room") && j["room"].is_string() ? j["room"].get<std::string>() : std::string{};
			std::string mine = _room.value("id", "");
			if (_role == Role::Host && mine.empty()) return false;
			if (!closed.empty() && !mine.empty() && closed != mine) return false;
			Leave();
			SetStatus(GetString(STR_WARPZONE_ONLINE_CLOSED));
			return true;
		}

		case WZ_EVENT_QUEUED:
			_queue_status = j;
			Dirty();
			return true;

		case WZ_EVENT_MATCH_FOUND:
			if (_role != Role::None) Leave();
			_match_id = j.value("match_id", "");
			_match_host = j.value("host", false);
			_queue.clear();
			_role = Role::Joining;
			SetStatus(GetString(STR_WARPZONE_ONLINE_MATCH_FOUND));
			Debug(net, 1, "[warpzone] match {} found, host {}", _match_id, _match_host);
			return true;

		case WZ_EVENT_MATCH_FINISHED:
			SetStatus(GetString(STR_WARPZONE_ONLINE_MATCH_RATED, j.value("state", "")));
			Debug(net, 1, "[warpzone] match {}: {}", j.value("match_id", ""), j.value("state", ""));
			return true;

		case WZ_EVENT_MATCH_REPORTED:
			return true;

		case WZ_EVENT_MODS_PROGRESS:
			SetStatus(GetString(STR_WARPZONE_ONLINE_SYNCING_PROGRESS, j.value("done", 0) / 1024, j.value("total", 0) / 1024));
			return true;

		case WZ_EVENT_MODS_SYNCED:
			_syncing = false;
			WarpzoneModsApplySynced();
			SetStatus(GetString(STR_WARPZONE_ONLINE_WAITING_HOST));
			return true;

		case WZ_EVENT_ERROR:
			if (_role != Role::None || !_queue.empty()) {
				std::string op = j.value("op", "");
				SetStatus(j.value("message", body));
				if (_role == Role::Joining || (_syncing && op.find("mod") != std::string::npos)) Leave();
				if (op.find("queue") != std::string::npos) _queue.clear();
			}
			return false;

		default:
			return false;
	}
}

/* ---- every frame ----------------------------------------------------------------------- */

void WarpzoneOnlineParseLaunch(int argc, const char *const *argv)
{
	bool wanted = false;
	for (int i = 0; i < argc; i++) {
		std::string_view a = argv[i];
		_launch_args.emplace_back(a);
		wanted |= a.starts_with("--warpzone-join") || a.starts_with("--warpzone-code") || a.starts_with("--warpzone-host") || a.starts_with("warpzone://");
	}
	if (!wanted) _launch_done = true;
}

static void HandleLaunch()
{
	_launch_done = true;
	wz_client *c = WarpzoneSocialClient();
	if (c == nullptr) return;
	std::vector<const char *> argv;
	for (const std::string &a : _launch_args) argv.push_back(a.c_str());
	int r = wz_handle_launch(c, static_cast<int>(argv.size()), argv.data());
	Debug(net, 1, "[warpzone] launch: {}", r);
	if (r == 1) {
		_role = Role::Joining;
		SetStatus(GetString(STR_WARPZONE_ONLINE_JOINING));
		ShowWarpzoneOnline();
	} else if (r == 2) {
		_host_requested = true;
		if (_settings_client.network.server_name.empty()) _settings_client.network.server_name = RoomTitle();
		WarpzoneShowStartServer();
	}
}

void WarpzoneOnlineTick()
{
	if (!_launch_done && _game_mode == GM_MENU && !HasModalProgress()) HandleLaunch();

	bool server_up = _network_server && _game_mode == GM_NORMAL && !HasModalProgress();
	if (!_network_server) _host_declined = false;

	/* A room in front of every OpenTTD server that is not just for the LAN. */
	if (_role == Role::None && server_up && !_network_dedicated && !_host_declined && _match_id.empty() &&
			(_host_requested || _settings_client.network.server_game_type != SERVER_GAME_TYPE_LOCAL)) {
		Host();
	}
	if (_role == Role::Host && !_network_server && !_match_starting) {
		Leave();
		SetStatus(GetString(STR_WARPZONE_ONLINE_SERVER_STOPPED));
	}

	if (_role == Role::Host && server_up) {
		if (_match_starting) {
			/* The match's server runs: the player's own new-game settings come back. */
			_match_starting = false;
			if (_match_newgame_backup != nullptr) _settings_newgame = *_match_newgame_backup;
			_match_newgame_backup.reset();
			_match_end_year = TimerGameCalendar::year.base() + RANKED_YEARS;
			if (wz_client *c = WarpzoneSocialClient(); c != nullptr) wz_set_metadata(c, Metadata().dump().c_str());
			SetStatus(GetString(STR_WARPZONE_ONLINE_MATCH_RUNNING, _match_end_year));
		}
		for (auto &[id, p] : _peers) {
			if (p.connected && !p.ready_sent) {
				SendCtrl(id, json{{"t", "ready"}});
				p.ready_sent = true;
			}
		}
		if (!_match_id.empty() && !_match_reported && _match_end_year > 0 && TimerGameCalendar::year.base() >= _match_end_year) FinishMatch();
	}

	/* Guest: connect OpenTTD's client through the tunnel once the host's server is up. */
	if (_role == Role::Guest && _host_ready && !_syncing && !_ottd_connecting && !HasModalProgress()) {
		if (OpenListener()) {
			_ottd_connecting = true;
			if (_networking) NetworkDisconnect();
			NetworkClientConnectGame(fmt::format("127.0.0.1:{}", _listen_port), COMPANY_NEW_COMPANY);
			SetStatus(GetString(STR_WARPZONE_ONLINE_CONNECTED));
		}
	}

	if (_role == Role::Host || _role == Role::Guest) PumpSockets();

	/* Views and metadata once a second. */
	static auto last = std::chrono::steady_clock::now();
	auto now = std::chrono::steady_clock::now();
	_view_acc += static_cast<uint>(std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count());
	last = now;
	if (_view_acc >= 1000) {
		static int seconds = 0;
		_view_acc = 0;
		seconds++;
		wz_client *c = WarpzoneSocialClient();
		if (_role == Role::Guest && _host_ready && _game_mode == GM_NORMAL) {
			json v = MyView();
			v["t"] = "view";
			SendCtrl(_host_peer, v);
		} else if (_role == Role::Host && server_up && c != nullptr) {
			json list = json::array({MyView()});
			for (auto &[id, p] : _peers) {
				if (p.view.is_object()) list.push_back(p.view);
			}
			_views = list;
			json msg = {{"t", "views"}, {"list", list}};
			for (auto &[id, p] : _peers) {
				if (p.connected) SendCtrl(id, msg);
			}
			if (_remote_views) LayoutRemoteViews();
			if (seconds % 15 == 0 && _room.contains("id")) wz_set_metadata(c, Metadata().dump().c_str());
		}
		if (_role != Role::None) Dirty();
	}
	if (_remote_views && _game_mode != GM_NORMAL) {
		_remote_views = false;
		CloseRemoteViews();
	}
}

void WarpzoneOnlineShutdown()
{
	if (_role != Role::None) Leave();
}

/* ---- the window ------------------------------------------------------------------------ */

enum WarpzoneOnlineWidgets : WidgetID {
	WID_WZO_STATUS,
	WID_WZO_LIST,
	WID_WZO_HOST,
	WID_WZO_CODE,
	WID_WZO_REFRESH,
	WID_WZO_LEAVE,
	WID_WZO_RANKED_DUEL,
	WID_WZO_RANKED_FFA,
	WID_WZO_VIEWS,
	WID_WZO_OPENTTD,
};

static constexpr std::initializer_list<NWidgetPart> _nested_online_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, COLOUR_BROWN),
		NWidget(WWT_CAPTION, COLOUR_BROWN), SetStringTip(STR_WARPZONE_ONLINE_CAPTION),
	EndContainer(),
	NWidget(WWT_PANEL, COLOUR_BROWN),
		NWidget(WWT_EMPTY, INVALID_COLOUR, WID_WZO_STATUS), SetMinimalSize(480, 28), SetFill(1, 0), SetPadding(4, 8, 4, 8),
		NWidget(WWT_EMPTY, INVALID_COLOUR, WID_WZO_LIST), SetMinimalSize(480, 220), SetFill(1, 1), SetPadding(4, 8, 4, 8),
	EndContainer(),
	NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
		NWidget(WWT_PUSHTXTBTN, COLOUR_ORANGE, WID_WZO_HOST), SetStringTip(STR_WARPZONE_ONLINE_HOST), SetFill(1, 0),
		NWidget(WWT_PUSHTXTBTN, COLOUR_ORANGE, WID_WZO_CODE), SetStringTip(STR_WARPZONE_ONLINE_JOIN_CODE), SetFill(1, 0),
		NWidget(WWT_PUSHTXTBTN, COLOUR_ORANGE, WID_WZO_REFRESH), SetStringTip(STR_WARPZONE_FRIENDS_REFRESH), SetFill(1, 0),
		NWidget(WWT_PUSHTXTBTN, COLOUR_ORANGE, WID_WZO_LEAVE), SetStringTip(STR_WARPZONE_ONLINE_LEAVE), SetFill(1, 0),
	EndContainer(),
	NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
		NWidget(WWT_PUSHTXTBTN, COLOUR_YELLOW, WID_WZO_RANKED_DUEL), SetStringTip(STR_WARPZONE_ONLINE_RANKED_DUEL), SetFill(1, 0),
		NWidget(WWT_PUSHTXTBTN, COLOUR_YELLOW, WID_WZO_RANKED_FFA), SetStringTip(STR_WARPZONE_ONLINE_RANKED_FFA), SetFill(1, 0),
		NWidget(WWT_TEXTBTN, COLOUR_ORANGE, WID_WZO_VIEWS), SetStringTip(STR_WARPZONE_ONLINE_VIEWS), SetFill(1, 0),
		NWidget(WWT_PUSHTXTBTN, COLOUR_ORANGE, WID_WZO_OPENTTD), SetStringTip(STR_WARPZONE_ONLINE_OPENTTD), SetFill(1, 0),
	EndContainer(),
};

static WindowDesc _online_desc(
	WDP_CENTER, {}, 0, 0,
	WC_WARPZONE_ONLINE, WC_NONE,
	{},
	_nested_online_widgets
);

static void Queue(const std::string &queue)
{
	wz_client *c = WarpzoneSocialClient();
	if (c == nullptr) return;
	if (_queue == queue) {
		wz_leave_queue(c);
		_queue.clear();
		_queue_status = json::object();
		SetStatus({});
		return;
	}
	if (_role != Role::None) Leave();
	std::string ruleset = WarpzoneModsActiveHash();
	wz_queue(c, queue.c_str(), ruleset.empty() ? nullptr : ruleset.c_str());
	_queue = queue;
	SetStatus(GetString(STR_WARPZONE_ONLINE_QUEUED));
}

struct WarpzoneOnlineWindow : Window {
	mutable std::vector<std::pair<Rect, std::function<void()>>> hits;
	uint acc = 0;

	WarpzoneOnlineWindow() : Window(_online_desc)
	{
		this->InitNested(0);
		if (wz_client *c = WarpzoneSocialClient(); c != nullptr) wz_list_rooms(c, 0);
		this->OnInvalidateData();
	}

	void OnInvalidateData([[maybe_unused]] int data = 0, [[maybe_unused]] bool gui_scope = true) override
	{
		this->SetWidgetLoweredState(WID_WZO_VIEWS, _remote_views);
		this->SetWidgetLoweredState(WID_WZO_RANKED_DUEL, _queue == "duel");
		this->SetWidgetLoweredState(WID_WZO_RANKED_FFA, _queue == "ffa");
		this->SetWidgetDisabledState(WID_WZO_LEAVE, _role == Role::None);
		this->SetWidgetDisabledState(WID_WZO_HOST, _role != Role::None);
		this->SetWidgetDisabledState(WID_WZO_VIEWS, _role == Role::None || _role == Role::Joining);
	}

	int RowHeight() const { return GetCharacterHeight(FS_NORMAL) + ScaleGUITrad(6); }

	void UpdateWidgetSize(WidgetID widget, Dimension &size, const Dimension &, Dimension &, Dimension &) override
	{
		if (widget == WID_WZO_LIST) size.height = std::max<uint>(size.height, 12 * this->RowHeight());
		if (widget == WID_WZO_STATUS) size.height = std::max<uint>(size.height, 2 * GetCharacterHeight(FS_NORMAL));
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		if (widget == WID_WZO_STATUS) {
			std::string line;
			switch (_role) {
				case Role::None: line = GetString(STR_WARPZONE_ONLINE_NOT_IN_ROOM); break;
				case Role::Joining: line = GetString(STR_WARPZONE_ONLINE_JOINING); break;
				case Role::Guest: line = GetString(STR_WARPZONE_ONLINE_IN_ROOM, _room.value("host", "?"), _peers.size() + 1); break;
				case Role::Host: line = GetString(STR_WARPZONE_ONLINE_YOUR_ROOM, _room_code.empty() ? std::string("-") : _room_code, _peers.size() + 1); break;
			}
			if (!_queue.empty()) line += " · " + GetString(STR_WARPZONE_ONLINE_QUEUE_STATUS, _queue, _queue_status.value("waiting", 0));
			DrawString(r.left, r.right, r.top, line, TC_WHITE);
			std::string second = _status;
			if (!_match_result_text.empty()) second = GetString(STR_WARPZONE_ONLINE_MATCH_RESULT, _match_result_text) + (second.empty() ? "" : " · " + second);
			DrawString(r.left, r.right, r.top + GetCharacterHeight(FS_NORMAL), second, TC_GREY);
			return;
		}
		if (widget != WID_WZO_LIST) return;
		this->hits.clear();
		int h = this->RowHeight();
		int y = r.top;
		auto row = [&](const std::string &text, TextColour colour, std::string button = {}, std::function<void()> act = {}) {
			if (y + h > r.bottom) return;
			int right = r.right;
			if (!button.empty()) {
				int bw = GetStringBoundingBox(button).width + ScaleGUITrad(12);
				Rect br{r.right - bw, y + 1, r.right, y + h - 2};
				DrawFrameRect(br, COLOUR_ORANGE, {});
				DrawString(br.left, br.right, y + ScaleGUITrad(3), button, TC_BLACK, SA_HOR_CENTER);
				this->hits.emplace_back(br, std::move(act));
				right = br.left - ScaleGUITrad(4);
			}
			DrawString(r.left, right, y + ScaleGUITrad(3), text, colour);
			y += h;
		};
		if (_role == Role::Host || _role == Role::Guest) {
			row(GetString(STR_WARPZONE_ONLINE_PLAYERS), TC_GOLD);
			wz_client *c = WarpzoneSocialClient();
			for (const auto &[id, p] : _peers) {
				int rtt = c != nullptr ? wz_peer_rtt_ms(c, id) : -1;
				std::string how = !p.connected ? GetString(STR_WARPZONE_ONLINE_PEER_CONNECTING) :
						GetString(p.relayed ? STR_WARPZONE_ONLINE_PEER_RELAYED : STR_WARPZONE_ONLINE_PEER_DIRECT, std::max(rtt, 0));
				row(p.name + " · " + how, TC_WHITE);
			}
			if (_peers.empty()) row(GetString(STR_WARPZONE_ONLINE_NOBODY_YET), TC_GREY);
		}
		row(GetString(STR_WARPZONE_ONLINE_GAMES), TC_GOLD);
		int n = 0;
		std::string mine = _room.value("id", "");
		for (const json &room : _rooms) {
			if (!room.is_object() || room.value("game", GAME_ID) != GAME_ID) continue;
			json meta = room.contains("metadata") && room["metadata"].is_object() ? room["metadata"] : json::object();
			if (meta.value("online", "") != "1") continue;
			std::string id = room.value("id", "");
			if (id == mine) continue;
			std::string text = GetString(STR_WARPZONE_ONLINE_ROOM_LINE, meta.value("title", room.value("name", id)), room.value("players", 0), room.value("max_players", 0),
					meta.value("map", "?"), meta.value("year", "?"));
			if (room.contains("lockfile") && room["lockfile"].is_string()) text += " · " + GetString(STR_WARPZONE_ONLINE_ROOM_MODS);
			row(text, TC_WHITE, GetString(STR_WARPZONE_FRIENDS_JOIN), [id]() { WarpzoneOnlineJoin(id, {}); });
			n++;
		}
		if (n == 0) row(GetString(STR_WARPZONE_ONLINE_NO_GAMES), TC_GREY);
	}

	void OnClick(Point pt, WidgetID widget, int) override
	{
		switch (widget) {
			case WID_WZO_HOST:
				_host_requested = true;
				if (_settings_client.network.server_name.empty()) _settings_client.network.server_name = RoomTitle();
				WarpzoneShowStartServer();
				return;
			case WID_WZO_CODE:
				ShowQueryString({}, STR_WARPZONE_ONLINE_JOIN_CODE, 33, this, CS_ALPHANUMERAL, {});
				return;
			case WID_WZO_REFRESH:
				if (wz_client *c = WarpzoneSocialClient(); c != nullptr) wz_list_rooms(c, 0);
				return;
			case WID_WZO_LEAVE:
				if (_role == Role::Host) _host_declined = true;
				Leave();
				SetStatus({});
				break;
			case WID_WZO_RANKED_DUEL: Queue("duel"); break;
			case WID_WZO_RANKED_FFA: Queue("ffa"); break;
			case WID_WZO_VIEWS: ToggleRemoteViews(); break;
			case WID_WZO_OPENTTD: ShowNetworkGameWindow(); return;
			case WID_WZO_LIST:
				for (auto &[rect, f] : this->hits) {
					if (pt.x >= rect.left && pt.x <= rect.right && pt.y >= rect.top && pt.y <= rect.bottom) {
						auto act = f;
						act();
						return;
					}
				}
				return;
		}
		this->OnInvalidateData();
		this->SetDirty();
	}

	void OnQueryTextFinished(std::optional<std::string> str) override
	{
		if (!str.has_value() || str->empty()) return;
		WarpzoneOnlineJoin({}, *str);
	}

	void OnRealtimeTick(uint delta_ms) override
	{
		this->acc += delta_ms;
		if (this->acc < 500) return;
		this->acc = 0;
		static int n = 0;
		if (++n % 20 == 0 && _role == Role::None) {
			if (wz_client *c = WarpzoneSocialClient(); c != nullptr) wz_list_rooms(c, 0);
		}
		this->OnInvalidateData();
		this->SetDirty();
	}
};

void ShowWarpzoneOnline()
{
	if (BringWindowToFrontById(WC_WARPZONE_ONLINE, 0) != nullptr) return;
	new WarpzoneOnlineWindow();
}

void WarpzoneOnlineToggleRemoteViews()
{
	ToggleRemoteViews();
}

#endif /* WITH_WARPZONE_KIT */

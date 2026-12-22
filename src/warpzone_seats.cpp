/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/**
 * @file warpzone_seats.cpp Warpzone build: local multiplayer on one computer.
 *
 * Up to 12 seats: seat 0 is keyboard and mouse (and the first controller),
 * every further controller that presses START joins as another seat.
 *
 * Split screen: every seat gets its own view of the map (a window of class
 * WC_MAIN_WINDOW numbered by the seat) in a grid between toolbar and status
 * bar, its own cursor, its own company (or a company shared with others) and
 * its own windows. OpenTTD keeps its input state in globals (_cursor, the
 * mouse buttons, _thd, _local_company, window.cpp's drag and focus state), so
 * a seat's input is handled, and its windows drawn and closed, with that
 * seat's copy of the globals swapped in (WarpzoneSeatScope). Window searches
 * only see the active seat's windows (and the shared ones: toolbar, status
 * bar, news, errors), so two players can both have a rail toolbar open.
 *
 * Hot-seat: one shared screen; the players take turns, a button on another
 * player's controller (or "Next player") hands the screen to them.
 *
 * Companies: offline every seat can start its own company, play any company
 * (several seats may share one), hand a company to an AI or take it back,
 * remove companies and add AI companies (CCA_WARPZONE_* in company_cmd.cpp).
 * Online the local seats share the computer's company.
 *
 * Resilient: a seat's controller going away pauses the game until a
 * controller is back; a server pauses when a playing client loses the
 * connection and unpauses when it is back; a client that lost the connection
 * joins the same company again by itself.
 */

#include "stdafx.h"
#include "warpzone_seats.h"
#include "warpzone_pad.h"
#include "warpzone_warp.h"
#include "warpzone_online.h"
#include "command_func.h"
#include "company_base.h"
#include "company_cmd.h"
#include "company_func.h"
#include "error.h"
#include "fios.h"
#include "gfx_func.h"
#include "misc_cmd.h"
#include "openttd.h"
#include "palette_func.h"
#include "rail_type.h"
#include "road_type.h"
#include "strings_func.h"
#include "tilehighlight_func.h"
#include "viewport_func.h"
#include "window_func.h"
#include "window_gui.h"
#include "zoom_func.h"
#include "network/network.h"
#include "network/network_func.h"
#include "network/network_gui.h"
#include "table/sprites.h"
#include "table/strings.h"

#include <set>

#include "safeguards.h"

extern RailType _cur_railtype;
extern RoadType _cur_roadtype;
Window *WarpzoneNewSeatView(WindowNumber number); // main_gui.cpp

uint8_t _warpzone_active_seat = 0;
bool _warpzone_split = false;

/** What one seat has of OpenTTD's input globals. */
struct SeatContext {
	/* The logical part of _cursor (not where the real cursor was drawn). */
	Point pos{}, delta{};
	int wheel = 0;
	bool fix_at = false, wheel_moved = false;
	float v_wheel = 0, h_wheel = 0;
	std::vector<CursorSprite> sprites;
	Point total_offs{}, total_size{};
	std::span<const AnimCursor> animate_list{};
	std::span<const AnimCursor>::iterator animate_cur{};
	uint animate_timeout = 0;
	bool in_window = true, vehchain = false;

	bool left_down = false, left_clicked = false, right_down = false, right_clicked = false;
	bool ctrl = false, shift = false;
	TileHighlightData thd{};
	CompanyID local_company = COMPANY_SPECTATOR, current_company = COMPANY_SPECTATOR;
	RailType railtype{};
	RoadType roadtype{};
	WarpzoneWindowInput win;
};

/** One local player. */
struct Seat {
	bool used = false;
	int pad = -1; ///< Controller slot (warpzone_pad.cpp), -1 none.
	bool waiting = false; ///< Its controller went away: waiting for one.
	CompanyID company = COMPANY_SPECTATOR; ///< Its company while it is not split screen (hot-seat).
	SeatContext ctx; ///< Its input state while another seat is active.
	Rect cell{}; ///< Its part of the screen (split screen).
	Rect cursor_drawn{}; ///< Where its cursor was drawn (dirty when it moves).
	bool cursor_shown = false;
};

static std::array<Seat, WARPZONE_MAX_SEATS> _seats;
static bool _hot_seat = false; ///< Players take turns on one screen instead of split screen.
static int _hot_turn = 0; ///< Hot-seat: whose turn it is.
static bool _paused_by_seats = false; ///< We paused because a controller went away.
static std::set<int> _join_hinted; ///< Controllers told how to join.

static void SwapContext(SeatContext &c)
{
	CursorVars &k = _cursor;
	std::swap(k.pos, c.pos);
	std::swap(k.delta, c.delta);
	std::swap(k.wheel, c.wheel);
	std::swap(k.fix_at, c.fix_at);
	std::swap(k.wheel_moved, c.wheel_moved);
	std::swap(k.v_wheel, c.v_wheel);
	std::swap(k.h_wheel, c.h_wheel);
	std::swap(k.sprites, c.sprites);
	std::swap(k.total_offs, c.total_offs);
	std::swap(k.total_size, c.total_size);
	std::swap(k.animate_list, c.animate_list);
	std::swap(k.animate_cur, c.animate_cur);
	std::swap(k.animate_timeout, c.animate_timeout);
	std::swap(k.in_window, c.in_window);
	std::swap(k.vehchain, c.vehchain);
	std::swap(_left_button_down, c.left_down);
	std::swap(_left_button_clicked, c.left_clicked);
	std::swap(_right_button_down, c.right_down);
	std::swap(_right_button_clicked, c.right_clicked);
	std::swap(_ctrl_pressed, c.ctrl);
	std::swap(_shift_pressed, c.shift);
	std::swap(_thd, c.thd);
	std::swap(_local_company, c.local_company);
	std::swap(_current_company, c.current_company);
	std::swap(_cur_railtype, c.railtype);
	std::swap(_cur_roadtype, c.roadtype);
	WarpzoneSwapWindowInput(c.win);
}

/** Make \a s the seat whose state is in OpenTTD's globals. */
static void ActivateSeat(uint8_t s)
{
	if (s == _warpzone_active_seat) return;
	CompanyID base = _warpzone_active_seat == 0 ? _local_company : _seats[0].ctx.local_company;
	SwapContext(_seats[_warpzone_active_seat].ctx);
	SwapContext(_seats[s].ctx);
	_warpzone_active_seat = s;
	/* Online the computer has one company: every local seat plays it. */
	if (_networking && s != 0) _local_company = _current_company = base;
}

WarpzoneSeatScope::WarpzoneSeatScope(uint8_t seat) : prev(_warpzone_active_seat)
{
	if (_warpzone_split && seat < WARPZONE_MAX_SEATS && _seats[seat].used) ActivateSeat(seat);
}

WarpzoneSeatScope::~WarpzoneSeatScope()
{
	ActivateSeat(this->prev);
}

/* ---- which windows a seat sees ------------------------------------------ */

bool WarpzoneSeatSharedClass(WindowClass cls)
{
	switch (cls) {
		case WC_MAIN_TOOLBAR: case WC_STATUS_BAR: case WC_NEWS_WINDOW: case WC_SEND_NETWORK_MSG:
		case WC_ERRMSG: case WC_CONSOLE: case WC_MODAL_PROGRESS: case WC_NETWORK_STATUS_WINDOW:
		case WC_NETWORK_ASK_RELAY: case WC_NETWORK_ASK_SURVEY: case WC_BOOTSTRAP: case WC_HIGHSCORE:
		case WC_ENDSCREEN: case WC_WARPZONE_HINTS: case WC_WARPZONE_PROMPT: case WC_WARPZONE_WARP:
		case WC_WARPZONE_REPLAY: case WC_WARPZONE_FRIENDS: case WC_WARPZONE_MODS: case WC_WARPZONE_ONLINE: case WC_WARPZONE_REMOTE_VIEW:
			return true;
		default:
			return false;
	}
}

bool WarpzoneSeatScopedClose(WindowClass cls)
{
	switch (cls) {
		case WC_BUILD_TOOLBAR: case WC_SCEN_LAND_GEN: case WC_BUILD_SIGNAL: case WC_BUILD_STATION:
		case WC_BUS_STATION: case WC_TRUCK_STATION: case WC_BUILD_DEPOT: case WC_BUILD_BRIDGE:
		case WC_BUILD_OBJECT: case WC_BUILD_HOUSE: case WC_BUILD_WAYPOINT: case WC_BUILD_INDUSTRY:
		case WC_BUILD_TREES: case WC_SELECT_STATION: case WC_LAND_INFO: case WC_TOOLTIPS:
		case WC_DROPDOWN_MENU: case WC_QUERY_STRING: case WC_CONFIRM_POPUP_QUERY: case WC_OSK:
		case WC_SAVELOAD: case WC_GAME_OPTIONS: case WC_SMALLMAP: case WC_TEXTFILE: case WC_WARPZONE_SEATS:
			return true;
		default:
			return false;
	}
}

bool WarpzoneSeatSees(const Window *w)
{
	if (!_warpzone_split || w->warpzone_seat == _warpzone_active_seat) return true;
	return w->window_class == WC_MAIN_WINDOW || WarpzoneSeatSharedClass(w->window_class);
}

bool WarpzoneSeatSeesAt(const Window *w)
{
	if (!_warpzone_split || w->warpzone_seat == _warpzone_active_seat) return true;
	return WarpzoneSeatSharedClass(w->window_class);
}

void WarpzoneSeatWindowClosed(Window *w)
{
	for (Seat &s : _seats) {
		WarpzoneWindowInput &in = s.ctx.win;
		if (in.mouseover_last_w == w) in.mouseover_last_w = nullptr;
		if (in.last_scroll_window == w) in.last_scroll_window = nullptr;
		if (in.focused_window == w) in.focused_window = nullptr;
	}
}

/* ---- seats ---------------------------------------------------------------- */

int WarpzoneSeatCount()
{
	int n = 0;
	for (const Seat &s : _seats) n += s.used ? 1 : 0;
	return n;
}

bool WarpzoneSeatUsed(int seat)
{
	return seat >= 0 && seat < WARPZONE_MAX_SEATS && _seats[seat].used;
}

bool WarpzoneHotSeat()
{
	return _hot_seat && WarpzoneSeatCount() > 1;
}

/** The company a seat plays now. */
static CompanyID SeatCompany(int seat)
{
	if (_warpzone_split) return seat == _warpzone_active_seat ? _local_company : _seats[seat].ctx.local_company;
	if (seat == (WarpzoneHotSeat() ? _hot_turn : 0)) return _local_company;
	return _networking ? _local_company : _seats[seat].company;
}

/** Let a seat play another company (or none: COMPANY_SPECTATOR). */
static void SetSeatCompany(int seat, CompanyID c)
{
	if (_networking) return;
	if (c != COMPANY_SPECTATOR && !Company::IsValidID(c)) return;
	_seats[seat].company = c;
	if (_warpzone_split) {
		WarpzoneSeatScope scope(seat);
		SetLocalCompany(c);
	} else if (seat == (WarpzoneHotSeat() ? _hot_turn : 0)) {
		SetLocalCompany(c);
	}
	MarkWholeScreenDirty();
}

static std::string SeatName(int seat)
{
	return GetString(STR_WARPZONE_SEATS_PLAYER_NAME, seat + 1);
}

/** The cells of the split screen grid, for \a n views. */
static std::vector<Rect> Cells(int n)
{
	static const std::pair<int, int> grids[] = {{1, 1}, {1, 1}, {2, 1}, {3, 1}, {2, 2}, {3, 2}, {3, 2}, {3, 3}, {3, 3}, {3, 3}, {4, 3}, {4, 3}, {4, 3}};
	auto [cols, rows] = grids[Clamp(n, 1, WARPZONE_MAX_SEATS)];
	int top = GetMainViewTop();
	int bottom = GetMainViewBottom();
	if (bottom - top < 100) {
		top = 0;
		bottom = _screen.height;
	}
	std::vector<Rect> cells;
	for (int i = 0; i < n; i++) {
		int c = i % cols, r = i / cols;
		/* A last row with fewer views spreads them over the whole width. */
		int in_row = std::min(cols, n - r * cols);
		Rect cell;
		cell.left = _screen.width * c / in_row;
		cell.right = _screen.width * (c + 1) / in_row - 1;
		cell.top = top + (bottom - top) * r / rows;
		cell.bottom = top + (bottom - top) * (r + 1) / rows - 1;
		cells.push_back(cell);
	}
	return cells;
}

/** Put a view window into its cell. */
static void PlaceView(Window *v, const Rect &cell)
{
	int nx = cell.left, ny = cell.top;
	if (v->viewport != nullptr) {
		v->viewport->left += nx - v->left;
		v->viewport->top += ny - v->top;
	}
	v->left = nx;
	v->top = ny;
	ResizeWindow(v, cell.Width() - v->width, cell.Height() - v->height, false, false);
	v->SetDirty();
}

void WarpzoneSeatsLayout()
{
	Window *main = FindWindowById(WC_MAIN_WINDOW, 0);
	if (main == nullptr) return;
	if (!_warpzone_split) return;

	std::vector<int> used;
	for (int i = 0; i < WARPZONE_MAX_SEATS; i++) {
		if (_seats[i].used) used.push_back(i);
	}
	std::vector<Rect> cells = Cells(static_cast<int>(used.size()));
	for (size_t i = 0; i < used.size(); i++) {
		int seat = used[i];
		_seats[seat].cell = cells[i];
		Window *v = FindWindowById(WC_MAIN_WINDOW, seat);
		if (v == nullptr) {
			WarpzoneSeatScope scope(static_cast<uint8_t>(seat));
			v = WarpzoneNewSeatView(seat);
			v->warpzone_seat = static_cast<uint8_t>(seat);
			/* Start where the first player looks. */
			PlaceView(v, cells[i]);
			if (main->viewport != nullptr && v->viewport != nullptr) {
				Point pt = TranslateXYToTileCoord(*main->viewport, main->viewport->left + main->viewport->width / 2, main->viewport->top + main->viewport->height / 2);
				if (pt.x != -1) ScrollWindowTo(pt.x, pt.y, -1, v, true);
			}
		}
		PlaceView(v, cells[i]);
		/* Keep the cursor in its own view. */
		SeatContext &c = _seats[seat].ctx;
		if (seat != _warpzone_active_seat && seat != 0 && (c.pos.x < cells[i].left || c.pos.x > cells[i].right || c.pos.y < cells[i].top || c.pos.y > cells[i].bottom)) {
			c.pos = {(cells[i].left + cells[i].right) / 2, (cells[i].top + cells[i].bottom) / 2};
		}
	}
	/* Views of seats that left. */
	for (Window *w : Window::Iterate()) {
		if (w->window_class == WC_MAIN_WINDOW && w->window_number > 0 && (w->window_number >= WARPZONE_MAX_SEATS || !_seats[w->window_number].used)) w->Close();
	}
	MarkWholeScreenDirty();
}

static void InitSeatContext(int seat)
{
	SeatContext &c = _seats[seat].ctx;
	c = SeatContext{};
	c.thd.window_class = WC_INVALID;
	c.thd.place_mode = HT_NONE;
	c.sprites = _cursor.sprites;
	c.total_offs = _cursor.total_offs;
	c.total_size = _cursor.total_size;
	c.railtype = _cur_railtype;
	c.roadtype = _cur_roadtype;
	c.local_company = c.current_company = _networking ? _local_company : _seats[seat].company;
	const Rect &cell = _seats[seat].cell;
	c.pos = {(cell.left + cell.right) / 2, (cell.top + cell.bottom) / 2};
	WarpzoneSeatScope scope(static_cast<uint8_t>(seat));
	ResetObjectToPlace();
}

static void EnableSplit()
{
	if (_warpzone_split) return;
	_warpzone_split = true;
	/* Cells first (the cursors start in them), then the contexts, then the views. */
	std::vector<int> used;
	for (int i = 0; i < WARPZONE_MAX_SEATS; i++) {
		if (_seats[i].used) used.push_back(i);
	}
	std::vector<Rect> cells = Cells(static_cast<int>(used.size()));
	for (size_t i = 0; i < used.size(); i++) _seats[used[i]].cell = cells[i];
	if (WarpzoneHotSeat() || _hot_turn != 0) {
		/* From hot-seat: the screen goes back to the first player. */
		_seats[_hot_turn].company = _local_company;
		if (!_networking && _local_company != _seats[0].company) SetLocalCompany(_seats[0].company);
		_hot_turn = 0;
	}
	for (int i = 1; i < WARPZONE_MAX_SEATS; i++) {
		if (_seats[i].used) InitSeatContext(i);
	}
	WarpzoneSeatsLayout();
}

static void DisableSplit()
{
	if (!_warpzone_split) return;
	ActivateSeat(0);
	for (int i = 1; i < WARPZONE_MAX_SEATS; i++) {
		if (_seats[i].used) _seats[i].company = _networking ? _local_company : _seats[i].ctx.local_company;
		if (_seats[i].cursor_shown) AddDirtyBlock(_seats[i].cursor_drawn.left, _seats[i].cursor_drawn.top, _seats[i].cursor_drawn.right + 1, _seats[i].cursor_drawn.bottom + 1);
		_seats[i].cursor_shown = false;
	}
	_seats[0].company = _local_company;
	for (Window *w : Window::Iterate()) {
		if (w->warpzone_seat != 0 && !WarpzoneSeatSharedClass(w->window_class)) w->Close();
	}
	_warpzone_split = false;
	for (Window *w : Window::Iterate()) {
		if (w->warpzone_seat != 0) w->warpzone_seat = 0;
	}
	if (Window *main = FindWindowById(WC_MAIN_WINDOW, 0); main != nullptr) {
		PlaceView(main, {0, 0, _screen.width - 1, _screen.height - 1});
	}
	MarkWholeScreenDirty();
}

/** Split screen when there are several players and they do not take turns. */
static void UpdateMode()
{
	bool want = WarpzoneSeatCount() > 1 && !_hot_seat && _game_mode == GM_NORMAL && FindWindowById(WC_MAIN_WINDOW, 0) != nullptr;
	if (want && !_warpzone_split) {
		EnableSplit();
	} else if (!want && _warpzone_split) {
		DisableSplit();
	} else if (_warpzone_split) {
		WarpzoneSeatsLayout();
	}
	if (_hot_turn >= WARPZONE_MAX_SEATS || !_seats[_hot_turn].used) _hot_turn = 0;
}

void WarpzoneSeatsReset()
{
	ActivateSeat(0);
	_warpzone_split = false;
	for (Seat &s : _seats) {
		s.ctx.win = {};
		s.ctx.thd.window_class = WC_INVALID;
		s.cursor_shown = false;
	}
	_seats[0].used = true;
}

void WarpzoneSeatsGameStarted()
{
	_seats[0].used = true;
	_seats[0].company = _local_company;
	if (_game_mode != GM_NORMAL) return;
	/* Companies of the last game are gone: the other players pick again. */
	if (_hot_turn != 0 && !_networking) _hot_turn = 0;
	for (int i = 1; i < WARPZONE_MAX_SEATS; i++) {
		if (_seats[i].used) _seats[i].company = _networking ? _local_company : COMPANY_SPECTATOR;
	}
	UpdateMode();
	for (int i = 1; i < WARPZONE_MAX_SEATS; i++) {
		if (_seats[i].used && !_networking) WarpzoneShowSeatScreen(i);
	}
}

static void AddSeat(int seat, int pad)
{
	Seat &s = _seats[seat];
	s.used = true;
	s.pad = pad;
	s.waiting = false;
	s.company = _networking ? _local_company : COMPANY_SPECTATOR;
	s.ctx = SeatContext{};
	s.ctx.thd.window_class = WC_INVALID;
	if (_warpzone_split) {
		UpdateMode(); // new cells for everybody
		InitSeatContext(seat);
		WarpzoneSeatsLayout();
	} else {
		UpdateMode();
	}
}

static void RemoveSeat(int seat)
{
	if (seat <= 0 || !_seats[seat].used) return;
	if (_warpzone_split) {
		ActivateSeat(0);
		for (Window *w : Window::Iterate()) {
			if (w->warpzone_seat == seat && !WarpzoneSeatSharedClass(w->window_class)) w->Close();
		}
		if (_seats[seat].cursor_shown) AddDirtyBlock(_seats[seat].cursor_drawn.left, _seats[seat].cursor_drawn.top, _seats[seat].cursor_drawn.right + 1, _seats[seat].cursor_drawn.bottom + 1);
	}
	if (_hot_turn == seat) {
		_hot_turn = 0;
		if (!_networking) SetLocalCompany(_seats[0].company == COMPANY_SPECTATOR || Company::IsValidID(_seats[0].company) ? _seats[0].company : COMPANY_SPECTATOR);
	}
	_seats[seat] = Seat{};
	UpdateMode();
}

/** Unpause once no seat waits for its controller any more. */
static void CheckUnpause()
{
	for (const Seat &s : _seats) {
		if (s.used && s.waiting) return;
	}
	if (_paused_by_seats) {
		_paused_by_seats = false;
		if (_pause_mode.Test(PauseMode::Normal) && (!_networking || _network_server)) Command<CMD_PAUSE>::Post(PauseMode::Normal, false);
	}
}

/* ---- controllers ---------------------------------------------------------- */

int WarpzoneSeatOfPad(int pad)
{
	for (int i = 0; i < WARPZONE_MAX_SEATS; i++) {
		if (_seats[i].used && _seats[i].pad == pad) return i;
	}
	return -1;
}

int WarpzoneSeatPadJoin(int pad, bool start)
{
	_seats[0].used = true;
	/* A seat waiting for its controller gets this one. */
	for (int i = 0; i < WARPZONE_MAX_SEATS; i++) {
		if (_seats[i].used && _seats[i].waiting) {
			_seats[i].pad = pad;
			_seats[i].waiting = false;
			ShowErrorMessage(GetEncodedString(STR_WARPZONE_SEATS_PAD_BACK, i + 1), {}, WL_INFO);
			CheckUnpause();
			MarkWholeScreenDirty();
			return i;
		}
	}
	/* The first controller is the first player's. */
	if (_seats[0].pad < 0) {
		_seats[0].pad = pad;
		return 0;
	}
	if (_game_mode != GM_NORMAL) return -1;
	if (!start) {
		if (_join_hinted.insert(pad).second) ShowErrorMessage(GetEncodedString(STR_WARPZONE_SEATS_PRESS_START), {}, WL_INFO);
		return -1;
	}
	for (int i = 1; i < WARPZONE_MAX_SEATS; i++) {
		if (_seats[i].used) continue;
		AddSeat(i, pad);
		ShowErrorMessage(GetEncodedString(STR_WARPZONE_SEATS_JOINED, i + 1), {}, WL_INFO);
		WarpzoneShowSeatScreen(i);
		return i;
	}
	ShowErrorMessage(GetEncodedString(STR_WARPZONE_SEATS_FULL), {}, WL_INFO);
	return -1;
}

void WarpzoneSeatPadUsed(int pad)
{
	if (!WarpzoneHotSeat()) return;
	int seat = WarpzoneSeatOfPad(pad);
	if (seat < 0 || seat == _hot_turn) return;
	/* Hot-seat: a button on another player's controller hands the screen to them. */
	_seats[_hot_turn].company = _local_company;
	_hot_turn = seat;
	CompanyID c = _seats[seat].company;
	if (!_networking && (c == COMPANY_SPECTATOR || Company::IsValidID(c))) SetLocalCompany(c);
	std::string company = Company::IsValidID(_local_company) ? GetString(STR_COMPANY_NAME, _local_company) : GetString(STR_WARPZONE_SEATS_WATCHING);
	ShowErrorMessage(GetEncodedString(STR_WARPZONE_SEATS_TURN, seat + 1, company), {}, WL_INFO);
}

void WarpzoneSeatPadLost(int pad)
{
	int seat = WarpzoneSeatOfPad(pad);
	_join_hinted.erase(pad);
	if (seat < 0) return;
	_seats[seat].pad = -1;
	if (_game_mode != GM_NORMAL) return;
	/* Resilient: wait for the controller with the game paused. */
	_seats[seat].waiting = true;
	if ((!_networking || _network_server) && !_pause_mode.Test(PauseMode::Normal)) {
		Command<CMD_PAUSE>::Post(PauseMode::Normal, true);
		_paused_by_seats = true;
	}
	ShowErrorMessage(GetEncodedString(STR_WARPZONE_SEATS_PAD_LOST, seat + 1), {}, WL_WARNING);
	MarkWholeScreenDirty();
#ifdef WITH_WARPZONE_KIT
	WarpzoneWarpDevicesChanged(); // warp mode: the warp menu on its Players tab
#endif
}

/* ---- drawing -------------------------------------------------------------- */

static Rect SeatCursorRect(const SeatContext &c)
{
	int badge = GetCharacterHeight(FS_SMALL) + ScaleGUITrad(2);
	Rect r;
	r.left = c.pos.x + std::min(0, c.total_offs.x);
	r.top = c.pos.y + std::min(0, c.total_offs.y);
	r.right = c.pos.x + std::max(c.total_offs.x + c.total_size.x, ScaleGUITrad(10) + badge * 2);
	r.bottom = c.pos.y + std::max(c.total_offs.y + c.total_size.y, ScaleGUITrad(14) + badge);
	return r;
}

static Colours SeatColour(CompanyID c)
{
	return Company::IsValidID(c) ? _company_colours[c] : COLOUR_GREY;
}

void WarpzoneSeatsDrawCursors(int left, int top, int right, int bottom)
{
	for (int i = 1; i < WARPZONE_MAX_SEATS; i++) {
		const Seat &s = _seats[i];
		if (!s.used || !s.cursor_shown || i == _warpzone_active_seat) continue;
		const Rect &r = s.cursor_drawn;
		if (r.right < left || r.left >= right || r.bottom < top || r.top >= bottom) continue;
		const SeatContext &c = s.ctx;
		for (const auto &cs : c.sprites) {
			DrawSprite(cs.image.sprite, cs.image.pal, c.pos.x + cs.pos.x, c.pos.y + cs.pos.y);
		}
		/* The player's number next to it, in the company colour. */
		std::string label = fmt::format("{}", i + 1);
		int bh = GetCharacterHeight(FS_SMALL) + ScaleGUITrad(2);
		int bw = GetStringBoundingBox(label, FS_SMALL).width + ScaleGUITrad(4);
		int bx = c.pos.x + ScaleGUITrad(10), by = c.pos.y + ScaleGUITrad(14);
		GfxFillRect(bx, by, bx + bw - 1, by + bh - 1, PC_BLACK);
		GfxFillRect(bx + 1, by + 1, bx + bw - 2, by + bh - 2, GetColourGradient(SeatColour(c.local_company), SHADE_LIGHTER));
		DrawString(bx, bx + bw - 1, by + ScaleGUITrad(1), label, TC_BLACK, SA_HOR_CENTER, false, FS_SMALL);
	}
}

void WarpzoneSeatsDrawViewHeader(const Window *w)
{
	if (!_warpzone_split || _game_mode != GM_NORMAL) return;
	int seat = static_cast<int>(w->window_number);
	if (seat < 0 || seat >= WARPZONE_MAX_SEATS || !_seats[seat].used) return;
	CompanyID c = SeatCompany(seat);
	int h = GetCharacterHeight(FS_NORMAL) + ScaleGUITrad(4);
	Colours colour = SeatColour(c);
	/* A frame in the company colour tells the views apart. */
	PixelColour frame = GetColourGradient(colour, SHADE_LIGHTER);
	int b = ScaleGUITrad(1);
	GfxFillRect(0, 0, w->width - 1, b - 1, frame);
	GfxFillRect(0, w->height - b, w->width - 1, w->height - 1, frame);
	GfxFillRect(0, 0, b - 1, w->height - 1, frame);
	GfxFillRect(w->width - b, 0, w->width - 1, w->height - 1, frame);

	std::string text;
	if (_seats[seat].waiting) {
		text = GetString(STR_WARPZONE_SEATS_HEADER_WAITING);
	} else if (!Company::IsValidID(c)) {
		text = GetString(STR_WARPZONE_SEATS_HEADER_WATCHING);
	} else {
		text = GetString(STR_COMPANY_NAME, c) + "  " + GetString(STR_JUST_CURRENCY_LONG, static_cast<int64_t>(Company::Get(c)->money));
	}
	text = GetString(STR_WARPZONE_SEATS_HEADER, seat + 1, text);
	int tw = GetStringBoundingBox(text).width + ScaleGUITrad(12);
	GfxFillRect(b, b, std::min(w->width - b - 1, b + tw), h, GetColourGradient(colour, SHADE_DARK));
	DrawString(b + ScaleGUITrad(6), w->width - 1, b + ScaleGUITrad(2), text, TC_WHITE);
}

void WarpzoneSeatsTick()
{
	if (!_warpzone_split) return;
	/* Cursors of the other seats: redraw where they were and where they are. */
	for (int i = 1; i < WARPZONE_MAX_SEATS; i++) {
		Seat &s = _seats[i];
		if (!s.used) continue;
		Rect r = SeatCursorRect(s.ctx);
		if (s.cursor_shown && r.left == s.cursor_drawn.left && r.top == s.cursor_drawn.top && r.right == s.cursor_drawn.right && r.bottom == s.cursor_drawn.bottom) continue;
		if (s.cursor_shown) AddDirtyBlock(s.cursor_drawn.left, s.cursor_drawn.top, s.cursor_drawn.right + 1, s.cursor_drawn.bottom + 1);
		s.cursor_drawn = r;
		s.cursor_shown = true;
		AddDirtyBlock(r.left, r.top, r.right + 1, r.bottom + 1);
	}
	/* Money in the view headers, twice a second. */
	static int frames = 0;
	if (++frames % 15 == 0) {
		int h = GetCharacterHeight(FS_NORMAL) + ScaleGUITrad(5);
		for (int i = 0; i < WARPZONE_MAX_SEATS; i++) {
			if (!_seats[i].used) continue;
			const Rect &cell = _seats[i].cell;
			AddDirtyBlock(cell.left, cell.top, cell.right + 1, cell.top + h);
		}
	}
}

bool WarpzoneSeatToolbarPosition(int width, Point &pt)
{
	if (!_warpzone_split) return false;
	const Rect &cell = _seats[_warpzone_active_seat].cell;
	/* Below the view's header, at its right edge (left for right-to-left). */
	int header = GetCharacterHeight(FS_NORMAL) + ScaleGUITrad(6);
	pt.x = _current_text_dir == TD_RTL ? cell.left : std::max(cell.left, cell.right + 1 - width);
	pt.x = Clamp(pt.x, 0, std::max(0, _screen.width - width));
	pt.y = cell.top + header;
	return true;
}

bool WarpzoneSeatPlaceWindow(const WindowDesc &desc, int width, int height, Point &pt)
{
	if (!_warpzone_split || desc.default_pos == WDP_MANUAL || WarpzoneSeatSharedClass(desc.cls) || desc.cls == WC_MAIN_WINDOW) return false;
	const Rect &cell = _seats[_warpzone_active_seat].cell;
	int header = GetCharacterHeight(FS_NORMAL) + ScaleGUITrad(6);
	if (desc.default_pos == WDP_CENTER) {
		pt.x = cell.left + (cell.Width() - width) / 2;
		pt.y = cell.top + std::max(header, (cell.Height() - height) / 2);
	} else {
		/* Cascade the seat's windows from the top of its view. */
		int n = 0;
		for (const Window *w : Window::Iterate()) {
			if (w->warpzone_seat == _warpzone_active_seat && w->window_class != WC_MAIN_WINDOW && !WarpzoneSeatSharedClass(w->window_class)) n++;
		}
		int step = GetCharacterHeight(FS_NORMAL) + ScaleGUITrad(4);
		pt.x = cell.left + (desc.default_pos == WDP_ALIGN_TOOLBAR ? 0 : std::max(0, (cell.Width() - width) / 2) + (n % 5) * step);
		pt.y = cell.top + header + (desc.default_pos == WDP_ALIGN_TOOLBAR ? 0 : (n % 5) * step);
	}
	if (pt.y + height > cell.bottom) pt.y = std::max(cell.top, cell.bottom - height);
	pt.x = Clamp(pt.x, 0, std::max(0, _screen.width - width));
	pt.y = Clamp(pt.y, 0, std::max(0, _screen.height - height));
	return true;
}

WindowNumber WarpzoneSeatViewNumber()
{
	return _warpzone_split ? _warpzone_active_seat : 0;
}

/* ---- the seat screen ------------------------------------------------------ */

enum WarpzoneSeatsWidgets : WidgetID {
	WID_WZS_CAPTION,
	WID_WZS_LIST,
	WID_WZS_HELP,
};

static constexpr std::initializer_list<NWidgetPart> _nested_warpzone_seats_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, COLOUR_GREY),
		NWidget(WWT_CAPTION, COLOUR_GREY, WID_WZS_CAPTION),
	EndContainer(),
	NWidget(WWT_PANEL, COLOUR_GREY),
		NWidget(WWT_EMPTY, INVALID_COLOUR, WID_WZS_LIST), SetMinimalSize(280, 12), SetFill(1, 0), SetPadding(WidgetDimensions::unscaled.framerect),
		NWidget(WWT_EMPTY, INVALID_COLOUR, WID_WZS_HELP), SetMinimalSize(280, 12), SetFill(1, 0), SetPadding(WidgetDimensions::unscaled.framerect),
	EndContainer(),
};

static WindowDesc _warpzone_seats_desc(
	WDP_CENTER, {}, 0, 0,
	WC_WARPZONE_SEATS, WC_NONE,
	{},
	_nested_warpzone_seats_widgets
);

/** The ESC/START menu of one seat: company, players, screen, pause. */
struct WarpzoneSeatsWindow : Window {
	struct Row {
		std::string text;
		std::function<void()> action; ///< nullptr: a line of text.
	};
	std::vector<Row> rows;
	int sel = 0;
	CompanyID page = CompanyID::Invalid(); ///< Showing the actions for this company.
	Point last_hover{-2, -2}; ///< Where the cursor last picked a row (-2: not seen yet).

	WarpzoneSeatsWindow(int seat) : Window(_warpzone_seats_desc)
	{
		this->Build();
		this->InitNested(seat);
	}

	int Seat() const { return static_cast<int>(this->window_number); }

	/** Do something and then show the main page again (next frame: rows may not change while drawn). */
	void Then(std::function<void()> f, bool close = false)
	{
		int seat = this->Seat();
		this->rows.clear();
		if (close) this->Close();
		f();
		if (!close) {
			Window *w = FindWindowById(WC_WARPZONE_SEATS, seat);
			if (w == this) {
				this->page = CompanyID::Invalid();
				this->Rebuild();
			}
		}
	}

	void Rebuild()
	{
		size_t before = this->rows.size();
		this->Build();
		this->sel = Clamp(this->sel, 0, std::max(0, static_cast<int>(this->rows.size()) - 1));
		while (this->sel < static_cast<int>(this->rows.size()) - 1 && !this->rows[this->sel].action) this->sel++;
		if (before != this->rows.size()) {
			this->ReInit();
		} else {
			this->SetDirty();
		}
	}

	void Build()
	{
		int seat = this->Seat();
		this->rows.clear();
		auto add = [this](std::string text, std::function<void()> action) { this->rows.push_back({std::move(text), std::move(action)}); };
		CompanyID mine = SeatCompany(seat);
		bool offline = !_networking;
		bool can_pause = offline || _network_server;

		if (this->page != CompanyID::Invalid() && Company::IsValidID(this->page)) {
			const Company *c = Company::Get(this->page);
			CompanyID id = this->page;
			std::string name = GetString(STR_COMPANY_NAME, id);
			add(GetString(STR_WARPZONE_SEATS_BACK), [this]() { this->page = CompanyID::Invalid(); this->Rebuild(); });
			if (c->is_ai) {
				add(GetString(STR_WARPZONE_SEATS_TAKE_FROM_AI, name), [this, seat, id]() { this->Then([seat, id]() {
					Command<CMD_COMPANY_CTRL>::Post(CCA_WARPZONE_FROM_AI, id, CRR_NONE, INVALID_CLIENT_ID);
					if (Company::IsValidID(id) && !Company::Get(id)->is_ai) SetSeatCompany(seat, id);
				}, true); });
			} else {
				if (id != mine) add(GetString(STR_WARPZONE_SEATS_PLAY, name), [this, seat, id]() { this->Then([seat, id]() { SetSeatCompany(seat, id); }, true); });
				add(GetString(STR_WARPZONE_SEATS_TO_AI, name), [this, id]() { this->Then([id]() {
					for (int i = 0; i < WARPZONE_MAX_SEATS; i++) {
						if (_seats[i].used && SeatCompany(i) == id) SetSeatCompany(i, COMPANY_SPECTATOR);
					}
					Command<CMD_COMPANY_CTRL>::Post(CCA_WARPZONE_TO_AI, id, CRR_NONE, INVALID_CLIENT_ID);
				}); });
			}
			bool played = false;
			for (int i = 0; i < WARPZONE_MAX_SEATS; i++) played |= _seats[i].used && SeatCompany(i) == id;
			if (!played && Company::GetNumItems() > 1) {
				add(GetString(STR_WARPZONE_SEATS_REMOVE_COMPANY, name), [this, id]() { this->Then([id]() {
					Command<CMD_COMPANY_CTRL>::Post(CCA_DELETE, id, CRR_MANUAL, INVALID_CLIENT_ID);
				}); });
			}
			return;
		}

		add(GetString(STR_WARPZONE_SEATS_RESUME), [this]() { this->Close(); });
		add(Company::IsValidID(mine) ? GetString(STR_WARPZONE_SEATS_PLAYING, GetString(STR_COMPANY_NAME, mine)) : GetString(STR_WARPZONE_SEATS_WATCHING), nullptr);

		if (offline) {
			for (const Company *c : Company::Iterate()) {
				std::string players;
				for (int i = 0; i < WARPZONE_MAX_SEATS; i++) {
					if (!_seats[i].used || SeatCompany(i) != c->index) continue;
					if (!players.empty()) players += ", ";
					players += fmt::format("P{}", i + 1);
				}
				std::string suffix = c->is_ai ? GetString(STR_WARPZONE_SEATS_COMPANY_AI) : (players.empty() ? std::string{} : GetString(STR_WARPZONE_SEATS_COMPANY_PLAYERS, players));
				CompanyID id = c->index;
				add(GetString(STR_WARPZONE_SEATS_COMPANY_ROW, GetString(STR_COMPANY_NAME, id), suffix), [this, id]() { this->page = id; this->sel = 1; this->Rebuild(); });
			}
			add(GetString(STR_WARPZONE_SEATS_NEW_COMPANY), [this, seat]() { this->Then([seat]() {
				std::set<CompanyID> before;
				for (const Company *c : Company::Iterate()) before.insert(c->index);
				if (!Command<CMD_COMPANY_CTRL>::Post(CCA_WARPZONE_LOCAL, CompanyID::Invalid(), CRR_NONE, INVALID_CLIENT_ID)) {
					ShowErrorMessage(GetEncodedString(STR_WARPZONE_SEATS_NO_COMPANY), {}, WL_INFO);
					return;
				}
				for (const Company *c : Company::Iterate()) {
					if (!before.contains(c->index)) {
						SetSeatCompany(seat, c->index);
						break;
					}
				}
			}, true); });
			add(GetString(STR_WARPZONE_SEATS_ADD_AI), [this]() { this->Then([]() {
				Command<CMD_COMPANY_CTRL>::Post(CCA_NEW_AI, CompanyID::Invalid(), CRR_NONE, INVALID_CLIENT_ID);
			}); });
			if (Company::IsValidID(mine)) add(GetString(STR_WARPZONE_SEATS_WATCH), [this, seat]() { this->Then([seat]() { SetSeatCompany(seat, COMPANY_SPECTATOR); }); });
		} else {
			add(GetString(STR_WARPZONE_SEATS_CLIENTS), [this]() { this->Then([]() { ShowClientList(); }, true); });
		}
#ifdef WITH_WARPZONE_KIT
		if (WarpzoneOnlineActive()) {
			add(GetString(WarpzoneOnlineRemoteViews() ? STR_WARPZONE_SEATS_VIEWS_OFF : STR_WARPZONE_SEATS_VIEWS_ON), [this]() { this->Then([]() { WarpzoneOnlineToggleRemoteViews(); }, true); });
			add(GetString(STR_WARPZONE_SEATS_ONLINE), [this]() { this->Then([]() { ShowWarpzoneOnline(); }, true); });
		}
#endif

		if (WarpzoneSeatCount() > 1) {
			add(GetString(_hot_seat ? STR_WARPZONE_SEATS_HOTSEAT : STR_WARPZONE_SEATS_SPLIT), [this]() { this->Then([]() {
				_hot_seat = !_hot_seat;
				UpdateMode();
			}, true); });
			if (_hot_seat) {
				add(GetString(STR_WARPZONE_SEATS_NEXT), [this]() { this->Then([]() {
					for (int n = 1; n <= WARPZONE_MAX_SEATS; n++) {
						int next = (_hot_turn + n) % WARPZONE_MAX_SEATS;
						if (!_seats[next].used) continue;
						_seats[_hot_turn].company = _local_company;
						_hot_turn = next;
						if (!_networking) SetLocalCompany(Company::IsValidID(_seats[next].company) ? _seats[next].company : COMPANY_SPECTATOR);
						std::string company = Company::IsValidID(_local_company) ? GetString(STR_COMPANY_NAME, _local_company) : GetString(STR_WARPZONE_SEATS_WATCHING);
						ShowErrorMessage(GetEncodedString(STR_WARPZONE_SEATS_TURN, next + 1, company), {}, WL_INFO);
						break;
					}
				}, true); });
			}
		}
		for (int i = 1; i < WARPZONE_MAX_SEATS; i++) {
			if (_seats[i].used && _seats[i].waiting && i != seat) {
				add(GetString(STR_WARPZONE_SEATS_REMOVE_WAITING, i + 1), [this, i]() { this->Then([i]() { RemoveSeat(i); CheckUnpause(); }); });
			}
		}
		if (can_pause) {
			add(GetString(_pause_mode.None() ? STR_WARPZONE_SEATS_PAUSE : STR_WARPZONE_SEATS_UNPAUSE), [this]() { this->Then([]() {
				_paused_by_seats = false;
				Command<CMD_PAUSE>::Post(PauseMode::Normal, !_pause_mode.Test(PauseMode::Normal));
			}); });
		}
		if (offline) {
			add(GetString(STR_WARPZONE_SEATS_SAVE), [this]() { this->Then([]() { ShowSaveLoadDialog(FT_SAVEGAME, SLO_SAVE); }, true); });
#ifdef WITH_WARPZONE_KIT
			add(GetString(STR_WARPZONE_SEATS_JOIN_ONLINE), [this]() { this->Then([]() { ShowWarpzoneOnline(); }, true); });
#else
			add(GetString(STR_WARPZONE_SEATS_JOIN_ONLINE), [this]() { this->Then([]() { ShowNetworkGameWindow(); }, true); });
#endif
		}
		if (seat > 0) add(GetString(STR_WARPZONE_SEATS_LEAVE, seat + 1), [this, seat]() { this->Then([seat]() { RemoveSeat(seat); CheckUnpause(); }, true); });
		add(GetString(STR_WARPZONE_SEATS_QUIT), [this]() { this->Then([]() { AskExitToGameMenu(); }, true); });
	}

	int RowHeight() const
	{
		return GetCharacterHeight(FS_NORMAL) + ScaleGUITrad(6);
	}

	std::string GetWidgetString(WidgetID widget, StringID stringid) const override
	{
		if (widget == WID_WZS_CAPTION) {
			std::string who = SeatName(this->Seat());
			return GetString(STR_WARPZONE_SEATS_CAPTION, this->Seat() + 1, this->page != CompanyID::Invalid() && Company::IsValidID(this->page) ? GetString(STR_COMPANY_NAME, this->page) : who);
		}
		return this->Window::GetWidgetString(widget, stringid);
	}

	void UpdateWidgetSize(WidgetID widget, Dimension &size, [[maybe_unused]] const Dimension &padding, [[maybe_unused]] Dimension &fill, [[maybe_unused]] Dimension &resize) override
	{
		switch (widget) {
			case WID_WZS_LIST: {
				uint w = ScaleGUITrad(280);
				for (const Row &r : this->rows) w = std::max(w, GetStringBoundingBox(r.text).width + ScaleGUITrad(24));
				size.width = std::max(size.width, w);
				size.height = static_cast<uint>(this->rows.size()) * this->RowHeight();
				break;
			}
			case WID_WZS_HELP:
				size.height = GetStringHeight(STR_WARPZONE_SEATS_HELP, std::max<uint>(size.width, ScaleGUITrad(280)));
				break;
		}
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		switch (widget) {
			case WID_WZS_LIST: {
				int y = r.top;
				int h = this->RowHeight();
				for (int i = 0; i < static_cast<int>(this->rows.size()); i++) {
					const Row &row = this->rows[i];
					if (i == this->sel && row.action) GfxFillRect(r.left, y, r.right, y + h - 1, PC_DARK_BLUE);
					TextColour tc = !row.action ? TC_GOLD : (i == this->sel ? TC_WHITE : TC_BLACK);
					DrawString(r.left + ScaleGUITrad(8), r.right, y + (h - GetCharacterHeight(FS_NORMAL)) / 2, row.text, tc);
					y += h;
				}
				break;
			}
			case WID_WZS_HELP:
				DrawStringMultiLine(r, STR_WARPZONE_SEATS_HELP, TC_BLACK, SA_CENTER);
				break;
		}
	}

	void Activate(int i)
	{
		if (i < 0 || i >= static_cast<int>(this->rows.size()) || !this->rows[i].action) return;
		auto action = this->rows[i].action;
		action();
	}

	void Move(int d)
	{
		int n = static_cast<int>(this->rows.size());
		if (n == 0) return;
		for (int k = 0; k < n; k++) {
			this->sel = (this->sel + d + n) % n;
			if (this->rows[this->sel].action) break;
		}
		this->SetWidgetDirty(WID_WZS_LIST);
	}

	void OnClick(Point pt, WidgetID widget, [[maybe_unused]] int click_count) override
	{
		if (widget != WID_WZS_LIST) return;
		const NWidgetBase *nw = this->GetWidget<NWidgetBase>(WID_WZS_LIST);
		int i = (pt.y - nw->pos_y) / this->RowHeight();
		if (i < 0 || i >= static_cast<int>(this->rows.size()) || !this->rows[i].action) return;
		this->sel = i;
		this->Activate(i);
	}

	void OnMouseOver(Point pt, WidgetID widget) override
	{
		if (widget != WID_WZS_LIST || pt.y < 0) return;
		/* Only a cursor that moves picks rows: the d-pad keeps its choice under a resting cursor. */
		if (pt.x == this->last_hover.x && pt.y == this->last_hover.y) return;
		bool first = this->last_hover.x == -2;
		this->last_hover = pt;
		if (first) return;
		const NWidgetBase *nw = this->GetWidget<NWidgetBase>(WID_WZS_LIST);
		int i = (pt.y - nw->pos_y) / this->RowHeight();
		if (i >= 0 && i < static_cast<int>(this->rows.size()) && this->rows[i].action && i != this->sel) {
			this->sel = i;
			this->SetWidgetDirty(WID_WZS_LIST);
		}
	}

	EventState OnKeyPress([[maybe_unused]] char32_t key, uint16_t keycode) override
	{
		switch (keycode) {
			case WKC_UP: this->Move(-1); return ES_HANDLED;
			case WKC_DOWN: this->Move(1); return ES_HANDLED;
			case WKC_RETURN: case WKC_NUM_ENTER: case WKC_SPACE: this->Activate(this->sel); return ES_HANDLED;
			case WKC_ESC:
				if (this->page != CompanyID::Invalid()) {
					this->page = CompanyID::Invalid();
					this->Rebuild();
				} else {
					this->Close();
				}
				return ES_HANDLED;
			default: return ES_NOT_HANDLED;
		}
	}

	void OnInvalidateData([[maybe_unused]] int data = 0, [[maybe_unused]] bool gui_scope = true) override
	{
		if (gui_scope) this->Rebuild();
	}

	void OnRealtimeTick([[maybe_unused]] uint delta_ms) override
	{
		/* Companies come and go, the game pauses: keep the rows current. */
		static uint acc = 0;
		acc += delta_ms;
		if (acc < 500) return;
		acc = 0;
		std::vector<std::string> old;
		for (const Row &r : this->rows) old.push_back(r.text);
		this->Build();
		bool same = old.size() == this->rows.size();
		for (size_t i = 0; same && i < old.size(); i++) same = old[i] == this->rows[i].text;
		if (!same) this->Rebuild();
	}
};

void WarpzoneShowSeatScreen(int seat)
{
	if (seat < 0 || seat >= WARPZONE_MAX_SEATS || _game_mode != GM_NORMAL) return;
#ifdef WITH_WARPZONE_KIT
	/* Warp mode: START and Esc open the warp menu instead. */
	if (_warpzone_warp_mode) {
		WarpzoneSeatScope scope(static_cast<uint8_t>(seat));
		WarpzoneShowWarpMenu(nullptr);
		return;
	}
#endif
	WarpzoneSeatScope scope(static_cast<uint8_t>(seat));
	if (BringWindowToFrontById(WC_WARPZONE_SEATS, seat) != nullptr) return;
	new WarpzoneSeatsWindow(seat);
}

bool WarpzoneSeatScreenOpen(int seat)
{
	WarpzoneSeatScope scope(static_cast<uint8_t>(seat));
	return FindWindowById(WC_WARPZONE_SEATS, seat) != nullptr;
}

void WarpzoneSeatScreenPad(int seat, int action)
{
	WarpzoneSeatScope scope(static_cast<uint8_t>(seat));
	WarpzoneSeatsWindow *w = dynamic_cast<WarpzoneSeatsWindow *>(FindWindowById(WC_WARPZONE_SEATS, seat));
	if (w == nullptr) return;
	switch (action) {
		case 0: w->Move(-1); break;
		case 1: w->Move(1); break;
		case 2: w->Activate(w->sel); break;
		case 3: w->OnKeyPress(0, WKC_ESC); break;
		case 4: w->Close(); break;
	}
}

/* ---- the warp menu's view of the seats -------------------------------------- */

CompanyID WarpzoneSeatCompanyOf(int seat)
{
	if (seat < 0 || seat >= WARPZONE_MAX_SEATS) return COMPANY_SPECTATOR;
	if (seat != 0 && !_seats[seat].used) return COMPANY_SPECTATOR;
	return SeatCompany(seat);
}

void WarpzoneSeatSetCompanyOf(int seat, CompanyID c)
{
	if (seat < 0 || seat >= WARPZONE_MAX_SEATS) return;
	if (seat == 0) _seats[0].used = true;
	if (!_seats[seat].used) return;
	SetSeatCompany(seat, c);
}

int WarpzoneSeatPadOf(int seat)
{
	if (seat < 0 || seat >= WARPZONE_MAX_SEATS) return -1;
	return _seats[seat].used || seat == 0 ? _seats[seat].pad : -1;
}

/* ---- online --------------------------------------------------------------- */

static std::set<std::string> _dropped_clients; ///< Players who lost the connection (server).
static bool _server_paused_for_drop = false;

void WarpzoneServerClientDropped(const std::string &name, bool had_company)
{
	if (!_network_server || !had_company) return;
	_dropped_clients.insert(name);
	if (!_pause_mode.Test(PauseMode::Normal)) {
		Command<CMD_PAUSE>::Post(PauseMode::Normal, true);
		_server_paused_for_drop = true;
	}
	NetworkServerSendChat(NETWORK_ACTION_SERVER_MESSAGE, DESTTYPE_BROADCAST, 0, GetString(STR_WARPZONE_SEATS_DROPPED, name), CLIENT_ID_SERVER);
}

void WarpzoneServerClientJoined(const std::string &name)
{
	if (!_network_server || _dropped_clients.erase(name) == 0) return;
	if (_dropped_clients.empty() && _server_paused_for_drop) {
		_server_paused_for_drop = false;
		if (_pause_mode.Test(PauseMode::Normal)) Command<CMD_PAUSE>::Post(PauseMode::Normal, false);
		NetworkServerSendChat(NETWORK_ACTION_SERVER_MESSAGE, DESTTYPE_BROADCAST, 0, GetString(STR_WARPZONE_SEATS_REJOINED, name), CLIENT_ID_SERVER);
	}
}

static CompanyID _rejoin_company = COMPANY_SPECTATOR;
static int _rejoin_left = 0;

void WarpzoneClientConnectionLost(CompanyID company)
{
	_rejoin_company = company;
	_rejoin_left = 3;
	_network_reconnect = 100; // game loop ticks: about three seconds
	Debug(net, 0, "[warpzone] connection lost: joining again as company {}", company.base());
}

CompanyID WarpzoneClientRejoinCompany()
{
	return _rejoin_left > 0 ? _rejoin_company : COMPANY_SPECTATOR;
}

bool WarpzoneClientRejoinFailed()
{
	if (_rejoin_left <= 1) {
		_rejoin_left = 0;
		return false;
	}
	_rejoin_left--;
	_network_reconnect = 150;
	Debug(net, 0, "[warpzone] could not join again; {} more tries", _rejoin_left);
	return true;
}

void WarpzoneClientRejoined()
{
	_rejoin_left = 0;
}

/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/** @file warpzone_seats.h Warpzone build: local multiplayer (seats, split screen, hot-seat) and the seat screen. */

#ifndef WARPZONE_SEATS_H
#define WARPZONE_SEATS_H

#include "gfx_type.h"
#include "company_type.h"
#include "window_type.h"

struct Window;
struct WindowDesc;

static constexpr int WARPZONE_MAX_SEATS = 12; ///< Seats on one computer.

/** Input state of window.cpp that belongs to one seat (swapped with the seat). */
struct WarpzoneWindowInput {
	Point drag_delta{};
	Window *mouseover_last_w = nullptr;
	Window *last_scroll_window = nullptr;
	Window *focused_window = nullptr;
	bool dragging_window = false;
	bool scrolling_viewport = false;
	bool mouse_hovering = false;
	uint8_t special_mouse_mode = 0;
	Point cursorpos_drag_start{};
	uint8_t scroller_click_timeout = 0;
};

/** The seat whose input or windows are handled now (0 = keyboard and mouse, or no local multiplayer). */
extern uint8_t _warpzone_active_seat;
/** Several seats share the screen as split views. */
extern bool _warpzone_split;

void WarpzoneSwapWindowInput(WarpzoneWindowInput &state); ///< window.cpp

/** Makes another seat the active one for as long as it lives (no-op without split screen). */
class WarpzoneSeatScope {
	uint8_t prev;
public:
	explicit WarpzoneSeatScope(uint8_t seat);
	~WarpzoneSeatScope();
	WarpzoneSeatScope(const WarpzoneSeatScope &) = delete;
	WarpzoneSeatScope &operator=(const WarpzoneSeatScope &) = delete;
};

bool WarpzoneSeatSharedClass(WindowClass cls);
bool WarpzoneSeatScopedClose(WindowClass cls);
/** Whether window searches from the active seat should see \a w. */
bool WarpzoneSeatSees(const Window *w);
/** Whether the active seat's cursor may point at \a w. */
bool WarpzoneSeatSeesAt(const Window *w);
void WarpzoneSeatWindowClosed(Window *w);
bool WarpzoneSeatToolbarPosition(int width, Point &pt);
bool WarpzoneSeatPlaceWindow(const WindowDesc &desc, int width, int height, Point &pt);
WindowNumber WarpzoneSeatViewNumber();
void WarpzoneSeatsLayout();
void WarpzoneSeatsDrawCursors(int left, int top, int right, int bottom);
void WarpzoneSeatsDrawViewHeader(const Window *w);
void WarpzoneSeatsGameStarted();
void WarpzoneSeatsReset();

/* Pads (warpzone_pad.cpp) and seats. */
int WarpzoneSeatOfPad(int pad);
int WarpzoneSeatPadJoin(int pad, bool start);
void WarpzoneSeatPadUsed(int pad);
void WarpzoneSeatPadLost(int pad);
int WarpzoneSeatCount();
bool WarpzoneSeatUsed(int seat);
bool WarpzoneHotSeat();
void WarpzoneSeatsTick();

/* The seat screen (ESC on the keyboard, START on a controller). */
void WarpzoneShowSeatScreen(int seat);
bool WarpzoneSeatScreenOpen(int seat);
/** A controller button on an open seat screen: 0 up, 1 down, 2 select, 3 back. */
void WarpzoneSeatScreenPad(int seat, int action);

/* Online: pause for dropped clients and rejoin after a lost connection (network/). */
void WarpzoneServerClientDropped(const std::string &name, bool had_company);
void WarpzoneServerClientJoined(const std::string &name);
void WarpzoneClientConnectionLost(CompanyID company);
CompanyID WarpzoneClientRejoinCompany();
bool WarpzoneClientRejoinFailed();
void WarpzoneClientRejoined();

#endif /* WARPZONE_SEATS_H */

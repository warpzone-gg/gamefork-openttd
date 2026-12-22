/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/** @file warpzone_pad.h Warpzone build: controller input, glyph hints and prompts. */

#ifndef WARPZONE_PAD_H
#define WARPZONE_PAD_H

/** Main toolbar actions a controller button triggers (toolbar_gui.cpp). */
enum WarpzoneToolbarAction : uint8_t {
	WZTB_PAUSE,
	WZTB_SMALLMAP,
	WZTB_BUILD_RAIL,
	WZTB_BUILD_ROAD,
	WZTB_BUILD_DOCKS,
	WZTB_BUILD_AIRPORT,
	WZTB_TERRAFORM,
};
void WarpzoneMainToolbarAction(WarpzoneToolbarAction action);

/** Answers of a Warpzone prompt (A/Enter, B/Esc, Y/'A' key). */
enum WarpzonePromptAnswer : uint8_t {
	WZPA_YES,
	WZPA_NO,
	WZPA_ALWAYS,
};

#ifdef WITH_WARPZONE_KIT
void WarpzonePadPoll();
void WarpzonePadKeyboardUsed();
bool WarpzonePadHintsActive();
void WarpzoneShowPrompt(const std::string &title, const std::string &text, const std::string &yes, const std::string &no, const std::string &always, std::function<void(WarpzonePromptAnswer)> &&callback);
bool WarpzonePromptOpen();
void WarpzoneToast(const std::string &text);
#else
inline void WarpzonePadPoll() {}
inline void WarpzonePadKeyboardUsed() {}
#endif

#endif /* WARPZONE_PAD_H */

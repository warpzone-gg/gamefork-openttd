/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/**
 * @file warpzone_pad.cpp Warpzone build: playing with a controller.
 *
 * The controller drives OpenTTD's own mouse cursor, so every window, menu and
 * tool works unchanged:
 *   left stick (d-pad outside a game) move the cursor, A = left click (hold
 *   to drag), X = right click, B = cancel the tool or close the front window,
 *   right stick scrolls the viewport under the cursor (or a list: wheel),
 *   LB/RB zoom out/in at the cursor, LT/RT hold Ctrl/Shift; in a game the
 *   d-pad opens the build menus (up rail, right road, down water, left air),
 *   Y landscaping, View the map and Menu pauses.
 *
 * Glyph hints (libwarpzone's Xbox/PlayStation/Nintendo glyphs, drawn from
 * code) appear in a bar at the bottom only after a controller was used and
 * go away as soon as keyboard or mouse are used (wz_input_* tracker).
 *
 * Backends: SDL2's game controller API (Linux, the Steam Deck), XInput on
 * Windows, and WARPZONE_PAD_SCRIPT, a timed script of pad states for tests.
 *
 * Also here: the Warpzone prompt (three answers, bound to A/B/Y and
 * Enter/Esc/'A') and toasts, used by the sync and achievements code.
 */

#include "stdafx.h"
#include "warpzone_pad.h"
#include "warpzone_seats.h"
#include "warpzone_platform.h"
#include "warpzone_warp.h"
#include "debug.h"
#include "error.h"
#include "gfx_func.h"
#include "palette_func.h"
#include "openttd.h"
#include "progress.h"
#include "strings_func.h"
#include "tilehighlight_func.h"
#include "viewport_func.h"
#include "window_func.h"
#include "window_gui.h"
#include "zoom_func.h"
#include "blitter/factory.hpp"
#include "spritecache.h"
#include "spriteloader/spriteloader.hpp"
#include "core/math_func.hpp"
#include "table/strings.h"

#include <chrono>
#include <fstream>
#include <map>
#include <sstream>

#ifdef WITH_WARPZONE_KIT
#	include <warpzone.h>
#	if defined(WITH_SDL2)
#		include <SDL.h>
#	elif defined(_WIN32)
#		include <windows.h>
#		include <xinput.h>
#	endif
#endif

#include "safeguards.h"

/** Warpzone: run a main toolbar hotkey (implemented in toolbar_gui.cpp). */
extern void WarpzoneMainToolbarHotkey(WarpzoneToolbarAction action);

void WarpzoneMainToolbarAction(WarpzoneToolbarAction action)
{
	WarpzoneMainToolbarHotkey(action);
}

#ifdef WITH_WARPZONE_KIT

void GfxDrawEncodedSprite(const Sprite *sprite, int x, int y);

/** Buttons by position (south = A on Xbox). */
enum PadButton : uint8_t {
	PB_SOUTH, PB_EAST, PB_WEST, PB_NORTH, PB_LB, PB_RB, PB_VIEW, PB_MENU, PB_LS, PB_RS,
	PB_UP, PB_DOWN, PB_LEFT, PB_RIGHT, PB_END,
};

/** One reading of the controller. */
struct PadState {
	bool connected = false;
	uint32_t family = WZ_PAD_XBOX;
	float lx = 0, ly = 0, rx = 0, ry = 0, lt = 0, rt = 0;
	uint32_t buttons = 0;

	bool Down(PadButton b) const { return HasBit(this->buttons, b); }
};

/* ---- backends ------------------------------------------------------------ */

static constexpr int MAX_PADS = WARPZONE_MAX_SEATS; ///< One controller per seat.
using PadStates = std::array<PadState, MAX_PADS>;

/** WARPZONE_PAD_SCRIPT: lines "<ms> [pad=N] key=value ...", applied when the time has come (tests). */
struct PadScript {
	struct Step { int ms; int pad; std::vector<std::pair<std::string, float>> set; };
	std::vector<Step> steps;
	size_t next = 0;
	std::chrono::steady_clock::time_point start;
	PadStates states;

	bool Load(const char *path)
	{
		std::ifstream in(path);
		if (!in) return false;
		std::string line;
		while (std::getline(in, line)) {
			std::istringstream ls(line);
			Step s;
			s.pad = 0;
			if (!(ls >> s.ms)) continue;
			std::string kv;
			while (ls >> kv) {
				auto eq = kv.find('=');
				if (eq == std::string::npos) continue;
				std::string k = kv.substr(0, eq);
				float v = std::strtof(kv.c_str() + eq + 1, nullptr);
				if (k == "pad") {
					s.pad = Clamp(static_cast<int>(v), 0, MAX_PADS - 1);
				} else {
					s.set.emplace_back(k, v);
				}
			}
			this->steps.push_back(std::move(s));
		}
		this->start = std::chrono::steady_clock::now();
		return true;
	}

	PadStates Read()
	{
		static const char * const names[PB_END] = {"a", "b", "x", "y", "lb", "rb", "view", "menu", "ls", "rs", "up", "down", "left", "right"};
		int now = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - this->start).count());
		while (this->next < this->steps.size() && this->steps[this->next].ms <= now) {
			PadState &st = this->states[this->steps[this->next].pad];
			for (const auto &[k, v] : this->steps[this->next].set) {
				if (k == "connect") st.connected = v != 0;
				else if (k == "family") st.family = static_cast<uint32_t>(v);
				else if (k == "lx") st.lx = v;
				else if (k == "ly") st.ly = v;
				else if (k == "rx") st.rx = v;
				else if (k == "ry") st.ry = v;
				else if (k == "lt") st.lt = v;
				else if (k == "rt") st.rt = v;
				else {
					for (uint8_t b = 0; b < PB_END; b++) {
						if (k == names[b]) AssignBit(st.buttons, b, v != 0);
					}
				}
			}
			this->next++;
		}
		return this->states;
	}
};

static std::unique_ptr<PadScript> _pad_script;
static bool _pad_script_checked = false;

#if defined(WITH_SDL2)
static std::array<SDL_GameController *, MAX_PADS> _sdl_pads{};
static bool _sdl_pad_init = false;
static std::chrono::steady_clock::time_point _sdl_next_scan;

static float SdlAxis(SDL_GameController *pad, SDL_GameControllerAxis a)
{
	return static_cast<float>(SDL_GameControllerGetAxis(pad, a)) / 32767.0f;
}

static PadState ReadSdlPad(SDL_GameController *pad)
{
	PadState s;
	s.connected = true;
	switch (SDL_GameControllerGetType(pad)) {
		case SDL_CONTROLLER_TYPE_PS3:
		case SDL_CONTROLLER_TYPE_PS4:
		case SDL_CONTROLLER_TYPE_PS5:
			s.family = WZ_PAD_PLAYSTATION;
			break;
		case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO:
			s.family = WZ_PAD_NINTENDO;
			break;
		default: {
			const char *name = SDL_GameControllerName(pad);
			s.family = name != nullptr ? wz_pad_family_from_name(name) : WZ_PAD_XBOX;
			break;
		}
	}
	s.lx = SdlAxis(pad, SDL_CONTROLLER_AXIS_LEFTX);
	s.ly = SdlAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
	s.rx = SdlAxis(pad, SDL_CONTROLLER_AXIS_RIGHTX);
	s.ry = SdlAxis(pad, SDL_CONTROLLER_AXIS_RIGHTY);
	s.lt = SdlAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
	s.rt = SdlAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
	static const std::pair<SDL_GameControllerButton, PadButton> map[] = {
		{SDL_CONTROLLER_BUTTON_A, PB_SOUTH}, {SDL_CONTROLLER_BUTTON_B, PB_EAST},
		{SDL_CONTROLLER_BUTTON_X, PB_WEST}, {SDL_CONTROLLER_BUTTON_Y, PB_NORTH},
		{SDL_CONTROLLER_BUTTON_LEFTSHOULDER, PB_LB}, {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, PB_RB},
		{SDL_CONTROLLER_BUTTON_BACK, PB_VIEW}, {SDL_CONTROLLER_BUTTON_START, PB_MENU},
		{SDL_CONTROLLER_BUTTON_LEFTSTICK, PB_LS}, {SDL_CONTROLLER_BUTTON_RIGHTSTICK, PB_RS},
		{SDL_CONTROLLER_BUTTON_DPAD_UP, PB_UP}, {SDL_CONTROLLER_BUTTON_DPAD_DOWN, PB_DOWN},
		{SDL_CONTROLLER_BUTTON_DPAD_LEFT, PB_LEFT}, {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, PB_RIGHT},
	};
	for (const auto &[sdl, b] : map) {
		if (SDL_GameControllerGetButton(pad, sdl)) SetBit(s.buttons, b);
	}
	return s;
}

static PadStates ReadHardwarePads()
{
	PadStates states{};
	if (!_sdl_pad_init) {
		if (SDL_WasInit(SDL_INIT_VIDEO) == 0) return states;
		_sdl_pad_init = true;
		if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) < 0) {
			Debug(misc, 0, "[warpzone] no game controller support: {}", SDL_GetError());
			return states;
		}
	}
	if (SDL_WasInit(SDL_INIT_GAMECONTROLLER) == 0) return states;

	for (SDL_GameController *&pad : _sdl_pads) {
		if (pad != nullptr && !SDL_GameControllerGetAttached(pad)) {
			SDL_GameControllerClose(pad);
			pad = nullptr;
		}
	}
	auto now = std::chrono::steady_clock::now();
	if (now >= _sdl_next_scan) {
		/* New controllers keep their slot as long as they stay connected. */
		_sdl_next_scan = now + std::chrono::seconds(1);
		for (int i = 0; i < SDL_NumJoysticks(); i++) {
			if (!SDL_IsGameController(i)) continue;
			SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(i);
			bool open = false;
			for (SDL_GameController *pad : _sdl_pads) {
				if (pad != nullptr && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)) == id) open = true;
			}
			if (open) continue;
			for (SDL_GameController *&pad : _sdl_pads) {
				if (pad != nullptr) continue;
				pad = SDL_GameControllerOpen(i);
				if (pad != nullptr) Debug(misc, 0, "[warpzone] controller: {}", SDL_GameControllerName(pad) ? SDL_GameControllerName(pad) : "?");
				break;
			}
		}
	}

	SDL_GameControllerUpdate();
	for (int i = 0; i < MAX_PADS; i++) {
		if (_sdl_pads[i] != nullptr) states[i] = ReadSdlPad(_sdl_pads[i]);
	}
	return states;
}
#elif defined(_WIN32)
typedef DWORD (WINAPI *XInputGetStateProc)(DWORD, XINPUT_STATE *);
static XInputGetStateProc _xinput_get_state = nullptr;
static bool _xinput_loaded = false;
static std::array<bool, 4> _xinput_present{};
static std::chrono::steady_clock::time_point _xinput_next_scan;

static float XAxis(SHORT v) { return std::max(-1.0f, static_cast<float>(v) / 32767.0f); }

static PadStates ReadHardwarePads()
{
	PadStates states{};
	if (!_xinput_loaded) {
		_xinput_loaded = true;
		for (const char *dll : {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"}) {
			HMODULE lib = LoadLibraryA(dll);
			if (lib == nullptr) continue;
			_xinput_get_state = reinterpret_cast<XInputGetStateProc>(reinterpret_cast<void *>(GetProcAddress(lib, "XInputGetState")));
			if (_xinput_get_state != nullptr) break;
		}
	}
	if (_xinput_get_state == nullptr) return states;

	/* Probing absent slots is slow: once a second. */
	auto now = std::chrono::steady_clock::now();
	bool scan = now >= _xinput_next_scan;
	if (scan) _xinput_next_scan = now + std::chrono::seconds(1);

	for (DWORD i = 0; i < 4; i++) {
		if (!_xinput_present[i] && !scan) continue;
		XINPUT_STATE xs{};
		_xinput_present[i] = _xinput_get_state(i, &xs) == ERROR_SUCCESS;
		if (!_xinput_present[i]) continue;

		PadState &s = states[i];
		s.connected = true;
		s.family = WZ_PAD_XBOX;
		s.lx = XAxis(xs.Gamepad.sThumbLX);
		s.ly = -XAxis(xs.Gamepad.sThumbLY);
		s.rx = XAxis(xs.Gamepad.sThumbRX);
		s.ry = -XAxis(xs.Gamepad.sThumbRY);
		s.lt = xs.Gamepad.bLeftTrigger / 255.0f;
		s.rt = xs.Gamepad.bRightTrigger / 255.0f;
		static const std::pair<WORD, PadButton> map[] = {
			{XINPUT_GAMEPAD_A, PB_SOUTH}, {XINPUT_GAMEPAD_B, PB_EAST}, {XINPUT_GAMEPAD_X, PB_WEST}, {XINPUT_GAMEPAD_Y, PB_NORTH},
			{XINPUT_GAMEPAD_LEFT_SHOULDER, PB_LB}, {XINPUT_GAMEPAD_RIGHT_SHOULDER, PB_RB},
			{XINPUT_GAMEPAD_BACK, PB_VIEW}, {XINPUT_GAMEPAD_START, PB_MENU},
			{XINPUT_GAMEPAD_LEFT_THUMB, PB_LS}, {XINPUT_GAMEPAD_RIGHT_THUMB, PB_RS},
			{XINPUT_GAMEPAD_DPAD_UP, PB_UP}, {XINPUT_GAMEPAD_DPAD_DOWN, PB_DOWN},
			{XINPUT_GAMEPAD_DPAD_LEFT, PB_LEFT}, {XINPUT_GAMEPAD_DPAD_RIGHT, PB_RIGHT},
		};
		for (const auto &[x, b] : map) {
			if (xs.Gamepad.wButtons & x) SetBit(s.buttons, b);
		}
	}
	return states;
}
#else
static PadStates ReadHardwarePads() { return {}; }
#endif

static PadStates ReadPads()
{
	if (!_pad_script_checked) {
		_pad_script_checked = true;
		const char *path = std::getenv("WARPZONE_PAD_SCRIPT");
		if (path != nullptr && *path != '\0') {
			_pad_script = std::make_unique<PadScript>();
			if (!_pad_script->Load(path)) _pad_script.reset();
			Debug(misc, 0, "[warpzone] pad script {}: {}", path, _pad_script ? "loaded" : "not readable");
		}
	}
	if (_pad_script) return _pad_script->Read();
	return ReadHardwarePads();
}

/* ---- glyphs as sprites --------------------------------------------------- */

/** A glyph encoded for the current blitter. */
struct GlyphSprite {
	std::unique_ptr<std::byte[]> data;
	uint width = 0;
	uint height = 0;
	const Sprite *Get() const { return reinterpret_cast<const Sprite *>(this->data.get()); }
};

static std::map<std::string, GlyphSprite> _glyph_cache;
static Blitter *_glyph_blitter = nullptr;

static uint8_t NearestPaletteIndex(uint8_t r, uint8_t g, uint8_t b)
{
	uint best = UINT_MAX;
	uint8_t idx = 1;
	for (uint i = 1; i < 256; i++) {
		const Colour &c = _cur_palette.palette[i];
		int dr = c.r - r, dg = c.g - g, db = c.b - b;
		uint d = dr * dr + dg * dg + db * db;
		if (d < best) {
			best = d;
			idx = static_cast<uint8_t>(i);
		}
	}
	return idx;
}

/** The glyph by its libwarpzone name ("south", "dpad-up", ...) at this height, nullptr if unknown. */
static const GlyphSprite *GetGlyph(const std::string &name, uint height, uint32_t family)
{
	Blitter *blitter = BlitterFactory::GetCurrentBlitter();
	if (blitter != _glyph_blitter) {
		_glyph_cache.clear();
		_glyph_blitter = blitter;
	}
	if (blitter == nullptr || height == 0) return nullptr;

	std::string key = fmt::format("{}/{}/{}", name, height, family);
	auto it = _glyph_cache.find(key);
	if (it != _glyph_cache.end()) return it->second.data ? &it->second : nullptr;

	GlyphSprite &g = _glyph_cache[key];
	wz_glyph_style style{family, 0, 0, 0};
	uint width = wz_glyph_width(name.c_str(), height, &style);
	if (width == 0) return nullptr;
	std::vector<uint8_t> rgba(static_cast<size_t>(width) * height * 4);
	if (wz_glyph_render(name.c_str(), height, &style, rgba.data(), rgba.size()) == 0) return nullptr;

	bool palette = blitter->GetScreenDepth() == 8;
	SpriteLoader::SpriteCollection collection;
	SpriteLoader::Sprite &sprite = collection[ZoomLevel::Min];
	sprite.AllocateData(ZoomLevel::Min, static_cast<size_t>(width) * height);
	sprite.colours = SpriteComponent::RGB;
	sprite.colours.Set(SpriteComponent::Alpha);
	if (palette) sprite.colours.Set(SpriteComponent::Palette);
	sprite.width = width;
	sprite.height = height;
	sprite.x_offs = 0;
	sprite.y_offs = 0;
	for (size_t i = 0; i < static_cast<size_t>(width) * height; i++) {
		SpriteLoader::CommonPixel &p = sprite.data[i];
		p.r = rgba[i * 4];
		p.g = rgba[i * 4 + 1];
		p.b = rgba[i * 4 + 2];
		p.a = rgba[i * 4 + 3];
		/* 8bpp has no alpha blending: a palette colour where the glyph is mostly opaque. */
		if (palette) {
			p.m = p.a >= 128 ? NearestPaletteIndex(p.r, p.g, p.b) : 0;
			p.a = p.a >= 128 ? 0xFF : 0;
		}
	}

	UniquePtrSpriteAllocator allocator;
	blitter->Encode(SpriteType::Font, collection, allocator);
	g.data = std::move(allocator.data);
	g.width = width;
	g.height = height;
	return &g;
}

/** Height of glyphs next to normal text. */
static uint GlyphHeight()
{
	return GetCharacterHeight(FS_NORMAL) * 3 / 2;
}

/* ---- input mode ---------------------------------------------------------- */

static uint32_t PadFamily();

/** The warp menu: a glyph (controller mode only) followed by a text, centred in [left, right] x [top, top + height). */
void WarpzoneDrawGlyphText(const std::string &glyph, const std::string &text, int left, int right, int top, int height, TextColour tc)
{
	int fh = GetCharacterHeight(FS_NORMAL);
	const GlyphSprite *gs = glyph.empty() ? nullptr : GetGlyph(glyph, GlyphHeight(), PadFamily());
	int gw = gs != nullptr ? static_cast<int>(gs->width) + ScaleGUITrad(3) : 0;
	int tw = text.empty() ? 0 : static_cast<int>(GetStringBoundingBox(text).width);
	int x = left + std::max(0, (right - left - gw - tw) / 2);
	if (gs != nullptr) GfxDrawEncodedSprite(gs->Get(), x, top + (height - static_cast<int>(gs->height)) / 2);
	if (!text.empty()) DrawString(x + gw, right, top + (height - fh) / 2, text, tc);
}

static wz_input_tracker *_tracker = nullptr;

static wz_input_tracker *Tracker()
{
	if (_tracker == nullptr) _tracker = wz_input_tracker_new(0);
	return _tracker;
}

void WarpzonePadKeyboardUsed()
{
	wz_input_key(Tracker());
}

bool WarpzonePadHintsActive()
{
	return wz_input_hints(Tracker()) == 2;
}

static uint32_t PadFamily()
{
	return wz_input_family(Tracker());
}

/* ---- the prompt ---------------------------------------------------------- */

enum WarpzonePromptWidgets : WidgetID {
	WID_WZP_CAPTION,
	WID_WZP_TEXT,
	WID_WZP_YES,
	WID_WZP_NO,
	WID_WZP_ALWAYS,
};

static constexpr std::initializer_list<NWidgetPart> _nested_warpzone_prompt_widgets = {
	NWidget(WWT_CAPTION, COLOUR_ORANGE, WID_WZP_CAPTION),
	NWidget(WWT_PANEL, COLOUR_ORANGE),
		NWidget(NWID_VERTICAL), SetPIP(0, WidgetDimensions::unscaled.vsep_wide, 0), SetPadding(WidgetDimensions::unscaled.modalpopup),
			NWidget(WWT_EMPTY, INVALID_COLOUR, WID_WZP_TEXT), SetMinimalSize(300, 12), SetFill(1, 0),
			NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize), SetPIP(WidgetDimensions::unscaled.hsep_indent, WidgetDimensions::unscaled.hsep_indent, WidgetDimensions::unscaled.hsep_indent),
				NWidget(WWT_PUSHTXTBTN, COLOUR_YELLOW, WID_WZP_YES), SetMinimalSize(80, 12), SetFill(1, 1), SetStringTip(STR_JUST_RAW_STRING),
				NWidget(WWT_PUSHTXTBTN, COLOUR_YELLOW, WID_WZP_NO), SetMinimalSize(80, 12), SetFill(1, 1), SetStringTip(STR_JUST_RAW_STRING),
				NWidget(WWT_PUSHTXTBTN, COLOUR_YELLOW, WID_WZP_ALWAYS), SetMinimalSize(80, 12), SetFill(1, 1), SetStringTip(STR_JUST_RAW_STRING),
			EndContainer(),
		EndContainer(),
	EndContainer(),
};

static WindowDesc _warpzone_prompt_desc(
	WDP_CENTER, {}, 0, 0,
	WC_WARPZONE_PROMPT, WC_NONE,
	{},
	_nested_warpzone_prompt_widgets
);

/** Ask the player something with three answers: Yes, No, Always. */
struct WarpzonePromptWindow : Window {
	std::string title, text, yes, no, always;
	std::function<void(WarpzonePromptAnswer)> callback;
	bool hints = false; ///< Controller glyphs shown on the buttons.

	WarpzonePromptWindow(std::string title, std::string text, std::string yes, std::string no, std::string always, std::function<void(WarpzonePromptAnswer)> &&callback) :
		Window(_warpzone_prompt_desc), title(std::move(title)), text(std::move(text)), yes(std::move(yes)), no(std::move(no)), always(std::move(always)), callback(std::move(callback))
	{
		this->hints = WarpzonePadHintsActive();
		this->InitNested(0);
	}

	void Answer(WarpzonePromptAnswer a)
	{
		auto cb = std::move(this->callback);
		this->callback = nullptr;
		this->Close();
		if (cb) cb(a);
	}

	void Close(int data = 0) override
	{
		/* Closed without an answer (Esc, a game switch): "not now". */
		if (this->callback) {
			auto cb = std::move(this->callback);
			this->callback = nullptr;
			cb(WZPA_NO);
		}
		this->Window::Close(data);
	}

	static const char *GlyphFor(WidgetID widget)
	{
		switch (widget) {
			case WID_WZP_YES: return "south";
			case WID_WZP_NO: return "east";
			case WID_WZP_ALWAYS: return "north";
			default: return nullptr;
		}
	}

	std::string GetWidgetString(WidgetID widget, StringID stringid) const override
	{
		switch (widget) {
			case WID_WZP_CAPTION: return this->title;
			case WID_WZP_YES: return this->yes;
			case WID_WZP_NO: return this->no;
			case WID_WZP_ALWAYS: return this->always;
			default: return this->Window::GetWidgetString(widget, stringid);
		}
	}

	void UpdateWidgetSize(WidgetID widget, Dimension &size, [[maybe_unused]] const Dimension &padding, [[maybe_unused]] Dimension &fill, [[maybe_unused]] Dimension &resize) override
	{
		if (widget == WID_WZP_TEXT) {
			size.width = std::max<uint>(size.width, ScaleGUITrad(300));
			size.height = std::max<uint>(size.height, GetStringHeight(this->text, size.width));
			return;
		}
		if (GlyphFor(widget) != nullptr && this->hints) {
			uint gh = GlyphHeight();
			size.width += gh * 2 + WidgetDimensions::scaled.hsep_normal;
			size.height = std::max(size.height, gh + WidgetDimensions::scaled.framerect.Vertical());
		}
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		if (widget == WID_WZP_TEXT) {
			DrawStringMultiLine(r, this->text, TC_BLACK, SA_CENTER);
			return;
		}
		const char *g = GlyphFor(widget);
		if (g == nullptr || !this->hints) return;
		const GlyphSprite *gs = GetGlyph(g, GlyphHeight(), PadFamily());
		if (gs == nullptr) return;
		int x = r.left + WidgetDimensions::scaled.framerect.left;
		int y = r.top + (r.Height() - static_cast<int>(gs->height)) / 2;
		GfxDrawEncodedSprite(gs->Get(), x, y);
	}

	void OnClick([[maybe_unused]] Point pt, WidgetID widget, [[maybe_unused]] int click_count) override
	{
		switch (widget) {
			case WID_WZP_YES: this->Answer(WZPA_YES); break;
			case WID_WZP_NO: this->Answer(WZPA_NO); break;
			case WID_WZP_ALWAYS: this->Answer(WZPA_ALWAYS); break;
		}
	}

	EventState OnKeyPress(char32_t key, uint16_t keycode) override
	{
		switch (keycode) {
			case WKC_RETURN:
			case WKC_NUM_ENTER: this->Answer(WZPA_YES); return ES_HANDLED;
			case WKC_ESC: this->Answer(WZPA_NO); return ES_HANDLED;
		}
		if (key == 'a' || key == 'A') {
			this->Answer(WZPA_ALWAYS);
			return ES_HANDLED;
		}
		return ES_NOT_HANDLED;
	}

	void OnRealtimeTick([[maybe_unused]] uint delta_ms) override
	{
		if (this->hints != WarpzonePadHintsActive()) {
			this->hints = WarpzonePadHintsActive();
			this->ReInit();
		}
	}
};

void WarpzoneShowPrompt(const std::string &title, const std::string &text, const std::string &yes, const std::string &no, const std::string &always, std::function<void(WarpzonePromptAnswer)> &&callback)
{
	CloseWindowById(WC_WARPZONE_PROMPT, 0);
	new WarpzonePromptWindow(title, text, yes, no, always, std::move(callback));
}

bool WarpzonePromptOpen()
{
	return FindWindowById(WC_WARPZONE_PROMPT, 0) != nullptr;
}

void WarpzoneToast(const std::string &text)
{
	ShowErrorMessage(GetEncodedString(STR_JUST_RAW_STRING, text), {}, WL_INFO);
}

/* ---- the hint bar -------------------------------------------------------- */

/** One hint: glyphs and what they do. */
struct PadHint {
	std::vector<const char *> glyphs;
	StringID label;
};

enum class HintSet : uint8_t { None, Menu, Game, Tool };

static std::vector<PadHint> HintsFor(HintSet set)
{
	switch (set) {
		case HintSet::Menu: return {
			{{"south"}, STR_WARPZONE_PAD_SELECT}, {{"east"}, STR_WARPZONE_PAD_BACK},
			{{"ls"}, STR_WARPZONE_PAD_CURSOR}, {{"rs"}, STR_WARPZONE_PAD_SCROLL},
		};
		case HintSet::Tool: return {
			{{"south"}, STR_WARPZONE_PAD_BUILD}, {{"lt"}, STR_WARPZONE_PAD_CTRL}, {{"rt"}, STR_WARPZONE_PAD_SHIFT},
			{{"east"}, STR_WARPZONE_PAD_CANCEL}, {{"rs"}, STR_WARPZONE_PAD_SCROLL}, {{"lb", "rb"}, STR_WARPZONE_PAD_ZOOM},
		};
		case HintSet::Game: return {
			{{"south"}, STR_WARPZONE_PAD_SELECT}, {{"east"}, STR_WARPZONE_PAD_CLOSE}, {{"menu"}, STR_WARPZONE_PAD_PAUSE},
			{{"dpad-up"}, STR_WARPZONE_PAD_RAIL}, {{"dpad-right"}, STR_WARPZONE_PAD_ROAD},
			{{"dpad-down"}, STR_WARPZONE_PAD_WATER}, {{"dpad-left"}, STR_WARPZONE_PAD_AIR},
			{{"north"}, STR_WARPZONE_PAD_LAND}, {{"view"}, STR_WARPZONE_PAD_MAP}, {{"west"}, STR_WARPZONE_PAD_INFO},
			{{"rs"}, STR_WARPZONE_PAD_SCROLL}, {{"lb", "rb"}, STR_WARPZONE_PAD_ZOOM},
		};
		default: return {};
	}
}

static constexpr std::initializer_list<NWidgetPart> _nested_warpzone_hints_widgets = {
	NWidget(WWT_EMPTY, INVALID_COLOUR, 0),
};

static WindowDesc _warpzone_hints_desc(
	WDP_MANUAL, {}, 0, 0,
	WC_WARPZONE_HINTS, WC_NONE,
	{WindowDefaultFlag::NoFocus, WindowDefaultFlag::NoClose},
	_nested_warpzone_hints_widgets
);

/** The bar of controller hints at the bottom left. */
struct WarpzoneHintsWindow : Window {
	HintSet set;
	uint32_t family;
	std::vector<PadHint> hints;
	std::vector<std::vector<size_t>> rows; ///< Hints per row, so the bar fits the screen.

	WarpzoneHintsWindow(HintSet set, uint32_t family) : Window(_warpzone_hints_desc), set(set), family(family), hints(HintsFor(set))
	{
		this->InitNested(0);
		this->flags.Reset(WindowFlag::WhiteBorder);
	}

	uint ItemWidth(const PadHint &h) const
	{
		uint w = 0;
		for (const char *g : h.glyphs) {
			const GlyphSprite *gs = GetGlyph(g, GlyphHeight(), this->family);
			if (gs != nullptr) w += gs->width + ScaleGUITrad(1);
		}
		return w + WidgetDimensions::scaled.hsep_normal + GetStringBoundingBox(h.label).width;
	}

	void UpdateWidgetSize(WidgetID, Dimension &size, const Dimension &, Dimension &, Dimension &) override
	{
		uint pad = WidgetDimensions::scaled.framerect.Horizontal();
		uint gap = ScaleGUITrad(10);
		uint max_width = std::max<int>(ScaleGUITrad(200), _screen.width - ScaleGUITrad(8));
		this->rows.clear();
		uint width = 0, row_width = 0;
		for (size_t i = 0; i < this->hints.size(); i++) {
			uint w = this->ItemWidth(this->hints[i]);
			if (this->rows.empty()) {
				this->rows.emplace_back();
				row_width = 0;
			} else if (row_width + gap + w + pad > max_width) {
				break; // one row: the hints that do not fit are left out
			} else {
				row_width += gap;
			}
			this->rows.back().push_back(i);
			row_width += w;
			width = std::max(width, row_width);
		}
		uint row_height = std::max(GlyphHeight(), static_cast<uint>(GetCharacterHeight(FS_NORMAL))) + ScaleGUITrad(2);
		size.width = width + pad;
		size.height = static_cast<uint>(this->rows.size()) * row_height + WidgetDimensions::scaled.framerect.Vertical();
	}

	Point OnInitialPosition(int16_t, int16_t sm_height, int) override
	{
		return {ScaleGUITrad(4), GetMainViewBottom() - sm_height - ScaleGUITrad(4)};
	}

	void DrawWidget(const Rect &r, WidgetID) const override
	{
		GfxFillRect(r, PC_BLACK);
		Rect ir = r.Shrink(WidgetDimensions::scaled.framerect);
		uint row_height = std::max(GlyphHeight(), static_cast<uint>(GetCharacterHeight(FS_NORMAL))) + ScaleGUITrad(2);
		int y = ir.top;
		for (const auto &row : this->rows) {
			int x = ir.left;
			for (size_t i : row) {
				const PadHint &h = this->hints[i];
				for (const char *g : h.glyphs) {
					const GlyphSprite *gs = GetGlyph(g, GlyphHeight(), this->family);
					if (gs == nullptr) continue;
					GfxDrawEncodedSprite(gs->Get(), x, y + (static_cast<int>(row_height) - static_cast<int>(gs->height)) / 2);
					x += gs->width + ScaleGUITrad(1);
				}
				x += WidgetDimensions::scaled.hsep_normal;
				int ty = y + (static_cast<int>(row_height) - GetCharacterHeight(FS_NORMAL)) / 2;
				DrawString(x, ir.right, ty, h.label, TC_WHITE);
				x += GetStringBoundingBox(h.label).width + ScaleGUITrad(10); /* DrawString returns 0 when clipped away */
			}
			y += row_height;
		}
	}
};

/** Show the hints that fit what the player does now; none unless a controller is in use. */
static void UpdateHints()
{
	HintSet set = HintSet::None;
	if (WarpzonePadHintsActive() && !WarpzonePromptOpen() && !WarpzoneWarpMenuOpen() && _game_mode != GM_BOOTSTRAP) {
		if (_game_mode == GM_MENU) {
			set = HintSet::Menu;
		} else if (_thd.place_mode != HT_NONE) {
			set = HintSet::Tool;
		} else {
			set = HintSet::Game;
		}
	}

	static int screen_w = 0, screen_h = 0, bottom = 0;
	WarpzoneHintsWindow *w = dynamic_cast<WarpzoneHintsWindow *>(FindWindowById(WC_WARPZONE_HINTS, 0));
	bool moved = screen_w != _screen.width || screen_h != _screen.height || bottom != GetMainViewBottom();
	if (w != nullptr && (w->set != set || w->family != PadFamily() || moved)) {
		w->Close();
		w = nullptr;
	}
	screen_w = _screen.width;
	screen_h = _screen.height;
	bottom = GetMainViewBottom();
	if (w == nullptr && set != HintSet::None) {
		Debug(misc, 2, "[warpzone] hints {} (family {})", static_cast<int>(set), PadFamily());
		new WarpzoneHintsWindow(set, PadFamily());
	}
}

/* ---- controller to OpenTTD ----------------------------------------------- */

/** What one controller is doing. */
struct PadSlot {
	int pad = -1; ///< Its slot number.
	PadState state, prev;
	float sub_x = 0, sub_y = 0, wheel_acc = 0;
	bool left = false, right = false, ctrl = false;
};

static std::array<PadSlot, MAX_PADS> _slots;
static Point _pad_cursor{-1, -1}; ///< Where a controller of the first seat last put the cursor, to tell mouse movement apart.
static std::chrono::steady_clock::time_point _last_poll;

static constexpr float DEAD_ZONE = 0.22f;

static float Shape(float v)
{
	float a = std::abs(v);
	if (a < DEAD_ZONE) return 0;
	float t = (a - DEAD_ZONE) / (1 - DEAD_ZONE);
	return (v < 0 ? -1 : 1) * t * t;
}

/** B: cancel the tool, else close the front-most window that may be closed. */
static void CancelOrClose()
{
	if (_thd.place_mode != HT_NONE && _game_mode != GM_MENU) {
		ResetObjectToPlace();
		return;
	}
	for (Window *w : Window::IterateFromFront()) {
		switch (w->window_class) {
			case WC_MAIN_WINDOW: case WC_MAIN_TOOLBAR: case WC_STATUS_BAR: case WC_NEWS_WINDOW:
			case WC_SEND_NETWORK_MSG: case WC_WARPZONE_HINTS: case WC_TOOLTIPS: case WC_SELECT_GAME:
			case WC_ERRMSG:
				continue;
			default:
				break;
		}
		if (w->flags.Test(WindowFlag::Sticky) || !WarpzoneSeatSees(w)) continue;
		w->Close();
		return;
	}
}

/** Scroll the viewport under the cursor (or a list: as the mouse wheel would). */
static void PadScroll(PadSlot &p, float dx, float dy, float dt)
{
	Window *w = FindWindowFromPt(_cursor.pos.x, _cursor.pos.y);
	/* Over a window without a list (a message, a toolbar): the map scrolls. */
	bool list = false;
	if (w != nullptr) {
		for (const auto &[id, nw] : w->widget_lookup) list |= dynamic_cast<const NWidgetScrollbar *>(nw) != nullptr;
	}
	if (w == nullptr || (w->viewport == nullptr && !list)) w = GetMainWindow();
	if (w != nullptr && w->viewport != nullptr && (w == GetMainWindow() || IsPtInWindowViewport(w, _cursor.pos.x, _cursor.pos.y) != nullptr)) {
		float speed = 1400.0f * _screen.height / 1080.0f * dt;
		if (w == GetMainWindow() && _game_mode != GM_MENU) w->viewport->CancelFollow(*w);
		w->viewport->dest_scrollpos_x += ScaleByZoom(static_cast<int>(dx * speed), w->viewport->zoom);
		w->viewport->dest_scrollpos_y += ScaleByZoom(static_cast<int>(dy * speed), w->viewport->zoom);
		return;
	}
	/* About 12 wheel notches a second at full tilt. */
	p.wheel_acc += dy * 12.0f * dt;
	while (p.wheel_acc >= 1) { _cursor.wheel++; _cursor.wheel_moved = true; p.wheel_acc -= 1; }
	while (p.wheel_acc <= -1) { _cursor.wheel--; _cursor.wheel_moved = true; p.wheel_acc += 1; }
}

static void PadZoom(bool in)
{
	if (_game_mode == GM_MENU) return;
	Window *w = FindWindowFromPt(_cursor.pos.x, _cursor.pos.y);
	if (w == nullptr || w->viewport == nullptr) w = GetMainWindow();
	if (w != nullptr && w->viewport != nullptr) ZoomInOrOutToCursorWindow(in, w);
}

/**
 * One controller drives the input state in OpenTTD's globals: the first
 * seat's, or with split screen the one of its seat (swapped in).
 */
static void ApplyPad(PadSlot &p, int seat, uint32_t pressed, uint32_t released, float dt, bool in_game, bool prompt)
{
	const PadState &s = p.state;
	float lx = Shape(s.lx), ly = Shape(s.ly), rx = Shape(s.rx), ry = Shape(s.ry);
	bool lt = s.lt > 0.5f, rt = s.rt > 0.5f;
	bool own_seat = _warpzone_split && seat > 0; ///< Nobody else (keyboard) sets this seat's buttons.

	/* The warp menu takes every controller while it is open. */
	if (WarpzoneWarpMenuOpen()) {
		WarpzoneWarpMenuPad(p.pad, pressed, s.buttons, s.lx, s.ly, dt);
		return;
	}

	/* The seat screen: d-pad moves, A chooses, B goes back, START closes. */
	if (in_game && WarpzoneSeatScreenOpen(seat)) {
		if (HasBit(pressed, PB_UP)) WarpzoneSeatScreenPad(seat, 0);
		if (HasBit(pressed, PB_DOWN)) WarpzoneSeatScreenPad(seat, 1);
		if (HasBit(pressed, PB_SOUTH)) WarpzoneSeatScreenPad(seat, 2);
		if (HasBit(pressed, PB_EAST)) WarpzoneSeatScreenPad(seat, 3);
		if (HasBit(pressed, PB_MENU)) WarpzoneSeatScreenPad(seat, 4);
		pressed &= ~((1u << PB_UP) | (1u << PB_DOWN) | (1u << PB_SOUTH) | (1u << PB_EAST) | (1u << PB_MENU) | (1u << PB_LEFT) | (1u << PB_RIGHT) | (1u << PB_NORTH));
	}

	/* Cursor: left stick; the d-pad too where it has nothing else to do. */
	float cx = lx, cy = ly;
	bool dpad_cursor = !in_game || WarpzoneDpadCursor(); // handhelds without sticks: always
	if (dpad_cursor) {
		if (s.Down(PB_LEFT)) cx -= 0.35f;
		if (s.Down(PB_RIGHT)) cx += 0.35f;
		if (s.Down(PB_UP)) cy -= 0.35f;
		if (s.Down(PB_DOWN)) cy += 0.35f;
	}
	if (cx != 0 || cy != 0) {
		float speed = 1300.0f * std::max(1.0f, _screen.height / 1080.0f) * dt;
		p.sub_x += cx * speed;
		p.sub_y += cy * speed;
		int mx = static_cast<int>(p.sub_x), my = static_cast<int>(p.sub_y);
		p.sub_x -= mx;
		p.sub_y -= my;
		if (mx != 0 || my != 0) {
			int x = Clamp(_cursor.pos.x + mx, 0, _screen.width - 1);
			int y = Clamp(_cursor.pos.y + my, 0, _screen.height - 1);
			_cursor.UpdateCursorPosition(x, y);
			_cursor.in_window = true;
		}
	}

	/* A: left button, X: right button. */
	if (HasBit(pressed, PB_SOUTH)) {
		_left_button_down = true;
		p.left = true;
	} else if (HasBit(released, PB_SOUTH) && p.left) {
		_left_button_down = false;
		_left_button_clicked = false;
		p.left = false;
	}
	if (HasBit(pressed, PB_WEST)) {
		_right_button_down = true;
		_right_button_clicked = true;
		p.right = true;
	} else if (HasBit(released, PB_WEST) && p.right) {
		_right_button_down = false;
		p.right = false;
	}
	if (HasBit(pressed, PB_EAST)) CancelOrClose();

	/* Triggers hold Ctrl and Shift (for the first seat the driver sets them from the keyboard every frame). */
	if (own_seat) {
		_ctrl_pressed = lt;
		_shift_pressed = rt;
	} else {
		if (lt) _ctrl_pressed = true;
		if (rt) _shift_pressed = true;
	}
	if (lt != p.ctrl) {
		p.ctrl = lt;
		HandleCtrlChanged();
	}

	if (rx != 0 || ry != 0) PadScroll(p, rx, ry, dt);
	if (HasBit(pressed, PB_LB)) PadZoom(false);
	if (HasBit(pressed, PB_RB)) PadZoom(true);

	if (in_game && !prompt && !WarpzoneDpadCursor()) {
		if (HasBit(pressed, PB_UP)) WarpzoneMainToolbarAction(WZTB_BUILD_RAIL);
		if (HasBit(pressed, PB_RIGHT)) WarpzoneMainToolbarAction(WZTB_BUILD_ROAD);
		if (HasBit(pressed, PB_DOWN)) WarpzoneMainToolbarAction(WZTB_BUILD_DOCKS);
		if (HasBit(pressed, PB_LEFT)) WarpzoneMainToolbarAction(WZTB_BUILD_AIRPORT);
	}
	if (in_game && !prompt) {
		if (HasBit(pressed, PB_NORTH)) WarpzoneMainToolbarAction(WZTB_TERRAFORM);
		if (HasBit(pressed, PB_VIEW)) WarpzoneMainToolbarAction(WZTB_SMALLMAP);
		if (HasBit(pressed, PB_MENU)) WarpzoneShowSeatScreen(seat);
	}
}

bool WarpzonePadConnected(int pad)
{
	return pad >= 0 && pad < MAX_PADS && _slots[pad].state.connected;
}

void WarpzonePadPoll()
{
	auto now = std::chrono::steady_clock::now();
	float dt = std::clamp(std::chrono::duration<float>(now - _last_poll).count(), 0.0f, 0.1f);
	_last_poll = now;

	/* The mouse moved the cursor since a controller last did: mouse mode. */
	if (_pad_cursor.x >= 0 && (_cursor.pos.x != _pad_cursor.x || _cursor.pos.y != _pad_cursor.y)) {
		wz_input_mouse_moved(Tracker(), static_cast<float>(_cursor.pos.x - _pad_cursor.x), static_cast<float>(_cursor.pos.y - _pad_cursor.y));
		_pad_cursor = {-1, -1};
	}

	PadStates states = ReadPads();
	bool in_game = _game_mode == GM_NORMAL && !HasModalProgress();
	bool prompt = WarpzonePromptOpen();
	bool first_seat_used = false;

	for (int i = 0; i < MAX_PADS; i++) {
		PadSlot &p = _slots[i];
		p.pad = i;
		p.state = states[i];
		if (!p.state.connected) {
			if (p.prev.connected) {
				/* Gone: let go of its buttons, then the seat waits for it (paused). */
				int seat = WarpzoneSeatOfPad(i);
				if (seat >= 0 && (p.left || p.right)) {
					WarpzoneSeatScope scope(static_cast<uint8_t>(seat));
					if (p.left) _left_button_down = false;
					if (p.right) _right_button_down = false;
				}
				wz_input_pad_disconnected(Tracker());
				WarpzoneSeatPadLost(i);
			}
			p = PadSlot{};
			continue;
		}

		const PadState &s = p.state;
		uint32_t pressed = s.buttons & ~p.prev.buttons;
		uint32_t released = p.prev.buttons & ~s.buttons;
		bool active = s.buttons != 0 || Shape(s.lx) != 0 || Shape(s.ly) != 0 || Shape(s.rx) != 0 || Shape(s.ry) != 0 || s.lt > 0.5f || s.rt > 0.5f;
		if (active || pressed != 0) wz_input_pad(Tracker(), s.family);

		/* The sync prompt: any controller answers. */
		if (prompt) {
			WarpzonePromptWindow *pw = dynamic_cast<WarpzonePromptWindow *>(FindWindowById(WC_WARPZONE_PROMPT, 0));
			if (pw != nullptr) {
				if (HasBit(pressed, PB_SOUTH)) pw->Answer(WZPA_YES);
				else if (HasBit(pressed, PB_EAST)) pw->Answer(WZPA_NO);
				else if (HasBit(pressed, PB_NORTH)) pw->Answer(WZPA_ALWAYS);
			}
			pressed &= ~((1u << PB_SOUTH) | (1u << PB_EAST) | (1u << PB_NORTH));
		}

		/* The warp menu: every controller drives it (each with its own cursor in the figure cards). */
		if (WarpzoneWarpMenuOpen()) {
			WarpzoneWarpMenuPad(i, pressed, s.buttons, s.lx, s.ly, dt);
			p.prev = p.state;
			continue;
		}

		int seat = WarpzoneSeatOfPad(i);
		if (seat < 0) {
			if (pressed != 0) {
				seat = WarpzoneSeatPadJoin(i, HasBit(pressed, PB_MENU));
				/* The START that joined has opened the seat screen already. */
				if (seat > 0) pressed &= ~(1u << PB_MENU);
			}
			if (seat < 0) {
				if (in_game) {
					p.prev = p.state;
					continue;
				}
				seat = 0; // menus: every controller moves the one cursor
			}
		}
		if (pressed != 0) WarpzoneSeatPadUsed(i);

		if (_warpzone_split && seat > 0) {
			WarpzoneSeatScope scope(static_cast<uint8_t>(seat));
			ApplyPad(p, seat, pressed, released, dt, in_game, prompt);
			HandleMouseEvents();
		} else {
			ApplyPad(p, seat, pressed, released, dt, in_game, prompt);
			if (active || pressed != 0 || released != 0) first_seat_used = true;
		}
		p.prev = p.state;
	}
	if (first_seat_used) _pad_cursor = _cursor.pos;

	WarpzoneSeatsTick();
	if (wz_input_changed(Tracker())) {
		for (Window *w : Window::Iterate()) w->SetDirty();
	}
	UpdateHints();
}

#endif /* WITH_WARPZONE_KIT */

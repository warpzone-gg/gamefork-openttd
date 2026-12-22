/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/**
 * @file warpzone_settings.cpp Warpzone build: the launcher's common settings.
 *
 * The Warpzone launcher keeps display mode, resolution and volumes for all its
 * games in <data>/settings.json and passes the path as WARPZONE_SETTINGS:
 *   {"display":"borderless"|"fullscreen"|"windowed","resolution":"desktop"|[w,h],
 *    "volume":{"master":1,"music":0.8,"effects":1}, ...}
 * Volumes are perceptual (0..1); every Warpzone game plays them at amplitude v*v.
 *
 * They are applied on start whenever they differ from what was applied last
 * time (remembered in warpzone-settings.applied in the personal dir), so a
 * change in the launcher always wins, while a change made in OpenTTD's own
 * Game Options stays until the launcher's settings change again.
 * Without a settings file (OpenTTD started on its own) nothing changes.
 */

#include "stdafx.h"
#include "warpzone_settings.h"
#include "3rdparty/nlohmann/json.hpp"
#include "debug.h"
#include "fileio_func.h"
#include "settings_type.h"
#include "string_func.h"
#include "video/video_driver.hpp"
#include "gfx_func.h"

#include <cmath>

#ifdef _WIN32
#	include <windows.h>
#endif

#include "safeguards.h"

bool _warpzone_borderless = false;
bool _warpzone_desktop_resolution = false;

/** Volumes still to apply after the full config load (WarpzoneApplyCommonVolumes); -1: none. */
static int _warpzone_music_vol = -1;
static int _warpzone_effect_vol = -1;

/** Read an environment variable as UTF-8 (wide on Windows, so non-ASCII user names work). */
static std::string WarpzoneEnv(const char *name)
{
#ifdef _WIN32
	wchar_t buf[2048];
	DWORD n = GetEnvironmentVariableW(OTTD2FS(name).c_str(), buf, static_cast<DWORD>(std::size(buf)));
	if (n == 0 || n >= std::size(buf)) return {};
	return FS2OTTD(std::wstring_view(buf, n));
#else
	auto v = GetEnv(name);
	return v.has_value() ? std::string(*v) : std::string{};
#endif
}

/** Where the launcher keeps settings.json; empty when unknown. */
static std::string WarpzoneSettingsPath()
{
	std::string p = WarpzoneEnv("WARPZONE_SETTINGS");
	if (!p.empty()) return p;
	std::string home = WarpzoneEnv("WARPZONE_HOME");
	if (home.empty()) {
#if defined(_WIN32)
		std::string appdata = WarpzoneEnv("APPDATA");
		if (!appdata.empty()) home = appdata + "\\warpzone";
#elif defined(__APPLE__)
		std::string h = WarpzoneEnv("HOME");
		if (!h.empty()) home = h + "/Library/Application Support/warpzone";
#else
		std::string xdg = WarpzoneEnv("XDG_DATA_HOME");
		std::string h = WarpzoneEnv("HOME");
		if (!xdg.empty()) {
			home = xdg + "/warpzone";
		} else if (!h.empty()) {
			home = h + "/.local/share/warpzone";
		}
#endif
	}
	if (home.empty()) return {};
	return home + PATHSEP + "settings.json";
}

static std::string ReadWholeFile(const std::string &path)
{
	auto f = FileHandle::Open(path, "rb");
	if (!f.has_value()) return {};
	std::string data;
	char buf[4096];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), *f)) > 0 && data.size() < 1024 * 1024) data.append(buf, n);
	return data;
}

/** A perceptual volume from settings.json, clamped to 0..1. */
static double Volume(const nlohmann::json &volume, const char *key, double def)
{
	auto it = volume.find(key);
	if (it == volume.end() || !it->is_number()) return def;
	return std::clamp(it->get<double>(), 0.0, 1.0);
}

void WarpzoneApplyCommonSettings()
{
	std::string path = WarpzoneSettingsPath();
	if (path.empty()) return;
	std::string text = ReadWholeFile(path);
	/* The launcher sets WARPZONE_SETTINGS even before it ever wrote the file: then its defaults apply. */
	if (text.empty() && WarpzoneEnv("WARPZONE_SETTINGS").empty()) return;

	nlohmann::json s = nlohmann::json::parse(text, nullptr, false);
	if (!s.is_object()) s = nlohmann::json::object();

	/* Defaults as in the Warpzone kit: borderless at desktop resolution, volumes 1.0 / 0.8 / 1.0. */
	std::string display = "borderless";
	if (auto it = s.find("display"); it != s.end() && it->is_string()) display = it->get<std::string>();
	if (display != "fullscreen" && display != "windowed") display = "borderless";

	uint res_w = 0, res_h = 0; // 0: desktop
	if (auto it = s.find("resolution"); it != s.end() && it->is_array() && it->size() == 2 && (*it)[0].is_number_unsigned() && (*it)[1].is_number_unsigned()) {
		res_w = std::clamp<uint>((*it)[0].get<uint>(), 320, UINT16_MAX / 2);
		res_h = std::clamp<uint>((*it)[1].get<uint>(), 240, UINT16_MAX / 2);
	}

	nlohmann::json volume = nlohmann::json::object();
	if (auto it = s.find("volume"); it != s.end() && it->is_object()) volume = *it;
	double master = Volume(volume, "master", 1.0);
	double music = Volume(volume, "music", 0.8);
	double effects = Volume(volume, "effects", 1.0);

	/* Warpzone amplitude is v*v. OpenTTD's effects slider s plays at (s/127)^3 (mixer.cpp).
	 * Music: FluidSynth's gain is linear in s; Windows MIDI scales channel volume (CC7)
	 * linearly, which General MIDI synths play at (CC7/127)^2. */
	double music_gain = std::pow(master * music, 2.0);
	double effects_gain = std::pow(master * effects, 2.0);
	auto to_slider = [](double v) { return static_cast<uint8_t>(std::clamp<long>(std::lround(v * 127.0), 0, 127)); };
	uint8_t effect_vol = to_slider(std::cbrt(effects_gain));
#ifdef _WIN32
	uint8_t music_vol = to_slider(std::sqrt(music_gain));
#else
	uint8_t music_vol = to_slider(music_gain);
#endif

	/* Borderless holds for every start from the launcher, so OpenTTD's own fullscreen toggle follows it too. */
	_warpzone_borderless = (display == "borderless");

	std::string key = fmt::format("display={} resolution={}x{} music={} effects={}", display, res_w, res_h, music_vol, effect_vol);
	std::string applied_path = _personal_dir + "warpzone-settings.applied";
	std::string applied = ReadWholeFile(applied_path);
	while (!applied.empty() && (applied.back() == '\n' || applied.back() == '\r')) applied.pop_back();
	if (applied == key) {
		Debug(misc, 1, "Warpzone: launcher settings unchanged ({}), keeping openttd.cfg", key);
		return;
	}
	Debug(misc, 0, "Warpzone: applying launcher settings from {}: {}", path, key);

	_fullscreen = (display != "windowed");
	if (display == "borderless") {
		/* The window covers the desktop; the size is kept for when the player switches to a window. */
		if (res_w != 0) _cur_resolution = {res_w, res_h};
	} else if (res_w != 0) {
		_cur_resolution = {res_w, res_h};
	} else if (display == "fullscreen") {
		_warpzone_desktop_resolution = true;
	} else {
		_cur_resolution = {0, 0}; // a window: OpenTTD's own choice, 3/4 of the desktop
	}
	/* The volumes are not startup settings: OpenTTD loads them later, so they are set after that. */
	_warpzone_music_vol = music_vol;
	_warpzone_effect_vol = effect_vol;

	if (auto f = FileHandle::Open(applied_path, "wb"); f.has_value()) {
		key += '\n';
		fwrite(key.data(), 1, key.size(), *f);
	}
}

void WarpzoneApplyCommonVolumes()
{
	if (_warpzone_music_vol >= 0) _settings_client.music.music_vol = static_cast<uint8_t>(_warpzone_music_vol);
	if (_warpzone_effect_vol >= 0) _settings_client.music.effect_vol = static_cast<uint8_t>(_warpzone_effect_vol);
	_warpzone_music_vol = _warpzone_effect_vol = -1;
}

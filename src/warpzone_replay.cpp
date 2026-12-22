/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/**
 * @file warpzone_replay.cpp Warpzone build: replays from the deterministic command log.
 *
 * OpenTTD is deterministic: the same savegame plus the same commands at the
 * same ticks give the same game (multiplayer rests on it). A replay is the
 * kit's .wzreplay: savegames as keyframes and, per tick, every command that
 * ran, in order, with the place in the tick it ran at:
 *   0  between two ticks (players, the network queue, game scripts while paused),
 *   1  inside AI::GameLoop (the AIs' own commands),
 *   2  inside Game::GameLoop (the game script's).
 * Commands the state loop posts by itself (a new AI company) are not logged:
 * the loop posts them again on playback. On playback AIs and game scripts do
 * not run; their logged commands are put in at their place instead. In a
 * network game every command goes through the queue, so all of them are
 * logged and the loop's own ones are ignored on playback.
 *
 * The same stream goes to spectators (warpzone_social.cpp): they simulate it
 * with the playback code here.
 */

#include "stdafx.h"
#include "warpzone_replay.h"
#include "command_func.h"
#include "company_base.h"
#include "company_func.h"
#include "debug.h"
#include "error.h"
#include "fileio_func.h"
#include "gfx_func.h"
#include "openttd.h"
#include "saveload/saveload.h"
#include "saveload/saveload_filter.h"
#include "settings_type.h"
#include "strings_func.h"
#include "timer/timer_game_calendar.h"
#include "timer/timer_game_tick.h"
#include "timer/timer_game_economy.h"
#include "window_func.h"
#include "window_gui.h"
#include "zoom_func.h"
#include "core/random_func.hpp"
#include "network/network.h"
#include "table/strings.h"
#include "3rdparty/nlohmann/json.hpp"

bool _warpzone_replay_recording = false;
bool _warpzone_replay_playing = false;
uint8_t _warpzone_replay_phase = 0;
bool _warpzone_replay_networked = false;

#ifdef WITH_WARPZONE_KIT

#include <warpzone.h>
#include <chrono>
#include <filesystem>
#include <fstream>

#include "safeguards.h"

using json = nlohmann::json;

extern bool SafeLoad(const std::string &filename, SaveLoadOperation fop, DetailedFileType dft, GameMode newgm, Subdirectory subdir, std::shared_ptr<struct LoadFilter> lf);
bool WarpzoneReplayExecute(Commands cmd, CompanyID company, StringID err, const CommandDataBuffer &data); // network_command.cpp
void WarpzoneAchievementsMute(bool mute); // warpzone_sync.cpp

static constexpr const char *GAME_ID = "transport-tycoon-deluxe";

/* ---- savegames in memory -------------------------------------------------- */

struct MemorySaveFilter : SaveFilter {
	std::vector<uint8_t> &out;
	explicit MemorySaveFilter(std::vector<uint8_t> &out) : SaveFilter(nullptr), out(out) {}
	void Write(uint8_t *buf, size_t len) override { this->out.insert(this->out.end(), buf, buf + len); }
};

struct MemoryLoadFilter : LoadFilter {
	std::vector<uint8_t> data;
	size_t pos = 0;
	explicit MemoryLoadFilter(const uint8_t *d, size_t len) : LoadFilter(nullptr), data(d, d + len) {}
	size_t Read(uint8_t *buf, size_t len) override
	{
		size_t n = std::min(len, this->data.size() - this->pos);
		std::copy_n(this->data.data() + this->pos, n, buf);
		this->pos += n;
		return n;
	}
	void Reset() override { this->pos = 0; }
};

/* ---- the game for the kit --------------------------------------------------- */

struct Pending {
	Commands cmd;
	CompanyID company;
	StringID err;
	CommandDataBuffer data;
};
static std::vector<Pending> _pending_ai, _pending_gs;
static bool _reopen_controls = false;

static size_t Snapshot(void *, uint8_t *buf, size_t cap)
{
	/* The kit asks for the size first: save once, hand out the bytes on the second call. */
	static std::vector<uint8_t> last;
	if (buf == nullptr || last.empty()) {
		last.clear();
		uint32_t before = _random.state[0];
		if (SaveWithFilter(std::make_shared<MemorySaveFilter>(last), false) != SL_OK) last.clear();
		Debug(misc, 2, "[warpzone] snapshot {} bytes, random {:08x} -> {:08x}", last.size(), before, _random.state[0]);
		if (buf == nullptr) return last.size();
	}
	size_t n = std::min(cap, last.size());
	std::copy_n(last.data(), n, buf);
	last.clear();
	return n;
}

static int Restore(void *, const uint8_t *state, size_t len)
{
	_file_to_saveload.SetMode(FIOS_TYPE_FILE, SLO_LOAD);
	bool ok = SafeLoad({}, SLO_LOAD, DFT_GAME_FILE, GM_NORMAL, NO_DIRECTORY, std::make_shared<MemoryLoadFilter>(state, len));
	if (!ok) return -1;
	SetLocalCompany(COMPANY_SPECTATOR);
	MarkWholeScreenDirty();
	_reopen_controls = true;
	Debug(misc, 2, "[warpzone] replay keyframe loaded: {:08x} {:08x} at {}", _random.state[0], _random.state[1], TimerGameEconomy::date.base());
	return 0;
}

static void Run(const Pending &p)
{
	WarpzoneReplayExecute(p.cmd, p.company, p.err, p.data);
}

/** One logged command: phase u8, company u8, cmd u16, err u32, length u32, data. */
static void Parse(const uint8_t *d, size_t len, std::vector<std::pair<uint8_t, Pending>> &out)
{
	size_t i = 0;
	auto u32 = [&](size_t at) { return static_cast<uint32_t>(d[at]) | static_cast<uint32_t>(d[at + 1]) << 8 | static_cast<uint32_t>(d[at + 2]) << 16 | static_cast<uint32_t>(d[at + 3]) << 24; };
	while (i + 12 <= len) {
		uint8_t phase = d[i];
		Pending p;
		p.company = static_cast<CompanyID>(d[i + 1]);
		p.cmd = static_cast<Commands>(d[i + 2] | d[i + 3] << 8);
		p.err = static_cast<StringID>(u32(i + 4));
		uint32_t n = u32(i + 8);
		i += 12;
		if (i + n > len) break;
		p.data.assign(d + i, d + i + n);
		i += n;
		if (p.cmd < CMD_END) out.emplace_back(phase, std::move(p));
	}
}

static void Step(void *, uint64_t, const wz_replay_input *inputs, size_t n)
{
	_pending_ai.clear();
	_pending_gs.clear();
	std::vector<std::pair<uint8_t, Pending>> cmds;
	for (size_t i = 0; i < n; i++) Parse(inputs[i].data, inputs[i].len, cmds);
	for (auto &[phase, p] : cmds) {
		if (phase == 1) {
			_pending_ai.push_back(std::move(p));
		} else if (phase == 2) {
			_pending_gs.push_back(std::move(p));
		} else {
			Run(p);
		}
	}
	StateGameLoop();
	/* The loop did not get there (paused): do not lose them. */
	for (const Pending &p : _pending_ai) Run(p);
	for (const Pending &p : _pending_gs) Run(p);
	_pending_ai.clear();
	_pending_gs.clear();
}

static uint64_t Checksum(void *)
{
	return static_cast<uint64_t>(_random.state[0]) << 32 | _random.state[1];
}

static wz_replay_game _game{nullptr, &Snapshot, &Restore, &Step, &Checksum, nullptr};

void WarpzoneReplayInject(uint8_t phase)
{
	std::vector<Pending> &list = phase == 1 ? _pending_ai : _pending_gs;
	std::vector<Pending> run;
	run.swap(list);
	for (const Pending &p : run) Run(p);
}

/* ---- recording -------------------------------------------------------------- */

static wz_replay_writer *_writer = nullptr;
static bool _writer_stream = false;
static std::vector<uint8_t> _blob; ///< This tick's commands.
static std::string _writer_path;

static std::string ReplayDir()
{
	std::string dir = _personal_dir + "replays" PATHSEP;
	FioCreateDirectory(dir);
	return dir;
}

bool WarpzoneReplaysEnabled()
{
	if (const char *e = std::getenv("WARPZONE_REPLAYS"); e != nullptr) return std::string_view(e) != "0";
	return !FileExists(_personal_dir + "warpzone-replays-off");
}

void WarpzoneReplaysSetEnabled(bool on)
{
	std::string marker = _personal_dir + "warpzone-replays-off";
	if (on) {
		std::error_code ec;
		std::filesystem::remove(OTTD2FS(marker), ec);
		if (!_warpzone_replay_recording && _game_mode == GM_NORMAL) WarpzoneReplayGameStarted();
	} else {
		std::ofstream(std::filesystem::path(OTTD2FS(marker))) << "off\n";
		WarpzoneReplayStop();
	}
}

/** Keep the 20 newest replays. */
static void Prune()
{
	std::vector<std::filesystem::path> files;
	std::error_code ec;
	for (const auto &e : std::filesystem::directory_iterator(OTTD2FS(ReplayDir()), ec)) {
		if (e.path().extension() == ".wzreplay") files.push_back(e.path());
	}
	std::sort(files.begin(), files.end());
	while (files.size() > 20) {
		std::filesystem::remove(files.front(), ec);
		files.erase(files.begin());
	}
}

void WarpzoneReplayRecord(Commands cmd, StringID err, CompanyID company, const CommandDataBuffer &data)
{
	if (_warpzone_replay_phase == 3) return; // the state loop posts it again on playback
	uint8_t phase = _warpzone_replay_phase;
	auto put32 = [](std::vector<uint8_t> &b, uint32_t v) { for (int i = 0; i < 4; i++) b.push_back(static_cast<uint8_t>(v >> (8 * i))); };
	_blob.push_back(phase);
	_blob.push_back(company.base());
	_blob.push_back(static_cast<uint8_t>(cmd));
	_blob.push_back(static_cast<uint8_t>(cmd >> 8));
	put32(_blob, err);
	put32(_blob, static_cast<uint32_t>(data.size()));
	_blob.insert(_blob.end(), data.begin(), data.end());
}

static void StartWriter(bool stream)
{
	WarpzoneReplayStop();
	if (_game_mode != GM_NORMAL || _warpzone_replay_playing) return;
	if (!stream && !WarpzoneReplaysEnabled()) return;
	int64_t now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
	json seats = json::array();
	for (const Company *c : Company::Iterate()) seats.push_back({{"seat", c->index.base()}, {"bot", c->is_ai}});
	json header = {
		{"game", GAME_ID}, {"game_version", WARPZONE_VERSION}, {"build", std::string(WARPZONE_VERSION) + "-openttd-15.3"},
		{"seed", _settings_game.game_creation.generation_seed}, {"tick_rate", Ticks::TICKS_PER_SECOND},
		{"started", now}, {"seats", seats}, {"participants", json::array()}, {"stats", json::array()},
	};
	/* Keyframes every game year (a save is a short stall and about 100 KB), checksums daily. */
	json options = {{"keyframe_ticks", Ticks::DAY_TICKS * 365}, {"checksum_ticks", Ticks::DAY_TICKS}, {"flush_ticks", Ticks::DAY_TICKS}, {"stream", stream}};
	header["networked"] = _networking; // read back by our own playback
	_writer_path = ReplayDir() + fmt::format("{}.wzreplay", now);
	_blob.clear();
	_writer = wz_replay_writer_create(_writer_path.c_str(), header.dump().c_str(), options.dump().c_str(), &_game, nullptr);
	if (_writer == nullptr) {
		const char *e = wz_last_error();
		Debug(misc, 0, "[warpzone] replay: {}", e != nullptr ? e : "?");
		return;
	}
	_writer_stream = stream;
	_warpzone_replay_recording = true;
	Debug(misc, 2, "[warpzone] replay keyframe saved: {:08x} {:08x} at {}", _random.state[0], _random.state[1], TimerGameEconomy::date.base());
	Debug(misc, 1, "[warpzone] recording {}", _writer_path);
	Prune();
}

void WarpzoneReplayGameStarted()
{
	StartWriter(false);
}

wz_replay_writer *WarpzoneReplayStreamWriter()
{
	if (_writer == nullptr || !_writer_stream) StartWriter(true);
	return _writer;
}

void WarpzoneReplayStop()
{
	_warpzone_replay_recording = false;
	_blob.clear();
	if (_writer == nullptr) return;
	char *done = wz_replay_writer_finish(_writer);
	if (done != nullptr) {
		Debug(misc, 1, "[warpzone] replay done: {}", done);
		wz_string_free(done);
	}
	_writer = nullptr;
	_writer_stream = false;
}

void WarpzoneReplayTickDone()
{
	if (!_warpzone_replay_recording || _writer == nullptr) return;
	if (!_blob.empty()) wz_replay_writer_input(_writer, 0, _blob.data(), _blob.size());
	_blob.clear();
	if (wz_replay_writer_end_tick(_writer, &_game, nullptr) != 0) {
		const char *e = wz_last_error();
		Debug(misc, 0, "[warpzone] replay stopped: {}", e != nullptr ? e : "?");
		WarpzoneReplayStop();
	}
}

/* ---- playback ---------------------------------------------------------------- */

static wz_replay *_replay = nullptr;
static uint64_t _replay_end = 0;
static int _replay_speed = 1; ///< Ticks per frame; 0 = paused.
static int64_t _pending_seek = 0; ///< Seek at the next frame (loading a keyframe closes every window).
static bool _replay_at_end = false;
static size_t _replay_desyncs = 0;
static std::string _launch_file; ///< A replay to open at the next frame.

static void ShowControls();

static void CloseReplay()
{
	if (_replay != nullptr) wz_replay_close(_replay);
	_replay = nullptr;
	_warpzone_replay_playing = false;
	_warpzone_replay_networked = false;
	WarpzoneAchievementsMute(false);
}

static bool OpenReplay(const std::string &path)
{
	WarpzoneReplayStop();
	CloseReplay();
	_replay = wz_replay_open(path.c_str());
	if (_replay == nullptr) {
		const char *e = wz_last_error();
		ShowErrorMessage(GetEncodedString(STR_WARPZONE_REPLAY_ERROR, std::string(e != nullptr ? e : path)), {}, WL_ERROR);
		return false;
	}
	char *h = wz_replay_header(_replay);
	json header = json::parse(h != nullptr ? h : "{}", nullptr, false);
	if (h != nullptr) wz_string_free(h);
	_warpzone_replay_networked = header.is_object() && header.value("networked", false);
	char *info = wz_replay_info(_replay);
	json ij = json::parse(info != nullptr ? info : "{}", nullptr, false);
	if (info != nullptr) wz_string_free(info);
	_replay_end = ij.is_object() ? ij.value("end_tick", 0ULL) : 0;
	_warpzone_replay_playing = true;
	WarpzoneAchievementsMute(true);
	_replay_speed = 1;
	_replay_at_end = false;
	_replay_desyncs = 0;
	if (wz_replay_start(_replay, &_game) != 0) {
		const char *e = wz_last_error();
		CloseReplay();
		ShowErrorMessage(GetEncodedString(STR_WARPZONE_REPLAY_ERROR, std::string(e != nullptr ? e : "start")), {}, WL_ERROR);
		_switch_mode = SM_MENU;
		return false;
	}
	ShowControls();
	return true;
}

static void Seek(int64_t delta)
{
	if (_replay == nullptr) return;
	int64_t to = std::clamp<int64_t>(static_cast<int64_t>(wz_replay_tick(_replay)) + delta, 0, static_cast<int64_t>(_replay_end));
	wz_replay_seek(_replay, &_game, static_cast<uint64_t>(to));
	_replay_at_end = false;
}

static void CheckDesyncs()
{
	char *d = wz_replay_desyncs(_replay);
	if (d == nullptr) return;
	json j = json::parse(d, nullptr, false);
	wz_string_free(d);
	if (j.is_array() && j.size() > _replay_desyncs) {
		if (_replay_desyncs == 0) Debug(misc, 0, "[warpzone] replay differs from tick {}", j[0].value("tick", 0ULL));
		_replay_desyncs = j.size();
		SetWindowDirty(WC_WARPZONE_REPLAY, 0);
	}
}

/* ---- spectating ------------------------------------------------------------ */

static wz_spectator_receiver *_spectator = nullptr;

void WarpzoneSpectateBegin()
{
	WarpzoneReplayStop();
	CloseReplay();
	if (_spectator != nullptr) wz_spectator_receiver_free(_spectator);
	_spectator = wz_spectator_receiver_new();
	_warpzone_replay_playing = true;
	_warpzone_replay_networked = false;
	WarpzoneAchievementsMute(true);
}

void WarpzoneSpectateData(const uint8_t *data, size_t len)
{
	if (_spectator != nullptr) wz_spectator_receive(_spectator, data, len);
}

void WarpzoneSpectateEnd()
{
	if (_spectator == nullptr) return;
	wz_spectator_receiver_free(_spectator);
	_spectator = nullptr;
	_warpzone_replay_playing = false;
	WarpzoneAchievementsMute(false);
	CloseWindowById(WC_WARPZONE_REPLAY, 0);
	_switch_mode = SM_MENU;
}

bool WarpzoneSpectating()
{
	return _spectator != nullptr;
}

bool WarpzoneReplayGameLoop()
{
	if (!_launch_file.empty() && !_warpzone_replay_playing && _switch_mode == SM_NONE) WarpzoneReplayStartLaunch();
	if (!_warpzone_replay_playing) return false;
	if (_pending_seek != 0) {
		int64_t d = _pending_seek;
		_pending_seek = 0;
		Seek(d);
	}
	if (_spectator != nullptr) {
		/* As fast as it comes, but catch up gently after a keyframe. */
		int64_t r = wz_spectator_advance(_spectator, &_game, 8);
		if (r < 0) {
			const char *e = wz_last_error();
			Debug(misc, 0, "[warpzone] spectating: {}", e != nullptr ? e : "?");
		}
	} else if (_replay != nullptr && _replay_speed > 0 && !_replay_at_end) {
		for (int i = 0; i < _replay_speed; i++) {
			int r = wz_replay_step(_replay, &_game);
			if (r <= 0) {
				_replay_at_end = true;
				CheckDesyncs();
				Debug(misc, 0, "[warpzone] replay ended at tick {}, {} desyncs", wz_replay_tick(_replay), _replay_desyncs);
				SetWindowDirty(WC_WARPZONE_REPLAY, 0);
				break;
			}
		}
		CheckDesyncs();
	}
	if (_reopen_controls) {
		_reopen_controls = false;
		ShowControls();
	}
	static int frame = 0;
	if (++frame % 10 == 0) SetWindowDirty(WC_WARPZONE_REPLAY, 0);
	return true;
}

/* ---- launch ------------------------------------------------------------------ */

void WarpzoneReplayParseLaunch(int argc, const char *const *argv)
{
	char buf[4096];
	size_t n = wz_replay_launch_json(argc, argv, buf, sizeof(buf));
	if (n == 0 || n >= sizeof(buf)) return;
	json j = json::parse(std::string(buf, n), nullptr, false);
	if (!j.is_object()) return;
	if (j.contains("watch")) _launch_file = j["watch"].value("file", "");
	if (j.contains("resume")) _launch_file = j["resume"].value("file", ""); // played on from its start: no seat screen yet
}

bool WarpzoneReplayLaunchPending()
{
	return !_launch_file.empty();
}

void WarpzoneReplayStartLaunch()
{
	std::string f = std::move(_launch_file);
	_launch_file.clear();
	if (!f.empty()) OpenReplay(f);
}

/* ---- windows ------------------------------------------------------------------ */

enum WarpzoneReplayWidgets : WidgetID {
	WID_WZR_CAPTION,
	WID_WZR_INFO,
	WID_WZR_BACK,
	WID_WZR_PLAY,
	WID_WZR_FASTER,
	WID_WZR_FORWARD,
	WID_WZR_CLOSE,
	WID_WZR_LIST,
	WID_WZR_RECORD,
};

static constexpr std::initializer_list<NWidgetPart> _nested_replay_controls_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CAPTION, COLOUR_BROWN, WID_WZR_CAPTION), SetStringTip(STR_WARPZONE_REPLAY_CAPTION),
	EndContainer(),
	NWidget(WWT_PANEL, COLOUR_BROWN),
		NWidget(WWT_EMPTY, INVALID_COLOUR, WID_WZR_INFO), SetMinimalSize(300, 24), SetFill(1, 0), SetPadding(WidgetDimensions::unscaled.framerect),
	EndContainer(),
	NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
		NWidget(WWT_PUSHTXTBTN, COLOUR_ORANGE, WID_WZR_BACK), SetStringTip(STR_WARPZONE_REPLAY_BACK), SetFill(1, 0),
		NWidget(WWT_PUSHTXTBTN, COLOUR_ORANGE, WID_WZR_PLAY), SetStringTip(STR_WARPZONE_REPLAY_PAUSE), SetFill(1, 0),
		NWidget(WWT_PUSHTXTBTN, COLOUR_ORANGE, WID_WZR_FASTER), SetStringTip(STR_WARPZONE_REPLAY_FASTER), SetFill(1, 0),
		NWidget(WWT_PUSHTXTBTN, COLOUR_ORANGE, WID_WZR_FORWARD), SetStringTip(STR_WARPZONE_REPLAY_FORWARD), SetFill(1, 0),
		NWidget(WWT_PUSHTXTBTN, COLOUR_ORANGE, WID_WZR_CLOSE), SetStringTip(STR_WARPZONE_REPLAY_CLOSE), SetFill(1, 0),
	EndContainer(),
};

static WindowDesc _replay_controls_desc(
	WDP_MANUAL, {}, 0, 0,
	WC_WARPZONE_REPLAY, WC_NONE,
	{},
	_nested_replay_controls_widgets
);

struct WarpzoneReplayControls : Window {
	WarpzoneReplayControls() : Window(_replay_controls_desc)
	{
		this->InitNested(0);
		this->left = (_screen.width - this->width) / 2;
		this->top = _screen.height - this->height - ScaleGUITrad(40);
		this->SetDirty();
	}

	std::string GetWidgetString(WidgetID widget, StringID stringid) const override
	{
		if (widget == WID_WZR_PLAY && _spectator == nullptr) return GetString(_replay_speed == 0 ? STR_WARPZONE_REPLAY_PLAY : STR_WARPZONE_REPLAY_PAUSE);
		if (widget == WID_WZR_CAPTION && _spectator != nullptr) return GetString(STR_WARPZONE_SPECTATE_CAPTION);
		return this->Window::GetWidgetString(widget, stringid);
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		if (widget != WID_WZR_INFO) return;
		std::string line;
		if (_spectator != nullptr) {
			int64_t t = wz_spectator_tick(_spectator);
			line = t < 0 ? GetString(STR_WARPZONE_SPECTATE_WAITING) : GetString(STR_WARPZONE_SPECTATE_LINE, TimerGameCalendar::date);
		} else if (_replay != nullptr) {
			uint64_t t = wz_replay_tick(_replay);
			int pct = _replay_end > 0 ? static_cast<int>(t * 100 / _replay_end) : 0;
			line = GetString(_replay_at_end ? STR_WARPZONE_REPLAY_END : STR_WARPZONE_REPLAY_LINE, TimerGameCalendar::date, pct, _replay_speed);
		}
		DrawString(r.left, r.right, r.top, line, TC_WHITE, SA_HOR_CENTER);
		if (_replay_desyncs > 0) DrawString(r.left, r.right, r.top + GetCharacterHeight(FS_NORMAL), STR_WARPZONE_REPLAY_DESYNC, TC_ORANGE, SA_HOR_CENTER);
	}

	void UpdateWidgetSize(WidgetID widget, Dimension &size, const Dimension &, Dimension &, Dimension &) override
	{
		if (widget == WID_WZR_INFO) size.height = 2 * GetCharacterHeight(FS_NORMAL);
	}

	void OnClick(Point, WidgetID widget, int) override
	{
		switch (widget) {
			case WID_WZR_BACK: _pending_seek -= static_cast<int64_t>(Ticks::DAY_TICKS) * 30; break;
			case WID_WZR_FORWARD: _pending_seek += static_cast<int64_t>(Ticks::DAY_TICKS) * 30; break;
			case WID_WZR_PLAY: _replay_speed = _replay_speed == 0 ? 1 : 0; break;
			case WID_WZR_FASTER: _replay_speed = _replay_speed >= 64 ? 1 : std::max(1, _replay_speed * 4); break;
			case WID_WZR_CLOSE:
				if (_spectator != nullptr) {
					extern void WarpzoneSocialStopWatching();
					WarpzoneSocialStopWatching();
				} else {
					CloseReplay();
					_switch_mode = SM_MENU;
				}
				return;
		}
		this->SetDirty();
	}
};

static void ShowControls()
{
	if (FindWindowById(WC_WARPZONE_REPLAY, 0) == nullptr) new WarpzoneReplayControls();
}

/* The list of replays on this computer (main menu). */

static constexpr std::initializer_list<NWidgetPart> _nested_replay_list_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, COLOUR_BROWN),
		NWidget(WWT_CAPTION, COLOUR_BROWN), SetStringTip(STR_WARPZONE_REPLAYS_CAPTION),
	EndContainer(),
	NWidget(WWT_PANEL, COLOUR_BROWN),
		NWidget(WWT_EMPTY, INVALID_COLOUR, WID_WZR_LIST), SetMinimalSize(360, 120), SetFill(1, 1), SetPadding(WidgetDimensions::unscaled.framerect),
	EndContainer(),
	NWidget(WWT_TEXTBTN, COLOUR_ORANGE, WID_WZR_RECORD), SetStringTip(STR_WARPZONE_REPLAYS_RECORD), SetFill(1, 0),
};

static WindowDesc _replay_list_desc(
	WDP_CENTER, {}, 0, 0,
	WC_WARPZONE_REPLAY, WC_NONE,
	{},
	_nested_replay_list_widgets
);

struct WarpzoneReplayList : Window {
	struct Entry {
		std::string path;
		std::string label;
	};
	std::vector<Entry> entries;

	WarpzoneReplayList() : Window(_replay_list_desc)
	{
		std::vector<std::filesystem::path> files;
		std::error_code ec;
		for (const auto &e : std::filesystem::directory_iterator(OTTD2FS(ReplayDir()), ec)) {
			if (e.path().extension() == ".wzreplay") files.push_back(e.path());
		}
		std::sort(files.rbegin(), files.rend());
		for (const auto &f : files) {
			Entry e;
			e.path = FS2OTTD(f.native());
			wz_replay *r = wz_replay_open(e.path.c_str());
			if (r == nullptr) continue;
			char *h = wz_replay_header(r);
			char *i = wz_replay_info(r);
			json hj = json::parse(h != nullptr ? h : "{}", nullptr, false);
			json ij = json::parse(i != nullptr ? i : "{}", nullptr, false);
			if (h != nullptr) wz_string_free(h);
			if (i != nullptr) wz_string_free(i);
			wz_replay_close(r);
			int64_t started = hj.is_object() ? hj.value("started", 0LL) : 0;
			uint64_t ticks = ij.is_object() ? ij.value("duration_ticks", 0ULL) : 0;
			std::time_t t = static_cast<std::time_t>(started);
			char when[64] = "?";
			if (std::tm *tm = std::localtime(&t); tm != nullptr) std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M", tm);
			e.label = GetString(STR_WARPZONE_REPLAYS_ROW, std::string(when), ticks / Ticks::DAY_TICKS);
			this->entries.push_back(std::move(e));
			if (this->entries.size() >= 20) break;
		}
		this->InitNested(1);
		this->SetWidgetLoweredState(WID_WZR_RECORD, WarpzoneReplaysEnabled());
	}

	int RowHeight() const { return GetCharacterHeight(FS_NORMAL) + ScaleGUITrad(6); }

	void UpdateWidgetSize(WidgetID widget, Dimension &size, const Dimension &, Dimension &, Dimension &) override
	{
		if (widget == WID_WZR_LIST) size.height = std::max<uint>(size.height, static_cast<uint>(std::max<size_t>(this->entries.size(), 3)) * this->RowHeight());
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		if (widget != WID_WZR_LIST) return;
		if (this->entries.empty()) {
			DrawString(r.left, r.right, r.top, STR_WARPZONE_REPLAYS_NONE, TC_WHITE);
			return;
		}
		int y = r.top;
		for (const Entry &e : this->entries) {
			DrawString(r.left, r.right, y + ScaleGUITrad(3), e.label, TC_WHITE);
			y += this->RowHeight();
		}
	}

	void OnClick(Point pt, WidgetID widget, int) override
	{
		if (widget == WID_WZR_RECORD) {
			WarpzoneReplaysSetEnabled(!WarpzoneReplaysEnabled());
			this->SetWidgetLoweredState(WID_WZR_RECORD, WarpzoneReplaysEnabled());
			this->SetDirty();
			return;
		}
		if (widget != WID_WZR_LIST) return;
		int i = (pt.y - this->GetWidget<NWidgetBase>(WID_WZR_LIST)->pos_y) / this->RowHeight();
		if (i < 0 || i >= static_cast<int>(this->entries.size())) return;
		_launch_file = this->entries[i].path; // opened at the next frame: loading closes every window
		this->Close();
	}
};

void ShowWarpzoneReplays()
{
	CloseWindowById(WC_WARPZONE_REPLAY, 1);
	new WarpzoneReplayList();
}

#endif /* WITH_WARPZONE_KIT */

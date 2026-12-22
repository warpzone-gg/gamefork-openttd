/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/**
 * @file warpzone_mods.cpp Warpzone build: mods from the Warpzone mod repository.
 *
 * Next to OpenTTD's own Online Content (BaNaNaS), players browse, add and
 * remove mods of the Warpzone mod repository: NewGRFs, AIs and their
 * libraries, game scripts and theirs, scenarios and heightmaps (descriptor
 * [mods], install = "extract"). libwarpzone resolves, downloads, verifies and
 * unpacks them into the shared store and keeps the active set
 * (<home>/mods/transport-tycoon-deluxe/active.lock.json, the same one the
 * launcher's Mods tab edits). Here each active mod is mirrored into
 * <personal>/content_download/<type>/warpzone/<name>/, where OpenTTD's
 * scanners find it like downloaded content, and the scanners run again.
 * Joining a modded Warpzone room syncs exactly the room's set first
 * (warpzone_online.cpp), so NewGRFs match the server's.
 */

#include "stdafx.h"
#include "warpzone_online.h"
#include "ai/ai.hpp"
#include "debug.h"
#include "fileio_func.h"
#include "fios.h"
#include "game/game.hpp"
#include "gfx_func.h"
#include "openttd.h"
#include "querystring_gui.h"
#include "strings_func.h"
#include "textbuf_gui.h"
#include "window_func.h"
#include "window_gui.h"
#include "dropdown_func.h"
#include "dropdown_type.h"
#include "network/network_content.h"
#include "zoom_func.h"
#include "table/strings.h"
#include "3rdparty/nlohmann/json.hpp"

#ifdef WITH_WARPZONE_KIT

#include <warpzone.h>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

#include "safeguards.h"

using json = nlohmann::json;

static constexpr const char *GAME_ID = "transport-tycoon-deluxe";

/** The mod categories of the descriptor and where OpenTTD looks for them. */
struct ModCategory {
	const char *id;
	Subdirectory dir;
	StringID name;
};
static const ModCategory _categories[] = {
	{"newgrf", NEWGRF_DIR, STR_WARPZONE_MODS_CAT_NEWGRF},
	{"ai", AI_DIR, STR_WARPZONE_MODS_CAT_AI},
	{"ai-library", AI_LIBRARY_DIR, STR_WARPZONE_MODS_CAT_AI_LIBRARY},
	{"game-script", GAME_DIR, STR_WARPZONE_MODS_CAT_GAME_SCRIPT},
	{"gs-library", GAME_LIBRARY_DIR, STR_WARPZONE_MODS_CAT_GS_LIBRARY},
	{"scenario", SCENARIO_DIR, STR_WARPZONE_MODS_CAT_SCENARIO},
	{"heightmap", HEIGHTMAP_DIR, STR_WARPZONE_MODS_CAT_HEIGHTMAP},
};

static const ModCategory *FindCategory(const std::string &id)
{
	for (const ModCategory &c : _categories) {
		if (id == c.id) return &c;
	}
	return nullptr;
}

static std::string Take(char *s)
{
	if (s == nullptr) return {};
	std::string r(s);
	wz_string_free(s);
	return r;
}

static std::filesystem::path FsPath(const std::string &s)
{
	return std::filesystem::path(OTTD2FS(s));
}

/** content_download/<type>/warpzone/ of a category. */
static std::filesystem::path MirrorRoot(Subdirectory dir)
{
	return FsPath(FioGetDirectory(SP_AUTODOWNLOAD_DIR, dir)) / "warpzone";
}

static std::mutex _mutex;
static json _active = json::object(); ///< {"lockfile","paths"} of the active set.

/**
 * Mirror the active mod set into OpenTTD's content folders: copy what is new
 * or changed, remove what is no longer active. Offline; cheap when nothing
 * changed (a marker per mod names its version and hash).
 */
void WarpzoneModsMirror()
{
	json active = json::parse(Take(wz_mods_active(GAME_ID)), nullptr, false);
	if (!active.is_object()) active = json::object();
	{
		std::lock_guard<std::mutex> lock(_mutex);
		_active = active;
	}
	json lock = active.value("lockfile", json());
	json paths = active.value("paths", json::array());

	std::map<Subdirectory, std::set<std::string>> keep;
	std::error_code ec;
	if (lock.is_object()) {
		for (const json &m : lock.value("mods", json::array())) {
			std::string name = m.value("name", ""), version = m.value("version", ""), category = m.value("category", "");
			const ModCategory *cat = FindCategory(category);
			if (name.empty() || cat == nullptr) continue;
			/* The store's path of this mod: .../<name>/<version>/files */
			std::string src;
			for (const json &p : paths) {
				if (!p.is_string()) continue;
				std::string s = p.get<std::string>();
				std::replace(s.begin(), s.end(), '\\', '/');
				if (s.find("/" + name + "/" + version + "/") != std::string::npos || s.ends_with("/" + name + "/" + version)) {
					src = p.get<std::string>();
					break;
				}
			}
			if (src.empty()) continue;
			keep[cat->dir].insert(name);

			std::filesystem::path dst = MirrorRoot(cat->dir) / name;
			std::string marker = version + " " + m.value("sha256", "");
			std::filesystem::path marker_file = dst / ".warpzone-mod";
			std::ifstream in(marker_file);
			std::string have;
			std::getline(in, have);
			in.close();
			if (have == marker) continue;

			std::filesystem::remove_all(dst, ec);
			std::filesystem::create_directories(dst, ec);
			std::filesystem::copy(FsPath(src), dst, std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing, ec);
			if (ec) {
				Debug(misc, 0, "[warpzone] mod {}: copy failed: {}", name, ec.message());
				continue;
			}
			std::ofstream(marker_file) << marker << "\n";
			Debug(misc, 1, "[warpzone] mod {} {} ({}) active", name, version, category);
		}
	}
	/* Whatever is no longer in the set goes. */
	for (const ModCategory &c : _categories) {
		std::filesystem::path root = MirrorRoot(c.dir);
		if (!std::filesystem::is_directory(root, ec)) continue;
		for (const auto &entry : std::filesystem::directory_iterator(root, ec)) {
			std::string name = FS2OTTD(entry.path().filename().native());
			if (keep[c.dir].contains(name)) continue;
			std::filesystem::remove_all(entry.path(), ec);
			Debug(misc, 1, "[warpzone] mod {} removed", name);
		}
	}
}

/** Let every scanner see the mirrored set, as after an Online Content download. */
void WarpzoneModsRescan()
{
	TarScanner::DoScan({TarScanner::Mode::NewGRF, TarScanner::Mode::AI, TarScanner::Mode::Game, TarScanner::Mode::Scenario});
	AI::Rescan();
	Game::Rescan();
	RequestNewGRFScan();
	ScanScenarios();
	InvalidateWindowData(WC_SAVELOAD, 0, 0);
	InvalidateWindowClassesData(WC_GAME_OPTIONS);
	SetWindowClassesDirty(WC_WARPZONE_MODS);
}

/** A room's mod set was synced (wz_sync_mods): use it. */
void WarpzoneModsApplySynced()
{
	WarpzoneModsMirror();
	WarpzoneModsRescan();
}

std::string WarpzoneModsActiveHash()
{
	std::lock_guard<std::mutex> lock(_mutex);
	json l = _active.value("lockfile", json());
	return l.is_object() ? l.value("hash", "") : std::string{};
}

static std::set<std::string> ActiveNames()
{
	std::set<std::string> names;
	std::lock_guard<std::mutex> lock(_mutex);
	json l = _active.value("lockfile", json());
	if (l.is_object()) {
		for (const json &m : l.value("mods", json::array())) names.insert(m.value("name", ""));
	}
	return names;
}

/* ---- the window ------------------------------------------------------------------- */

static json _catalog = json::array();
static std::string _status;
static bool _busy = false;
static bool _apply = false; ///< The active set changed on the worker: mirror + rescan on the game thread.

static void Background(std::function<void()> f)
{
	{
		std::lock_guard<std::mutex> lock(_mutex);
		if (_busy) return;
		_busy = true;
	}
	SetWindowClassesDirty(WC_WARPZONE_MODS);
	std::thread([f = std::move(f)] {
		f();
		std::lock_guard<std::mutex> lock(_mutex);
		_busy = false;
	}).detach();
}

static void FetchCatalog(const std::string &category, const std::string &query)
{
	Background([category, query] {
		std::string s = Take(wz_mods_list(GAME_ID, category.empty() ? nullptr : category.c_str(), query.empty() ? nullptr : query.c_str(), nullptr));
		json list = json::parse(s, nullptr, false);
		const char *e = list.is_array() ? nullptr : wz_last_error();
		std::lock_guard<std::mutex> lock(_mutex);
		if (list.is_array()) _catalog = list;
		_status = e != nullptr ? std::string(e) : std::string{};
	});
}

static void Change(const std::string &name, bool add)
{
	{
		std::lock_guard<std::mutex> lock(_mutex);
		_status = GetString(add ? STR_WARPZONE_MODS_INSTALLING : STR_WARPZONE_MODS_REMOVING, name);
	}
	std::string done = GetString(add ? STR_WARPZONE_MODS_INSTALLED : STR_WARPZONE_MODS_REMOVED, name);
	Background([name, add, done] {
		std::string s = Take(add ? wz_mods_add(GAME_ID, WARPZONE_VERSION, name.c_str(), 1, nullptr) : wz_mods_remove(GAME_ID, WARPZONE_VERSION, name.c_str(), 1, nullptr));
		const char *e = s.empty() ? wz_last_error() : nullptr;
		std::lock_guard<std::mutex> lock(_mutex);
		_status = e != nullptr ? std::string(e) : done;
		if (e == nullptr) _apply = true;
	});
}

enum WarpzoneModsWidgets : WidgetID {
	WID_WZM_STATUS,
	WID_WZM_LIST,
	WID_WZM_DETAIL,
	WID_WZM_CATEGORY,
	WID_WZM_SEARCH,
	WID_WZM_REFRESH,
	WID_WZM_OPENTTD,
};

static constexpr std::initializer_list<NWidgetPart> _nested_mods_widgets = {
	NWidget(NWID_HORIZONTAL),
		NWidget(WWT_CLOSEBOX, COLOUR_BROWN),
		NWidget(WWT_CAPTION, COLOUR_BROWN), SetStringTip(STR_WARPZONE_MODS_CAPTION),
	EndContainer(),
	NWidget(WWT_PANEL, COLOUR_BROWN),
		NWidget(WWT_EMPTY, INVALID_COLOUR, WID_WZM_STATUS), SetMinimalSize(460, 28), SetFill(1, 0), SetPadding(4, 8, 4, 8),
		NWidget(WWT_EMPTY, INVALID_COLOUR, WID_WZM_LIST), SetMinimalSize(460, 220), SetFill(1, 1), SetPadding(4, 8, 4, 8),
		NWidget(WWT_EMPTY, INVALID_COLOUR, WID_WZM_DETAIL), SetMinimalSize(460, 44), SetFill(1, 0), SetPadding(4, 8, 4, 8),
	EndContainer(),
	NWidget(NWID_HORIZONTAL, NWidContainerFlag::EqualSize),
		NWidget(WWT_DROPDOWN, COLOUR_ORANGE, WID_WZM_CATEGORY), SetStringTip(STR_JUST_STRING), SetFill(1, 0),
		NWidget(WWT_PUSHTXTBTN, COLOUR_ORANGE, WID_WZM_SEARCH), SetStringTip(STR_WARPZONE_MODS_SEARCH), SetFill(1, 0),
		NWidget(WWT_PUSHTXTBTN, COLOUR_ORANGE, WID_WZM_REFRESH), SetStringTip(STR_WARPZONE_FRIENDS_REFRESH), SetFill(1, 0),
		NWidget(WWT_PUSHTXTBTN, COLOUR_ORANGE, WID_WZM_OPENTTD), SetStringTip(STR_WARPZONE_MODS_OPENTTD), SetFill(1, 0),
	EndContainer(),
};

static WindowDesc _mods_desc(
	WDP_CENTER, {}, 0, 0,
	WC_WARPZONE_MODS, WC_NONE,
	{},
	_nested_mods_widgets
);

struct WarpzoneModsWindow : Window {
	std::string category; ///< "" = all
	std::string query;
	mutable std::string selected; ///< Set by a click on a row (the rows are hit-tested from DrawWidget).
	int scroll = 0;
	mutable std::vector<std::pair<Rect, std::function<void()>>> hits;
	mutable int visible_rows = 0;
	uint acc = 0;

	WarpzoneModsWindow() : Window(_mods_desc)
	{
		this->InitNested(0);
		FetchCatalog(this->category, this->query);
	}

	std::string GetWidgetString(WidgetID widget, StringID stringid) const override
	{
		if (widget == WID_WZM_CATEGORY) {
			const ModCategory *c = FindCategory(this->category);
			return GetString(STR_WARPZONE_MODS_SHOW, c == nullptr ? GetString(STR_WARPZONE_MODS_CAT_ALL) : GetString(c->name));
		}
		return this->Window::GetWidgetString(widget, stringid);
	}

	int RowHeight() const { return GetCharacterHeight(FS_NORMAL) + ScaleGUITrad(6); }

	void UpdateWidgetSize(WidgetID widget, Dimension &size, const Dimension &, Dimension &, Dimension &) override
	{
		if (widget == WID_WZM_LIST) size.height = std::max<uint>(size.height, 12 * this->RowHeight());
		if (widget == WID_WZM_STATUS) size.height = std::max<uint>(size.height, 2 * GetCharacterHeight(FS_NORMAL));
		if (widget == WID_WZM_DETAIL) size.height = std::max<uint>(size.height, 3 * GetCharacterHeight(FS_NORMAL));
	}

	void DrawWidget(const Rect &r, WidgetID widget) const override
	{
		json catalog;
		std::string status;
		bool busy;
		{
			std::lock_guard<std::mutex> lock(_mutex);
			catalog = _catalog;
			status = _status;
			busy = _busy;
		}
		std::set<std::string> active = ActiveNames();
		switch (widget) {
			case WID_WZM_STATUS: {
				std::string line = GetString(STR_WARPZONE_MODS_ACTIVE, active.size());
				if (busy) line += " · " + GetString(STR_WARPZONE_MODS_WORKING);
				if (!status.empty()) line += " · " + status;
				int y = DrawStringMultiLine(r.left, r.right, r.top, r.bottom, GetString(STR_WARPZONE_MODS_CODE_WARNING), TC_ORANGE);
				DrawString(r.left, r.right, std::max(y, r.top + GetCharacterHeight(FS_NORMAL)), line, TC_WHITE);
				return;
			}
			case WID_WZM_DETAIL: {
				for (const json &m : catalog) {
					if (m.value("name", "") != this->selected) continue;
					std::string text = m.value("title", "") + " " + m.value("latest", "") + " · " + m.value("author", "") + " · " + m.value("description", "");
					DrawStringMultiLine(r.left, r.right, r.top, r.bottom, text, TC_WHITE);
					return;
				}
				DrawString(r.left, r.right, r.top, GetString(STR_WARPZONE_MODS_HINT), TC_GREY);
				return;
			}
			case WID_WZM_LIST:
				break;
			default:
				return;
		}
		this->hits.clear();
		int h = this->RowHeight();
		int y = r.top;
		this->visible_rows = std::max(1, (r.bottom - r.top) / h);
		if (catalog.empty()) {
			DrawString(r.left, r.right, y + ScaleGUITrad(3), GetString(busy ? STR_WARPZONE_MODS_WORKING : STR_WARPZONE_MODS_NONE), TC_GREY);
			return;
		}
		int i = 0;
		for (const json &m : catalog) {
			if (i++ < this->scroll) continue;
			if (y + h > r.bottom) break;
			std::string name = m.value("name", "");
			bool on = active.contains(name);
			const ModCategory *cat = FindCategory(m.value("category", ""));
			std::string text = m.value("title", name) + " (" + (cat != nullptr ? GetString(cat->name) : m.value("category", "")) + ", " + m.value("latest", "") + ")";
			std::string label = GetString(on ? STR_WARPZONE_MODS_REMOVE : STR_WARPZONE_MODS_ADD);
			int bw = GetStringBoundingBox(label).width + ScaleGUITrad(12);
			Rect br{r.right - bw, y + 1, r.right, y + h - 2};
			DrawFrameRect(br, on ? COLOUR_GREY : COLOUR_GREEN, {});
			DrawString(br.left, br.right, y + ScaleGUITrad(3), label, TC_BLACK, SA_HOR_CENTER);
			this->hits.emplace_back(br, [name, on]() { Change(name, !on); });
			Rect tr{r.left, y, br.left - ScaleGUITrad(4), y + h - 1};
			if (name == this->selected) GfxFillRect(tr.left, tr.top, tr.right, tr.bottom, PC_DARK_GREY);
			DrawString(tr.left + ScaleGUITrad(2), tr.right, y + ScaleGUITrad(3), (on ? "✓ " : "") + text, on ? TC_GOLD : TC_WHITE);
			this->hits.emplace_back(tr, [this, name]() { this->selected = name; this->SetDirty(); });
			y += h;
		}
	}

	void OnClick(Point pt, WidgetID widget, int) override
	{
		switch (widget) {
			case WID_WZM_CATEGORY: {
				DropDownList list;
				list.push_back(MakeDropDownListStringItem(STR_WARPZONE_MODS_CAT_ALL, 0));
				int sel = 0, i = 1;
				for (const ModCategory &c : _categories) {
					if (this->category == c.id) sel = i;
					list.push_back(MakeDropDownListStringItem(c.name, i++));
				}
				ShowDropDownList(this, std::move(list), sel, WID_WZM_CATEGORY);
				return;
			}
			case WID_WZM_SEARCH:
				ShowQueryString(this->query, STR_WARPZONE_MODS_SEARCH, 49, this, CS_ALPHANUMERAL, QueryStringFlag::EnableDefault);
				return;
			case WID_WZM_REFRESH:
				WarpzoneModsMirror();
				FetchCatalog(this->category, this->query);
				return;
			case WID_WZM_OPENTTD:
				ShowNetworkContentListWindow();
				return;
			case WID_WZM_LIST:
				for (auto &[rect, f] : this->hits) {
					if (pt.x >= rect.left && pt.x <= rect.right && pt.y >= rect.top && pt.y <= rect.bottom) {
						auto act = f;
						act();
						this->SetDirty();
						return;
					}
				}
				return;
		}
	}

	void OnMouseWheel(int wheel, WidgetID) override
	{
		int n;
		{
			std::lock_guard<std::mutex> lock(_mutex);
			n = static_cast<int>(_catalog.size());
		}
		this->scroll = Clamp(this->scroll + wheel * 3, 0, std::max(0, n - this->visible_rows));
		this->SetDirty();
	}

	void OnDropdownSelect(WidgetID widget, int index, int) override
	{
		if (widget != WID_WZM_CATEGORY) return;
		this->category = index == 0 ? std::string{} : std::string(_categories[index - 1].id);
		this->scroll = 0;
		FetchCatalog(this->category, this->query);
		this->SetDirty();
	}

	void OnQueryTextFinished(std::optional<std::string> str) override
	{
		if (!str.has_value()) return;
		this->query = *str;
		this->scroll = 0;
		FetchCatalog(this->category, this->query);
	}

	void OnRealtimeTick(uint delta_ms) override
	{
		bool apply = false;
		{
			std::lock_guard<std::mutex> lock(_mutex);
			std::swap(apply, _apply);
		}
		if (apply) {
			WarpzoneModsMirror();
			WarpzoneModsRescan();
		}
		this->acc += delta_ms;
		if (apply || this->acc >= 250) {
			this->acc = 0;
			this->SetDirty();
		}
	}
};

void ShowWarpzoneMods()
{
	CloseWindowById(WC_WARPZONE_MODS, 0);
	new WarpzoneModsWindow();
}

#endif /* WITH_WARPZONE_KIT */

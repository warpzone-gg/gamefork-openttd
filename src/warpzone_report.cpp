/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/**
 * @file warpzone_report.cpp Warpzone build: report crashes to the Warpzone server's feedback queue.
 *
 * Only active with the Warpzone kit (libwarpzone). Sends the crash reason, the
 * stack trace, the game version and the OS name through wz_report_problem; no
 * settings, paths, names or save data. Waits at most three seconds.
 */

#include "stdafx.h"
#include "warpzone_report.h"
#include "rev.h"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>

#ifdef WITH_WARPZONE_KIT
#	include <warpzone.h>
#endif

#include "safeguards.h"

#ifdef WITH_WARPZONE_KIT

namespace {

std::string OsName()
{
#if defined(_WIN32)
	return "windows";
#elif defined(__APPLE__)
	return "macos";
#elif defined(__ANDROID__)
	return "android";
#else
	return "linux";
#endif
}

} // namespace

void WarpzoneReportCrash(const nlohmann::json &survey)
{
	std::string reason = "unknown";
	if (survey.contains("crash")) {
		const auto &crash = survey["crash"];
		if (crash.contains("reason") && crash["reason"].is_string()) reason = crash["reason"].get<std::string>();
		else if (crash.contains("message") && crash["message"].is_string()) reason = crash["message"].get<std::string>();
		else if (crash.contains("signal")) reason = "signal " + crash["signal"].dump();
		else if (crash.contains("id")) reason = "exception " + crash["id"].dump();
	}

	nlohmann::json detail;
	if (survey.contains("crash")) detail["crash"] = survey["crash"];
	if (survey.contains("stacktrace")) detail["stacktrace"] = survey["stacktrace"];
	detail["openttd"] = std::string(_openttd_revision);
	detail["os"] = OsName();
	std::string detail_text = detail.dump(1);
	if (detail_text.size() > 12000) detail_text.resize(12000);
	std::string title = "Transport Tycoon Deluxe (OpenTTD) crashed: " + reason.substr(0, 120);

#ifdef __ANDROID__
	/* The activity sends it on the next start (BuildInfo.SERVER + /api/v1/feedback). */
	if (const char *home = std::getenv("HOME"); home != nullptr) {
		nlohmann::json report;
		report["game"] = "transport-tycoon-deluxe";
		report["kind"] = "crash";
		report["title"] = title;
		report["detail"] = detail_text;
		report["version"] = WARPZONE_VERSION;
		report["client"] = "android";
		std::ofstream f(std::string(home) + "/warpzone-crash.json");
		f << report.dump();
	}
#else
	/* In a thread, so a server that does not answer cannot hold the crash handler for long. */
	struct State {
		std::mutex mutex;
		std::condition_variable cv;
		bool done = false;
	};
	auto state = std::make_shared<State>();
	std::thread([state, title, detail_text]() {
		wz_report_problem(nullptr, "transport-tycoon-deluxe", WARPZONE_VERSION, "crash", title.c_str(), detail_text.c_str());
		std::lock_guard<std::mutex> lock(state->mutex);
		state->done = true;
		state->cv.notify_all();
	}).detach();
	std::unique_lock<std::mutex> lock(state->mutex);
	state->cv.wait_for(lock, std::chrono::seconds(3), [&state]() { return state->done; });
#endif
}

#else

void WarpzoneReportCrash(const nlohmann::json &) {}

#endif /* WITH_WARPZONE_KIT */

/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/** @file warpzone_bots.h Warpzone build: the bundled AI pool, rated bot strengths and headless bot matches. */

#ifndef WARPZONE_BOTS_H
#define WARPZONE_BOTS_H

#include "company_type.h"

/** One bot of the pool: a bundled AI with its settings, rated in bot-vs-bot matches. */
struct WarpzoneBot {
	std::string id; ///< "simple-busy".
	std::string ai; ///< The AI's name in its info.nut ("SimpleAI").
	std::vector<std::pair<std::string, int>> settings; ///< AI settings that make this bot.
	double rating = 1000; ///< Elo rating from scripts/warpzone/bot-ladder.py.
	int matches = 0;
};

/** The pool (ai/warpzone-bots.json), weakest first. Empty without the file. */
const std::vector<WarpzoneBot> &WarpzoneBotPool();
/** Names of the strength levels, in the player's language (Beginner, Easy, ...). */
std::vector<std::string> WarpzoneBotLevelNames();
/** The bot playing at \a level (nullptr: no pool, OpenTTD's random AI). */
const WarpzoneBot *WarpzoneBotForLevel(int level);

/** The level all AI companies play at unless they have their own. */
extern int _warpzone_bot_level;
/** A company's own level (-1: like all). */
int WarpzoneBotOwnLevel(CompanyID c);
/** The level a company plays at now. */
int WarpzoneBotLevelOf(CompanyID c);
/** Let an AI company play at \a level from now on (-1: like all); restarts its script. */
void WarpzoneBotSetLevel(CompanyID c, int level);
/** Every AI company that plays "like all" gets \a level. */
void WarpzoneBotSetLevelAll(int level);
/** Start a new AI company at \a level (-1: like all). */
bool WarpzoneBotNewCompany(int level);
/** Configure the AI slots of the next new game for the level of all AI. */
void WarpzoneBotsConfigureNewgame();
/** First start: a few AI opponents so offline games are not empty. */
void WarpzoneBotsDefaults(bool first_run);
/** OpenTTD knows the installed AIs now (after the first scan). */
void WarpzoneBotsAIsScanned();
/** A game started or was loaded: forget the levels of companies that are gone. */
void WarpzoneBotsGameStarted();

/* Headless bot-vs-bot matches (WARPZONE_BOT_MATCH, scripts/warpzone/bot-ladder.py). */
bool WarpzoneBotMatchActive();
void WarpzoneBotMatchStart();
void WarpzoneBotMatchReport();

#endif /* WARPZONE_BOTS_H */

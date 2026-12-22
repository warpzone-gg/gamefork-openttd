/*
 * This file is part of OpenTTD.
 * OpenTTD is free software; you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, version 2.
 * OpenTTD is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.
 * See the GNU General Public License for more details. You should have received a copy of the GNU General Public License along with OpenTTD. If not, see <http://www.gnu.org/licenses/>.
 */

/** @file warpzone_replay.h Warpzone build: replays and spectating from the deterministic command log. */

#ifndef WARPZONE_REPLAY_H
#define WARPZONE_REPLAY_H

#include "command_type.h"
#include "company_type.h"
#include "strings_type.h"

/** Commands are recorded (a .wzreplay is being written). */
extern bool _warpzone_replay_recording;
/** A replay or a spectated game runs: AIs and game scripts do not, their commands come from the log. */
extern bool _warpzone_replay_playing;
/** Where in the tick commands run: 0 outside the state loop, 1 AI, 2 game script, 3 the rest of the state loop. */
extern uint8_t _warpzone_replay_phase;
/** The replay is of a network game: every command is in its log, also the state loop's own. */
extern bool _warpzone_replay_networked;

void WarpzoneReplayRecord(Commands cmd, StringID err, CompanyID company, const CommandDataBuffer &data);
/** Playback: a command that is neither from the log nor from the simulation itself is ignored. */
inline bool WarpzoneReplayBlocks(bool network_command)
{
	return _warpzone_replay_playing && !network_command && (_warpzone_replay_phase != 3 || _warpzone_replay_networked);
}

#ifdef WITH_WARPZONE_KIT
void WarpzoneReplayGameStarted();
void WarpzoneReplayStop();
void WarpzoneReplayTickDone();
bool WarpzoneReplayGameLoop();
void WarpzoneReplayInject(uint8_t phase);
void WarpzoneReplayParseLaunch(int argc, const char *const *argv);
bool WarpzoneReplayLaunchPending();
void WarpzoneReplayStartLaunch();
void ShowWarpzoneReplays();
bool WarpzoneReplaysEnabled();
void WarpzoneReplaysSetEnabled(bool on);
/** Restart the recording so a spectator feed can read it from a keyframe (stream mode). */
struct wz_replay_writer *WarpzoneReplayStreamWriter();

/* Spectating through Warpzone (warpzone_social.cpp feeds the stream). */
void WarpzoneSpectateBegin();
void WarpzoneSpectateData(const uint8_t *data, size_t len);
void WarpzoneSpectateEnd();
bool WarpzoneSpectating();
#else
inline void WarpzoneReplayGameStarted() {}
inline void WarpzoneReplayStop() {}
inline void WarpzoneReplayTickDone() {}
inline bool WarpzoneReplayGameLoop() { return false; }
inline void WarpzoneReplayInject(uint8_t) {}
#endif

#endif /* WARPZONE_REPLAY_H */

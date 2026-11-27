/*
**	Command & Conquer Generals Zero Hour(tm)
**	Copyright 2025 Electronic Arts Inc.
**
**	This program is free software: you can redistribute it and/or modify
**	it under the terms of the GNU General Public License as published by
**	the Free Software Foundation, either version 3 of the License, or
**	(at your option) any later version.
**
**	This program is distributed in the hope that it will be useful,
**	but WITHOUT ANY WARRANTY; without even the implied warranty of
**	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
**	GNU General Public License for more details.
**
**	You should have received a copy of the GNU General Public License
**	along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/


// Perf replay: recreate a recorded match as a live LAN match.
//
// One client runs per human slot of the replay. Each client is told which slot it plays
// (-perfSlot), is given the address of every human slot (-perfPeers), builds the same game info
// from the replay's own game options (same seed, same slots) and starts the match directly, with
// no lobby. The client sends its player's recorded orders into the network command stream so they
// execute on the frame they were recorded on; the simulation, and its CRCs, come out as in the
// recording. See docs/perf-replay.md.

#pragma once

#include "Common/Recorder.h"

class ConnectionManager;

namespace PerfReplay
{
	// Command line (stored here, not in GlobalData, like -resultLog in ReplaySimulation).
	void setReplayFile(const AsciiString &file);     ///< -perfReplay
	void setSlotArg(const AsciiString &slot);        ///< -perfSlot
	void setPeersArg(const AsciiString &peers);      ///< -perfPeers
	void setResultPath(const AsciiString &path);     ///< -perfResult

	Bool isRequested();   ///< -perfReplay was given: the shell must never be shown
	Bool isActive();      ///< TRUE from a successful start() until the process quits

	/// Validates, preloads the replay, builds the LAN game and starts the match. Called once from
	/// Shell::showShell. A refusal prints "[PERF] REFUSED ...", writes the result line and exits the process with code 2.
	void start();

	const RecorderClass::ReplayHeader &getReplayHeader();  ///< the perf replay's header, kept from the preload

	/// Network::processCommand, before frame `frame` is ticked: sends this client's recorded orders of that frame.
	void sendCommandsForFrame(Int frame, ConnectionManager *conMgr);

	/// GameLogic, where the local CRC of a network game is generated.
	void noteLocalCRC(UnsignedInt crc);

	/// GameLogic::update, once per logic frame.
	void onLogicFrame(UnsignedInt frame);

	/// GameLogic::clearGameData: the match is over, for whatever reason.
	void noteGameEnded();

	Int getExitCode();    ///< 0 for OK or no perf run, 1 for any other verdict, 2 for REFUSED
}

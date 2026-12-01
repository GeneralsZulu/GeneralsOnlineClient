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

// Resume-from-replay: the arming and validation

// Perf replay: see PerfReplay.h and docs/perf-replay.md.

#include "PreRTS.h"	// This must go first in EVERY cpp file in the GameEngine

#include "GameNetwork/PerfReplay.h"

#include "Common/GameEngine.h"
#include "Common/GlobalData.h"
#include "Common/MessageStream.h"
#include "Common/NameKeyGenerator.h"
#include "Common/Player.h"
#include "Common/PlayerList.h"
#include "Common/RandomValue.h"
#include "Common/ReleaseLog.h"
#include "Common/version.h"
#include "GameClient/MapUtil.h"
#include "GameClient/View.h"
#include "GameLogic/GameLogic.h"
#include "GameLogic/Object.h"
#include "GameNetwork/ConnectionManager.h"
#include "GameNetwork/GameInfo.h"
#include "GameNetwork/LANAPI.h"
#include "GameNetwork/LANAPICallbacks.h"
#include "GameNetwork/LANGameInfo.h"
#include "GameNetwork/NetworkInterface.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

// Every line goes to stdout and to the release log.
#define PERF_LOG(...) do { printf(__VA_ARGS__); printf("\n"); fflush(stdout); ReleaseLog(__VA_ARGS__); } while (0)

namespace
{
	// ---- command line -------------------------------------------------------------------------
	AsciiString s_replayFile;
	AsciiString s_slotArg;
	AsciiString s_peersArg;
	AsciiString s_resultPath;

	// ---- run state ----------------------------------------------------------------------------
	Bool s_active = FALSE;
	Bool s_started = FALSE;          ///< the first logic frame was seen
	Bool s_resultWritten = FALSE;
	Bool s_leavePending = FALSE;     ///< the last frame was reached; leave once its orders have executed
	UnsignedInt s_leaveAfterFrame = 0;
	Int s_exitCode = 0;

	Int s_slot = -1;                 ///< lobby slot this client plays
	RecorderClass::ReplayHeader s_header;
	Bool s_versionMatch = TRUE;
	UnsignedInt s_lastFrame = 0;     ///< last frame with a complete record in the replay
	UnsignedInt s_seed = 0;
	Int s_humans = 0;

	// Preloaded, then filtered down to this client's player.
	std::vector<RecorderClass::ReplayRecord> s_commands;  ///< network-range commands except MSG_LOGIC_CRC, in file order
	struct RecordedCRC
	{
		Int player;
		UnsignedInt crc;
	};
	std::vector<RecordedCRC> s_recordedCRCs;               ///< every MSG_LOGIC_CRC record, in file order
	std::vector<UnsignedInt> s_ownCRCs;                    ///< this player's recorded CRCs
	size_t s_nextCommand = 0;                              ///< first command of s_commands not yet sent

	// Camera: the multiplayer recording has no camera, so the view follows this player's own
	// recorded orders (their target spot or object), driven by logic frames so every run draws the same.
	struct CameraTarget
	{
		UnsignedInt frame;
		Coord3D pos;
		ObjectID obj;  ///< INVALID_ID: use pos
	};
	std::vector<CameraTarget> s_cameraTargets;
	size_t s_nextCameraTarget = 0;
	CameraTarget s_pendingCamera;
	Bool s_hasPendingCamera = FALSE;
	UnsignedInt s_lastCameraFrame = 0;
	const UnsignedInt CAMERA_MIN_FRAMES = 60;              ///< at most one camera move per 60 logic frames

	Bool s_resolved = FALSE;
	Int s_playerIndex = -1;

	// Counters.
	UnsignedInt s_commandsOwn = 0;
	UnsignedInt s_commandsSent = 0;
	UnsignedInt s_commandsLate = 0;
	UnsignedInt s_localCRCs = 0;     ///< local CRCs generated so far (k of the next one)
	UnsignedInt s_crcChecked = 0;
	Int s_crcDivergedAt = -1;
	Bool s_liveDesync = FALSE;
	UnsignedInt s_startMs = 0;

	// ---- helpers ------------------------------------------------------------------------------
	AsciiString toAscii(const UnicodeString &s)
	{
		AsciiString a;
		a.translate(s);
		return a;
	}

	// Minimal JSON string escaper, as ReplaySimulation's: sufficient for a file name.
	AsciiString escapeJson(const AsciiString &in)
	{
		AsciiString out;
		const char *s = in.str();
		for (; *s; ++s)
		{
			char c = *s;
			switch (c)
			{
				case '\\': out.concat("\\\\"); break;
				case '\"': out.concat("\\\""); break;
				case '\n': out.concat("\\n"); break;
				case '\r': out.concat("\\r"); break;
				case '\t': out.concat("\\t"); break;
				default:
				{
					char buf[2] = { c, 0 };
					out.concat(buf);
					break;
				}
			}
		}
		return out;
	}

	// Parses a plain decimal number of at most maxDigits digits and nothing else.
	Bool parseNumber(const char *s, size_t len, Int maxValue, Int &out)
	{
		if (len == 0 || len > 9)
			return FALSE;
		Int v = 0;
		size_t i;
		for (i = 0; i < len; ++i)
		{
			if (s[i] < '0' || s[i] > '9')
				return FALSE;
			v = v * 10 + (s[i] - '0');
		}
		if (v > maxValue)
			return FALSE;
		out = v;
		return TRUE;
	}

	// Dotted IPv4 (a.b.c.d) to the host order value the slots use (first octet in the high byte).
	Bool parseIPv4(const char *s, size_t len, UnsignedInt &out)
	{
		UnsignedInt ip = 0;
		size_t pos = 0;
		Int octets = 0;
		while (octets < 4)
		{
			size_t start = pos;
			while (pos < len && s[pos] != '.')
				++pos;
			Int v = 0;
			if (!parseNumber(s + start, pos - start, 255, v))
				return FALSE;
			ip = (ip << 8) | (UnsignedInt)v;
			++octets;
			if (octets < 4)
			{
				if (pos >= len)
					return FALSE;
				++pos; // the dot
			}
		}
		if (pos != len)
			return FALSE;
		out = ip;
		return TRUE;
	}

	struct Peer
	{
		Bool given;
		UnsignedInt ip;
		UnsignedShort port;
	};
	Peer s_peers[MAX_SLOTS];

	const char *verdictFor(Bool reachedLastFrame)
	{
		if (s_liveDesync)
			return "DESYNC";
		if (s_crcDivergedAt >= 0)
			return "DIVERGED";
		return reachedLastFrame ? "OK" : "INCOMPLETE";
	}

	void appendResultLine(const char *verdict, UnsignedInt framesPlayed, UnsignedInt framesExpected, UnsignedInt wallMs, double logicFps)
	{
		if (s_resultPath.isEmpty())
			return;
		FILE *fp = fopen(s_resultPath.str(), "a");
		if (fp == nullptr)
		{
			PERF_LOG("[PERF] ERROR could not open %s for append", s_resultPath.str());
			return;
		}
		fprintf(fp,
			"{\"file\":\"%s\",\"slot\":%d,\"verdict\":\"%s\",\"framesPlayed\":%u,\"framesExpected\":%u,\"wallMs\":%u,\"logicFps\":%.2f,"
			"\"commandsSent\":%u,\"commandsLate\":%u,\"crcChecked\":%u,\"crcDivergedAt\":%d,\"liveDesync\":%s,\"versionMatch\":%s}\n",
			escapeJson(s_replayFile).str(), (int)s_slot, verdict, framesPlayed, framesExpected, wallMs, logicFps,
			s_commandsSent, s_commandsLate, s_crcChecked, (int)s_crcDivergedAt,
			s_liveDesync ? "true" : "false", s_versionMatch ? "true" : "false");
		fclose(fp);
	}

	void writeResult(const char *verdict, UnsignedInt framesPlayed)
	{
		if (s_resultWritten)
			return;
		s_resultWritten = TRUE;

		UnsignedInt wallMs = s_started ? (UnsignedInt)(timeGetTime() - s_startMs) : 0;
		double logicFps = wallMs > 0 ? ((double)framesPlayed * 1000.0 / (double)wallMs) : 0.0;
		s_exitCode = (strcmp(verdict, "OK") == 0) ? 0 : 1;

		PERF_LOG("[PERF RESULT] verdict=%s slot=%d frames=%u/%u wallMs=%u logicFps=%.2f commandsSent=%u commandsLate=%u crcChecked=%u crcDivergedAt=%d liveDesync=%s versionMatch=%s",
			verdict, (int)s_slot, framesPlayed, s_lastFrame, wallMs, logicFps,
			s_commandsSent, s_commandsLate, s_crcChecked, (int)s_crcDivergedAt,
			s_liveDesync ? "true" : "false", s_versionMatch ? "true" : "false");
		appendResultLine(verdict, framesPlayed, s_lastFrame, wallMs, logicFps);
	}

	// Never returns: the process must not reach the main menu in perf mode.
	void refuse(const AsciiString &reason)
	{
		PERF_LOG("[PERF] REFUSED %s", reason.str());
		s_exitCode = 2;
		if (s_resultPath.isNotEmpty())
		{
			s_resultWritten = TRUE;
			appendResultLine("REFUSED", 0, s_lastFrame, 0, 0.0);
		}
		exit(2);
	}

	AsciiString describeHumans(const GameInfo &info)
	{
		AsciiString list = "human slots in this replay: ";
		Bool any = FALSE;
		Int i;
		for (i = 0; i < MAX_SLOTS; ++i)
		{
			const GameSlot *slot = info.getConstSlot(i);
			if (slot == nullptr || !slot->isHuman())
				continue;
			AsciiString entry;
			entry.format("%s%d (%s)", any ? ", " : "", i, toAscii(slot->getName()).str());
			list.concat(entry);
			any = TRUE;
		}
		if (!any)
			list.concat("none");
		return list;
	}

	// Splits -perfPeers into s_peers. Returns an empty string, or the reason it could not be parsed.
	AsciiString parsePeers(const AsciiString &arg)
	{
		Int i;
		for (i = 0; i < MAX_SLOTS; ++i)
		{
			s_peers[i].given = FALSE;
			s_peers[i].ip = 0;
			s_peers[i].port = 0;
		}
		if (arg.isEmpty())
			return "-perfPeers is missing";

		const char *p = arg.str();
		while (TRUE)
		{
			const char *end = strchr(p, ',');
			size_t len = end ? (size_t)(end - p) : strlen(p);
			AsciiString entry;
			{
				char buf[128];
				size_t n = len < sizeof(buf) - 1 ? len : sizeof(buf) - 1;
				memcpy(buf, p, n);
				buf[n] = 0;
				entry = buf;
			}

			const char *eq = strchr(entry.str(), '=');
			const char *colon = eq ? strchr(eq, ':') : nullptr;
			Int slot = 0, port = 0;
			UnsignedInt ip = 0;
			if (eq == nullptr || colon == nullptr
				|| !parseNumber(entry.str(), (size_t)(eq - entry.str()), MAX_SLOTS - 1, slot)
				|| !parseIPv4(eq + 1, (size_t)(colon - (eq + 1)), ip)
				|| !parseNumber(colon + 1, strlen(colon + 1), 65535, port) || port == 0)
			{
				AsciiString why;
				why.format("-perfPeers entry \"%s\" is not slot=ip:port (slot 0 to %d, dotted IPv4, UDP port)", entry.str(), MAX_SLOTS - 1);
				return why;
			}
			if (s_peers[slot].given)
			{
				AsciiString why;
				why.format("-perfPeers names slot %d twice", slot);
				return why;
			}
			s_peers[slot].given = TRUE;
			s_peers[slot].ip = ip;
			s_peers[slot].port = (UnsignedShort)port;

			if (end == nullptr)
				break;
			p = end + 1;
		}
		return AsciiString::TheEmptyString;
	}

	// Frees every message still held.
	void freeCommands()
	{
		size_t i;
		for (i = 0; i < s_commands.size(); ++i)
		{
			if (s_commands[i].msg != nullptr)
				deleteInstance(s_commands[i].msg);
		}
		s_commands.clear();
		s_nextCommand = 0;
		std::vector<CameraTarget>().swap(s_cameraTargets);
		s_nextCameraTarget = 0;
		s_hasPendingCamera = FALSE;
	}

	// The first location argument of an order, else its first object.
	void addCameraTarget(const RecorderClass::ReplayRecord &rec)
	{
		CameraTarget t;
		t.frame = rec.frame;
		t.pos.zero();
		t.obj = INVALID_ID;
		const Int count = rec.msg->getArgumentCount();
		for (Int a = 0; a < count; ++a)
		{
			const GameMessageArgumentDataType type = rec.msg->getArgumentDataType(a);
			if (type == ARGUMENTDATATYPE_LOCATION)
			{
				t.pos = rec.msg->getArgument(a)->location;
				t.obj = INVALID_ID;
				s_cameraTargets.push_back(t);
				return;
			}
			if (type == ARGUMENTDATATYPE_OBJECTID && t.obj == INVALID_ID)
				t.obj = rec.msg->getArgument(a)->objectID;
		}
		if (t.obj != INVALID_ID)
			s_cameraTargets.push_back(t);
	}

	// Look at the newest own order up to this frame, at most once per CAMERA_MIN_FRAMES.
	void followCamera(UnsignedInt frame)
	{
		while (s_nextCameraTarget < s_cameraTargets.size() && s_cameraTargets[s_nextCameraTarget].frame <= frame)
		{
			s_pendingCamera = s_cameraTargets[s_nextCameraTarget++];
			s_hasPendingCamera = TRUE;
		}
		if (!s_hasPendingCamera || TheTacticalView == nullptr || frame < s_lastCameraFrame + CAMERA_MIN_FRAMES)
			return;
		s_hasPendingCamera = FALSE;
		Coord3D pos = s_pendingCamera.pos;
		if (s_pendingCamera.obj != INVALID_ID)
		{
			const Object *obj = TheGameLogic->findObjectByID(s_pendingCamera.obj);
			if (obj == nullptr)
				return; // gone by now: wait for the next order
			pos = *obj->getPosition();
		}
		TheTacticalView->lookAt(&pos);
		s_lastCameraFrame = frame;
	}

	// The player index to filter on is only known once the game has loaded. Keeps this client's
	// commands and CRCs and frees everything else.
	Bool ensureResolved()
	{
		if (s_resolved)
			return TRUE;
		if (ThePlayerList == nullptr || TheNameKeyGenerator == nullptr || TheGameLogic == nullptr || !TheGameLogic->isInGame())
			return FALSE;

		// The mapping NetGameCommandMsg::constructGameMessage uses for "player<slot>"; it is also
		// the player getLocalPlayer() returns once the game has loaded.
		AsciiString name;
		name.format("player%d", s_slot);
		Player *player = ThePlayerList->findPlayerWithNameKey(TheNameKeyGenerator->nameToKey(name));
		if (player == nullptr)
			player = ThePlayerList->getLocalPlayer();
		if (player == nullptr)
			return FALSE;
		s_playerIndex = player->getPlayerIndex();

		std::vector<RecorderClass::ReplayRecord> own;
		size_t i;
		for (i = 0; i < s_commands.size(); ++i)
		{
			if (s_commands[i].msg->getPlayerIndex() == s_playerIndex)
				own.push_back(s_commands[i]);
			else
				deleteInstance(s_commands[i].msg);
		}
		s_commands.swap(own);
		s_nextCommand = 0;
		s_commandsOwn = (UnsignedInt)s_commands.size();
		for (i = 0; i < s_commands.size(); ++i)
			addCameraTarget(s_commands[i]);

		for (i = 0; i < s_recordedCRCs.size(); ++i)
		{
			if (s_recordedCRCs[i].player == s_playerIndex)
				s_ownCRCs.push_back(s_recordedCRCs[i].crc);
		}
		std::vector<RecordedCRC>().swap(s_recordedCRCs);

		s_resolved = TRUE;
		PERF_LOG("[PERF] resolved player index %d for slot %d: %u commands, %u recorded CRCs, %u camera targets", (int)s_playerIndex, (int)s_slot,
			s_commandsOwn, (unsigned)s_ownCRCs.size(), (unsigned)s_cameraTargets.size());
		return TRUE;
	}

	// Leaves the match the way the in-game Quit button does (GameLogic::quit with the menu closed),
	// so peers see a clean leave and not a timeout.
	void leaveMatch()
	{
		if (TheGameLogic == nullptr || !TheGameLogic->isInGame())
			return;
		if (TheRecorder != nullptr && TheRecorder->getMode() == RECORDERMODETYPE_RECORD)
			TheRecorder->stopRecording();
		TheGameLogic->setGamePaused(FALSE);
		TheGameLogic->exitGame();
	}
}

void PerfReplay::setReplayFile(const AsciiString &file) { s_replayFile = file; }
void PerfReplay::setSlotArg(const AsciiString &slot) { s_slotArg = slot; }
void PerfReplay::setPeersArg(const AsciiString &peers) { s_peersArg = peers; }
void PerfReplay::setResultPath(const AsciiString &path) { s_resultPath = path; }

Bool PerfReplay::isRequested() { return s_replayFile.isNotEmpty(); }
Bool PerfReplay::isActive() { return s_active; }
Int PerfReplay::getExitCode() { return s_exitCode; }
const RecorderClass::ReplayHeader &PerfReplay::getReplayHeader() { return s_header; }

void PerfReplay::start()
{
	// ---- the command line ---------------------------------------------------------------------
	if (TheGlobalData->m_headless)
		refuse("-headless is not supported together with -perfReplay");

	Int slotArg = -1;
	Bool slotGiven = s_slotArg.isNotEmpty();
	Bool slotParsed = slotGiven && parseNumber(s_slotArg.str(), strlen(s_slotArg.str()), MAX_SLOTS - 1, slotArg);
	if (slotParsed)
		s_slot = slotArg;

	// ---- the replay ---------------------------------------------------------------------------
	std::vector<RecorderClass::ReplayRecord> records;
	if (TheRecorder == nullptr || !TheRecorder->preloadReplayRecords(s_replayFile, s_header, records, s_lastFrame))
	{
		AsciiString why;
		why.format("the replay %s cannot be read", s_replayFile.str());
		refuse(why);
	}

	// Keep what the perf run needs, free the rest. Records are in file order.
	size_t r;
	for (r = 0; r < records.size(); ++r)
	{
		GameMessage *msg = records[r].msg;
		const GameMessage::Type type = msg->getType();
		if (type == GameMessage::MSG_LOGIC_CRC)
		{
			if (msg->getArgumentCount() >= 1)
			{
				RecordedCRC rc;
				rc.player = msg->getPlayerIndex();
				rc.crc = (UnsignedInt)msg->getArgument(0)->integer;
				s_recordedCRCs.push_back(rc);
			}
			deleteInstance(msg);
		}
		else if (type > GameMessage::MSG_BEGIN_NETWORK_MESSAGES && type < GameMessage::MSG_END_NETWORK_MESSAGES)
		{
			s_commands.push_back(records[r]);
		}
		else
		{
			deleteInstance(msg);
		}
	}
	records.clear();

	ReplayGameInfo info;
	if (!ParseAsciiStringToGameInfo(&info, s_header.gameOptions))
	{
		freeCommands();
		refuse("the game options of the replay do not parse");
	}
	s_seed = (UnsignedInt)info.getSeed();

	if (TheMapCache != nullptr)
		TheMapCache->updateCache();
	if (TheMapCache == nullptr || TheMapCache->findMap(info.getMap()) == nullptr)
	{
		AsciiString why;
		why.format("the map of the replay is not installed (%s)", info.getMap().str());
		freeCommands();
		refuse(why);
	}

	// ---- the slots ----------------------------------------------------------------------------
	Int i;
	s_humans = 0;
	for (i = 0; i < MAX_SLOTS; ++i)
	{
		const GameSlot *slot = info.getConstSlot(i);
		if (slot != nullptr && slot->isHuman())
			++s_humans;
	}
	const AsciiString humans = describeHumans(info);
	if (s_humans < 2)
	{
		AsciiString why;
		why.format("the replay has %d human slot(s), a perf run needs at least 2; %s", (int)s_humans, humans.str());
		freeCommands();
		refuse(why);
	}

	if (!slotGiven)
	{
		AsciiString why;
		why.format("-perfSlot is missing; %s", humans.str());
		freeCommands();
		refuse(why);
	}
	if (!slotParsed)
	{
		AsciiString why;
		why.format("-perfSlot \"%s\" is not a slot number (0 to %d); %s", s_slotArg.str(), MAX_SLOTS - 1, humans.str());
		freeCommands();
		refuse(why);
	}
	{
		const GameSlot *own = info.getConstSlot(s_slot);
		if (own == nullptr || !own->isHuman())
		{
			AsciiString why;
			why.format("-perfSlot %d is not a human slot; %s", (int)s_slot, humans.str());
			freeCommands();
			refuse(why);
		}
	}

	AsciiString peersWhy = parsePeers(s_peersArg);
	if (peersWhy.isNotEmpty())
	{
		AsciiString why;
		why.format("%s; %s", peersWhy.str(), humans.str());
		freeCommands();
		refuse(why);
	}
	for (i = 0; i < MAX_SLOTS; ++i)
	{
		const GameSlot *slot = info.getConstSlot(i);
		const Bool human = slot != nullptr && slot->isHuman();
		if (s_peers[i].given && !human)
		{
			AsciiString why;
			why.format("-perfPeers names slot %d, which is not a human slot; %s", (int)i, humans.str());
			freeCommands();
			refuse(why);
		}
		if (!s_peers[i].given && human)
		{
			AsciiString why;
			why.format("-perfPeers lacks human slot %d; %s", (int)i, humans.str());
			freeCommands();
			refuse(why);
		}
	}
	Int j;
	for (i = 0; i < MAX_SLOTS; ++i)
	{
		if (!s_peers[i].given)
			continue;
		for (j = i + 1; j < MAX_SLOTS; ++j)
		{
			if (s_peers[j].given && s_peers[j].ip == s_peers[i].ip)
			{
				AsciiString why;
				why.format("-perfPeers gives slots %d and %d the same IP; every client needs its own IP (127.0.0.1, 127.0.0.2, ...); %s",
					(int)i, (int)j, humans.str());
				freeCommands();
				refuse(why);
			}
		}
	}

	// A replay from another build is the point of a perf tool, so this only warns.
	s_versionMatch = RecorderClass::replayMatchesGameVersion(s_header);
	if (!s_versionMatch)
		PERF_LOG("[PERF] WARNING replay is from another build (%s)", toAscii(s_header.versionString).str());

	// ---- the game -----------------------------------------------------------------------------
	const UnsignedInt localIP = s_peers[s_slot].ip;
	const UnsignedShort localPort = s_peers[s_slot].port;

	// No LANAPI::init(): it binds the shared lobby port and broadcasts, which breaks several clients on one host.
	delete TheLAN;
	TheLAN = NEW LANAPI();

	LANGameInfo *game = NEW LANGameInfo();
	game->setLocalIP(localIP);
	game->enterGame();
	if (!ParseAsciiStringToGameInfo(game, s_header.gameOptions))
	{
		freeCommands();
		refuse("the game options of the replay do not parse");
	}
	// Every other option stays as recorded; the seed above all (never regenerated).
	for (i = 0; i < MAX_SLOTS; ++i)
	{
		GameSlot *slot = game->getSlot(i);
		slot->setMapAvailability(TRUE);
		if (slot->isHuman())
		{
			slot->setIP(s_peers[i].ip);
			slot->setPort(s_peers[i].port);
			slot->setAccept();
		}
	}
	TheLAN->adoptPerfReplayGame(game, localIP, info.getConstSlot(s_slot)->getName());

	// The essential steps of LANAPI::OnGameStart: no preference writes, map transfers, resume
	// handling, radarvan intel or observer host.
	delete TheNetwork;
	TheNetwork = nullptr;
	TheNetwork = NetworkInterface::createNetwork();
	TheNetwork->init();
	TheNetwork->setLocalAddress(localIP, localPort);
	TheNetwork->initTransport();
	TheNetwork->parseUserList(game);

	game->startGame(0);

	TheWritableGlobalData->m_pendingFile = game->getMap();
	// The intro sets this and MainMenuInit clears it; there is no main menu here, and W3DDisplay::draw
	// renders nothing while it is set.
	TheWritableGlobalData->m_breakTheMovie = FALSE;

	s_active = TRUE;

	GameMessage *msg = TheMessageStream->appendMessage(GameMessage::MSG_NEW_GAME);
	msg->appendIntegerArgument(GAME_LAN);

	InitRandom(game->getSeed());

	// The player index of this slot is only known once the game has loaded, so the count of this
	// client's own commands is logged then ("resolved player index"); here it is every player's.
	PERF_LOG("[PERF] start file=%s slot=%d humans=%d seed=%u lastFrame=%u commands=%u",
		s_replayFile.str(), (int)s_slot, (int)s_humans, (unsigned)s_seed, s_lastFrame, (unsigned)s_commands.size());
}

void PerfReplay::sendCommandsForFrame(Int frame, ConnectionManager *conMgr)
{
	if (!s_active || conMgr == nullptr || frame < 0)
		return;
	if (!ensureResolved())
		return;

	// Frame `frame` is still open until it is ticked: a command recorded on it lands in this
	// client's count for it, and every peer executes it on the frame it was recorded on.
	while (s_nextCommand < s_commands.size() && s_commands[s_nextCommand].frame <= (UnsignedInt)frame)
	{
		RecorderClass::ReplayRecord &rec = s_commands[s_nextCommand];
		if (rec.frame < (UnsignedInt)frame)
		{
			// The frame was already final before this hook could run; should not happen after the first tick.
			++s_commandsLate;
			PERF_LOG("[PERF] late command type=%d recorded=%u sent=%d", (int)rec.msg->getType(), rec.frame, (int)frame);
		}
		conMgr->sendLocalGameMessage(rec.msg, (UnsignedInt)frame);
		++s_commandsSent;
		deleteInstance(rec.msg);
		rec.msg = nullptr;
		++s_nextCommand;
	}
}

void PerfReplay::noteLocalCRC(UnsignedInt crc)
{
	if (!s_active)
		return;
	// The frame 0 CRC never goes out (the network is PREGAME until frame 1), so it is not in the recording.
	if (TheGameLogic == nullptr || TheGameLogic->getFrame() == 0)
		return;
	ensureResolved();

	const UnsignedInt k = s_localCRCs++;
	if (!s_resolved || k >= s_ownCRCs.size())
		return; // past the end of the recording is not an error: stop comparing

	++s_crcChecked;
	const UnsignedInt recorded = s_ownCRCs[k];
	if (s_crcDivergedAt < 0 && recorded != crc)
	{
		s_crcDivergedAt = (Int)k;
		PERF_LOG("[PERF] diverged from recording at crc #%u frame %u live=%08x recorded=%08x",
			k, TheGameLogic ? TheGameLogic->getFrame() : 0u, crc, recorded);
	}
}

void PerfReplay::onLogicFrame(UnsignedInt frame)
{
	if (!s_active || (s_resultWritten && !s_leavePending))
		return;

	if (!s_started)
	{
		s_started = TRUE;
		s_startMs = timeGetTime();
	}
	ensureResolved();

	if (TheNetwork != nullptr && TheNetwork->sawCRCMismatch())
		s_liveDesync = TRUE; // latched: the network clears its flag once everyone agrees again

	if (s_resolved)
		followCamera(frame);

	if (s_leavePending)
	{
		// The last frame's orders have executed and been recorded: leave as the Quit button does.
		if (frame > s_leaveAfterFrame)
		{
			s_leavePending = FALSE;
			leaveMatch();
		}
		return;
	}

	if (frame >= s_lastFrame)
	{
		writeResult(verdictFor(TRUE), frame);
		s_leavePending = TRUE;
		s_leaveAfterFrame = frame;
	}
}

void PerfReplay::noteGameEnded()
{
	if (!s_active)
		return;
	if (TheNetwork != nullptr && TheNetwork->sawCRCMismatch())
		s_liveDesync = TRUE;

	// Left before the last frame. The game's own end (the end-of-game timer after a victory) also lands
	// here: the recording's last frame is the recorder's leave, stamped run-ahead frames after it happened.
	// Every own order sent and every own recorded CRC compared means the whole recording was played.
	const Bool coveredRecording = s_resolved && s_commandsSent == s_commandsOwn && s_crcChecked == s_ownCRCs.size();
	writeResult(verdictFor(coveredRecording), TheGameLogic ? TheGameLogic->getFrame() : 0u);
	s_leavePending = FALSE;

	freeCommands();
	if (TheGameEngine != nullptr)
		TheGameEngine->setQuitting(TRUE);
}

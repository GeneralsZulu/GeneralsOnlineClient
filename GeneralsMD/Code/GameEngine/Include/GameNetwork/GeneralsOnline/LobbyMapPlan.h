#pragma once

// Lobby map plan ("Draw Plan"): freehand lines drawn on the map preview of the online game setup
// screen and shared with teammates through the Services lobby plan message (LOBBY_PLAN_FROM_CLIENT).
// The payload text starts with "~ZDP1 " as a format version.
// Client UI state only. Nothing here touches game logic, CRCs or replays.

#include <string>
#include <vector>
#include <deque>
#include <map>
#include <stdint.h>

struct LobbyMapPlanPoint
{
	short x; // 0..999, left to right across the drawn map
	short y; // 0..999, top to bottom across the drawn map
};

struct LobbyMapPlanStroke
{
	int id;
	std::vector<LobbyMapPlanPoint> pts;
	size_t sentCount; // local strokes only: points already queued for sending
	LobbyMapPlanStroke() : id(0), sentCount(0) {}
};

// A stroke that should be drawn right now.
struct LobbyMapPlanDrawStroke
{
	unsigned int color; // packed Color value
	const std::vector<LobbyMapPlanPoint>* pts;
};

// Result of parsing one wire message.
struct LobbyMapPlanParsed
{
	enum Verb { VERB_NONE, VERB_LINE, VERB_UNDO, VERB_CLEAR };
	Verb verb;
	unsigned int mapCRC;
	int strokeID;
	std::vector<LobbyMapPlanPoint> pts;
	LobbyMapPlanParsed() : verb(VERB_NONE), mapCRC(0), strokeID(0) {}
};

class LobbyMapPlan
{
public:
	static const int MAX_STROKES_PER_USER = 100;
	static const int MAX_POINTS_PER_USER = 4000;
	static const int MAX_POINTS_PER_MESSAGE = 75;
	static const int MAX_QUEUE = 160; // room for a full resend: 100 strokes plus 4000 points in 75 point chunks
	static const int MAX_MESSAGE_CHARS = 500; // Services drops plan payloads over 1024
	// Services allows 20 plan messages per 2 s per user, so 4 a second never hits it.
	static const unsigned int SEND_INTERVAL_MS = 250;

	LobbyMapPlan();

	// Clears every stroke, the stroke in progress and the outgoing queue.
	void Reset();

	// Pure parser (no state). Returns false for anything malformed.
	static bool ParseMessage(const std::string& utf8, LobbyMapPlanParsed& out);
	// Serializers. Output is always <= MAX_MESSAGE_CHARS characters.
	static std::string BuildLineMessage(unsigned int mapCRC, int strokeID, const LobbyMapPlanPoint* pts, size_t count);
	static std::string BuildUndoMessage(unsigned int mapCRC, int strokeID);
	static std::string BuildClearMessage(unsigned int mapCRC);

	void OnRemoteMessage(int64_t userID, const std::string& payload);
	void RemoveUser(int64_t userID);
	// Users that currently hold strokes (so the UI can prune members that left).
	void GetUsersWithStrokes(std::vector<int64_t>& out) const;

	// Coordinates are normalized 0..999.
	void BeginLocalStroke(int x, int y);
	void AddLocalPoint(int x, int y);
	void EndLocalStroke();
	bool IsDrawingLocal() const { return m_drawing; }
	void UndoLocal();
	void ClearLocal();
	bool HasLocalStrokes() const;

	// Clears everything when the CRC changes.
	void SetCurrentMap(unsigned int crc);
	unsigned int GetCurrentMap() const { return m_mapCRC; }

	// Sends at most one queued message when 250 ms have passed since the last one.
	void Tick(unsigned int nowMs);

	// Strokes visible to the local player right now (own strokes, plus teammates').
	void CollectVisible(std::vector<LobbyMapPlanDrawStroke>& out) const;
	bool HasAnythingToDraw() const { return !m_strokes.empty(); }

	unsigned int GetSentCount() const { return m_sentTotal; }

	// The relay only reaches players who are teammates when a line is sent, so when someone becomes
	// a teammate (joins, or either side switches team) all local lines are resent after a short delay.
	static const unsigned int RESEND_DELAY_MS = 2000;
	void CheckTeammates(unsigned int nowMs);
	// False while the local player has no team: nobody can see their lines.
	bool LocalHasTeam() const { return m_localHasTeam; }

private:
	typedef std::map<int64_t, std::vector<LobbyMapPlanStroke> > StrokeMap;

	int64_t GetLocalUserID() const;
	int NextStrokeID(const std::vector<LobbyMapPlanStroke>& mine) const;
	int CountPoints(const std::vector<LobbyMapPlanStroke>& v) const;
	void Enqueue(bool isLine, const std::string& text);
	void FlushActive();
	void DropQueuedLines();
	void QueueStroke(LobbyMapPlanStroke& s);
	void ResendLocal();

	struct OutMessage
	{
		bool isLine;
		std::string text;
	};

	StrokeMap m_strokes;
	std::deque<OutMessage> m_queue;
	unsigned int m_mapCRC;
	bool m_haveMap;
	bool m_drawing;
	int m_nextID;
	bool m_queueOverflowLogged;
	bool m_haveLastSend;
	unsigned int m_lastSendMs;
	unsigned int m_sentTotal;
	std::vector<int64_t> m_teammates;
	bool m_localHasTeam;
	bool m_resendPending;
	unsigned int m_resendAtMs;
};

LobbyMapPlan& GetLobbyMapPlan();

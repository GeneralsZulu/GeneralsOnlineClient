// Lobby map plan ("Draw Plan"). See LobbyMapPlan.h. Pure client UI state: no game logic, CRC or replay code.

#include "GameNetwork/GeneralsOnline/NGMP_include.h"
#include "GameNetwork/GeneralsOnline/OnlineServices_LobbyInterface.h"
#include "GameNetwork/GeneralsOnline/LobbyMapPlan.h"
#include "GameNetwork/GeneralsOnline/NGMP_interfaces.h"
#include "GameNetwork/GeneralsOnline/NGMPGame.h"
#include "GameNetwork/GeneralsOnline/OnlineServices_Auth.h"
#include "Common/MultiplayerSettings.h"
#include "Common/ReleaseLog.h"
#include <stdio.h>

static const char kPlanPrefix[] = "~ZDP1 ";
static const size_t kPlanPrefixLen = 6;

LobbyMapPlan& GetLobbyMapPlan()
{
	static LobbyMapPlan s_plan;
	return s_plan;
}

LobbyMapPlan::LobbyMapPlan()
	: m_mapCRC(0), m_haveMap(false), m_drawing(false), m_nextID(0),
	  m_queueOverflowLogged(false), m_haveLastSend(false), m_lastSendMs(0), m_sentTotal(0),
	  m_localHasTeam(false), m_resendPending(false), m_resendAtMs(0)
{
}

void LobbyMapPlan::Reset()
{
	m_strokes.clear();
	m_queue.clear();
	m_drawing = false;
	m_haveLastSend = false;
	m_queueOverflowLogged = false;
	m_resendPending = false;
}

static bool planAllDigits(const std::string& s, size_t begin, size_t end)
{
	if (begin >= end || end > s.size())
		return false;
	size_t i;
	for (i = begin; i < end; ++i)
	{
		if (s[i] < '0' || s[i] > '9')
			return false;
	}
	return true;
}

bool LobbyMapPlan::ParseMessage(const std::string& utf8, LobbyMapPlanParsed& out)
{
	out = LobbyMapPlanParsed();
	if (utf8.size() < kPlanPrefixLen || utf8.compare(0, kPlanPrefixLen, kPlanPrefix) != 0 || utf8.size() > 512)
		return false;

	// Split the rest on single spaces; an empty field is malformed.
	std::vector<std::string> tok;
	size_t pos = kPlanPrefixLen;
	for (;;)
	{
		size_t sp = utf8.find(' ', pos);
		std::string t = (sp == std::string::npos) ? utf8.substr(pos) : utf8.substr(pos, sp - pos);
		if (t.empty())
			return false;
		tok.push_back(t);
		if (tok.size() > 3)
			return false;
		if (sp == std::string::npos)
			break;
		pos = sp + 1;
	}
	if (tok.size() < 2)
		return false;

	// map CRC
	const std::string& m = tok[0];
	if (m.size() > 10 || !planAllDigits(m, 0, m.size()))
		return false;
	unsigned long long crc = 0;
	size_t i;
	for (i = 0; i < m.size(); ++i)
		crc = crc * 10 + (unsigned long long)(m[i] - '0');
	if (crc > 0xFFFFFFFFULL)
		return false;
	out.mapCRC = (unsigned int)crc;

	const std::string& v = tok[1];
	if (v[0] == 'C')
	{
		if (v.size() != 1 || tok.size() != 2)
			return false;
		out.verb = LobbyMapPlanParsed::VERB_CLEAR;
		return true;
	}
	if (v[0] != 'U' && v[0] != 'L')
		return false;
	if (v.size() < 2 || v.size() > 5 || !planAllDigits(v, 1, v.size()))
		return false;
	int id = 0;
	for (i = 1; i < v.size(); ++i)
		id = id * 10 + (v[i] - '0');
	out.strokeID = id;

	if (v[0] == 'U')
	{
		if (tok.size() != 2)
			return false;
		out.verb = LobbyMapPlanParsed::VERB_UNDO;
		return true;
	}

	if (tok.size() != 3)
		return false;
	const std::string& p = tok[2];
	if (p.size() % 6 != 0 || p.size() == 0 || p.size() / 6 > (size_t)MAX_POINTS_PER_MESSAGE)
		return false;
	if (!planAllDigits(p, 0, p.size()))
		return false;
	for (i = 0; i < p.size(); i += 6)
	{
		int x = (p[i] - '0') * 100 + (p[i + 1] - '0') * 10 + (p[i + 2] - '0');
		int y = (p[i + 3] - '0') * 100 + (p[i + 4] - '0') * 10 + (p[i + 5] - '0');
		LobbyMapPlanPoint pt;
		pt.x = (short)x;
		pt.y = (short)y;
		out.pts.push_back(pt);
	}
	out.verb = LobbyMapPlanParsed::VERB_LINE;
	return true;
}

std::string LobbyMapPlan::BuildLineMessage(unsigned int mapCRC, int strokeID, const LobbyMapPlanPoint* pts, size_t count)
{
	char head[48];
	sprintf(head, "~ZDP1 %u L%d ", mapCRC, strokeID);
	std::string s(head);
	size_t i;
	for (i = 0; i < count && i < (size_t)MAX_POINTS_PER_MESSAGE; ++i)
	{
		char buf[8];
		sprintf(buf, "%03d%03d", (int)pts[i].x, (int)pts[i].y);
		s += buf;
	}
	return s;
}

std::string LobbyMapPlan::BuildUndoMessage(unsigned int mapCRC, int strokeID)
{
	char buf[48];
	sprintf(buf, "~ZDP1 %u U%d", mapCRC, strokeID);
	return std::string(buf);
}

std::string LobbyMapPlan::BuildClearMessage(unsigned int mapCRC)
{
	char buf[48];
	sprintf(buf, "~ZDP1 %u C", mapCRC);
	return std::string(buf);
}

int64_t LobbyMapPlan::GetLocalUserID() const
{
	NGMP_OnlineServices_AuthInterface* pAuth = NGMP_OnlineServicesManager::GetInterface<NGMP_OnlineServices_AuthInterface>();
	return pAuth != nullptr ? pAuth->GetUserID() : -1;
}

int LobbyMapPlan::CountPoints(const std::vector<LobbyMapPlanStroke>& v) const
{
	int n = 0;
	size_t i;
	for (i = 0; i < v.size(); ++i)
		n += (int)v[i].pts.size();
	return n;
}

void LobbyMapPlan::OnRemoteMessage(int64_t userID, const std::string& payload)
{
	if (!m_haveMap || userID == GetLocalUserID())
		return;

	LobbyMapPlanParsed msg;
	if (!ParseMessage(payload, msg))
		return;
	if (msg.mapCRC != m_mapCRC)
		return;

	StrokeMap::iterator uit = m_strokes.find(userID);

	if (msg.verb == LobbyMapPlanParsed::VERB_CLEAR)
	{
		if (uit != m_strokes.end())
			m_strokes.erase(uit);
		return;
	}

	if (msg.verb == LobbyMapPlanParsed::VERB_UNDO)
	{
		if (uit == m_strokes.end())
			return;
		std::vector<LobbyMapPlanStroke>& v = uit->second;
		size_t i;
		for (i = 0; i < v.size(); ++i)
		{
			if (v[i].id == msg.strokeID)
			{
				v.erase(v.begin() + i);
				break;
			}
		}
		if (v.empty())
			m_strokes.erase(uit);
		return;
	}

	// VERB_LINE
	if (uit == m_strokes.end())
	{
		if (m_strokes.size() >= 32) // far more than a lobby has players
			return;
		uit = m_strokes.insert(StrokeMap::value_type(userID, std::vector<LobbyMapPlanStroke>())).first;
	}
	std::vector<LobbyMapPlanStroke>& v = uit->second;

	LobbyMapPlanStroke* stroke = nullptr;
	size_t i;
	for (i = 0; i < v.size(); ++i)
	{
		if (v[i].id == msg.strokeID)
		{
			stroke = &v[i];
			break;
		}
	}
	if (stroke == nullptr)
	{
		if ((int)v.size() >= MAX_STROKES_PER_USER)
		{
			if (v.empty())
				m_strokes.erase(uit);
			return;
		}
		LobbyMapPlanStroke ns;
		ns.id = msg.strokeID;
		v.push_back(ns);
		stroke = &v.back();
	}

	int room = MAX_POINTS_PER_USER - CountPoints(v);
	size_t first = 0;
	// A continuation chunk starts with the last point already received.
	if (!stroke->pts.empty() && msg.pts[0].x == stroke->pts.back().x && msg.pts[0].y == stroke->pts.back().y)
		first = 1;
	for (i = first; i < msg.pts.size() && room > 0; ++i, --room)
		stroke->pts.push_back(msg.pts[i]);
}

void LobbyMapPlan::RemoveUser(int64_t userID)
{
	if (userID == GetLocalUserID())
		return;
	m_strokes.erase(userID);
}

void LobbyMapPlan::GetUsersWithStrokes(std::vector<int64_t>& out) const
{
	out.clear();
	StrokeMap::const_iterator it;
	for (it = m_strokes.begin(); it != m_strokes.end(); ++it)
		out.push_back(it->first);
}

int LobbyMapPlan::NextStrokeID(const std::vector<LobbyMapPlanStroke>& mine) const
{
	int id = m_nextID;
	int tries;
	for (tries = 0; tries < 10000; ++tries)
	{
		bool used = false;
		size_t i;
		for (i = 0; i < mine.size(); ++i)
		{
			if (mine[i].id == id)
			{
				used = true;
				break;
			}
		}
		if (!used)
			return id;
		id = (id + 1) % 10000;
	}
	return id;
}

void LobbyMapPlan::BeginLocalStroke(int x, int y)
{
	if (m_drawing)
		EndLocalStroke();
	if (!m_haveMap)
		return;

	int64_t me = GetLocalUserID();
	StrokeMap::iterator it = m_strokes.find(me);
	if (it != m_strokes.end())
	{
		if ((int)it->second.size() >= MAX_STROKES_PER_USER || CountPoints(it->second) >= MAX_POINTS_PER_USER)
			return;
	}
	else
	{
		it = m_strokes.insert(StrokeMap::value_type(me, std::vector<LobbyMapPlanStroke>())).first;
	}

	LobbyMapPlanStroke s;
	s.id = NextStrokeID(it->second);
	m_nextID = (s.id + 1) % 10000;
	LobbyMapPlanPoint p;
	p.x = (short)(x < 0 ? 0 : (x > 999 ? 999 : x));
	p.y = (short)(y < 0 ? 0 : (y > 999 ? 999 : y));
	s.pts.push_back(p);
	it->second.push_back(s);
	m_drawing = true;
}

void LobbyMapPlan::AddLocalPoint(int x, int y)
{
	if (!m_drawing)
		return;
	StrokeMap::iterator it = m_strokes.find(GetLocalUserID());
	if (it == m_strokes.end() || it->second.empty())
	{
		m_drawing = false;
		return;
	}
	if (CountPoints(it->second) >= MAX_POINTS_PER_USER)
		return;
	LobbyMapPlanStroke& s = it->second.back();
	LobbyMapPlanPoint p;
	p.x = (short)(x < 0 ? 0 : (x > 999 ? 999 : x));
	p.y = (short)(y < 0 ? 0 : (y > 999 ? 999 : y));
	if (!s.pts.empty() && s.pts.back().x == p.x && s.pts.back().y == p.y)
		return;
	s.pts.push_back(p);
}

void LobbyMapPlan::EndLocalStroke()
{
	if (!m_drawing)
		return;
	FlushActive();
	m_drawing = false;
}

void LobbyMapPlan::FlushActive()
{
	if (!m_drawing)
		return;
	StrokeMap::iterator it = m_strokes.find(GetLocalUserID());
	if (it == m_strokes.end() || it->second.empty())
		return;
	QueueStroke(it->second.back());
}

void LobbyMapPlan::QueueStroke(LobbyMapPlanStroke& s)
{
	while (s.pts.size() > s.sentCount)
	{
		// A continuation chunk begins with the last point already sent.
		size_t start = s.sentCount > 0 ? s.sentCount - 1 : 0;
		size_t count = s.pts.size() - start;
		if (count > (size_t)MAX_POINTS_PER_MESSAGE)
			count = MAX_POINTS_PER_MESSAGE;
		Enqueue(true, BuildLineMessage(m_mapCRC, s.id, &s.pts[start], count));
		s.sentCount = start + count;
	}
}

// Clear plus every local stroke from the start. Teammates who already had them just redraw.
void LobbyMapPlan::ResendLocal()
{
	m_queue.clear(); // the clear below supersedes anything still waiting
	Enqueue(false, BuildClearMessage(m_mapCRC));
	StrokeMap::iterator it = m_strokes.find(GetLocalUserID());
	if (it == m_strokes.end())
		return;
	size_t k;
	for (k = 0; k < it->second.size(); ++k)
	{
		it->second[k].sentCount = 0;
		QueueStroke(it->second[k]);
	}
}

void LobbyMapPlan::UndoLocal()
{
	EndLocalStroke();
	StrokeMap::iterator it = m_strokes.find(GetLocalUserID());
	if (it == m_strokes.end() || it->second.empty())
		return;
	int id = it->second.back().id;
	it->second.pop_back();
	if (it->second.empty())
		m_strokes.erase(it);
	Enqueue(false, BuildUndoMessage(m_mapCRC, id));
}

void LobbyMapPlan::ClearLocal()
{
	EndLocalStroke();
	StrokeMap::iterator it = m_strokes.find(GetLocalUserID());
	if (it == m_strokes.end())
		return;
	m_strokes.erase(it);
	DropQueuedLines();
	Enqueue(false, BuildClearMessage(m_mapCRC));
}

bool LobbyMapPlan::HasLocalStrokes() const
{
	StrokeMap::const_iterator it = m_strokes.find(GetLocalUserID());
	return it != m_strokes.end() && !it->second.empty();
}

void LobbyMapPlan::DropQueuedLines()
{
	std::deque<OutMessage>::iterator it = m_queue.begin();
	while (it != m_queue.end())
	{
		if (it->isLine)
			it = m_queue.erase(it);
		else
			++it;
	}
}

void LobbyMapPlan::Enqueue(bool isLine, const std::string& text)
{
	if (text.size() > (size_t)MAX_MESSAGE_CHARS)
		return;
	if ((int)m_queue.size() >= MAX_QUEUE)
	{
		// Drop the oldest line messages first.
		std::deque<OutMessage>::iterator it;
		bool dropped = false;
		for (it = m_queue.begin(); it != m_queue.end(); ++it)
		{
			if (it->isLine)
			{
				m_queue.erase(it);
				dropped = true;
				break;
			}
		}
		if (!dropped)
			m_queue.pop_front();
		if (!m_queueOverflowLogged)
		{
			m_queueOverflowLogged = true;
			ReleaseLog("[ZDP] plan outgoing queue full, dropping oldest messages");
		}
	}
	OutMessage m;
	m.isLine = isLine;
	m.text = text;
	m_queue.push_back(m);
}

void LobbyMapPlan::SetCurrentMap(unsigned int crc)
{
	if (m_haveMap && m_mapCRC == crc)
		return;
	Reset();
	m_mapCRC = crc;
	m_haveMap = true;
}

void LobbyMapPlan::Tick(unsigned int nowMs)
{
	if (!m_haveMap)
		return;
	if (m_haveLastSend && (unsigned int)(nowMs - m_lastSendMs) < SEND_INTERVAL_MS)
		return;

	if (m_resendPending && (int)(nowMs - m_resendAtMs) >= 0)
	{
		m_resendPending = false;
		ResendLocal();
	}
	FlushActive();
	if (m_queue.empty())
		return;

	std::shared_ptr<WebSocket> pWS = NGMP_OnlineServicesManager::GetWebSocket();
	if (pWS == nullptr)
		return;
	pWS->SendData_LobbyPlan(m_queue.front().text);

	m_queue.pop_front();
	m_lastSendMs = nowMs;
	m_haveLastSend = true;
	++m_sentTotal;
}

static bool planMemberIsActivePlayer(const LobbyMemberEntry& m, NGMPGame* game)
{
	if (m.user_id == -1 || m.m_SlotState != SlotState::SLOT_PLAYER || m.m_SlotIndex >= MAX_SLOTS)
		return false;
	if (game == nullptr)
		return false;
	const GameSlot* slot = game->getConstSlot(m.m_SlotIndex);
	return slot != nullptr && slot->getPlayerTemplate() != PLAYERTEMPLATE_OBSERVER;
}

void LobbyMapPlan::CollectVisible(std::vector<LobbyMapPlanDrawStroke>& out) const
{
	out.clear();
	if (m_strokes.empty())
		return;
	NGMP_OnlineServices_LobbyInterface* pLobby = NGMP_OnlineServicesManager::GetInterface<NGMP_OnlineServices_LobbyInterface>();
	if (pLobby == nullptr)
		return;
	NGMPGame* game = pLobby->GetCurrentGame();
	const std::vector<LobbyMemberEntry>& members = pLobby->GetCurrentLobby().members;
	int64_t me = GetLocalUserID();

	const LobbyMemberEntry* localMember = nullptr;
	size_t i;
	for (i = 0; i < members.size(); ++i)
	{
		if (members[i].user_id == me)
		{
			localMember = &members[i];
			break;
		}
	}
	bool localCanSee = localMember != nullptr && localMember->team >= 0 && planMemberIsActivePlayer(*localMember, game);

	StrokeMap::const_iterator it;
	for (it = m_strokes.begin(); it != m_strokes.end(); ++it)
	{
		const LobbyMemberEntry* sender = nullptr;
		for (i = 0; i < members.size(); ++i)
		{
			if (members[i].user_id == it->first)
			{
				sender = &members[i];
				break;
			}
		}

		bool isLocal = (it->first == me);
		if (!isLocal)
		{
			if (!localCanSee || sender == nullptr)
				continue;
			if (!planMemberIsActivePlayer(*sender, game) || sender->team < 0 || sender->team != localMember->team)
				continue;
		}

		unsigned int color = 0xFFFFFFFF;
		if (sender != nullptr && TheMultiplayerSettings != nullptr)
		{
			// The picked lobby color; random (-1) keeps the slot index color default.
			Int c = sender->color;
			if (c < 0 || c >= TheMultiplayerSettings->getNumColors())
				c = sender->m_SlotIndex;
			if (c >= 0 && c < TheMultiplayerSettings->getNumColors())
			{
				MultiplayerColorDefinition* def = TheMultiplayerSettings->getColor(c);
				if (def != nullptr)
					color = (unsigned int)def->getColor();
			}
		}

		size_t k;
		for (k = 0; k < it->second.size(); ++k)
		{
			if (it->second[k].pts.empty())
				continue;
			LobbyMapPlanDrawStroke d;
			d.color = color;
			d.pts = &it->second[k].pts;
			out.push_back(d);
		}
	}
}

// Same rule as the Services relay: human, non observer, same team >= 0.
void LobbyMapPlan::CheckTeammates(unsigned int nowMs)
{
	std::vector<int64_t> current;
	m_localHasTeam = false;
	NGMP_OnlineServices_LobbyInterface* pLobby = NGMP_OnlineServicesManager::GetInterface<NGMP_OnlineServices_LobbyInterface>();
	if (pLobby != nullptr)
	{
		NGMPGame* game = pLobby->GetCurrentGame();
		const std::vector<LobbyMemberEntry>& members = pLobby->GetCurrentLobby().members;
		int64_t me = GetLocalUserID();
		const LobbyMemberEntry* localMember = nullptr;
		size_t i;
		for (i = 0; i < members.size(); ++i)
		{
			if (members[i].user_id == me)
			{
				localMember = &members[i];
				break;
			}
		}
		m_localHasTeam = localMember != nullptr && localMember->team >= 0 && planMemberIsActivePlayer(*localMember, game);
		if (m_localHasTeam)
		{
			for (i = 0; i < members.size(); ++i)
			{
				if (members[i].user_id != me && members[i].team == localMember->team && planMemberIsActivePlayer(members[i], game))
					current.push_back(members[i].user_id);
			}
		}
	}

	bool newcomer = false;
	size_t a;
	size_t b;
	for (a = 0; a < current.size() && !newcomer; ++a)
	{
		bool known = false;
		for (b = 0; b < m_teammates.size(); ++b)
		{
			if (m_teammates[b] == current[a])
			{
				known = true;
				break;
			}
		}
		if (!known)
			newcomer = true;
	}
	m_teammates.swap(current);

	// The delay lets a joining client set its map first; before that it drops plan messages.
	if (newcomer && HasLocalStrokes())
	{
		m_resendPending = true;
		m_resendAtMs = nowMs + RESEND_DELAY_MS;
	}
}

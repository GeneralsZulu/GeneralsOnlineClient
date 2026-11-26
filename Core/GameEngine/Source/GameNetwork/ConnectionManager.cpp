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

////////////////////////////////////////////////////////////////////////////////
//																																						//
//  (c) 2001-2003 Electronic Arts Inc.																				//
//																																						//
////////////////////////////////////////////////////////////////////////////////


#include "PreRTS.h"	// This must go first in EVERY cpp file in the GameEngine

#include "Compression.h"
#include "WWLib/strtok_r.h"
#include "Common/AudioEventRTS.h"
#include "Common/CRCDebug.h"
#include "Common/Debug.h"
#include "Common/file.h"
#include "Common/FileSystem.h"
#include "Common/GameAudio.h"
#include "Common/LocalFileSystem.h"
#include "Common/Player.h"
#include "Common/PlayerList.h"
#include "Common/RandomValue.h"
#include "Common/Recorder.h"
#include "Common/ReleaseLog.h"

#include "GameClient/Diplomacy.h"
#include "GameClient/GameText.h"
#include "GameClient/MessageBox.h"
#include "GameNetwork/ConnectionManager.h"
#include "GameNetwork/LANAPICallbacks.h"
#include "GameNetwork/NAT.h"
#include "GameNetwork/NetCommandWrapperList.h"
#include "GameNetwork/networkutil.h"
#include "GameLogic/GameLogic.h"
#include "GameLogic/ScriptActions.h"
#include "GameLogic/ScriptEngine.h"
#include "GameLogic/VictoryConditions.h"
#include "GameClient/DisconnectMenu.h"
#include "GameClient/Color.h"
#include "GameClient/InGameUI.h"
#include "WWLib/TARGA.h"

#include "../NextGenTransport.h"
#include "../NetworkMesh.h"
#include "../ngmp_interfaces.h"

static Bool hasValidTransferFileExtension(const AsciiString& filePath)
{
	static const char* const validExtensions[] = {
		"map",
		"ini",
		"str",
		"wak",
		"tga",
		"txt",
		"rep" // The resume-from-replay source (see ResumeFromReplay)
	};

	const char* fileExt = strrchr(filePath.str(), '.');

	if (fileExt == nullptr || fileExt[1] == '\0')
	{
		return false;
	}

	fileExt++;

	for (Int i = 0; i < ARRAY_SIZE(validExtensions); ++i)
	{
		if (stricmp(fileExt, validExtensions[i]) == 0)
		{
			return true;
		}
	}

	return false;
}

enum TransferFileType
{
	TransferFileType_Invalid = -1,
	TransferFileType_Map,
	TransferFileType_Ini,
	TransferFileType_Str,
	TransferFileType_Txt,
	TransferFileType_Tga,
	TransferFileType_Wak,
	TransferFileType_Rep,
	TransferFileType_Count
};

struct TransferFileRule
{
	const char* ext;
	UnsignedInt maxSize;
};

static const TransferFileRule transferFileRules[TransferFileType_Count] =
{
	{ ".map", 5 * 1024 * 1024 },
	{ ".ini", 2 * 1024 * 1024 },
	{ ".str", 512 * 1024 },
	{ ".txt", 1 * 1024 * 1024 },
	{ ".tga", 2 * 1024 * 1024 },
	{ ".wak", 128 * 1024 },
	{ ".rep", 16 * 1024 * 1024 },
};

static TransferFileType getTransferFileType(const char* extension)
{
	for (Int i = 0; i < TransferFileType_Count; ++i)
	{
		if (stricmp(extension, transferFileRules[i].ext) == 0)
		{
			return static_cast<TransferFileType>(i);
		}
	}
	return TransferFileType_Invalid;
}

static Bool hasValidTransferFileContent(const AsciiString& filePath, const UnsignedByte* data, UnsignedInt dataSize)
{
	const char* fileExt = strrchr(filePath.str(), '.');
	if (fileExt == nullptr)
	{
		DEBUG_LOG(("File '%s' has no extension for content validation.", filePath.str()));
		return false;
	}

	const TransferFileType fileType = getTransferFileType(fileExt);
	if (fileType == TransferFileType_Invalid)
	{
		DEBUG_LOG(("File '%s' has unrecognized extension '%s' for content validation.", filePath.str(), fileExt));
		return false;
	}

	// Check size limit
	const TransferFileRule& rule = transferFileRules[fileType];
	if (dataSize > rule.maxSize)
	{
		DEBUG_LOG(("File '%s' exceeds maximum size (%u bytes, limit %u bytes).", filePath.str(), dataSize, rule.maxSize));
		return false;
	}

	// Extension-specific content validation
	switch (fileType)
	{
	case TransferFileType_Map:
		break;

	case TransferFileType_Ini:
	{
		for (UnsignedInt i = 0; i < dataSize; ++i)
		{
			if (data[i] == 0)
			{
				DEBUG_LOG(("INI file '%s' contains null bytes (likely binary).", filePath.str()));
				return false;
			}
		}
		break;
	}

	case TransferFileType_Rep:
	{
		// a replay starts with the GENREP tag (see RecorderClass::startRecording)
		static const char replayTag[] = "GENREP";
		if (dataSize < sizeof(replayTag) - 1 || memcmp(data, replayTag, sizeof(replayTag) - 1) != 0)
		{
			DEBUG_LOG(("Replay file '%s' does not start with GENREP.", filePath.str()));
			return false;
		}
		break;
	}

	case TransferFileType_Tga:
	{
		if (dataSize < sizeof(TGAHeader) + sizeof(TGA2Footer))
		{
			DEBUG_LOG(("TGA file '%s' is too small to be valid.", filePath.str()));
			return false;
		}
		TGA2Footer footer;
		memcpy(&footer, data + dataSize - sizeof(footer), sizeof(footer));
		const Bool isTGA2 = memcmp(footer.Signature, TGA2_SIGNATURE, sizeof(footer.Signature)) == 0
			&& footer.RsvdChar == '.'
			&& footer.BZST == '\0';
		if (!isTGA2)
		{
			DEBUG_LOG(("TGA file '%s' is missing TRUEVISION-XFILE footer signature.", filePath.str()));
			return false;
		}
		break;
	}

	default:
	{
		break;
	}
	}

	return true;
}

/**
 * Le destructor.
 */
ConnectionManager::~ConnectionManager()
{
	deleteInstance(m_localUser);
	m_localUser = nullptr;

	// Network will delete transports; we just forget them
	delete m_transport;
	m_transport = nullptr;

	Int i = 0;
	for (; i < MAX_SLOTS; ++i) {
		deleteInstance(m_frameData[i]);
		m_frameData[i] = nullptr;
	}

	for (i = 0; i < MAX_SLOTS; ++i) {
		deleteInstance(m_connections[i]);
		m_connections[i] = nullptr;
	}

	// This is done here since TheDisconnectMenu should only be there if we are in a network game.
	delete TheDisconnectMenu;
	TheDisconnectMenu = nullptr;

	delete m_disconnectManager;
	m_disconnectManager = nullptr;

	deleteInstance(m_pendingCommands);
	m_pendingCommands = nullptr;

	deleteInstance(m_relayedCommands);
	m_relayedCommands = nullptr;

	deleteInstance(m_netCommandWrapperList);
	m_netCommandWrapperList = nullptr;

	s_fileCommandMap.clear();
	s_fileRecipientMaskMap.clear();
	for (i = 0; i < MAX_SLOTS; ++i) {
		s_fileProgressMap[i].clear();
	}
}

/**
 * Le constructor
 */
ConnectionManager::ConnectionManager()
{
	for (Int i = 0; i < MAX_SLOTS; ++i) {
		m_frameData[i] = nullptr;
	}
	m_transport = nullptr;
	m_disconnectManager = nullptr;
	m_pendingCommands = nullptr;
	m_relayedCommands = nullptr;
	m_localAddr = 0;
	m_localPort = 0;
	m_netCommandWrapperList = nullptr;
	m_localUser = nullptr;
	m_localUser = newInstance(User);
}

static Int s_preferredRouterSlot = -1;
void NetSetPreferredRouterSlot(Int slot) { s_preferredRouterSlot = slot; }
static Int s_initialRunAhead = 0;
void NetSetInitialRunAhead(Int runAhead) { s_initialRunAhead = runAhead; }
Int NetTakeInitialRunAhead() { const Int r = s_initialRunAhead; s_initialRunAhead = 0; return r; }

/**
 * Initialize the connection manager and any subsystems.
 */
void ConnectionManager::init()
{
//	if (m_transport == nullptr) {
//		m_transport = new Transport;
//	}
//	m_transport->reset();

	UnsignedInt i = 0;
	for (; i < MAX_SLOTS; ++i) {
		m_connections[i] = nullptr;
	}

	if (m_pendingCommands == nullptr) {
		m_pendingCommands = newInstance(NetCommandList);
		m_pendingCommands->init();
	}
	m_pendingCommands->reset();

	if (m_relayedCommands == nullptr) {
		m_relayedCommands = newInstance(NetCommandList);
		m_relayedCommands->init();
	}
	m_relayedCommands->reset();

	m_localSlot = -1;
#ifdef MEMORYPOOL_DEBUG
	TheMemoryPoolFactory->debugSetInitFillerIndex(m_localSlot);
#endif
	m_packetRouterSlot = 0; /// @todo The LAN/WOL interface should be telling us who the packet router is based on machine specs passed around through game options.
	for (i = 0; i < MAX_SLOTS; ++i) {
		m_packetRouterFallback[i] = -1;
	}

	for (i = 0; i < MAX_SLOTS; ++i) {
		deleteInstance(m_frameData[i]);
		m_frameData[i] = nullptr;
	}

//	m_averageFps = 30;			// since 30 fps is the desired rate, we'll start off at that.
//	m_averageLatency = (Real)0.2; // 200ms seems like a good starting point.

	for (i = 0; i < MAX_SLOTS; ++i) {
		m_fpsAverages[i] = -1;
	}
	for (i = 0; i < MAX_SLOTS; ++i) {
		m_latencyAverages[i] = 0.0; // using zero since all floating point standards should be able to specify 0.0 accurately.
	}
	m_smallestPacketArrivalCushion = -1;
	m_lastSentRunAhead = 0;
	m_runAheadLowerTicks = 0;
	m_frameGroupingMs = 0;
	m_lastStallLogMs = 0;
	m_lastStatsRunAhead = 0;
	m_lastStatsFrameRate = 0;
	m_lastResendRequestFrame = 0;
	m_lastResendRequestMs = 0;
	m_lastRouterWaitSendMs = 0;
	memset(m_lastResendServeMs, 0, sizeof(m_lastResendServeMs));
	m_lastFrameTicked = 0;
	m_routerWaitMask = 0;
	m_routerWaitFrame = 0;
	m_routerWaitMs = 0;
	resetNetStats();
	resetMatchNetStats();

	m_frameMetrics.init();

	TheDisconnectMenu = NEW DisconnectMenu;
	TheDisconnectMenu->init();

	m_disconnectManager = NEW DisconnectManager;
	m_disconnectManager->init();

	TheDisconnectMenu->attachDisconnectManager(m_disconnectManager);
	TheDisconnectMenu->hideScreen();

	m_netCommandWrapperList = newInstance(NetCommandWrapperList);
	m_netCommandWrapperList->init();

	s_fileCommandMap.clear();
	s_fileRecipientMaskMap.clear();
	for (i = 0; i < MAX_SLOTS; ++i) {
		s_fileProgressMap[i].clear();
	}
}

/**
 * Reset the connection manager and any subsystems.
 */
void ConnectionManager::reset()
{
//	if (m_transport == nullptr) {
//		m_transport = new Transport;
//	}
//	m_transport->reset();

	delete m_transport;
	m_transport = nullptr;

	UnsignedInt i = 0;
	for (; i < (UnsignedInt)MAX_SLOTS; ++i) {
		deleteInstance(m_connections[i]);
		m_connections[i] = nullptr;
	}

	for (i=0; i<(UnsignedInt)MAX_SLOTS; ++i)
	{
		deleteInstance(m_frameData[i]);
		m_frameData[i] = nullptr;
	}

	if (m_pendingCommands == nullptr) {
		m_pendingCommands = newInstance(NetCommandList);
		m_pendingCommands->init();
	}
	m_pendingCommands->reset();

	if (m_relayedCommands == nullptr) {
		m_relayedCommands = newInstance(NetCommandList);
		m_relayedCommands->init();
	}
	m_relayedCommands->reset();

	if (m_netCommandWrapperList == nullptr) {
		m_netCommandWrapperList = newInstance(NetCommandWrapperList);
		m_netCommandWrapperList->init();
	}
	m_netCommandWrapperList->reset();

	m_localSlot = -1;
#ifdef MEMORYPOOL_DEBUG
	TheMemoryPoolFactory->debugSetInitFillerIndex(m_localSlot);
#endif
	m_packetRouterSlot = -1;

	for (i = 0; i < TheGlobalData->m_networkFPSHistoryLength; ++i) {
		m_fpsAverages[i] = -1;
	}
	for (i = 0; i < TheGlobalData->m_networkLatencyHistoryLength; ++i) {
		m_latencyAverages[i] = 0.0;
	}
	resetMatchNetStats();

	for (i = 0; i < (UnsignedInt)MAX_SLOTS; ++i) {
		m_packetRouterFallback[i] = -1;
	}

	m_frameMetrics.reset();
}

UnsignedInt ConnectionManager::getPingFrame()
{
	return (m_disconnectManager)?m_disconnectManager->getPingFrame():0;
}

Int ConnectionManager::getPingsSent()
{
	return (m_disconnectManager)?m_disconnectManager->getPingsSent():0;
}

Int ConnectionManager::getPingsReceived()
{
	return (m_disconnectManager)?m_disconnectManager->getPingsReceived():0;
}

Bool ConnectionManager::isPlayerConnected( Int playerID )
{
	DEBUG_ASSERTCRASH( playerID < MAX_SLOTS, ("ConnectionManager::isPlayerConnected - %d is an invalid player number", playerID) );
	return ( playerID == m_localSlot || (m_connections[playerID] && !m_connections[playerID]->isQuitting()) );
}

void ConnectionManager::attachTransport(Transport *transport) {
	delete m_transport;
	m_transport = transport;
}

/**
 * zero out the command counts for the given frames.  Presently this is used for
 * the start of a game since there won't be any commands for the first few frames due to runahead.
 */
void ConnectionManager::zeroFrames(UnsignedInt startingFrame, UnsignedInt numFrames) {
	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if (m_frameData[i] != nullptr) {
//			DEBUG_LOG(("Calling zeroFrames on player %d, starting frame %d, numFrames %d", i, startingFrame, numFrames));
			m_frameData[i]->zeroFrames(startingFrame, numFrames);
		}
	}
}

/**
 * Destroy any game messages that are left over due to the run ahead.
 */
void ConnectionManager::destroyGameMessages() {
	for (Int i = 0; i < MAX_SLOTS; ++i) {
		// Need to destroy these game messages because when the game ends, there are
		// still some game messages left over because of the run ahead aspect of
		// network play.
		if (m_frameData[i] != nullptr) {
			m_frameData[i]->destroyGameMessages();
		}
	}
}

/**
 * ConnectionManager::doRelay()
 * Queries the transport for commands that need to be relayed to another client.
 * Get those commands and relay them to the appropriate Connection(s). We make the
 * assumption that a command will only be relayed once.
 */
void ConnectionManager::doRelay() {
	NetPacket *packet = nullptr;

	for (size_t i = 0; i < ARRAY_SIZE(m_transport->m_inBuffer); ++i) {
		if (m_transport->m_inBuffer[i].length > 0) {
			// This transport buffer has yet to be processed.

			// make a NetPacket out of this data so it can be broken up into individual commands.
			packet = newInstance(NetPacket)(&(m_transport->m_inBuffer[i]));

			//DEBUG_LOG(("ConnectionManager::doRelay() - got a packet with %d commands", packet->getNumCommands()));
			//LOGBUFFER( packet->getData(), packet->getLength() );

			// Get the command list from the packet.
			NetCommandList *cmdList = packet->getCommandList();

			// Iterate through the commands in this packet and send them to the proper connections.
			for (NetCommandRef* cmd = cmdList->getFirstMessage(); cmd; cmd = cmd->getNext()) {
				//DEBUG_LOG(("ConnectionManager::doRelay() - Looking at a command of type %s",
					//GetNetCommandTypeAsString(cmd->getCommand()->getNetCommandType())));

				if (CommandRequiresAck(cmd->getCommand())) {
					ackCommand(cmd, m_localSlot);
				}
				if (!processNetCommand(cmd)) {
					sendRemoteCommand(cmd);
				}
			}

			// Delete this packet since we won't be needing it anymore.
			deleteInstance(packet);
			packet = nullptr;

			deleteInstance(cmdList);
			cmdList = nullptr;

			// signal that this has been processed.
			m_transport->m_inBuffer[i].length = 0;
		} else {
			break;
		}
	}

	NetCommandList *cmdList = m_netCommandWrapperList->getReadyCommands();
	for (NetCommandRef* cmd = cmdList->getFirstMessage(); cmd; cmd = cmd->getNext()) {
		if (CommandRequiresAck(cmd->getCommand())) {
			ackCommand(cmd, m_localSlot);
		}
		if (!processNetCommand(cmd)) {
			sendRemoteCommand(cmd);
		}
	}

	// Delete this packet since we won't be needing it anymore.
	deleteInstance(packet);
	packet = nullptr;

	deleteInstance(cmdList);
	cmdList = nullptr;
}

/**
 * This is where the non-synchronized network commands should be processed.
 * Return TRUE if the command should not be relayed. Return FALSE if it should be relayed.
 */
Bool ConnectionManager::processNetCommand(NetCommandRef *ref) {
	NetCommandMsg *msg = ref->getCommand();
	NetCommandType cmdType = msg->getNetCommandType();

	// Handle ACK commands first (before connection validation)
	if ((cmdType == NETCOMMANDTYPE_ACKSTAGE1) ||
			(cmdType == NETCOMMANDTYPE_ACKSTAGE2) ||
			(cmdType == NETCOMMANDTYPE_ACKBOTH)) {
		processAck(msg);
		return FALSE;
	}

	// Rebuilding alone for a rejoin: the others are holding on a later frame. Whatever they
	// send belongs to that frame or to their disconnect screen, and frame data stored now
	// would be wiped as the ring comes around. It is asked for again once we are live.
	if (TheRecorder && TheRecorder->isRejoinCatchup()) {
		return TRUE;
	}

	// Early validation checks
	if (msg->getPlayerID() >= MAX_SLOTS) {
		return TRUE;
	}

	if ((m_connections[msg->getPlayerID()] == nullptr) && (msg->getPlayerID() != m_localSlot)) {
		// if this is from a player that is no longer in the game, then ignore them.
		return TRUE;
	}

	// Handle WRAPPER commands (before second connection validation)
	if (cmdType == NETCOMMANDTYPE_WRAPPER) {
		processWrapper(ref); // need to send the NetCommandRef since we have to construct the relay for the wrapped command.
		return FALSE;
	}

	if (msg->getPlayerID() != m_localSlot) {
		if (m_connections[msg->getPlayerID()] == nullptr) {
			return TRUE;
		}
	}

	// Don't allow an out of date command to be sent through.
	// Its unnecessary traffic and it could cause problems.
	//
	// This was a fix for a command count bug where a command would be
	// executed, then a command for that old frame would be added to the
	// FrameData for that frame + 256, and would screw up the command count.
	if (IsCommandSynchronized(cmdType)) {
		if (ref->getCommand()->getExecutionFrame() < TheGameLogic->getFrame()) {
			return TRUE;
		}
	}

	// Handle disconnect commands as a range
	if ((cmdType > NETCOMMANDTYPE_DISCONNECTSTART) && (cmdType < NETCOMMANDTYPE_DISCONNECTEND)) {
		m_disconnectManager->processDisconnectCommand(ref, this);
		return TRUE;
	}

	// Process command by type
	switch (cmdType) {

		case NETCOMMANDTYPE_FRAMEINFO: {
			processFrameInfo((NetFrameCommandMsg *)msg);
			// need to set the relay so we don't send it to ourselves.
			UnsignedByte relay = ref->getRelay();
			relay = relay & (0xff ^ (1 << m_localSlot));
			ref->setRelay(relay);
			return FALSE;
		}

		case NETCOMMANDTYPE_PROGRESS: {
			//DEBUG_LOG(("ConnectionManager::processNetCommand - got a progress net command from player %d", msg->getPlayerID()));
			processProgress((NetProgressCommandMsg *) msg);
			// need to set the relay so we don't send it to ourselves.
			UnsignedByte relay = ref->getRelay();
			relay = relay & (0xff ^ (1 << m_localSlot));
			ref->setRelay(relay);
			return FALSE;
		}

		case NETCOMMANDTYPE_TIMEOUTSTART:
			DEBUG_LOG(("ConnectionManager::processNetCommand - got a TimeOut GameStart net command from player %d", msg->getPlayerID()));
			processTimeOutGameStart(msg);
			return FALSE;

		case NETCOMMANDTYPE_RUNAHEADMETRICS:
			processRunAheadMetrics((NetRunAheadMetricsCommandMsg *)msg);
			return TRUE;

		case NETCOMMANDTYPE_KEEPALIVE:
			return TRUE;

		case NETCOMMANDTYPE_DISCONNECTCHAT:
			processDisconnectChat((NetDisconnectChatCommandMsg *)msg);
			return FALSE;

		case NETCOMMANDTYPE_LOADCOMPLETE:
			DEBUG_LOG(("ConnectionManager::processNetCommand - got a Load Complete net command from player %d", msg->getPlayerID()));
			processLoadComplete(msg);
			return FALSE;

		case NETCOMMANDTYPE_CHAT:
			processChat((NetChatCommandMsg *)msg);
			return FALSE;

		case NETCOMMANDTYPE_FILE:
			processFile((NetFileCommandMsg *)msg);
			return FALSE;

		case NETCOMMANDTYPE_FILEANNOUNCE:
			processFileAnnounce((NetFileAnnounceCommandMsg *)msg);
			return FALSE;

		case NETCOMMANDTYPE_FILEPROGRESS:
			processFileProgress((NetFileProgressCommandMsg *)msg);
			return FALSE;

		case NETCOMMANDTYPE_FRAMERESENDREQUEST:
			processFrameResendRequest((NetFrameResendRequestCommandMsg *)msg);
			return TRUE;

		case NETCOMMANDTYPE_ROUTERWAIT:
			processRouterWait((NetRouterWaitCommandMsg *)msg);
			return TRUE;

		default:
			return FALSE;
	}
}

void ConnectionManager::processRouterWait(NetRouterWaitCommandMsg *msg) {
	if ((Int)msg->getPlayerID() != m_packetRouterSlot) {
		return;	// a stale one from a router that has since been replaced
	}
	m_routerWaitMask = msg->getWaitMask();
	m_routerWaitFrame = msg->getWaitFrame();
	const UnsignedInt now = timeGetTime();
	m_routerWaitMs = now ? now : 1;
}

// Once per NET_RESEND_REQUEST_REPEAT_MS while we are the router and stalled.
// Direct to every connected slot: there is nobody to relay through.
void ConnectionManager::broadcastRouterWait(UnsignedInt frame) {
	if ((m_packetRouterSlot < 0) || ((Int)m_localSlot != m_packetRouterSlot)) {
		return;
	}
	const UnsignedInt mask = getNotReadyMask(frame);
	if (mask == 0) {
		return;
	}
	const UnsignedInt now = timeGetTime();
	if ((m_lastRouterWaitSendMs != 0) && ((now - m_lastRouterWaitSendMs) < (UnsignedInt)NET_RESEND_REQUEST_REPEAT_MS)) {
		return;
	}
	m_lastRouterWaitSendMs = now ? now : 1;

	UnsignedByte relay = 0;
	Int i;
	for (i = 0; i < MAX_SLOTS; ++i) {
		if ((i != (Int)m_localSlot) && (m_connections[i] != nullptr) && isPlayerConnected(i)) {
			relay |= (1 << i);
		}
	}
	if (relay == 0) {
		return;
	}
	NetRouterWaitCommandMsg *msg = newInstance(NetRouterWaitCommandMsg);
	msg->setPlayerID(m_localSlot);
	msg->setWaitFrame(frame);
	msg->setWaitMask(mask);
	sendLocalCommandDirect(msg, relay);
	msg->detach();
}

UnsignedInt ConnectionManager::getBlameMask(UnsignedInt notReadyMask) {
	if ((m_packetRouterSlot < 0) || ((Int)m_localSlot == m_packetRouterSlot)) {
		return notReadyMask;
	}
	if (notReadyMask != (1u << m_packetRouterSlot)) {
		return notReadyMask;	// we are missing someone besides the router: that is real
	}
	if (m_routerWaitMs == 0 || m_routerWaitMask == 0) {
		return notReadyMask;
	}
	const UnsignedInt now = timeGetTime();
	if ((now - m_routerWaitMs) > 2000) {
		return notReadyMask;	// the router's word is stale
	}
	// The router is stuck too, and says on whom. Never ourselves.
	const UnsignedInt blame = m_routerWaitMask & ~(1u << m_localSlot);
	return blame != 0 ? blame : notReadyMask;
}

void ConnectionManager::processFrameResendRequest(NetFrameResendRequestCommandMsg *msg) {
	++m_netStats.resendReqRx;
	// first make sure this is a valid slot
	const UnsignedInt playerID = msg->getPlayerID();
	if (playerID >= MAX_SLOTS) {
		return;
	}

	// make sure this player is still in our game.
	if ((m_connections[playerID] == nullptr) || (m_connections[playerID]->isQuitting() == TRUE)) {
		return;
	}

	// A serve is the whole window from that frame to ours, and the requester
	// asks once per NET_RESEND_REQUEST_REPEAT_MS. Serving the same slot faster
	// than that is only ever duplicate or stale requests arriving in a burst,
	// and during a resend storm each duplicate serve is more of the storm.
	const UnsignedInt now = timeGetTime();
	if ((m_lastResendServeMs[playerID] != 0)
			&& ((now - m_lastResendServeMs[playerID]) < (UnsignedInt)NET_RESEND_SERVE_MIN_MS)) {
		ReleaseLog("NETRESEND not serving slot=%u again for frame %u: served %ums ago",
			playerID, msg->getFrameToResend(), now - m_lastResendServeMs[playerID]);
		return;
	}
	m_lastResendServeMs[playerID] = now ? now : 1;

	ReleaseLog("NETRESEND serving slot=%u from frame %u (we are on %u, ticked to %u)",
		playerID, msg->getFrameToResend(), TheGameLogic->getFrame(), m_lastFrameTicked);

	// Only the packet router answers with everyone's frames. A guest is asked
	// for its own data alone (requestMissingFrameData, "frame data inconsistent"),
	// and the acks for anything else it serves go to the frame's owner instead
	// of back here: those commands were then resent every 2 s for the rest of
	// the match, and the stray acks deleted real commands (Connection::processAck).
	sendFrameDataToPlayer(playerID, msg->getFrameToResend(), (Int)m_localSlot != m_packetRouterSlot);
}

/**
 * We have received a wrapper for a command too big to fit in a packet.
 */
void ConnectionManager::processWrapper(NetCommandRef *ref)
{
	NetWrapperCommandMsg *wrapperMsg = (NetWrapperCommandMsg *)(ref->getCommand());
	UnsignedShort commandID = wrapperMsg->getWrappedCommandID();
	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::processWrapper() - wrapped commandID is %d, commandID is %d",
		commandID, wrapperMsg->getID()));
	Int origProgress = 0;
	FileCommandMap::iterator fcIt = s_fileCommandMap.find(commandID);
	if (fcIt != s_fileCommandMap.end())
	{
		origProgress = s_fileProgressMap[m_localSlot][commandID];
	}
	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::processWrapper() - origProgress[%d] == %d for command %d",
		m_localSlot, origProgress, commandID));

	m_netCommandWrapperList->processWrapper(ref);

	if (fcIt != s_fileCommandMap.end())
	{
		Int newProgress = m_netCommandWrapperList->getPercentComplete(commandID);
		DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::processWrapper() - newProgress[%d] == %d for command %d",
			m_localSlot, newProgress, commandID));
		if (newProgress > origProgress && newProgress < 100)
		{
			DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::processWrapper() - sending a NetFileProgressCommandMsg"));
			s_fileProgressMap[m_localSlot][commandID] = newProgress;

			Int progressMask = 0xff ^ (1 << m_localSlot);
			NetFileProgressCommandMsg *msg = newInstance(NetFileProgressCommandMsg);
			msg->setPlayerID(m_localSlot);
			msg->setID(0);
			if (DoesCommandRequireACommandID(msg->getNetCommandType()))
			{
				msg->setID(GenerateNextCommandID());
			}
			msg->setFileID(commandID);
			msg->setProgress(newProgress);
			sendLocalCommand(msg, progressMask);
			processFileProgress(msg);
			msg->detach();
		}
	}
}

/**
 * A client has sent us their run ahead metrics, lets store them away for future calculations.
 */
void ConnectionManager::processRunAheadMetrics(NetRunAheadMetricsCommandMsg *msg)
{
	const UnsignedInt playerID = msg->getPlayerID();
	if (playerID >= MAX_SLOTS) {
		return;
	}
	if (isPlayerConnected(playerID)) {
		m_latencyAverages[playerID] = msg->getAverageLatency();
		m_fpsAverages[playerID] = msg->getAverageFps();
		//DEBUG_LOG(("ConnectionManager::processRunAheadMetrics - player %d, fps = %d, latency = %f", player, msg->getAverageFps(), msg->getAverageLatency()));

		// NGMP_CHANGE: Modern machines render games at much higher framerates, 100 is no longer only achievable when a game is in the background...
#if defined(GENERALS_ONLINE)
		if (m_fpsAverages[playerID] > 1000) {
			m_fpsAverages[playerID] = 1000;
		}
#else
		if (m_fpsAverages[player] > 100) {
			// limit the reported frame rate average to 100.  This is done because if a
			// user alt-tab's out of the game their frame rate climbs to in the neighborhood of
			// 300, that was deemed "ugly" by the powers that be.
			m_fpsAverages[playerID] = 100;
		}
#endif
	}
}

void ConnectionManager::processDisconnectChat(NetDisconnectChatCommandMsg *msg)
{
	UnicodeString unitext;
	UnicodeString name;
	const UnsignedInt playerID = msg->getPlayerID();
	if (playerID >= MAX_SLOTS) {
		return;
	}
	if (playerID == m_localSlot) {
		name = m_localUser->GetName();
	} else if (isPlayerConnected(playerID)) {
		name = m_connections[playerID]->getUser()->GetName();
	}
	unitext.format(L"[%ls] %ls", name.str(), msg->getText().str());
//	DEBUG_LOG(("ConnectionManager::processDisconnectChat - got message from player %d, message is %ls", playerID, unitext.str()));
	TheDisconnectMenu->showChat(unitext); // <-- need to implement this
}

void ConnectionManager::processChat(NetChatCommandMsg *msg)
{
	UnicodeString unitext;
	UnicodeString name;
	const UnsignedInt playerID = msg->getPlayerID();
	if (playerID >= MAX_SLOTS) {
		return;
	}
	//DEBUG_LOG(("processChat(): playerID = %d", playerID));
	if (playerID == m_localSlot) {
		name = m_localUser->GetName();
		//DEBUG_LOG(("connection is null, using %ls", name.str()));
	} else if ((m_connections[playerID] != nullptr) && (m_connections[playerID]->isQuitting() == FALSE)) {
		name = m_connections[playerID]->getUser()->GetName();
		//DEBUG_LOG(("connection is non-null, using %ls", name.str()));
	}
	unitext.format(L"[%ls] %ls", name.str(), msg->getText().str());
//	DEBUG_LOG(("ConnectionManager::processChat - got message from player %d (mask %8.8X), message is %ls", playerID, msg->getPlayerMask(), unitext.str()));

	AsciiString playerName;
	playerName.format("player%d", msg->getPlayerID());
	const Player *player = ThePlayerList->findPlayerWithNameKey( TheNameKeyGenerator->nameToKey( playerName ) );
	if (!player)
	{
		TheInGameUI->message(L"%ls", unitext.str());
		return;
	}

	Bool fromObserver = !player->isPlayerActive();
	Bool amIObserver = !ThePlayerList->getLocalPlayer()->isPlayerActive();
	Bool canSeeChat = (amIObserver || !fromObserver) && !TheGameInfo->getConstSlot(playerID)->isMuted();

	if ( ((1<<m_localSlot) & msg->getPlayerMask() ) && canSeeChat  )
	{
		RGBColor rgb;
		// FFA mode: a colored chat line would tie the sender's name to their color
		rgb.setFromInt(TheGameInfo->isSlotAnonymous(playerID) ? GameMakeColor(255, 255, 255, 255)
			: GameMakeColorReadable(player->getPlayerColor()));
#if defined(GENERALS_ONLINE)
		TheInGameUI->messageColor(true, &rgb, UnicodeString(L"%ls"), unitext.str());
#else
		TheInGameUI->messageColor(&rgb, L"%ls", unitext.str());
#endif

		// feedback for received chat messages in-game
		AudioEventRTS audioEvent("GUICommunicatorIncoming");
		TheAudio->addAudioEvent(&audioEvent);
	}
}

void ConnectionManager::processFile(NetFileCommandMsg *msg)
{
#ifdef DEBUG_LOGGING
	UnicodeString log;
	UnicodeString uFilename;
	uFilename.translate(msg->getPortableFilename());
	log.format(L"Saw file transfer: '%s' of %d bytes from %d", uFilename.str(), msg->getFileLength(), msg->getPlayerID());
	DEBUG_LOG(("%ls", log.str()));
#endif

	AsciiString realFileName = msg->getRealFilename();
	if (realFileName.isEmpty())
	{
		// TheSuperHackers @security slurmlord 18/06/2025 As the file name/path from the NetFileCommandMsg failed to normalize,
		// in other words is bogus and points outside of the approved target directory, avoid an arbitrary file overwrite vulnerability
		// by simply returning and let the transfer time out.
		DEBUG_LOG(("Got a file name transferred that failed to normalize: '%s'!", msg->getPortableFilename().str()));
		return;
	}

	// TheSuperHackers @security bobtista 06/11/2025 Validate file extension to prevent arbitrary file types
	if (!hasValidTransferFileExtension(realFileName))
	{
		DEBUG_LOG(("File '%s' has invalid extension for transfer operations.", realFileName.str()));
		return;
	}

	if (TheFileSystem->doesFileExist(realFileName.str()))
	{
		DEBUG_LOG(("File exists already!"));
		//return;
	}

	UnsignedByte *buf = msg->getFileData();
	Int len = msg->getFileLength();

	// uncompress Targas
#ifdef COMPRESS_TARGAS
	Bool deleteBuf = FALSE;
	if (msg->getPortableFilename().endsWith(".tga") && CompressionManager::isDataCompressed(buf, len))
	{
		Int uncompLen = CompressionManager::getUncompressedSize(buf, len);
		UnsignedByte *uncompBuffer = NEW UnsignedByte[uncompLen];
		Int actualLen = CompressionManager::decompressData(buf, len, uncompBuffer, uncompLen);
		if (actualLen == uncompLen)
		{
			DEBUG_LOG(("Uncompressed Targa after map transfer"));
			deleteBuf = TRUE;
			buf = uncompBuffer;
			len = uncompLen;
		}
		else
		{
			DEBUG_LOG(("Failed to uncompress Targa after map transfer"));
			delete[] uncompBuffer; // failed to decompress, so just use the source
		}
	}
#endif // COMPRESS_TARGAS

	// TheSuperHackers @security bobtista 12/02/2026 Validate file content in memory before writing to disk
	if (!hasValidTransferFileContent(realFileName, buf, len))
	{
		DEBUG_LOG(("File '%s' failed content validation. Transfer aborted.", realFileName.str()));
#ifdef COMPRESS_TARGAS
		if (deleteBuf)
		{
			delete[] buf;
			buf = nullptr;
		}
#endif // COMPRESS_TARGAS
		return;
	}

	File *fp = TheFileSystem->openFile(realFileName.str(), File::CREATE | File::BINARY | File::WRITE);
	if (fp)
	{
		fp->write(buf, len);
		fp->close();
		fp = nullptr;
		DEBUG_LOG(("Wrote %d bytes to file %s!", len, realFileName.str()));

	}
	else
	{
		DEBUG_LOG(("Cannot open file!"));
	}

	DEBUG_LOG(("ConnectionManager::processFile() - sending a NetFileProgressCommandMsg"));

	Int commandID = msg->getID();
	Int newProgress = 100;

	s_fileProgressMap[m_localSlot][commandID] = newProgress;

	Int progressMask = 0xff ^ (1 << m_localSlot);
	NetFileProgressCommandMsg *progressMsg = newInstance(NetFileProgressCommandMsg);
	progressMsg->setPlayerID(m_localSlot);
	progressMsg->setID(0);
	if (DoesCommandRequireACommandID(progressMsg->getNetCommandType()))
	{
		progressMsg->setID(GenerateNextCommandID());
	}
	progressMsg->setFileID(commandID);
	progressMsg->setProgress(newProgress);
	sendLocalCommand(progressMsg, progressMask);
	processFileProgress(progressMsg);
	progressMsg->detach();

#ifdef COMPRESS_TARGAS
	if (deleteBuf)
	{
		delete[] buf;
		buf = nullptr;
	}
#endif // COMPRESS_TARGAS
}

void ConnectionManager::processFileAnnounce(NetFileAnnounceCommandMsg *msg)
{
	DEBUG_LOG(("ConnectionManager::processFileAnnounce() - expecting '%s' (%s) in command %d", msg->getPortableFilename().str(), msg->getRealFilename().str(), msg->getFileID()));
	s_fileCommandMap[msg->getFileID()] = msg->getRealFilename();
	s_fileRecipientMaskMap[msg->getFileID()] = msg->getPlayerMask();
	for (Int i=0; i<MAX_SLOTS; ++i)
	{
		if ( (1<<i) & msg->getPlayerMask() )
		{
			s_fileProgressMap[i][msg->getFileID()] = 0;
		}
		else
		{
			s_fileProgressMap[i][msg->getFileID()] = 100; // they don't need to get it, so they're already done.
		}
	}
}

void ConnectionManager::processFileProgress(NetFileProgressCommandMsg *msg)
{
	DEBUG_LOG(("ConnectionManager::processFileProgress() - command %d is at %d%%",
		msg->getFileID(), msg->getProgress()));

	const UnsignedInt playerID = msg->getPlayerID();
	if (playerID >= MAX_SLOTS) {
		return;
	}
	const UnsignedShort fileID = msg->getFileID();
	const Int oldProgress = s_fileProgressMap[playerID][fileID];
	s_fileProgressMap[playerID][fileID] = max(oldProgress, msg->getProgress());
}

void ConnectionManager::processProgress( NetProgressCommandMsg *msg )
{
	TheGameLogic->processProgress(msg->getPlayerID(), msg->getPercentage());
}

void ConnectionManager::processLoadComplete( NetCommandMsg *msg )
{
	TheGameLogic->processProgressComplete(msg->getPlayerID());
}

void ConnectionManager::processTimeOutGameStart( NetCommandMsg *msg )
{
	TheGameLogic->timeOutGameStart();
}

/**
 * Another client has sent us the command count for a new frame.
 */
void ConnectionManager::processFrameInfo(NetFrameCommandMsg *msg) {
	//stupid frame info, why don't you process yourself?

	const UnsignedInt playerID = msg->getPlayerID();

	if (playerID < MAX_SLOTS) {
		if (m_frameData[playerID] != nullptr) {
//			DEBUG_LOG(("ConnectionManager::processFrameInfo - player %d, frame %d, command count %d, received on frame %d", playerID, msg->getExecutionFrame(), msg->getCommandCount(), TheGameLogic->getFrame()));
			m_frameData[playerID]->setFrameCommandCount(msg->getExecutionFrame(), msg->getCommandCount());
		}
	}
}

/**
 * We just got a stage 1 ack from someone.  So we should remove it from the connection that sent it so
 * it doesn't keep resending it.
 */
void ConnectionManager::processAckStage1(NetCommandMsg *msg) {
#if defined(RTS_DEBUG)
	Bool doDebug = (msg->getNetCommandType() == NETCOMMANDTYPE_DISCONNECTFRAME) ? TRUE : FALSE;
#endif

	const UnsignedInt playerID = msg->getPlayerID();
	NetCommandRef *ref = nullptr;

#if defined(RTS_DEBUG)
	if (doDebug == TRUE) {
		DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::processAck - processing ack for command %d from player %d", ((NetAckStage1CommandMsg *)msg)->getCommandID(), playerID));
	}
#endif

	if (playerID < MAX_SLOTS) {
		if (m_connections[playerID] != nullptr) {
			ref = m_connections[playerID]->processAck(msg);
		}
	} else {
		DEBUG_CRASH(("ConnectionManager::processAck - %d is an invalid player number", playerID));
	}

	if (ref != nullptr) {
		if (ref->getCommand()->getNetCommandType() == NETCOMMANDTYPE_FRAMEINFO) {
			m_frameMetrics.processLatencyResponse(((NetFrameCommandMsg *)(ref->getCommand()))->getExecutionFrame());
		}

		deleteInstance(ref);
		ref = nullptr;
	}
}

/**
 * We just got a stage 2 ack from someone.  So remove it from the pending commands list so it doesn't
 * get sent in the case of a new packet router.
 */
void ConnectionManager::processAckStage2(NetCommandMsg *msg) {
	UnsignedShort commandID = 0;
	UnsignedByte playerID = 0;
	if (msg->getNetCommandType() == NETCOMMANDTYPE_ACKSTAGE2) {
		commandID = ((NetAckStage2CommandMsg *)msg)->getCommandID();
		playerID = ((NetAckStage2CommandMsg *)msg)->getOriginalPlayerID();
	} else if (msg->getNetCommandType() == NETCOMMANDTYPE_ACKBOTH) {
		commandID = ((NetAckBothCommandMsg *)msg)->getCommandID();
		playerID = ((NetAckBothCommandMsg *)msg)->getOriginalPlayerID();
	} else {
		return;
	}

	NetCommandRef *ref = m_pendingCommands->findMessage(commandID, playerID);
	if (ref != nullptr) {
		//DEBUG_LOG(("ConnectionManager::processAckStage2 - removing command %d from the pending commands list.", commandID));
		DEBUG_ASSERTCRASH((m_localSlot == playerID), ("Found a command in the pending commands list that wasn't originated by the local player"));
		m_pendingCommands->removeMessage(ref);
		deleteInstance(ref);
		ref = nullptr;
	} else {
		//DEBUG_LOG(("ConnectionManager::processAckStage2 - Couldn't find command %d from player %d in the pending commands list.", commandID, playerID));
	}

	ref = m_relayedCommands->findMessage(commandID, playerID);
	if (ref != nullptr) {
		//DEBUG_LOG(("ConnectionManager::processAckStage2 - found command ID %d from player %d in the relayed commands list.", commandID, playerID));
		UnsignedByte prevRelay = ref->getRelay();
		UnsignedByte relay = prevRelay & ~(1 << msg->getPlayerID());
		//DEBUG_LOG(("ConnectionManager::processAckStage2 - relay was %d and is now %d", relay, prevRelay));
		if (relay == 0) {
			//DEBUG_LOG(("ConnectionManager::processAckStage2 - relay is 0, removing command from the relayed commands list."));
			m_relayedCommands->removeMessage(ref);
			NetAckStage2CommandMsg *ackmsg = newInstance(NetAckStage2CommandMsg)(ref->getCommand());
			sendLocalCommand(ackmsg, 1 << ackmsg->getOriginalPlayerID());
			deleteInstance(ref);
			ref = nullptr;

			ackmsg->detach();
			ackmsg = nullptr;
		} else {
			ref->setRelay(relay);
		}
	}
}

/**
 * We just got a "both" ack from someone.  So process it as both a stage 1 and stage 2 ack.
 */
void ConnectionManager::processAck(NetCommandMsg *msg) {
	if ((msg->getNetCommandType() == NETCOMMANDTYPE_ACKSTAGE1) || (msg->getNetCommandType() == NETCOMMANDTYPE_ACKBOTH)) {
		processAckStage1(msg);
	}
	if ((msg->getNetCommandType() == NETCOMMANDTYPE_ACKSTAGE2) || (msg->getNetCommandType() == NETCOMMANDTYPE_ACKBOTH)) {
		processAckStage2(msg);
	}
}

/**
 * A player has just left our game. Delete their connection and frame data manager.
 * return codes are:
 * PLAYERLEAVECODE_UNKNOWN - player didn't have a valid slot number.
 * PLAYERLEAVECODE_CLIENT - someone in the game that wasn't us or the packet router.
 * PLAYERLEAVECODE_LOCAL - We are leaving the game, we could also be the packet router.
 * PLAYERLEAVECODE_PACKETROUTER - The packet router left the game.
 *
 * If we are leaving and are also the packet router, it will return the PLAYERLEAVECODE_LOCAL return code.
 */
PlayerLeaveCode ConnectionManager::processPlayerLeave(NetPlayerLeaveCommandMsg *msg) {
	UnsignedByte playerID = msg->getLeavingPlayerID();
	if ((playerID != m_localSlot) && (m_connections[playerID] != nullptr)) {
		DEBUG_LOG(("ConnectionManager::processPlayerLeave() - setQuitting() on player %d on frame %d", playerID, TheGameLogic->getFrame()));
		m_connections[playerID]->setQuitting();
	}
	DEBUG_ASSERTCRASH(m_frameData[playerID]->getIsQuitting() == FALSE, ("Player %d is already quitting", playerID));
	if ((playerID != m_localSlot) && (m_frameData[playerID] != nullptr) && (m_frameData[playerID]->getIsQuitting() == FALSE)) {
		DEBUG_LOG(("ConnectionManager::processPlayerLeave - setQuitFrame on player %d for frame %d", playerID, TheGameLogic->getFrame()+1));
		m_frameData[playerID]->setQuitFrame(TheGameLogic->getFrame() + FRAMES_TO_KEEP + 1);
	}

	if (playerID == m_localSlot)
	{
		// we're leaving, so mark our connections and frame datas to go away.
		for (Int i=0; i<MAX_SLOTS; ++i)
		{
			if (m_connections[i])
			{
				m_connections[i]->clearCommandsExceptFrom(m_localSlot);
				m_connections[i]->setQuitting();
			}
		}
	}

	PlayerLeaveCode code = disconnectPlayer(playerID);
	DEBUG_LOG(("ConnectionManager::processPlayerLeave() - just disconnected player %d with ret code %d", playerID, code));
	if (code == PLAYERLEAVECODE_PACKETROUTER)
		resendPendingCommands();

	PopulateInGameDiplomacyPopup();
	return code;
}

UnsignedInt ConnectionManager::getPacketRouterFallbackSlot(Int packetRouterNumber) {
	if ((packetRouterNumber >= 0) && (packetRouterNumber < MAX_SLOTS)) {
		return m_packetRouterFallback[packetRouterNumber];
	}
	return MAX_SLOTS;
}

UnsignedInt ConnectionManager::getPacketRouterSlot() {
	return m_packetRouterSlot;
}

Bool ConnectionManager::areAllQueuesEmpty() {
	Bool retval = TRUE;
	for (Int i = 0; (i < MAX_SLOTS) && retval; ++i) {
		if (m_connections[i] != nullptr) {
			if (m_connections[i]->isQueueEmpty() == FALSE) {
				//DEBUG_LOG(("ConnectionManager::areAllQueuesEmpty() - m_connections[%d] is not empty", i));
				//m_connections[i]->debugPrintCommands();
				retval = FALSE;
			}
		}
	}

	return retval;
}

Bool ConnectionManager::canILeave() {
	return areAllQueuesEmpty();
}

/**
 * The local player is leaving. Tell the local player as well as the other players
 * to remove this player at the specified frame.
 */
void ConnectionManager::handleLocalPlayerLeaving(UnsignedInt frame) {
	NetPlayerLeaveCommandMsg *msg = newInstance(NetPlayerLeaveCommandMsg);

	msg->setLeavingPlayerID(m_localSlot);
	msg->setExecutionFrame(frame);
	if (DoesCommandRequireACommandID(msg->getNetCommandType())) {
		msg->setID(GenerateNextCommandID());
	}
	msg->setPlayerID(m_localSlot);

	DEBUG_LOG(("ConnectionManager::handleLocalPlayerLeaving - Local player leaving on frame %d", frame));
	DEBUG_ASSERTCRASH(m_packetRouterSlot >= 0, ("ConnectionManager::handleLocalPlayerLeaving, packet router is %d, illegal value.", m_packetRouterSlot));

	sendLocalCommand(msg);

	msg->detach();
}

/**
 * We just got a message that needs to be ack'd, so ack it!
 */
void ConnectionManager::ackCommand(NetCommandRef *ref, UnsignedInt localSlot) {
	NetCommandMsg *msg = ref->getCommand();
	NetCommandMsg *ackmsg;
	UnsignedShort commandID;
	UnsignedByte originalPlayerID;
	UnsignedByte sendRelay = 0;

	// Make send relay a bitmask for the connections that the relay will actually be sent to. This is
	// necessary to determine whether or not we have to wait to send a stage 2 ack.
	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if (((m_connections[i] != nullptr) && (m_connections[i]->isQuitting() == FALSE))) {
			sendRelay = sendRelay | (1 << i);
		}
	}

#if defined(RTS_DEBUG)
	Bool doDebug = (msg->getNetCommandType() == NETCOMMANDTYPE_DISCONNECTFRAME) ? TRUE : FALSE;
#endif

	sendRelay = sendRelay & ref->getRelay();
	if (sendRelay == 0) {
		NetAckBothCommandMsg *bothmsg = newInstance(NetAckBothCommandMsg)(ref->getCommand());
		ackmsg = bothmsg;
		commandID = bothmsg->getCommandID();
		originalPlayerID = bothmsg->getOriginalPlayerID();
#if defined(RTS_DEBUG)
		if (doDebug) {
			DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::ackCommand - doing ack both for command %d from player %d", bothmsg->getCommandID(), bothmsg->getOriginalPlayerID()));
		}
#endif
	} else {
		NetAckStage1CommandMsg *stage1msg = newInstance(NetAckStage1CommandMsg)(ref->getCommand());
		ackmsg = stage1msg;
		commandID = stage1msg->getCommandID();
		originalPlayerID = stage1msg->getOriginalPlayerID();
#if defined(RTS_DEBUG)
		if (doDebug) {
			DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::ackCommand - doing ack stage 1 for command %d from player %d", stage1msg->getCommandID(), stage1msg->getOriginalPlayerID()));
		}
#endif
	}

	ackmsg->setPlayerID(localSlot); // Tell the player who this ack is coming from.

	if (CommandRequiresDirectSend(msg) && CommandRequiresAck(msg)) {
		// Send this ack directly back to the sending player, don't go through the packet router.
		if (msg->getPlayerID() < MAX_SLOTS) {
			if (m_connections[msg->getPlayerID()] != nullptr) {
				m_connections[msg->getPlayerID()]->sendNetCommandMsg(ackmsg, 1 << msg->getPlayerID());
			}
		}
	} else {
		// The local connection may be the packet router, in that case, the connection would be null.  So do something about it!
		if ((m_packetRouterSlot >= 0) && (m_packetRouterSlot < MAX_SLOTS)) {
			if (m_connections[m_packetRouterSlot] != nullptr) {
//				DEBUG_LOG(("ConnectionManager::ackCommand - acking command %d from player %d to packet router.", commandID, m_packetRouterSlot));
				m_connections[m_packetRouterSlot]->sendNetCommandMsg(ackmsg, 1 << m_packetRouterSlot);
			} else if (m_localSlot == m_packetRouterSlot) {
				// we are the packet router, send the ack to the player that sent the command.
				if (msg->getPlayerID() < MAX_SLOTS) {
					if (m_connections[msg->getPlayerID()] != nullptr) {
//						DEBUG_LOG(("ConnectionManager::ackCommand - acking command %d from player %d directly to player.", commandID, msg->getPlayerID()));
						m_connections[msg->getPlayerID()]->sendNetCommandMsg(ackmsg, 1 << msg->getPlayerID());
					} else {
	//					DEBUG_CRASH(("Connection to player is null"));
					}
				} else {
					DEBUG_CRASH(("Command sent by an invalid player ID."));
				}
			} else {
				DEBUG_CRASH(("Connection to packet router is null"));
			}
		} else {
			DEBUG_CRASH(("I don't know who the packet router is."));
		}
	}

	ackmsg->detach();
}

/**
 * This is where we relay a command from one client to others (including ourselves).
 * This should only be done by the current packet router.
 */
void ConnectionManager::sendRemoteCommand(NetCommandRef *msg) {
	UnsignedByte actualRelay = 0;
	if (msg->getCommand() == nullptr) {
		return;
	}

	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::sendRemoteCommand - sending net command %d of type %s from player %d, relay is 0x%x",
		msg->getCommand()->getID(), GetNetCommandTypeAsString(msg->getCommand()->getNetCommandType()), msg->getCommand()->getPlayerID(), msg->getRelay()));

	const UnsignedByte relay = msg->getRelay();
	const UnsignedInt playerID = msg->getCommand()->getPlayerID();
	FrameDataManager *frameDataMgr = playerID < MAX_SLOTS ? m_frameData[playerID] : nullptr;
	if ((relay & (1 << m_localSlot)) && (frameDataMgr != nullptr)) {
		if (IsCommandSynchronized(msg->getCommand()->getNetCommandType())) {
			DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::sendRemoteCommand - adding net command of type %s to player %d for frame %d", GetNetCommandTypeAsString(msg->getCommand()->getNetCommandType()), msg->getCommand()->getPlayerID(), msg->getCommand()->getExecutionFrame()));
			frameDataMgr->addNetCommandMsg(msg->getCommand());
		}
	}

	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if ((relay & (1 << i)) && ((m_connections[i] != nullptr) && (m_connections[i]->isQuitting() == FALSE))) {
			DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::sendRemoteCommand - relaying command %d to player %d", msg->getCommand()->getID(), i));
			m_connections[i]->sendNetCommandMsg(msg->getCommand(), 1 << i);
			actualRelay = actualRelay | (1 << i);
		}
	}

	if ((actualRelay != 0) && (CommandRequiresAck(msg->getCommand()) == TRUE)) {
		NetCommandRef *ref = m_relayedCommands->addMessage(msg->getCommand());
		if (ref != nullptr) {
			ref->setRelay(actualRelay);
			//DEBUG_LOG(("ConnectionManager::sendRemoteCommand - command %d added to relayed commands with relay %d", msg->getCommand()->getID(), ref->getRelay()));
		}
	}

	// Do some metrics to find the minimum packet arrival cushion.
	if (IsCommandSynchronized(msg->getCommand()->getNetCommandType())) {
//		DEBUG_LOG(("ConnectionManager::sendRemoteCommand - about to call allCommandsReady"));
		if (allCommandsReady(msg->getCommand()->getExecutionFrame(), TRUE)) {
			UnsignedInt cushion = msg->getCommand()->getExecutionFrame() - TheGameLogic->getFrame();
			if ((cushion < m_smallestPacketArrivalCushion) || (m_smallestPacketArrivalCushion == -1)) {
				m_smallestPacketArrivalCushion = cushion;
			}
			m_frameMetrics.addCushion(cushion);
//			DEBUG_LOG(("Adding %d to cushion for frame %d", cushion, msg->getCommand()->getExecutionFrame()));
		}
	}
}

/**
 * ConnectionManager::update
 * Update the connections. Tell them to do the receive and send.  Also relay
 * commands to their final destinations as necessary.
 */
void ConnectionManager::update(Bool isInGame) {
//
// 1. do this
// 2. do that
// 3. do something else
// 4. blow something up
// 5. bust some cap
//

	if ((m_localAddr == 0) || (m_localPort == 0)) {
		// we don't have a local address or port yet, this is bad.
		DEBUG_ASSERTCRASH((m_localAddr != 0) && (m_localPort != 0), ("ConnectionManager doesn't have a local address."));
		return;
	}

	m_transport->doRecv();

	if (isInGame) {
		m_disconnectManager->update(this);
	}

	// take the packets from the transport, break them up into commands, and give them to the appropriate connections.
	doRelay();

	// send any necessary keep-alive packets.
	doKeepAlive();

	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if (m_connections[i] != nullptr) {
			/*
			if (m_connections[i]->isQueueEmpty() == FALSE) {
//				DEBUG_LOG(("ConnectionManager::update - calling doSend on connection %d", i));
			}
			*/

			m_connections[i]->doSend();

			if (m_connections[i]->isQuitting() && m_connections[i]->isQueueEmpty())
			{
				DEBUG_LOG(("ConnectionManager::update - deleting connection for slot %d", i));
				deleteInstance(m_connections[i]);
				m_connections[i] = nullptr;
			}
		}

		if ((m_frameData[i] != nullptr) && (m_frameData[i]->getIsQuitting() == TRUE)) {
			if (m_frameData[i]->getQuitFrame() == TheGameLogic->getFrame()) {
				DEBUG_LOG(("ConnectionManager::update - deleting frame data for slot %d on quitting frame %d", i, m_frameData[i]->getQuitFrame()));
				deleteInstance(m_frameData[i]);
				m_frameData[i] = nullptr;
			}
		}
	}

	m_transport->doSend();
}

void ConnectionManager::updateRunAhead(Int oldRunAhead, Int frameRate, Bool didSelfSlug, Int nextExecutionFrame) {
	static time_t lasttimesent = 0;
	time_t curTime = timeGetTime();

	if ((lasttimesent == 0) || ((curTime - lasttimesent) > TheGlobalData->m_networkRunAheadMetricsTime)) {
		if (m_localSlot == m_packetRouterSlot) {
			// We are the packet router, time to compute a new run ahead for this game.
			m_latencyAverages[m_localSlot] = getReportedRunAheadLatency();

			// since we are now using the display frame rate rather than the logic frame rate to get our average FPS,
			// it doesn't make sense to send the desired logic frame rate if we "slugged" ourself.
//			if (didSelfSlug) {
//				m_fpsAverages[m_localSlot] = frameRate;
//			} else {
			m_fpsAverages[m_localSlot] = m_frameMetrics.getAverageFPS();
			//			}
			if (didSelfSlug) {
				//DEBUG_LOG(("ConnectionManager::updateRunAhead - local player run ahead metrics, fps = %d, actual fps = %d, latency = %f, didSelfSlug = true", m_fpsAverages[m_localSlot], m_frameMetrics.getAverageFPS(), m_latencyAverages[m_localSlot]));
			}
			else {
				//DEBUG_LOG(("ConnectionManager::updateRunAhead - local player run ahead metrics, fps = %d, latency = %f, didSelfSlug = false", m_fpsAverages[m_localSlot], m_latencyAverages[m_localSlot]));
			}
			Int minFps;
			Int minFpsPlayer;
			getMinimumFps(minFps, minFpsPlayer);
			DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::updateRunAhead - max latency = %f, min fps = %d, min fps player = %d old FPS = %d", getMaximumLatency(), minFps, minFpsPlayer, frameRate));
			if ((minFps >= ((frameRate * 9) / 10)) && (minFps < frameRate)) {
				// if the minimum fps is within 10% of the desired framerate, then keep the current minimum fps.
				minFps = frameRate;
			}

			// TheSuperHackers @info this clamps the logic time scale fps in network games
			minFps = clamp<Int>(MIN_LOGIC_FRAMES, minFps, TheNetwork->getFrameRate());
			DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::updateRunAhead - minFps after adjustment is %d", minFps));

			// TheSuperHackers @bugfix Mauller 21/08/2025 calculate the runahead so it always follows the latency
			// The runahead should always be rounded up to the next integer value to prevent variations in latency from causing stutter
			// The network slack pushes the runahead up to the next value when the latency is within the slack percentage of the current runahead

			Real configuredSlack = (Real)TheGlobalData->m_networkRunAheadSlack / 100.0f;

			Real effectiveSlack = configuredSlack;

#if defined(GENERALS_ONLINE)
			if (TheNGMPGame != nullptr)
			{
				ServiceConfig& serviceConf = NGMP_OnlineServicesManager::GetInstance()->GetServiceConfig();
				if (serviceConf.ibra_ra_tweaks)
				{
                    // dynamic slack based on jitter
                    NetworkMesh* pMesh = NGMP_OnlineServicesManager::GetNetworkMesh();
                    if (pMesh != nullptr)
                    {
                        // 1) Current max latency (RTT)
                        int maxLatMs = pMesh->getMaximumLatency();

                        // 2) Compute worst-case jitter (max - min) across recent history
                        int jitterMs = 0;

                        auto& connections = pMesh->GetAllConnections();
                        for (auto& kvPair : connections)
                        {
                            PlayerConnection& conn = kvPair.second;

                            if (conn.m_vecLatencyHistory.size() > 1)
                            {
                                int minL = INT_MAX;
                                int maxL = 0;

                                for (int l : conn.m_vecLatencyHistory)
                                {
                                    if (l < minL) minL = l;
                                    if (l > maxL) maxL = l;
                                }

                                int span = maxL - minL;
                                if (span > jitterMs)
                                {
                                    jitterMs = span;
                                }
                            }
                        }

                        // 3) Convert jitter to a 0?1+ ratio relative to latency
                        Real jitterRatio = 0.0f;
                        if (maxLatMs > 0)
                        {
                            jitterRatio = (Real)jitterMs / (Real)maxLatMs;
                        }

                        // 4) Map jitter ratio into a slack range based on latency
                        //    Lower latency: tighter slack
                        //    Higher latency: allow more slack to hide jitter
                        Real minSlack = serviceConf.ibra_minslack_default;
                        Real maxSlack = serviceConf.ibra_maxslack_default;

                        if (maxLatMs > 300)
                        {
                            // At high RTT, allow more headroom
                            minSlack = serviceConf.ibra_minslack_greaterthan300ms;
                            maxSlack = serviceConf.ibra_maxslack_greaterthan300ms;
                        }
                        else if (maxLatMs > 200)
                        {
                            // Medium-high latency (200?300 ms)
                            minSlack = serviceConf.ibra_minslack_greaterthan200ms;
                            maxSlack = serviceConf.ibra_maxslack_greaterthan200ms;
                        }

                        // Clamp jitterRatio to [0,1] when mapping
                        if (jitterRatio < 0.0f) jitterRatio = 0.0f;
                        if (jitterRatio > 1.0f) jitterRatio = 1.0f;

                        Real dynamicSlack = minSlack + (maxSlack - minSlack) * jitterRatio;

                        // ignore service slack and use our own dynamic slack
                        effectiveSlack = dynamicSlack;
                    }
				}
			}
#endif

			const Real runAheadSlackScale = 1.0f + effectiveSlack;

			//NetworkLog(ELogVerbosity::LOG_DEBUG, "RA CALC: %f * %f * %f = %d", getMaximumLatency(), runAheadSlackScale, (Real)minFps, (int)ceilf(getMaximumLatency() * runAheadSlackScale * (Real)minFps));
			Int newRunAhead = ceilf(getMaximumLatency() * runAheadSlackScale * (Real)minFps);

			// TheSuperHackers @info if the runahead goes below 3 logic frames it can start to introduce stutter
			// We also limit the upper range of the runahead to prevent it getting out of hand
			Int minRunAheadForClamp = MIN_RUNAHEAD;

			newRunAhead = clamp<Int>(minRunAheadForClamp, newRunAhead, MAX_FRAMES_AHEAD / 2);

			// During resume-from-replay catchup Network::update()
			// drops the realtime frame gate, so the only thing bounding how fast we
			// replay is lockstep: a frame advances once every peer's commands for it have
			// arrived. Throughput is (frames in flight) / (packet send interval), and
			// processRunAheadCommand derives that interval from runAhead and frameRate.
			// The values negotiated above are tuned for realtime play and are hostile
			// here (a low-latency LAN bottoms out at MIN_RUNAHEAD, barely 2x realtime),
			// so pin a deep pipeline and a short send interval instead. The lead-in
			// (last seconds before handoff) falls through to the normal negotiation so
			// run-ahead and frame rate re-converge before control is handed back.
			const Bool pinCatchupRates = TheRecorder
				&& TheRecorder->isResumeCatchupMode()
				&& !TheRecorder->isResumeCatchupLeadIn();
			if (pinCatchupRates) {
				newRunAhead = CATCHUP_RUNAHEAD;
				minFps      = CATCHUP_FRAME_RATE;
				m_lastSentRunAhead = 0;
				m_runAheadLowerTicks = 0;
			} else if (!NET_LEGACY_TIMING) {
				// Hysteresis: go up at once,
				// come down only after the lower value has held for NET_RUNAHEAD_DECAY_TICKS
				// metrics ticks, then all the way to it. Without this a link that hovers
				// around a frame boundary flips the whole game's window every metrics tick;
				// with a slower decay a transient stall's inflated samples cost everyone
				// input lag for minutes.
				if (m_lastSentRunAhead > 0) {
					if (newRunAhead < m_lastSentRunAhead) {
						if (++m_runAheadLowerTicks >= NET_RUNAHEAD_DECAY_TICKS) {
							m_runAheadLowerTicks = 0;
						} else {
							newRunAhead = m_lastSentRunAhead;
						}
					} else {
						m_runAheadLowerTicks = 0;
					}
				}
				m_lastSentRunAhead = newRunAhead;
			}

			NetRunAheadCommandMsg* msg = newInstance(NetRunAheadCommandMsg);
			msg->setPlayerID(m_localSlot);
			if (DoesCommandRequireACommandID(msg->getNetCommandType())) {
				msg->setID(GenerateNextCommandID());
			}

			// needs to be set to the greater of getExecutionFrame and TheGameLogic->getFrame() + oldRunAhead
			// This prevents the case of...
			// run ahead starts at 30
			// run ahead changes to 10 at frame 31 (the command was created on frame 1)
			// run ahead changes to 10 at frame 56 (the command was created on frame 46)
			// notice that 56 is within the previous run ahead of 30 which has triggered
			// the frame command count being set for frames 1 through 60 since run ahead
			// didn't change for the first time till frame 31.  This creates an extra command
			// for frame 56 that isn't accounted for in the frame command count that is sent
			// out in the NetFrameCommandMsg.  sheesh.
			if (nextExecutionFrame > (TheGameLogic->getFrame() + oldRunAhead)) {
				msg->setExecutionFrame(nextExecutionFrame);
			}
			else {
				msg->setExecutionFrame(TheGameLogic->getFrame() + oldRunAhead);
			}

#if defined(GENERALS_ONLINE) // provide instant responsiveness if there are no remote human players
			if (TheNGMPGame != nullptr)
			{
				NetworkMesh* pMesh = NGMP_OnlineServicesManager::GetNetworkMesh();
				if (pMesh != nullptr)
				{
					if (pMesh->GetAllConnections().size() == 0)
					{
						newRunAhead = 0;
					}
				}
			}
#endif

			msg->setRunAhead(newRunAhead);
			msg->setFrameRate(minFps);
			//DEBUG_LOG(("ConnectionManager::updateRunAhead - new run ahead = %d, new frame rate = %d, execution frame %d", newRunAhead, minFps, msg->getExecutionFrame()));
			sendLocalCommand(msg, 0xff ^ (1 << minFpsPlayer)); // Send the packet to everyone but the lowest FPS player.

			NetRunAheadCommandMsg* msg2 = newInstance(NetRunAheadCommandMsg);
			msg2->setPlayerID(m_localSlot);
			if (DoesCommandRequireACommandID(msg2->getNetCommandType())) {
				/*
				 * Ok there needs to be a big friggin comment about this change...
				 * What happens is that the two run ahead commands get sent to different players
				 * using different command ID's.  So player 1 has the run ahead command as command x
				 * and player 2 has the command as command x+1.  This is all good except when it comes
				 * to players being disconnected.  With the new disconnect scheme player 1 could potentially
				 * send his run ahead command to player 2 (or the other way around) to let player 2 catch
				 * up to him.  So if player 2 has his run ahead command as x+1 and now he gets player 1's
				 * command list with the run ahead command listed as command x, he won't see them as being
				 * the same command and will now think he has two different run ahead commands for that frame
				 * and thus his command list will have an extra command and he will never be able to recover.
				 * So to fix this we have to use the same command ID for both run ahead commands.  That way
				 * when the commands are copied places for the disconnect screen they will be seen as the
				 * same command, and all will be good.
				 */
				 //				msg2->setID(GenerateNextCommandID());
				msg2->setID(msg->getID());
			}
			if (nextExecutionFrame > (TheGameLogic->getFrame() + oldRunAhead)) {
				msg2->setExecutionFrame(nextExecutionFrame);
			}
			else {
				msg2->setExecutionFrame(TheGameLogic->getFrame() + oldRunAhead);
			}

			// Let the player with the slowest FPS run a little faster than the other computers...
			// just in case they are able to.  Then we might be able to run the game faster which would be good.
			// During catchup every peer must derive the SAME packet send interval, so the
			// slowest-player nudge and the network frame-rate cap are skipped.
			Int newMinFps = minFps;
			if (!pinCatchupRates) {
				newMinFps = (minFps * 11) / 10;
				if (newMinFps == minFps) {
					newMinFps = minFps + 1;
				}
				if (newMinFps > TheNetwork->getFrameRate()) {
					newMinFps = TheNetwork->getFrameRate(); // Cap FPS to network frame rate.
				}
			}
			msg2->setRunAhead(newRunAhead);
			msg2->setFrameRate(newMinFps);

			sendLocalCommand(msg2, 1 << minFpsPlayer);

			msg->detach();
			msg2->detach();
		}
		else if (m_packetRouterSlot != -1) {
			// We are not the packet router, send our metrics info to the packet router.
			NetRunAheadMetricsCommandMsg* msg = newInstance(NetRunAheadMetricsCommandMsg);
			msg->setPlayerID(m_localSlot);
			if (DoesCommandRequireACommandID(msg->getNetCommandType())) {
				msg->setID(GenerateNextCommandID());
			}
			// Reported in the retail "average" field: a jitter-aware value on purpose,
			// so an old packet router simply sees a slightly higher average.
			msg->setAverageLatency(getReportedRunAheadLatency());

			// see above for explanation.
//			if (didSelfSlug) {
//				msg->setAverageFps(frameRate);
//			} else {
			msg->setAverageFps(m_frameMetrics.getAverageFPS());
			//			}
			if (didSelfSlug) {
				//DEBUG_LOG(("ConnectionManager::updateRunAhead - average latency = %f, average fps = %d, actual fps = %d, didSelfSlug = true", m_frameMetrics.getAverageLatency(), m_frameMetrics.getAverageFPS(), m_frameMetrics.getAverageFPS()));
			}
			else {
				//DEBUG_LOG(("ConnectionManager::updateRunAhead - average latency = %f, average fps = %d, didSelfSlug = false", m_frameMetrics.getAverageLatency(), m_frameMetrics.getAverageFPS()));
			}

			if (m_packetRouterSlot != -1)
			{
				Connection* connection = m_connections[m_packetRouterSlot];
				if (connection != nullptr)
				{
					connection->sendNetCommandMsg(msg, 1 << m_packetRouterSlot);
				}
			}
			msg->detach();
		}
		lasttimesent = curTime;
	}
}

Real ConnectionManager::getMaximumLatency()
{
	int latencyLogicModel = 0;

	if (TheNGMPGame != nullptr)
	{
		ServiceConfig& serviceConf = NGMP_OnlineServicesManager::GetInstance()->GetServiceConfig();
		latencyLogicModel = serviceConf.network_latency_logic_model;
		// 0 = original
		// 1 = pick highest between original and Valve latency (current)
		// 2 = pick highest between original and Valve latency (historic)
		// 3 = use Valve latency (current)
		// 4 = use Valve latency (historic)
		// 5 = pick highest between original and Valve latency (historic 95th percentile)
	}

	Real maxLatency = 0.0f;

	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if (isPlayerConnected(i) && m_latencyAverages[i] > maxLatency) {
			maxLatency = m_latencyAverages[i];
		}
	}


	if (latencyLogicModel == 0)
	{
		return maxLatency;
	}
	else if (latencyLogicModel == 1)
	{
		NetworkMesh* pMesh = NGMP_OnlineServicesManager::GetNetworkMesh();

		if (pMesh != nullptr)
		{
			Real maxGOLatency = (pMesh->getMaximumLatency() / 1000.f);
			return maxLatency > maxGOLatency ? maxLatency : maxGOLatency;
		}
		else
		{
			return maxLatency;
		}
	}
	else if (latencyLogicModel == 2)
	{
		NetworkMesh* pMesh = NGMP_OnlineServicesManager::GetNetworkMesh();
		if (pMesh != nullptr)
		{
			Real maxGOLatency = (pMesh->getMaximumHistoricalLatency() / 1000.f);
			return maxLatency > maxGOLatency ? maxLatency : maxGOLatency;
		}
		else
		{
			return maxLatency;
		}
	}
	else if (latencyLogicModel == 3)
	{
		NetworkMesh* pMesh = NGMP_OnlineServicesManager::GetNetworkMesh();

		if (pMesh != nullptr)
		{
			Real maxGOLatency = (pMesh->getMaximumLatency() / 1000.f);
			return maxGOLatency;
		}
		else
		{
			return maxLatency;
		}
	}
	else if (latencyLogicModel == 4)
	{
		NetworkMesh* pMesh = NGMP_OnlineServicesManager::GetNetworkMesh();
		if (pMesh != nullptr)
		{
			Real maxGOLatency = (pMesh->getMaximumHistoricalLatency() / 1000.f);
			return maxGOLatency;
		}
		else
		{
			return maxLatency;
		}
	}
	else if (latencyLogicModel == 5)
	{
		NetworkMesh* pMesh = NGMP_OnlineServicesManager::GetNetworkMesh();
		if (pMesh != nullptr)
		{
			Real maxGOLatency = (pMesh->getMaximumPercentileHistoricalLatency(95) / 1000.f);
			return maxLatency > maxGOLatency ? maxLatency : maxGOLatency;
		}
		else
		{
			return maxLatency;
		}
	}

	return maxLatency;
}

void ConnectionManager::getMinimumFps(Int &minFps, Int &minFpsPlayer) {
	minFps = -1;
	minFpsPlayer = -1;
//	DEBUG_LOG_RAW(("ConnectionManager::getMinimumFps -"));
	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if ((m_connections[i] != nullptr) || (i == m_localSlot)) {
//			DEBUG_LOG_RAW((" %d: %d,", i, m_fpsAverages[i]));
			if (m_fpsAverages[i] != -1) {
				if ((minFps == -1) || (m_fpsAverages[i] < minFps)) {
					minFps = m_fpsAverages[i];
					minFpsPlayer = i;
				}
			}
		}
	}
//	DEBUG_LOG_RAW(("\n"));
}

UnsignedInt ConnectionManager::getMinimumCushion() {
	return m_frameMetrics.getMinimumCushion();
}

/**
 * The commands for the given frame are all ready, time to send out our command count for that frame.
 */
void ConnectionManager::processFrameTick(UnsignedInt frame) {
	if ((m_frameData[m_localSlot] == nullptr) || (m_frameData[m_localSlot]->getIsQuitting() == TRUE)) {
		// if the local frame data stuff is null, we must be leaving the game.
		return;
	}
	UnsignedShort commandCount = m_frameData[m_localSlot]->getCommandCount(frame);
	NetFrameCommandMsg *msg = newInstance(NetFrameCommandMsg);
	msg->setExecutionFrame(frame);
	msg->setCommandCount(commandCount);
	if (DoesCommandRequireACommandID(msg->getNetCommandType())) {
		msg->setID(GenerateNextCommandID());
	}
	msg->setPlayerID(m_localSlot);

	// This count is final: Network::processCommand only ticks a frame once
	// the execution frame has moved past it, and new local commands always
	// land on the execution frame. Everything above this is still being
	// filled and must never be served as a count (sendSingleFrameToPlayer).
	if (frame > m_lastFrameTicked) {
		m_lastFrameTicked = frame;
	}

	m_frameMetrics.doPerFrameMetrics(frame);

	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::processFrameTick - sending frame info for frame %d, ID %d, command count %d", frame, msg->getID(), commandCount));

	sendLocalCommand(msg, 0xff & ~(1 << m_localSlot));

	msg->detach();
}

/**
 * Set the local address.
 */
void ConnectionManager::setLocalAddress(UnsignedInt ip, UnsignedInt port) {
	DEBUG_LOG(("ConnectionManager::setLocalAddress() - local address is %X:%d", ip, port));
	m_localAddr = ip;
	m_localPort = port;
}

/**
 * Initialize the transport object
 */
void ConnectionManager::initTransport() {
	DEBUG_ASSERTCRASH((m_transport == nullptr), ("m_transport already exists when trying to init it."));
	DEBUG_LOG(("ConnectionManager::initTransport - Initializing Transport"));

	delete m_transport;

	// Online and LAN run different
	// transports under the same lockstep code: the GeneralsOnline mesh delivers
	// reliably and in order, UDPTransport does not. Say which one we got, because
	// a stall means very different things on each and the logs are otherwise
	// silent about it.
	Bool reliableTransport = FALSE;
#if defined(GENERALS_ONLINE)
	// support lan + our new transport
	if (TheLAN == nullptr)
	{
		m_transport = new NextGenTransport;
		reliableTransport = TRUE;
	}
	else
	{
		m_transport = new UDPTransport;
	}
#else
	m_transport = new UDPTransport;
#endif
	ReleaseLog("NETTRANSPORT %s", reliableTransport ? "reliable/ordered" : "datagram");
	m_transport->reset();
	m_transport->init(m_localAddr, m_localPort);
}

/**
 * This is where the commands from the local client are sent to the other clients in
 * the game.  This is also where the local commands are put into the frame data for
 * future execution.
 */
void ConnectionManager::sendLocalGameMessage(GameMessage *msg, UnsignedInt frame) {
	UnsignedShort currentID = 0;
	if (DoesCommandRequireACommandID(NETCOMMANDTYPE_GAMECOMMAND)) {
		currentID = GenerateNextCommandID();
	}

	NetCommandMsg *netmsg = newInstance(NetGameCommandMsg)(msg);
	netmsg->setExecutionFrame(frame);
	netmsg->setPlayerID(m_localSlot);
	netmsg->setID(currentID);

	sendLocalCommand(netmsg);

	netmsg->detach();
}

/**
 * This is a NetCommandMsg that originated on the local computer. Send this to everyone specified
 * in the relay field.  Commands sent in this way go through the packet router.
 */
void ConnectionManager::sendLocalCommand(NetCommandMsg *msg, UnsignedByte relay /* = 0xff by default*/) {
	if (CommandRequiresDirectSend(msg) || (m_packetRouterSlot < 0) || (m_packetRouterSlot >= MAX_SLOTS) || (m_connections[m_packetRouterSlot] == nullptr)) {
		sendLocalCommandDirect(msg, relay);
		return;
	}
	msg->attach();

	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::sendLocalCommand - sending net command %d of type %s", msg->getID(),
		GetNetCommandTypeAsString(msg->getNetCommandType())));

	if (relay & (1 << m_localSlot)) {
		DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::sendLocalCommand - adding net command of type %s to player %d for frame %d", GetNetCommandTypeAsString(msg->getNetCommandType()), msg->getPlayerID(), msg->getExecutionFrame()));
		m_frameData[m_localSlot]->addNetCommandMsg(msg);
	}

	// Send the packet to everyone else
	if (m_localSlot == m_packetRouterSlot) {
		// I am the packet router, I need to send this packet to everyone individually.
		for (Int i = 0; i < MAX_SLOTS; ++i) {
			// Send it to all open connections.
			if (((m_connections[i] != nullptr) && (m_connections[i]->isQuitting() == FALSE)) && (relay & (1 << i))) {
				// Set the relay mask to only go to this player so he knows not to relay it to anyone else.
				UnsignedByte temprelay = 1 << i;
				m_connections[i]->sendNetCommandMsg(msg, temprelay); // This will create a new copy of netmsg for this connection.
			}
		}
	} else {
		// Send the command to everyone else via the packet router.
		UnsignedByte temprelay = relay & ~(1 << m_localSlot);	// Tell the packet router to relay the message to everyone but myself.
														// Hopefully the packet router is smart enough to not send it
														// to slots that are not in the game.

		m_connections[m_packetRouterSlot]->sendNetCommandMsg(msg, temprelay); // This will create a new copy of netmsg for this connection.

		if (CommandRequiresAck(msg)) {
			NetCommandRef *ref = m_pendingCommands->addMessage(msg);
			//DEBUG_LOG(("ConnectionManager::sendLocalCommand - added command %d to pending commands list.", msg->getID()));
			if (ref != nullptr) {
				ref->setRelay(temprelay);
			}
		}
	}

	msg->detach(); // detach from the command msg.
}

/**
 * This is a NetCommandMsg that originated on the local computer.  Send this to everyone specified
 * in the relay field.  Commands sent in this way do not go through the packet router.
 */
void ConnectionManager::sendLocalCommandDirect(NetCommandMsg *msg, UnsignedByte relay) {
	msg->attach();

	if (((relay & (1 << m_localSlot)) != 0) && (m_frameData[m_localSlot] != nullptr)) {
		if (IsCommandSynchronized(msg->getNetCommandType()) == TRUE) {
			DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::sendLocalCommandDirect - adding net command of type %s to player %d for frame %d", GetNetCommandTypeAsString(msg->getNetCommandType()), msg->getPlayerID(), msg->getExecutionFrame()));
			m_frameData[m_localSlot]->addNetCommandMsg(msg);
		}
	}

	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if ((relay & (1 << i)) != 0) {
			if ((m_connections[i] != nullptr) && (m_connections[i]->isQuitting() == FALSE)) {
				UnsignedByte temprelay = 1 << i;
				m_connections[i]->sendNetCommandMsg(msg, temprelay);
				DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::sendLocalCommandDirect - Sending direct command %d of type %s to player %d", msg->getID(), GetNetCommandTypeAsString(msg->getNetCommandType()), i));
			}
		}
	}

	msg->detach();
}

Int commandsReadyDebugSpewage = 0;

/**
 * Returns true if all the commands for the given frame are ready to be executed.
 */
Bool ConnectionManager::allCommandsReady(UnsignedInt frame, Bool justTesting /* = FALSE */) {
	Bool retval = TRUE;
	FrameDataReturnType frameRetVal = FRAMEDATA_NOTREADY;
//	retval = FALSE;  // ****for testing purposes only!!!!!!****
	Int i = 0;
	for (; (i < MAX_SLOTS) && retval; ++i) {
		if ((m_frameData[i] != nullptr) && (m_frameData[i]->getIsQuitting() == FALSE)) {
/*
			if (!(m_frameData[i]->allCommandsReady(frame, (frame != commandsReadyDebugSpewage) && (justTesting == FALSE)))) {
				if ((frame != commandsReadyDebugSpewage) && (justTesting == FALSE)) {
					DEBUG_LOG(("ConnectionManager::allCommandsReady, frame %d player %d not ready.", frame, i));
					commandsReadyDebugSpewage = frame;
				}
				retval = FALSE;
			} else {
//				DEBUG_LOG(("ConnectionManager::allCommandsReady, frame %d player %d is ready.", frame, i));
			}
*/

			const UnsignedInt heldBefore = m_frameData[i]->getCommandCount(frame);
			const UnsignedInt announcedBefore = m_frameData[i]->getFrameCommandCount(frame);
			frameRetVal = m_frameData[i]->allCommandsReady(frame, (frame != commandsReadyDebugSpewage) && (justTesting == FALSE));
			if (frameRetVal == FRAMEDATA_NOTREADY) {
				retval = FALSE;
			} else if (frameRetVal == FRAMEDATA_RESEND) {
				// Wipe only the slot whose
				// data disagreed with its announced count (FrameData::allCommandsReady
				// already cleared its own list) and ask that player for it again. The
				// retail loop below this cleared the frame for EVERY remote slot, which
				// threw away consistent data from players who had nothing to do with it
				// and widened the window in which a re-delivered frame info could make
				// the frame execute short of its commands.
				ReleaseLog("NETRESEND frame=%u slot=%d inconsistent: held %u commands, announced %u",
					frame, i, heldBefore, announcedBefore);
				m_frameData[i]->resetFrame(frame, FALSE);
				requestFrameDataResend(i, frame, "frame data inconsistent");
				retval = FALSE;
			}
		}
	}

	if ((retval == TRUE) && (justTesting == FALSE)) {
		m_disconnectManager->allCommandsReady(TheGameLogic->getFrame(), this);
		retval = m_disconnectManager->allowedToContinue(); // allow the disconnect manager to keep us on this frame
																											// in case we are waiting for a new packet router or something.
	}

	return retval;
}

void ConnectionManager::handleAllCommandsReady()
{
	m_disconnectManager->allCommandsReady(TheGameLogic->getFrame(), this, FALSE);
}


/**
 * Only call this after making sure that all the commands are there for this frame.
 * After calling this the commands for this frame will be removed from the connection.
 *
 * BGC - To account for the case where the host disconnects without sending the
 *       same commands to all players, we now have to keep around the last 'run ahead'
 *       frames so we can potentially send those commands to the other players in the
 *       game so they can catch up.
 */
NetCommandList *ConnectionManager::getFrameCommandList(UnsignedInt frame)
{
	NetCommandList *retlist = newInstance(NetCommandList);
	retlist->init();

	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if (m_frameData[i] != nullptr) {
			retlist->appendList(m_frameData[i]->getFrameCommandList(frame));
			if (frame > FRAMES_TO_KEEP) {
				m_frameData[i]->resetFrame(frame - FRAMES_TO_KEEP);	// After getting the commands for that frame from this
													// FrameDataManager object, we need to tell it that we're
													// done with the messages for that frame.
				DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("getFrameCommandList - called reset frame on player %d for frame %d", i, frame - FRAMES_TO_KEEP));
			}
		}
	}

	return retlist; // retlist deallocated by calling function.
}

/**
 * The latency this machine reports
 * into the run-ahead negotiation.
 *
 * Run-ahead used to be sized from the MEAN round-trip latency, which is blind to
 * jitter: a link averaging 80ms with 300ms spikes got a window sized for 80ms and
 * stalled on every spike. FrameMetrics::getRunAheadLatency reports a high
 * percentile of the history instead, capped so one retry-inflated sample cannot
 * buy the whole game a second of input lag. It is carried in the retail "average"
 * field on purpose, so an old packet router simply sees a slightly higher average
 * and the wire format is unchanged.
 *
 * GeneralsOnline has its own jitter allowance: when the service config turns on
 * the run-ahead tweaks, updateRunAhead widens the slack multiplier from jitter
 * measured on the NGMP mesh. Reporting a jitter-inflated latency as well would
 * count the same jitter twice, so in that case the mean is reported and GO's
 * mechanism is left to do the work alone.
 */
Real ConnectionManager::getReportedRunAheadLatency() {
	if (isMeshJitterSlackActive()) {
		return m_frameMetrics.getAverageLatency();
	}
	return m_frameMetrics.getRunAheadLatency((Real)m_frameGroupingMs / 1000.0f);
}

// The replay rebuilt the game with every player who started it. Those who have left since
// are not coming back, and the lockstep must not wait on them.
void NetRequestMismatchResync(Int goodSlot) {
#if defined(GENERALS_ONLINE)
	NGMP_OnlineServices_LobbyInterface *pLobby = NGMP_OnlineServicesManager::GetInstance() != nullptr
		? NGMP_OnlineServicesManager::GetInterface<NGMP_OnlineServices_LobbyInterface>() : nullptr;
	if ((TheNGMPGame == nullptr) || (pLobby == nullptr)) {
		return;
	}
	NGMPGameSlot *pSlot = ((goodSlot >= 0) && (goodSlot < MAX_SLOTS)) ? (NGMPGameSlot *)TheNGMPGame->getSlot(goodSlot) : nullptr;
	pLobby->RequestResync(pSlot != nullptr ? pSlot->m_userID : -1);
#endif
}

static Bool s_rejoinExpectedCRCKnown = FALSE;
static UnsignedInt s_rejoinExpectedCRC = 0;
void NetSetRejoinExpectedCRC(Bool known, UnsignedInt crc) { s_rejoinExpectedCRCKnown = known; s_rejoinExpectedCRC = crc; }
Bool NetTakeRejoinExpectedCRC(UnsignedInt &crc) {
	const Bool known = s_rejoinExpectedCRCKnown;
	crc = s_rejoinExpectedCRC;
	s_rejoinExpectedCRCKnown = FALSE;
	return known;
}

// The player is about to rebuild their game from a replay that ends on the frame before
// this one. Whatever they had already sent for the frames still to run is not in that replay,
// so nobody may run it: every player forgets it, and the rebuilt client supplies those frames
// again (empty) through the usual resend request.
void ConnectionManager::dropFrameDataFrom(Int slot, UnsignedInt frame) {
	if ((slot < 0) || (slot >= MAX_SLOTS) || (slot == (Int)m_localSlot) || (m_frameData[slot] == nullptr)) {
		return;
	}
	for (UnsignedInt f = frame; f <= frame + MAX_FRAMES_AHEAD; ++f) {
		m_frameData[slot]->resetFrame(f, FALSE);
	}
	ReleaseLog("REJOIN dropped slot=%d frame data from frame=%u", slot, frame);
}

Bool ConnectionManager::onRejoinLive() {
#if defined(GENERALS_ONLINE)
	NGMP_OnlineServices_LobbyInterface *pLobby = NGMP_OnlineServicesManager::GetInstance() != nullptr
		? NGMP_OnlineServicesManager::GetInterface<NGMP_OnlineServices_LobbyInterface>() : nullptr;
	if ((TheNGMPGame == nullptr) || (pLobby == nullptr)) {
		return TRUE;
	}
	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if ((i == (Int)m_localSlot) || (m_connections[i] == nullptr)) {
			continue;
		}
		NGMPGameSlot *pSlot = (NGMPGameSlot *)TheNGMPGame->getSlot(i);
		if ((pSlot == nullptr) || !pLobby->IsLobbyMember(pSlot->m_userID)) {
			ReleaseLog("REJOIN slot=%d left before we came back, not waiting on it", i);
			disconnectPlayer(i);
		}
	}
	ReleaseLog("REJOIN live at frame=%u router=%d", TheGameLogic->getFrame(), m_packetRouterSlot);

	// The players holding the match sent the CRC of their game on this frame. Ours must be
	// the same before anyone plays on.
	UnsignedInt expectedCRC = 0;
	Bool matches = TRUE;
	if (NetTakeRejoinExpectedCRC(expectedCRC)) {
		const UnsignedInt myCRC = TheGameLogic->getCRC(CRC_RECALC);
		matches = (myCRC == expectedCRC);
		ReleaseLog("REJOIN state check frame=%u mine=%8.8X theirs=%8.8X %s", TheGameLogic->getFrame(), myCRC, expectedCRC, matches ? "MATCH" : "MISMATCH");
	}
	pLobby->UpdateCurrentLobby_RejoinDone(matches);
	return matches;
#else
	return TRUE;
#endif
}

Bool ConnectionManager::isMeshJitterSlackActive() {
#if defined(GENERALS_ONLINE)
	if (TheNGMPGame == nullptr) {
		return FALSE;
	}
	if (NGMP_OnlineServicesManager::GetInstance() == nullptr) {
		return FALSE;
	}
	ServiceConfig& serviceConf = NGMP_OnlineServicesManager::GetInstance()->GetServiceConfig();
	return serviceConf.ibra_ra_tweaks && (NGMP_OnlineServicesManager::GetNetworkMesh() != nullptr);
#else
	return FALSE;
#endif
}

void ConnectionManager::setFrameGrouping(time_t frameGrouping) {
	// Remember the negotiated send
	// interval: FrameMetrics needs it to tell jitter from packet batching.
	m_frameGroupingMs = (Int)frameGrouping;

	// Since we are the packet router, we should send more packets per second since we
	// may become the latency bottleneck for sending packets from one player to the next.
	// This is probably ok since the packet router should have the fastest connection of all
	// the players in the game.

	NetworkLog(ELogVerbosity::LOG_DEBUG, "ConnectionManager::setFrameGrouping Frame grouping is %d, is packet router %d", frameGrouping, m_localSlot == m_packetRouterSlot);

	if (m_localSlot == m_packetRouterSlot) {
		frameGrouping = frameGrouping / 2;
	}
	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if (m_connections[i] != nullptr) {
			m_connections[i]->setFrameGrouping(frameGrouping);
		}
	}
}

/*
void ConnectionManager::determineRouterFallbackPlan() {
	memset(m_packetRouterFallback, 0, sizeof(m_packetRouterFallback));
	Int curnum = 1;
	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if (m_connections[i] != nullptr) {
			m_packetRouterFallback[i] = curnum;
			if (curnum == 1) {
				m_packetRouterSlot = i;
			}
			++curnum;
		}
	}
}
*/

void ConnectionManager::doKeepAlive() {
	static Int nextIndex = 0;
	static time_t startTime = 0;

	time_t curTime = timeGetTime();

	if (startTime == 0) {
		startTime = curTime;
		return;
	}

	time_t numSeconds = (curTime - startTime) / 1000;

	while ((nextIndex <= numSeconds) && (nextIndex < MAX_SLOTS)) {
//		DEBUG_LOG(("ConnectionManager::doKeepAlive - trying to send keep alive message to player %d", nextIndex));
		if (m_connections[nextIndex] != nullptr) {
			NetKeepAliveCommandMsg *msg = newInstance(NetKeepAliveCommandMsg);
			msg->setPlayerID(m_localSlot);
			if (DoesCommandRequireACommandID(msg->getNetCommandType()) == TRUE) {
				msg->setID(GenerateNextCommandID());
			}
//			DEBUG_LOG(("ConnectionManager::doKeepAlive - sending keep alive message to player %d", nextIndex));
			sendLocalCommandDirect(msg, 1 << nextIndex);
			msg->detach();
		}
		++nextIndex;
	}
	if (nextIndex == MAX_SLOTS) {
		nextIndex = 0;
		startTime = curTime;
	}
}

PlayerLeaveCode ConnectionManager::disconnectPlayer(Int slot) {
	// Need to do the deletion of the slot's connection and frame data here.
	PlayerLeaveCode retval = PLAYERLEAVECODE_CLIENT;
	DEBUG_LOG(("ConnectionManager::disconnectPlayer - disconnecting slot %d on frame %d", slot, TheGameLogic->getFrame()));

	if ((slot < 0) || (slot >= MAX_SLOTS)) {
		return PLAYERLEAVECODE_UNKNOWN;
	}

	if (TheGameInfo)
	{
		GameSlot *gSlot = TheGameInfo->getSlot( slot );
		if (gSlot && !gSlot->lastFrameInGame())
		{
			DEBUG_LOG(("ConnectionManager::disconnectPlayer(%d) - slot is last in the game on frame %d",
				slot, TheGameLogic->getFrame()));
			gSlot->setLastFrameInGame(TheGameLogic->getFrame());
		}
	}

	UnicodeString unicodeName;
	unicodeName = getPlayerName(slot);
	if (!unicodeName.isEmpty() && m_connections[slot]) {
		TheInGameUI->message("Network:PlayerLeftGame", unicodeName.str());

		// People are boneheads. Also play a sound
		static AudioEventRTS leftGameSound("GUIMessageReceived");
		TheAudio->addAudioEvent(&leftGameSound);
	}

	if ((m_frameData[slot] != nullptr) && (m_frameData[slot]->getIsQuitting() == FALSE)) {
		DEBUG_LOG(("ConnectionManager::disconnectPlayer - deleting player %d frame data", slot));
		deleteInstance(m_frameData[slot]);
		m_frameData[slot] = nullptr;
	}

	if (m_connections[slot] != nullptr && !m_connections[slot]->isQuitting()) {
		DEBUG_LOG(("ConnectionManager::disconnectPlayer - deleting player %d connection", slot));
		deleteInstance(m_connections[slot]);
		m_connections[slot] = nullptr;
	}

	// Forget the departed peer's
	// telemetry too, so NETSTAT stops naming a slot nobody is waiting on any more.
	// The rest of this player's state that feeds the lockstep (m_latencyAverages,
	// m_fpsAverages) is already gated on the connection being live.
	m_netStats.stallOn[slot] = 0;

//	if (playerID == m_localSlot) {
//		TheMessageStream->appendMessage(GameMessage::MSG_CLEAR_GAME_DATA);
//	}

	if (slot == m_packetRouterSlot) {
		Int index = 0;
		while ((index < MAX_SLOTS) && (m_packetRouterFallback[index] != m_packetRouterSlot)) {
			++index;
		}
		++index;
		if (index < MAX_SLOTS) {
			m_packetRouterSlot = m_packetRouterFallback[index];
		} else {
			DEBUG_LOG(("ConnectionManager::disconnectPlayer - packet router had no valid fallback, defaulting to local slot %d", m_localSlot));
			m_packetRouterSlot = m_localSlot;
		}
		DEBUG_LOG(("Packet router left.  New packet router is slot %d", m_packetRouterSlot));
		retval = PLAYERLEAVECODE_PACKETROUTER;
	}
	if (m_localSlot == slot) {
		DEBUG_LOG(("Disconnecting self"));
		retval = PLAYERLEAVECODE_LOCAL;
	}

	// Take the player out of the fallback plan
	Int fallbackindex = 0;
	while ((fallbackindex < MAX_SLOTS) && (m_packetRouterFallback[fallbackindex] != slot)) {
		++fallbackindex;
	}

	for (Int i = fallbackindex; i < MAX_SLOTS-1; ++i) {
		m_packetRouterFallback[i] = m_packetRouterFallback[i+1];
	}
	m_packetRouterFallback[MAX_SLOTS-1] = -1;

	return retval;
}

#if defined(GENERALS_ONLINE)
PlayerLeaveCode ConnectionManager::disconnectPlayer(int64_t userID)
{
	// The mesh tells us a peer's transport closed. Nothing acts on it here (see
	// the commented-out body), so at least record it: in-game it is the first
	// sign that the lockstep is about to stall on that slot.
	ReleaseLog("GO mesh: transport to user %lld closed at frame %u (no lockstep action)",
		(long long)userID, TheGameLogic ? TheGameLogic->getFrame() : 0u);
	return PLAYERLEAVECODE_UNKNOWN;
// 	if (TheNGMPGame != nullptr)
// 	{
// 		for (int slot = 0; slot < MAX_SLOTS; ++slot)
// 		{
// 			NGMPGameSlot* pSlot = (NGMPGameSlot*)TheNGMPGame->getSlot(slot);
// 			if (pSlot)
// 			{
// 				if (pSlot->m_userID == userID)
// 				{
// 					return disconnectPlayer(slot);
// 				}
// 			}
// 		}
// 	}
// 
// 	return PLAYERLEAVECODE_UNKNOWN;
}
#endif

void ConnectionManager::quitGame() {
#if defined(GENERALS_ONLINE)
	// Online, quitting from the disconnect screen keeps the seat: the others are told nothing, so they see a lost
	// connection, stay held on this player, and can take them back through a rejoin until their timer or vote drops them.
	const Bool bKeepSeat = TheNGMPGame != nullptr;
	if (bKeepSeat) {
		ReleaseLog("DISCONNECT quit from the disconnect screen at frame=%u: seat kept for a rejoin, no disconnect sent", TheGameLogic->getFrame());
	}
#else
	const Bool bKeepSeat = FALSE;
#endif
	if (!bKeepSeat) {
		// Need to do the NetDisconnectPlayerCommandMsg creation and sending here.
		NetDisconnectPlayerCommandMsg *disconnectMsg = newInstance(NetDisconnectPlayerCommandMsg);
		disconnectMsg->setDisconnectSlot(m_localSlot);
		disconnectMsg->setDisconnectFrame(TheGameLogic->getFrame());
		disconnectMsg->setPlayerID(m_localSlot);
		if (DoesCommandRequireACommandID(disconnectMsg->getNetCommandType())) {
			disconnectMsg->setID(GenerateNextCommandID());
		}
		//DEBUG_LOG(("ConnectionManager::disconnectLocalPlayer - about to send disconnect command"));
		sendLocalCommandDirect(disconnectMsg, 0xff ^ (1 << m_localSlot));

		//DEBUG_LOG(("ConnectionManager::disconnectLocalPlayer - about to flush connections"));
		flushConnections(); // need to do this so our packet actually gets sent before the connections are deleted.
		//DEBUG_LOG(("ConnectionManager::disconnectLocalPlayer - done flushing connections"));

		disconnectMsg->detach();
	}

#if RTS_GENERALS
	// if we get here, we hit Quit on the disconnect screen.  Mark everyone as having disconnected from us
	// so the online stats can give us appropriate feedback.
	if (TheGameInfo)
	{
		for (Int i = 0; i < MAX_SLOTS; ++i)
		{
			GameSlot *gSlot = TheGameInfo->getSlot( i );
			if (gSlot && !gSlot->lastFrameInGame())
			{
				gSlot->markAsDisconnected();
			}
		}
	}
#endif

	disconnectLocalPlayer();
}

void ConnectionManager::disconnectLocalPlayer() {
	// kill the frame data and the connections for all the other players.
	DEBUG_LOG(("ConnectionManager::disconnectLocalPlayer()"));
	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if (i != m_localSlot) {
			disconnectPlayer(i);
		}
	}
}

/**
 * Takes all the commands that are ready to send and sends them right now.
 */
void ConnectionManager::flushConnections() {
	// TheSuperHackers @bugfix arcticdolphin 12/10/2026 Send now, the connections are deleted right after and must not wait for their frame grouping.
	setFrameGrouping(0);

	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if (m_connections[i] != nullptr) {
//			DEBUG_LOG(("ConnectionManager::flushConnections - flushing connection to player %d", i));
			/*
			if (m_connections[i]->isQueueEmpty()) {
//				DEBUG_LOG(("ConnectionManager::flushConnections - connection queue empty"));
			}
			*/
			m_connections[i]->doSend();
		}
	}

	if (m_transport != nullptr) {
		m_transport->doSend();
	}
}

void ConnectionManager::resendPendingCommands() {
	//DEBUG_LOG(("ConnectionManager::resendPendingCommands()"));
	if (m_pendingCommands == nullptr) {
		return;
	}

	NetCommandRef *ref = m_pendingCommands->getFirstMessage();
	while (ref != nullptr) {
		//DEBUG_LOG(("ConnectionManager::resendPendingCommands - resending command %d", ref->getCommand()->getID()));
		sendLocalCommand(ref->getCommand(), ref->getRelay());
		ref = ref->getNext();
	}
}

UnsignedInt ConnectionManager::getLocalPlayerID() {
	return m_localSlot;
}

UnicodeString ConnectionManager::getPlayerName(Int playerNum) {
	UnicodeString retval;
	if( playerNum == m_localSlot ) {
		retval = m_localUser->GetName();
	}	else if (((m_connections[playerNum] != nullptr) && (m_connections[playerNum]->isQuitting() == FALSE))) {
		retval = m_connections[playerNum]->getUser()->GetName();
	}
	return retval;
}

/**
 * Take a user list and make connections and frame data manager objects for each of the players.
 * For now, this is also how we'll determine the packet router fallback plan.
 */
void ConnectionManager::parseUserList(const GameInfo *game)
{
	if (!game)
		return;

	Int i;
	Int numUsers = 0;
	m_localSlot = -1;
	DEBUG_LOG(("Local slot is %d", game->getLocalSlotNum()));
	for (i=0; i<MAX_SLOTS; ++i)
	{
		const GameSlot *slot = game->getConstSlot(i);	// badness, but since we cast right back to const, we should be ok
		if (slot->isHuman())
		{
			if (game->getLocalSlotNum() == i)
			{
				m_localSlot = i;
   			m_localUser->setName(slot->getName());
			}

			if (m_localSlot != i)
			{
				m_connections[i] = newInstance(Connection)();
				m_connections[i]->init();
				m_connections[i]->attachTransport(m_transport);
//				UnsignedShort port = (TheNAT)?TheNAT->getSlotPort(i):8088;
				UnsignedShort port = slot->getPort();
				m_connections[i]->setUser(newInstance(User)(slot->getName(), slot->getIP(), port));
				m_frameData[i] = newInstance(FrameDataManager)(FALSE);
				DEBUG_LOG(("Remote user is at %X:%d", slot->getIP(), slot->getPort()));
			}
			else
			{
				DEBUG_LOG(("Local user is %d (%X:%d)", m_localSlot, slot->getIP(), slot->getPort()));
				m_frameData[i] = newInstance(FrameDataManager)(TRUE);
			}
			m_frameData[i]->init();
			m_frameData[i]->reset();

			m_packetRouterFallback[numUsers] = i;

			++numUsers;

		}
	}
#ifdef MEMORYPOOL_DEBUG
	TheMemoryPoolFactory->debugSetInitFillerIndex(m_localSlot);
#endif

	// Move the preferred router to the front, keeping the others' order so every
	// client still agrees on who takes over when the router leaves.
	Int routerIndex;
	for (routerIndex = 1; routerIndex < numUsers; ++routerIndex) {
		if (m_packetRouterFallback[routerIndex] == s_preferredRouterSlot) {
			for (Int j = routerIndex; j > 0; --j) {
				m_packetRouterFallback[j] = m_packetRouterFallback[j - 1];
			}
			m_packetRouterFallback[0] = s_preferredRouterSlot;
			break;
		}
	}
	ReleaseLog("NETROUTER slot=%d preferred=%d humans=%d", numUsers > 0 ? m_packetRouterFallback[0] : -1, s_preferredRouterSlot, numUsers);
	s_preferredRouterSlot = -1;

	// Set the packet router slot to the first player (packet router fallback[0])
	// This fixes the issue where m_packetRouterSlot was hardcoded to 0 and never updated
	if (numUsers > 0) {
		m_packetRouterSlot = m_packetRouterFallback[0];
		DEBUG_LOG(("Packet router slot set to %d", m_packetRouterSlot));
	}

	/*
	if ( numUsers < 2 || m_localSlot == -1 )
	{
		DEBUG_CRASH(("FAILED parseUserList - network game won't work as expected"));
		return;
	}

	char * list = strdup(buf);
	char *listPtr = list;
	if (!list)
		return;

	User users[MAX_SLOTS];
	int localUser = -1;
	int i;

	for (i=0; i<MAX_SLOTS; i++)
	{
		users[i].setName("");
	}

	char *userStr, *nameStr, *addrStr, *portStr;
	AsciiString addrAsciiStr;

	char *listPos;

	DEBUG_LOG(("ConnectionManager::parseUserList - looking for local user at %d.%d.%d.%d:%d",
		PRINTF_IP_AS_4_INTS(m_localAddr),
		m_localPort));

	int numUsers = 0;
	while ( (userStr=strtok_r(listPtr, ",", &listPos)) != nullptr )
	{
		listPtr = nullptr;
		char *pos = nullptr;

		nameStr = strtok_r(userStr, "@", &pos);
		addrStr = strtok_r(nullptr, "@:", &pos);
		portStr = strtok_r(nullptr, ": ", &pos);

		if (!portStr || numUsers >= MAX_SLOTS)
		{
			DEBUG_LOG(("ConnectionManager::parseUserList - (numUsers = %d) FAILED parseUserList with list [%s]", numUsers, buf));
			return;
		}

		addrAsciiStr = addrStr;
		UnsignedInt addr = ResolveIP(addrAsciiStr);
		UnsignedInt port = atoi(portStr);

//		if ((m_localAddr != addr) || (m_localPort != port)) {
		if (loginName.compare(nameStr) != 0) {
			m_connections[numUsers] = newInstance(Connection)();
			m_connections[numUsers]->init();
			m_connections[numUsers]->attachTransport(m_transport);
			m_connections[numUsers]->setUser(newInstance(User)(nameStr, addr, port));

			m_frameData[numUsers] = newInstance(FrameDataManager)(FALSE);

			DEBUG_LOG(("ConnectionManager::parseUserList - User %d is %s", numUsers, nameStr));
		} else {
			m_localSlot = numUsers;
			m_localUser.setName(nameStr);

			DEBUG_LOG(("ConnectionManager::parseUserList - User %d is %s", numUsers, nameStr));
			DEBUG_LOG(("Local user is %d", m_localSlot));

			m_frameData[numUsers] = newInstance(FrameDataManager)(TRUE);
		}
		m_frameData[numUsers]->init();
		m_frameData[numUsers]->reset();

		m_packetRouterFallback[numUsers] = numUsers;

		numUsers++;
	}

	if (numUsers < 2 || m_localSlot == -1)
	{
		DEBUG_LOG(("ConnectionManager::parseUserList - FAILED (local user = %d, num players = %d) with list [%s]", m_localSlot, numUsers, buf));
		return;
	}

	free(list); // from the strdup above.
	list = nullptr;
	*/
}

/**
 * Return the number of incoming bytes per second averaged over 30 sec.
 */
Real ConnectionManager::getIncomingBytesPerSecond()
{
	if (m_transport)
		return m_transport->getIncomingBytesPerSecond();
	else
	  return 0.0;
}

/**
 * Return the number of incoming packets per second averaged over the last 30 sec.
 */
Real ConnectionManager::getIncomingPacketsPerSecond()
{
	if (m_transport)
		return m_transport->getIncomingPacketsPerSecond();
	else
	  return 0.0;
}

/**
 * Return the number of outgoing bytes per second averaged over the last 30 sec.
 */
Real ConnectionManager::getOutgoingBytesPerSecond()
{
	if (m_transport)
		return m_transport->getOutgoingBytesPerSecond();
	else
	  return 0.0;
}

/**
 * Return the number of outgoing packets per second averaged over the last 30 sec.
 */
Real ConnectionManager::getOutgoingPacketsPerSecond()
{
	if (m_transport) {
		return m_transport->getOutgoingPacketsPerSecond();
	} else {
	  return 0.0;
	}
}

/**
 * Return the number of bytes not from generals clients received per second averaged over the last 30 sec.
 */
Real ConnectionManager::getUnknownBytesPerSecond()
{
	if (m_transport)
		return m_transport->getUnknownBytesPerSecond();
	else
	  return 0.0;
}

/**
 * Return the number ov packets not from generals clients received per second averaged over the last 30 sec.
 */
Real ConnectionManager::getUnknownPacketsPerSecond()
{
	if (m_transport)
		return m_transport->getUnknownPacketsPerSecond();
	else
	  return 0.0;
}

/**
 * Return the smallest packet arrival cushion since this was last called.
 */
UnsignedInt ConnectionManager::getPacketArrivalCushion() {
	UnsignedInt retval = m_smallestPacketArrivalCushion;
	m_smallestPacketArrivalCushion = -1;
	return retval;
}

void ConnectionManager::sendChat(UnicodeString text, Int playerMask, UnsignedInt executionFrame)
{
	NetChatCommandMsg *msg = newInstance(NetChatCommandMsg);
	msg->setText(text);
	msg->setPlayerMask(playerMask);
	msg->setPlayerID(m_localSlot);
	msg->setID(0);
	msg->setExecutionFrame(executionFrame);
	if (DoesCommandRequireACommandID(msg->getNetCommandType()))
	{
		msg->setID(GenerateNextCommandID());
	}
	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("Chat message has ID of %d, mask of %8.8X, text of %ls", msg->getID(), msg->getPlayerMask(), msg->getText().str()));

	sendLocalCommand(msg, 0xff ^ (1 << m_localSlot));
	processChat(msg);

	msg->detach();
}

void ConnectionManager::sendDisconnectChat(UnicodeString text) {
	NetDisconnectChatCommandMsg *msg = newInstance(NetDisconnectChatCommandMsg);
	msg->setPlayerID(m_localSlot);
	if (DoesCommandRequireACommandID(msg->getNetCommandType())) {
		msg->setID(GenerateNextCommandID());
	}
	msg->setText(text);

	sendLocalCommandDirect(msg, 0xff ^ (1 << m_localSlot));
	processDisconnectChat(msg);

	msg->detach();
}

UnsignedShort ConnectionManager::sendFileAnnounce(AsciiString path, UnsignedByte playerMask)
{
	File *theFile = TheLocalFileSystem->openFile(path.str());
	if (!theFile || !theFile->size())
	{
		UnicodeString log;
		UnicodeString uPath;
		uPath.translate(path);
		log.format(L"Not sending file '%s' to %X", uPath.str(), playerMask);
		DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("%ls", log.str()));
		if (TheLAN)
			TheLAN->OnChat(L"sendFile", 0, log, LANAPI::LANCHAT_SYSTEM);
		return 0;
	}

	theFile->close();

	Int announceMask = 0xff ^ (1 << m_localSlot);
	NetFileAnnounceCommandMsg *announceMsg = newInstance(NetFileAnnounceCommandMsg);
	announceMsg->setPlayerID(m_localSlot);
	if (DoesCommandRequireACommandID(announceMsg->getNetCommandType()) == TRUE) {
		announceMsg->setID(GenerateNextCommandID());
	}
	announceMsg->setRealFilename(path);
	announceMsg->setPlayerMask(playerMask);
	UnsignedShort fileID = GenerateNextCommandID();
	announceMsg->setFileID(fileID);
	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::sendFileAnnounce() - creating announce message with ID of %d from %d to mask %X for '%s' going to %X as command %d",
		announceMsg->getID(), announceMsg->getPlayerID(), announceMask, announceMsg->getRealFilename().str(),
		announceMsg->getPlayerMask(), announceMsg->getFileID()));

	processFileAnnounce(announceMsg); // set up things for the host

	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("Sending file announce to %X", announceMask));
	sendLocalCommand(announceMsg, announceMask);
	announceMsg->detach();

	return fileID;
}

void ConnectionManager::sendFile(AsciiString path, UnsignedByte playerMask, UnsignedShort commandID)
{
	File *theFile = TheLocalFileSystem->openFile(path.str());
	if (!theFile || !theFile->size())
	{
		UnicodeString log;
		UnicodeString uPath;
		uPath.translate(path);
		log.format(L"Not sending file '%s' to %X", uPath.str(), playerMask);
		DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("%ls", log.str()));
		if (TheLAN)
			TheLAN->OnChat(L"sendFile", 0, log, LANAPI::LANCHAT_SYSTEM);
		return;
	}

	Int len = theFile->size();
	char *buf = theFile->readEntireAndClose();
	if (buf == nullptr)
	{
		DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("Not sending file '%s' to %X, it could not be read", path.str(), playerMask));
		return;
	}
	NetCommandDataChunk rawDataChunk(buf, len);

	// compress Targas
#ifdef COMPRESS_TARGAS
	char *compressedBuf = nullptr;
	Int compressedLen = path.endsWith(".tga")?CompressionManager::getMaxCompressedSize(len, CompressionManager::getPreferredCompression()):0;
	Int compressedSize = 0;
	if (compressedLen)
		compressedSize = CompressionManager::compressData(CompressionManager::getPreferredCompression(),
		buf, len, compressedBuf, compressedLen);

	if (!compressedSize)
	{
		delete[] compressedBuf;
		compressedBuf = nullptr;
	}

	NetCommandDataChunk compressedDataChunk(compressedBuf, compressedSize);
#endif // COMPRESS_TARGAS

	NetFileCommandMsg *fileMsg = newInstance(NetFileCommandMsg);
	fileMsg->setPlayerID(m_localSlot);
	fileMsg->setID(commandID);
	fileMsg->setRealFilename(path);

#ifdef COMPRESS_TARGAS
	if (compressedBuf)
	{
		DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("Compressed '%s' from %d to %d (%g%%) before transfer", path.str(), len, compressedSize,
			(Real)compressedSize/(Real)len*100.0f));
		fileMsg->setFileData(compressedDataChunk);
	}
	else
#endif // COMPRESS_TARGAS
	{
		fileMsg->setFileData(rawDataChunk);
	}

	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::sendFile() - creating file message with ID of %d for '%s' going to %X from %d, size of %d",
		fileMsg->getID(), fileMsg->getRealFilename().str(), playerMask, fileMsg->getPlayerID(), fileMsg->getFileLength()));

	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("Sending file: '%s', len %d, to %X", path.str(), len, playerMask));

	sendLocalCommand(fileMsg, playerMask);

	fileMsg->detach();
}

Int ConnectionManager::getFileTransferProgress(Int playerID, AsciiString path)
{
	FileCommandMap::iterator commandIt = s_fileCommandMap.begin();
	while (commandIt != s_fileCommandMap.end())
	{
		//DEBUG_LOG(("ConnectionManager::getFileTransferProgress(%s): looking at existing transfer of '%s'",
		//	path.str(), commandIt->second.str()));
		if (commandIt->second == path)
		{
			return s_fileProgressMap[playerID][commandIt->first];
		}
		++commandIt;
	}
	//DEBUG_LOG(("Falling back to 0, since we couldn't find the map"));
	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::getFileTransferProgress: path %s not found",path.str()));
	return 0;
}


void ConnectionManager::voteForPlayerDisconnect(Int slot) {
	if (m_disconnectManager != nullptr) {
		m_disconnectManager->voteForPlayerDisconnect(slot, this);
	}
}

Int ConnectionManager::getNumPlayers()
{
	Int retval = 0;
	for (Int i = 0; i < MAX_SLOTS; ++i)
	{
		if (isPlayerConnected(i)) {
			++retval;
		}
	}

	return retval;
}

void ConnectionManager::updateLoadProgress( Int progress )
{
	NetProgressCommandMsg *msg = newInstance(NetProgressCommandMsg);
	msg->setPercentage( progress );
	msg->setPlayerID( m_localSlot );
	if (DoesCommandRequireACommandID(msg->getNetCommandType()) == TRUE) {
		msg->setID(GenerateNextCommandID());
	}
	processProgress(msg);
	sendLocalCommand(msg, 0xff ^ (1 << m_localSlot));

	msg->detach();
}

void ConnectionManager::loadProgressComplete()
{
	NetLoadCompleteCommandMsg *msg = newInstance(NetLoadCompleteCommandMsg);
	msg->setPlayerID( m_localSlot );
	if (DoesCommandRequireACommandID(msg->getNetCommandType()) == TRUE) {
		msg->setID(GenerateNextCommandID());
	}
	processLoadComplete(msg);
	sendLocalCommand(msg, 0xff ^ (1 << m_localSlot));

	msg->detach();
}

void ConnectionManager::sendTimeOutGameStart()
{
	NetTimeOutGameStartCommandMsg *msg = newInstance(NetTimeOutGameStartCommandMsg);
	msg->setPlayerID( m_localSlot );
	if (DoesCommandRequireACommandID(msg->getNetCommandType()) == TRUE) {
		msg->setID(GenerateNextCommandID());
	}
	processTimeOutGameStart(msg);
	sendLocalCommand(msg, 0xff ^ (1 << m_localSlot));

	msg->detach();
}

Bool ConnectionManager::isPacketRouter()
{
	return m_localSlot == m_packetRouterSlot;
}

Int ConnectionManager::getAverageFPS()
{
	return m_frameMetrics.getAverageFPS();
}

Int ConnectionManager::getSlotAverageFPS(Int slot) {
	if ((slot < 0) || (slot >= MAX_SLOTS)) {
		return -1;
	}
	if ((m_packetRouterSlot != m_localSlot) && (slot == m_localSlot)) {
		// our framerate data isn't valid for other players unless we are the
		// packet router, so don't fake someone out.
		return -1;
	}
	return m_fpsAverages[slot];
}

#if defined(RTS_DEBUG)
void ConnectionManager::debugPrintConnectionCommands() {
	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::debugPrintConnectionCommands - begin commands"));
	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if (m_connections[i] != nullptr) {
			DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::debugPrintConnectionCommands - commands for connection %d", i));
			m_connections[i]->debugPrintCommands();
		}
	}
	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::debugPrintConnectionCommands - end commands"));
}
#endif

void ConnectionManager::notifyOthersOfCurrentFrame(Int frame) {
	NetDisconnectFrameCommandMsg *msg = newInstance(NetDisconnectFrameCommandMsg);

	msg->setPlayerID(m_localSlot);
	msg->setDisconnectFrame(frame);
	if (DoesCommandRequireACommandID(msg->getNetCommandType())) {
		msg->setID(GenerateNextCommandID());
	}

	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::notifyOthersOfCurrentFrame - sending disconnect frame of %d, command ID = %d", frame, msg->getID()));
	sendLocalCommandDirect(msg, 0xff ^ (1 << m_localSlot));
	NetCommandRef *ref = NEW_NETCOMMANDREF(msg);
	ref->setRelay(1 << m_localSlot);
	m_disconnectManager->processDisconnectCommand(ref, this);
	deleteInstance(ref);

	msg->detach();

	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::notifyOthersOfCurrentFrame - start screen on debug stuff"));
#if defined(RTS_DEBUG)
	debugPrintConnectionCommands();
#endif
}

void ConnectionManager::notifyOthersOfNewFrame(UnsignedInt frame) {
	NetDisconnectScreenOffCommandMsg *msg = newInstance(NetDisconnectScreenOffCommandMsg);

	msg->setPlayerID(m_localSlot);
	msg->setNewFrame(frame);
	if (DoesCommandRequireACommandID(msg->getNetCommandType())) {
		msg->setID(GenerateNextCommandID());
	}

	sendLocalCommandDirect(msg, 0xff ^ (1 << m_localSlot));
	NetCommandRef *ref = NEW_NETCOMMANDREF(msg);
	ref->setRelay(1 << m_localSlot);
	m_disconnectManager->processDisconnectCommand(ref, this);
	deleteInstance(ref);

	msg->detach();
}

void ConnectionManager::sendFrameDataToPlayer(UnsignedInt playerID, UnsignedInt startingFrame, Bool ownFramesOnly) {
	// Serve the current frame too.
	// The loop stopped one short of it, which is exactly the frame a resend
	// request asks for: allCommandsReady wipes the inconsistent frame on the
	// requester and then asks us for it, so the answer was an empty one and
	// recovery fell back entirely on the slower disconnect screen path.
	//
	// Also serve the frames inside the run-ahead window that have already been
	// generated, since the requester may have lost those too and will need them
	// the moment it catches up. The ring behind m_frameData only holds
	// FRAMES_TO_KEEP frames either side of the simulation, so clamp to that;
	// sendSingleFrameToPlayer refuses anything older on the same grounds.
	const UnsignedInt currentFrame = TheGameLogic->getFrame();
	UnsignedInt lastFrame = currentFrame;
	if (TheNetwork != NULL) {
		lastFrame += TheNetwork->getRunAhead();
	}
	if (lastFrame > (currentFrame + FRAMES_TO_KEEP)) {
		lastFrame = currentFrame + FRAMES_TO_KEEP;
	}

	// Skip straight to the oldest frame we would actually serve rather than
	// spinning through thousands of refusals; the disconnect screen can ask for a
	// frame from very early in a long match.
	UnsignedInt firstFrame = startingFrame;
	if (((Int)currentFrame - FRAMES_TO_KEEP) > (Int)firstFrame) {
		firstFrame = (UnsignedInt)((Int)currentFrame - FRAMES_TO_KEEP);
	}

	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::sendFrameDataToPlayer - sending frame data to player %d for frames %d..%d", playerID, firstFrame, lastFrame));
	for (UnsignedInt frame = firstFrame; frame <= lastFrame; ++frame) {
		sendSingleFrameToPlayer(playerID, frame, ownFramesOnly);
	}
	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::sendFrameDataToPlayer - done sending commands to player %d", playerID));
}

void ConnectionManager::sendSingleFrameToPlayer(UnsignedInt playerID, UnsignedInt frame, Bool ownFramesOnly) {
	// Compare signed. getFrame() is
	// UnsignedInt and FRAMES_TO_KEEP is 65, so for the first 65 frames of a match
	// the subtraction wrapped to nearly 2^32 and every frame looked "too far in
	// the past": every resend and every disconnect-screen re-serve was refused, so
	// a game that stalled before frame 65 could never recover and died to the
	// disconnect vote.
	if (((Int)TheGameLogic->getFrame() - FRAMES_TO_KEEP) > (Int)frame) {
		DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::sendSingleFrameToPlayer - player %d requested frame %d when we are on frame %d, this is too far in the past.", playerID, frame, TheGameLogic->getFrame()));
		return;
	}

	UnsignedByte relay = 1 << playerID;

	DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::sendFrameDataToPlayer - sending data for frame %d", frame));
	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if ((m_frameData[i] != nullptr) && (i != playerID)) { // no need to send his own commands to him.
			if (ownFramesOnly && (i != (Int)m_localSlot)) {
				continue;
			}
			// A frame whose command count
			// we have not been told yet reads back as -1 (FrameData's "unknown"), and
			// serving that as a count would poison the requester's frame data for good.
			// Frames inside the run-ahead window can legitimately be in that state, so
			// skip them and let the live stream deliver them normally.
			if (m_frameData[i]->getFrameCommandCount(frame) == (UnsignedInt)-1) {
				continue;
			}
			// Never serve our OWN frames
			// above the last one processFrameTick announced. The -1 guard above only
			// covers remote slots: the local FrameDataManager keeps its frame command
			// count equal to the commands it holds at all times, so a run-ahead frame
			// we are still filling reads as a real, final-looking count. During a
			// stall the logic frame does not advance, so every order the player gives
			// keeps landing on the same execution frame AFTER that count went out
			// with a serve. On the requester the late order then makes the frame
			// "inconsistent" (more commands than announced), the frame is wiped, the
			// stale served count lands again and the frame executes WITHOUT the
			// order: the two simulations diverge and the next CRC exchange reports a
			// mismatch. This is the 2026-10-18 1v1 (seed 1560270675, Pancake's
			// AttackObject at frame 56374 missing from Neo's replay), the 2026-10-14
			// six-player game 1802985150 (SetSelection at 3869) and the 2026-10-10
			// games that sat on "frame data inconsistent" until the vote. Frames at or
			// below m_lastFrameTicked are final; the live stream delivers the rest.
			if ((i == (Int)m_localSlot) && (frame > m_lastFrameTicked)) {
				continue;
			}
			NetCommandList *list = m_frameData[i]->getFrameCommandList(frame);
			if (list != nullptr) {
				NetCommandRef *ref = list->getFirstMessage();
				while (ref != nullptr) {
					DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::sendFrameDataToPlayer - sending command %d from player %d to player %d using relay 0x%x", ref->getCommand()->getID(), i, playerID, relay));
					sendLocalCommandDirect(ref->getCommand(), relay);
					ref = ref->getNext();
				}
			}
			UnsignedInt frameCommandCount = m_frameData[i]->getFrameCommandCount(frame);
			NetFrameCommandMsg *msg = newInstance(NetFrameCommandMsg);
			msg->setExecutionFrame(frame);
			msg->setCommandCount(frameCommandCount);
			if (DoesCommandRequireACommandID(msg->getNetCommandType())) {
				msg->setID(GenerateNextCommandID());
			}
			msg->setPlayerID(i);
			DEBUG_LOG_LEVEL(DEBUG_LEVEL_NET, ("ConnectionManager::sendFrameDataToPlayer - sending frame info from player %d to player %d for frame %d with command count %d and ID %d and relay %d", i, playerID, msg->getExecutionFrame(), msg->getCommandCount(), msg->getID(), relay));
			sendLocalCommandDirect(msg, relay);
			msg->detach();
		}
	}
}

UnsignedInt ConnectionManager::getNextPacketRouterSlot(UnsignedInt playerID) {
	Int index = 0;
	while ((index < MAX_SLOTS) && (m_packetRouterFallback[index] != playerID)) {
		++index;
	}
	++index;
	if (index < MAX_SLOTS) {
		return m_packetRouterFallback[index];
	}
	return MAX_SLOTS; // No valid next packet router; caller checks for >= MAX_SLOTS
}

/**
 * Ask for frame data that never
 * arrived.
 *
 * requestFrameDataResend only ever fired for FRAMEDATA_RESEND, a frame whose
 * command count disagrees with the count we were told to expect. A frame that
 * is merely *missing* returns FRAMEDATA_NOTREADY, and that asked for nothing at
 * all: the simulation sat on the frame until the disconnect screen's own
 * re-notify shook it loose, which does not happen until NetworkDisconnectTime +
 * NetworkDisconnectScreenNotifyTime (5s + 15s) have elapsed. That is why every
 * stall in the 2026-09-30 session was 20.1s +/- 0.3s, in both the online games
 * and the 1.6.3 one, and why their logs carry rreq=0/0 throughout: nobody ever
 * asked for the frame they were stuck on.
 *
 * The request goes to the packet router rather than to the player whose data is
 * missing. Every game command is routed through it, so it holds frame data for
 * everyone, and it is the one peer a guest exchanges traffic with continuously.
 * Asking the silent player directly means asking over the link that is already
 * failing -- which is exactly the link that stranded the data in the first
 * place.
 */
void ConnectionManager::requestMissingFrameData(UnsignedInt frame) {
	const UnsignedInt notReady = getNotReadyMask(frame);
	if (notReady == 0) {
		return;
	}

	// One ask per frame per NET_RESEND_REQUEST_REPEAT_MS. The server side of this
	// serves the whole run-ahead window, so repeating it every tick would put far
	// more on the wire than the stall it is trying to clear.
	const UnsignedInt now = timeGetTime();
	if ((m_lastResendRequestMs != 0)
			&& (m_lastResendRequestFrame == frame)
			&& ((now - m_lastResendRequestMs) < (UnsignedInt)NET_RESEND_REQUEST_REPEAT_MS)) {
		return;
	}

	Int target = m_packetRouterSlot;
	if ((target < 0) || (target >= MAX_SLOTS) || (target == (Int)m_localSlot)
			|| (m_connections[target] == nullptr)) {
		// We are the packet router, or it has gone away: no one is better placed
		// than the player we are actually waiting on, so ask them.
		Int i;
		target = -1;
		for (i = 0; i < MAX_SLOTS; ++i) {
			if (((notReady & (1 << i)) != 0) && (m_connections[i] != nullptr)) {
				target = i;
				break;
			}
		}
		if (target < 0) {
			return;
		}
	}

	m_lastResendRequestFrame = frame;
	m_lastResendRequestMs = now ? now : 1;
	requestFrameDataResend(target, frame, "frame data missing");
}

void ConnectionManager::requestFrameDataResend(Int playerID, UnsignedInt frame, const char *reason) {
	++m_netStats.resendReqTx;
	ReleaseLog("NETRESEND requesting frame=%u from slot=%d (%s)", frame, playerID, reason);
	NetFrameResendRequestCommandMsg *msg = newInstance(NetFrameResendRequestCommandMsg);
	msg->setPlayerID(m_localSlot);
	msg->setFrameToResend(frame);
	if (DoesCommandRequireACommandID(msg->getNetCommandType())) {
		msg->setID(GenerateNextCommandID());
	}

	if (isPlayerConnected(playerID) == FALSE) {
		playerID = 0;
		while ((playerID < MAX_SLOTS) && (isPlayerConnected(playerID) == FALSE)) {
			++playerID;
		}
	}

	if (playerID < MAX_SLOTS) {
		sendLocalCommandDirect(msg, 1 << playerID);
	}

	msg->detach();
}

// -----------------------------------------------------------------------------
// Lockstep health telemetry.
//
// Nothing in the lockstep layer wrote to ReleaseLog before this, so a match that
// "felt choppy" left no trace: no stall, no retry, no run-ahead change. One
// NETSTAT line every NET_STATS_INTERVAL_MS while in-game, plus a NETSTALL line
// for any single wait past NET_STALL_LOG_MS. Kept deliberately small.
//
// A stall is the simulation waiting on a peer's frame data; a hitch is the local
// main thread not turning at all. Separating the two is what tells "his link"
// apart from "his box".
// -----------------------------------------------------------------------------
// Client (input, UI, drawing) and logic update times since the last NETSTAT line.
// The frame pacer's sleep is outside both, but a vsync wait inside the draw is not.
struct NetPerfWindow {
	UnsignedInt clientMs, clientMax, clientN;
	UnsignedInt logicMs, logicMax, logicN;
};
static NetPerfWindow s_netPerf;

void NetPerfNoteClient(UnsignedInt ms) {
	s_netPerf.clientMs += ms;
	++s_netPerf.clientN;
	if (ms > s_netPerf.clientMax) {
		s_netPerf.clientMax = ms;
	}
}

void NetPerfNoteLogic(UnsignedInt ms) {
	s_netPerf.logicMs += ms;
	++s_netPerf.logicN;
	if (ms > s_netPerf.logicMax) {
		s_netPerf.logicMax = ms;
	}
}

void ConnectionManager::resetNetStats() {
	memset(&m_netStats, 0, sizeof(m_netStats));
	memset(&s_netPerf, 0, sizeof(s_netPerf));
}

void ConnectionManager::resetMatchNetStats() {
	memset(m_matchStallCount, 0, sizeof(m_matchStallCount));
	memset(m_matchStallMs, 0, sizeof(m_matchStallMs));
	memset(m_matchRetries, 0, sizeof(m_matchRetries));
	memset(m_matchRttSum, 0, sizeof(m_matchRttSum));
	memset(m_matchRttCount, 0, sizeof(m_matchRttCount));
	memset(m_matchRttMax, 0, sizeof(m_matchRttMax));
	m_matchTotalStallCount = 0;
	m_matchTotalStallMs = 0;
	memset(m_matchStallRing, 0, sizeof(m_matchStallRing));
	m_matchStallRingWrite = 0;
	m_matchStallRingCount = 0;
}

void ConnectionManager::getMatchNetSummary(MatchNetSummary &out, UnsignedInt windowMs) {
	memset(&out, 0, sizeof(out));
	out.localSlot = (Int)m_localSlot;
	out.routerSlot = (Int)m_packetRouterSlot;
	out.runAhead = m_lastStatsRunAhead;
	out.frameRate = m_lastStatsFrameRate;
	out.totalStallCount = m_matchTotalStallCount;
	out.totalStallMs = m_matchTotalStallMs;

	const UnsignedInt now = timeGetTime();
	Int i;
	for (i = 0; i < MAX_SLOTS; ++i) {
		MatchNetSlotSummary &s = out.slot[i];
		s.present = (m_frameData[i] != nullptr) || (m_matchStallCount[i] != 0) || (m_matchStallMs[i] != 0)
			|| (m_matchRetries[i] != 0) || (m_matchRttCount[i] != 0);
		s.connected = ((Int)m_localSlot == i) ? TRUE : isPlayerConnected(i);
		s.rttNowMs = (m_connections[i] != nullptr) ? m_connections[i]->getSmoothedRttMs() : -1;
		if ((s.rttNowMs <= 0) || !s.connected) {
			s.rttNowMs = -1;
		}
		s.rttAvgMs = (m_matchRttCount[i] != 0) ? (Int)(m_matchRttSum[i] / m_matchRttCount[i]) : -1;
		s.rttMaxMs = (m_matchRttCount[i] != 0) ? (Int)m_matchRttMax[i] : -1;
		s.fps = -1;
		if ((Int)m_localSlot == i) {
			s.fps = m_frameMetrics.getAverageFPS();
		} else if (((Int)m_localSlot == (Int)m_packetRouterSlot) && isPlayerConnected(i)) {
			s.fps = m_fpsAverages[i];
		}
		s.stallCount = m_matchStallCount[i];
		s.stallMs = m_matchStallMs[i];
		s.retries = m_matchRetries[i];
	}

	Int k;
	for (k = 0; k < m_matchStallRingCount; ++k) {
		const MatchStallEntry &e = m_matchStallRing[k];
		if ((now - e.endMs) > windowMs) {
			continue;
		}
		for (i = 0; i < MAX_SLOTS; ++i) {
			if (e.blameMask & (1 << i)) {
				++out.slot[i].recentStallCount;
				out.slot[i].recentStallMs += e.durationMs;
			}
		}
	}
	out.valid = TRUE;
}

UnsignedInt ConnectionManager::getNotReadyMask(UnsignedInt frame) {
	UnsignedInt mask = 0;
	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if ((m_frameData[i] != nullptr) && (m_frameData[i]->getIsQuitting() == FALSE)) {
			if (!m_frameData[i]->isFrameReady(frame)) {
				mask |= (1 << i);
			}
		}
	}
	return mask;
}

void ConnectionManager::noteStall(UnsignedInt frame, UnsignedInt durationMs, UnsignedInt notReadyMask) {
	++m_netStats.stallCount;
	m_netStats.stallMs += durationMs;
	if (durationMs > m_netStats.stallMaxMs) {
		m_netStats.stallMaxMs = durationMs;
	}
	const UnsignedInt blame = getBlameMask(notReadyMask);
	for (Int i = 0; i < MAX_SLOTS; ++i) {
		if (blame & (1 << i)) {
			++m_netStats.stallOn[i];
		}
	}
	// Whole-match counters for the score screen.
	++m_matchTotalStallCount;
	m_matchTotalStallMs += durationMs;
	for (Int j = 0; j < MAX_SLOTS; ++j) {
		if (blame & (1 << j)) {
			++m_matchStallCount[j];
			m_matchStallMs[j] += durationMs;
		}
	}
	m_matchStallRing[m_matchStallRingWrite].endMs = timeGetTime();
	m_matchStallRing[m_matchStallRingWrite].durationMs = durationMs;
	m_matchStallRing[m_matchStallRingWrite].blameMask = blame;
	m_matchStallRingWrite = (m_matchStallRingWrite + 1) % MATCH_STALL_RING_SIZE;
	if (m_matchStallRingCount < MATCH_STALL_RING_SIZE) {
		++m_matchStallRingCount;
	}
	if (durationMs >= (UnsignedInt)NET_STALL_LOG_MS) {
		const UnsignedInt now = timeGetTime();
		if ((m_lastStallLogMs == 0) || ((now - m_lastStallLogMs) >= 5000)) {
			m_lastStallLogMs = now;
			if (blame != notReadyMask) {
				ReleaseLog("NETSTALL frame=%u waited=%ums on=0x%02x router=0x%02x@%u", frame, durationMs, notReadyMask, blame, m_routerWaitFrame);
			} else {
				ReleaseLog("NETSTALL frame=%u waited=%ums on=0x%02x", frame, durationMs, notReadyMask);
			}
			// The link counters at the moment of a stall are the evidence; the
			// periodic line can be up to 10 s away from it.
			flushNetStats("stall");
		}
	}
}

void ConnectionManager::noteHitch(UnsignedInt gapMs) {
	++m_netStats.hitchCount;
	if (gapMs > m_netStats.hitchMaxMs) {
		m_netStats.hitchMaxMs = gapMs;
	}
}

void ConnectionManager::flushNetStats(const char *why) {
	if (TheGameLogic == nullptr) {
		return;
	}
	ReleaseLog("NETSTAT flush: %s", why ? why : "");
	emitNetStats(TheGameLogic->getFrame(), m_lastStatsRunAhead, m_lastStatsFrameRate);
}

void ConnectionManager::emitNetStats(UnsignedInt frame, Int runAhead, Int frameRate) {
	m_lastStatsRunAhead = runAhead;
	m_lastStatsFrameRate = frameRate;
	// links=[slot:retries+repeats/srttms ...] one entry per live connection.
	// Retries fired the retry timer: on the datagram transport the adaptive one
	// (probable loss), on the GeneralsOnline mesh the fixed NET_RETRY_RELIABLE_MS
	// (the peer is slow, nothing was lost). Repeats are the deliberate per-packet
	// frame-info redundancy on the datagram transport only, and are normal
	// whenever the round trip exceeds the send interval.
	char links[160];
	Int len = 0;
	links[0] = 0;
	Int i;
	for (i = 0; (i < MAX_SLOTS) && (len < (Int)sizeof(links) - 16); ++i) {
		if (m_connections[i] == nullptr) {
			continue;
		}
		const Int resendCount = m_connections[i]->takeResendCount();
		const Int redundantCount = m_connections[i]->takeRedundantCount();
		const Int rttMs = m_connections[i]->getSmoothedRttMs();
		len += snprintf(links + len, sizeof(links) - len, "%s%d:%d+%d/%d",
			len ? " " : "", i, resendCount, redundantCount, rttMs);
		if (resendCount > 0) {
			m_matchRetries[i] += (UnsignedInt)resendCount;
		}
		if (rttMs > 0) {
			m_matchRttSum[i] += (UnsignedInt)rttMs;
			++m_matchRttCount[i];
			if ((UnsignedInt)rttMs > m_matchRttMax[i]) {
				m_matchRttMax[i] = (UnsignedInt)rttMs;
			}
		}
	}

	// on=[slot:stalls ...] which peers we were waiting on when a stall began.
	char on[96];
	len = 0;
	on[0] = 0;
	for (i = 0; (i < MAX_SLOTS) && (len < (Int)sizeof(on) - 12); ++i) {
		if (m_netStats.stallOn[i] == 0) {
			continue;
		}
		len += snprintf(on + len, sizeof(on) - len, "%s%d:%u", len ? " " : "", i, m_netStats.stallOn[i]);
	}

	// peers=[slot:reportedms/fps ...] only the packet router knows these. The
	// lowest fps, the router's own included, is the speed the whole game runs at
	// (getMinimumFps), so this names the PC that is holding everyone back.
	char peers[192];
	len = 0;
	peers[0] = 0;
	if (m_localSlot == m_packetRouterSlot) {
		for (i = 0; (i < MAX_SLOTS) && (len < (Int)sizeof(peers) - 20); ++i) {
			if ((i != (Int)m_localSlot) && !isPlayerConnected(i)) {
				continue;
			}
			len += snprintf(peers + len, sizeof(peers) - len, "%s%d:%d/%d", len ? " " : "", i,
				(Int)(m_latencyAverages[i] * 1000.0f), m_fpsAverages[i]);
		}
	}

	// client=avg/maxms logic=avg/maxms: where this PC's frame time went.
	// objs: object count, the usual reason logic time grows late in a game.
	char perf[96];
	snprintf(perf, sizeof(perf), " client=%u.%u/max%u logic=%u.%u/max%u objs=%u",
		s_netPerf.clientN ? (s_netPerf.clientMs * 10 / s_netPerf.clientN) / 10 : 0,
		s_netPerf.clientN ? (s_netPerf.clientMs * 10 / s_netPerf.clientN) % 10 : 0, s_netPerf.clientMax,
		s_netPerf.logicN ? (s_netPerf.logicMs * 10 / s_netPerf.logicN) / 10 : 0,
		s_netPerf.logicN ? (s_netPerf.logicMs * 10 / s_netPerf.logicN) % 10 : 0, s_netPerf.logicMax,
		TheGameLogic ? TheGameLogic->getObjectCount() : 0);

	// rwait=mask@frame: the router's last word on whom it was waiting for, if
	// it said anything in the last two seconds (guests only).
	char rwait[32];
	rwait[0] = 0;
	if ((m_routerWaitMs != 0) && ((Int)m_localSlot != m_packetRouterSlot)
			&& ((timeGetTime() - m_routerWaitMs) <= 2000)) {
		snprintf(rwait, sizeof(rwait), " rwait=0x%02x@%u", m_routerWaitMask, m_routerWaitFrame);
	}

	ReleaseLog("NETSTAT frame=%u ra=%d fps=%d router=%d lat=%d/%d links=[%s] stall=%u/%ums/max%u on=[%s] hitch=%u/max%u rreq=%u/%u peers=[%s]%s%s",
		frame, runAhead, frameRate, (Int)m_packetRouterSlot,
		(Int)(m_frameMetrics.getAverageLatency() * 1000.0f),
		(Int)(getReportedRunAheadLatency() * 1000.0f),
		links,
		m_netStats.stallCount, m_netStats.stallMs, m_netStats.stallMaxMs,
		on,
		m_netStats.hitchCount, m_netStats.hitchMaxMs,
		m_netStats.resendReqTx, m_netStats.resendReqRx,
		peers, rwait, perf);
	resetNetStats();
}

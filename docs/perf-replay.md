# Perf replay

A perf test mode that recreates a recorded match as a live LAN match. One game client runs for
every human slot of the replay. Each client is told which slot it plays and sends that player's
recorded orders into the network command stream, so they execute on the same logic frame as in
the original match. Every client uses the replay's own game options, including the original seed,
so the simulation and its CRCs come out as in the recording.

The result is a repeatable, real network load (lockstep, run-ahead, packet router, frame pacing
and rendering) built from real matches, to measure network and performance changes against the
same match again and again.

There is no lobby. Every client builds the same game info from the same replay file, plus a peer
list from the command line, and starts the match directly.

## Flags

| Flag | Meaning |
| --- | --- |
| `-perfReplay <file.rep>` | The replay, relative to the Replays folder like `-watchReplay`. Must end in `.rep`, otherwise the process exits with 1. Turns off intro, sizzle and shell map, and allows several clients on one machine. |
| `-perfSlot <n>` | The lobby slot (0 to 7) this client plays. |
| `-perfPeers <list>` | Comma separated `slot=ip:port`, covering every human slot of the replay, observers and this client's own slot included. Example: `0=127.0.0.1:8088,1=127.0.0.2:8089`. Dotted IPv4, UDP port. |
| `-perfResult <path>` | Optional. Appends one JSON line per run. |

The local slot is found by IP, so each client needs its own IP. On one machine use 127.0.0.1,
127.0.0.2 and so on. `tools/perf-replay/run-local.sh <game exe> <replay> <slot>...` starts one
wine client per slot with these flags and prints the result file.

## Refusals

Before anything starts the client checks the command line and the replay. On a failure it prints
`[PERF] REFUSED <reason>` to stdout and the release log, writes a `REFUSED` line to `-perfResult`
and exits with code 2. The main menu is never shown. Reasons: the replay cannot be read or its
options do not parse; its map is not installed; fewer than 2 human slots; `-perfSlot` missing or
not a human slot; `-perfPeers` missing, unparsable, naming a non human slot, lacking a human slot
or giving two slots the same IP; `-headless`. Slot problems list the replay's humans, for example
`human slots in this replay: 0 (Alice), 2 (Bob)`.

A replay from another build is not refused: `[PERF] WARNING replay is from another build (...)` is
logged and the result carries `"versionMatch":false`.

## Start path

`Shell::showShell` calls `PerfReplay::start()` on the first client update, as `-watchReplay` does.

1. Validate (above).
2. Preload the whole replay (`RecorderClass::preloadReplayRecords`, built on `parseNextCommand`,
   the parse half of `appendNextCommand`). This happens before `MSG_NEW_GAME`, because the
   recorder refuses to walk a file once a recording is open.
3. Build a `LANGameInfo` from the replay's game options. Human slots get the `-perfPeers`
   address, every slot has the map, the seed stays as recorded.
4. `TheLAN = NEW LANAPI()` without `init()` (which binds the shared lobby port), and
   `LANAPI::adoptPerfReplayGame` makes the game current. `LANAPI::update` does nothing for it.
5. The essential steps of `LANAPI::OnGameStart`: create `TheNetwork`, `setLocalAddress` with this
   slot's own port, `initTransport` (UDP, because `TheLAN` is set), `parseUserList`,
   `startGame(0)`, `m_pendingFile`, `MSG_NEW_GAME` with `GAME_LAN`, `InitRandom(seed)`. No LAN
   preference writes, map transfers, resume handling, radarvan intel or observer host.
6. When the recording of the match starts, `RecorderClass::applyPerfReplayEpoch` selects the
   determinism epoch and legacy upgrade key delta of the replay's header (honoring
   `-replayEpoch`), as resume catchup does.

The `[PERF] start` line is written to the release log with the replay file, slot, human count,
recorded seed, last frame and the number of preloaded network commands. The count of this
client's own commands is logged once the game has loaded (`resolved player index`).

The clients load at different speeds; the multiplayer load screen barrier handles that.

## How orders are scheduled

Preloaded records are split into network range commands (everything but `MSG_LOGIC_CRC`, with
recorded frame and player index) and recorded CRCs (player index and value, in file order). On the
first logic frame the client resolves its player index (`player<slot>`, the mapping
`NetGameCommandMsg::constructGameMessage` uses) and drops everything that is not its own.

`Network::processCommand` ticks every completed frame `i` with `processFrameTick(i)`. A frame is
still open until it is ticked, so just before that tick `PerfReplay::sendCommandsForFrame(i, ...)`
sends every own command recorded on frame `i` with `sendLocalGameMessage(msg, i)`. The command
lands in this client's count for frame `i` and every peer executes it on frame `i`, whatever
run-ahead the live network chose. Commands keep their recorded order. A command recorded below `i`
(which should not happen) is sent on `i`, counted in `commandsLate` and logged as
`[PERF] late command type=<t> recorded=<F> sent=<i>`.

In perf mode every locally generated network range message except `MSG_LOGIC_CRC` is deleted in
`Network::GetCommandsFromCommandList`, and the sites that block input during resume catchup
(`RecorderClass::isLocalInputBlocked`) block it. Camera movement and the in-game menu stay usable.

## Camera

A multiplayer recording holds no camera (`MSG_SET_REPLAY_CAMERA` is only recorded in single player
and skirmish), and perf mode blocks input, so without help every client would draw its start view
for the whole match. Instead the camera follows this client's own recorded orders: when the player
is resolved, each own order with a location argument (or else an object argument) becomes a camera
target on its recorded frame. On each logic frame the newest target so far is looked at, at most once
per 60 logic frames; an object target uses the object's position on that frame and is skipped if
the object is gone. Everything is keyed to logic frames and logic state, so every run and every
build draws the same views, and the view is client side only (no effect on CRCs).

## CRC checks

* Live desync: the clients exchange live CRCs as in any network match; the existing mismatch
  handling is unchanged. A mismatch seen on this client sets `liveDesync`.
* Divergence from the recording: `PerfReplay::noteLocalCRC` compares the k-th local CRC with the
  k-th recorded CRC of this client's player (by order, not by frame). The first difference sets
  `crcDivergedAt` and logs `[PERF] diverged from recording at crc #k frame <f> ...`; the match
  keeps running. Running past the recorded list stops the comparing. The frame 0 CRC is skipped:
  the network is still PREGAME on frame 0, so no client ever sends it and it is not in a recording.

## End of run and result

When the logic frame reaches the replay's last frame, or the match ends earlier for any reason,
the client writes the result once and leaves the match as the Quit button does, so peers see a
clean leave. The leave is issued on the frame after the last one, so the last frame's orders are
executed and recorded. When the game data is cleared the client sets the engine to quit.

A match that ends by itself first, such as the end-of-game timer after a victory, still counts as
complete when every own recorded order was sent and every own recorded CRC was compared. The
recording's last frame is the recorder's own leave, stamped run-ahead frames after it happened, so
a match that ends the way the original did stops a few frames short of it.

One stdout line `[PERF RESULT] verdict=<v> slot=<n> frames=<played>/<expected> ...`, and with
`-perfResult` one JSON line:

```
{"file":"<replay>","slot":<n>,"verdict":"<v>","framesPlayed":<uint>,"framesExpected":<uint>,"wallMs":<uint>,"logicFps":<real>,"commandsSent":<uint>,"commandsLate":<uint>,"crcChecked":<uint>,"crcDivergedAt":<int, -1 if none>,"liveDesync":<bool>,"versionMatch":<bool>}
```

`wallMs` runs from the first logic frame to the result; `logicFps` is `framesPlayed * 1000 / wallMs`.

| Verdict | Meaning | Exit code |
| --- | --- | --- |
| `OK` | Reached the last frame (or played every recorded order and CRC), no live desync, no divergence | 0 |
| `DESYNC` | A live CRC mismatch between perf clients was seen | 1 |
| `DIVERGED` | No live desync, but the CRCs differ from the recording | 1 |
| `INCOMPLETE` | The match ended before the last frame with recorded orders or CRCs left | 1 |
| `REFUSED` | See Refusals | 2 |

## Uploads

A perf run uploads nothing and posts nothing: stats, replay, log and map uploads, the match
telemetry worker, the radarvan intel and report requests are skipped while
`PerfReplay::isActive()`. The normal local recording (`00000000.rep`) is still written.

## Known limits

* Every human slot, observers included, needs a client. Lockstep waits for all of them.
* A player who dropped from the network in the original (as opposed to quitting through the menu,
  which is a recorded command) is not reproduced. Expect `DIVERGED` from that point.
* Old replays need the data they were recorded with (`-mod`, see `replay-data-versions.md`).
  Otherwise expect `DIVERGED`.
* `-headless` together with `-perfReplay` is not supported.

## Code surface

* `GameNetwork/PerfReplay.h`, `Source/GameNetwork/PerfReplay.cpp`: settings, preload lists, counters, result.
* `RecorderClass::parseNextCommand`, `preloadReplayRecords`, `applyPerfReplayEpoch`, `isLocalInputBlocked`.
* `Network::processCommand` (send hook), `Network::GetCommandsFromCommandList` (drop local orders).
* `LANAPI::adoptPerfReplayGame`, and a guard in `LANAPI::update`.
* `GameLogic::update` (frame hook), CRC generation (`noteLocalCRC`), `GameLogic::clearGameData` (`noteGameEnded`).
* `Shell::showShell` (start), `CommandLine.cpp` (flags), `GameMain.cpp` (exit code).
* Upload guards in `StatsUploader.cpp`, `StatsExporter.cpp` and `ScoreScreen.cpp`.

# Telemetry and Replay Uploads

## What it is

The Zulu client uploads replays, map files, and end-of-game stats
to a backend ("radarvan") so post-game analysis, leaderboards, and
map history blurbs work. The pipeline:

- **Replay upload** (commit `371d89b5d`): on game-over, the host
  POSTs the just-recorded `.rep` to `m_replayUrl` (default
  `https://www.radarvan.com/api/upload_replay`) as
  `multipart/form-data`.
- **Map upload** (commit `d90bbedb8`): on game-over, the host
  POSTs the `.map` file (and its sibling assets) so the backend
  can render previews / parse start positions without scraping
  every player's install.
- **Stats exporter** (commit `5ba918ba2`): in-game and end-of-game
  events get serialized and posted as cncstats-format payloads for
  leaderboards.
- **`ZUTG` trailer** (PR #14 — `076cfc2da`): the radarvan replay
  upload buffer gets an 8-byte trailer appended in memory before
  POST. Layout (little-endian): `"ZUTG"` magic (4 B) + version
  `0x0001` (2 B) + payload-len `0x0000` (2 B). The on-disk `.rep`
  is untouched — the trailer exists only in the upload buffer.

## Why

- **Replay upload** lets the radarvan site show recent games per
  map, per player, per general matchup without players having to
  hand-share `.rep` files.
- **Map upload** is what enables the lobby `/intel` blurb (`map_summary`),
  the labeled Discord preview, and the in-progress observer
  flow (LAN observer mode reads the host's `mapPreviews/<map>.tga`
  rather than the `.map`, but the backend's preview is what the
  Discord image starts from).
- **Stats exporter** is the leaderboard / ELO data feed.
- **`ZUTG` trailer** lets the radarvan server distinguish replays
  uploaded directly by the Zulu client from re-uploads of the
  same `.rep` file by third-party tools (notably gentool's
  parser, which whitelists `CE`/`CM`/`CH` slot types and rewrites
  the new `CT` Tactical AI slot to `X`, producing a "missing
  computer player" replay that the backend would otherwise have
  no way to tell apart from the Zulu-client copy).

## Code surface

- `GeneralsMD/Code/GameEngine/Include/Common/StatsUploader.h` and
  `Source/Common/StatsUploader.cpp` — the WinINet `multipart/form-data`
  POST helpers, plus the `AppendZuluUploadTag` helper that builds
  the `ZUTG` trailer. About 700 lines total.
- `GeneralsMD/Code/GameEngine/Include/Common/StatsExporter.h` plus
  the cncstats serialization in `StatsExporter.cpp`.
- `GeneralsMD/Code/GameEngine/Source/Common/GlobalData.cpp` — the
  default URLs (`m_replayUrl`, `m_balanceTeamsUrl`, and
  `m_radarvanApiUrl`, which `/intel` builds `map_summary/` from).
- `GeneralsMD/Code/GameEngine/Source/Common/CommandLine.cpp` —
  matching `-replayUrl`, `-balanceTeamsUrl`
  overrides so QA / staging can redirect away from production.
- `cmake/zuluclientkey.cmake` — bakes the build-time radarvan auth
  key into `ZuluClientKey.h`, which `StatsUploader.cpp` injects as
  an `X-API-Key` header.
- `GeneralsMD/Code/GameEngine/Source/Common/Recorder.cpp` — invokes
  the upload helpers on game-over, gated on `>= 2 human players`
  (commit `9bc0a2a8d`).

## Connection-failure logs (online lobby)

Everything above fires at game-over. The one failure that never
reaches it is the one players report most: "I couldn't host" /
"I couldn't join". No match starts, so nothing is ever uploaded,
and the client's `ReleaseLog.txt` is rewritten on the next launch
— by the time anyone asks, the evidence is gone on both ends.

The online lobby therefore ships its own log the moment an attempt
fails (`coordinatorReportFailure` in `LanLobbyMenu.cpp`):

- **Triggers** — `connect` (socket/DNS failure before the session
  starts), `host` (the coordinator refused or errored the host
  request), `host-ack` (the listing was never confirmed within
  15 s), `join` (after the two automatic retries are exhausted),
  `version` (version-mismatch refusal), `closed` (the coordinator
  dropped a live session), `coordinator` (anything else).
- **What is sent** — a `Coordinator FAILURE (<phase>)` summary line
  (endpoint, nick, state, last error, discovered public addresses,
  hosted/join ids, retry count) is written to `ReleaseLog.txt`, then
  that log — plus the debug log in logging builds — is POSTed to the
  same cncstats `/logs` endpoint the match telemetry uses, on the
  same background worker. Nothing blocks the UI.
- **How it is keyed** — `X-Game-Seed` is not a seed here (there is
  no match); it is a per-UTC-day bucket, `connfail-YYYYMMDD`, and
  `X-Player` is `<nick>-<HHMMSS>-<phase>`. One evening's failures
  across all players come back in a single request:

      curl -H "Authorization: Bearer $KEY" \
        "https://cncstats.computersrfun.org/get_logs?seed=connfail-20260820" -o logs.zip

- **Bounded** — at most four uploads per visit to the lobby, so a
  player stuck in a retry loop can't spam the server.
- **Testing** — `-logsUrl http://127.0.0.1:9099/logs` redirects the
  upload at a local listener, and `-coordhost <host:port>` points the
  lobby at a dead or local coordinator to provoke each phase.

The server half is `pkg/serverlog` in cncstats: the coordinator's
log lines (tagged `component=coordinator`, including every rejection
it sends a client) are teed from container stderr into a per-day file
on the logs volume, so a redeploy no longer erases the record of a
player's failed session.

## Crash reports

The GeneralsOnline client ships sentry-native (`cmake/networking.cmake`,
breakpad backend, static). In the public client it reports to the
GeneralsOnline team's Sentry project; in Zulu GO it reports to our own
receiver on cncstats, which stores each report on the logs volume next to the
match logs instead of running a Sentry server.

- **Where.** `GlobalData::m_crashUrl`, default
  `https://cncstats.computersrfun.org/crash/1`, override with `-crashUrl`.
  `NGMP_OnlineServicesManager::InitSentry` turns it into a DSN by inserting
  the cncstats client key (`CNCSTATS_ZULU_CLIENT_KEY`, the same key the log
  and stats uploads use) as the Sentry public key, so the SDK POSTs to
  `/crash/api/1/envelope/` with the key in `X-Sentry-Auth`. No key or no URL
  means no reporting, logged as `CRASHREPORT disabled`.
- **What.** Release `zulugo@<version>`, environment `zulugo`, the player's
  id and display name as tags, and the breakpad minidump as an attachment.
  Session envelopes are off: nothing is sent unless something crashed.
- **The engine's own record.** sentry-native installs its handler after
  `WinMain`'s, so a crash outside `GameEngine::update` used to leave
  nothing locally (no `ReleaseCrashInfo.txt`, no engine minidump). The
  SDK's `on_crash` hook now calls `ReleaseCrashRecordUnhandled`, which
  writes `ReleaseCrashInfo.txt` (exception code, address, thread, exe base,
  registers and the crashing thread's stack) and a minidump under
  `CrashDumps\`, so the next launch's crash upload ships it to `/logs`
  even if the report never leaves the machine.
- **Launch checks** (`NetDiag_CheckForCrashOnLaunch`, main menu): a crash
  record newer than the last shipped one is uploaded with the previous
  session's logs; so is a previous session that never wrote the
  `ReleaseLog.cleanexit` marker, which `NetDiag_NoteCleanShutdown` leaves
  at an orderly exit. A record older than a day at the first launch that
  sees it is not shipped.
- **Fail-fast crashes (WER LocalDumps).** Heap corruption (0xC0000374) and
  other fail-fast exits kill the process before any in-process handler runs.
  The installer writes `HKLM\SOFTWARE\Microsoft\Windows\Windows Error
  Reporting\LocalDumps\ZuluGO.exe` (`DumpType` 1, `DumpCount` 2, `DumpFolder`
  REG_EXPAND_SZ `%LOCALAPPDATA%\ZuluGO\CrashDumps`) in the 64-bit registry
  view, the only one WER reads; only our exe has a key. On the first launch
  check, `NetDiag_CheckForCrashOnLaunch` creates `DumpFolder`. When the
  previous session crashed or died uncleanly, the prevabort/crash upload also
  carries the newest `.dmp` written since the previous session started (cap
  4 MB, larger is left on disk and logged; deleted only after a 2xx) and the
  newest `Report.wer` from the `AppCrash_ZuluGO.exe_*` WER report folders
  (left in place). Test it with `-testFailFast`, which raises
  `RaiseFailFastException` at the end of the first launch check; the next
  normal launch takes the prevabort path. Privacy: minidump only, never a
  full dump; dumps stay on the server and are not attached to tickets.
  Confirm cncstats keeps the `<name>.dmp.gz` and `Report.wer.gz` parts.
- **Route telemetry.** The connect-time `GO mesh: [...] connected flags=`
  line is the route when the link came up; `GO route: user N RELAYED|direct
  ping= quality=` is logged whenever a live link's route changes (first
  probe included) and `GO routes: id:R|D/ping/quality/pending ...` every
  30 s for every link, from `NetworkMesh::Tick`. `GetDetailedConnectionStatus`
  (candidates, addresses, relay) goes to GeneralsOnline.log once per
  connect. Before 2.0.5 `direct=` in the mesh check and state lines was
  always 1: `IsDirect()` searched that status text for "Relayed", which it
  never contains (upstream `2e0cd6e1d`).
- **Reading a report.** `GET /get_logs?seed=crash-YYYYMMDD` on cncstats
  returns the day's reports; each has `summary.txt` with the frames as
  `module+offset`. `scripts/zulugo/symbolicate.sh <report dir>` resolves
  them against that build's PDB, which `make zulugo-installer-release`
  uploads to `gs://zulu-installer/symbols/zulugo/v<version>/` beside the
  installer (and keeps in `build/installer-go-tmp/symbols/`).

## Concerns

- **Privacy.** The replay and stats uploads include player names,
  game outcome, and the chosen factions / colors. Map files
  uploaded include the host's local copy verbatim. This is the
  same surface as gentool / GameSpy stats; players who don't want
  it can run an unsigned build with the URLs blanked, or use the
  command-line overrides.
- **Gating on 2+ humans.** Solo / AI-only games don't upload
  (commit `9bc0a2a8d`). This is policy, not a network concern;
  match results for AI-only games aren't leaderboard-meaningful
  and would just pollute the data.
- **Mismatch risk.** None. Uploads run after game-over from the
  host only. The `ZUTG` trailer is appended to a malloc'd upload
  buffer; the on-disk `.rep` file is never modified, so a replay
  played back locally is byte-identical to the upload-minus-trailer.
- **Backwards compatibility.**
  - Replay format on disk is unchanged.
  - `ZUTG` is a forward-compatible block: the server treats
    files lacking the trailer as third-party re-uploads.
  - The `ZULU` magic + feature-version block in the replay header
    (separate from `ZUTG` — that one is in the header, this one
    is appended to the buffer) is what gates AI-feature
    compatibility across Zulu binary versions.
- **Auth failure mode.** WinINet errors and HTTP non-2xx
  responses are logged to debug chat in `-zulu_debug` mode and
  otherwise swallowed. Uploads are not retried. A flaky network
  means that match's data is lost; the game itself is unaffected.

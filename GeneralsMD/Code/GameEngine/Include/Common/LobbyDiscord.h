/*
**	Command & Conquer Generals Zero Hour(tm)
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

#pragma once

class GameInfo;

/// Render an upscaled lobby map preview with player labels at each fixed
/// start position and POST it to the Discord webhook URL baked in at
/// build time (cmake/discordwebhook.cmake -> ZULU_DISCORD_WEBHOOK_URL).
///
/// No-op when:
///   * the build was configured without a webhook URL,
///   * `game` is null or has no map metadata,
///   * fewer than two human (non-AI) slots are occupied (per the
///     "2+ humans" requirement; AI-only and 1-human matches don't post).
///
/// Best-effort and synchronous: blocks the caller for the WinINet POST
/// (mirroring the existing balance_teams call). Invoked by the host when
/// the Randomize roll lands, which is the moment the lineup is final.
///
/// Takes a plain GameInfo, so the LAN lobby and the GeneralsOnline lobby
/// both post through it; nothing in here is LAN-specific.
void PostLobbyMapToDiscord(GameInfo *game);

/// Render the same image the Discord post uses for `game` (preview, every overlay, player markers
/// and labels) without posting it. On success *rgbOut is a malloc'd, tightly packed, top-down RGB
/// buffer of *wOut x *hOut pixels that the caller frees with free(). No human-count gate.
bool RenderLobbyMapImage(GameInfo *game, unsigned char **rgbOut, int *wOut, int *hOut);

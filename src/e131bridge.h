#pragma once
/*
 * This file is part of the Falcon Player (FPP) and is Copyright (C)
 * 2013-2022 by the Falcon Player Developers.
 *
 * The Falcon Player (FPP) is free software, and is covered under
 * multiple Open Source licenses.  Please see the included 'LICENSES'
 * file for descriptions of what files are covered by each license.
 *
 * This source file is covered under the LGPL v2.1 as described in the
 * included LICENSE.LGPL file.
 */

#include <functional>
#include "fpp-json-fwd.h"
#include <map>

void Bridge_Initialize(std::map<int, std::function<bool(int)>>& callbacks);
void Bridge_Shutdown(void);

int CreateArtNetSocket(uint32_t addr = 0, bool allowPortChange = false);
// A socket for sending Art-Net to one controller from the ArtNet socket's own
// address and port, so each controller can be paced on its own socket.
// Input on the port still all goes to the ArtNet socket.  -1 when it can't be
// opened now (no ArtNet socket yet); try again later.  The caller owns it.
int CreateArtNetSendSocket();
// Whether CreateArtNetSendSocket() can work here at all (not on macOS, or a
// kernel without reuseport steering); where it can't, Art-Net from the ArtNet
// port goes out on the one shared socket.
bool ArtNetSendSocketsSupported();
// Whether the ArtNet socket is open now (without trying to open it).
bool ArtNetSocketOpen();
// Forget a failed attempt to open the ArtNet socket, and its warning, on a
// config reload; whoever still needs ArtNet then retries at once.
void ResetArtNetSocketFailure();
bool Bridge_ReceiveArtNetData();
// Re-size the DDP input buffer to the channels the outputs now use.  Main
// loop only, as for the rest of the bridge.
void Bridge_OutputRangesChanged();
void AddArtNetOpcodeHandler(int opCode, std::function<bool(uint8_t* data, long long packetTime)> handler);
void RemoveArtNetOpcodeHandler(int opCode);

void ResetBytesReceived();
bool HasBridgeData();
Json::Value GetE131UniverseBytesReceived();

bool InputsEnabled();
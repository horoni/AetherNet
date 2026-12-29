// SPDX-FileCopyrightText: 2025-2026 qxdFox
// SPDX-License-Identifier: AGPL-3.0-or-later
#ifndef GAME_SERVER_FOXNET_COMPONENTS_MAPGEN_H
#define GAME_SERVER_FOXNET_COMPONENTS_MAPGEN_H

#include <engine/console.h>

#include <game/server/foxnet/component.h>

#include <string>

class CMapGen : public CServerComponent
{
	bool m_StateDirty = true;

	static void ConRequest(IConsole::IResult *pResult, void *pUserData);
	static void ConCleanup(IConsole::IResult *pResult, void *pUserData);

	bool GetSpoolDirectory(char *pBuf, unsigned BufSize) const;
	bool GetMapsDirectory(char *pBuf, unsigned BufSize) const;
	bool WriteAtomic(const char *pSpool, const char *pName, const std::string &Data) const;
	void WriteState();

public:
	void OnConsoleInit() override;
	void OnInit() override;
	void OnTick() override;
	void OnMapLoad(size_t MapIdx) override;
	void OnMapUnload(size_t MapIdx) override;

	bool Request(const char *pGenConfig, const char *pMapConfig);
	bool DeleteMap(const char *pMapName);
};

#endif // GAME_SERVER_FOXNET_COMPONENTS_MAPGEN_H

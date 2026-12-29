// SPDX-FileCopyrightText: 2025-2026 qxdFox
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "mapgen.h"

#include <base/log.h>
#include <base/process.h>
#include <base/str.h>
#include <base/system.h>

#include <engine/map.h>
#include <engine/shared/config.h>
#include <engine/shared/jsonwriter.h>
#include <engine/storage.h>

#include <game/server/gamecontext.h>

#include <cinttypes>
#include <cstring>
#include <ctime>
#include <string>

namespace
{
	constexpr const char *GENERATED_MAP_PREFIX = "goresgen_";
	constexpr size_t MAX_CONFIG_NAME_LENGTH = 32;
	constexpr size_t MAX_MAP_NAME_LENGTH = 96;

	bool IsSafeName(const char *pName, size_t MaxLength)
	{
		const size_t Length = strlen(pName);
		if(Length == 0 || Length > MaxLength)
			return false;
		for(size_t i = 0; i < Length; i++)
		{
			const unsigned char Char = (unsigned char)pName[i];
			const bool Valid =
				(Char >= 'a' && Char <= 'z') ||
				(Char >= 'A' && Char <= 'Z') ||
				(Char >= '0' && Char <= '9') ||
				Char == '_' || Char == '-';
			if(!Valid)
				return false;
		}
		return true;
	}

	bool ConfigListContains(const char *pList, const char *pName)
	{
		const char *pStart = pList;
		while(true)
		{
			const char *pComma = strchr(pStart, ',');
			const char *pEnd = pComma ? pComma : pStart + strlen(pStart);
			while(pStart < pEnd && (*pStart == ' ' || *pStart == '\t'))
				pStart++;
			while(pEnd > pStart && (pEnd[-1] == ' ' || pEnd[-1] == '\t'))
				pEnd--;
			const size_t Length = (size_t)(pEnd - pStart);
			if(Length == strlen(pName) && strncmp(pStart, pName, Length) == 0)
				return true;
			if(!pComma)
				return false;
			pStart = pComma + 1;
		}
	}

	bool IsGeneratedMapName(const char *pName)
	{
		if(!str_startswith(pName, GENERATED_MAP_PREFIX))
			return false;
		const size_t Length = strlen(pName);
		if(Length <= strlen(GENERATED_MAP_PREFIX) || Length > MAX_MAP_NAME_LENGTH)
			return false;
		for(const char *pChar = pName + strlen(GENERATED_MAP_PREFIX); *pChar; pChar++)
		{
			const unsigned char Char = (unsigned char)*pChar;
			const bool Valid =
				(Char >= 'a' && Char <= 'z') ||
				(Char >= 'A' && Char <= 'Z') ||
				(Char >= '0' && Char <= '9') ||
				Char == '_' || Char == '-';
			if(!Valid)
				return false;
		}
		return true;
	}
}

void CMapGen::OnConsoleInit()
{
	Console()->Register("mapgen_request", "s[gen-config] s[map-config]", CFGFLAG_SERVER, ConRequest, this, "Queue a random gores map generation request using named configs");
	Console()->Register("mapgen_cleanup", "s[map-name]", CFGFLAG_SERVER, ConCleanup, this, "Delete a generated gores map if it is not loaded");
}

void CMapGen::OnInit()
{
	if(!g_Config.m_SvMapGen)
		return;
	m_StateDirty = true;
	WriteState();
}

void CMapGen::OnTick()
{
	if(!g_Config.m_SvMapGen)
		return;
	const int Heartbeat = Server()->TickSpeed() * 5;
	if(!m_StateDirty && (Heartbeat <= 0 || Server()->Tick() % Heartbeat != 0))
		return;
	WriteState();
}

void CMapGen::OnMapLoad(size_t MapIdx)
{
	if(!g_Config.m_SvMapGen)
		return;
	WriteState();
}

void CMapGen::OnMapUnload(size_t MapIdx)
{
	if(!g_Config.m_SvMapGen)
		return;
	// OnMapUnload runs before the slot is cleared. Write the new state on the next
	// tick, once the unloaded map is actually gone.
	m_StateDirty = true;
}

bool CMapGen::GetSpoolDirectory(char *pBuf, unsigned BufSize) const
{
	const char *pSpool = g_Config.m_SvMapGenSpool;
	if(!str_valid_filename(pSpool))
	{
		log_error("mapgen", "Invalid spool directory name '%s'", pSpool);
		return false;
	}
	str_copy(pBuf, pSpool, BufSize);
	if(!GameServer()->Storage()->CreateFolder(pBuf, IStorage::TYPE_SAVE))
	{
		log_error("mapgen", "Failed to create spool directory '%s'", pBuf);
		return false;
	}
	return true;
}

bool CMapGen::GetMapsDirectory(char *pBuf, unsigned BufSize) const
{
	GameServer()->Storage()->GetCompletePath(IStorage::TYPE_SAVE, "maps", pBuf, BufSize);
	if(fs_is_relative_path(pBuf))
	{
		char aCwd[IO_MAX_PATH_LENGTH];
		if(!fs_getcwd(aCwd, sizeof(aCwd)))
		{
			log_error("mapgen", "Failed to resolve current working directory for maps directory");
			return false;
		}
		char aFull[IO_MAX_PATH_LENGTH];
		str_format(aFull, sizeof(aFull), "%s/%s", aCwd, pBuf[0] ? pBuf : ".");
		str_copy(pBuf, aFull, BufSize);
	}
	return true;
}

bool CMapGen::WriteAtomic(const char *pSpool, const char *pName, const std::string &Data) const
{
	char aPath[IO_MAX_PATH_LENGTH];
	char aTmpPath[IO_MAX_PATH_LENGTH];
	str_format(aPath, sizeof(aPath), "%s/%s", pSpool, pName);
	str_format(aTmpPath, sizeof(aTmpPath), "%s/%s.%d.tmp", pSpool, pName, process_id());

	IStorage *pStorage = GameServer()->Storage();
	IOHANDLE File = pStorage->OpenFile(aTmpPath, IOFLAG_WRITE, IStorage::TYPE_SAVE);
	if(!File)
	{
		log_error("mapgen", "Failed to open '%s' for writing", aTmpPath);
		return false;
	}

	const unsigned DataSize = (unsigned)Data.size();
	bool Ok = io_write(File, Data.data(), DataSize) == DataSize;
	if(Ok)
		Ok = io_flush(File) == 0;
	if(io_close(File) != 0)
		Ok = false;

	if(!Ok)
	{
		log_error("mapgen", "Failed to write '%s'", aTmpPath);
		pStorage->RemoveFile(aTmpPath, IStorage::TYPE_SAVE);
		return false;
	}
	if(!pStorage->RenameFile(aTmpPath, aPath, IStorage::TYPE_SAVE))
	{
		log_error("mapgen", "Failed to move '%s' into place", aPath);
		pStorage->RemoveFile(aTmpPath, IStorage::TYPE_SAVE);
		return false;
	}
	return true;
}

void CMapGen::WriteState()
{
	if(!g_Config.m_SvMapGen)
		return;
	m_StateDirty = false;

	char aSpool[IO_MAX_PATH_LENGTH];
	if(!GetSpoolDirectory(aSpool, sizeof(aSpool)))
		return;

	char aMapsDir[IO_MAX_PATH_LENGTH];
	if(!GetMapsDirectory(aMapsDir, sizeof(aMapsDir)))
		return;

	CJsonStringWriter Writer;
	Writer.BeginObject();
	Writer.WriteAttribute("version");
	Writer.WriteIntValue(1);
	Writer.WriteAttribute("pid");
	Writer.WriteIntValue(process_id());
	Writer.WriteAttribute("updated_at");
	Writer.WriteInt64Value((int64_t)time(nullptr));
	Writer.WriteAttribute("server_tick");
	Writer.WriteIntValue(Server()->Tick());
	Writer.WriteAttribute("maps_dir");
	Writer.WriteStrValue(aMapsDir);
	Writer.WriteAttribute("active");
	const IMap *pActiveMap = GameServer()->MultiMapLoaded(DefaultMapIndex) ? GameServer()->Map(DefaultMapIndex) : nullptr;
	if(pActiveMap && str_utf8_check(pActiveMap->BaseName()))
		Writer.WriteStrValue(pActiveMap->BaseName());
	else
		Writer.WriteStrValue("");
	Writer.WriteAttribute("maps");
	Writer.BeginArray();
	for(size_t Idx = 0; Idx < GameServer()->m_vMultiMaps.size(); Idx++)
	{
		if(!GameServer()->MultiMapLoaded(Idx))
			continue;
		const IMap *pMap = GameServer()->Map(Idx);
		if(!pMap || !str_utf8_check(pMap->BaseName()))
			continue;
		Writer.BeginObject();
		Writer.WriteAttribute("slot");
		Writer.WriteIntValue((int)Idx);
		Writer.WriteAttribute("name");
		Writer.WriteStrValue(pMap->BaseName());
		Writer.EndObject();
	}
	Writer.EndArray();
	Writer.EndObject();

	const std::string Data = std::move(Writer.GetOutputString());
	if(!WriteAtomic(aSpool, "state.json", Data))
		log_error("mapgen", "Failed to update mapgen state");
}

bool CMapGen::Request(const char *pGenConfig, const char *pMapConfig)
{
	if(!g_Config.m_SvMapGen)
	{
		log_error("mapgen", "Request rejected: map generation is disabled (sv_mapgen 0)");
		return false;
	}
	if(!IsSafeName(pGenConfig, MAX_CONFIG_NAME_LENGTH) || !ConfigListContains(g_Config.m_SvMapGenGenConfigs, pGenConfig))
	{
		log_error("mapgen", "Request rejected: unknown generation config '%s'", pGenConfig);
		return false;
	}
	if(!IsSafeName(pMapConfig, MAX_CONFIG_NAME_LENGTH) || !ConfigListContains(g_Config.m_SvMapGenMapConfigs, pMapConfig))
	{
		log_error("mapgen", "Request rejected: unknown map config '%s'", pMapConfig);
		return false;
	}

	char aSpool[IO_MAX_PATH_LENGTH];
	if(!GetSpoolDirectory(aSpool, sizeof(aSpool)))
		return false;

	if(!GameServer()->Storage()->CreateFolder("maps", IStorage::TYPE_SAVE))
	{
		log_error("mapgen", "Failed to create maps directory");
		return false;
	}

	char aMapsDir[IO_MAX_PATH_LENGTH];
	if(!GetMapsDirectory(aMapsDir, sizeof(aMapsDir)))
		return false;

	uint64_t Random = 0;
	secure_random_fill(&Random, sizeof(Random));
	char aId[64];
	str_format(aId, sizeof(aId), "req-%lld-%016" PRIx64, (long long)time(nullptr), Random);
	char aFileName[128];
	str_format(aFileName, sizeof(aFileName), "request-%s.json", aId);

	CJsonStringWriter Writer;
	Writer.BeginObject();
	Writer.WriteAttribute("version");
	Writer.WriteIntValue(1);
	Writer.WriteAttribute("id");
	Writer.WriteStrValue(aId);
	Writer.WriteAttribute("gen_config");
	Writer.WriteStrValue(pGenConfig);
	Writer.WriteAttribute("map_config");
	Writer.WriteStrValue(pMapConfig);
	Writer.WriteAttribute("requested_at");
	Writer.WriteInt64Value((int64_t)time(nullptr));
	Writer.WriteAttribute("maps_dir");
	Writer.WriteStrValue(aMapsDir);
	Writer.EndObject();

	const std::string Data = std::move(Writer.GetOutputString());
	if(!WriteAtomic(aSpool, aFileName, Data))
		return false;

	log_info("mapgen", "Queued request %s gen=%s map=%s", aId, pGenConfig, pMapConfig);
	return true;
}

bool CMapGen::DeleteMap(const char *pMapName)
{
	if(!IsGeneratedMapName(pMapName))
	{
		log_error("mapgen", "Refusing to delete '%s': not a generated map name", pMapName);
		return false;
	}

	for(size_t Idx = 0; Idx < GameServer()->m_vMultiMaps.size(); Idx++)
	{
		if(!GameServer()->MultiMapLoaded(Idx))
			continue;
		const IMap *pMap = GameServer()->Map(Idx);
		if(pMap && str_comp(pMap->BaseName(), pMapName) == 0)
		{
			log_error("mapgen", "Refusing to delete '%s': map is loaded in slot %" PRIzu, pMapName, Idx);
			return false;
		}
	}

	char aPath[IO_MAX_PATH_LENGTH];
	str_format(aPath, sizeof(aPath), "maps/%s.map", pMapName);
	if(!GameServer()->Storage()->FileExists(aPath, IStorage::TYPE_SAVE))
	{
		log_info("mapgen", "Cleanup skipped, file not found: maps/%s.map", pMapName);
		return true;
	}
	if(!GameServer()->Storage()->RemoveFile(aPath, IStorage::TYPE_SAVE))
	{
		log_error("mapgen", "Failed to delete generated map '%s'", pMapName);
		return false;
	}

	log_info("mapgen", "Deleted generated map '%s'", pMapName);
	return true;
}

void CMapGen::ConRequest(IConsole::IResult *pResult, void *pUserData)
{
	CMapGen *pSelf = (CMapGen *)pUserData;
	if(pResult->NumArguments() < 2)
	{
		log_error("mapgen", "Usage: mapgen_request <gen-config> <map-config>");
		return;
	}
	pSelf->Request(pResult->GetString(0), pResult->GetString(1));
}

void CMapGen::ConCleanup(IConsole::IResult *pResult, void *pUserData)
{
	CMapGen *pSelf = (CMapGen *)pUserData;
	if(pResult->NumArguments() < 1)
	{
		log_error("mapgen", "Usage: mapgen_cleanup <map-name>");
		return;
	}
	pSelf->DeleteMap(pResult->GetString(0));
}

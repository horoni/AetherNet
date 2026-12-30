// SPDX-FileCopyrightText: 2025-2026 qxdFox
// SPDX-License-Identifier: AGPL-3.0-or-later
#include "map_flip.h"

#include <base/log.h>
#include <base/mem.h>
#include <base/system.h>

#include <engine/shared/datafile.h>
#include <engine/shared/map.h>

#include <game/mapitems.h>
#include <game/mapitems_ex.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <utility>
#include <vector>

namespace
{
	static_assert(sizeof(int) == 4);
	static_assert(sizeof(CPoint) == 8);
	static_assert(sizeof(CColor) == 16);
	static_assert(sizeof(CQuad) == 152);
	static_assert(sizeof(CTile) == 4);
	static_assert(sizeof(CTeleTile) == 2);
	static_assert(sizeof(CSpeedupTile) == 6);
	static_assert(sizeof(CSwitchTile) == 4);
	static_assert(sizeof(CTuneTile) == 2);
	static_assert(sizeof(CSoundSource) == 52);
	static_assert(sizeof(CEnvPoint) == 24);
	static_assert(sizeof(CEnvPointBezier) == 64);
	static_assert(sizeof(CEnvPointBezier_upstream) == 88);

	constexpr size_t SOUND_SOURCE_DEPRECATED_SIZE = 36;

	enum ETileKind
	{
		FLIPTILE_NONE,
		FLIPTILE_REGULAR,
		FLIPTILE_GAME,
		FLIPTILE_FRONT,
		FLIPTILE_TELE,
		FLIPTILE_SPEEDUP,
		FLIPTILE_SWITCH,
		FLIPTILE_TUNE,
	};

	struct CItem
	{
		int m_Type = 0;
		int m_Id = 0;
		std::vector<unsigned char> m_Data;
	};

	struct CGroupInfo
	{
		int m_ItemIndex = -1;
		int m_StartLayer = 0;
		int m_NumLayers = 0;
		bool m_Physics = false;
		int m_AlignWidth = 0;
		int m_AlignHeight = 0;
	};

	struct CLayerInfo
	{
		bool m_Used = false;
		int m_ItemIndex = -1;
		int m_Type = LAYERTYPE_INVALID;
		ETileKind m_TileKind = FLIPTILE_NONE;
		int m_TileVersion = 0;
		int m_Width = 0;
		int m_Height = 0;
		int m_ActiveData = -1;
	};

	static int32_t ReadHostI32(const unsigned char *pData)
	{
		int32_t Value;
		mem_copy(&Value, pData, sizeof(Value));
		return Value;
	}

	static void WriteHostI32(unsigned char *pData, int32_t Value)
	{
		mem_copy(pData, &Value, sizeof(Value));
	}

	static uint32_t ReadLE32(const unsigned char *pData)
	{
		return (uint32_t)pData[0] | ((uint32_t)pData[1] << 8) | ((uint32_t)pData[2] << 16) | ((uint32_t)pData[3] << 24);
	}

	static int32_t ReadLEI32(const unsigned char *pData)
	{
		const uint32_t Value = ReadLE32(pData);
		int32_t Result;
		mem_copy(&Result, &Value, sizeof(Result));
		return Result;
	}

	static void WriteLEI32(unsigned char *pData, int32_t Value)
	{
		uint32_t Bits;
		mem_copy(&Bits, &Value, sizeof(Bits));
		pData[0] = Bits & 0xff;
		pData[1] = (Bits >> 8) & 0xff;
		pData[2] = (Bits >> 16) & 0xff;
		pData[3] = (Bits >> 24) & 0xff;
	}

	static int16_t ReadLEI16(const unsigned char *pData)
	{
		const uint16_t Bits = (uint16_t)pData[0] | ((uint16_t)pData[1] << 8);
		int16_t Result;
		mem_copy(&Result, &Bits, sizeof(Result));
		return Result;
	}

	static void WriteLEI16(unsigned char *pData, int16_t Value)
	{
		uint16_t Bits;
		mem_copy(&Bits, &Value, sizeof(Bits));
		pData[0] = Bits & 0xff;
		pData[1] = (Bits >> 8) & 0xff;
	}

	static bool CheckedAddI32(int32_t A, int32_t B, int32_t &Out)
	{
		const int64_t Result = (int64_t)A + B;
		if(Result < std::numeric_limits<int32_t>::min() || Result > std::numeric_limits<int32_t>::max())
			return false;
		Out = (int32_t)Result;
		return true;
	}

	static bool CheckedSubI32(int32_t A, int32_t B, int32_t &Out)
	{
		const int64_t Result = (int64_t)A - B;
		if(Result < std::numeric_limits<int32_t>::min() || Result > std::numeric_limits<int32_t>::max())
			return false;
		Out = (int32_t)Result;
		return true;
	}

	static bool CheckedMulI32(int32_t A, int32_t B, int32_t &Out)
	{
		const int64_t Result = (int64_t)A * B;
		if(Result < std::numeric_limits<int32_t>::min() || Result > std::numeric_limits<int32_t>::max())
			return false;
		Out = (int32_t)Result;
		return true;
	}

	static bool CheckedDivI32(int32_t A, int32_t B, int32_t &Out)
	{
		if(B == 0 || (A == std::numeric_limits<int32_t>::min() && B == -1))
			return false;
		Out = A / B;
		return true;
	}

	static bool CheckedNegI32(int32_t A, int32_t &Out)
	{
		if(A == std::numeric_limits<int32_t>::min())
			return false;
		Out = -A;
		return true;
	}

	static bool TilesToI27F5(int Tiles, int32_t &Out)
	{
		const int64_t Result = (int64_t)Tiles << 5;
		if(Result < std::numeric_limits<int32_t>::min() || Result > std::numeric_limits<int32_t>::max())
			return false;
		Out = (int32_t)Result;
		return true;
	}

	static bool TilesToI17F15(int Tiles, int32_t &Out)
	{
		const int64_t Result = (int64_t)Tiles << 15;
		if(Result < std::numeric_limits<int32_t>::min() || Result > std::numeric_limits<int32_t>::max())
			return false;
		Out = (int32_t)Result;
		return true;
	}

	static bool NegateI32InPlace(int32_t &Value)
	{
		int32_t Negated;
		if(!CheckedNegI32(Value, Negated))
			return false;
		Value = Negated;
		return true;
	}

	static bool CalcNewOffset(int32_t FormerOffset, int32_t OriginShiftBits, int32_t Parallax, int32_t AlignSizeBits, int32_t &Out)
	{
		int32_t ShiftParallaxed;
		int32_t ShiftDiv;
		int32_t OffsetOffset;
		int32_t Added;
		if(!CheckedMulI32(OriginShiftBits, Parallax, ShiftParallaxed) ||
			!CheckedDivI32(ShiftParallaxed, 100, ShiftDiv) ||
			!CheckedSubI32(ShiftDiv, AlignSizeBits, OffsetOffset) ||
			!CheckedAddI32(FormerOffset, OffsetOffset, Added) ||
			!CheckedNegI32(Added, Out))
		{
			return false;
		}
		return true;
	}

	static bool CalcNewClipPos(int32_t AlignSizeBits, int32_t ClipPos, int32_t ClipSize, int32_t &Out)
	{
		int32_t Corner;
		if(!CheckedAddI32(ClipPos, ClipSize, Corner) ||
			!CheckedSubI32(AlignSizeBits, Corner, Out))
		{
			return false;
		}
		return true;
	}

	static unsigned char MirrorLaser(unsigned char Id)
	{
		if(Id >= 203 && Id <= 205)
		{
			Id = (unsigned char)(Id + (206 - Id) * 2);
		}
		else if(Id >= 207 && Id <= 209)
		{
			Id = (unsigned char)(Id - (Id - 206) * 2);
		}
		return Id;
	}

	static bool IsDirectionalGameTile(unsigned char Id)
	{
		return Id == 60 || Id == 61 || Id == 64 || Id == 65 || Id == 67 || Id == 224 || Id == 225;
	}

	static bool IsDirectionalSwitchTile(unsigned char Id)
	{
		return Id == 224 || Id == 225;
	}

	static void FlipGenericFlags(unsigned char &Flags, bool FlipX)
	{
		if(FlipX)
		{
			Flags ^= (Flags & TILEFLAG_ROTATE) ? TILEFLAG_YFLIP : TILEFLAG_XFLIP;
		}
		else
		{
			Flags ^= (Flags & TILEFLAG_ROTATE) ? TILEFLAG_XFLIP : TILEFLAG_YFLIP;
		}
	}

	static void FlipPhysicsFlags(unsigned char &Flags, bool FlipX)
	{
		if(FlipX)
		{
			if(Flags & TILEFLAG_ROTATE)
				Flags ^= TILEFLAG_XFLIP | TILEFLAG_YFLIP;
		}
		else
		{
			if((Flags & TILEFLAG_ROTATE) == 0)
				Flags ^= TILEFLAG_XFLIP | TILEFLAG_YFLIP;
		}
	}

	static void ApplyTileFlip(ETileKind Kind, unsigned char *pTile, bool FlipX, bool FlipY)
	{
		if(Kind == FLIPTILE_REGULAR || Kind == FLIPTILE_GAME || Kind == FLIPTILE_FRONT)
		{
			unsigned char Id = pTile[0];
			unsigned char Flags = pTile[1];
			const bool PhysicsKinds = Kind == FLIPTILE_GAME || Kind == FLIPTILE_FRONT;
			const bool Directional = PhysicsKinds && IsDirectionalGameTile(Id);
			if(FlipX)
			{
				if(Directional)
					FlipPhysicsFlags(Flags, true);
				else
					FlipGenericFlags(Flags, true);
				if(PhysicsKinds)
					Id = MirrorLaser(Id);
			}
			if(FlipY)
			{
				if(Directional)
					FlipPhysicsFlags(Flags, false);
				else
					FlipGenericFlags(Flags, false);
				if(PhysicsKinds)
					Id = MirrorLaser(Id);
			}
			pTile[0] = Id;
			pTile[1] = Flags;
		}
		else if(Kind == FLIPTILE_SWITCH)
		{
			unsigned char Id = pTile[1];
			unsigned char Flags = pTile[2];
			const bool Directional = IsDirectionalSwitchTile(Id);
			if(FlipX)
			{
				if(Directional)
					FlipPhysicsFlags(Flags, true);
				else
					FlipGenericFlags(Flags, true);
				Id = MirrorLaser(Id);
			}
			if(FlipY)
			{
				if(Directional)
					FlipPhysicsFlags(Flags, false);
				else
					FlipGenericFlags(Flags, false);
				Id = MirrorLaser(Id);
			}
			pTile[1] = Id;
			pTile[2] = Flags;
		}
		else if(Kind == FLIPTILE_SPEEDUP)
		{
			int Angle = ReadLEI16(pTile + 4);
			if(FlipX)
			{
				Angle = 180 - Angle;
				if(Angle < 0)
					Angle += 360;
			}
			if(FlipY)
			{
				Angle = 180 - Angle;
				Angle *= -1;
				Angle = 180 - Angle;
				Angle = ((Angle % 360) + 360) % 360;
			}
			WriteLEI16(pTile + 4, (int16_t)Angle);
		}
	}

	static size_t TileSizeForKind(ETileKind Kind)
	{
		switch(Kind)
		{
		case FLIPTILE_REGULAR:
		case FLIPTILE_GAME:
		case FLIPTILE_FRONT:
			return sizeof(CTile);
		case FLIPTILE_TELE:
			return sizeof(CTeleTile);
		case FLIPTILE_SPEEDUP:
			return sizeof(CSpeedupTile);
		case FLIPTILE_SWITCH:
			return sizeof(CSwitchTile);
		case FLIPTILE_TUNE:
			return sizeof(CTuneTile);
		default:
			return 0;
		}
	}

	static bool GetDataBlock(CDataFileReader &Reader, int Index, const unsigned char *&ppData, size_t &Size)
	{
		ppData = nullptr;
		Size = 0;
		if(Index < 0 || Index >= Reader.NumData())
			return false;
		const int DataSize = Reader.GetDataSize(Index);
		if(DataSize <= 0)
			return false;
		void *pData = Reader.GetData(Index);
		if(pData == nullptr)
			return false;
		ppData = static_cast<const unsigned char *>(pData);
		Size = (size_t)DataSize;
		return true;
	}

	static bool TransformTileData(CDataFileReader &Reader, int DataIndex, ETileKind Kind, int Version,
		int OldWidth, int OldHeight, int NewWidth, int NewHeight,
		int AlignWidth, int AlignHeight, bool FlipX, bool FlipY,
		std::vector<unsigned char> &Out)
	{
		const unsigned char *pBase;
		size_t BaseSize;
		if(!GetDataBlock(Reader, DataIndex, pBase, BaseSize))
			return false;

		const int64_t OldGrid64 = (int64_t)OldWidth * OldHeight;
		const int64_t NewGrid64 = (int64_t)NewWidth * NewHeight;
		if(OldGrid64 <= 0 || NewGrid64 <= 0 || OldGrid64 > std::numeric_limits<int>::max() || NewGrid64 > std::numeric_limits<int>::max())
			return false;
		if(NewWidth < OldWidth || NewHeight < OldHeight)
			return false;
		const size_t OldGrid = (size_t)OldGrid64;
		const size_t NewGrid = (size_t)NewGrid64;

		if(Version >= 4)
		{
			if(Kind != FLIPTILE_REGULAR && Kind != FLIPTILE_GAME)
				return false;
			if(BaseSize < sizeof(CTile) || BaseSize % sizeof(CTile) != 0)
				return false;
			if(NewGrid > (size_t)std::numeric_limits<int>::max() / sizeof(CTile) ||
				OldGrid > (size_t)std::numeric_limits<int>::max() / sizeof(CTile))
				return false;
			const size_t SavedEntries = BaseSize / sizeof(CTile);
			std::vector<unsigned char> OldTiles(OldGrid * sizeof(CTile), 0);
			size_t SrcIndex = 0;
			size_t DestIndex = 0;
			while(DestIndex < OldGrid && SrcIndex < SavedEntries)
			{
				const unsigned char *pSrc = pBase + SrcIndex * sizeof(CTile);
				if(pSrc[3] != 0)
					return false;
				const unsigned Skip = pSrc[2];
				for(unsigned Counter = 0; Counter <= Skip && DestIndex < OldGrid; Counter++)
				{
					unsigned char *pDest = OldTiles.data() + DestIndex * sizeof(CTile);
					pDest[0] = pSrc[0];
					pDest[1] = pSrc[1];
					pDest[2] = 0;
					pDest[3] = 0;
					DestIndex++;
				}
				SrcIndex++;
			}
			if(DestIndex != OldGrid || SrcIndex != SavedEntries)
				return false;

			Out.assign(NewGrid * sizeof(CTile), 0);
			for(int NewY = 0; NewY < NewHeight; NewY++)
			{
				for(int NewX = 0; NewX < NewWidth; NewX++)
				{
					const int SourceX = FlipX ? NewWidth - 1 - NewX : NewX;
					const int SourceY = FlipY ? NewHeight - 1 - NewY : NewY;
					const bool Visual = Kind == FLIPTILE_REGULAR;
					const int OldX = Visual ? SourceX : (FlipX ? std::min(SourceX, OldWidth - 1) : SourceX);
					const int OldY = Visual ? SourceY : (FlipY ? std::min(SourceY, OldHeight - 1) : SourceY);
					if(OldX < 0 || OldX >= OldWidth || OldY < 0 || OldY >= OldHeight)
					{
						if(Visual)
							continue;
						return false;
					}
					const size_t SrcOffset = ((size_t)OldY * OldWidth + OldX) * sizeof(CTile);
					unsigned char *pTile = Out.data() + ((size_t)NewY * NewWidth + NewX) * sizeof(CTile);
					pTile[0] = OldTiles[SrcOffset];
					pTile[1] = OldTiles[SrcOffset + 1];
					pTile[2] = 0;
					pTile[3] = 0;
					ApplyTileFlip(Kind, pTile, FlipX, FlipY);
				}
			}
			return true;
		}

		const size_t TileSize = TileSizeForKind(Kind);
		if(TileSize == 0)
			return false;
		if(OldGrid > BaseSize / TileSize)
			return false;
		const size_t SavedTiles = BaseSize / TileSize;
		if(SavedTiles < OldGrid)
			return false;
		const unsigned char *pOldGrid = pBase;
		if(Kind == FLIPTILE_REGULAR || Kind == FLIPTILE_GAME || Kind == FLIPTILE_FRONT)
		{
			for(size_t i = 0; i < OldGrid; i++)
			{
				if(pOldGrid[i * TileSize + 2] != 0 || pOldGrid[i * TileSize + 3] != 0)
					return false;
			}
		}
		else if(Kind == FLIPTILE_SPEEDUP)
		{
			for(size_t i = 0; i < OldGrid; i++)
			{
				if(pOldGrid[i * TileSize + 3] != 0)
					return false;
			}
		}

		const int64_t OldGridBytes64 = OldGrid64 * (int64_t)TileSize;
		const int64_t TrailingBytes64 = (int64_t)BaseSize - OldGridBytes64;
		const int64_t NewGridBytes64 = NewGrid64 * (int64_t)TileSize;
		if(TrailingBytes64 < 0 || TrailingBytes64 > std::numeric_limits<int>::max() ||
			NewGridBytes64 > (int64_t)std::numeric_limits<int>::max() - TrailingBytes64)
			return false;
		const size_t OldGridBytes = (size_t)OldGridBytes64;
		const size_t TrailingBytes = (size_t)TrailingBytes64;
		const size_t NewGridBytes = (size_t)NewGridBytes64;
		Out.assign(NewGridBytes + TrailingBytes, 0);
		for(int NewY = 0; NewY < NewHeight; NewY++)
		{
			for(int NewX = 0; NewX < NewWidth; NewX++)
			{
				const int SourceX = FlipX ? NewWidth - 1 - NewX : NewX;
				const int SourceY = FlipY ? NewHeight - 1 - NewY : NewY;
				const bool Visual = Kind == FLIPTILE_REGULAR;
				const int OldX = Visual ? SourceX : (FlipX ? std::min(SourceX, OldWidth - 1) : SourceX);
				const int OldY = Visual ? SourceY : (FlipY ? std::min(SourceY, OldHeight - 1) : SourceY);
				if(OldX < 0 || OldX >= OldWidth || OldY < 0 || OldY >= OldHeight)
				{
					if(Visual)
						continue;
					return false;
				}
				const unsigned char *pSrc = pOldGrid + ((size_t)OldY * OldWidth + OldX) * TileSize;
				unsigned char *pDest = Out.data() + ((size_t)NewY * NewWidth + NewX) * TileSize;
				mem_copy(pDest, pSrc, TileSize);
				ApplyTileFlip(Kind, pDest, FlipX, FlipY);
			}
		}
		if(TrailingBytes > 0)
			mem_copy(Out.data() + NewGridBytes, pBase + OldGridBytes, TrailingBytes);
		return true;
	}

	static bool TransformQuadData(CDataFileReader &Reader, int DataIndex, int NumQuads,
		int AlignWidth, int AlignHeight, bool FlipX, bool FlipY, std::vector<unsigned char> &Out)
	{
		const unsigned char *pBase;
		size_t BaseSize;
		if(!GetDataBlock(Reader, DataIndex, pBase, BaseSize))
			return false;
		if(NumQuads < 0)
			return false;
		const uint64_t Needed = (uint64_t)NumQuads * sizeof(CQuad);
		if(Needed > BaseSize)
			return false;
		int32_t AlignWidthFix;
		int32_t AlignHeightFix;
		if(!TilesToI17F15(AlignWidth, AlignWidthFix) || !TilesToI17F15(AlignHeight, AlignHeightFix))
			return false;
		Out.assign(pBase, pBase + BaseSize);
		for(int QuadIndex = 0; QuadIndex < NumQuads; QuadIndex++)
		{
			unsigned char *pQuad = Out.data() + (size_t)QuadIndex * sizeof(CQuad);
			for(int PointIndex = 0; PointIndex < 5; PointIndex++)
			{
				unsigned char *pPoint = pQuad + PointIndex * sizeof(CPoint);
				if(FlipX)
				{
					int32_t NewX;
					if(!CheckedSubI32(AlignWidthFix, ReadLEI32(pPoint), NewX))
						return false;
					WriteLEI32(pPoint, NewX);
				}
				if(FlipY)
				{
					int32_t NewY;
					if(!CheckedSubI32(AlignHeightFix, ReadLEI32(pPoint + 4), NewY))
						return false;
					WriteLEI32(pPoint + 4, NewY);
				}
			}
		}
		return true;
	}

	static bool TransformSoundData(CDataFileReader &Reader, int DataIndex, int NumSources, size_t SourceSize,
		int AlignWidth, int AlignHeight, bool FlipX, bool FlipY, std::vector<unsigned char> &Out)
	{
		const unsigned char *pBase;
		size_t BaseSize;
		if(!GetDataBlock(Reader, DataIndex, pBase, BaseSize))
			return false;
		if(SourceSize < sizeof(CPoint) || NumSources < 0 || (uint64_t)NumSources > BaseSize / SourceSize)
			return false;
		int32_t AlignWidthFix;
		int32_t AlignHeightFix;
		if(!TilesToI17F15(AlignWidth, AlignWidthFix) || !TilesToI17F15(AlignHeight, AlignHeightFix))
			return false;
		Out.assign(pBase, pBase + BaseSize);
		for(int SourceIndex = 0; SourceIndex < NumSources; SourceIndex++)
		{
			unsigned char *pSource = Out.data() + (size_t)SourceIndex * SourceSize;
			if(FlipX)
			{
				int32_t NewX;
				if(!CheckedSubI32(AlignWidthFix, ReadLEI32(pSource), NewX))
					return false;
				WriteLEI32(pSource, NewX);
			}
			if(FlipY)
			{
				int32_t NewY;
				if(!CheckedSubI32(AlignHeightFix, ReadLEI32(pSource + 4), NewY))
					return false;
				WriteLEI32(pSource + 4, NewY);
			}
		}
		return true;
	}

	static bool NegateHostValue(unsigned char *pData, bool &Failed)
	{
		int32_t Value = ReadHostI32(pData);
		if(!NegateI32InPlace(Value))
		{
			Failed = true;
			return false;
		}
		WriteHostI32(pData, Value);
		return true;
	}

	static void FlipEnvelopeBezier(unsigned char *pBezier, bool FlipX, bool FlipY, bool &Failed)
	{
		unsigned char *pInDeltaY = pBezier + 16;
		unsigned char *pOutDeltaY = pBezier + 48;
		if(FlipX)
		{
			NegateHostValue(pInDeltaY + 0, Failed);
			NegateHostValue(pInDeltaY + 8, Failed);
			NegateHostValue(pOutDeltaY + 0, Failed);
			NegateHostValue(pOutDeltaY + 8, Failed);
		}
		if(FlipY)
		{
			NegateHostValue(pInDeltaY + 4, Failed);
			NegateHostValue(pInDeltaY + 8, Failed);
			NegateHostValue(pOutDeltaY + 4, Failed);
			NegateHostValue(pOutDeltaY + 8, Failed);
		}
	}

	static bool TransformEnvelopes(CDataFileReader &Reader, std::vector<CItem> &Items, bool FlipX, bool FlipY)
	{
		if(!FlipX && !FlipY)
			return true;
		int EnvelopeStart, EnvelopeNum;
		Reader.GetType(MAPITEMTYPE_ENVELOPE, &EnvelopeStart, &EnvelopeNum);
		int PointStart, PointNum;
		Reader.GetType(MAPITEMTYPE_ENVPOINTS, &PointStart, &PointNum);
		int BezierStart, BezierNum;
		Reader.GetType(MAPITEMTYPE_ENVPOINTS_BEZIER, &BezierStart, &BezierNum);

		if(EnvelopeNum <= 0)
			return true;
		if(EnvelopeStart < 0 || (int64_t)EnvelopeStart + EnvelopeNum > (int64_t)Items.size())
		{
			log_error("foxnet/map_flip", "invalid envelope item range");
			return false;
		}

		bool UpstreamBezier = false;
		for(int i = 0; i < EnvelopeNum; i++)
		{
			const std::vector<unsigned char> &ItemData = Items[EnvelopeStart + i].m_Data;
			if(ItemData.size() < 16)
			{
				log_error("foxnet/map_flip", "invalid envelope item size");
				return false;
			}
			const int Version = ReadHostI32(ItemData.data());
			if(Version >= CMapItemEnvelope::VERSION_TEEWORLDS_BEZIER)
			{
				UpstreamBezier = true;
				break;
			}
		}

		const size_t PointSize = UpstreamBezier ? sizeof(CEnvPointBezier_upstream) : sizeof(CEnvPoint);
		size_t NumPointsMax = 0;
		if(PointNum > 0)
		{
			if(PointStart < 0 || PointStart >= (int)Items.size())
			{
				log_error("foxnet/map_flip", "invalid envelope point item range");
				return false;
			}
			if(Items[PointStart].m_Data.size() % PointSize != 0)
			{
				log_error("foxnet/map_flip", "invalid envelope point data size");
				return false;
			}
			NumPointsMax = Items[PointStart].m_Data.size() / PointSize;
		}
		std::vector<unsigned char> PositionPoints(NumPointsMax, 0);

		for(int i = 0; i < EnvelopeNum; i++)
		{
			const std::vector<unsigned char> &ItemData = Items[EnvelopeStart + i].m_Data;
			if(ItemData.size() < 16)
			{
				log_error("foxnet/map_flip", "invalid envelope item size");
				return false;
			}
			const int Channels = ReadHostI32(ItemData.data() + 4);
			if(Channels != 3)
				continue;
			const int StartPoint = ReadHostI32(ItemData.data() + 8);
			const int NumPoints = ReadHostI32(ItemData.data() + 12);
			if(NumPoints <= 0)
				continue;
			const int64_t MaxPoints = (int64_t)NumPointsMax;
			const int64_t Start = std::clamp<int64_t>(StartPoint, 0, MaxPoints);
			const int64_t RawMaxCount = std::max<int64_t>(MaxPoints - (int64_t)StartPoint, 0);
			const int64_t Count = std::clamp<int64_t>(NumPoints, 0, std::min(RawMaxCount, MaxPoints - Start));
			for(int64_t PointIndex = Start; PointIndex < Start + Count; PointIndex++)
				PositionPoints[(size_t)PointIndex] = 1;
		}

		if(PointNum > 0 && NumPointsMax > 0)
		{
			std::vector<unsigned char> &Points = Items[PointStart].m_Data;
			bool Failed = false;
			for(size_t PointIndex = 0; PointIndex < NumPointsMax && !Failed; PointIndex++)
			{
				if(PositionPoints[PointIndex] == 0)
					continue;
				unsigned char *pPoint = Points.data() + PointIndex * PointSize;
				unsigned char *pValues = pPoint + 8;
				if(FlipX)
				{
					NegateHostValue(pValues + 0, Failed);
					NegateHostValue(pValues + 8, Failed);
				}
				if(FlipY)
				{
					NegateHostValue(pValues + 4, Failed);
					NegateHostValue(pValues + 8, Failed);
				}
				if(UpstreamBezier)
					FlipEnvelopeBezier(pPoint + sizeof(CEnvPoint), FlipX, FlipY, Failed);
			}
			if(Failed)
			{
				log_error("foxnet/map_flip", "envelope point overflow");
				return false;
			}
		}

		if(!UpstreamBezier && BezierNum > 0)
		{
			if(BezierStart < 0 || BezierStart >= (int)Items.size())
			{
				log_error("foxnet/map_flip", "invalid envelope bezier item range");
				return false;
			}
			std::vector<unsigned char> &Bezier = Items[BezierStart].m_Data;
			if(Bezier.size() % sizeof(CEnvPointBezier) != 0)
			{
				log_error("foxnet/map_flip", "invalid envelope bezier data size");
				return false;
			}
			const size_t BezierCount = Bezier.size() / sizeof(CEnvPointBezier);
			if(BezierCount != NumPointsMax)
			{
				log_error("foxnet/map_flip", "envelope bezier point count mismatch");
				return false;
			}
			bool Failed = false;
			for(size_t PointIndex = 0; PointIndex < NumPointsMax && !Failed; PointIndex++)
			{
				if(PositionPoints[PointIndex] == 0)
					continue;
				FlipEnvelopeBezier(Bezier.data() + PointIndex * sizeof(CEnvPointBezier), FlipX, FlipY, Failed);
			}
			if(Failed)
			{
				log_error("foxnet/map_flip", "envelope bezier overflow");
				return false;
			}
		}
		return true;
	}
}

bool FoxNetFlipMapData(const void *pData, size_t Size, bool FlipX, bool FlipY, void **ppOutputData, size_t *pOutputSize)
{
	if(ppOutputData == nullptr || pOutputSize == nullptr)
		return false;
	*ppOutputData = nullptr;
	*pOutputSize = 0;
	if(pData == nullptr || Size == 0 || (!FlipX && !FlipY))
		return false;

	auto Fail = [](const char *pReason) {
		log_error("foxnet/map_flip", "failed to flip map: %s", pReason);
		return false;
	};

	try
	{
	// Ensure the source is a valid map before inspecting raw structures.
	{
		CMap CheckMap;
		if(!CheckMap.LoadFromMemory("map", "map", pData, Size))
			return Fail("source map is invalid");
	}

	CDataFileReader Reader;
	if(!Reader.OpenFromMemory("map", "map", pData, Size))
		return Fail("could not open source map");

	const int NumItems = Reader.NumItems();
	const int NumData = Reader.NumData();
	if(NumItems < 0 || NumData < 0)
		return Fail("invalid item or data count");
	std::vector<CItem> Items(NumItems);
	for(int i = 0; i < NumItems; i++)
	{
		int Type, Id;
		void *pItem = Reader.GetRawItem(i, &Type, &Id);
		const int ItemSize = Reader.GetItemSize(i);
		if(pItem == nullptr || ItemSize < 0)
			return Fail("invalid map item data");
		Items[i].m_Type = Type;
		Items[i].m_Id = Id;
		Items[i].m_Data.resize(ItemSize);
		if(ItemSize > 0)
			mem_copy(Items[i].m_Data.data(), pItem, ItemSize);
	}

	std::vector<std::optional<std::vector<unsigned char>>> TransformedData(NumData);
	auto SetTransformedData = [&](int DataIndex, std::vector<unsigned char> &&Data) -> bool {
		if(DataIndex < 0 || DataIndex >= NumData || TransformedData[DataIndex].has_value())
			return false;
		TransformedData[DataIndex] = std::move(Data);
		return true;
	};

	// Track all references to data blocks so a transformed block cannot be
	// shared with another map structure (images, sounds, info strings, ...).
	std::vector<int> DataRefCounts(NumData, 0);
	auto AddDataRef = [&](int DataIndex) {
		if(DataIndex >= 0 && DataIndex < NumData)
			DataRefCounts[DataIndex]++;
	};
	auto NormalizeUnusedTilePhysicsData = [](std::vector<unsigned char> &LayerData, int Version, int TileFlags) {
		if(Version < 2 || Version > 4)
			return;
		static const int s_aFlags[] = {TILESLAYERFLAG_TELE, TILESLAYERFLAG_SPEEDUP, TILESLAYERFLAG_FRONT, TILESLAYERFLAG_SWITCH, TILESLAYERFLAG_TUNE};
		static const size_t s_aV2Offsets[] = {60, 64, 68, 72, 76};
		static const size_t s_aV3Offsets[] = {72, 76, 80, 84, 88};
		const size_t *pOffsets = Version == 2 ? s_aV2Offsets : s_aV3Offsets;
		for(size_t Index = 0; Index < 5; Index++)
		{
			if(TileFlags & s_aFlags[Index])
				continue;
			const size_t Offset = pOffsets[Index];
			if(LayerData.size() >= Offset + sizeof(int))
				WriteHostI32(LayerData.data() + Offset, -1);
		}
	};
	auto AddTileLayerDataRefs = [&](const std::vector<unsigned char> &LayerData, int Version) {
		if(LayerData.size() >= 56 + sizeof(int))
			AddDataRef(ReadHostI32(LayerData.data() + 56));
		if(Version < 2 || Version > 4)
			return;
		static const size_t s_aV2Offsets[] = {60, 64, 68, 72, 76};
		static const size_t s_aV3Offsets[] = {72, 76, 80, 84, 88};
		const size_t *pOffsets = Version == 2 ? s_aV2Offsets : s_aV3Offsets;
		for(size_t Index = 0; Index < 5; Index++)
		{
			const size_t Offset = pOffsets[Index];
			if(LayerData.size() >= Offset + sizeof(int))
				AddDataRef(ReadHostI32(LayerData.data() + Offset));
		}
	};
	for(const CItem &Item : Items)
	{
		const std::vector<unsigned char> &Data = Item.m_Data;
		if(Item.m_Type == MAPITEMTYPE_INFO)
		{
			if(Data.size() >= 20)
			{
				AddDataRef(ReadHostI32(Data.data() + 4));
				AddDataRef(ReadHostI32(Data.data() + 8));
				AddDataRef(ReadHostI32(Data.data() + 12));
				AddDataRef(ReadHostI32(Data.data() + 16));
			}
			if(Data.size() >= 24)
				AddDataRef(ReadHostI32(Data.data() + 20));
		}
		else if(Item.m_Type == MAPITEMTYPE_IMAGE)
		{
			if(Data.size() >= 24)
			{
				AddDataRef(ReadHostI32(Data.data() + 16));
				AddDataRef(ReadHostI32(Data.data() + 20));
			}
		}
		else if(Item.m_Type == MAPITEMTYPE_SOUND)
		{
			if(Data.size() >= 20)
			{
				AddDataRef(ReadHostI32(Data.data() + 8));
				AddDataRef(ReadHostI32(Data.data() + 12));
			}
		}
	}

	int GroupsStart, GroupsNum, LayersStart, LayersNum;
	Reader.GetType(MAPITEMTYPE_GROUP, &GroupsStart, &GroupsNum);
	Reader.GetType(MAPITEMTYPE_LAYER, &LayersStart, &LayersNum);
	if(GroupsNum <= 0 || LayersNum <= 0)
		return Fail("map has no groups or layers");
	if(GroupsStart < 0 || GroupsStart + GroupsNum > NumItems || LayersStart < 0 || LayersStart + LayersNum > NumItems)
		return Fail("invalid group or layer range");

	std::vector<CGroupInfo> Groups(GroupsNum);
	std::vector<CLayerInfo> Layers(LayersNum);
	const int PhysicsMask = TILESLAYERFLAG_GAME | TILESLAYERFLAG_TELE | TILESLAYERFLAG_SPEEDUP |
				TILESLAYERFLAG_FRONT | TILESLAYERFLAG_SWITCH | TILESLAYERFLAG_TUNE;
	int GameLayerLocal = -1;
	for(int GroupIndex = 0; GroupIndex < GroupsNum; GroupIndex++)
	{
		const int GroupItemIndex = GroupsStart + GroupIndex;
		std::vector<unsigned char> &GroupData = Items[GroupItemIndex].m_Data;
		if(GroupData.size() < sizeof(CMapItemGroup_v1))
			return Fail("invalid group item size");
		CGroupInfo &Group = Groups[GroupIndex];
		Group.m_ItemIndex = GroupItemIndex;
		Group.m_StartLayer = ReadHostI32(GroupData.data() + 20);
		Group.m_NumLayers = ReadHostI32(GroupData.data() + 24);
		if(Group.m_StartLayer < 0 || Group.m_NumLayers < 0 ||
			(int64_t)Group.m_StartLayer + Group.m_NumLayers > LayersNum)
			return Fail("invalid group layer range");
		for(int LayerIndex = 0; LayerIndex < Group.m_NumLayers; LayerIndex++)
		{
			const int LocalLayerIndex = Group.m_StartLayer + LayerIndex;
			CLayerInfo &Layer = Layers[LocalLayerIndex];
			if(Layer.m_Used)
				return Fail("layer referenced by multiple groups");
			Layer.m_Used = true;
			const int LayerItemIndex = LayersStart + LocalLayerIndex;
			Layer.m_ItemIndex = LayerItemIndex;
			std::vector<unsigned char> &LayerData = Items[LayerItemIndex].m_Data;
			if(LayerData.size() < sizeof(CMapItemLayer))
				return Fail("invalid layer item size");
			Layer.m_Type = ReadHostI32(LayerData.data() + 4);
			if(Layer.m_Type != LAYERTYPE_TILES)
				continue;

			if(LayerData.size() < sizeof(CMapItemLayerTilemap_v2))
				return Fail("invalid tile layer item size");
			Layer.m_TileVersion = ReadHostI32(LayerData.data() + 12);
			if(Layer.m_TileVersion < 2 || Layer.m_TileVersion > 4)
				return Fail("unsupported tile layer version");
			Layer.m_Width = ReadHostI32(LayerData.data() + 16);
			Layer.m_Height = ReadHostI32(LayerData.data() + 20);
			if(Layer.m_Width < 2 || Layer.m_Height < 2)
				return Fail("invalid tile layer dimensions");
			const int TileFlags = ReadHostI32(LayerData.data() + 24);
			const int SetPhysics = TileFlags & PhysicsMask;
			if((SetPhysics & (SetPhysics - 1)) != 0)
				return Fail("tile layer has multiple physics flags");
			if(SetPhysics == 0)
			{
				Layer.m_TileKind = FLIPTILE_REGULAR;
				Layer.m_ActiveData = ReadHostI32(LayerData.data() + 56);
			}
			else if(SetPhysics & TILESLAYERFLAG_GAME)
			{
				Layer.m_TileKind = FLIPTILE_GAME;
				Layer.m_ActiveData = ReadHostI32(LayerData.data() + 56);
				Group.m_Physics = true;
				GameLayerLocal = LocalLayerIndex;
			}
			else
			{
				Group.m_Physics = true;
				size_t DataOffset = 0;
				if(SetPhysics & TILESLAYERFLAG_TELE)
				{
					Layer.m_TileKind = FLIPTILE_TELE;
					DataOffset = Layer.m_TileVersion == 2 ? 60 : 72;
				}
				else if(SetPhysics & TILESLAYERFLAG_SPEEDUP)
				{
					Layer.m_TileKind = FLIPTILE_SPEEDUP;
					DataOffset = Layer.m_TileVersion == 2 ? 64 : 76;
				}
				else if(SetPhysics & TILESLAYERFLAG_FRONT)
				{
					Layer.m_TileKind = FLIPTILE_FRONT;
					DataOffset = Layer.m_TileVersion == 2 ? 68 : 80;
				}
				else if(SetPhysics & TILESLAYERFLAG_SWITCH)
				{
					Layer.m_TileKind = FLIPTILE_SWITCH;
					DataOffset = Layer.m_TileVersion == 2 ? 72 : 84;
				}
				else if(SetPhysics & TILESLAYERFLAG_TUNE)
				{
					Layer.m_TileKind = FLIPTILE_TUNE;
					DataOffset = Layer.m_TileVersion == 2 ? 76 : 88;
				}
				if(DataOffset == 0 || LayerData.size() < DataOffset + 4)
					return Fail("invalid physics tile layer data offset");
				Layer.m_ActiveData = ReadHostI32(LayerData.data() + DataOffset);
			}
			if(Layer.m_ActiveData < 0 || Layer.m_ActiveData >= NumData)
				return Fail("tile layer references invalid data block");
			NormalizeUnusedTilePhysicsData(LayerData, Layer.m_TileVersion, TileFlags);
			AddTileLayerDataRefs(LayerData, Layer.m_TileVersion);
			Group.m_AlignWidth = std::max(Group.m_AlignWidth, Layer.m_Width);
			Group.m_AlignHeight = std::max(Group.m_AlignHeight, Layer.m_Height);
		}
	}
	if(GameLayerLocal < 0)
		return Fail("map has no game layer");

	// Even layers not referenced by any group remain part of the raw map.
	// Count their data references so a transformed data block cannot be
	// silently shared with such a layer.
	for(int LocalLayerIndex = 0; LocalLayerIndex < LayersNum; LocalLayerIndex++)
	{
		if(Layers[LocalLayerIndex].m_Used)
			continue;
		std::vector<unsigned char> &LayerData = Items[LayersStart + LocalLayerIndex].m_Data;
		if(LayerData.size() < sizeof(CMapItemLayer))
			continue;
		const int LayerType = ReadHostI32(LayerData.data() + 4);
		if(LayerType == LAYERTYPE_TILES)
		{
			if(LayerData.size() < sizeof(CMapItemLayerTilemap_v2))
				continue;
			const int Version = ReadHostI32(LayerData.data() + 12);
			if(Version < 2 || Version > 4)
				continue;
			const int TileFlags = ReadHostI32(LayerData.data() + 24);
			const int SetPhysics = TileFlags & PhysicsMask;
			if((SetPhysics & (SetPhysics - 1)) != 0)
				continue;
			NormalizeUnusedTilePhysicsData(LayerData, Version, TileFlags);
			AddTileLayerDataRefs(LayerData, Version);
		}
		else if(LayerType == LAYERTYPE_QUADS || LayerType == LAYERTYPE_SOUNDS || LayerType == LAYERTYPE_SOUNDS_DEPRECATED)
		{
			if(LayerData.size() < 24)
				continue;
			const int Count = ReadHostI32(LayerData.data() + 16);
			const int DataIndex = ReadHostI32(LayerData.data() + 20);
			if(Count > 0)
				AddDataRef(DataIndex);
		}
	}

	const int GameWidth = Layers[GameLayerLocal].m_Width;
	const int GameHeight = Layers[GameLayerLocal].m_Height;
	int32_t GameWidthBits;
	int32_t GameHeightBits;
	if(!TilesToI27F5(GameWidth, GameWidthBits) || !TilesToI27F5(GameHeight, GameHeightBits))
		return Fail("game layer dimensions are too large");

	for(CGroupInfo &Group : Groups)
	{
		if(Group.m_AlignWidth == 0)
			Group.m_AlignWidth = GameWidth;
		if(Group.m_AlignHeight == 0)
			Group.m_AlignHeight = GameHeight;
		std::vector<unsigned char> &GroupData = Items[Group.m_ItemIndex].m_Data;
		if(GroupData.size() < sizeof(CMapItemGroup_v1))
			return Fail("invalid group item size");
		const int Version = ReadHostI32(GroupData.data());
		if(FlipX)
		{
			int32_t AlignWidthBits;
			if(!TilesToI27F5(Group.m_AlignWidth, AlignWidthBits))
				return Fail("group width is too large");
			int32_t NewOffset;
			if(!CalcNewOffset(ReadHostI32(GroupData.data() + 4), GameWidthBits,
				   ReadHostI32(GroupData.data() + 12), AlignWidthBits, NewOffset))
				return Fail("group x offset overflow");
			WriteHostI32(GroupData.data() + 4, NewOffset);
		}
		if(FlipY)
		{
			int32_t AlignHeightBits;
			if(!TilesToI27F5(Group.m_AlignHeight, AlignHeightBits))
				return Fail("group height is too large");
			int32_t NewOffset;
			if(!CalcNewOffset(ReadHostI32(GroupData.data() + 8), GameHeightBits,
				   ReadHostI32(GroupData.data() + 16), AlignHeightBits, NewOffset))
				return Fail("group y offset overflow");
			WriteHostI32(GroupData.data() + 8, NewOffset);
		}
		if(!Group.m_Physics && Version >= 2 && GroupData.size() >= 48 && ReadHostI32(GroupData.data() + 28) != 0)
		{
			if(FlipX)
			{
				int32_t NewClip;
				if(!CalcNewClipPos(GameWidthBits, ReadHostI32(GroupData.data() + 32),
					   ReadHostI32(GroupData.data() + 40), NewClip))
					return Fail("group x clip overflow");
				WriteHostI32(GroupData.data() + 32, NewClip);
			}
			if(FlipY)
			{
				int32_t NewClip;
				if(!CalcNewClipPos(GameHeightBits, ReadHostI32(GroupData.data() + 36),
					   ReadHostI32(GroupData.data() + 44), NewClip))
					return Fail("group y clip overflow");
				WriteHostI32(GroupData.data() + 36, NewClip);
			}
		}
	}

	for(int GroupIndex = 0; GroupIndex < GroupsNum; GroupIndex++)
	{
		const CGroupInfo &Group = Groups[GroupIndex];
		for(int LayerIndex = 0; LayerIndex < Group.m_NumLayers; LayerIndex++)
		{
			const int LocalLayerIndex = Group.m_StartLayer + LayerIndex;
			CLayerInfo &Layer = Layers[LocalLayerIndex];
			std::vector<unsigned char> &LayerData = Items[Layer.m_ItemIndex].m_Data;
			if(Layer.m_Type == LAYERTYPE_TILES)
			{
				const int NewWidth = FlipX ? Group.m_AlignWidth : Layer.m_Width;
				const int NewHeight = FlipY ? Group.m_AlignHeight : Layer.m_Height;
				WriteHostI32(LayerData.data() + 16, NewWidth);
				WriteHostI32(LayerData.data() + 20, NewHeight);
				std::vector<unsigned char> Data;
				if(!TransformTileData(Reader, Layer.m_ActiveData, Layer.m_TileKind, Layer.m_TileVersion,
					   Layer.m_Width, Layer.m_Height, NewWidth, NewHeight,
					   Group.m_AlignWidth, Group.m_AlignHeight, FlipX, FlipY, Data))
					return Fail("tile layer data transform failed");
				if(!SetTransformedData(Layer.m_ActiveData, std::move(Data)))
					return Fail("tile layer shares transformed data block");
			}
			else if(Layer.m_Type == LAYERTYPE_QUADS)
			{
				if(LayerData.size() < 28)
					return Fail("invalid quad layer item size");
				const int NumQuads = ReadHostI32(LayerData.data() + 16);
				const int DataIndex = ReadHostI32(LayerData.data() + 20);
				if(NumQuads < 0)
					return Fail("invalid quad count");
				if(NumQuads == 0)
					continue;
				AddDataRef(DataIndex);
				std::vector<unsigned char> Data;
				if(!TransformQuadData(Reader, DataIndex, NumQuads, Group.m_AlignWidth, Group.m_AlignHeight,
					   FlipX, FlipY, Data))
					return Fail("quad layer data transform failed");
				if(!SetTransformedData(DataIndex, std::move(Data)))
					return Fail("quad layer shares transformed data block");
			}
			else if(Layer.m_Type == LAYERTYPE_SOUNDS || Layer.m_Type == LAYERTYPE_SOUNDS_DEPRECATED)
			{
				if(LayerData.size() < 28)
					return Fail("invalid sound layer item size");
				const int Version = ReadHostI32(LayerData.data() + 12);
				if(Version < 1 || Version > 2)
					return Fail("unsupported sound layer version");
				const int NumSources = ReadHostI32(LayerData.data() + 16);
				const int DataIndex = ReadHostI32(LayerData.data() + 20);
				if(NumSources < 0)
					return Fail("invalid sound source count");
				if(NumSources == 0)
					continue;
				AddDataRef(DataIndex);
				const size_t SourceSize = Layer.m_Type == LAYERTYPE_SOUNDS ? sizeof(CSoundSource) : SOUND_SOURCE_DEPRECATED_SIZE;
				std::vector<unsigned char> Data;
				if(!TransformSoundData(Reader, DataIndex, NumSources, SourceSize,
					   Group.m_AlignWidth, Group.m_AlignHeight, FlipX, FlipY, Data))
					return Fail("sound layer data transform failed");
				if(!SetTransformedData(DataIndex, std::move(Data)))
					return Fail("sound layer shares transformed data block");
			}
		}
	}

	for(int i = 0; i < NumData; i++)
	{
		if(TransformedData[i].has_value() && DataRefCounts[i] != 1)
			return Fail("transformed data block is shared");
	}

	if(!TransformEnvelopes(Reader, Items, FlipX, FlipY))
		return Fail("envelope transform failed");

	CDataFileWriter Writer;
	for(const CItem &Item : Items)
	{
		if(Writer.AddRawItem(Item.m_Type, Item.m_Id, Item.m_Data.size(), Item.m_Data.empty() ? nullptr : Item.m_Data.data()) < 0)
			return Fail("could not write map items");
	}
	for(int i = 0; i < NumData; i++)
	{
		if(TransformedData[i].has_value())
		{
			const std::vector<unsigned char> &Data = *TransformedData[i];
			if(Data.empty() || Data.size() > (size_t)std::numeric_limits<int>::max())
				return Fail("invalid transformed data size");
			if(Writer.AddData(Data.size(), Data.data()) < 0)
				return Fail("could not write transformed data block");
		}
		else
		{
			const unsigned char *pDataBlock;
			size_t DataSize;
			if(!GetDataBlock(Reader, i, pDataBlock, DataSize) || DataSize > (size_t)std::numeric_limits<int>::max())
				return Fail("could not read source data block");
			if(Writer.AddData(DataSize, pDataBlock) < 0)
				return Fail("could not copy source data block");
		}
	}
	// Release the source reader and temporary item/data buffers before
	// allocating the finished output buffer.
	Reader.Close();
	Items.clear();
	Items.shrink_to_fit();
	TransformedData.clear();
	TransformedData.shrink_to_fit();
	Groups.clear();
	Groups.shrink_to_fit();
	Layers.clear();
	Layers.shrink_to_fit();
	DataRefCounts.clear();
	DataRefCounts.shrink_to_fit();
	size_t OutSize = 0;
	void *pOut = Writer.FinishToMemory(&OutSize);
	if(pOut == nullptr || OutSize == 0)
	{
		free(pOut);
		return Fail("could not finish map datafile");
	}
	auto FreeOutput = [](void *p) { free(p); };
	std::unique_ptr<void, decltype(FreeOutput)> OutputGuard(pOut, FreeOutput);
	{
		CMap CheckMap;
		if(!CheckMap.LoadFromMemory("map", "map", pOut, OutSize))
			return Fail("flipped map failed validation");
	}
	*ppOutputData = OutputGuard.release();
	*pOutputSize = OutSize;
	return true;
	}
	catch(const std::exception &Exception)
	{
		log_error("foxnet/map_flip", "failed to flip map: %s", Exception.what());
		return false;
	}
	catch(...)
	{
		log_error("foxnet/map_flip", "failed to flip map: unknown exception");
		return false;
	}
}

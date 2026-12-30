/* (c) Magnus Auvinen. See licence.txt in the root of the distribution for more information. */
/* If you are missing that file, acquire a complete release at teeworlds.com.                */

#include "datafile.h"

#include "uuid_manager.h"

#include <base/bytes.h>
#include <base/dbg.h>
#include <base/fs.h>
#include <base/hash_ctxt.h>
#include <base/io.h>
#include <base/log.h>
#include <base/math.h>
#include <base/mem.h>
#include <base/str.h>

#include <engine/storage.h>

#include <zlib.h>

#include <cstdlib>
#include <exception>
#include <limits>
#include <unordered_set>

static constexpr int MAX_ITEM_TYPE = 0xFFFF;
static constexpr int MAX_ITEM_ID = 0xFFFF;
static constexpr int OFFSET_UUID_TYPE = 0x8000;

static inline void SwapEndianInPlace(void *pObj, size_t Size)
{
#if defined(CONF_ARCH_ENDIAN_BIG)
	swap_endian(pObj, sizeof(int), Size / sizeof(int));
#endif
}

template<typename T>
static inline void SwapEndianInPlace(T *pObj)
{
	static_assert(sizeof(T) % sizeof(int) == 0);
	SwapEndianInPlace(pObj, sizeof(T));
}

static inline int SwapEndianInt(int Number)
{
	SwapEndianInPlace(&Number);
	return Number;
}

class CItemEx
{
public:
	int m_aUuid[UUID_INT_SIZE];

	static CItemEx FromUuid(CUuid Uuid)
	{
		CItemEx Result;
		UuidToInts(Uuid, Result.m_aUuid);
		return Result;
	}

	CUuid ToUuid() const
	{
		return UuidFromInts(m_aUuid);
	}
};

class CDatafileItemType
{
public:
	int m_Type;
	int m_Start;
	int m_Num;
};

class CDatafileItem
{
public:
	unsigned m_TypeAndId;
	int m_Size;

	int Type() const
	{
		return (m_TypeAndId >> 16u) & MAX_ITEM_TYPE;
	}

	int Id() const
	{
		return m_TypeAndId & MAX_ITEM_ID;
	}
};

class CDatafileHeader
{
public:
	char m_aId[4];
	int m_Version;
	int m_Size;
	int m_Swaplen;
	int m_NumItemTypes;
	int m_NumItems;
	int m_NumRawData;
	int m_ItemSize;
	int m_DataSize;

	constexpr size_t SizeOffset()
	{
		// The size of these members is not included in m_Size and m_Swaplen
		return sizeof(m_aId) + sizeof(m_Version) + sizeof(m_Size) + sizeof(m_Swaplen);
	}
};

class CDatafileInfo
{
public:
	CDatafileItemType *m_pItemTypes;
	int *m_pItemOffsets;
	int *m_pDataOffsets;
	int *m_pDataSizes;

	char *m_pItemStart;
};

class CDataProcessorWrapper
{
public:
	FDataProcessor m_DataProcessor;
};

class CDatafile
{
public:
	IOHANDLE m_File;
	unsigned char *m_pOwnedFileData;
	char m_aFullName[IO_MAX_PATH_LENGTH];
	const char *m_pBaseName;
	char m_aPath[IO_MAX_PATH_LENGTH];
	unsigned m_FileSize;
	SHA256_DIGEST m_Sha256;
	unsigned m_Crc;

	CDatafileInfo m_Info;
	CDatafileHeader m_Header;
	int m_DataStartOffset;
	void **m_ppDataPtrs;
	CDataProcessorWrapper **m_ppDataProcessors;
	CDatafileItem **m_ppOverriddenItems;
	int *m_pDataSizes;
	char *m_pData;

	bool ReadFileData(int64_t Offset, void *pDst, unsigned Size) const
	{
		if(m_File)
		{
			if(io_seek(m_File, Offset, EIoSeekOrigin::START) != 0)
				return false;
			return io_read(m_File, pDst, Size) == Size;
		}
		if(m_pOwnedFileData == nullptr || Offset < 0 || (uint64_t)Offset + Size > m_FileSize)
			return false;
		mem_copy(pDst, m_pOwnedFileData + Offset, Size);
		return true;
	}

	int GetFileDataSize(int Index) const
	{
		dbg_assert(Index >= 0 && Index < m_Header.m_NumRawData, "Invalid Index: %d", Index);

		if(Index == m_Header.m_NumRawData - 1)
		{
			return m_Header.m_DataSize - m_Info.m_pDataOffsets[Index];
		}

		return m_Info.m_pDataOffsets[Index + 1] - m_Info.m_pDataOffsets[Index];
	}

	int GetDataSize(int Index) const
	{
		// Invalid data indices may appear in map items
		if(Index < 0 || Index >= m_Header.m_NumRawData)
		{
			return 0;
		}

		if(m_ppDataPtrs[Index] == nullptr)
		{
			if(m_Info.m_pDataSizes != nullptr)
			{
				return m_Info.m_pDataSizes[Index];
			}
			else
			{
				return GetFileDataSize(Index);
			}
		}

		const int Size = m_pDataSizes[Index];
		if(Size < 0)
		{
			return 0; // summarize all errors as zero size
		}
		return Size;
	}

	void *GetData(int Index, bool Swap) const
	{
		// Invalid data indices may appear in map items
		if(Index < 0 || Index >= m_Header.m_NumRawData)
		{
			return nullptr;
		}

		// Data already loaded
		if(m_ppDataPtrs[Index] != nullptr)
		{
			return m_ppDataPtrs[Index];
		}

		// Don't try to load the data again if it previously failed
		if(m_pDataSizes[Index] < 0)
		{
			return nullptr;
		}

		const unsigned DataSize = GetFileDataSize(Index);
		if(m_Info.m_pDataSizes != nullptr)
		{
			// v4 has compressed data
			const unsigned OriginalUncompressedSize = m_Info.m_pDataSizes[Index];
			log_trace("datafile", "loading data. index=%d size=%d uncompressed=%d", Index, DataSize, OriginalUncompressedSize);
			if(OriginalUncompressedSize == 0)
			{
				log_error("datafile", "data size invalid. data will be ignored. index=%d size=%d uncompressed=%d", Index, DataSize, OriginalUncompressedSize);
				m_ppDataPtrs[Index] = nullptr;
				m_pDataSizes[Index] = -1;
				return nullptr;
			}

			// read the compressed data
			void *pCompressedData = malloc(DataSize);
			if(pCompressedData == nullptr)
			{
				log_error("datafile", "out of memory. could not allocate memory for compressed data. index=%d size=%d", Index, DataSize);
				m_ppDataPtrs[Index] = nullptr;
				m_pDataSizes[Index] = -1;
				return nullptr;
			}
			unsigned ActualDataSize = 0;
			if(ReadFileData((int64_t)m_DataStartOffset + m_Info.m_pDataOffsets[Index], pCompressedData, DataSize))
			{
				ActualDataSize = DataSize;
			}
			if(DataSize != ActualDataSize)
			{
				log_error("datafile", "truncation error. could not read all compressed data. index=%d wanted=%d got=%d", Index, DataSize, ActualDataSize);
				free(pCompressedData);
				m_ppDataPtrs[Index] = nullptr;
				m_pDataSizes[Index] = -1;
				return nullptr;
			}

			// decompress the data
			m_ppDataPtrs[Index] = static_cast<char *>(malloc(OriginalUncompressedSize));
			if(m_ppDataPtrs[Index] == nullptr)
			{
				free(pCompressedData);
				log_error("datafile", "out of memory. could not allocate memory for uncompressed data. index=%d size=%d", Index, OriginalUncompressedSize);
				m_pDataSizes[Index] = -1;
				return nullptr;
			}
			unsigned long UncompressedSize = OriginalUncompressedSize;
			const int Result = uncompress(static_cast<Bytef *>(m_ppDataPtrs[Index]), &UncompressedSize, static_cast<Bytef *>(pCompressedData), DataSize);
			free(pCompressedData);
			if(Result != Z_OK || UncompressedSize != OriginalUncompressedSize)
			{
				log_error("datafile", "failed to uncompress data. index=%d result=%d wanted=%d got=%ld", Index, Result, OriginalUncompressedSize, UncompressedSize);
				free(m_ppDataPtrs[Index]);
				m_ppDataPtrs[Index] = nullptr;
				m_pDataSizes[Index] = -1;
				return nullptr;
			}
			m_pDataSizes[Index] = OriginalUncompressedSize;
		}
		else
		{
			log_trace("datafile", "loading data. index=%d size=%d", Index, DataSize);
			m_ppDataPtrs[Index] = malloc(DataSize);
			if(m_ppDataPtrs[Index] == nullptr)
			{
				log_error("datafile", "out of memory. could not allocate memory for uncompressed data. index=%d size=%d", Index, DataSize);
				m_pDataSizes[Index] = -1;
				return nullptr;
			}
			unsigned ActualDataSize = 0;
			if(ReadFileData((int64_t)m_DataStartOffset + m_Info.m_pDataOffsets[Index], m_ppDataPtrs[Index], DataSize))
			{
				ActualDataSize = DataSize;
			}
			if(DataSize != ActualDataSize)
			{
				log_error("datafile", "truncation error. could not read all uncompressed data. index=%d wanted=%d got=%d", Index, DataSize, ActualDataSize);
				free(m_ppDataPtrs[Index]);
				m_ppDataPtrs[Index] = nullptr;
				m_pDataSizes[Index] = -1;
				return nullptr;
			}
			m_pDataSizes[Index] = DataSize;
		}

		if(Swap)
		{
			SwapEndianInPlace(m_ppDataPtrs[Index], m_pDataSizes[Index]);
		}

		if(m_ppDataProcessors[Index] != nullptr)
		{
			const auto [pNewData, NewSize] = m_ppDataProcessors[Index]->m_DataProcessor(m_ppDataPtrs[Index], m_pDataSizes[Index]);
			if(pNewData == nullptr)
			{
				m_ppDataPtrs[Index] = nullptr;
				m_pDataSizes[Index] = -1;
				return nullptr;
			}
			m_ppDataPtrs[Index] = pNewData;
			m_pDataSizes[Index] = NewSize;
		}

		return m_ppDataPtrs[Index];
	}

	void AddDataProcessor(int Index, FDataProcessor DataProcessor) // NOLINT(readability-make-member-function-const)
	{
		dbg_assert(Index >= 0 && Index < m_Header.m_NumRawData, "Index invalid: %d", Index);
		dbg_assert(m_ppDataProcessors[Index] == nullptr, "Data already intercepted: %d", Index);

		m_ppDataProcessors[Index] = new CDataProcessorWrapper;
		m_ppDataProcessors[Index]->m_DataProcessor = std::move(DataProcessor);
	}

	int GetFileItemSize(int Index) const
	{
		dbg_assert(Index >= 0 && Index < m_Header.m_NumItems, "Invalid Index: %d", Index);

		if(m_ppOverriddenItems[Index] != nullptr)
		{
			return m_ppOverriddenItems[Index]->m_Size + sizeof(CDatafileItem);
		}

		if(Index == m_Header.m_NumItems - 1)
		{
			return m_Header.m_ItemSize - m_Info.m_pItemOffsets[Index];
		}

		return m_Info.m_pItemOffsets[Index + 1] - m_Info.m_pItemOffsets[Index];
	}

	int GetItemSize(int Index) const
	{
		return GetFileItemSize(Index) - sizeof(CDatafileItem);
	}

	CDatafileItem *GetItem(int Index) const
	{
		dbg_assert(Index >= 0 && Index < m_Header.m_NumItems, "Invalid Index: %d", Index);

		if(m_ppOverriddenItems[Index] != nullptr)
		{
			return m_ppOverriddenItems[Index];
		}
		return static_cast<CDatafileItem *>(static_cast<void *>(m_Info.m_pItemStart + m_Info.m_pItemOffsets[Index]));
	}

	bool OverrideItemData(int Index, const void *pData, size_t Size) // NOLINT(readability-make-member-function-const)
	{
		const CDatafileItem *pCurrentItem = GetItem(Index);
		dbg_assert(m_ppOverriddenItems[Index] == nullptr, "Item already overridden: %d", Index);
		dbg_assert(Size == 0 || pData != nullptr, "Data missing"); // Items without data are allowed
		dbg_assert(Size <= (size_t)std::numeric_limits<int>::max(), "Data too large");
		dbg_assert(Size % sizeof(int) == 0, "Invalid data boundary");
		m_ppOverriddenItems[Index] = static_cast<CDatafileItem *>(malloc(sizeof(CDatafileItem) + Size));
		if(m_ppOverriddenItems[Index] == nullptr)
		{
			log_error("datafile", "out of memory. could not allocate memory for overridden item data. index=%d size=%" PRIzu, Index, Size);
			return false;
		}
		m_ppOverriddenItems[Index]->m_TypeAndId = pCurrentItem->m_TypeAndId;
		m_ppOverriddenItems[Index]->m_Size = Size;
		if(pData)
		{
			mem_copy(static_cast<void *>(m_ppOverriddenItems[Index] + 1), pData, Size);
		}
		return true;
	}

	bool Validate() const
	{
#define Check(Test, ErrorMessage, ...) \
	do \
	{ \
		if(!(Test)) \
		{ \
			log_error("datafile", "invalid file information: " ErrorMessage, ##__VA_ARGS__); \
			return false; \
		} \
	} while(false)

		// validate item types
		int64_t CountedItems = 0;
		std::unordered_set<int> UsedItemTypes;
		for(int Index = 0; Index < m_Header.m_NumItemTypes; Index++)
		{
			const CDatafileItemType &ItemType = m_Info.m_pItemTypes[Index];
			Check(ItemType.m_Type >= 0 && ItemType.m_Type <= MAX_ITEM_TYPE, "item type has invalid type. index=%d type=%d", Index, ItemType.m_Type);
			const auto [_, Inserted] = UsedItemTypes.insert(ItemType.m_Type);
			Check(Inserted, "item type has duplicate type. index=%d type=%d", Index, ItemType.m_Type);
			Check(ItemType.m_Num > 0, "item type has invalid number of items. index=%d type=%d num=%d", Index, ItemType.m_Type, ItemType.m_Num);
			Check(ItemType.m_Start == CountedItems, "item type has invalid start. index=%d type=%d start=%d", Index, ItemType.m_Type, ItemType.m_Start);
			CountedItems += ItemType.m_Num;
			if(CountedItems > m_Header.m_NumItems)
			{
				break;
			}
		}
		Check(CountedItems == m_Header.m_NumItems, "mismatched number of items in item types. counted=%" PRId64 " header=%d", CountedItems, m_Header.m_NumItems);

		// validate item offsets
		int PrevItemOffset = -1;
		for(int Index = 0; Index < m_Header.m_NumItems; Index++)
		{
			const int Offset = m_Info.m_pItemOffsets[Index];
			if(Index == 0)
			{
				Check(Offset == 0, "first item offset is not zero. offset=%d", Offset);
			}
			else
			{
				Check(Offset % sizeof(int) == 0, "item offset not integer aligned. index=%d offset=%d", Index, Offset);
				Check(Offset > PrevItemOffset, "item offset not greater than previous. index=%d offset=%d previous=%d", Index, Offset, PrevItemOffset);
			}
			Check(Offset < m_Header.m_ItemSize, "item offset larger than total item size. index=%d offset=%d total=%d", Index, Offset, m_Header.m_ItemSize);
			PrevItemOffset = Offset;
		}

		// validate item sizes, types and IDs
		int64_t TotalItemSize = 0;
		for(int TypeIndex = 0; TypeIndex < m_Header.m_NumItemTypes; TypeIndex++)
		{
			std::unordered_set<int> UsedItemIds;
			const CDatafileItemType &ItemType = m_Info.m_pItemTypes[TypeIndex];
			for(int ItemIndex = ItemType.m_Start; ItemIndex < ItemType.m_Start + ItemType.m_Num; ItemIndex++)
			{
				const int FileItemSize = GetFileItemSize(ItemIndex);
				Check(FileItemSize >= (int)sizeof(CDatafileItem), "map item too small for header. type_index=%d item_index=%d size=%d header=%d", TypeIndex, ItemIndex, FileItemSize, (int)sizeof(CDatafileItem));
				const CDatafileItem *pItem = GetItem(ItemIndex);
				Check(pItem->Type() == ItemType.m_Type, "mismatched item type. type_index=%d item_index=%d type=%d expected=%d", TypeIndex, ItemIndex, pItem->Type(), ItemType.m_Type);
				// Many old maps contain duplicate map items of type ITEMTYPE_EX due to a bug in DDNet tools.
				if(pItem->Type() != ITEMTYPE_EX)
				{
					const auto [_, Inserted] = UsedItemIds.insert(pItem->Id());
					Check(Inserted, "map item has duplicate ID. type_index=%d item_index=%d type=%d ID=%d", TypeIndex, ItemIndex, pItem->Type(), pItem->Id());
				}
				Check(pItem->m_Size >= 0, "map item size invalid. type_index=%d item_index=%d size=%d", TypeIndex, ItemIndex, pItem->m_Size);
				Check(pItem->m_Size % sizeof(int) == 0, "map item size not integer aligned. type_index=%d item_index=%d size=%d", TypeIndex, ItemIndex, pItem->m_Size);
				Check(pItem->m_Size == GetItemSize(ItemIndex), "map item size does not match file. type_index=%d item_index=%d size=%d file_size=%d", TypeIndex, ItemIndex, pItem->m_Size, GetItemSize(ItemIndex));
				TotalItemSize += FileItemSize;
				if(TotalItemSize > m_Header.m_ItemSize)
				{
					break;
				}
			}
		}
		Check(TotalItemSize == m_Header.m_ItemSize, "mismatched total item size. expected=%" PRId64 " header=%d", TotalItemSize, m_Header.m_ItemSize);

		// validate data offsets
		int PrevDataOffset = -1;
		for(int Index = 0; Index < m_Header.m_NumRawData; Index++)
		{
			const int Offset = m_Info.m_pDataOffsets[Index];
			if(Index == 0)
			{
				Check(Offset == 0, "first data offset must be zero. offset=%d", Offset);
			}
			else
			{
				Check(Offset > PrevDataOffset, "data offset not greater than previous. index=%d offset=%d previous=%d", Index, Offset, PrevDataOffset);
			}
			Check(Offset < m_Header.m_DataSize, "data offset larger than total data size. index=%d offset=%d total=%d", Index, Offset, m_Header.m_DataSize);
			PrevDataOffset = Offset;
		}

		// validate data sizes
		if(m_Info.m_pDataSizes != nullptr)
		{
			for(int Index = 0; Index < m_Header.m_NumRawData; Index++)
			{
				const int Size = m_Info.m_pDataSizes[Index];
				Check(Size >= 0, "data size invalid. index=%d size=%d", Index, Size);
				if(Size == 0)
				{
					// Data of size zero is not allowed, but due to existing maps with this quirk we instead allow
					// the file to be loaded and fail loading the data in the GetData function if the size is zero.
					log_warn("datafile", "invalid file information: data size invalid. index=%d size=%d", Index, Size);
				}
			}
		}

		return true;
#undef Check
	}
};

CDataFileReader::~CDataFileReader()
{
	Close();
}

CDataFileReader &CDataFileReader::operator=(CDataFileReader &&Other)
{
	m_pDataFile = Other.m_pDataFile;
	Other.m_pDataFile = nullptr;
	return *this;
}

bool CDataFileReader::OpenInternal(const char *pFullName, const char *pPath, IOHANDLE File, unsigned char *pOwnedFileData, int64_t FileSize, unsigned Crc, const SHA256_DIGEST &Sha256)
{
	dbg_assert(m_pDataFile == nullptr, "File already open");

	auto Fail = [&]() {
		if(File)
			io_close(File);
		free(pOwnedFileData);
		return false;
	};

	if(FileSize < (int64_t)sizeof(CDatafileHeader) || FileSize > (int64_t)std::numeric_limits<unsigned>::max())
	{
		log_error("datafile", "invalid file size. size=%" PRId64, FileSize);
		return Fail();
	}

	auto ReadData = [&](int64_t Offset, void *pDst, size_t Size) -> bool {
		if(Size == 0)
			return true;
		if(File)
		{
			if(io_seek(File, Offset, EIoSeekOrigin::START) != 0)
				return false;
			return io_read(File, pDst, Size) == Size;
		}
		if(pOwnedFileData == nullptr || Offset < 0 || Offset > FileSize || Size > (uint64_t)(FileSize - Offset))
			return false;
		mem_copy(pDst, pOwnedFileData + Offset, Size);
		return true;
	};

	// read header
	CDatafileHeader Header;
	if(!ReadData(0, &Header, sizeof(Header)))
	{
		log_error("datafile", "could not read file header. file truncated or not a datafile.");
		return Fail();
	}

	// check header magic
	if((Header.m_aId[0] != 'A' || Header.m_aId[1] != 'T' || Header.m_aId[2] != 'A' || Header.m_aId[3] != 'D') &&
		(Header.m_aId[0] != 'D' || Header.m_aId[1] != 'A' || Header.m_aId[2] != 'T' || Header.m_aId[3] != 'A'))
	{
		log_error("datafile", "wrong header magic. magic=%x%x%x%x", Header.m_aId[0], Header.m_aId[1], Header.m_aId[2], Header.m_aId[3]);
		return Fail();
	}

	SwapEndianInPlace(&Header);

	// check header version
	if(Header.m_Version != 3 && Header.m_Version != 4)
	{
		log_error("datafile", "unsupported header version. version=%d", Header.m_Version);
		return Fail();
	}

	// validate header information
	if(Header.m_NumItemTypes < 0 ||
		Header.m_NumItemTypes > MAX_ITEM_TYPE + 1 ||
		Header.m_NumItems < 0 ||
		Header.m_NumRawData < 0 ||
		Header.m_ItemSize < 0 ||
		Header.m_ItemSize % sizeof(int) != 0 ||
		Header.m_DataSize < 0)
	{
		log_error("datafile", "invalid header information. num_types=%d num_items=%d num_data=%d item_size=%d data_size=%d",
			Header.m_NumItemTypes, Header.m_NumItems, Header.m_NumRawData, Header.m_ItemSize, Header.m_DataSize);
		return Fail();
	}

	// calculate and validate sizes
	int64_t Size = 0;
	Size += (int64_t)Header.m_NumItemTypes * sizeof(CDatafileItemType);
	Size += (int64_t)Header.m_NumItems * sizeof(int);
	Size += (int64_t)Header.m_NumRawData * sizeof(int);
	int64_t SizeFix = 0;
	if(Header.m_Version == 4) // v4 has uncompressed data sizes as well
	{
		// The size of the uncompressed data sizes was not included in
		// Header.m_Size and Header.m_Swaplen of version 4 maps prior
		// to commit 3dd1ea0d8f6cb442ac41bd223279f41d1ed1b2bb. We also
		// support loading maps created prior to this commit by fixing
		// the sizes transparently when loading.
		SizeFix = (int64_t)Header.m_NumRawData * sizeof(int);
		Size += SizeFix;
	}
	Size += Header.m_ItemSize;

	if((int64_t)sizeof(Header) + Size + (int64_t)Header.m_DataSize != FileSize)
	{
		log_error("datafile", "invalid header data size or truncated file. data_size=%d file_size=%" PRId64, Header.m_DataSize, FileSize);
		return Fail();
	}

	const int64_t HeaderFileSize = (int64_t)Header.m_Size + Header.SizeOffset();
	if(HeaderFileSize != FileSize)
	{
		if(SizeFix != 0 && HeaderFileSize + SizeFix == FileSize)
		{
			log_warn("datafile", "fixing invalid header size. size=%d fix=+%" PRId64, Header.m_Size, SizeFix);
			Header.m_Size += SizeFix;
		}
		else
		{
			log_error("datafile", "invalid header size or truncated file. size=%" PRId64 " actual=%" PRId64, HeaderFileSize, FileSize);
			return Fail();
		}
	}

	const int64_t HeaderSwaplen = (int64_t)Header.m_Swaplen + Header.SizeOffset();
	const int64_t FileSizeSwaplen = FileSize - Header.m_DataSize;
	if(HeaderSwaplen != FileSizeSwaplen)
	{
		if(Header.m_Swaplen % sizeof(int) == 0 && SizeFix != 0 && HeaderSwaplen + SizeFix == FileSizeSwaplen)
		{
			log_warn("datafile", "fixing invalid header swaplen. swaplen=%d fix=+%" PRId64, Header.m_Swaplen, SizeFix);
			Header.m_Swaplen += SizeFix;
		}
		else
		{
			log_error("datafile", "invalid header swaplen or truncated file. swaplen=%" PRId64 " actual=%" PRId64, HeaderSwaplen, FileSizeSwaplen);
			return Fail();
		}
	}

	constexpr int64_t MaxAllocSize = (int64_t)2 * 1024 * 1024 * 1024;
	int64_t AllocSize = Size;
	AllocSize += sizeof(CDatafile); // add space for info structure
	AllocSize += (int64_t)Header.m_NumRawData * sizeof(void *); // add space for data pointers
	AllocSize += (int64_t)Header.m_NumRawData * sizeof(CDataProcessorWrapper *); // add space for data interceptors
	AllocSize += (int64_t)Header.m_NumItems * sizeof(CDatafileItem *); // add space for item overrides
	AllocSize += (int64_t)Header.m_NumRawData * sizeof(int); // add space for data sizes
	if(AllocSize > MaxAllocSize)
	{
		log_error("datafile", "file too large. alloc_size=%" PRId64 " max=%" PRId64, AllocSize, MaxAllocSize);
		return Fail();
	}

	CDatafile *pTmpDataFile = static_cast<CDatafile *>(malloc(AllocSize));
	if(pTmpDataFile == nullptr)
	{
		log_error("datafile", "out of memory. could not allocate memory for datafile. alloc_size=%" PRId64, AllocSize);
		return Fail();
	}
	pTmpDataFile->m_Header = Header;
	pTmpDataFile->m_DataStartOffset = sizeof(CDatafileHeader) + Size;
	pTmpDataFile->m_ppDataPtrs = (void **)(pTmpDataFile + 1);
	pTmpDataFile->m_ppDataProcessors = (CDataProcessorWrapper **)(pTmpDataFile->m_ppDataPtrs + Header.m_NumRawData);
	pTmpDataFile->m_ppOverriddenItems = (CDatafileItem **)(pTmpDataFile->m_ppDataProcessors + Header.m_NumRawData);
	pTmpDataFile->m_pDataSizes = (int *)(pTmpDataFile->m_ppOverriddenItems + Header.m_NumItems);
	pTmpDataFile->m_pData = (char *)(pTmpDataFile->m_pDataSizes + Header.m_NumRawData);
	pTmpDataFile->m_File = nullptr;
	pTmpDataFile->m_pOwnedFileData = nullptr;
	str_copy(pTmpDataFile->m_aFullName, pFullName);
	pTmpDataFile->m_pBaseName = fs_filename(pTmpDataFile->m_aFullName);
	str_copy(pTmpDataFile->m_aPath, pPath);
	pTmpDataFile->m_FileSize = FileSize;
	pTmpDataFile->m_Sha256 = Sha256;
	pTmpDataFile->m_Crc = Crc;

	// clear the data pointers and sizes
	mem_zero(pTmpDataFile->m_ppDataPtrs, Header.m_NumRawData * sizeof(void *));
	mem_zero(pTmpDataFile->m_ppDataProcessors, Header.m_NumRawData * sizeof(CDataProcessorWrapper *));
	mem_zero(pTmpDataFile->m_ppOverriddenItems, Header.m_NumItems * sizeof(CDatafileItem *));
	mem_zero(pTmpDataFile->m_pDataSizes, Header.m_NumRawData * sizeof(int));

	// read types, offsets, sizes and item data
	if(!ReadData(sizeof(Header), pTmpDataFile->m_pData, Size))
	{
		free(pTmpDataFile);
		log_error("datafile", "truncation error. could not read all item data. wanted=%" PRId64, Size);
		return Fail();
	}

	// The swap len also includes the size of the header (without the size offset), but the header was already swapped above.
	const int64_t DataSwapLen = pTmpDataFile->m_Header.m_Swaplen - (int)(sizeof(Header) - Header.SizeOffset());
	dbg_assert(DataSwapLen == Size, "Swap len and file size mismatch");
	SwapEndianInPlace(pTmpDataFile->m_pData, DataSwapLen);

	pTmpDataFile->m_Info.m_pItemTypes = (CDatafileItemType *)pTmpDataFile->m_pData;
	pTmpDataFile->m_Info.m_pItemOffsets = (int *)&pTmpDataFile->m_Info.m_pItemTypes[pTmpDataFile->m_Header.m_NumItemTypes];
	pTmpDataFile->m_Info.m_pDataOffsets = &pTmpDataFile->m_Info.m_pItemOffsets[pTmpDataFile->m_Header.m_NumItems];
	if(pTmpDataFile->m_Header.m_Version == 4) // v4 has uncompressed data sizes as well
	{
		pTmpDataFile->m_Info.m_pDataSizes = &pTmpDataFile->m_Info.m_pDataOffsets[pTmpDataFile->m_Header.m_NumRawData];
		pTmpDataFile->m_Info.m_pItemStart = (char *)&pTmpDataFile->m_Info.m_pDataSizes[pTmpDataFile->m_Header.m_NumRawData];
	}
	else
	{
		pTmpDataFile->m_Info.m_pDataSizes = nullptr;
		pTmpDataFile->m_Info.m_pItemStart = (char *)&pTmpDataFile->m_Info.m_pDataOffsets[pTmpDataFile->m_Header.m_NumRawData];
	}

	if(!pTmpDataFile->Validate())
	{
		free(pTmpDataFile);
		return Fail();
	}

	pTmpDataFile->m_File = File;
	pTmpDataFile->m_pOwnedFileData = pOwnedFileData;
	m_pDataFile = pTmpDataFile;
	log_trace("datafile", "loading done. name='%s' path='%s'", pFullName, pPath);

	return true;
}

bool CDataFileReader::Open(const char *pFullName, IStorage *pStorage, const char *pPath, int StorageType)
{
	dbg_assert(m_pDataFile == nullptr, "File already open");

	log_trace("datafile", "loading '%s' from '%s'", pFullName, pPath);

	IOHANDLE File = pStorage->OpenFile(pPath, IOFLAG_READ, StorageType);
	if(!File)
	{
		log_error("datafile", "failed to open file '%s' for reading", pPath);
		return false;
	}

	// determine size and hashes of the file and store them
	int64_t FileSize = 0;
	unsigned Crc = 0;
	SHA256_DIGEST Sha256;
	{
		SHA256_CTX Sha256Ctxt;
		sha256_init(&Sha256Ctxt);
		unsigned char aBuffer[64 * 1024];
		while(true)
		{
			const unsigned Bytes = io_read(File, aBuffer, sizeof(aBuffer));
			if(Bytes == 0)
				break;
			FileSize += Bytes;
			Crc = crc32(Crc, aBuffer, Bytes);
			sha256_update(&Sha256Ctxt, aBuffer, Bytes);
		}
		Sha256 = sha256_finish(&Sha256Ctxt);
		if(io_seek(File, 0, EIoSeekOrigin::START) != 0)
		{
			io_close(File);
			log_error("datafile", "could not seek to start after calculating hashes");
			return false;
		}
	}

	return OpenInternal(pFullName, pPath, File, nullptr, FileSize, Crc, Sha256);
}

bool CDataFileReader::OpenFromMemory(const char *pFullName, const char *pPath, const void *pData, size_t Size)
{
	dbg_assert(m_pDataFile == nullptr, "File already open");

	if(pData == nullptr || Size == 0 || Size > (size_t)std::numeric_limits<unsigned>::max())
	{
		log_error("datafile", "invalid memory datafile. size=%" PRIzu, Size);
		return false;
	}

	unsigned char *pCopy = static_cast<unsigned char *>(malloc(Size));
	if(pCopy == nullptr)
	{
		log_error("datafile", "out of memory. could not copy memory datafile. size=%" PRIzu, Size);
		return false;
	}
	mem_copy(pCopy, pData, Size);

	const unsigned Crc = crc32(0, pCopy, Size);
	const SHA256_DIGEST Sha256 = sha256(pCopy, Size);
	return OpenInternal(pFullName, pPath, nullptr, pCopy, (int64_t)Size, Crc, Sha256);
}

bool CDataFileReader::Open(IStorage *pStorage, const char *pPath, int StorageType)
{
	char aFilename[IO_MAX_PATH_LENGTH];
	fs_split_file_extension(fs_filename(pPath), aFilename, sizeof(aFilename));
	return Open(aFilename, pStorage, pPath, StorageType);
}

void CDataFileReader::Close()
{
	if(!m_pDataFile)
	{
		return;
	}

	for(int i = 0; i < m_pDataFile->m_Header.m_NumRawData; i++)
	{
		free(m_pDataFile->m_ppDataPtrs[i]);
		delete m_pDataFile->m_ppDataProcessors[i];
	}

	for(int i = 0; i < m_pDataFile->m_Header.m_NumItems; i++)
	{
		free(m_pDataFile->m_ppOverriddenItems[i]);
	}

	if(m_pDataFile->m_File)
		io_close(m_pDataFile->m_File);
	free(m_pDataFile->m_pOwnedFileData);
	free(m_pDataFile);
	m_pDataFile = nullptr;
}

bool CDataFileReader::IsOpen() const
{
	return m_pDataFile != nullptr;
}

IOHANDLE CDataFileReader::File() const
{
	if(!m_pDataFile)
		return nullptr;
	return m_pDataFile->m_File;
}

int CDataFileReader::GetDataSize(int Index) const
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	return m_pDataFile->GetDataSize(Index);
}

void *CDataFileReader::GetData(int Index)
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	return m_pDataFile->GetData(Index, false);
}

void *CDataFileReader::GetDataSwapped(int Index)
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	return m_pDataFile->GetData(Index, true);
}

const char *CDataFileReader::GetDataString(int Index)
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	if(Index == -1)
	{
		return "";
	}

	const int DataSize = GetDataSize(Index);
	if(!DataSize)
	{
		return nullptr;
	}

	const char *pData = static_cast<const char *>(GetData(Index));
	if(pData == nullptr || mem_has_null(pData, DataSize - 1) || pData[DataSize - 1] != '\0' || !str_utf8_check(pData))
	{
		return nullptr;
	}
	return pData;
}

void CDataFileReader::AddDataProcessor(int Index, FDataProcessor DataProcessor)
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	m_pDataFile->AddDataProcessor(Index, std::move(DataProcessor));
}

void CDataFileReader::UnloadData(int Index)
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	if(Index < 0 || Index >= m_pDataFile->m_Header.m_NumRawData)
		return;

	// Don't try to load the data again if it previously failed
	if(m_pDataFile->m_pDataSizes[Index] < 0)
		return;

	free(m_pDataFile->m_ppDataPtrs[Index]);
	m_pDataFile->m_ppDataPtrs[Index] = nullptr;
	m_pDataFile->m_pDataSizes[Index] = 0;
}

int CDataFileReader::NumData() const
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	return m_pDataFile->m_Header.m_NumRawData;
}

int CDataFileReader::GetItemSize(int Index) const
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	return m_pDataFile->GetItemSize(Index);
}

int CDataFileReader::GetExternalItemType(int InternalType, CUuid *pUuid)
{
	if(InternalType <= OFFSET_UUID_TYPE || InternalType == ITEMTYPE_EX)
	{
		if(pUuid)
		{
			*pUuid = UUID_ZEROED;
		}
		return InternalType;
	}

	const int TypeIndex = FindItemIndex(ITEMTYPE_EX, InternalType);
	if(TypeIndex < 0 || GetItemSize(TypeIndex) < (int)sizeof(CItemEx))
	{
		if(pUuid)
		{
			*pUuid = UUID_ZEROED;
		}
		return InternalType;
	}

	const CItemEx *pItemEx = static_cast<const CItemEx *>(GetItem(TypeIndex));
	const CUuid Uuid = pItemEx->ToUuid();
	if(pUuid)
	{
		*pUuid = Uuid;
	}
	// Propagate UUID_UNKNOWN, it doesn't hurt.
	return g_UuidManager.LookupUuid(Uuid);
}

int CDataFileReader::GetInternalItemType(int ExternalType)
{
	if(ExternalType < OFFSET_UUID)
	{
		return ExternalType;
	}

	const CUuid Uuid = g_UuidManager.GetUuid(ExternalType);
	int Start, Num;
	GetType(ITEMTYPE_EX, &Start, &Num);
	for(int Index = Start; Index < Start + Num; Index++)
	{
		if(GetItemSize(Index) < (int)sizeof(CItemEx))
		{
			continue;
		}
		int Id;
		if(Uuid == static_cast<const CItemEx *>(GetItem(Index, nullptr, &Id))->ToUuid())
		{
			return Id;
		}
	}
	return -1;
}

void *CDataFileReader::GetItem(int Index, int *pType, int *pId, CUuid *pUuid)
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	CDatafileItem *pItem = m_pDataFile->GetItem(Index);
	const int ExternalType = GetExternalItemType(pItem->Type(), pUuid);
	if(pType)
	{
		*pType = ExternalType;
	}
	if(pId)
	{
		*pId = pItem->Id();
	}
	return static_cast<void *>(pItem + 1);
}

void *CDataFileReader::GetRawItem(int Index, int *pType, int *pId)
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	CDatafileItem *pItem = m_pDataFile->GetItem(Index);
	if(pType)
	{
		*pType = pItem->Type();
	}
	if(pId)
	{
		*pId = pItem->Id();
	}
	return static_cast<void *>(pItem + 1);
}

void CDataFileReader::GetType(int Type, int *pStart, int *pNum)
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	*pStart = 0;
	*pNum = 0;

	const int InternalType = GetInternalItemType(Type);
	for(int Index = 0; Index < m_pDataFile->m_Header.m_NumItemTypes; Index++)
	{
		const CDatafileItemType &ItemType = m_pDataFile->m_Info.m_pItemTypes[Index];
		if(ItemType.m_Type == InternalType)
		{
			*pStart = ItemType.m_Start;
			*pNum = ItemType.m_Num;
			return;
		}
	}
}

int CDataFileReader::FindItemIndex(int Type, int Id)
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	int Start, Num;
	GetType(Type, &Start, &Num);
	for(int Index = Start; Index < Start + Num; Index++)
	{
		const CDatafileItem *pItem = m_pDataFile->GetItem(Index);
		if(pItem->Id() == Id)
		{
			return Index;
		}
	}
	return -1;
}

void *CDataFileReader::FindItem(int Type, int Id)
{
	const int Index = FindItemIndex(Type, Id);
	if(Index < 0)
	{
		return nullptr;
	}
	return GetItem(Index);
}

bool CDataFileReader::OverrideItemData(int Index, const void *pData, size_t Size)
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	return m_pDataFile->OverrideItemData(Index, pData, Size);
}

int CDataFileReader::NumItems() const
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	return m_pDataFile->m_Header.m_NumItems;
}

const char *CDataFileReader::FullName() const
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	return m_pDataFile->m_aFullName;
}

const char *CDataFileReader::BaseName() const
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	return m_pDataFile->m_pBaseName;
}

const char *CDataFileReader::Path() const
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	return m_pDataFile->m_aPath;
}

SHA256_DIGEST CDataFileReader::Sha256() const
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	return m_pDataFile->m_Sha256;
}

unsigned CDataFileReader::Crc() const
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	return m_pDataFile->m_Crc;
}

int CDataFileReader::Size() const
{
	dbg_assert(m_pDataFile != nullptr, "File not open");

	return m_pDataFile->m_FileSize;
}

CDataFileWriter::CDataFileWriter()
{
	m_File = nullptr;
}

CDataFileWriter::~CDataFileWriter()
{
	if(m_File)
	{
		io_close(m_File);
		m_File = nullptr;
	}

	for(CItemInfo &ItemInfo : m_vItems)
	{
		free(ItemInfo.m_pData);
	}

	for(CDataInfo &DataInfo : m_vDatas)
	{
		free(DataInfo.m_pUncompressedData);
		free(DataInfo.m_pCompressedData);
	}
}

bool CDataFileWriter::Open(class IStorage *pStorage, const char *pFilename, int StorageType)
{
	dbg_assert(!m_File, "File already open");
	m_File = pStorage->OpenFile(pFilename, IOFLAG_WRITE, StorageType);
	return m_File != nullptr;
}

int CDataFileWriter::GetTypeFromIndex(int Index) const
{
	return ITEMTYPE_EX - Index - 1;
}

int CDataFileWriter::GetExtendedItemTypeIndex(int Type, const CUuid *pUuid)
{
	if((Type == -1 && pUuid == nullptr) || (Type != -1 && Type < OFFSET_UUID))
	{
		log_error("datafile", "invalid extended item type. type=%d", Type);
		return -1;
	}

	int Index = 0;
	if(Type == -1)
	{
		// Unknown type, search for UUID
		for(const auto &ExtendedItemType : m_vExtendedItemTypes)
		{
			if(ExtendedItemType.m_Uuid == *pUuid)
			{
				return Index;
			}
			++Index;
		}
	}
	else
	{
		for(const auto &ExtendedItemType : m_vExtendedItemTypes)
		{
			if(ExtendedItemType.m_Type == Type)
			{
				return Index;
			}
			++Index;
		}
	}

	// Extended item types use internal IDs 0x8001..0xFFFE.
	if(Index >= ITEMTYPE_EX - OFFSET_UUID_TYPE - 1)
	{
		log_error("datafile", "too many extended item types");
		return -1;
	}

	// Type not found, add it.
	const CUuid Uuid = Type == -1 ? *pUuid : g_UuidManager.GetUuid(Type);
	CExtendedItemType ExtendedType;
	ExtendedType.m_Type = Type;
	ExtendedType.m_Uuid = Uuid;
	try
	{
		m_vExtendedItemTypes.emplace_back(ExtendedType);
	}
	catch(const std::exception &Exception)
	{
		log_error("datafile", "failed to add extended item type: %s", Exception.what());
		return -1;
	}

	const CItemEx ItemEx = CItemEx::FromUuid(Uuid);
	if(AddItemInternal(ITEMTYPE_EX, GetTypeFromIndex(Index), sizeof(ItemEx), &ItemEx) < 0)
	{
		m_vExtendedItemTypes.pop_back();
		return -1;
	}
	return Index;
}

int CDataFileWriter::AddItemInternal(int Type, int Id, size_t Size, const void *pData)
{
	if(m_RawItems || Type < 0 || Type > MAX_ITEM_TYPE || Id < 0 || Id > MAX_ITEM_ID ||
		(Size > 0 && pData == nullptr) || Size > (size_t)std::numeric_limits<int>::max() ||
		Size % sizeof(int) != 0 || m_vItems.size() >= (size_t)std::numeric_limits<int>::max())
	{
		log_error("datafile", "invalid item. type=%d id=%d size=%" PRIzu, Type, Id, Size);
		return -1;
	}

	const int NumItems = m_vItems.size();
	void *pCopy = nullptr;
	if(Size > 0)
	{
		pCopy = malloc(Size);
		if(pCopy == nullptr)
		{
			log_error("datafile", "out of memory. could not allocate item. size=%" PRIzu, Size);
			return -1;
		}
		mem_copy(pCopy, pData, Size);
	}

	bool ItemAdded = false;
	try
	{
		m_vItems.emplace_back();
		ItemAdded = true;
		CItemInfo &Info = m_vItems.back();
		Info.m_Type = Type;
		Info.m_Id = Id;
		Info.m_Size = Size;
		Info.m_pData = pCopy;

		// link
		auto [It, Inserted] = m_ItemTypes.try_emplace(Type);
		CItemTypeInfo &ItemType = It->second;
		Info.m_Prev = ItemType.m_Last;
		Info.m_Next = -1;

		if(ItemType.m_Last != -1)
		{
			m_vItems[ItemType.m_Last].m_Next = NumItems;
		}
		ItemType.m_Last = NumItems;

		if(ItemType.m_First == -1)
		{
			ItemType.m_First = NumItems;
		}

		ItemType.m_Num++;
		return NumItems;
	}
	catch(const std::exception &Exception)
	{
		if(ItemAdded)
			m_vItems.pop_back();
		free(pCopy);
		log_error("datafile", "failed to add item: %s", Exception.what());
		return -1;
	}
}

int CDataFileWriter::AddItem(int Type, int Id, size_t Size, const void *pData, const CUuid *pUuid)
{
	if(m_RawItems)
	{
		log_error("datafile", "cannot mix raw and regular items");
		return -1;
	}
	if(!((Type >= 0 && Type <= MAX_ITEM_TYPE) || Type >= OFFSET_UUID || (Type == -1 && pUuid != nullptr)))
	{
		log_error("datafile", "invalid item type. type=%d", Type);
		return -1;
	}
	if(Id < 0 || Id > MAX_ITEM_ID)
	{
		log_error("datafile", "invalid item id. id=%d", Id);
		return -1;
	}
	if((Size > 0 && pData == nullptr) || Size > (size_t)std::numeric_limits<int>::max() || Size % sizeof(int) != 0 ||
		m_vItems.size() >= (size_t)std::numeric_limits<int>::max())
	{
		log_error("datafile", "invalid item data. size=%" PRIzu, Size);
		return -1;
	}

	if(Type == -1 || Type >= OFFSET_UUID)
	{
		const int Index = GetExtendedItemTypeIndex(Type, pUuid);
		if(Index < 0)
			return -1;
		Type = GetTypeFromIndex(Index);
	}

	return AddItemInternal(Type, Id, Size, pData);
}

int CDataFileWriter::AddRawItem(int Type, int Id, size_t Size, const void *pData)
{
	if(!m_RawItems && (!m_vItems.empty() || !m_ItemTypes.empty()))
	{
		log_error("datafile", "cannot mix raw and regular items");
		return -1;
	}
	if(Type < 0 || Type > MAX_ITEM_TYPE || Id < 0 || Id > MAX_ITEM_ID ||
		Size > (size_t)std::numeric_limits<int>::max() || Size % sizeof(int) != 0 ||
		m_vItems.size() >= (size_t)std::numeric_limits<int>::max() || (Size > 0 && pData == nullptr))
	{
		log_error("datafile", "invalid raw item. type=%d id=%d size=%" PRIzu, Type, Id, Size);
		return -1;
	}

	void *pCopy = nullptr;
	if(Size > 0)
	{
		pCopy = malloc(Size);
		if(pCopy == nullptr)
		{
			log_error("datafile", "out of memory. could not allocate raw item. size=%" PRIzu, Size);
			return -1;
		}
		mem_copy(pCopy, pData, Size);
	}

	try
	{
		const int NumItems = m_vItems.size();
		m_vItems.emplace_back();
		CItemInfo &Info = m_vItems.back();
		Info.m_Type = Type;
		Info.m_Id = Id;
		Info.m_Size = Size;
		Info.m_Next = -1;
		Info.m_Prev = -1;
		Info.m_pData = pCopy;
		m_RawItems = true;
		return NumItems;
	}
	catch(const std::exception &Exception)
	{
		free(pCopy);
		log_error("datafile", "failed to add raw item: %s", Exception.what());
		return -1;
	}
}

int CDataFileWriter::AddData(size_t Size, const void *pData, ECompressionLevel CompressionLevel)
{
	if(Size == 0 || pData == nullptr || Size > (size_t)std::numeric_limits<int>::max() ||
		m_vDatas.size() >= (size_t)std::numeric_limits<int>::max() ||
		(CompressionLevel != COMPRESSION_DEFAULT && CompressionLevel != COMPRESSION_BEST))
	{
		log_error("datafile", "invalid data block. size=%" PRIzu, Size);
		return -1;
	}

	void *pCopy = malloc(Size);
	if(pCopy == nullptr)
	{
		log_error("datafile", "out of memory. could not allocate data block. size=%" PRIzu, Size);
		return -1;
	}
	mem_copy(pCopy, pData, Size);

	try
	{
		CDataInfo Info;
		Info.m_pUncompressedData = pCopy;
		Info.m_UncompressedSize = Size;
		Info.m_pCompressedData = nullptr;
		Info.m_CompressedSize = 0;
		Info.m_CompressionLevel = CompressionLevel;
		m_vDatas.emplace_back(Info);
		return m_vDatas.size() - 1;
	}
	catch(const std::exception &Exception)
	{
		free(pCopy);
		log_error("datafile", "failed to add data block: %s", Exception.what());
		return -1;
	}
}

int CDataFileWriter::AddDataSwapped(size_t Size, const void *pData)
{
	if(Size == 0 || pData == nullptr || Size > (size_t)std::numeric_limits<int>::max() ||
		m_vDatas.size() >= (size_t)std::numeric_limits<int>::max() || Size % sizeof(int) != 0)
	{
		log_error("datafile", "invalid swapped data block. size=%" PRIzu, Size);
		return -1;
	}

#if defined(CONF_ARCH_ENDIAN_BIG)
	void *pSwapped = malloc(Size); // temporary buffer that we use during compression
	if(pSwapped == nullptr)
	{
		log_error("datafile", "out of memory. could not allocate swapped data block. size=%" PRIzu, Size);
		return -1;
	}
	mem_copy(pSwapped, pData, Size);
	swap_endian(pSwapped, sizeof(int), Size / sizeof(int));
	int Index = AddData(Size, pSwapped);
	free(pSwapped);
	return Index;
#else
	return AddData(Size, pData);
#endif
}

int CDataFileWriter::AddDataString(const char *pStr)
{
	if(pStr == nullptr)
	{
		log_error("datafile", "invalid empty string data");
		return -1;
	}

	if(pStr[0] == '\0')
	{
		return -1;
	}
	return AddData(str_length(pStr) + 1, pStr);
}

static bool CompressionLevelToZlib(CDataFileWriter::ECompressionLevel CompressionLevel, int &Out)
{
	switch(CompressionLevel)
	{
	case CDataFileWriter::COMPRESSION_DEFAULT:
		Out = Z_DEFAULT_COMPRESSION;
		return true;
	case CDataFileWriter::COMPRESSION_BEST:
		Out = Z_BEST_COMPRESSION;
		return true;
	default:
		log_error("datafile", "invalid compression level: %d", static_cast<int>(CompressionLevel));
		return false;
	}
}

class CDatafileWriterOutput
{
public:
	virtual ~CDatafileWriterOutput() = default;
	virtual void Write(const void *pData, size_t Size) = 0;
};

class CDatafileWriterFileOutput : public CDatafileWriterOutput
{
	IOHANDLE m_File;

public:
	CDatafileWriterFileOutput(IOHANDLE File) :
		m_File(File) {}

	void Write(const void *pData, size_t Size) override
	{
		io_write(m_File, pData, Size);
	}
};

class CDatafileWriterMemoryOutput : public CDatafileWriterOutput
{
public:
	std::vector<unsigned char> m_vData;

	void Write(const void *pData, size_t Size) override
	{
		const unsigned char *pBytes = static_cast<const unsigned char *>(pData);
		m_vData.insert(m_vData.end(), pBytes, pBytes + Size);
	}
};

bool CDataFileWriter::FinishInternal(CDatafileWriterOutput &Output)
{
	if(m_RawItems && !m_ItemTypes.empty())
	{
		log_error("datafile", "invalid mixed raw and regular item state");
		return false;
	}
	if(m_vItems.size() > (size_t)std::numeric_limits<int>::max() ||
		m_vDatas.size() > (size_t)std::numeric_limits<int>::max())
	{
		log_error("datafile", "too many items or data blocks");
		return false;
	}

	// Compress data. This takes the majority of the time when saving a datafile,
	// so it's delayed until the end so it can be off-loaded to another thread.
	for(CDataInfo &DataInfo : m_vDatas)
	{
		if(DataInfo.m_pCompressedData != nullptr)
			continue;
		if(DataInfo.m_pUncompressedData == nullptr || DataInfo.m_UncompressedSize <= 0)
		{
			log_error("datafile", "invalid uncompressed data block state");
			return false;
		}
		int Level;
		if(!CompressionLevelToZlib(DataInfo.m_CompressionLevel, Level))
			return false;
		unsigned long CompressedSize = compressBound((uLong)DataInfo.m_UncompressedSize);
		if(CompressedSize == 0 || CompressedSize > (unsigned long)std::numeric_limits<int>::max())
		{
			log_error("datafile", "compressed data size overflow. size=%lu", CompressedSize);
			return false;
		}
		void *pCompressed = malloc(CompressedSize);
		if(pCompressed == nullptr)
		{
			log_error("datafile", "out of memory. could not allocate compressed data. size=%lu", CompressedSize);
			return false;
		}
		unsigned long OutSize = CompressedSize;
		const int Result = compress2(static_cast<Bytef *>(pCompressed), &OutSize,
			static_cast<Bytef *>(DataInfo.m_pUncompressedData),
			(uLong)DataInfo.m_UncompressedSize, Level);
		if(Result != Z_OK || OutSize == 0 || OutSize > (unsigned long)std::numeric_limits<int>::max())
		{
			log_error("datafile", "zlib compression failed with error %d", Result);
			free(pCompressed);
			return false;
		}
		DataInfo.m_pCompressedData = pCompressed;
		DataInfo.m_CompressedSize = (int)OutSize;
		free(DataInfo.m_pUncompressedData);
		DataInfo.m_pUncompressedData = nullptr;
	}

	class CTypeEntry
	{
	public:
		int m_Type;
		int m_Start;
		int m_Num;
	};
	std::vector<CTypeEntry> vTypes;
	std::vector<int> vOrder;

	auto ValidateItem = [](const CItemInfo &Item) {
		return Item.m_Type >= 0 && Item.m_Type <= MAX_ITEM_TYPE &&
		       Item.m_Id >= 0 && Item.m_Id <= MAX_ITEM_ID &&
		       Item.m_Size >= 0 && Item.m_Size <= std::numeric_limits<int>::max() &&
		       Item.m_Size % sizeof(int) == 0 &&
		       (Item.m_Size == 0 || Item.m_pData != nullptr);
	};

	if(m_RawItems)
	{
		// Raw items are emitted in insertion order. Valid datafiles group all
		// items of a type together, so derive the type entries from runs.
		for(size_t i = 0; i < m_vItems.size();)
		{
			if(!ValidateItem(m_vItems[i]))
			{
				log_error("datafile", "invalid raw item in writer state");
				return false;
			}
			size_t j = i + 1;
			while(j < m_vItems.size() && m_vItems[j].m_Type == m_vItems[i].m_Type)
			{
				if(!ValidateItem(m_vItems[j]))
				{
					log_error("datafile", "invalid raw item in writer state");
					return false;
				}
				j++;
			}
			if(i > (size_t)std::numeric_limits<int>::max() || j - i > (size_t)std::numeric_limits<int>::max())
			{
				log_error("datafile", "raw item count overflow");
				return false;
			}
			vTypes.push_back({m_vItems[i].m_Type, (int)i, (int)(j - i)});
			for(size_t k = i; k < j; k++)
				vOrder.push_back((int)k);
			i = j;
		}
	}
	else
	{
		int ItemCount = 0;
		for(const auto &[Type, ItemType] : m_ItemTypes)
		{
			if(Type > MAX_ITEM_TYPE || ItemType.m_Num <= 0 ||
				ItemType.m_First < 0 || (size_t)ItemType.m_First >= m_vItems.size() ||
				ItemType.m_Last < 0 || (size_t)ItemType.m_Last >= m_vItems.size() ||
				ItemCount > std::numeric_limits<int>::max() - ItemType.m_Num)
			{
				log_error("datafile", "invalid item type state. type=%u", (unsigned)Type);
				return false;
			}
			vTypes.push_back({Type, ItemCount, ItemType.m_Num});
			int Count = 0;
			for(int ItemIndex = ItemType.m_First; ItemIndex != -1; ItemIndex = m_vItems[ItemIndex].m_Next)
			{
				if(ItemIndex < 0 || (size_t)ItemIndex >= m_vItems.size() || Count >= ItemType.m_Num)
				{
					log_error("datafile", "invalid item list. type=%u", (unsigned)Type);
					return false;
				}
				const CItemInfo &Item = m_vItems[ItemIndex];
				if(!ValidateItem(Item) || Item.m_Type != Type)
				{
					log_error("datafile", "invalid item in list. type=%u", (unsigned)Type);
					return false;
				}
				vOrder.push_back(ItemIndex);
				Count++;
			}
			if(Count != ItemType.m_Num)
			{
				log_error("datafile", "item list count mismatch. type=%u count=%d expected=%d", (unsigned)Type, Count, ItemType.m_Num);
				return false;
			}
			ItemCount += ItemType.m_Num;
		}
		if(ItemCount != (int)m_vItems.size())
		{
			log_error("datafile", "total item count mismatch. count=%d expected=%" PRIzu, ItemCount, m_vItems.size());
			return false;
		}
	}
	if(vOrder.size() != m_vItems.size() ||
		vTypes.size() > (size_t)std::numeric_limits<int>::max())
	{
		log_error("datafile", "item order count mismatch");
		return false;
	}

	// Calculate total size of items
	int64_t ItemSize = 0;
	for(const CItemInfo &ItemInfo : m_vItems)
	{
		ItemSize += ItemInfo.m_Size;
		ItemSize += sizeof(CDatafileItem);
		if(ItemSize > (int64_t)std::numeric_limits<int>::max())
		{
			log_error("datafile", "item data size overflow");
			return false;
		}
	}

	// Calculate total size of data
	int64_t DataSize = 0;
	for(const CDataInfo &DataInfo : m_vDatas)
	{
		if(DataInfo.m_CompressedSize <= 0 || DataInfo.m_pCompressedData == nullptr)
		{
			log_error("datafile", "invalid compressed data block state");
			return false;
		}
		DataSize += DataInfo.m_CompressedSize;
		if(DataSize > (int64_t)std::numeric_limits<int>::max())
		{
			log_error("datafile", "compressed data size overflow");
			return false;
		}
	}

	// Calculate complete file size
	const int64_t TypesSize = (int64_t)vTypes.size() * (int64_t)sizeof(CDatafileItemType);
	const int64_t HeaderSize = sizeof(CDatafileHeader);
	const int64_t OffsetCount = (int64_t)m_vItems.size() + (int64_t)m_vDatas.size() * 2;
	const int64_t OffsetSize = OffsetCount * (int64_t)sizeof(int); // ItemOffsets, DataOffsets, DataUncompressedSizes
	const int64_t SwapSize = HeaderSize + TypesSize + OffsetSize + ItemSize;
	const int64_t FileSize = SwapSize + DataSize;

	if(FileSize > (int64_t)std::numeric_limits<int>::max())
	{
		log_error("datafile", "file size too large. size=%" PRId64, FileSize);
		return false;
	}

	// Construct and write header
	{
		CDatafileHeader Header;
		Header.m_aId[0] = 'D';
		Header.m_aId[1] = 'A';
		Header.m_aId[2] = 'T';
		Header.m_aId[3] = 'A';
		Header.m_Version = 4;
		Header.m_Size = (int)(FileSize - Header.SizeOffset());
		Header.m_Swaplen = (int)(SwapSize - Header.SizeOffset());
		Header.m_NumItemTypes = (int)vTypes.size();
		Header.m_NumItems = (int)m_vItems.size();
		Header.m_NumRawData = (int)m_vDatas.size();
		Header.m_ItemSize = (int)ItemSize;
		Header.m_DataSize = (int)DataSize;

		SwapEndianInPlace(&Header);
		Output.Write(&Header, sizeof(Header));
	}

	// Write item types
	for(const CTypeEntry &Type : vTypes)
	{
		CDatafileItemType Info;
		Info.m_Type = Type.m_Type;
		Info.m_Start = Type.m_Start;
		Info.m_Num = Type.m_Num;

		SwapEndianInPlace(&Info);
		Output.Write(&Info, sizeof(Info));
	}

	// Write item offsets in item order
	int ItemOffset = 0;
	for(int ItemIndex : vOrder)
	{
		const int ItemOffsetWrite = SwapEndianInt(ItemOffset);
		Output.Write(&ItemOffsetWrite, sizeof(ItemOffsetWrite));
		ItemOffset += m_vItems[ItemIndex].m_Size + sizeof(CDatafileItem);
	}

	// Write data offsets
	int DataOffset = 0;
	for(const CDataInfo &DataInfo : m_vDatas)
	{
		const int DataOffsetWrite = SwapEndianInt(DataOffset);
		Output.Write(&DataOffsetWrite, sizeof(DataOffsetWrite));
		DataOffset += DataInfo.m_CompressedSize;
	}

	// Write data uncompressed sizes
	for(const CDataInfo &DataInfo : m_vDatas)
	{
		const int UncompressedSizeWrite = SwapEndianInt(DataInfo.m_UncompressedSize);
		Output.Write(&UncompressedSizeWrite, sizeof(UncompressedSizeWrite));
	}

	// Write items in item order
	for(int ItemIndex : vOrder)
	{
		CDatafileItem Item;
		Item.m_TypeAndId = ((unsigned)m_vItems[ItemIndex].m_Type << 16u) | (unsigned)m_vItems[ItemIndex].m_Id;
		Item.m_Size = m_vItems[ItemIndex].m_Size;

		SwapEndianInPlace(&Item);
		Output.Write(&Item, sizeof(Item));

		if(m_vItems[ItemIndex].m_pData != nullptr)
		{
			SwapEndianInPlace(m_vItems[ItemIndex].m_pData, m_vItems[ItemIndex].m_Size);
			Output.Write(m_vItems[ItemIndex].m_pData, m_vItems[ItemIndex].m_Size);
			free(m_vItems[ItemIndex].m_pData);
			m_vItems[ItemIndex].m_pData = nullptr;
		}
	}

	// Write data
	for(CDataInfo &DataInfo : m_vDatas)
	{
		Output.Write(DataInfo.m_pCompressedData, DataInfo.m_CompressedSize);
		free(DataInfo.m_pCompressedData);
		DataInfo.m_pCompressedData = nullptr;
	}
	return true;
}

void CDataFileWriter::Finish()
{
	if(m_File == nullptr)
	{
		log_error("datafile", "file not open");
		return;
	}

	CDatafileWriterFileOutput Output(m_File);
	if(!FinishInternal(Output))
		log_error("datafile", "failed to finish datafile");

	io_close(m_File);
	m_File = nullptr;
}

void *CDataFileWriter::FinishToMemory(size_t *pSize)
{
	if(m_File != nullptr)
	{
		log_error("datafile", "file already open");
		return nullptr;
	}
	if(pSize == nullptr)
	{
		log_error("datafile", "size pointer missing");
		return nullptr;
	}
	*pSize = 0;

	try
	{
		CDatafileWriterMemoryOutput Output;
		if(!FinishInternal(Output))
			return nullptr;

		if(Output.m_vData.empty() || Output.m_vData.size() > (size_t)std::numeric_limits<int>::max())
		{
			log_error("datafile", "invalid finished datafile size. size=%" PRIzu, Output.m_vData.size());
			return nullptr;
		}
		void *pData = malloc(Output.m_vData.size());
		if(pData == nullptr)
		{
			log_error("datafile", "out of memory. could not allocate finished datafile. size=%" PRIzu, Output.m_vData.size());
			return nullptr;
		}
		mem_copy(pData, Output.m_vData.data(), Output.m_vData.size());
		*pSize = Output.m_vData.size();
		return pData;
	}
	catch(const std::exception &Exception)
	{
		log_error("datafile", "failed to finish datafile: %s", Exception.what());
		return nullptr;
	}
	catch(...)
	{
		log_error("datafile", "failed to finish datafile: unknown exception");
		return nullptr;
	}
}

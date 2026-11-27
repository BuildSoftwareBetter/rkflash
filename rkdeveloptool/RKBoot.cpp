/*
 * (C) Copyright 2017 Fuzhou Rockchip Electronics Co., Ltd
 * Seth Liu 2017.03.01
 *
 * SPDX-License-Identifier:	GPL-2.0+
 */

#include "RKBoot.h"
extern UINT CRC_32(PBYTE pData, UINT ulSize);
bool CRKBoot::GetRc4DisableFlag()
{
	return m_bRc4Disable;
}
bool CRKBoot::GetSignFlag()
{
	return m_bSignFlag;
}
UINT CRKBoot::GetVersion()
{
	return m_version;
}
UINT CRKBoot::GetMergeVersion()
{
	return m_mergeVersion;
}
STRUCT_RKTIME CRKBoot::GetReleaseTime()
{
	return m_releaseTime;
}
ENUM_RKDEVICE_TYPE CRKBoot::GetSupportDevice()
{
	return m_supportDevice;
}
UCHAR CRKBoot::GetEntry471Count()
{
	return m_471Count;
}
UCHAR CRKBoot::GetEntry472Count()
{
	return m_472Count;
}
UCHAR CRKBoot::GetEntryLoaderCount()
{
	return m_loaderCount;
}
bool CRKBoot::CrcCheck()
{
	UINT*pOldCrc,ulNewCrc;
	pOldCrc = (UINT*)(m_BootData+(m_BootSize-4));
	ulNewCrc = CRC_32(m_BootData,m_BootSize-4);
	return (*pOldCrc==ulNewCrc)?true:false;
}
bool CRKBoot::SaveEntryFile(ENUM_RKBOOTENTRY type,UCHAR ucIndex,string fileName)
{
	DWORD dwOffset;
	UCHAR ucCount,ucSize;
	switch ( type )
	{
	case ENTRY471:
		dwOffset = m_471Offset;
		ucCount = m_471Count;
		ucSize = m_471Size;
		break;
	case ENTRY472:
		dwOffset = m_472Offset;
		ucCount = m_472Count;
		ucSize = m_472Size;
		break;
	case ENTRYLOADER:
		dwOffset = m_loaderOffset;
		ucCount = m_loaderCount;
		ucSize = m_loaderSize;
		break;
	default:
		return false;
	}
	if (ucIndex >= ucCount)
	{
		return false;
	}
	PSTRUCT_RKBOOT_ENTRY pEntry;
	pEntry = (PSTRUCT_RKBOOT_ENTRY)(m_BootData+dwOffset+(ucSize*ucIndex));
	FILE *file=NULL;
	file = fopen(fileName.c_str(),"wb+");
	if ( !file )
	{
		return false;
	}
	fwrite(m_BootData+pEntry->dwDataOffset,1,pEntry->dwDataSize,file);
	fclose(file);
	return true;
}
bool CRKBoot::GetEntryProperty(ENUM_RKBOOTENTRY type,UCHAR ucIndex,DWORD &dwSize,DWORD &dwDelay,char *pName)
{
	DWORD dwOffset;
	UCHAR ucCount,ucSize;
	switch ( type )
	{
	case ENTRY471:
		dwOffset = m_471Offset;
		ucCount = m_471Count;
		ucSize = m_471Size;
		break;
	case ENTRY472:
		dwOffset = m_472Offset;
		ucCount = m_472Count;
		ucSize = m_472Size;
		break;
	case ENTRYLOADER:
		dwOffset = m_loaderOffset;
		ucCount = m_loaderCount;
		ucSize = m_loaderSize;//Loader长度生成时已经512对齐
		break;
	default:
		return false;
	}
	if (ucIndex >= ucCount)
	{
		return false;
	}
	PSTRUCT_RKBOOT_ENTRY pEntry;
	pEntry = (PSTRUCT_RKBOOT_ENTRY)(m_BootData+dwOffset+(ucSize*ucIndex));
	dwDelay = pEntry->dwDataDelay;
	dwSize = pEntry->dwDataSize;
	if (pName)
	{
		WCHAR_To_char(pEntry->szName,pName,20);
	}
	return true;
}
bool CRKBoot::GetEntryData(ENUM_RKBOOTENTRY type,UCHAR ucIndex,PBYTE lpData)
{
	DWORD dwOffset;
	UCHAR ucCount,ucSize;
	switch ( type )
	{
	case ENTRY471:
		dwOffset = m_471Offset;
		ucCount = m_471Count;
		ucSize = m_471Size;
		break;
	case ENTRY472:
		dwOffset = m_472Offset;
		ucCount = m_472Count;
		ucSize = m_472Size;
		break;
	case ENTRYLOADER:
		dwOffset = m_loaderOffset;
		ucCount = m_loaderCount;
		ucSize = m_loaderSize;
		break;
	default:
		return false;
	}
	if (ucIndex >= ucCount)
	{
		return false;
	}
	PSTRUCT_RKBOOT_ENTRY pEntry;
	pEntry = (PSTRUCT_RKBOOT_ENTRY)(m_BootData+dwOffset+(ucSize*ucIndex));
	memcpy(lpData,m_BootData+pEntry->dwDataOffset,pEntry->dwDataSize);
	return true;
}
char CRKBoot::GetIndexByName(ENUM_RKBOOTENTRY type,char *pName)
{
	DWORD dwOffset;
	UCHAR ucCount,ucSize;
	switch ( type )
	{
	case ENTRY471:
		dwOffset = m_471Offset;
		ucCount = m_471Count;
		ucSize = m_471Size;
		break;
	case ENTRY472:
		dwOffset = m_472Offset;
		ucCount = m_472Count;
		ucSize = m_472Size;
		break;
	case ENTRYLOADER:
		dwOffset = m_loaderOffset;
		ucCount = m_loaderCount;
		ucSize = m_loaderSize;
		break;
	default:
		return -1;
	}

	for (UCHAR i=0;i<ucCount;i++)
	{
		PSTRUCT_RKBOOT_ENTRY pEntry;
		pEntry = (PSTRUCT_RKBOOT_ENTRY)(m_BootData+dwOffset+(ucSize*i));

		char szName[20];
		WCHAR_To_char(pEntry->szName,szName,20);

		if (strcasecmp(pName,szName)==0)
		{
			return i;
		}
	}
	return -1;
}
CRKBoot::~CRKBoot()
{
	if (m_BootData!=NULL)
	{
		delete []m_BootData;
	}
}

CRKBoot::CRKBoot(PBYTE lpBootData,DWORD dwBootSize,bool &bCheck)
{
	Rc4DisableFlag.setContainer(this);
	Rc4DisableFlag.getter(&CRKBoot::GetRc4DisableFlag);
	SignFlag.setContainer(this);
	SignFlag.getter(&CRKBoot::GetSignFlag);
	Version.setContainer(this);
	Version.getter(&CRKBoot::GetVersion);
	MergeVersion.setContainer(this);
	MergeVersion.getter(&CRKBoot::GetMergeVersion);
	ReleaseTime.setContainer(this);
	ReleaseTime.getter(&CRKBoot::GetReleaseTime);
	SupportDevice.setContainer(this);
	SupportDevice.getter(&CRKBoot::GetSupportDevice);
	Entry471Count.setContainer(this);
	Entry471Count.getter(&CRKBoot::GetEntry471Count);
	Entry472Count.setContainer(this);
	Entry472Count.getter(&CRKBoot::GetEntry472Count);
	EntryLoaderCount.setContainer(this);
	EntryLoaderCount.getter(&CRKBoot::GetEntryLoaderCount);
	bCheck = true;
	if (lpBootData!=NULL)
	{
		m_BootData=lpBootData;
		m_BootSize=dwBootSize;
		bCheck=CrcCheck();
		if (!bCheck)
		{
			return;
		}
		PSTRUCT_RKBOOT_HEAD pBootHead;
		pBootHead = (PSTRUCT_RKBOOT_HEAD)(m_BootData);
		if (( pBootHead->uiTag!=0x544F4F42)&&(pBootHead->uiTag!=0x2052444C))
		{
			bCheck=false;
			return;
		}
		// 新版 "LDR " 头在 dwMergeVersion 之后多一个字节(ucRc4Flag)，后续字段整体后移 1 字节，
		// 而旧版 STRUCT_RKBOOT_HEAD 无该字段。此处按偏移解析，并用条目区间合法性自动识别布局。
		struct HeadLayout {
			int timeOff; int chipOff;
			int c471; int o471; int s471;
			int c472; int o472; int s472;
			int cLdr; int oLdr; int sLdr;
			int signOff; int rc4Off;
		};
		static const HeadLayout kOldLayout = { 14, 20, 24, 25, 29, 30, 31, 35, 36, 37, 41, 42, 43 };
		static const HeadLayout kNewLayout = { 15, 21, 25, 26, 30, 31, 32, 36, 37, 38, 42, 43, 44 };

		auto ReadU16 = [&](int off) -> USHORT {
			USHORT v; memcpy(&v, m_BootData + off, 2); return v;
		};
		auto ReadU32 = [&](int off) -> DWORD {
			DWORD v; memcpy(&v, m_BootData + off, 4); return v;
		};
		// 校验某组条目表：条目大小、偏移与每条数据区间都要落在文件内
		auto EntriesValid = [&](const HeadLayout &L, int countOff, int offOff, int sizeOff) -> bool {
			UCHAR cnt = (UCHAR)m_BootData[countOff];
			DWORD off = ReadU32(offOff);
			UCHAR sz = (UCHAR)m_BootData[sizeOff];
			if (cnt == 0)
				return sz >= (UCHAR)sizeof(STRUCT_RKBOOT_ENTRY);
			if (sz < (UCHAR)sizeof(STRUCT_RKBOOT_ENTRY))
				return false;
			if (off < 0x40 || (UINT64)off + (UINT64)cnt * sz > m_BootSize)
				return false;
			for (UCHAR i = 0; i < cnt; i++) {
				PSTRUCT_RKBOOT_ENTRY pEntry = (PSTRUCT_RKBOOT_ENTRY)(m_BootData + off + i * sz);
				if (pEntry->dwDataOffset < off || (UINT64)pEntry->dwDataOffset + pEntry->dwDataSize > m_BootSize)
					return false;
			}
			return true;
		};
		auto LayoutValid = [&](const HeadLayout &L) -> bool {
			return EntriesValid(L, L.c471, L.o471, L.s471) &&
				EntriesValid(L, L.c472, L.o472, L.s472) &&
				EntriesValid(L, L.cLdr, L.oLdr, L.sLdr);
		};

		const HeadLayout *pLayout = NULL;
		if (LayoutValid(kNewLayout))
			pLayout = &kNewLayout;
		else if (LayoutValid(kOldLayout))
			pLayout = &kOldLayout;
		if (pLayout == NULL) {
			bCheck = false;
			return;
		}
		const HeadLayout &L = *pLayout;

		m_bRc4Disable = ((UCHAR)m_BootData[L.rc4Off] != 0);
		m_bSignFlag = ((UCHAR)m_BootData[L.signOff] == 'S');
		m_version = ReadU32(6);
		m_mergeVersion = ReadU32(10);
		m_BootHeadSize = ReadU16(4);
		m_releaseTime.usYear = ReadU16(L.timeOff);
		m_releaseTime.ucMonth = (BYTE)m_BootData[L.timeOff + 2];
		m_releaseTime.ucDay = (BYTE)m_BootData[L.timeOff + 3];
		m_releaseTime.ucHour = (BYTE)m_BootData[L.timeOff + 4];
		m_releaseTime.ucMinute = (BYTE)m_BootData[L.timeOff + 5];
		m_releaseTime.ucSecond = (BYTE)m_BootData[L.timeOff + 6];
		m_supportDevice = (ENUM_RKDEVICE_TYPE)ReadU32(L.chipOff);

		m_471Offset = ReadU32(L.o471);
		m_471Count = (UCHAR)m_BootData[L.c471];
		m_471Size = (UCHAR)m_BootData[L.s471];

		m_472Offset = ReadU32(L.o472);
		m_472Count = (UCHAR)m_BootData[L.c472];
		m_472Size = (UCHAR)m_BootData[L.s472];

		m_loaderOffset = ReadU32(L.oLdr);
		m_loaderCount = (UCHAR)m_BootData[L.cLdr];
		m_loaderSize = (UCHAR)m_BootData[L.sLdr];

		memcpy(m_crc,m_BootData+(m_BootSize-4),4);
	}
	else
	{
		bCheck = false;
		m_BootData=NULL;
	}
}
void CRKBoot::WCHAR_To_wchar(WCHAR *src,wchar_t *dst,int len)
{
	int i;
	memset(dst,0,len*sizeof(wchar_t));
	for (i=0;i<len;i++)
	{
		memcpy(dst,src,2);
		src++;
		dst++;
	}
}
void CRKBoot::WCHAR_To_char(WCHAR *src,char *dst,int len)
{
	int i;
	memset(dst,0,len*sizeof(char));
	for (i=0;i<len;i++)
	{
		memcpy(dst,src,1);
		src++;
		dst++;
	}
}


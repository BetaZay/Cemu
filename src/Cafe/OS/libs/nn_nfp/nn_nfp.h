#pragma once
#include "Cafe/OS/RPL/COSModule.h"

namespace nn::nfp
{
	uint32 NFCGetTagInfo(uint32 index, uint32 timeout, MPTR functionPtr, void* userParam);

	COSModule* GetModule();
}

void nnNfp_load();
void nnNfp_update();
void nnNfp_reset();

bool nnNfp_isInitialized();
// Zero when the guest has no outstanding amiibo detection request.
uint64 nnNfp_getAmiiboDetectionId();
bool nnNfp_touchNfcTagFromFile(const fs::path& filePath, uint32* nfcError);
// Accept physical pages only while the original request is still waiting for a figure.
bool nnNfp_touchAmiibo(std::span<const uint8> pages, uint64 detectionId, std::pair<uint64, uint64> session,
                      const std::string& serviceSession, uint32 generation, bool canWrite);

#define NFP_STATE_NONE			(0)
#define NFP_STATE_INIT			(1)
#define NFP_STATE_RW_SEARCH		(2)
#define NFP_STATE_RW_ACTIVE		(3)
#define NFP_STATE_RW_DEACTIVE	(4)
#define NFP_STATE_RW_MOUNT		(5)
#define NFP_STATE_UNEXPECTED	(6)
#define NFP_STATE_RW_MOUNT_ROM	(7)

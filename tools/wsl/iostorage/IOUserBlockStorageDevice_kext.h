/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu: IOStorageFamily の IOUserBlockStorageDevice (DriverKit の dext の口。iig が作るヘッダが要る) の
 * 代わり。yadokari-xnu には dext が無いので、IOBlockStorageDriver が使う「型の確かめ」と getPerfControlClient
 * だけを残す (OSDynamicCast が成り立つことは無い)。tools/wsl/iostorage/build-kext.sh が元のヘッダと置き換える
 */
#ifndef YDK_IOUSERBLOCKSTORAGEDEVICE_KEXT_H
#define YDK_IOUSERBLOCKSTORAGEDEVICE_KEXT_H
#include <IOKit/storage/IOBlockStorageDevice.h>

class IOPerfControlClient;
class IOUserBlockStorageDevice : public IOBlockStorageDevice
{
	OSDeclareAbstractStructors(IOUserBlockStorageDevice);
public:
	IOPerfControlClient *getPerfControlClient() { return NULL; }
};
#endif

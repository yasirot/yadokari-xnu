/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu: IOUserBlockStorageDevice の代わりのクラスの登録 (IOUserBlockStorageDevice_kext.h を見よ)
 */
#include "IOUserBlockStorageDevice_kext.h"

OSDefineMetaClassAndAbstractStructors(IOUserBlockStorageDevice, IOBlockStorageDevice)

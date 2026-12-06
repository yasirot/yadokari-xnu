/*
 * SPDX-License-Identifier: MIT
 *
 * <HIDDriverKit/IOHIDDevice.h> の代わり (tools/wsl/hid/build-kext.sh)。本物は iig が HIDDriverKit/IOHIDDevice.iig から
 * 作る宣言で、カーネルの IOHIDDevice (IOKit/hid/IOHIDDevice.h の OSDeclareDefaultStructorsWithDispatch) は
 * IOHIDDevice_Methods と IOHIDDevice_KernelMethods を読む。vtable に入るのは Dispatch (IOService の上書きで、新しい
 * 欄ではない) だけで、ほかは仮想でない (iig の出力の IOService_Methods と同じ形)。DriverKit の口 (dext との
 * やり取り) は yadokari-xnu の入力の kext が使わないので宣言しない
 */
#ifndef YDK_HIDDRIVERKIT_IOHIDDEVICE_H
#define YDK_HIDDRIVERKIT_IOHIDDEVICE_H

#define IOHIDDevice_Methods \
public:\
    virtual kern_return_t\
    Dispatch(const IORPC rpc) APPLE_KEXT_OVERRIDE;\
    static kern_return_t\
    _Dispatch(IOHIDDevice * self, const IORPC rpc);

#define IOHIDDevice_KernelMethods

#endif

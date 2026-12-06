import os
_R = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..')).replace('\\', '/')  # リポジトリの根
W = _R + '/download/work/'
B = _R + '/build/play/gfx-kexts/'
KEXTS = {
 'apfs': W+'kdk26-apfs/System/Library/Extensions/apfs.kext/Contents/MacOS/apfs',
 'AppleCredentialManager': W+'kdk26-apfs/System/Library/Extensions/AppleCredentialManager.kext/Contents/MacOS/AppleCredentialManager',
 'AppleEffaceableStorage': W+'kdk26-apfs/System/Library/Extensions/AppleEffaceableStorage.kext/Contents/MacOS/AppleEffaceableStorage',
 'AppleEFIRuntime': W+'kdk26-apfs/System/Library/Extensions/AppleEFIRuntime.kext/Contents/MacOS/AppleEFIRuntime',
 'AppleEFINVRAM': W+'kdk26-apfs/System/Library/Extensions/AppleEFIRuntime.kext/Contents/PlugIns/AppleEFINVRAM.kext/Contents/MacOS/AppleEFINVRAM',
 'AppleImage4': W+'kdk26-apfs/System/Library/Extensions/AppleImage4.kext/Contents/MacOS/AppleImage4',
 'AppleKeyStore': W+'kdk26-apfs/System/Library/Extensions/AppleKeyStore.kext/Contents/MacOS/AppleKeyStore',
 'CoreAnalyticsFamily': W+'kdk26-apfs/System/Library/Extensions/CoreAnalyticsFamily.kext/Contents/MacOS/CoreAnalyticsFamily',
 'corecrypto': W+'kdk26-apfs/System/Library/Extensions/corecrypto.kext/Contents/MacOS/corecrypto',
 'CoreTrust': W+'kdk26-apfs/System/Library/Extensions/CoreTrust.kext/Contents/MacOS/CoreTrust',
 'IOHIDFamily': W+'hid26/IOHIDFamily.kext/Contents/MacOS/IOHIDFamily',
 'IOReportFamily': W+'hid26/IOReportFamily.kext/Contents/MacOS/IOReportFamily',
 'AppleGPUWrangler': W+'kdk26-kc/AppleGPUWrangler.kext/Contents/MacOS/AppleGPUWrangler',
 'AppleGraphicsDeviceControl': W+'kdk26-kc/AppleGraphicsDeviceControl.kext/Contents/MacOS/AppleGraphicsDeviceControl',
 'IOACPIFamily': W+'kdk26-kc/IOACPIFamily.kext/Contents/MacOS/IOACPIFamily',
 'IOBluetoothFamily': W+'kdk26-kc/IOBluetoothFamily.kext/Contents/MacOS/IOBluetoothFamily',
 'lifs': W+'kdk26-kc/lifs.kext/Contents/MacOS/lifs',
 'IONetworkingFamily': W+'kdk26-net/IONetworkingFamily.kext/Contents/MacOS/IONetworkingFamily',
 'IOGraphicsFamily': B+'IOGraphicsFamily.kext/IOGraphicsFamily',
 'IOSurface': B+'IOSurface.kext/Contents/MacOS/IOSurface',
}

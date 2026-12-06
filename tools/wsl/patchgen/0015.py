#!/usr/bin/env python3
# patches/xnu/0015 (起動の引数 ydk_iouc=1 で IOServiceOpen を記録する) を作る。
#   python3 -I tools/wsl/patchgen/0015.py
# Recovery の GUI を出すとき、WindowServer や hidd が IOKit の装置 (IOFramebuffer、IOHIDEventService など) を開けたか
# どうかが外から見えない (multi-user ではシェルが無く、ioreg も打てない)。XNU は断った時だけ IOLog を出す。
# is_io_service_open_extended の終わりで、プロセスの名前、装置のクラス、接続の種類、結果、作った user client の
# クラスを出す。arch 層からは見えない所 (IOKit の MIG の口の中) なので XNU を変える。
import os, sys
sys.path.insert(0, os.path.dirname(__file__))
from common import make_patch

HEADER = """From: yasirot <none@none.com>
Subject: [PATCH 0015] iokit: log IOServiceOpen when ydk_iouc is set

When bringing up the macOS GUI on the user-mode XNU, there is no shell in
multi-user boot to inspect which IOKit services WindowServer or hidd
managed to open; the kernel only logs some failures. When YDK_XNU_USER is
defined and the boot-arg ydk_iouc=1 is given, print every
is_io_service_open_extended call with the caller's process name, the
service class, the connect type, the result and the user client class.
Builds without YDK_XNU_USER are unchanged.

"""

EDITS = {
    "iokit/Kernel/IOUserClient.cpp": [
        ("""IOTaskRegistryCompatibilityMatching(task_t task, OSDictionary * matching)
{
	matching->setObject(gIOServiceNotificationUserKey, kOSBooleanTrue);""", """IOTaskRegistryCompatibilityMatching(task_t task, OSDictionary * matching)
{
#if defined(YDK_XNU_USER)
	/* yadokari-xnu: boot-arg ydk_iouc=2 also logs the matching dictionaries user space asks for (patch 0015) */
	{
		static int ydk_iouc_m = -1;
		if (ydk_iouc_m < 0) {
			int ydk_v = 0;
			ydk_iouc_m = PE_parse_boot_argn("ydk_iouc", &ydk_v, sizeof(ydk_v)) && ydk_v >= 2;
		}
		if (ydk_iouc_m) {
			char ydk_name[2 * MAXCOMLEN + 1] = "";
			proc_selfname(ydk_name, sizeof(ydk_name));
			OSSerialize * ydk_s = OSSerialize::withCapacity(256);
			if (ydk_s && matching->serialize(ydk_s)) {
				printf("ydk_iouc: %s match %.400s\\n", ydk_name, ydk_s->text());
			}
			OSSafeReleaseNULL(ydk_s);
		}
	}
#endif
	matching->setObject(gIOServiceNotificationUserKey, kOSBooleanTrue);"""),
        ("""	}while (false);

	*connection = client;
	*result = res;

	return err;
}

/* Routine io_service_close */""", """	}while (false);

#if defined(YDK_XNU_USER)
	/* yadokari-xnu: boot-arg ydk_iouc=1 logs every IOServiceOpen (patch 0015) */
	{
		static int ydk_iouc = -1;
		if (ydk_iouc < 0) {
			int ydk_v = 0;
			ydk_iouc = PE_parse_boot_argn("ydk_iouc", &ydk_v, sizeof(ydk_v)) && ydk_v;
		}
		if (ydk_iouc) {
			char ydk_name[2 * MAXCOMLEN + 1] = "";
			proc_selfname(ydk_name, sizeof(ydk_name));
			IOService * ydk_svc = OSDynamicCast(IOService, _service);
			printf("ydk_iouc: %s open %s type %u -> %#x%s%s\\n", ydk_name,
			    ydk_svc ? ydk_svc->getMetaClass()->getClassName() : "?", connect_type, res,
			    client ? " client " : "", client ? client->getMetaClass()->getClassName() : "");
		}
	}
#endif

	*connection = client;
	*result = res;

	return err;
}

/* Routine io_service_close */"""),
    ],
}

make_patch("0015-iokit-log-IOServiceOpen-when-ydk_iouc-is-set.patch", HEADER, EDITS)

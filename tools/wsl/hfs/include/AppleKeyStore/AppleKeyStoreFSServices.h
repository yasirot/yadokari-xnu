/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu: AppleKeyStore (閉じたソースの kext) の非公開の見出しの代わり。hfs の hfs_iokit.h が読む。
 * macOS の hfs はデータ保護 (CONFIG_PROTECT) を使わないので、型と鍵の口の表の形だけあればよい。プラットフォームが
 * 鍵の口 (kAKSFileSystemKeyServices) を答えないので、hfs の鍵の関数は ENXIO を返す
 */
#ifndef YDK_APPLEKEYSTOREFSSERVICES_H
#define YDK_APPLEKEYSTOREFSSERVICES_H
#include <stdint.h>
#include <sys/cprotect.h>

typedef struct aks_cred_s *aks_cred_t;
typedef uint8_t *aks_wrapped_key_t;
typedef uint8_t *aks_raw_key_t;

typedef struct {
	int (*unwrap_key)(aks_cred_t access, const aks_wrapped_key_t wrapped_key_in, aks_raw_key_t key_out);
	int (*rewrap_key)(aks_cred_t access, cp_key_class_t dp_class, const aks_wrapped_key_t wrapped_key_in,
	    aks_wrapped_key_t wrapped_key_out);
	int (*new_key)(aks_cred_t access, cp_key_class_t dp_class, aks_raw_key_t key_out, aks_wrapped_key_t wrapped_key_out);
	int (*backup_key)(aks_cred_t access, const aks_wrapped_key_t wrapped_key_in, aks_wrapped_key_t wrapped_key_out);
} aks_file_system_key_services_t;

#define kAKSFileSystemKeyServices "AKSFileSystemKeyServices"
#endif

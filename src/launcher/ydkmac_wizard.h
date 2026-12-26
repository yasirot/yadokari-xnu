/* SPDX-License-Identifier: MIT */
/* ydkmac_wizard.h: 新規 macOS IPSW インストールウィザード (純 Win32 ネイティブ・Per-Monitor DPI v2 対応) */
#ifndef YDKMAC_WIZARD_H
#define YDKMAC_WIZARD_H

#include <windows.h>
#include <stddef.h>

/*
 * モーダルウィザードを開く。
 * インストール完了時は 1 を返し、out_image に作成された target.img のパスを入れる。
 * キャンセルまたは未完了なら 0。
 */
int ydk_show_install_wizard(HWND parent, HINSTANCE inst, const wchar_t *root, const wchar_t *default_base_dir, wchar_t *out_image,
			    size_t out_image_cap);

/*
 * 既存の IPSW ARM64e 環境に対して高速化キャッシュ (AOT) を後付け作成／再作成するモーダル進捗ダイアログ。
 * 完了時は 1、中止・失敗時は 0。
 */
int ydk_show_aot_dialog(HWND parent, HINSTANCE inst, const wchar_t *root, const wchar_t *ipsw_dir, const wchar_t *version,
			const wchar_t *label, int force_rebuild);

/*
 * 初心者向けの初回セットアップガイド (smc-keys.txt / smbios.txt / amfikeys.txt の状態確認と導入)。
 * いずれかのファイルを導入した場合は 1、変更なしは 0。
 */
int ydk_show_setup_guide(HWND parent, HINSTANCE inst, const wchar_t *root);

#endif

/*
 * SPDX-License-Identifier: MIT
 *
 * 入力 (ydkd-xnu の --fb のウィンドウのキーボードとマウス。hostinput.c。host ops 版 19 の input_*)
 */
#ifndef YDKD_HOSTINPUT_H
#define YDKD_HOSTINPUT_H

#include <windows.h>
#include <stdint.h>
#include "../xnu-arch/include/ydk_xnu/host.h"

/* CPU 0 を起こす関数 (main.c が渡す。ウィンドウのスレッドから呼ぶ) */
void hostinput_init(void (*wake)(void));
volatile int32_t *hostinput_mailbox(void);
/* 溜まった入力を古い順に 1 つ (カーネルのスレッドから直に呼ばれる。Win32 を呼ばない) */
int32_t YDK_SYSV hostinput_poll(struct ydk_input_event *ev);

/*
 * ウィンドウの手続き (hostfb.c) から。扱ったら 1 (DefWindowProc に渡さない)
 */
int hostinput_message(HWND hw, UINT msg, WPARAM wp, LPARAM lp);

/* 試験の入力 (YDK_INPUT_TEST、YDK_INPUT_FILE)。ウィンドウを作った後で呼ぶ (ウィンドウのスレッド) */
void hostinput_test_start(HWND hw);

/* ゲストにシステム終了を頼む (macOS: Control + Option + Command + 電源。iOS: 合図のファイル)。頼めなければ 0 */
int hostinput_request_shutdown(void);
/* iOS (ydk_ios=1) の起動: 合図のファイルを a64_dir (--a64) の下に置く。前の起動の残りはここで消す */
void hostinput_set_ios(const char *a64_dir);
int hostinput_is_ios(void);
/* ポインタの動きを送った最初の時刻 (QPC。ゲストのカーソルが動いたら hostgpu.c が 0 に戻して差を数える) */
extern volatile LONG64 hostinput_ptr_t;
/* ydkd-xnu の起動からの秒 (調べの記録の時刻) */
double hostinput_up_sec(void);
/* Reims の DLL の窓 (YDK_GPU_WINDOW=1。hostgpu.c) からの入力: ゲストの画素の絶対の位置、ホイールの刻み、USB HID の usage */
void hostinput_ext_pointer(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t buttons);
void hostinput_ext_wheel(int dy, int dx);
void hostinput_ext_key(uint32_t usage, int down);
/* Reims の窓が入力を捕まえない形 (YDK_GPU_WINDOW_CAPTURE=0): このプロセスの窓が前の時、Win キーを Windows に渡さず ⌘ として送る */
void hostinput_win_hook_start(void);
/* Win32 IME 日本語入力ブリッジ (YDK_WIN_IME=1、既定有効): 半角/全角・変換・Alt+` で Win32 IME 入力バーを開き確定文字列を macOS へ送る */
void hostinput_ime_start(void);
/* 終わりに: 入力がカーネルに届くまでの度数 (main.c の host_exit) */
void hostinput_report(void);

#endif

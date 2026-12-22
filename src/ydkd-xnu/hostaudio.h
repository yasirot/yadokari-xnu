/* SPDX-License-Identifier: MIT */
/*
 * オーディオ (ydkd-xnu の --audio と --audio-in)。ゲストの kext (src/kexts/ydkaudio) の輪を、Windows の WASAPI で鳴らす / に録る。
 * 取り決めは host.h の YDK_INGEST_AUDIO
 *   YDK_AUDIO_DEVICE=null  Windows の装置を開かない (時計どおりに読むだけ。マイクは 1 kHz の音。試し)
 *   YDK_AUDIO_DUMP=ファイル  装置に渡した音 (音量を掛けた後。48 kHz、2 チャンネル、float) を書く (試し)
 */
#ifndef YDKD_XNU_HOSTAUDIO_H
#define YDKD_XNU_HOSTAUDIO_H

#include <stdint.h>

void hostaudio_enable(uint32_t bits); /* YDK_AUDIO_HAS_* */
uint32_t hostaudio_present(void);
int64_t hostaudio_call(uint32_t op, uint32_t stream, uint64_t a, uint64_t b);

#endif

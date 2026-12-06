#pragma once
/*
 * SPDX-License-Identifier: APSL-2.0
 *
 * XNU の bsd/sys/cdefs.h の Apple の拡張のうち、Mach のヘッダが使うもの (C の場合の形をそのまま)。
 * xnu-12377.121.6 の bsd/sys/cdefs.h から、migcom の Linux でのビルドに要るマクロだけを抜き出した
 * (yadokari-xnu の作者が 2026-11-28 に変えた。変えたのは抜き出しだけで、マクロの形は元のまま)。
 *
 * Copyright (c) 2000-2018 Apple Inc. All rights reserved.
 *
 * This file contains Original Code and/or Modifications of Original Code
 * as defined in and that are subject to the Apple Public Source License
 * Version 2.0 (the 'License'). You may not use this file except in
 * compliance with the License. Please obtain a copy of the License at
 * http://www.opensource.apple.com/apsl/ and read it before using this
 * file.
 *
 * The Original Code and all software distributed under the License are
 * distributed on an 'AS IS' basis, WITHOUT WARRANTY OF ANY KIND, EITHER
 * EXPRESS OR IMPLIED, AND APPLE HEREBY DISCLAIMS ALL SUCH WARRANTIES,
 * INCLUDING WITHOUT LIMITATION, ANY WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE, QUIET ENJOYMENT OR NON-INFRINGEMENT.
 * Please see the License for the specific language governing rights and
 * limitations under the License.
 */
#ifndef __unused
#define __unused __attribute__((__unused__))
#endif
#define __enum_open
#define __enum_closed
#define __enum_options
#define __enum_decl(_name, _type, ...) typedef _type _name; enum __VA_ARGS__ __enum_open
#define __enum_closed_decl(_name, _type, ...) typedef _type _name; enum __VA_ARGS__ __enum_closed
#define __options_decl(_name, _type, ...) typedef _type _name; enum __VA_ARGS__ __enum_open __enum_options
#define __options_closed_decl(_name, _type, ...) typedef _type _name; enum __VA_ARGS__ __enum_closed __enum_options
#define __kernel_ptr_semantics
#define __kernel_data_semantics
#define __kernel_dual_semantics

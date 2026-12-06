/*
 * SPDX-License-Identifier: MIT
 *
 * yadokari-xnu の arch 層: C++ の静的なオブジェクトの破棄の登録 (__cxa_atexit)。
 *
 * Apple のカーネルのビルドは -fno-use-cxa-atexit で、この記号を参照しない。上流の clang の Darwin 向けの既定では
 * 静的なオブジェクトの破棄を __cxa_atexit で登録するので、その参照が残る。カーネルは静的なオブジェクトを破棄しない
 * (止まるときも後片付けをしない) ので、登録しても何もしない。
 */
int __cxa_atexit(void (*func)(void *), void *arg, void *dso);
int
__cxa_atexit(void (*func)(void *), void *arg, void *dso)
{
	(void)func;
	(void)arg;
	(void)dso;
	return 0;
}

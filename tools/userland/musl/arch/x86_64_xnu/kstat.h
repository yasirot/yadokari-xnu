/* SPDX-License-Identifier: MIT */
/* yadokari-xnu: struct stat (bits/stat.h) がそのまま Darwin の stat64 の形なので、kstat は使わない */
#define kstat stat

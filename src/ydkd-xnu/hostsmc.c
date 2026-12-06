/*
 * SPDX-License-Identifier: MIT
 *
 * SMC (ydkd-xnu の --smc-keys=ファイル)。Intel の Mac の SMC (System Management Controller) の I/O ポートの手順を
 * 真似る。QEMU の isa-applesmc、FakeSMC と同じ考え方で、ゲストの本物の AppleSMC.kext をそのまま動かす。
 *
 * ポート (基からのずれ。基はゲストの ACPI の装置 APP0001 の I/O の範囲で、src/kexts/ydksmc が決める):
 *   0x00 データ (1 バイトずつ読み書き)
 *   0x04 書くと命令、読むと状態 (ビット 0x01 読めるデータがある、0x02 入力の箱が満杯、0x04 やり取りの最中)
 *   0x1e 直前のやり取りの結果 (0 が成功。0x84 鍵が無い など)
 * 手順 (AppleSMC.kext の smcReadKeyPMIO などの読みから。internal/design/install-stage3.md の 7.3):
 *   0x10 鍵を読む: 命令 → 鍵の名前 4 バイト → 長さ 1 バイト → 長さの分だけデータを読む
 *   0x11 鍵に書く: 命令 → 鍵の名前 4 バイト → 長さ 1 バイト → 長さの分だけデータを書く
 *   0x12 番号から鍵: 命令 → 番号 4 バイト (ビッグエンディアン) → 鍵の名前 4 バイトを読む
 *   0x13 鍵の情報: 命令 → 鍵の名前 4 バイト → 大きさ 1、型 4、属性 1 を読む
 *   0x16 / 0x17 は 0x10 / 0x11 に 1 バイト (どの SMC か) を足した形
 * 命令を受けると「やり取りの最中」を立て、入力が揃うと答えを用意して「読めるデータがある」を立てる。答えを読み終える
 * か、誤りがあれば両方を落とし、結果のポートに結果を置く。ホストは待たずに答えるので「入力の箱が満杯」は立てない。
 *
 * 鍵のファイル (UTF-8 の文。1 行に 1 つ):
 *   <鍵>[/<型>] <値>
 *   <鍵> は 4 文字まで (足りなければ後ろを空白で埋める。"REV" は "REV ")。<型> も同じ (既定は値の書き方で決める)。
 *   <値> は 16 進の数字 (空白を挟んでよい。型の既定は "hex_") か、"..." で囲んだ文字の並び (型の既定は "ch8*")。
 *   1〜32 バイト。"# " か "#" だけで始まる行と空の行は飛ばす ("#KEY" のような鍵の名前と区別するため、# の後に空白)。
 * 値はファイルから読むだけで、記録には鍵の名前だけを出す (読まれた鍵と、無い鍵を名前ごとに 1 度)
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hostsmc.h"
#include "elog.h"

#define SMC_ST_DATA 0x01 /* 読めるデータがある */
#define SMC_ST_BUSY 0x04 /* やり取りの最中 */

#define SMC_CMD_READ 0x10
#define SMC_CMD_WRITE 0x11
#define SMC_CMD_INDEX 0x12
#define SMC_CMD_INFO 0x13
#define SMC_CMD_READ_SMC 0x16
#define SMC_CMD_WRITE_SMC 0x17

#define SMC_OK 0x00
#define SMC_BAD_COMMAND 0x82
#define SMC_KEY_NOT_FOUND 0x84
#define SMC_KEY_NOT_WRITABLE 0x86
#define SMC_KEY_SIZE_MISMATCH 0x87
#define SMC_INDEX_RANGE 0xb8

#define SMC_ATTR_READ 0x80
#define SMC_ATTR_WRITE 0x40

#define SMC_MAX_KEYS 512
#define SMC_MAX_DATA 32

struct smc_key {
	uint32_t name;          /* ビッグエンディアンで読んだ 4 文字 ('O' 'S' 'K' '0' → 0x4f534b30) */
	uint32_t type;
	uint8_t size, attr;
	uint8_t data[SMC_MAX_DATA];
	uint8_t from_file;      /* 利用者のファイルから (読まれたら名前を記録に出す) */
	uint8_t logged;
};

static struct smc_key keys[SMC_MAX_KEYS];
static uint32_t nkeys;
static SRWLOCK smc_lock = SRWLOCK_INIT;

/* 今のやり取り */
static uint8_t st_status, st_result, st_cmd;
static uint8_t in_buf[6 + SMC_MAX_DATA];
static uint32_t in_n, in_need;
static uint8_t out_buf[SMC_MAX_DATA];
static uint32_t out_n, out_pos;
static struct smc_key *wr_key;

/* 無い鍵の名前 (記録に 1 度だけ出す) */
#define SMC_MISS_MAX 128
static uint32_t miss[SMC_MISS_MAX];
static uint32_t nmiss;

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void name_str(uint32_t name, char out[5])
{
	for (int i = 0; i < 4; i++) {
		char c = (char)(name >> (24 - 8 * i));
		out[i] = (c >= 0x20 && c < 0x7f) ? c : '?';
	}
	out[4] = 0;
}

static struct smc_key *find_key(uint32_t name)
{
	for (uint32_t i = 0; i < nkeys; i++)
		if (keys[i].name == name)
			return &keys[i];
	return NULL;
}

static struct smc_key *add_key(uint32_t name)
{
	struct smc_key *k = find_key(name);
	if (k)
		return k;
	if (nkeys >= SMC_MAX_KEYS)
		return NULL;
	k = &keys[nkeys++];
	memset(k, 0, sizeof *k);
	k->name = name;
	return k;
}

static int key_cmp(const void *a, const void *b)
{
	uint32_t x = ((const struct smc_key *)a)->name, y = ((const struct smc_key *)b)->name;
	return x < y ? -1 : x > y;
}

static uint32_t pad4(const char *s, size_t n)
{
	uint8_t b[4] = {' ', ' ', ' ', ' '};
	for (size_t i = 0; i < n && i < 4; i++)
		b[i] = (uint8_t)s[i];
	return be32(b);
}

static int hexval(int c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* 1 行を読む。0 (足した、か飛ばした) か -1 (err に訳。行の中身は書かない) */
static int parse_line(char *s, size_t len, unsigned lineno, char *err, size_t errlen)
{
	while (len && (s[len - 1] == '\r' || s[len - 1] == '\n' || s[len - 1] == ' ' || s[len - 1] == '\t'))
		len--;
	s[len] = 0;
	if (len == 0)
		return 0;
	if (s[0] == '#' && (len == 1 || s[1] == ' ' || s[1] == '\t'))
		return 0;
	/* 鍵の名前 [/型] */
	size_t p = 0;
	while (p < len && s[p] != ' ' && s[p] != '\t')
		p++;
	const char *spec = s;
	size_t speclen = p;
	const char *slash = memchr(spec, '/', speclen);
	size_t namelen = slash ? (size_t)(slash - spec) : speclen;
	size_t typelen = slash ? speclen - namelen - 1 : 0;
	if (namelen < 1 || namelen > 4 || (slash && (typelen < 1 || typelen > 4))) {
		snprintf(err, errlen, "%u 行目: 鍵の名前 (と型) は 1〜4 文字", lineno);
		return -1;
	}
	while (p < len && (s[p] == ' ' || s[p] == '\t'))
		p++;
	if (p >= len) {
		snprintf(err, errlen, "%u 行目: 値が無い", lineno);
		return -1;
	}
	uint8_t data[SMC_MAX_DATA];
	size_t n = 0;
	uint32_t deftype;
	if (s[p] == '"') {
		const char *q = strrchr(s + p + 1, '"');
		if (!q) {
			snprintf(err, errlen, "%u 行目: \" が閉じていない", lineno);
			return -1;
		}
		size_t sl = (size_t)(q - (s + p + 1));
		if (sl > SMC_MAX_DATA) {
			snprintf(err, errlen, "%u 行目: 値が %d バイトを超える", lineno, SMC_MAX_DATA);
			return -1;
		}
		memcpy(data, s + p + 1, sl);
		n = sl;
		deftype = pad4("ch8*", 4);
	} else {
		int hi = -1;
		for (; p < len; p++) {
			if (s[p] == ' ' || s[p] == '\t')
				continue;
			int v = hexval((unsigned char)s[p]);
			if (v < 0) {
				snprintf(err, errlen, "%u 行目: 値は 16 進の数字か \"...\"", lineno);
				return -1;
			}
			if (hi < 0) {
				hi = v;
				continue;
			}
			if (n >= SMC_MAX_DATA) {
				snprintf(err, errlen, "%u 行目: 値が %d バイトを超える", lineno, SMC_MAX_DATA);
				return -1;
			}
			data[n++] = (uint8_t)(hi << 4 | v);
			hi = -1;
		}
		if (hi >= 0) {
			snprintf(err, errlen, "%u 行目: 16 進の数字が奇数個", lineno);
			return -1;
		}
		deftype = pad4("hex_", 4);
	}
	if (n == 0) {
		snprintf(err, errlen, "%u 行目: 値が 0 バイト", lineno);
		return -1;
	}
	struct smc_key *k = add_key(pad4(spec, namelen));
	if (!k) {
		snprintf(err, errlen, "%u 行目: 鍵が %d 個を超える", lineno, SMC_MAX_KEYS);
		return -1;
	}
	k->type = slash ? pad4(slash + 1, typelen) : deftype;
	k->size = (uint8_t)n;
	k->attr = SMC_ATTR_READ;
	memcpy(k->data, data, n);
	k->from_file = 1;
	SecureZeroMemory(data, sizeof data);
	return 0;
}

int hostsmc_init(const char *path, char *err, size_t errlen)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		snprintf(err, errlen, "鍵のファイルを開けない: %s", path);
		return -1;
	}
	char line[512];
	unsigned lineno = 0;
	int rc = 0;
	/* 既定の鍵 (値の決まっていない、秘密でないもの)。ファイルにあればそちらで上書きする */
	struct smc_key *rev = add_key(pad4("REV ", 4));
	static const uint8_t rev_v[6] = {0x02, 0x00, 0x0f, 0x00, 0x00, 0x01}; /* 版 2.0f1 (このプログラムの決め) */
	rev->type = pad4("{rev", 4);
	rev->size = sizeof rev_v;
	rev->attr = SMC_ATTR_READ;
	memcpy(rev->data, rev_v, sizeof rev_v);
	while (fgets(line, sizeof line, f)) {
		lineno++;
		size_t l = strlen(line);
		if (l == sizeof line - 1 && line[l - 1] != '\n') {
			snprintf(err, errlen, "%u 行目が長すぎる", lineno);
			rc = -1;
			break;
		}
		if (lineno == 1 && l >= 3 && (uint8_t)line[0] == 0xef && (uint8_t)line[1] == 0xbb && (uint8_t)line[2] == 0xbf) {
			memmove(line, line + 3, l - 2); /* UTF-8 の BOM */
			l -= 3;
		}
		if (parse_line(line, l, lineno, err, errlen) < 0) {
			rc = -1;
			break;
		}
	}
	SecureZeroMemory(line, sizeof line);
	fclose(f);
	if (rc < 0)
		return -1;
	/* 鍵の数 (#KEY) */
	struct smc_key *cnt = add_key(pad4("#KEY", 4));
	if (!cnt) {
		snprintf(err, errlen, "鍵が多すぎる");
		return -1;
	}
	cnt->type = pad4("ui32", 4);
	cnt->size = 4;
	cnt->attr = SMC_ATTR_READ;
	cnt->from_file = 0;
	/* 番号から引く命令 (0x12) のため、本物と同じく名前の順に並べる */
	qsort(keys, nkeys, sizeof keys[0], key_cmp);
	cnt = find_key(pad4("#KEY", 4));
	cnt->data[0] = (uint8_t)(nkeys >> 24);
	cnt->data[1] = (uint8_t)(nkeys >> 16);
	cnt->data[2] = (uint8_t)(nkeys >> 8);
	cnt->data[3] = (uint8_t)nkeys;
	unsigned nfile = 0;
	for (uint32_t i = 0; i < nkeys; i++)
		nfile += keys[i].from_file;
	eprintf("ydkd-xnu: SMC: 鍵 %u 個 (うちファイルから %u 個)\n", nkeys, nfile);
	return 0;
}

static void note_miss(uint32_t name)
{
	for (uint32_t i = 0; i < nmiss; i++)
		if (miss[i] == name)
			return;
	if (nmiss < SMC_MISS_MAX)
		miss[nmiss++] = name;
	char s[5];
	name_str(name, s);
	eprintf("ydkd-xnu: SMC: 鍵 '%s' は無い (0x84 を返す)\n", s);
}

static void note_read(struct smc_key *k)
{
	if (!k->from_file || k->logged)
		return;
	k->logged = 1;
	char s[5];
	name_str(k->name, s);
	eprintf("ydkd-xnu: SMC: 鍵 '%s' が読まれた (%u バイト)\n", s, k->size);
}

/* 誤りで終える */
static void finish(uint8_t result)
{
	st_status = 0;
	st_result = result;
	out_n = out_pos = 0;
	wr_key = NULL;
}

/* 答えを用意して「読めるデータがある」を立てる */
static void reply(const uint8_t *p, uint32_t n)
{
	memcpy(out_buf, p, n);
	out_n = n;
	out_pos = 0;
	st_status = SMC_ST_BUSY | SMC_ST_DATA;
	st_result = SMC_OK;
}

/* 入力が in_need バイト揃った */
static void input_done(void)
{
	uint32_t name = be32(in_buf);
	switch (st_cmd) {
	case SMC_CMD_READ:
	case SMC_CMD_READ_SMC: {
		uint32_t len = in_buf[4];
		struct smc_key *k = find_key(name);
		if (!k) {
			note_miss(name);
			finish(SMC_KEY_NOT_FOUND);
			return;
		}
		if (len == 0 || len > SMC_MAX_DATA) {
			finish(SMC_KEY_SIZE_MISMATCH);
			return;
		}
		uint8_t v[SMC_MAX_DATA] = {0};
		memcpy(v, k->data, k->size < len ? k->size : len);
		note_read(k);
		reply(v, len);
		SecureZeroMemory(v, sizeof v);
		return;
	}
	case SMC_CMD_WRITE:
	case SMC_CMD_WRITE_SMC: {
		uint32_t hdr = st_cmd == SMC_CMD_WRITE_SMC ? 6 : 5;
		if (in_need == hdr) {
			/* 見出し (鍵と長さ) が揃った。データを待つ */
			uint32_t len = in_buf[4];
			struct smc_key *k = find_key(name);
			if (!k) {
				note_miss(name);
				finish(SMC_KEY_NOT_FOUND);
				return;
			}
			if (!(k->attr & SMC_ATTR_WRITE)) {
				finish(SMC_KEY_NOT_WRITABLE);
				return;
			}
			if (len != k->size) {
				finish(SMC_KEY_SIZE_MISMATCH);
				return;
			}
			wr_key = k;
			in_need = hdr + len;
			return;
		}
		memcpy(wr_key->data, in_buf + hdr, wr_key->size);
		finish(SMC_OK);
		return;
	}
	case SMC_CMD_INDEX: {
		if (name >= nkeys) {
			finish(SMC_INDEX_RANGE);
			return;
		}
		uint32_t kn = keys[name].name;
		uint8_t v[4] = {(uint8_t)(kn >> 24), (uint8_t)(kn >> 16), (uint8_t)(kn >> 8), (uint8_t)kn};
		reply(v, 4);
		return;
	}
	case SMC_CMD_INFO: {
		struct smc_key *k = find_key(name);
		if (!k) {
			note_miss(name);
			finish(SMC_KEY_NOT_FOUND);
			return;
		}
		uint8_t v[6] = {k->size, (uint8_t)(k->type >> 24), (uint8_t)(k->type >> 16), (uint8_t)(k->type >> 8),
				(uint8_t)k->type, k->attr};
		reply(v, 6);
		return;
	}
	}
	finish(SMC_BAD_COMMAND);
}

static void write_cmd(uint8_t cmd)
{
	/* 新しい命令は、前のやり取りの残りを捨てて始める */
	finish(SMC_OK);
	st_cmd = cmd;
	in_n = 0;
	switch (cmd) {
	case SMC_CMD_READ:
	case SMC_CMD_WRITE:
		in_need = 5;
		break;
	case SMC_CMD_READ_SMC:
	case SMC_CMD_WRITE_SMC:
		in_need = 6;
		break;
	case SMC_CMD_INDEX:
	case SMC_CMD_INFO:
		in_need = 4;
		break;
	default:
		finish(SMC_BAD_COMMAND);
		return;
	}
	st_status = SMC_ST_BUSY;
}

static void write_data(uint8_t v)
{
	/* 入力を待っている時だけ受ける (答えを読ませている時や、やり取りの外の書きは捨てる) */
	if (!(st_status & SMC_ST_BUSY) || (st_status & SMC_ST_DATA) || in_n >= in_need || in_n >= sizeof in_buf)
		return;
	in_buf[in_n++] = v;
	if (in_n == in_need)
		input_done();
}

static uint8_t read_data(void)
{
	if (!(st_status & SMC_ST_DATA) || out_pos >= out_n)
		return 0;
	uint8_t v = out_buf[out_pos++];
	if (out_pos == out_n) {
		SecureZeroMemory(out_buf, sizeof out_buf);
		finish(SMC_OK);
	}
	return v;
}

uint32_t hostsmc_io(uint32_t port, uint32_t write, uint32_t value)
{
	uint32_t r = 0;
	AcquireSRWLockExclusive(&smc_lock);
	switch (port) {
	case 0x00:
		if (write)
			write_data((uint8_t)value);
		else
			r = read_data();
		break;
	case 0x04:
		if (write)
			write_cmd((uint8_t)value);
		else
			r = st_status;
		break;
	case 0x1e:
		if (!write)
			r = st_result;
		break;
	default:
		r = write ? 0 : 0xff;
		break;
	}
	ReleaseSRWLockExclusive(&smc_lock);
	return r;
}

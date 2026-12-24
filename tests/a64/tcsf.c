/*
 * 渡した実行ファイルを止めたまま起こし、カーネルが署名をどう認めたか (csops の CS_OPS_STATUS) を出す。本物の AMFI が、版の違う macOS の
 * プログラムを Apple の純正 (platform binary) と認めるかを小さな環境で見る。中身は 1 命令も動かさない
 *   tcsf <実行ファイル>...
 */
int printf(const char *, ...);
int posix_spawn(int *, const char *, const void *, const void *, char *const[], char *const[]);
int posix_spawnattr_init(void **);
int posix_spawnattr_setflags(void **, short);
int csops(int, unsigned, void *, unsigned long);
int kill(int, int);
int waitpid(int, int *, int);
int *__error(void);

int
main(int argc, char **argv)
{
	void *at;
	char *env[] = { 0 };
	posix_spawnattr_init(&at);
	posix_spawnattr_setflags(&at, 0x80); /* POSIX_SPAWN_START_SUSPENDED */
	for (int i = 1; i < argc; i++) {
		char *av[] = { argv[i], 0 };
		int pid = 0, st = 0;
		unsigned f = 0;
		int r = posix_spawn(&pid, argv[i], 0, &at, av, env);
		if (r != 0) {
			printf("tcsf: %s 起こせない (%d)\n", argv[i], r);
			continue;
		}
		r = csops(pid, 0, &f, sizeof f) == 0 ? 0 : *__error();
		printf("tcsf: %s %#x%s%s%s (csops %d)\n", argv[i], f, f & 1 ? " valid" : "", f & 0x4000000 ? " platform" : " platform でない",
		    f & 0x20000000 ? " signed" : "", r);
		kill(pid, 9);
		waitpid(pid, &st, 0);
	}
	return 0;
}
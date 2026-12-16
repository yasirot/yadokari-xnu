// 決まりのファイルを全部組み立てて、<出力の頭>.<番号> に書く
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
extern void *sandbox_create_params(void);
extern int sandbox_set_param(void *, const char *, const char *);
struct prof { char *builtin; unsigned char *bytecode; size_t len; };
extern struct prof *sandbox_compile_file(const char *, void *, char **);
extern struct prof *sandbox_compile_string(const char *, void *, char **);
int main(int c, char **v) {
	char line[1024], out[1200]; FILE *f = fopen(v[1], "r"); int k = 0, ok = 0;
	const char *ps[] = {"HOME", "/Users/tomo", "_HOME", "/Users/tomo", "TMPDIR", "/private/tmp", "DARWIN_USER_TEMP_DIR", "/private/tmp/a", "DARWIN_USER_CACHE_DIR", "/private/tmp/b", "DARWIN_CACHE_DIR", "/private/tmp/b", "ENABLE_LOGGING", "0", "application_bundle", "/Applications/x.app", "application_container", "/tmp/c", "application_bundle_id", "x.y", "ENABLE_SANDBOX_MESSAGE_FILTER", "YES", "WEBKIT2_FRAMEWORK_DIR", "/System/Library/Frameworks/WebKit.framework", "HOME_DIR", "/Users/tomo", "HOME_LIBRARY_DIR", "/Users/tomo/Library", "HOME_LIBRARY_PREFERENCES_DIR", "/Users/tomo/Library/Preferences", "DARWIN_USER_TEMP_DIR_", "/tmp", "CPU", "arm64", "BUNDLE_ID", "x.y", "PROCESS_NAME", "x", 0};
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\r\n")] = 0; k++;
		void *p = sandbox_create_params(); for (int i = 0; ps[i]; i += 2) sandbox_set_param(p, ps[i], ps[i + 1]);
		char *e = 0; struct prof *q = sandbox_compile_file(line, p, &e);
		snprintf(out, sizeof out, "%s.%d", v[2], k);
		if (!q) { printf("%d - %s: %.100s\n", k, line, e ? e : ""); continue; }
		FILE *o = fopen(out, "w"); fwrite(q->bytecode, 1, q->len, o); fclose(o); ok++; printf("%d %zu %s\n", k, q->len, line);
	}
	printf("ok %d / %d\n", ok, k); return 0;
}

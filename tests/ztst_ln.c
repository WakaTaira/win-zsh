/*
 * ztst_ln.c - 公式テスト用の最小の ln (ln [-s] [-f] target link)
 *
 * uutils の ln は、リンク先をカレントディレクトリ基準で調べるため、別ディレクトリへ作る相対リンクが
 * 「ファイル用リンク」になり、ディレクトリとして辿れない。shim と同じ規則でリンクを作る。
 */
#include <winzsh_compat.h>

static int link_file(const char *target, const char *path) {
    return (wzsh_link)(target, path);
}

int main(int argc, char **argv) {
    int symbolic = 0, force = 0, i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        symbolic |= strchr(argv[i], 's') != NULL;
        force |= strchr(argv[i], 'f') != NULL;
    }
    if (argc - i < 1) return 1;
    const char *target = argv[i];
    const char *base = strrchr(target, '/');
    char link[PATH_MAX];
    snprintf(link, sizeof(link), "%s", argc - i > 1 ? argv[i + 1] : base ? base + 1 : target);

    struct stat st;
    if (stat(link, &st) == 0 && S_ISDIR(st.st_mode)) {
        size_t len = strlen(link);
        snprintf(link + len, sizeof(link) - len, "/%s", base ? base + 1 : target);
    }
    if (force) unlink(link);
    int rc = symbolic ? symlink(target, link) : link_file(target, link);
    if (rc != 0) fprintf(stderr, "ln: %s: %s\n", link, strerror(errno));
    return rc != 0;
}

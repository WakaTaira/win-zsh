/*
 * ztst_rm.c - 公式テスト用の最小の rm (rm [-r] [-f] path...)
 *
 * uutils の rm はディレクトリへのシンボリックリンクを「ディレクトリ」として拒否するため、
 * POSIX どおりリンク自体を削除する版を用意する。
 */
#include <winzsh_compat.h>

static int remove_path(const char *path, int recursive, int force);

static int remove_children(const char *path, int force) {
    DIR *d = opendir(path);
    struct dirent *e;
    int rc = 0;
    if (!d) return -1;
    while ((e = readdir(d))) {
        char child[PATH_MAX];
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(child, sizeof(child), "%s/%s", path, e->d_name);
        rc |= remove_path(child, 1, force);
    }
    closedir(d);
    return rc;
}

static int remove_path(const char *path, int recursive, int force) {
    struct stat st;
    int rc;
    if (lstat(path, &st) != 0) {
        if (force) return 0;
        rc = -1;
    } else if (S_ISDIR(st.st_mode)) {
        if (!recursive) {
            errno = EISDIR;
            rc = -1;
        } else {
            remove_children(path, force);
            rc = rmdir(path);
        }
    } else {
        rc = unlink(path);
    }
    if (rc != 0) fprintf(stderr, "rm: cannot remove '%s': %s\n", path, strerror(errno));
    return rc != 0;
}

int main(int argc, char **argv) {
    int recursive = 0, force = 0, rc = 0, i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        recursive |= strpbrk(argv[i], "rR") != NULL;
        force |= strchr(argv[i], 'f') != NULL;
    }
    for (; i < argc; i++) rc |= remove_path(argv[i], recursive, force);
    return rc;
}

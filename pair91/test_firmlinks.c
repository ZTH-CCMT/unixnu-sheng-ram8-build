/* Compile the actual assembled macOS function against deterministic vnode fixtures. */
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <sys/types.h>
#define NULLVP NULL
#define VDIR 2
#define VNODE_LOOKUP_NOFOLLOW 1
#undef MAXPATHLEN
#define MAXPATHLEN 1024
#define kalloc_data(n, flags) calloc(1, (n))
#define kfree_data(p, size) free(p)
#define vn_rdwr(a, b, c, d, e, f, g, h, i, j) (memcpy(c, paths, d), 0)
#undef strlcpy
#undef strlcat
#define strlcpy(a, b, c) ((size_t)snprintf(a, c, "%s", b))
static size_t append_path(char *buf, const char *tail, size_t cap) {
    size_t len = strlen(buf);
    return len + (size_t)snprintf(buf + len, cap - len, "%s", tail);
}
#define strlcat(a, b, c) append_path(a, b, c)
#define MNT_RDONLY 1
#undef NODEV
#define NODEV ((dev_t)-1)
typedef int vfs_context_t;
typedef size_t vm_size_t;
typedef int mount_t;
enum { SYSTEM = 1, DATA, FOREIGN };
struct node { int volume, type, refs; };
typedef struct node *vnode_t;
static struct node files[] = {
    { SYSTEM, 1, 0 }, { SYSTEM, VDIR, 0 }, { DATA, VDIR, 0 },
    { DATA, VDIR, 0 }, { FOREIGN, VDIR, 0 }, { SYSTEM, 1, 0 }, { DATA, 1, 0 }
};
static vnode_t list_node = files, os = files+1, dest = files+2, other = files+3;
static vnode_t foreign = files+4, os_file = files+5, data_file = files+6;
volatile int native_owner_root_accepted = 1;
volatile dev_t native_owner_root_mount_device = SYSTEM;
static int readonly_os = 1;
static const char *paths, *reject;
enum scenario {
    LEGACY, EXISTING, MIXED, MISSING, SRC_ERR, DST_ERR, SRC_TYPE, DST_TYPE, WRONG_SRC,
    WRONG_DST, FOREIGN_ALIAS, WRONG_DIR, SET_ERR, RECHECK_ERR, UNCHANGED, WRITABLE_OS,
    UNVERIFIED_OS, NO_PRIVATE
};
static int scenario, sets, installed, badput;
static vnode_t hold(vnode_t vp) { vp->refs++; return vp; }
static void vnode_put(vnode_t vp) { if (--vp->refs < 0) badput++; }
static int vnode_vtype(vnode_t vp) { return vp->type; }
static int vnode_mount(vnode_t vp) { return vp->volume; }
static dev_t vnode_specrdev(vnode_t vp) { return (dev_t)vp->volume; }
static vnode_t vfs_devvp(mount_t m) { return hold(m == SYSTEM ? os_file : foreign); }
static int vfs_flags(mount_t m) { return (m != SYSTEM || readonly_os) ? MNT_RDONLY : 0; }
static int vnode_size(vnode_t vp, off_t *n, int ctx) {
    (void)ctx;
    if (vp != list_node) return EIO;
    *n = (off_t)strlen(paths);
    return 0;
}
static int vnode_setasfirmlink(vnode_t a, vnode_t b) {
    sets++;
    if (a != os || b != dest || a->refs < 1 || b->refs < 1) abort();
    if (scenario == SET_ERR) return EIO;
    installed = 1;
    return 0;
}
static int vnode_lookup(const char *path, int flags, vnode_t *out, int ctx) {
    (void)ctx;
    if (!strcmp(path, "/usr/share/firmlinks")) {
        *out = hold(list_node);
        return 0;
    }
    if (flags != VNODE_LOOKUP_NOFOLLOW) abort();
    if (!strcmp(path, "/AppleInternal")) return ENOENT;
    if (!strncmp(path, "/System/Volumes/Data/", strlen("/System/Volumes/Data/"))) {
        if (scenario == DST_ERR) return ENOTDIR;
        vnode_t target = dest;
        if (scenario == DST_TYPE) target = data_file;
        if (scenario == WRONG_DST || scenario == FOREIGN_ALIAS) target = foreign;
        *out = hold(target);
        return 0;
    }
    if (reject && !strcmp(path, reject)) return EIO;
    if (installed) {
        installed = 0;
        if (scenario == RECHECK_ERR) return EIO;
        *out = hold(scenario == UNCHANGED ? os : dest);
        return 0;
    }
    if (scenario == MISSING) return ENOENT;
    if (scenario == SRC_ERR) return ENOTDIR;
    vnode_t src = os;
    if (scenario == EXISTING || (scenario == MIXED && !strcmp(path, "/private"))) src = dest;
    if (scenario == WRONG_DIR) src = other;
    if (scenario == WRONG_SRC || scenario == FOREIGN_ALIAS) src = foreign;
    if (scenario == SRC_TYPE) src = os_file;
    *out = hold(src);
    return 0;
}

#include "assembled_firmlinks.inc"

static void run(int id, const char *name, int status, int links, int skipped, int calls) {
    scenario = id;
    installed = sets = badput = 0;
    native_owner_root_accepted = id != UNVERIFIED_OS;
    readonly_os = id != WRITABLE_OS;
    paths = "/private\tprivate\n";
    if (id == LEGACY || id == EXISTING || id == MIXED)
        paths = "/AppleInternal\tAppleInternal\n/Applications\tApplications\n/Library\tLibrary\n/Users\tUsers\n/private\tprivate\n";
    if (id == NO_PRIVATE) paths = "/Users\tUsers\n";
    printf("CASE %s\n", name);
    int rc = native_owner_data_firmlinks(1, DATA);
    if (rc != status || native_owner_firmlink_status != status ||
        native_owner_firmlink_count != links || native_owner_firmlink_skipped != skipped ||
        sets != calls || badput || installed) {
        fprintf(stderr, "FAIL %s rc=%d calls=%d linked=%d skipped=%d\n", name, rc, sets,
                native_owner_firmlink_count, native_owner_firmlink_skipped);
        exit(1);
    }
    for (size_t j = 0; j < sizeof(files)/sizeof(files[0]); j++)
        if (files[j].refs) abort();
}
int main(void) {
    const char *must[] = {"/private", "/Library", "/Users", "/Applications"};
    const char *ok = "/private\tprivate\n/Applications\tApplications\n/Library\tLibrary\n/Users\tUsers\n";
    for (unsigned i = 0; i < 4; ++i) {
        reject = must[i];
        paths = ok;
        if (native_owner_data_firmlinks(1, DATA) != EIO || native_owner_firmlink_count != 3) return 2;
    }
    reject = NULL;
    paths = "/private\tprivate\n/Applications\tApplications\n/Library\tLibrary\n/Users\tLibrary\n";
    if (native_owner_data_firmlinks(1, DATA) != EINVAL) return 3;
    paths = "/private\tprivate\n/Applications\tApplications\n/Library\tLibrary\n";
    if (native_owner_data_firmlinks(1, DATA) != ENOENT) return 4;
    paths = "/private\tprivate\n/Applications\tApplications\n/Library\tLibrary\n/Users\tUsers\n/Users\tUsers\n";
    if (native_owner_data_firmlinks(1, DATA) != EINVAL) return 5;
    puts("PASS all required links: injected errors, redirected, absent and duplicate");
    run(LEGACY, "created", 0, 4, 1, 4);
    run(EXISTING, "existing", 0, 4, 1, 0);
    run(MIXED, "mixed", 0, 4, 1, 3);
    run(MISSING, "missing", ENOENT, 0, 1, 0);
    run(SRC_ERR, "lookup-source", ENOTDIR, 0, 1, 0);
    run(DST_ERR, "lookup-target", ENOTDIR, 0, 1, 0);
    run(SRC_TYPE, "source-type", ENOTDIR, 0, 1, 0);
    run(DST_TYPE, "target-type", ENOTDIR, 0, 1, 0);
    run(WRONG_SRC, "source-volume", EXDEV, 0, 1, 0);
    run(WRONG_DST, "target-volume", EXDEV, 0, 1, 0);
    run(FOREIGN_ALIAS, "foreign-alias", EXDEV, 0, 1, 0);
    run(WRONG_DIR, "wrong-directory", EINVAL, 0, 1, 0);
    run(SET_ERR, "set", EIO, 0, 1, 1);
    run(RECHECK_ERR, "lookup-after-set", EIO, 0, 1, 1);
    run(UNCHANGED, "wrong-after-set", EINVAL, 0, 1, 1);
    run(WRITABLE_OS, "writable", EXDEV, 0, 1, 0);
    run(UNVERIFIED_OS, "unverified", EXDEV, 0, 1, 0);
    run(NO_PRIVATE, "no-private", ENOENT, 1, 0, 1);
    return 0;
}

/*
 * dsh-chroot — real chroot launcher for the DSH Go local engine.
 *
 * Started as uid 0 through `su -c` on a device with root: creates a private
 * mount namespace, binds the runtime's directories, chroots into the rootfs
 * and drops back to the app's own uid before exec'ing the engine. The engine
 * itself never runs as root; only mount/chroot does.
 *
 * Usage: libdsh-chroot.so --rootfs DIR [--mount HOST:GUEST]...
 *                            --uid N --gid N [--groups N,...]
 *                            [--cwd DIR]
 *                            -- COMMAND...
 *
 * GUEST paths are guest-absolute (as the engine sees them: `/system`,
 * `/sdcard`, `/sys/fs/selinux`); this program places them inside the rootfs.
 * Everything the engine needs is assembled by the Kotlin planner; this program
 * only mounts, chroots and execs. It must be invoked away from the app's
 * private lib directory (SELinux does not allow the root domain to exec there).
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <sched.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef MS_REC
#define MS_REC 16384
#endif
#ifndef MS_PRIVATE
#define MS_PRIVATE (1 << 18)
#endif

/* Keep the fail path readable for the app's log: one short line per step. */
static void die(const char *what) {
    fprintf(stderr, "dsh-chroot: %s: %s\n", what, strerror(errno));
    _exit(127);
}

static void usage(void) {
    fputs("usage: libdsh-chroot.so --rootfs DIR --uid N --gid N "
          "[--mount HOST:GUEST]... [--groups N,...] [--cwd DIR] "
          "-- COMMAND...\n", stderr);
    _exit(2);
}

/* Create a directory and every parent that is still missing. */
static void mkdir_p(const char *path) {
    char buf[PATH_MAX];
    if (strlen(path) >= sizeof(buf)) return;
    strcpy(buf, path);
    for (char *p = buf + 1; *p != '\0'; p++) {
        if (*p != '/') continue;
        *p = '\0';
        (void)mkdir(buf, 0755);
        *p = '/';
    }
    (void)mkdir(buf, 0755);
}

/* Mount HOST on the guest path GUEST, which lives inside the rootfs. A failing
 * bind (missing device, read-only source) is not fatal: the guest can live
 * without it and the engine's own checks decide the rest. Directories we had to
 * create are handed to the app's uid so its own cleanup paths keep working. */
static void bind_one(const char *rootfs, const char *host, const char *guest, uid_t uid, gid_t gid) {
    struct stat hostSt;
    struct stat targetSt;
    char target[PATH_MAX];
    if (stat(host, &hostSt) != 0) return;
    if (snprintf(target, sizeof(target), "%s%s", strcmp(rootfs, "/") == 0 ? "" : rootfs, guest) >= (int)sizeof(target)) return;
    if (stat(target, &targetSt) != 0) {
        if (S_ISDIR(hostSt.st_mode)) {
            mkdir_p(target);
        } else {
            /* A bind mount needs an existing target of the same kind. */
            char parent[PATH_MAX];
            snprintf(parent, sizeof(parent), "%s", target);
            char *slash = strrchr(parent, '/');
            if (slash != NULL) { *slash = '\0'; mkdir_p(parent); }
            int fd = open(target, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
            if (fd >= 0) close(fd);
        }
        if (uid != (uid_t)-1) (void)chown(target, uid, gid);
    }
    (void)mount(host, target, NULL, MS_BIND | MS_REC, NULL);
}

/* Device nodes the guest expects at the same names as the host. */
static const char *const DEV_NODES[] = {
    "null", "zero", "full", "urandom", "tty", "ptmx", NULL,
};

/* "host:guest", or a bare path used on both sides. */
static void split_mount(char *value, char **host, char **guest) {
    char *colon = strchr(value, ':');
    if (colon == NULL) { *host = value; *guest = value; }
    else { *colon = '\0'; *host = value; *guest = colon + 1; }
}

int main(int argc, char **argv) {
    const char *rootfs = NULL;
    const char *cwd = "/root";
    uid_t uid = (uid_t)-1;
    gid_t gid = (gid_t)-1;
    gid_t groups[64];
    int ngroups = 0;
    char **command = NULL;
    int argv_end = argc;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { command = &argv[i + 1]; argv_end = i; break; }
        if (strcmp(argv[i], "--rootfs") == 0 && i + 1 < argc) rootfs = argv[++i];
        else if (strncmp(argv[i], "--rootfs=", 9) == 0) rootfs = argv[i] + 9;
        else if (strcmp(argv[i], "--cwd") == 0 && i + 1 < argc) cwd = argv[++i];
        else if (strcmp(argv[i], "--uid") == 0 && i + 1 < argc) uid = (uid_t)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--gid") == 0 && i + 1 < argc) gid = (gid_t)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--groups") == 0 && i + 1 < argc) {
            for (char *p = strtok(argv[++i], ","); p != NULL && ngroups < 64; p = strtok(NULL, ",")) {
                groups[ngroups++] = (gid_t)strtoul(p, NULL, 10);
            }
        } else if (strcmp(argv[i], "--mount") == 0 && i + 1 < argc) i++;
        else if (strncmp(argv[i], "--mount=", 8) == 0) continue;
        else usage();
    }
    if (rootfs == NULL || command == NULL || *command == NULL) usage();

    if (unshare(CLONE_NEWNS) != 0) die("unshare mount namespace");
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) die("make mounts private");

    /* Make the rootfs a real mount point, so chroot has a mount to land on. */
    if (chdir(rootfs) != 0) die("chdir rootfs");
    if (mount(".", rootfs, NULL, MS_BIND | MS_REC, NULL) != 0) die("bind rootfs");

    /* /sys always comes from the host; /dev only in pieces: Android's /dev/pts
     * is a live devpts instance and a second ring of nodes must not shadow it. */
    bind_one(rootfs, "/sys", "/sys", uid, gid);
    for (int k = 0; DEV_NODES[k] != NULL; k++) {
        char host[PATH_MAX];
        char guest[PATH_MAX];
        snprintf(host, sizeof(host), "/dev/%s", DEV_NODES[k]);
        snprintf(guest, sizeof(guest), "/dev/%s", DEV_NODES[k]);
        bind_one(rootfs, host, guest, uid, gid);
    }
    bind_one(rootfs, "/dev/pts", "/dev/pts", uid, gid);
    bind_one(rootfs, "/dev/urandom", "/dev/random", uid, gid);

    /* The planner's guest paths are the engine's view (`/system`, `/sdcard`):
     * place them inside the rootfs while the host tree is still reachable. */
    for (int j = 1; j < argv_end; j++) {
        char *host = NULL;
        char *guest = NULL;
        if (strcmp(argv[j], "--mount") == 0 && j + 1 < argv_end) {
            split_mount(argv[j + 1], &host, &guest);
            j++;
        } else if (strncmp(argv[j], "--mount=", 8) == 0) {
            split_mount(argv[j] + 8, &host, &guest);
        } else {
            continue;
        }
        if (guest[0] != '/' || strcmp(guest, "/") == 0) continue;
        bind_one(rootfs, host, guest, uid, gid);
    }

    if (chroot(rootfs) != 0) die("chroot");
    if (chdir(cwd) != 0) die("chdir cwd");

    /* /proc is a fresh instance of its own: only visible once the guest tree is
     * the root, so it is mounted here rather than on the host's /proc. */
    mkdir_p("/proc");
    (void)mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL);

    /* Remaining IPC and fd aliases the guest expects; each is best-effort — a
     * kernel that refuses one leaves the engine to report its own diagnosis. */
    mkdir_p("/dev/shm");
    (void)mount("tmpfs", "/dev/shm", "tmpfs", 0, "mode=1777");
    (void)symlink("/proc/self/fd", "/dev/fd");
    (void)symlink("/proc/self/fd/0", "/dev/stdin");
    (void)symlink("/proc/self/fd/1", "/dev/stdout");
    (void)symlink("/proc/self/fd/2", "/dev/stderr");
    if (access("/dev/random", F_OK) != 0) (void)symlink("/dev/urandom", "/dev/random");

    /* Drop the privilege before the engine: its files belong to the app's uid
     * and every existing ownership/cleanup path keeps working. Supplementary
     * groups matter (AID_INET among them) — without them the guest cannot open
     * a socket. */
    if (ngroups > 0) {
        if (setgroups(ngroups, groups) != 0) die("setgroups");
    } else if (setgroups(0, NULL) != 0) {
        die("setgroups clear");
    }
    if (gid != (gid_t)-1 && setgid(gid) != 0) die("setgid");
    if (uid != (uid_t)-1 && setuid(uid) != 0) die("setuid");

    execv(command[0], command);
    die("execv");
    return 127;
}

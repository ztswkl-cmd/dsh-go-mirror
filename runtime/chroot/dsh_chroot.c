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
 *                            [--cwd DIR] [--context SELINUX_CTX]
 *                            -- COMMAND...
 *        libdsh-chroot.so --reap --rootfs DIR --uid N
 *        libdsh-chroot.so --kill-pid PID --uid N
 *
 * GUEST paths are guest-absolute (as the engine sees them: `/system`,
 * `/sdcard`, `/sys/fs/selinux`); this program places them inside the rootfs.
 * Everything the engine needs is assembled by the Kotlin planner; this program
 * only mounts, chroots and execs. It must be invoked away from the app's
 * private lib directory (SELinux does not allow the root domain to exec there).
 *
 * Because `su` starts this helper in its root SELinux domain (e.g. `ksu`) and a
 * uid change alone never changes that domain, an engine left in that domain is
 * invisible to the app's `hidepid` /proc mount (SELinux denies app -> root-domain
 * ptrace) and rejects every signal from the app. `--context` moves the dropped
 * process back into the app's own SELinux domain before exec. `--reap` sweeps
 * leftover chrooted processes of this rootfs as root so orphans from an older
 * build (or a failed switch) can never keep a session's write lock alive.
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <time.h>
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
static int bind_one(const char *rootfs, const char *host, const char *guest, uid_t uid, gid_t gid) {
    struct stat hostSt;
    struct stat targetSt;
    char target[PATH_MAX];
    bool created = false;
    if (stat(host, &hostSt) != 0) return -1;
    if (snprintf(target, sizeof(target), "%s%s", strcmp(rootfs, "/") == 0 ? "" : rootfs, guest) >= (int)sizeof(target)) return -1;
    if (stat(target, &targetSt) != 0) {
        created = true;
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
    if (mount(host, target, NULL, MS_BIND | MS_REC, NULL) != 0) {
        /* Never leave a plain file pretending to be a device node behind. */
        if (created) (void)unlink(target);
        return -1;
    }
    return 0;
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

/* Write the app's SELinux context into this process before exec. Non-fatal:
 * if a policy refuses the transition, root-based --reap still cleans us up. */
static void apply_selinux_context(const char *ctx) {
    if (ctx == NULL || ctx[0] == '\0') return;
    int fd = open("/proc/self/attr/current", O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "dsh-chroot: warning: open attr/current: %s\n", strerror(errno));
        return;
    }
    size_t len = strlen(ctx);
    ssize_t written = write(fd, ctx, len);
    int saved = errno;
    close(fd);
    if (written != (ssize_t)len) {
        fprintf(stderr, "dsh-chroot: warning: setcon %s failed: %s\n", ctx, strerror(saved));
    }
}

/* Read a process's ppid and state (field 3 & 4 of /proc/PID/stat, skipping comm). */
static pid_t read_stat_fields(pid_t pid, char *stateOut) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    FILE *f = fopen(path, "re");
    if (f == NULL) return -1;
    char line[1024];
    size_t n = fread(line, 1, sizeof(line) - 1, f);
    fclose(f);
    if (n == 0) return -1;
    line[n] = '\0';
    char *p = strrchr(line, ')');
    if (p == NULL || p[1] != ' ') return -1;
    if (stateOut != NULL) *stateOut = p[2];
    return (pid_t)strtol(p + 3, NULL, 10);
}

static bool process_gone(pid_t pid) {
    char state = '\0';
    if (kill(pid, 0) != 0 && errno == ESRCH) return true;
    read_stat_fields(pid, &state);
    return state == 'Z' || state == 'X';
}

/* Kill leftover processes rooted in ROOTFS (plus their same-uid descendants)
 * as root: covers both dropped children and engines whose SELinux domain kept
 * them out of the app's view. Never touches our own ancestry. */
static int reap_rootfs(const char *rootfs, uid_t target_uid) {
    struct stat rootSt;
    if (stat(rootfs, &rootSt) != 0) {
        fprintf(stderr, "dsh-chroot: reap: stat rootfs: %s\n", strerror(errno));
        return 1;
    }

    enum { MAX_PIDS = 4096 };
    static pid_t found[MAX_PIDS];
    static pid_t pairs_pid[MAX_PIDS];
    static pid_t pairs_ppid[MAX_PIDS];
    int count = 0;
    int pairCount = 0;

    DIR *dir = opendir("/proc");
    if (dir == NULL) {
        fprintf(stderr, "dsh-chroot: reap: opendir /proc: %s\n", strerror(errno));
        return 1;
    }
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
        char *end = NULL;
        long p = strtol(ent->d_name, &end, 10);
        if (*end != '\0' || p <= 1 || p > INT_MAX) continue;
        pid_t pid = (pid_t)p;
        if (pid == getpid()) continue;

        char path[64];
        struct stat st;
        snprintf(path, sizeof(path), "/proc/%d", (int)pid);
        if (stat(path, &st) != 0 || st.st_uid != target_uid) continue;

        char procState = '\0';
        pid_t ppid = read_stat_fields(pid, &procState);
        if (procState == 'Z' || procState == 'X') continue;
        if (pairCount < MAX_PIDS && ppid >= 0) {
            pairs_pid[pairCount] = pid;
            pairs_ppid[pairCount] = ppid;
            pairCount++;
        }

        snprintf(path, sizeof(path), "/proc/%d/root", (int)pid);
        struct stat rootPidSt;
        if (stat(path, &rootPidSt) != 0) continue;
        if (rootPidSt.st_dev == rootSt.st_dev && rootPidSt.st_ino == rootSt.st_ino) {
            if (count < MAX_PIDS) found[count++] = pid;
        }
    }
    closedir(dir);

    /* Protect our own ancestor chain (su shell / app) explicitly. */
    static pid_t ancestors[128];
    int nanc = 0;
    pid_t walk = getpid();
    while (walk > 1 && nanc < 128) {
        ancestors[nanc++] = walk;
        pid_t next = read_stat_fields(walk, NULL);
        if (next <= 1 || next == walk) break;
        walk = next;
    }

    /* Also include same-uid descendants of matched roots (they may have chdir'd
     * or unshared into a child namespace of their own). */
    bool added = true;
    while (added) {
        added = false;
        for (int i = 0; i < pairCount; i++) {
            bool present = false;
            for (int j = 0; j < count; j++) {
                if (found[j] == pairs_pid[i]) { present = true; break; }
            }
            if (present) continue;
            bool parentOwned = false;
            for (int j = 0; j < count; j++) {
                if (found[j] == pairs_ppid[i]) { parentOwned = true; break; }
            }
            if (parentOwned && count < MAX_PIDS) {
                found[count++] = pairs_pid[i];
                added = true;
            }
        }
    }

    int targets = 0;
    for (int pass = 0; pass < 2; pass++) {
        int sig = pass == 0 ? SIGTERM : SIGKILL;
        for (int i = 0; i < count; i++) {
            pid_t pid = found[i];
            bool isAncestor = false;
            for (int a = 0; a < nanc; a++) {
                if (ancestors[a] == pid) { isAncestor = true; break; }
            }
            if (isAncestor || process_gone(pid)) continue;
            if (kill(pid, sig) == 0 && pass == 0) targets++;
        }
        /* Wait briefly for them to close their session locks. */
        int settleMs = pass == 0 ? 2000 : 300;
        for (int waitMs = 0; waitMs < settleMs; waitMs += 50) {
            int still = 0;
            for (int i = 0; i < count; i++) {
                if (!process_gone(found[i])) still++;
            }
            if (still == 0) break;
            struct timespec ts = {0, 50 * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
    }
    fprintf(stderr, "dsh-chroot: reap: signaled %d leftover process(es) under rootfs\n", targets);
    return 0;
}

/* Terminate PID and its same-uid descendants as root (stop fallback when the
 * app domain cannot signal its own child or the pid file was stale). Refuses to
 * touch our own ancestors or PIDs not owned by target_uid. */
static int kill_pid_tree(pid_t rootPid, uid_t target_uid) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d", (int)rootPid);
    struct stat st;
    if (rootPid <= 1 || stat(path, &st) != 0 || st.st_uid != target_uid) return 0;

    static pid_t found[1024];
    int count = 0;
    found[count++] = rootPid;

    bool added = true;
    while (added) {
        added = false;
        DIR *dir = opendir("/proc");
        if (dir == NULL) break;
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL && count < 1024) {
            if (ent->d_name[0] < '0' || ent->d_name[0] > '9') continue;
            char *end = NULL;
            long p = strtol(ent->d_name, &end, 10);
            if (*end != '\0' || p <= 1) continue;
            pid_t pid = (pid_t)p;
            bool present = false;
            for (int i = 0; i < count; i++) if (found[i] == pid) { present = true; break; }
            if (present) continue;
            pid_t ppid = read_stat_fields(pid, NULL);
            bool parentFound = false;
            for (int i = 0; i < count; i++) if (found[i] == ppid) { parentFound = true; break; }
            if (!parentFound) continue;
            snprintf(path, sizeof(path), "/proc/%d", (int)pid);
            if (stat(path, &st) != 0 || st.st_uid != target_uid) continue;
            found[count++] = pid;
            added = true;
        }
        closedir(dir);
    }

    static pid_t ancestors[64];
    int nanc = 0;
    pid_t walk = getpid();
    while (walk > 1 && nanc < 64) {
        ancestors[nanc++] = walk;
        pid_t next = read_stat_fields(walk, NULL);
        if (next <= 1 || next == walk) break;
        walk = next;
    }

    (void)kill(rootPid, SIGKILL);
    for (int i = 0; i < count; i++) {
        pid_t pid = found[i];
        bool isAnc = false;
        for (int a = 0; a < nanc; a++) if (ancestors[a] == pid) { isAnc = true; break; }
        if (!isAnc && !process_gone(pid)) (void)kill(pid, SIGKILL);
    }
    return 0;
}

/* Root-domain processes (like `su`) write files without the app's MLS categories
 * into app_data_file. Once the engine runs back in the app's own SELinux context,
 * MLS forbids it from reading those files (EACCES on realpath/read of plugins,
 * package.json, lock files). Restore the parent directory's label on any
 * app_data_file label that lost its categories. */
static int fix_file_label(const char *path, const char *parentLbl) {
    char lbl[256];
    ssize_t n = lgetxattr(path, "security.selinux", lbl, sizeof(lbl) - 1);
    if (n <= 0) return 0;
    lbl[n] = '\0';
    const char *pfx = strstr(lbl, "app_data_file:s0");
    if (pfx == NULL || strstr(pfx, ":c") != NULL) return 0;
    if (parentLbl == NULL || parentLbl[0] == '\0') return 0;
    size_t len = strlen(parentLbl);
    if (lsetxattr(path, "security.selinux", parentLbl, len, 0) != 0) {
        fprintf(stderr, "dsh-chroot: warning: fix label on %s: %s\n", path, strerror(errno));
        return 0;
    }
    return 1;
}

static int fix_labels_walk(const char *dir, const char *parentLbl, int depth, bool isRootfsMount) {
    if (depth > 16) return 0;
    char lbl[256];
    ssize_t n = lgetxattr(dir, "security.selinux", lbl, sizeof(lbl) - 1);
    if (n > 0) lbl[n] = '\0'; else lbl[0] = '\0';
    if (!isRootfsMount && lbl[0] != '\0') {
        if (fix_file_label(dir, parentLbl) > 0) {
            n = lgetxattr(dir, "security.selinux", lbl, sizeof(lbl) - 1);
            if (n > 0) lbl[n] = '\0';
        }
    }
    DIR *d = opendir(dir);
    if (d == NULL) return 0;
    int fixed = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char sub[PATH_MAX];
        if (snprintf(sub, sizeof(sub), "%s/%s", dir, ent->d_name) >= (int)sizeof(sub)) continue;
        struct stat st;
        if (lstat(sub, &st) != 0) continue;
        /* Do not descend into mount points outside the rootfs (sys, dev, sdcard, etc.); still fix the mount target itself. */
        struct stat parentSt;
        bool crossMount = stat(dir, &parentSt) == 0 && st.st_dev != parentSt.st_dev;
        if (!crossMount || st.st_ino != 0) {
            fixed += fix_file_label(sub, lbl);
            if (S_ISDIR(st.st_mode) && !crossMount && !S_ISLNK(st.st_mode)) {
                fixed += fix_labels_walk(sub, lbl, depth + 1, false);
            }
        }
    }
    closedir(d);
    return fixed;
}

static void fix_rootfs_labels(const char *rootfs) {
    static const char *const SUBS[] = { "root", "etc", "var/lib/dsh-app", NULL };
    int fixed = 0;
    for (int i = 0; SUBS[i] != NULL; i++) {
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/%s", rootfs, SUBS[i]) >= (int)sizeof(path)) continue;
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
        char parentLbl[256];
        ssize_t n = lgetxattr(path, "security.selinux", parentLbl, sizeof(parentLbl) - 1);
        if (n <= 0) continue;
        parentLbl[n] = '\0';
        fixed += fix_labels_walk(path, parentLbl, 0, true);
    }
    if (fixed > 0) {
        fprintf(stderr, "dsh-chroot: restored SELinux categories on %d file(s)\n", fixed);
    }
}

int main(int argc, char **argv) {
    const char *rootfs = NULL;
    const char *cwd = "/root";
    const char *selinuxCtx = NULL;
    uid_t uid = (uid_t)-1;
    gid_t gid = (gid_t)-1;
    gid_t groups[64];
    int ngroups = 0;
    bool reapMode = false;
    pid_t killPid = -1;
    char **command = NULL;
    int argv_end = argc;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { command = &argv[i + 1]; argv_end = i; break; }
        if (strcmp(argv[i], "--reap") == 0) { reapMode = true; continue; }
        if (strcmp(argv[i], "--kill-pid") == 0 && i + 1 < argc) { killPid = (pid_t)strtol(argv[++i], NULL, 10); continue; }
        if (strcmp(argv[i], "--context") == 0 && i + 1 < argc) { selinuxCtx = argv[++i]; continue; }
        if (strncmp(argv[i], "--context=", 10) == 0) { selinuxCtx = argv[i] + 10; continue; }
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
    if (killPid > 1) {
        if (uid == (uid_t)-1) usage();
        return kill_pid_tree(killPid, uid);
    }
    if (reapMode) {
        if (rootfs == NULL || uid == (uid_t)-1) usage();
        return reap_rootfs(rootfs, uid);
    }
    if (rootfs == NULL || command == NULL || *command == NULL) usage();

    if (unshare(CLONE_NEWNS) != 0) die("unshare mount namespace");
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) die("make mounts private");

    /* Make the rootfs a real mount point, so chroot has a mount to land on. */
    if (chdir(rootfs) != 0) die("chdir rootfs");
    if (mount(".", rootfs, NULL, MS_BIND | MS_REC, NULL) != 0) die("bind rootfs");

    /* /sys always comes from the host; /dev only in pieces: Android's /dev/pts
     * is a live devpts instance and a second ring of nodes must not shadow it. */
    if (bind_one(rootfs, "/sys", "/sys", uid, gid) != 0) die("bind /sys");
    for (int k = 0; DEV_NODES[k] != NULL; k++) {
        char host[PATH_MAX];
        char guest[PATH_MAX];
        snprintf(host, sizeof(host), "/dev/%s", DEV_NODES[k]);
        snprintf(guest, sizeof(guest), "/dev/%s", DEV_NODES[k]);
        if (bind_one(rootfs, host, guest, uid, gid) != 0) die(guest);
    }
    if (bind_one(rootfs, "/dev/pts", "/dev/pts", uid, gid) != 0) die("bind /dev/pts");
    (void)bind_one(rootfs, "/dev/urandom", "/dev/random", uid, gid);
    bool shmMounted = false;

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
        if (bind_one(rootfs, host, guest, uid, gid) != 0) {
            fprintf(stderr, "dsh-chroot: warning: bind %s -> %s: %s\n", host, guest, strerror(errno));
        } else if (strcmp(guest, "/dev/shm") == 0) {
            shmMounted = true;
        }
    }

    /* Fix labels of files created while earlier builds ran in the root domain. */
    fix_rootfs_labels(rootfs);

    if (chroot(rootfs) != 0) die("chroot");
    if (chdir(cwd) != 0) die("chdir cwd");

    /* /proc is a fresh instance of its own: only visible once the guest tree is
     * the root, so it is mounted here rather than on the host's /proc. */
    mkdir_p("/proc");
    if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, "hidepid=2") != 0) {
        if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0) {
            fprintf(stderr, "dsh-chroot: warning: mount /proc: %s\n", strerror(errno));
        }
    }

    /* Remaining IPC and fd aliases the guest expects; each is best-effort — a
     * kernel that refuses one leaves the engine to report its own diagnosis. */
    mkdir_p("/dev/shm");
    if (!shmMounted) {
        if (mount("tmpfs", "/dev/shm", "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777,size=256m") != 0) {
            fprintf(stderr, "dsh-chroot: warning: mount /dev/shm: %s\n", strerror(errno));
        }
    }
    /* Make sure /dev/shm is writable by the app uid regardless of how it is backed. */
    (void)chmod("/dev/shm", 01777);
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
    apply_selinux_context(selinuxCtx);

    execv(command[0], command);
    die("execv");
    return 127;
}

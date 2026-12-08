#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700
#define _DEFAULT_SOURCE
#define FUSE_USE_VERSION 35

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <fuse3/fuse.h>
#include <fuse3/fuse_lowlevel.h>
#include <getopt.h>
#include <libgen.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <unistd.h>

struct fcache_mount_opts {
    int allow_other;
    int default_permissions;
    int no_default_permissions;
    uid_t uid;
    gid_t gid;
    mode_t umask;
    int uid_set;
    int gid_set;
    int umask_set;
    unsigned workers;
    uint64_t prefetch_max;
};

struct fcache_config {
    char cache_dir[PATH_MAX];
    char tmp_dir[PATH_MAX];
    char remote_dir[PATH_MAX];
    int remote_dirfd;
    // 0 = no quota; bounded only by filesystem free space (set via -o cache_size=256M).
    uint64_t max_cache_bytes;
    struct fcache_mount_opts mount_opts;
};

struct fcache_file_handle {
    int cache_fd;
    int remote_fd;
    int mirror_fd;
    int open_flags;
    off_t file_size;
    struct stat src_stat;
    struct fcache_config* cfg;
    char* rel_path;
    char* cache_path;
    char tmp_path[PATH_MAX];
    pthread_mutex_t lock;
    int copy_done;
    int complete;
    int release_called;
    int refs;
    int is_streaming;
    int is_cache_backed;
    _Atomic int invalidated;
    _Atomic int abort_copy;
    _Atomic int fully_copied;
    atomic_uchar* blocks;
    size_t nblocks;
    atomic_llong read_end;
    struct fcache_file_handle* stream_prev;
    struct fcache_file_handle* stream_next;
    struct fcache_file_handle* job_next;
};

// Serializes eviction vs tmp creation so two fillers can't both see space, then both hit ENOSPC.
static pthread_mutex_t g_evict_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_streams_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct fcache_file_handle* g_active_streams;
static uint64_t g_cache_est;

static pthread_mutex_t g_pool_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pool_cond = PTHREAD_COND_INITIALIZER;
static struct fcache_file_handle* g_job_head;
static struct fcache_file_handle* g_job_tail;
static unsigned g_jobs_pending;
static unsigned g_pool_threads;

#define FCACHE_DEFAULT_WORKERS 4
#define FCACHE_MAX_WORKERS 64
#define FCACHE_DEFAULT_PREFETCH_MAX ((uint64_t)8 * 1024 * 1024)
#define FCACHE_JOBS_PER_WORKER 4
#define FCACHE_BLOCK ((off_t)64 * 1024)

#define FCACHE_TMP_DIR ".fcache-tmp"

static void usage(const char* prog) {
    fprintf(stderr,
            "usage: %s <cache_dir> <remote_dir> <mountpoint> [options]\n"
            "\n"
            "Options:\n"
            "  -f              run in foreground (repeat Ctrl+C to force quit if stuck)\n"
            "  -d              enable debug output (same as -odebug)\n"
            "  -o opt[,opt...] mount options (comma-separated):\n"
            "                  allow_other         allow access to other users\n"
            "                  default_permissions enable permission checking by kernel\n"
            "                                      (implied by allow_other)\n"
            "                  no_default_permissions\n"
            "                                      with allow_other, skip kernel checks:\n"
            "                                      every user acts with fcache's rights\n"
            "                  uid=N               set mount point owner uid\n"
            "                  gid=N               set mount point owner gid\n"
            "                  umask=NNN           file creation mask, overrides caller umask\n"
            "                  workers=N           background cache fillers (1-64, default 4);\n"
            "                                      opens beyond 4 queued jobs per worker\n"
            "                                      are served from remote uncached\n"
            "                  prefetch_max=SIZE   stop filling a file larger than SIZE\n"
            "                                      when it is closed before being read\n"
            "                                      to the end (default 8M, 0 = never)\n"
            "                  cache_size=SIZE     cap cache usage (e.g. 256M, 1G).\n"
            "                                      default 0 = bounded only by\n"
            "                                      filesystem free space\n"
            "  -h              show this help\n",
            prog);
}

[[nodiscard]] static int parse_size(const char* s, uint64_t* out) {
    if (!s || !*s) return -EINVAL;
    char* end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (end == s) return -EINVAL;
    uint64_t mul = 1;
    if (*end) {
        switch (tolower((unsigned char)*end)) {
            case 'k':
                mul = (uint64_t)1024;
                end++;
                break;
            case 'm':
                mul = (uint64_t)1024 * 1024;
                end++;
                break;
            case 'g':
                mul = (uint64_t)1024 * 1024 * 1024;
                end++;
                break;
            default:
                return -EINVAL;
        }
        if (tolower((unsigned char)*end) == 'i') {
            end++;
            if (tolower((unsigned char)*end) == 'b') end++;
        } else if (tolower((unsigned char)*end) == 'b') {
            end++;
        }
    }
    if (*end) return -EINVAL;
    if (v > UINT64_MAX / mul) return -EINVAL;
    *out = (uint64_t)v * mul;
    return 0;
}

[[nodiscard]] static int parse_number(const char* s, int base, unsigned long max,
                                      unsigned long* out) {
    if (!s || !*s || *s == '-' || *s == '+' || isspace((unsigned char)*s)) return -EINVAL;
    errno = 0;
    char* end = NULL;
    unsigned long v = strtoul(s, &end, base);
    if (errno != 0 || end == s || *end != '\0' || v > max) return -EINVAL;
    *out = v;
    return 0;
}

static int parse_mount_opts(const char* optstr, struct fcache_mount_opts* opts,
                            uint64_t* max_cache_bytes) {
    char* copy = strdup(optstr);
    if (!copy) return -ENOMEM;

    char* saveptr = NULL;
    char* token = strtok_r(copy, ",", &saveptr);
    while (token) {
        if (strcmp(token, "allow_other") == 0) {
            opts->allow_other = 1;
        } else if (strcmp(token, "default_permissions") == 0) {
            opts->default_permissions = 1;
        } else if (strncmp(token, "uid=", 4) == 0 || strncmp(token, "gid=", 4) == 0 ||
                   strncmp(token, "umask=", 6) == 0) {
            int is_umask = (token[0] == 'u' && token[1] == 'm');
            const char* val = token + (is_umask ? 6 : 4);
            unsigned long v = 0;
            unsigned long max = is_umask ? 0777UL : (unsigned long)UINT32_MAX - 1;
            if (parse_number(val, is_umask ? 8 : 10, max, &v) != 0) {
                fprintf(stderr, "fcache: invalid mount option: %s\n", token);
                free(copy);
                return -EINVAL;
            }
            if (is_umask) {
                opts->umask = (mode_t)v;
                opts->umask_set = 1;
            } else if (token[0] == 'u') {
                opts->uid = (uid_t)v;
                opts->uid_set = 1;
            } else {
                opts->gid = (gid_t)v;
                opts->gid_set = 1;
            }
        } else if (strncmp(token, "workers=", 8) == 0) {
            unsigned long v = 0;
            if (parse_number(token + 8, 10, FCACHE_MAX_WORKERS, &v) != 0 || v == 0) {
                fprintf(stderr, "fcache: invalid mount option: %s\n", token);
                free(copy);
                return -EINVAL;
            }
            opts->workers = (unsigned)v;
        } else if (strncmp(token, "prefetch_max=", 13) == 0) {
            if (parse_size(token + 13, &opts->prefetch_max) != 0) {
                fprintf(stderr, "fcache: invalid prefetch_max: %s\n", token + 13);
                free(copy);
                return -EINVAL;
            }
        } else if (strcmp(token, "no_default_permissions") == 0) {
            opts->no_default_permissions = 1;
        } else if (strncmp(token, "cache_size=", 11) == 0) {
            if (parse_size(token + 11, max_cache_bytes) != 0) {
                fprintf(stderr, "fcache: invalid cache_size: %s\n", token + 11);
                free(copy);
                return -EINVAL;
            }
        } else {
            fprintf(stderr, "fcache: unknown mount option: %s\n", token);
            free(copy);
            return -EINVAL;
        }
        token = strtok_r(NULL, ",", &saveptr);
    }

    free(copy);
    return 0;
}

[[nodiscard]] static struct fcache_config* get_config(void) {
    return (struct fcache_config*)fuse_get_context()->private_data;
}

[[nodiscard]] static int has_dotdot_segment(const char* path) {
    const char* p = path;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char* seg = p;
        while (*p && *p != '/') p++;
        if ((size_t)(p - seg) == 2 && seg[0] == '.' && seg[1] == '.') {
            return 1;
        }
    }
    return 0;
}

[[nodiscard]] static int build_cache_path(char* dest, size_t size, const char* base,
                                          const char* path) {
    if (!path || has_dotdot_segment(path)) {
        return -EPERM;
    }
    const char* p = path;
    while (*p == '/') p++;
    size_t tlen = strlen(FCACHE_TMP_DIR);
    if (size > 0 && strncmp(p, FCACHE_TMP_DIR, tlen) == 0 && (p[tlen] == '\0' || p[tlen] == '/')) {
        dest[0] = '\0';
        return 0;
    }
    int n = (strcmp(base, "/") == 0) ? snprintf(dest, size, "%s", path)
                                     : snprintf(dest, size, "%s%s", base, path);
    if (n < 0 || (size_t)n >= size) {
        return -ENAMETOOLONG;
    }
    return 0;
}

[[nodiscard]] static int build_rel_path(char* dest, size_t size, const char* path) {
    if (!path || path[0] != '/' || has_dotdot_segment(path)) {
        return -EPERM;
    }
    const char* p = path;
    while (*p == '/') p++;
    int n = (*p == '\0') ? snprintf(dest, size, ".") : snprintf(dest, size, "%s", p);
    if (n < 0 || (size_t)n >= size) {
        return -ENAMETOOLONG;
    }
    return 0;
}

[[nodiscard]] static int mkdir_p_at(int dirfd, const char* path, mode_t mode) {
    char tmp[PATH_MAX];
    int n = snprintf(tmp, sizeof(tmp), "%s", path);
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        return -ENAMETOOLONG;
    }
    size_t len = (size_t)n;
    if (len == 0 || strcmp(tmp, ".") == 0) {
        return 0;
    }
    if (tmp[len - 1] == '/') tmp[len - 1] = 0;

    for (char* p = (tmp[0] == '/') ? tmp + 1 : tmp; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (mkdirat(dirfd, tmp, mode) != 0 && errno != EEXIST) {
                return -errno;
            }
            *p = '/';
        }
    }
    if (mkdirat(dirfd, tmp, mode) != 0 && errno != EEXIST) {
        return -errno;
    }
    return 0;
}

static void create_parent_dirs_at(int dirfd, const char* file_path) {
    char tmp[PATH_MAX];
    int n = snprintf(tmp, sizeof(tmp), "%s", file_path);
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        return;
    }
    char* dir = dirname(tmp);
    (void)mkdir_p_at(dirfd, dir, 0755);
}

[[nodiscard]] static int truncate_at(int dirfd, const char* rel, off_t size) {
    int fd = openat(dirfd, rel, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    int res = (ftruncate(fd, size) != 0) ? -errno : 0;
    close(fd);
    return res;
}

[[nodiscard]] static int path_is_prefix(const char* parent, const char* child) {
    size_t plen = strlen(parent);
    if (strcmp(parent, "/") == 0) {
        return child[0] == '/';
    }
    if (strncmp(child, parent, plen) != 0) {
        return 0;
    }
    return child[plen] == '\0' || child[plen] == '/';
}

static void sync_cache_mtime(int fd, const char* path, const struct timespec* mtime) {
    struct timespec tv[2];
    tv[0].tv_sec = 0;
    tv[0].tv_nsec = UTIME_NOW;
    tv[1] = *mtime;
    if (fd >= 0) {
        (void)futimens(fd, tv);
    } else if (path) {
        (void)utimensat(AT_FDCWD, path, tv, AT_SYMLINK_NOFOLLOW);
    }
}

[[nodiscard]] static int same_file_version(const struct stat* a, const struct stat* b) {
    return a->st_size == b->st_size && a->st_mtim.tv_sec == b->st_mtim.tv_sec &&
           a->st_mtim.tv_nsec == b->st_mtim.tv_nsec;
}

static void stream_unlink_locked(struct fcache_file_handle* fh) {
    if (fh->stream_prev) {
        fh->stream_prev->stream_next = fh->stream_next;
    } else if (g_active_streams == fh) {
        g_active_streams = fh->stream_next;
    }
    if (fh->stream_next) {
        fh->stream_next->stream_prev = fh->stream_prev;
    }
    fh->stream_prev = NULL;
    fh->stream_next = NULL;
}

[[nodiscard]] static int stream_register_if_unique(struct fcache_file_handle* fh) {
    pthread_mutex_lock(&g_streams_mutex);
    for (struct fcache_file_handle* s = g_active_streams; s != NULL; s = s->stream_next) {
        if (!s->invalidated && strcmp(s->rel_path, fh->rel_path) == 0) {
            pthread_mutex_unlock(&g_streams_mutex);
            return -EEXIST;
        }
    }
    fh->stream_prev = NULL;
    fh->stream_next = g_active_streams;
    if (g_active_streams) {
        g_active_streams->stream_prev = fh;
    }
    g_active_streams = fh;
    pthread_mutex_unlock(&g_streams_mutex);
    return 0;
}

static void stream_unregister(struct fcache_file_handle* fh) {
    pthread_mutex_lock(&g_streams_mutex);
    stream_unlink_locked(fh);
    pthread_mutex_unlock(&g_streams_mutex);
}

static void invalidate_streams(const char* rel) {
    if (!rel || strcmp(rel, ".") == 0) return;
    pthread_mutex_lock(&g_streams_mutex);
    for (struct fcache_file_handle* s = g_active_streams; s != NULL; s = s->stream_next) {
        if (path_is_prefix(rel, s->rel_path)) {
            s->invalidated = 1;
        }
    }
    pthread_mutex_unlock(&g_streams_mutex);
}

[[nodiscard]] static mode_t effective_umask(struct fcache_config* cfg) {
    if (cfg->mount_opts.umask_set) {
        return cfg->mount_opts.umask;
    }
    return fuse_get_context()->umask;
}

// LRU over atime (not TTL): hits refresh atime, a full cache evicts least-recently-used first.

// Refresh atime only (mtime must keep mirroring remote); best effort.
static void touch_for_lru(const char* cpath) {
    struct timespec tv[2];
    tv[0].tv_sec = 0;
    tv[0].tv_nsec = UTIME_NOW;
    tv[1].tv_sec = 0;
    tv[1].tv_nsec = UTIME_OMIT;
    (void)utimensat(AT_FDCWD, cpath, tv, AT_SYMLINK_NOFOLLOW);
}

struct cache_entry {
    char path[PATH_MAX];
    uint64_t size;
    time_t atime;
};

static void scan_dir(const char* dir, const char* skip_dir, const char* except,
                     struct cache_entry** list, size_t* n, size_t* cap) {
    DIR* dp = opendir(dir);
    if (!dp) return;
    struct dirent* de;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char full[PATH_MAX];
        int m = snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
        if (m < 0 || (size_t)m >= sizeof(full)) continue;
        if (except && strcmp(full, except) == 0) continue;
        if (skip_dir && strcmp(full, skip_dir) == 0) continue;
        struct stat st;
        if (lstat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            scan_dir(full, skip_dir, except, list, n, cap);
        } else if (S_ISREG(st.st_mode)) {
            if (*n >= *cap) {
                size_t ncap = *cap ? *cap * 2 : 64;
                struct cache_entry* nl = realloc(*list, ncap * sizeof(**list));
                if (!nl) break;
                *list = nl;
                *cap = ncap;
            }
            int k = snprintf((*list)[*n].path, sizeof((*list)[*n].path), "%s", full);
            if (k < 0 || (size_t)k >= sizeof((*list)[*n].path)) continue;
            (*list)[*n].size = (uint64_t)st.st_size;
            (*list)[*n].atime = st.st_atime;
            (*n)++;
        }
    }
    closedir(dp);
}

static int cmp_atime(const void* a, const void* b) {
    const struct cache_entry *ea = a, *eb = b;
    if (ea->atime < eb->atime) return -1;
    if (ea->atime > eb->atime) return 1;
    return 0;
}

[[nodiscard]] static uint64_t cache_fs_total(struct fcache_config* cfg) {
    struct statvfs sv;
    if (statvfs(cfg->cache_dir, &sv) != 0) return UINT64_MAX;
    return (uint64_t)sv.f_blocks * (uint64_t)sv.f_frsize;
}

[[nodiscard]] static uint64_t cache_capacity(struct fcache_config* cfg) {
    if (cfg->max_cache_bytes > 0) return cfg->max_cache_bytes;
    return cache_fs_total(cfg);
}

[[nodiscard]] static uint64_t inflight_bytes(const struct fcache_file_handle* self) {
    uint64_t total = 0;
    pthread_mutex_lock(&g_streams_mutex);
    for (struct fcache_file_handle* s = g_active_streams; s != NULL; s = s->stream_next) {
        if (s != self && s->file_size > 0) total += (uint64_t)s->file_size;
    }
    pthread_mutex_unlock(&g_streams_mutex);
    return total;
}

// Free `need` bytes via eviction (`except` spared, no fh lock held); -ENOSPC means bypass, not fail
// I/O.
[[nodiscard]] static int ensure_cache_space_for(struct fcache_config* cfg, uint64_t need,
                                                const char* except,
                                                const struct fcache_file_handle* self) {
    pthread_mutex_lock(&g_evict_mutex);

    uint64_t cap = cache_capacity(cfg);
    if (need > cap) {
        pthread_mutex_unlock(&g_evict_mutex);
        return -ENOSPC;
    }

    struct statvfs sv;
    uint64_t fs_free = UINT64_MAX;
    if (statvfs(cfg->cache_dir, &sv) == 0) {
        fs_free = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
    }

    uint64_t use = 0;
    struct cache_entry* list = NULL;
    size_t n = 0, listcap = 0;
    if (cfg->max_cache_bytes > 0 || fs_free < need) {
        scan_dir(cfg->cache_dir, cfg->tmp_dir, except, &list, &n, &listcap);
        for (size_t i = 0; i < n; i++) use += list[i].size;
    }
    if (cfg->max_cache_bytes > 0) {
        use += inflight_bytes(self);
    }

    // `except` still occupies quota although unevictable; count it.
    uint64_t excl = 0;
    if (except) {
        struct stat est;
        if (stat(except, &est) == 0 && S_ISREG(est.st_mode)) {
            excl = (uint64_t)est.st_size;
        }
    }

    int enough = (fs_free >= need) &&
                 (cfg->max_cache_bytes == 0 || use + excl + need <= cfg->max_cache_bytes);
    if (!enough && n > 0) {
        uint64_t target = cfg->max_cache_bytes - cfg->max_cache_bytes / 10;
        int reached = 0;
        qsort(list, n, sizeof(*list), cmp_atime);
        size_t cdlen = strlen(cfg->cache_dir);
        // Pass 0 drops unreachable files (remote gone), pass 1 LRU over mirrored; blanked entries
        // skipped.
        for (int pass = 0; pass < 2 && !reached; pass++) {
            for (size_t i = 0; i < n && !reached; i++) {
                if (list[i].path[0] == '\0') continue;
                if (strncmp(list[i].path, cfg->cache_dir, cdlen) != 0) {
                    continue;
                }
                const char* rel = list[i].path + cdlen;
                while (*rel == '/') rel++;
                int reachable = (*rel != '\0' && faccessat(cfg->remote_dirfd, rel, F_OK, 0) == 0);
                if ((pass == 0) == reachable) continue;
                if (unlink(list[i].path) == 0) {
                    if (use >= list[i].size)
                        use -= list[i].size;
                    else
                        use = 0;
                    if (fs_free != UINT64_MAX) fs_free += list[i].size;
                    list[i].path[0] = '\0';
                }
                reached = (fs_free >= need) &&
                          (cfg->max_cache_bytes == 0 || use + excl + need <= target);
            }
        }
        enough = (fs_free >= need) &&
                 (cfg->max_cache_bytes == 0 || use + excl + need <= cfg->max_cache_bytes);
    }

    free(list);
    if (cfg->max_cache_bytes > 0) {
        g_cache_est = use + excl + (enough ? need : 0);
    }
    pthread_mutex_unlock(&g_evict_mutex);
    return enough ? 0 : -ENOSPC;
}

[[nodiscard]] static int ensure_cache_space(struct fcache_config* cfg, uint64_t need,
                                            const char* except) {
    return ensure_cache_space_for(cfg, need, except, NULL);
}

[[nodiscard]] static int reserve_cache_space(struct fcache_config* cfg, uint64_t need,
                                             const char* except,
                                             const struct fcache_file_handle* self) {
    if (cfg->max_cache_bytes == 0) return 0;
    pthread_mutex_lock(&g_evict_mutex);
    if (need <= cfg->max_cache_bytes && g_cache_est <= cfg->max_cache_bytes - need) {
        g_cache_est += need;
        pthread_mutex_unlock(&g_evict_mutex);
        return 0;
    }
    pthread_mutex_unlock(&g_evict_mutex);
    return ensure_cache_space_for(cfg, need, except, self);
}

static void stream_finalize(struct fcache_file_handle* fh) {
    struct fcache_config* cfg = fh->cfg;
    struct stat src_stat = fh->src_stat;
    int cfd = fh->cache_fd;
    fh->cache_fd = -1;
    int rfd = fh->remote_fd;
    fh->remote_fd = -1;
    int publish = fh->complete;

    if (cfd >= 0) {
        if (publish) {
            struct stat rst;
            if (fstatat(cfg->remote_dirfd, fh->rel_path, &rst, 0) != 0 ||
                rst.st_ino != src_stat.st_ino || !same_file_version(&rst, &src_stat)) {
                publish = 0;
            } else {
                sync_cache_mtime(cfd, NULL, &rst.st_mtim);
            }
        }
        pthread_mutex_lock(&g_streams_mutex);
        if (fh->invalidated) {
            publish = 0;
        }
        if (publish && rename(fh->tmp_path, fh->cache_path) != 0) {
            publish = 0;
        }
        stream_unlink_locked(fh);
        pthread_mutex_unlock(&g_streams_mutex);
        if (!publish) {
            unlink(fh->tmp_path);
        }
        close(cfd);
    } else {
        stream_unregister(fh);
    }
    if (rfd >= 0) {
        close(rfd);
    }
    pthread_mutex_destroy(&fh->lock);
    free(fh->blocks);
    free(fh->rel_path);
    free(fh->cache_path);
    free(fh);
}

static void stream_drop_ref(struct fcache_file_handle* fh) {
    pthread_mutex_lock(&fh->lock);
    int last = (--fh->refs == 0);
    pthread_mutex_unlock(&fh->lock);
    if (last) {
        stream_finalize(fh);
    }
}

[[nodiscard]] static size_t block_len(const struct fcache_file_handle* fh, size_t b) {
    off_t start = (off_t)b * FCACHE_BLOCK;
    off_t left = fh->file_size - start;
    return (size_t)(left < FCACHE_BLOCK ? left : FCACHE_BLOCK);
}

[[nodiscard]] static int fill_block(struct fcache_file_handle* fh, size_t b, const char* data) {
    size_t len = block_len(fh, b);
    off_t off = (off_t)b * FCACHE_BLOCK;
    ssize_t w = pwrite(fh->cache_fd, data, len, off);
    if (w < 0 && errno == ENOSPC) {
        // Filled mid-copy by a racer: evict, retry once, else stay uncached (reads already
        // came from remote).
        uint64_t remain = (uint64_t)(fh->file_size - off);
        if (ensure_cache_space(fh->cfg, remain, NULL) == 0) {
            w = pwrite(fh->cache_fd, data, len, off);
        }
    }
    if (w < 0 || (size_t)w != len) return -1;
    atomic_store(&fh->blocks[b], 1);
    return 0;
}

[[nodiscard]] static int range_filled(const struct fcache_file_handle* fh, off_t offset,
                                      size_t size) {
    if (fh->fully_copied) return 1;
    if (offset < 0 || offset >= fh->file_size || size == 0) return 0;
    off_t end = offset + (off_t)size;
    if (end > fh->file_size) end = fh->file_size;
    for (size_t b = (size_t)(offset / FCACHE_BLOCK); (off_t)b * FCACHE_BLOCK < end; b++) {
        if (!atomic_load(&fh->blocks[b])) return 0;
    }
    return 1;
}

static void fill_from_read(struct fcache_file_handle* fh, const char* buf, off_t offset,
                           size_t len) {
    if (fh->fully_copied || fh->abort_copy || fh->invalidated || offset < 0) return;
    off_t end = offset + (off_t)len;
    for (size_t b = (size_t)((offset + FCACHE_BLOCK - 1) / FCACHE_BLOCK); b < fh->nblocks; b++) {
        off_t start = (off_t)b * FCACHE_BLOCK;
        if (start + (off_t)block_len(fh, b) > end) break;
        if (!atomic_load(&fh->blocks[b])) {
            (void)fill_block(fh, b, buf + (start - offset));
        }
    }
}

static void stream_copy(struct fcache_file_handle* fh, char* buf, size_t bufsize) {
    (void)bufsize;
    int ok = 1;
    for (size_t b = 0; b < fh->nblocks; b++) {
        if (fh->abort_copy || fh->invalidated) {
            ok = 0;
            break;
        }
        if (atomic_load(&fh->blocks[b])) continue;
        size_t len = block_len(fh, b);
        ssize_t r = pread(fh->remote_fd, buf, len, (off_t)b * FCACHE_BLOCK);
        if (r != (ssize_t)len || fill_block(fh, b, buf) != 0) {
            ok = 0;
            break;
        }
    }
    int complete = ok && !fh->abort_copy && !fh->invalidated;
    if (complete) {
        fh->fully_copied = 1;
    }

    pthread_mutex_lock(&fh->lock);
    fh->copy_done = 1;
    fh->complete = complete;
    pthread_mutex_unlock(&fh->lock);
    stream_drop_ref(fh);
}

[[nodiscard]] static void* pool_worker(void* arg) {
    (void)arg;
    size_t bufsize = (size_t)FCACHE_BLOCK;
    char* buf = malloc(bufsize);
    if (!buf) {
        return NULL;
    }
    for (;;) {
        pthread_mutex_lock(&g_pool_mutex);
        while (!g_job_head) {
            pthread_cond_wait(&g_pool_cond, &g_pool_mutex);
        }
        struct fcache_file_handle* fh = g_job_head;
        g_job_head = fh->job_next;
        if (!g_job_head) g_job_tail = NULL;
        fh->job_next = NULL;
        pthread_mutex_unlock(&g_pool_mutex);

        stream_copy(fh, buf, bufsize);

        pthread_mutex_lock(&g_pool_mutex);
        g_jobs_pending--;
        pthread_mutex_unlock(&g_pool_mutex);
    }
    return NULL;
}

[[nodiscard]] static int pool_try_reserve(void) {
    pthread_mutex_lock(&g_pool_mutex);
    int ok = g_pool_threads > 0 && g_jobs_pending < g_pool_threads * FCACHE_JOBS_PER_WORKER;
    if (ok) g_jobs_pending++;
    pthread_mutex_unlock(&g_pool_mutex);
    return ok;
}

static void pool_cancel_reservation(void) {
    pthread_mutex_lock(&g_pool_mutex);
    g_jobs_pending--;
    pthread_mutex_unlock(&g_pool_mutex);
}

static void pool_submit(struct fcache_file_handle* fh) {
    pthread_mutex_lock(&g_pool_mutex);
    fh->job_next = NULL;
    if (g_job_tail) {
        g_job_tail->job_next = fh;
    } else {
        g_job_head = fh;
    }
    g_job_tail = fh;
    pthread_cond_signal(&g_pool_cond);
    pthread_mutex_unlock(&g_pool_mutex);
}

static void pool_start(unsigned workers) {
    for (unsigned i = 0; i < workers; i++) {
        pthread_t t;
        if (pthread_create(&t, NULL, pool_worker, NULL) != 0) {
            break;
        }
        pthread_detach(t);
        pthread_mutex_lock(&g_pool_mutex);
        g_pool_threads++;
        pthread_mutex_unlock(&g_pool_mutex);
    }
}

static int remove_tree_entry(const char* path, const struct stat* st, int type,
                             struct FTW* ftw) {
    (void)st;
    (void)type;
    (void)ftw;
    (void)remove(path);
    return 0;
}

static void remove_cache_tree(const char* path) {
    (void)nftw(path, remove_tree_entry, 16, FTW_DEPTH | FTW_PHYS);
}

static void create_cache_parent_dirs(struct fcache_config* cfg, const char* cache_path) {
    size_t base = strlen(cfg->cache_dir);
    if (strncmp(cache_path, cfg->cache_dir, base) != 0 || cache_path[base] != '/') {
        return;
    }
    char tmp[PATH_MAX];
    int n = snprintf(tmp, sizeof(tmp), "%s", cache_path);
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        return;
    }
    char* last = strrchr(tmp, '/');
    if (!last || last <= tmp + base) {
        return;
    }
    *last = 0;
    for (char* p = tmp + base + 1;; p++) {
        if (*p != '/' && *p != '\0') continue;
        char saved = *p;
        *p = 0;
        if (mkdir(tmp, 0755) != 0 && errno == EEXIST) {
            struct stat st;
            if (lstat(tmp, &st) == 0 && !S_ISDIR(st.st_mode)) {
                (void)unlink(tmp);
                (void)mkdir(tmp, 0755);
            }
        }
        *p = saved;
        if (saved == '\0') break;
    }
}

static void sweep_tmp_dir(struct fcache_config* cfg) {
    DIR* dp = opendir(cfg->tmp_dir);
    if (!dp) {
        return;
    }
    struct dirent* de;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char victim[PATH_MAX];
        int m = snprintf(victim, sizeof(victim), "%s/%s", cfg->tmp_dir, de->d_name);
        if (m < 0 || (size_t)m >= sizeof(victim)) continue;
        remove_cache_tree(victim);
    }
    closedir(dp);
}

static void drop_cache_entry(const char* cpath) {
    struct stat cst;
    if (lstat(cpath, &cst) != 0) return;
    if (S_ISDIR(cst.st_mode)) {
        remove_cache_tree(cpath);
    } else {
        (void)unlink(cpath);
    }
}

[[nodiscard]] static int cache_matches_remote(struct fcache_config* cfg, const char* cpath,
                                              const char* rel) {
    struct stat cst, rst;
    if (lstat(cpath, &cst) != 0) return 0;
    if (S_ISREG(cst.st_mode) && fstatat(cfg->remote_dirfd, rel, &rst, 0) == 0 &&
        S_ISREG(rst.st_mode) && same_file_version(&cst, &rst)) {
        return 1;
    }
    if (S_ISREG(cst.st_mode)) {
        (void)unlink(cpath);
    }
    return 0;
}

[[nodiscard]] static int start_background_cache(struct fcache_config* cfg,
                                                struct fcache_file_handle* fh, mode_t src_mode) {
    int n = snprintf(fh->tmp_path, sizeof(fh->tmp_path), "%s/%d.%p", cfg->tmp_dir, getpid(),
                     (void*)fh);
    if (n < 0 || (size_t)n >= sizeof(fh->tmp_path)) {
        return -ENAMETOOLONG;
    }

    // Larger-than-cache files are never cached (would evict everything); serve from remote.
    uint64_t need = fh->file_size > 0 ? (uint64_t)fh->file_size : 4096;
    if (need > cache_capacity(cfg)) {
        return -ENOSPC;
    }
    fh->nblocks = (size_t)((fh->file_size + FCACHE_BLOCK - 1) / FCACHE_BLOCK);
    fh->blocks = calloc(fh->nblocks > 0 ? fh->nblocks : 1, sizeof(*fh->blocks));
    if (!fh->blocks) {
        return -ENOMEM;
    }
    if (!pool_try_reserve()) {
        return -EBUSY;
    }
    if (stream_register_if_unique(fh) != 0) {
        pool_cancel_reservation();
        return -EEXIST;
    }
    int space = (cfg->max_cache_bytes > 0) ? reserve_cache_space(cfg, need, NULL, fh)
                                           : ensure_cache_space_for(cfg, need, NULL, fh);
    if (space != 0) {
        stream_unregister(fh);
        pool_cancel_reservation();
        return -ENOSPC;
    }

    // Serialize check-and-create with eviction under one lock.
    pthread_mutex_lock(&g_evict_mutex);
    create_cache_parent_dirs(cfg, fh->cache_path);

    mode_t tmp_mode = (src_mode & 0777) != 0 ? (src_mode & 0777) : 0644;
    int fd = open(fh->tmp_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, tmp_mode);
    if (fd < 0 && errno == ENOSPC) {
        pthread_mutex_unlock(&g_evict_mutex);
        if (ensure_cache_space_for(cfg, need, NULL, fh) != 0) {
            stream_unregister(fh);
            pool_cancel_reservation();
            return -ENOSPC;
        }
        pthread_mutex_lock(&g_evict_mutex);
        fd = open(fh->tmp_path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, tmp_mode);
    }
    pthread_mutex_unlock(&g_evict_mutex);
    if (fd < 0) {
        int e = errno;
        stream_unregister(fh);
        pool_cancel_reservation();
        return -e;
    }

    pthread_mutex_lock(&fh->lock);
    fh->cache_fd = fd;
    fh->copy_done = 0;
    fh->complete = 0;
    fh->release_called = 0;
    fh->refs = 2;
    fh->is_streaming = 1;
    pthread_mutex_unlock(&fh->lock);
    atomic_store(&fh->read_end, 0);
    fh->abort_copy = 0;
    fh->fully_copied = 0;
    pool_submit(fh);
    return 0;
}

[[nodiscard]] static struct fcache_file_handle* new_direct_handle(struct fcache_config* cfg, int fd,
                                                                  int flags, const char* rel,
                                                                  const char* cpath,
                                                                  int is_cache_backed) {
    struct fcache_file_handle* fh = calloc(1, sizeof(*fh));
    if (!fh) return NULL;
    fh->cfg = cfg;
    fh->cache_fd = fd;
    fh->remote_fd = -1;
    fh->mirror_fd = -1;
    fh->open_flags = flags & ~O_APPEND;
    fh->copy_done = 1;
    fh->is_streaming = 0;
    fh->is_cache_backed = is_cache_backed;
    fh->rel_path = strdup(rel);
    fh->cache_path = strdup(cpath);
    if (!fh->rel_path || !fh->cache_path) {
        free(fh->rel_path);
        free(fh->cache_path);
        free(fh);
        return NULL;
    }
    pthread_mutex_init(&fh->lock, NULL);
    return fh;
}

static void free_handle(struct fcache_file_handle* fh) {
    if (!fh) return;
    free(fh->rel_path);
    free(fh->cache_path);
    pthread_mutex_destroy(&fh->lock);
    free(fh);
}

// Drop a too-small cache copy and continue on remote; caller holds fh->lock.
[[nodiscard]] static int convert_direct_to_remote(struct fcache_file_handle* fh) {
    int flags = fh->open_flags & ~(O_CREAT | O_TRUNC | O_EXCL | O_APPEND);
    int rfd = openat(fh->cfg->remote_dirfd, fh->rel_path, flags | O_CREAT, 0644);
    if (rfd < 0) return -errno;
    if (fh->cache_fd >= 0) close(fh->cache_fd);
    fh->cache_fd = rfd;
    fh->is_cache_backed = 0;
    if (fh->cache_path) unlink(fh->cache_path);
    return 0;
}

[[nodiscard]] static int fcache_statfs(const char* path, struct statvfs* stbuf) {
    (void)path;
    struct fcache_config* cfg = get_config();
    // Advertise remote size: bypassed writes fail only when remote itself is full.
    if (fstatvfs(cfg->remote_dirfd, stbuf) != 0) {
        return -errno;
    }
    return 0;
}

[[nodiscard]] static int fcache_getattr(const char* path, struct stat* stbuf,
                                        struct fuse_file_info* fi) {
    (void)fi;
    struct fcache_config* cfg = get_config();
    char rel[PATH_MAX];

    int err = build_rel_path(rel, sizeof(rel), path);
    if (err != 0) {
        return err;
    }

    // Remote-authoritative: missing from remote means nonexistent, stale cache copy or not.
    if (fstatat(cfg->remote_dirfd, rel, stbuf, 0) == 0) {
        if (cfg->mount_opts.uid_set) stbuf->st_uid = cfg->mount_opts.uid;
        if (cfg->mount_opts.gid_set) stbuf->st_gid = cfg->mount_opts.gid;
        return 0;
    }

    return -errno;
}

[[nodiscard]] static int fcache_readdir(const char* path, void* buf, fuse_fill_dir_t filler,
                                        off_t offset, struct fuse_file_info* fi,
                                        enum fuse_readdir_flags flags) {
    (void)offset;
    (void)fi;
    (void)flags;

    struct fcache_config* cfg = get_config();
    char rel[PATH_MAX];

    int err = build_rel_path(rel, sizeof(rel), path);
    if (err != 0) {
        return err;
    }

    // Remote-only listing: a backend deletion hides the file immediately, stale cache copy or not.
    int dfd = openat(cfg->remote_dirfd, rel, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) return -errno;
    DIR* dp = fdopendir(dfd);
    if (!dp) {
        int e = errno;
        close(dfd);
        return -e;
    }

    struct dirent* de;
    while ((de = readdir(dp)) != NULL) {
        struct stat st;
        memset(&st, 0, sizeof(st));
        st.st_ino = de->d_ino;
        st.st_mode = de->d_type << 12;

        if (cfg->mount_opts.uid_set) st.st_uid = cfg->mount_opts.uid;
        if (cfg->mount_opts.gid_set) st.st_gid = cfg->mount_opts.gid;

        if (filler(buf, de->d_name, &st, 0, 0)) break;
    }

    closedir(dp);
    return 0;
}

[[nodiscard]] static int fcache_open(const char* path, struct fuse_file_info* fi) {
    struct fcache_config* cfg = get_config();
    char cpath[PATH_MAX], rel[PATH_MAX];

    int err = build_cache_path(cpath, sizeof(cpath), cfg->cache_dir, path);
    if (err != 0) return err;
    err = build_rel_path(rel, sizeof(rel), path);
    if (err != 0) return err;

    struct stat rst;
    int remote_ok = (fstatat(cfg->remote_dirfd, rel, &rst, 0) == 0);
    int accmode = fi->flags & O_ACCMODE;
    int open_flags = fi->flags & ~O_APPEND;

    // Without O_CREAT (the kernel routes that to create), missing-from-remote means ENOENT.
    if ((fi->flags & O_CREAT) == 0 && !remote_ok) {
        return -ENOENT;
    }

    int is_cached = 0;
    if (remote_ok && S_ISREG(rst.st_mode)) {
        struct stat cst;
        if (lstat(cpath, &cst) == 0) {
            if (S_ISREG(cst.st_mode) && same_file_version(&cst, &rst)) {
                is_cached = 1;
            } else {
                drop_cache_entry(cpath);
            }
        }
    }

    if (is_cached) {
        touch_for_lru(cpath);
    }

    if (!is_cached && accmode == O_RDONLY && remote_ok && S_ISREG(rst.st_mode)) {
        int remote_fd = openat(cfg->remote_dirfd, rel, O_RDONLY | O_CLOEXEC);
        if (remote_fd >= 0) {
            struct stat st;
            if (fstat(remote_fd, &st) == 0) {
                struct fcache_file_handle* fh = calloc(1, sizeof(*fh));
                if (fh) {
                    fh->remote_fd = remote_fd;
                    fh->cache_fd = -1;
                    fh->mirror_fd = -1;
                    fh->open_flags = open_flags;
                    fh->file_size = st.st_size;
                    fh->src_stat = st;
                    fh->cfg = cfg;
                    fh->rel_path = strdup(rel);
                    fh->cache_path = strdup(cpath);
                    if (fh->rel_path && fh->cache_path) {
                        pthread_mutex_init(&fh->lock, NULL);
                        if (start_background_cache(cfg, fh, st.st_mode) == 0) {
                            fi->fh = (uintptr_t)fh;
                            return 0;
                        }
                        pthread_mutex_destroy(&fh->lock);
                    }
                    free(fh->blocks);
                    free(fh->rel_path);
                    free(fh->cache_path);
                    free(fh);
                }
            }
            close(remote_fd);
        }
    }

    int other_missing = 0;
    if ((fi->flags & O_TRUNC) != 0 && accmode != O_RDONLY) {
        invalidate_streams(rel);
        // Truncate the other copy first so a failure leaves the target untouched.
        int tr = is_cached ? truncate_at(cfg->remote_dirfd, rel, 0) : truncate(cpath, 0);
        if (tr != 0) {
            int e = is_cached ? -tr : errno;
            if (e != ENOENT) {
                return -e;
            }
            other_missing = 1;
        }
    }
    int fd = is_cached ? open(cpath, open_flags) : openat(cfg->remote_dirfd, rel, open_flags);
    if (fd < 0 && is_cached && errno == ENOENT && (fi->flags & O_CREAT) == 0) {
        // Evicted between lstat() and open(): fall back to remote.
        is_cached = 0;
        fd = openat(cfg->remote_dirfd, rel, open_flags);
    }
    if (fd < 0) return -errno;
    if (other_missing) {
        // O_TRUNC must leave a file on both sides; recreate the missing one (best effort).
        struct stat tst;
        mode_t m = 0644;
        if (fstat(fd, &tst) == 0 && (tst.st_mode & 0777) != 0) {
            m = tst.st_mode & 0777;
        }
        if (is_cached) {
            create_parent_dirs_at(cfg->remote_dirfd, rel);
            int ofd = openat(cfg->remote_dirfd, rel, O_WRONLY | O_CREAT | O_CLOEXEC, m);
            if (ofd >= 0) close(ofd);
        } else {
            create_cache_parent_dirs(cfg, cpath);
            int ofd = open(cpath, O_WRONLY | O_CREAT | O_CLOEXEC, m);
            if (ofd >= 0) close(ofd);
        }
    }
    if (is_cached && (fi->flags & O_TRUNC) != 0 && accmode != O_RDONLY) {
        struct stat trst;
        if (fstatat(cfg->remote_dirfd, rel, &trst, 0) == 0) {
            sync_cache_mtime(fd, NULL, &trst.st_mtim);
        }
    }

    struct fcache_file_handle* fh = new_direct_handle(cfg, fd, open_flags, rel, cpath, is_cached);
    if (!fh) {
        close(fd);
        return -ENOMEM;
    }
    if (is_cached && accmode != O_RDONLY) {
        fh->mirror_fd = openat(cfg->remote_dirfd, rel, O_WRONLY | O_CLOEXEC);
    }
    fi->fh = (uintptr_t)fh;
    return 0;
}

[[nodiscard]] static int fcache_read(const char* path, char* buf, size_t size, off_t offset,
                                     struct fuse_file_info* fi) {
    (void)path;
    struct fcache_file_handle* fh = (struct fcache_file_handle*)(uintptr_t)fi->fh;
    if (!fh) return -EBADF;

    if (fh->is_streaming) {
        if (fh->remote_fd < 0) return -EBADF;
        ssize_t res = -1;
        if (!fh->invalidated && range_filled(fh, offset, size)) {
            res = pread(fh->cache_fd, buf, size, offset);
        }
        if (res < 0) {
            res = pread(fh->remote_fd, buf, size, offset);
            if (res > 0) fill_from_read(fh, buf, offset, (size_t)res);
        }
        if (res < 0) return -errno;
        long long end = (long long)offset + res;
        long long prev = atomic_load(&fh->read_end);
        while (end > prev && !atomic_compare_exchange_weak(&fh->read_end, &prev, end)) {
        }
        return (int)res;
    }

    // Lock across pread: a write-triggered conversion must not close the fd mid-read.
    pthread_mutex_lock(&fh->lock);
    int fd = fh->cache_fd;
    ssize_t res = (fd >= 0) ? pread(fd, buf, size, offset) : -1;
    int err = (res < 0) ? (fd >= 0 ? errno : EBADF) : 0;
    pthread_mutex_unlock(&fh->lock);
    if (res < 0) return -err;
    return (int)res;
}
// Mirror to remote (recreate if missing); failure fails the user write, never goes silent. Returns
// -errno.
[[nodiscard]] static int mirror_to_remote(struct fcache_config* cfg, int mirror_fd, mode_t cmode,
                                          const char* rel, const char* buf, size_t len,
                                          off_t offset, struct timespec* out_mtime,
                                          int* out_has_mtime) {
    int rfd = (mirror_fd >= 0) ? mirror_fd : openat(cfg->remote_dirfd, rel, O_WRONLY | O_CLOEXEC);
    if (rfd < 0 && errno == ENOENT) {
        mode_t m = (cmode & 0777) != 0 ? (cmode & 0777) : 0644;
        create_parent_dirs_at(cfg->remote_dirfd, rel);
        rfd = openat(cfg->remote_dirfd, rel, O_WRONLY | O_CREAT | O_CLOEXEC, m);
    }
    if (rfd < 0) return -errno;
    ssize_t w = pwrite(rfd, buf, len, offset);
    int e = (w < 0) ? errno : 0;
    if (w >= 0 && (size_t)w == len && out_mtime && out_has_mtime) {
        struct stat rst;
        if (fstat(rfd, &rst) == 0) {
            *out_mtime = rst.st_mtim;
            *out_has_mtime = 1;
        }
    }
    if (rfd != mirror_fd) close(rfd);
    if (w < 0) return -e;
    if ((size_t)w != len) return -EIO;
    return 0;
}

[[nodiscard]] static int fcache_write(const char* path, const char* buf, size_t size, off_t offset,
                                      struct fuse_file_info* fi) {
    struct fcache_file_handle* fh = (struct fcache_file_handle*)(uintptr_t)fi->fh;
    if (!fh || fh->is_streaming || fh->cache_fd < 0) return -EBADF;

    struct fcache_config* cfg = get_config();
    invalidate_streams(fh->rel_path);

    pthread_mutex_lock(&fh->lock);
    if (!fh->is_cache_backed && fh->cache_path) {
        unlink(fh->cache_path);
    }
    if (fh->is_cache_backed && cfg->max_cache_bytes > 0) {
        struct stat gst;
        uint64_t end = (uint64_t)offset + (uint64_t)size;
        if (fstat(fh->cache_fd, &gst) == 0 && end > (uint64_t)gst.st_size &&
            reserve_cache_space(cfg, end - (uint64_t)gst.st_size, fh->cache_path, NULL) != 0) {
            if (fh->cache_path) unlink(fh->cache_path);
            int cr = convert_direct_to_remote(fh);
            if (cr != 0) {
                pthread_mutex_unlock(&fh->lock);
                return cr;
            }
        }
    }
    ssize_t res = pwrite(fh->cache_fd, buf, size, offset);
    // Save errno now: ensure_cache_space() clobbers it, and the checks below need the original
    // reason.
    int e = (res < 0) ? errno : 0;
    if (res < 0 && e == ENOSPC && fh->is_cache_backed) {
        // Cache full: evict (spares the file being grown) and retry.
        if (ensure_cache_space(cfg, size, fh->cache_path) == 0) {
            res = pwrite(fh->cache_fd, buf, size, offset);
            e = (res < 0) ? errno : 0;
        }
    }
    if (res < 0 && e == ENOSPC && fh->is_cache_backed) {
        // Still full (write bigger than cache): drop the cache copy, finish on remote.
        if (convert_direct_to_remote(fh) == 0) {
            res = pwrite(fh->cache_fd, buf, size, offset);
            e = (res < 0) ? errno : 0;
        } else {
            res = -1;
            e = ENOSPC;
        }
    }
    if (res < 0) {
        pthread_mutex_unlock(&fh->lock);
        return -e;
    }
    int backed = fh->is_cache_backed;
    int cfd = fh->cache_fd;
    int mfd = fh->mirror_fd;
    mode_t cmode = 0;
    if (backed && cfd >= 0) {
        // Mirror runs unlocked; capture the mode now, never touch the fd there.
        struct stat cst;
        if (fstat(cfd, &cst) == 0) cmode = cst.st_mode;
    }
    pthread_mutex_unlock(&fh->lock);

    if (backed && cfd >= 0) {
        char rel[PATH_MAX];
        if (build_rel_path(rel, sizeof(rel), path) == 0) {
            struct timespec rmtime = {0};
            int has_mtime = 0;
            int mr = mirror_to_remote(cfg, mfd, cmode, rel, buf, (size_t)res, offset, &rmtime,
                                      &has_mtime);
            if (mr != 0) {
                // Report the mirror failure (never silent); drop the diverged copy, convert
                // best-effort.
                pthread_mutex_lock(&fh->lock);
                if (fh->is_cache_backed && fh->cache_fd == cfd) {
                    if (fh->cache_path) unlink(fh->cache_path);
                    (void)convert_direct_to_remote(fh);
                }
                pthread_mutex_unlock(&fh->lock);
                return mr;
            }
            if (has_mtime) {
                pthread_mutex_lock(&fh->lock);
                if (fh->is_cache_backed && fh->cache_fd == cfd) {
                    sync_cache_mtime(cfd, NULL, &rmtime);
                }
                pthread_mutex_unlock(&fh->lock);
            }
        }
    }

    return (int)res;
}

[[nodiscard]] static int fcache_create(const char* path, mode_t mode, struct fuse_file_info* fi) {
    struct fcache_config* cfg = get_config();
    char cpath[PATH_MAX], rel[PATH_MAX];

    int err = build_cache_path(cpath, sizeof(cpath), cfg->cache_dir, path);
    if (err != 0) return err;
    err = build_rel_path(rel, sizeof(rel), path);
    if (err != 0) return err;

    invalidate_streams(rel);
    create_cache_parent_dirs(cfg, cpath);
    create_parent_dirs_at(cfg->remote_dirfd, rel);

    mode &= ~effective_umask(cfg);
    int open_flags = (fi->flags | O_CREAT) & ~O_APPEND;

    int rfd = openat(cfg->remote_dirfd, rel, open_flags, mode);
    if (rfd < 0) return -errno;

    drop_cache_entry(cpath);
    struct stat rst;
    int remote_empty = (fstat(rfd, &rst) == 0 && S_ISREG(rst.st_mode) && rst.st_size == 0);
    int cfd = -1;
    if (remote_empty) {
        int cache_flags = (open_flags | O_CREAT | O_TRUNC) & ~O_EXCL;
        cfd = open(cpath, cache_flags, mode);
        if (cfd < 0 && errno == ENOSPC) {
            // Make room instead of silently going remote-only.
            if (ensure_cache_space(cfg, 4096, NULL) == 0) {
                cfd = open(cpath, cache_flags, mode);
            }
        }
    }
    struct fcache_file_handle* fh;
    if (cfd >= 0) {
        sync_cache_mtime(cfd, NULL, &rst.st_mtim);
        fh = new_direct_handle(cfg, cfd, open_flags, rel, cpath, 1);
        if (!fh) {
            close(cfd);
            close(rfd);
            return -ENOMEM;
        }
        if ((open_flags & O_ACCMODE) != O_RDONLY) {
            fh->mirror_fd = rfd;
        } else {
            close(rfd);
        }
    } else {
        fh = new_direct_handle(cfg, rfd, open_flags, rel, cpath, 0);
        if (!fh) {
            close(rfd);
            return -ENOMEM;
        }
    }
    fi->fh = (uintptr_t)fh;

    return 0;
}

[[nodiscard]] static int fcache_mkdir(const char* path, mode_t mode) {
    struct fcache_config* cfg = get_config();
    char cpath[PATH_MAX], rel[PATH_MAX];

    int err = build_cache_path(cpath, sizeof(cpath), cfg->cache_dir, path);
    if (err != 0) return err;
    err = build_rel_path(rel, sizeof(rel), path);
    if (err != 0) return err;

    mode &= ~effective_umask(cfg);

    mkdir(cpath, mode);
    if (mkdirat(cfg->remote_dirfd, rel, mode) != 0 && errno != EEXIST) {
        return -errno;
    }

    return 0;
}

[[nodiscard]] static int fcache_mknod(const char* path, mode_t mode, dev_t rdev) {
    struct fcache_config* cfg = get_config();
    char cpath[PATH_MAX], rel[PATH_MAX];

    int err = build_cache_path(cpath, sizeof(cpath), cfg->cache_dir, path);
    if (err != 0) return err;
    err = build_rel_path(rel, sizeof(rel), path);
    if (err != 0) return err;

    create_cache_parent_dirs(cfg, cpath);
    create_parent_dirs_at(cfg->remote_dirfd, rel);

    mode &= ~effective_umask(cfg);

    (void)mknod(cpath, mode, rdev);
    if (mknodat(cfg->remote_dirfd, rel, mode, rdev) != 0) {
        return -errno;
    }

    return 0;
}

[[nodiscard]] static int fcache_rename(const char* from, const char* to, unsigned int flags) {
    if (flags != 0) {
        return -EINVAL;
    }
    struct fcache_config* cfg = get_config();
    char cfrom[PATH_MAX], rel_from[PATH_MAX], cto[PATH_MAX], rel_to[PATH_MAX];

    int err = build_cache_path(cfrom, sizeof(cfrom), cfg->cache_dir, from);
    if (err != 0) return err;
    err = build_rel_path(rel_from, sizeof(rel_from), from);
    if (err != 0) return err;
    err = build_cache_path(cto, sizeof(cto), cfg->cache_dir, to);
    if (err != 0) return err;
    err = build_rel_path(rel_to, sizeof(rel_to), to);
    if (err != 0) return err;

    invalidate_streams(rel_from);
    invalidate_streams(rel_to);
    create_cache_parent_dirs(cfg, cto);
    create_parent_dirs_at(cfg->remote_dirfd, rel_to);

    int cache_moved = (rename(cfrom, cto) == 0);
    if (!cache_moved) {
        drop_cache_entry(cto);
    }
    if (renameat(cfg->remote_dirfd, rel_from, cfg->remote_dirfd, rel_to) != 0) {
        int e = errno;
        if (cache_moved) {
            (void)rename(cto, cfrom);
        }
        return -e;
    }
    return 0;
}

[[nodiscard]] static int fcache_unlink(const char* path) {
    struct fcache_config* cfg = get_config();
    char cpath[PATH_MAX], rel[PATH_MAX];

    int err = build_cache_path(cpath, sizeof(cpath), cfg->cache_dir, path);
    if (err != 0) return err;
    err = build_rel_path(rel, sizeof(rel), path);
    if (err != 0) return err;

    invalidate_streams(rel);
    int cok = (unlink(cpath) == 0);
    if (unlinkat(cfg->remote_dirfd, rel, 0) != 0) {
        // Remote already gone: deleting the surviving cache copy still fulfills the unlink.
        if (errno == ENOENT && cok) return 0;
        return -errno;
    }

    return 0;
}

[[nodiscard]] static int fcache_rmdir(const char* path) {
    struct fcache_config* cfg = get_config();
    char cpath[PATH_MAX], rel[PATH_MAX];

    int err = build_cache_path(cpath, sizeof(cpath), cfg->cache_dir, path);
    if (err != 0) return err;
    err = build_rel_path(rel, sizeof(rel), path);
    if (err != 0) return err;

    invalidate_streams(rel);
    int cok = (rmdir(cpath) == 0);
    if (unlinkat(cfg->remote_dirfd, rel, AT_REMOVEDIR) != 0) {
        if (errno == ENOENT && cok) return 0;
        return -errno;
    }

    return 0;
}

[[nodiscard]] static int fcache_fsync(const char* path, int isdatasync, struct fuse_file_info* fi) {
    struct fcache_file_handle* fh = (struct fcache_file_handle*)(uintptr_t)fi->fh;
    if (!fh) return -EBADF;
    if (fh->is_streaming) return 0;

    struct fcache_config* cfg = get_config();
    pthread_mutex_lock(&fh->lock);
    int fd = fh->cache_fd;
    int backed = fh->is_cache_backed;
    int res = 0;
    if (fd >= 0) {
        res = ((isdatasync ? fdatasync(fd) : fsync(fd)) != 0) ? -errno : 0;
    }
    pthread_mutex_unlock(&fh->lock);
    if (res != 0 && res != -EINVAL && res != -EROFS) {
        return res;
    }

    if (backed) {
        int rfd = fh->mirror_fd;
        if (rfd < 0) {
            char rel[PATH_MAX];
            int err = build_rel_path(rel, sizeof(rel), path);
            if (err != 0) return err;
            rfd = openat(cfg->remote_dirfd, rel, O_RDONLY | O_CLOEXEC);
            if (rfd < 0) return -errno;
        }
        int rres = ((isdatasync ? fdatasync(rfd) : fsync(rfd)) != 0) ? -errno : 0;
        if (rfd != fh->mirror_fd) close(rfd);
        if (rres != 0 && rres != -EINVAL && rres != -EROFS) {
            return rres;
        }
    }
    return 0;
}

[[nodiscard]] static int fcache_release(const char* path, struct fuse_file_info* fi) {
    (void)path;
    struct fcache_file_handle* fh = (struct fcache_file_handle*)(uintptr_t)fi->fh;
    if (!fh) return 0;

    if (fh->is_streaming) {
        uint64_t limit = fh->cfg->mount_opts.prefetch_max;
        pthread_mutex_lock(&fh->lock);
        fh->release_called = 1;
        if (!fh->copy_done && limit > 0 && (uint64_t)fh->file_size > limit &&
            atomic_load(&fh->read_end) < (long long)fh->file_size) {
            fh->abort_copy = 1;
        }
        pthread_mutex_unlock(&fh->lock);
        stream_drop_ref(fh);
    } else {
        if (fh->cache_fd >= 0) close(fh->cache_fd);
        if (fh->mirror_fd >= 0) close(fh->mirror_fd);
        free_handle(fh);
    }
    return 0;
}

[[nodiscard]] static int truncate_cache_fd(struct fcache_config* cfg, int fd, const char* cpath,
                                           off_t size) {
    struct stat st;
    if (fstat(fd, &st) != 0) return -errno;
    uint64_t need = (size > st.st_size) ? (uint64_t)(size - st.st_size) : 0;
    if (need > 0 && reserve_cache_space(cfg, need, cpath, NULL) != 0) return -ENOSPC;
    if (ftruncate(fd, size) == 0) return 0;
    if (errno != ENOSPC) return -errno;
    if (ensure_cache_space(cfg, need, cpath) == 0 && ftruncate(fd, size) == 0) return 0;
    return -ENOSPC;
}

[[nodiscard]] static int truncate_remote_path(struct fcache_config* cfg, const char* rel,
                                              const char* cpath, off_t size) {
    int tr = truncate_at(cfg->remote_dirfd, rel, size);
    if (tr != -ENOENT) return tr;
    struct stat cst;
    mode_t m = 0644;
    if (stat(cpath, &cst) == 0 && (cst.st_mode & 0777) != 0) {
        m = cst.st_mode & 0777;
    }
    create_parent_dirs_at(cfg->remote_dirfd, rel);
    int rfd = openat(cfg->remote_dirfd, rel, O_WRONLY | O_CREAT | O_CLOEXEC, m);
    if (rfd < 0) return -errno;
    int res = (ftruncate(rfd, size) != 0) ? -errno : 0;
    close(rfd);
    return res;
}

[[nodiscard]] static int truncate_handle(struct fcache_config* cfg, struct fcache_file_handle* fh,
                                         const char* rel, const char* cpath, off_t size) {
    pthread_mutex_lock(&fh->lock);
    int res;
    if (fh->is_cache_backed) {
        res = truncate_cache_fd(cfg, fh->cache_fd, fh->cache_path, size);
        if (res == 0) {
            res = (fh->mirror_fd >= 0)
                      ? ((ftruncate(fh->mirror_fd, size) != 0) ? -errno : 0)
                      : truncate_at(cfg->remote_dirfd, rel, size);
        }
        if (res == 0) {
            struct stat rst;
            int sr = (fh->mirror_fd >= 0) ? fstat(fh->mirror_fd, &rst)
                                          : fstatat(cfg->remote_dirfd, rel, &rst, 0);
            if (sr == 0) {
                sync_cache_mtime(fh->cache_fd, NULL, &rst.st_mtim);
            }
        } else {
            if (fh->cache_path) unlink(fh->cache_path);
            res = convert_direct_to_remote(fh);
            if (res == 0) {
                res = (ftruncate(fh->cache_fd, size) != 0) ? -errno : 0;
            }
        }
    } else {
        res = (ftruncate(fh->cache_fd, size) != 0) ? -errno : 0;
        (void)unlink(cpath);
    }
    pthread_mutex_unlock(&fh->lock);
    return res;
}

[[nodiscard]] static int fcache_truncate(const char* path, off_t size, struct fuse_file_info* fi) {
    struct fcache_config* cfg = get_config();
    char cpath[PATH_MAX], rel[PATH_MAX];

    int err = build_cache_path(cpath, sizeof(cpath), cfg->cache_dir, path);
    if (err != 0) return err;
    err = build_rel_path(rel, sizeof(rel), path);
    if (err != 0) return err;

    invalidate_streams(rel);
    struct fcache_file_handle* fh = fi ? (struct fcache_file_handle*)(uintptr_t)fi->fh : NULL;
    if (fh && !fh->is_streaming) {
        return truncate_handle(cfg, fh, rel, cpath, size);
    }

    int cfd = -1;
    if (cache_matches_remote(cfg, cpath, rel)) {
        cfd = open(cpath, O_WRONLY | O_CLOEXEC);
        if (cfd >= 0 && truncate_cache_fd(cfg, cfd, cpath, size) != 0) {
            close(cfd);
            cfd = -1;
            (void)unlink(cpath);
        }
    }
    int tr = truncate_remote_path(cfg, rel, cpath, size);
    if (tr != 0) {
        if (cfd >= 0) {
            close(cfd);
            (void)unlink(cpath);
        }
        return tr;
    }
    if (cfd >= 0) {
        struct stat rst;
        if (fstatat(cfg->remote_dirfd, rel, &rst, 0) == 0) {
            sync_cache_mtime(cfd, NULL, &rst.st_mtim);
        }
        close(cfd);
    }
    return 0;
}

[[nodiscard]] static int fcache_utimens(const char* path, const struct timespec tv[2],
                                        struct fuse_file_info* fi) {
    (void)fi;
    struct fcache_config* cfg = get_config();
    char cpath[PATH_MAX], rel[PATH_MAX];

    int err = build_cache_path(cpath, sizeof(cpath), cfg->cache_dir, path);
    if (err != 0) return err;
    err = build_rel_path(rel, sizeof(rel), path);
    if (err != 0) return err;

    int cache_valid = cache_matches_remote(cfg, cpath, rel);
    if (utimensat(cfg->remote_dirfd, rel, tv, AT_SYMLINK_NOFOLLOW) != 0) {
        return -errno;
    }
    struct stat rst;
    if (cache_valid && fstatat(cfg->remote_dirfd, rel, &rst, AT_SYMLINK_NOFOLLOW) == 0) {
        struct timespec exact[2] = {rst.st_atim, rst.st_mtim};
        (void)utimensat(AT_FDCWD, cpath, exact, AT_SYMLINK_NOFOLLOW);
    }
    return 0;
}

[[nodiscard]] static int fcache_chmod(const char* path, mode_t mode, struct fuse_file_info* fi) {
    (void)fi;
    struct fcache_config* cfg = get_config();
    char cpath[PATH_MAX], rel[PATH_MAX];

    int err = build_cache_path(cpath, sizeof(cpath), cfg->cache_dir, path);
    if (err != 0) return err;
    err = build_rel_path(rel, sizeof(rel), path);
    if (err != 0) return err;

    chmod(cpath, mode);
    if (fchmodat(cfg->remote_dirfd, rel, mode, 0) != 0) {
        return -errno;
    }
    return 0;
}

[[nodiscard]] static int fcache_chown(const char* path, uid_t uid, gid_t gid,
                                      struct fuse_file_info* fi) {
    (void)fi;
    struct fcache_config* cfg = get_config();
    char cpath[PATH_MAX], rel[PATH_MAX];

    int err = build_cache_path(cpath, sizeof(cpath), cfg->cache_dir, path);
    if (err != 0) return err;
    err = build_rel_path(rel, sizeof(rel), path);
    if (err != 0) return err;

    if (chown(cpath, uid, gid) != 0) {
    }
    if (fchownat(cfg->remote_dirfd, rel, uid, gid, 0) != 0) {
        return -errno;
    }
    return 0;
}

static struct fcache_mount_opts g_mount_opts;
static uint64_t g_max_cache_bytes;

static void* fcache_init(struct fuse_conn_info* conn, struct fuse_config* fuse_cfg) {
    if (conn->capable & FUSE_CAP_DONT_MASK) {
        conn->want |= FUSE_CAP_DONT_MASK;
    }
    fuse_cfg->use_ino = 1;
    return fuse_get_context()->private_data;
}

static const struct fuse_operations fcache_ops = {
    .getattr = fcache_getattr,
    .readdir = fcache_readdir,
    .open = fcache_open,
    .read = fcache_read,
    .write = fcache_write,
    .create = fcache_create,
    .mknod = fcache_mknod,
    .unlink = fcache_unlink,
    .rename = fcache_rename,
    .mkdir = fcache_mkdir,
    .rmdir = fcache_rmdir,
    .release = fcache_release,
    .fsync = fcache_fsync,
    .truncate = fcache_truncate,
    .chmod = fcache_chmod,
    .chown = fcache_chown,
    .utimens = fcache_utimens,
    .statfs = fcache_statfs,
    .init = fcache_init,
};

static struct fuse* g_fuse;
static struct fuse_session* g_session;
static pthread_t g_sigthread;
static volatile sig_atomic_t g_unmounted;
static pthread_mutex_t g_teardown_mutex = PTHREAD_MUTEX_INITIALIZER;
static char g_mountpoint[PATH_MAX];
static time_t g_start_time;
static time_t g_first_sig;

#define FCACHE_SIG_GRACE_SECONDS 3

static void phase_log(const char* msg) {
    fprintf(stderr, "fcache: [+%lds] %s\n", (long)(time(NULL) - g_start_time), msg);
}

// sigwait thread: first signal exits the session AND unmounts, since exit alone stalls libfuse
// < 3.18 on Bionic.
static void* signal_thread(void* arg) {
    (void)arg;
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGHUP);
    for (;;) {
        int sig = 0;
        if (sigwait(&set, &sig) != 0) {
            continue;
        }
        time_t now = time(NULL);
        if (g_first_sig == 0) {
            g_first_sig = now;
            phase_log("signal received, unmounting...");
            pthread_mutex_lock(&g_teardown_mutex);
            if (g_session) {
                fuse_session_exit(g_session);
            }
            if (g_fuse && !g_unmounted) {
                // Plain umount first: under proot, libfuse's MNT_FORCE can fail while plain umount
                // succeeds.
                umount2(g_mountpoint, 0);
                fuse_unmount(g_fuse);
                g_unmounted = 1;
            }
            pthread_mutex_unlock(&g_teardown_mutex);
        } else if (now - g_first_sig >= FCACHE_SIG_GRACE_SECONDS) {
            phase_log(
                "still exiting, force quitting "
                "(stale mount may need fusermount -u)");
            _exit(128 + sig);
        } else {
            pthread_mutex_lock(&g_teardown_mutex);
            if (g_session) {
                fuse_session_exit(g_session);
            }
            pthread_mutex_unlock(&g_teardown_mutex);
        }
    }
    return NULL;
}

static void block_exit_signals(void) {
    // Process-wide so every later thread inherits it; only the signal thread waits.
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGHUP);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
    signal(SIGPIPE, SIG_IGN);
}

int main(int argc, char* argv[]) {
    static const struct option long_opts[] = {{"foreground", no_argument, NULL, 'f'},
                                              {"debug", no_argument, NULL, 'd'},
                                              {"option", required_argument, NULL, 'o'},
                                              {"help", no_argument, NULL, 'h'},
                                              {NULL, 0, NULL, 0}};

    int opt;
    int foreground = 0;
    int debug = 0;
    g_start_time = time(NULL);
    memset(&g_mount_opts, 0, sizeof(g_mount_opts));
    g_mount_opts.workers = FCACHE_DEFAULT_WORKERS;
    g_mount_opts.prefetch_max = FCACHE_DEFAULT_PREFETCH_MAX;
    g_max_cache_bytes = 0;

    while ((opt = getopt_long(argc, argv, "fdo:h", long_opts, NULL)) != -1) {
        switch (opt) {
            case 'f':
                foreground = 1;
                break;
            case 'd':
                debug = 1;
                break;
            case 'o':
                if (parse_mount_opts(optarg, &g_mount_opts, &g_max_cache_bytes) != 0) {
                    return 1;
                }
                break;
            case 'h':
                usage(argv[0]);
                return 0;
            default:
                usage(argv[0]);
                return 1;
        }
    }

    if (optind + 3 != argc) {
        usage(argv[0]);
        return 1;
    }

    struct fcache_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.remote_dirfd = -1;

    if (!realpath(argv[optind], cfg.cache_dir)) {
        perror("realpath cache_dir");
        return 1;
    }
    if (!realpath(argv[optind + 1], cfg.remote_dir)) {
        perror("realpath remote_dir");
        return 1;
    }

    const char* mountpoint = argv[optind + 2];
    // Absolute: libfuse chdir("/")s, so a relative mountpoint would dangle at unmount time.
    static char mount_abs[PATH_MAX];
    if (!realpath(mountpoint, mount_abs)) {
        fprintf(stderr, "fcache: mountpoint '%s': %s\n", mountpoint, strerror(errno));
        return 1;
    }
    mountpoint = mount_abs;
    snprintf(g_mountpoint, sizeof(g_mountpoint), "%s", mount_abs);

    if (path_is_prefix(cfg.cache_dir, cfg.remote_dir) ||
        path_is_prefix(cfg.remote_dir, cfg.cache_dir)) {
        fprintf(stderr, "fcache: cache_dir and remote_dir must not overlap\n");
        return 1;
    }
    if (path_is_prefix(cfg.cache_dir, mount_abs) || path_is_prefix(mount_abs, cfg.cache_dir)) {
        fprintf(stderr, "fcache: cache_dir and mountpoint must not overlap\n");
        return 1;
    }
    if (strcmp(cfg.remote_dir, mount_abs) != 0 && path_is_prefix(cfg.remote_dir, mount_abs)) {
        fprintf(stderr, "fcache: mountpoint cannot be inside remote_dir\n");
        return 1;
    }

    {
        int tn = snprintf(cfg.tmp_dir, sizeof(cfg.tmp_dir), "%s/%s", cfg.cache_dir, FCACHE_TMP_DIR);
        if (tn < 0 || (size_t)tn >= sizeof(cfg.tmp_dir)) {
            fprintf(stderr, "fcache: cache_dir path too long\n");
            return 1;
        }
        struct stat tst;
        if (lstat(cfg.tmp_dir, &tst) == 0 && !S_ISDIR(tst.st_mode)) {
            (void)unlink(cfg.tmp_dir);
        }
        if (mkdir(cfg.tmp_dir, 0700) != 0 && errno != EEXIST) {
            perror("mkdir cache tmp dir");
            return 1;
        }
        sweep_tmp_dir(&cfg);
    }

    // Pin remote_dir before mounting so in-place mounts (remote_dir == mountpoint) stay anchored
    // below the FUSE mount.
    cfg.remote_dirfd = open(cfg.remote_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (cfg.remote_dirfd < 0) {
        perror("open remote_dir");
        return 1;
    }

    // Only fuse-known opts here (ours consumed above); mountpoint excluded, -f is ours, -d is
    // -odebug.
    int fuse_argc = 0;
    char* fuse_argv[16];
    char* uid_opt = NULL;
    char* gid_opt = NULL;
    char* subtype_opt = NULL;
    char* progcopy = strdup(argv[0]);
    fuse_argv[fuse_argc++] = argv[0];

    if (progcopy) {
        char* base = basename(progcopy);
        subtype_opt = malloc(strlen(base) + 16);
        if (subtype_opt) {
            snprintf(subtype_opt, strlen(base) + 16, "-osubtype=%s", base);
            fuse_argv[fuse_argc++] = subtype_opt;
        }
        free(progcopy);
    }

    if (debug) {
        fuse_argv[fuse_argc++] = "-odebug";
    }
    if (g_mount_opts.allow_other) {
        fuse_argv[fuse_argc++] = "-oallow_other";
    }
    if (g_mount_opts.allow_other && !g_mount_opts.no_default_permissions) {
        g_mount_opts.default_permissions = 1;
    }
    if (g_mount_opts.default_permissions && g_mount_opts.no_default_permissions) {
        fprintf(stderr, "fcache: default_permissions and no_default_permissions conflict\n");
        free(subtype_opt);
        close(cfg.remote_dirfd);
        return 1;
    }
    if (g_mount_opts.default_permissions) {
        fuse_argv[fuse_argc++] = "-odefault_permissions";
    }
    if (g_mount_opts.uid_set) {
        uid_opt = malloc(32);
        if (!uid_opt) {
            free(subtype_opt);
            close(cfg.remote_dirfd);
            return 1;
        }
        snprintf(uid_opt, 32, "-ouid=%u", g_mount_opts.uid);
        fuse_argv[fuse_argc++] = uid_opt;
    }
    if (g_mount_opts.gid_set) {
        gid_opt = malloc(32);
        if (!gid_opt) {
            free(uid_opt);
            free(subtype_opt);
            close(cfg.remote_dirfd);
            return 1;
        }
        snprintf(gid_opt, 32, "-ogid=%u", g_mount_opts.gid);
        fuse_argv[fuse_argc++] = gid_opt;
    }
    fuse_argv[fuse_argc] = NULL;

    cfg.mount_opts = g_mount_opts;
    cfg.max_cache_bytes = g_max_cache_bytes;
    if (cfg.max_cache_bytes > 0) {
        (void)ensure_cache_space(&cfg, 0, NULL);
    }

    // Daemon must not strip bits; create/mkdir/mknod apply the umask explicitly.
    umask(0);

    // Same bootstrap as fuse_main, minus libfuse signal handling (dedicated sigwait thread
    // instead).
    struct fuse_args fargs = FUSE_ARGS_INIT(fuse_argc, fuse_argv);
    struct fuse* fh_fuse = fuse_new(&fargs, &fcache_ops, sizeof(fcache_ops), &cfg);
    if (!fh_fuse) {
        free(uid_opt);
        free(gid_opt);
        free(subtype_opt);
        close(cfg.remote_dirfd);
        return 1;
    }
    if (fuse_mount(fh_fuse, mountpoint) != 0) {
        fuse_destroy(fh_fuse);
        free(uid_opt);
        free(gid_opt);
        free(subtype_opt);
        close(cfg.remote_dirfd);
        return 1;
    }
    int fg = foreground || debug;
    if (fuse_daemonize(fg) != 0) {
        fuse_unmount(fh_fuse);
        fuse_destroy(fh_fuse);
        free(uid_opt);
        free(gid_opt);
        free(subtype_opt);
        close(cfg.remote_dirfd);
        return 1;
    }
    g_fuse = fh_fuse;
    g_session = fuse_get_session(fh_fuse);
    block_exit_signals();
    if (pthread_create(&g_sigthread, NULL, signal_thread, NULL) != 0) {
        perror("pthread_create");
        fuse_unmount(fh_fuse);
        fuse_destroy(fh_fuse);
        free(uid_opt);
        free(gid_opt);
        free(subtype_opt);
        close(cfg.remote_dirfd);
        return 1;
    }
    // Detached: -std=c23 hides pthread_cancel on Bionic, and joining a sigwait-blocked thread needs
    // it.
    pthread_detach(g_sigthread);
    pool_start(cfg.mount_opts.workers);

    {
        char msg[PATH_MAX + 64];
        snprintf(msg, sizeof(msg), "mounted on %s, event loop starting", mountpoint);
        phase_log(msg);
    }

    // Never NULL: the pre-3.12 ABI converter dereferences it; values mirror libfuse defaults.
    struct fuse_loop_config loop_cfg;
    loop_cfg.clone_fd = 0;
    loop_cfg.max_idle_threads = (unsigned int)-1;
    int res = fuse_loop_mt(fh_fuse, &loop_cfg);

    {
        char msg[64];
        snprintf(msg, sizeof(msg), "event loop exited (res=%d), unmounting", res);
        phase_log(msg);
    }
    // A second unmount would only print libfuse's EINVAL noise.
    pthread_mutex_lock(&g_teardown_mutex);
    if (!g_unmounted) {
        fuse_unmount(fh_fuse);
        g_unmounted = 1;
    }
    g_session = NULL;
    g_fuse = NULL;
    pthread_mutex_unlock(&g_teardown_mutex);
    phase_log("unmounted, cleaning up");
    fuse_destroy(fh_fuse);
    close(cfg.remote_dirfd);
    phase_log("done");

    free(uid_opt);
    free(gid_opt);
    free(subtype_opt);
    fuse_opt_free_args(&fargs);

    return res;
}

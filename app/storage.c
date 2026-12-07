/*
 * Edge storage through AXIS OS's axstorage API. Each SD card or network share
 * is set up once it is writable, which gives the app its own folder on it. When
 * AXIS OS is about to unmount one (removal, unmount or format from the web
 * interface) it signals "exiting": the app must close its files there and
 * release it, or the unmount fails and the storage service hangs.
 */

#include "storage.h"

#include <axsdk/axstorage.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>
#include <string.h>
#include <sys/statvfs.h>
#include <syslog.h>

typedef struct {
    gchar *id;
    guint subscription;
    AXStorage *storage;
    gchar *path;
    gboolean setting_up;
} Disk;

#define RESCAN_S 30

static GList *disks;
static StorageChanged on_changed;
static gpointer on_changed_data;
static gchar *current_dir;
/* At startup the choice waits until every storage has finished its setup, so
 * history is opened once on the right one rather than moved onto it. */
static gboolean settled;
static guint rescan_timer;
static gboolean fallback_logged;

static Disk *find_disk(const gchar *id) {
    for (GList *l = disks; l; l = l->next) {
        Disk *disk = l->data;
        if (g_strcmp0(disk->id, id) == 0)
            return disk;
    }
    return NULL;
}

static guint64 disk_size(const Disk *disk) {
    struct statvfs st;
    if (!disk->path || statvfs(disk->path, &st) != 0)
        return 0;
    return (guint64)st.f_blocks * st.f_frsize;
}

/* The storage in use while it stays; otherwise the largest that is set up, as
 * before the app used axstorage. Switching to a larger one would overwrite the
 * history saved there with what is in memory. */
static const gchar *pick_dir(void) {
    const Disk *best = NULL;
    guint64 best_size = 0;
    for (GList *l = disks; l; l = l->next) {
        const Disk *disk = l->data;
        if (current_dir && g_strcmp0(disk->path, current_dir) == 0)
            return disk->path;
    }
    for (GList *l = disks; l; l = l->next) {
        const Disk *disk = l->data;
        guint64 size = disk_size(disk);
        if (disk->path && (!best || size > best_size)) {
            best = disk;
            best_size = size;
        }
    }
    return best ? best->path : NULL;
}

static gboolean any_pending(void) {
    for (GList *l = disks; l; l = l->next) {
        const Disk *disk = l->data;
        if (disk->setting_up)
            return TRUE;
    }
    return FALSE;
}

static void notify_if_changed(void) {
    if (!settled) {
        if (any_pending())
            return;
        settled = TRUE;
    }
    /* No listed storage: storage_dir() serves the fallback folder, which only
     * changes when a listed storage appears. */
    if (!disks)
        return;
    const gchar *dir = pick_dir();
    if (g_strcmp0(dir, current_dir) == 0)
        return;
    g_free(current_dir);
    current_dir = g_strdup(dir);
    if (on_changed)
        on_changed(on_changed_data);
}

static void on_released(gpointer user_data, GError *error) {
    gchar *id = user_data;
    if (error) {
        syslog(LOG_WARNING, "could not release %s: %s", id, error->message);
        g_error_free(error);
    } else {
        syslog(LOG_INFO, "released %s", id);
    }
    g_free(id);
}

static void release(Disk *disk) {
    if (!disk->storage)
        return;
    GError *error = NULL;
    if (!ax_storage_release_async(disk->storage, on_released, g_strdup(disk->id), &error)) {
        syslog(LOG_WARNING, "could not release %s: %s", disk->id, error ? error->message : "unknown error");
        g_clear_error(&error);
    }
    disk->storage = NULL;
}

static gboolean status(const gchar *id, AXStorageStatusEventId event) {
    GError *error = NULL;
    gboolean value = ax_storage_get_status((gchar *)id, event, &error);
    if (error) {
        g_error_free(error);
        return FALSE;
    }
    return value;
}

static void on_setup(AXStorage *storage, gpointer user_data, GError *error) {
    Disk *disk = find_disk(user_data);
    g_free(user_data);
    if (!disk)
        return;
    disk->setting_up = FALSE;
    if (!storage) {
        syslog(LOG_WARNING, "could not set up %s: %s", disk->id, error ? error->message : "unknown error");
        if (error)
            g_error_free(error);
        notify_if_changed();
        return;
    }

    GError *path_error = NULL;
    gchar *path = ax_storage_get_path(storage, &path_error);
    if (!path) {
        syslog(LOG_WARNING, "no folder on %s: %s", disk->id, path_error ? path_error->message : "unknown error");
        g_clear_error(&path_error);
        disk->storage = storage;
        release(disk);
        notify_if_changed();
        return;
    }
    if (status(disk->id, AX_STORAGE_EXITING_EVENT)) {
        disk->storage = storage;
        g_free(path);
        release(disk);
        notify_if_changed();
        return;
    }
    disk->storage = storage;
    disk->path = path;
    syslog(LOG_INFO, "%s ready, history folder %s", disk->id, path);
    notify_if_changed();
}

static void on_status(gchar *id, gpointer user_data, GError *error) {
    (void)user_data;
    if (error) {
        syslog(LOG_WARNING, "storage events for %s: %s", id, error->message);
        g_error_free(error);
        return;
    }
    Disk *disk = find_disk(id);
    if (!disk)
        return;

    gboolean exiting = status(id, AX_STORAGE_EXITING_EVENT);
    gboolean usable = status(id, AX_STORAGE_AVAILABLE_EVENT) && status(id, AX_STORAGE_WRITABLE_EVENT) &&
                      !status(id, AX_STORAGE_FULL_EVENT);

    if (disk->storage && (exiting || !status(id, AX_STORAGE_AVAILABLE_EVENT))) {
        syslog(LOG_INFO, "%s is going away, closing history there", id);
        /* Files must be closed before the release lets AXIS OS unmount. */
        gchar *gone = g_steal_pointer(&disk->path);
        notify_if_changed();
        g_free(gone);
        release(disk);
    } else if (!disk->storage && !disk->setting_up && usable && !exiting) {
        GError *setup_error = NULL;
        disk->setting_up = ax_storage_setup_async(id, on_setup, g_strdup(id), &setup_error);
        if (!disk->setting_up) {
            syslog(LOG_WARNING, "could not set up %s: %s", id, setup_error ? setup_error->message : "unknown error");
            g_clear_error(&setup_error);
        }
    }
}

/* Follows every storage AXIS OS lists, including ones that appear later
 * (a network share configured, a disk initialised) or a list that failed at
 * boot. */
static void follow_listed(void) {
    GError *error = NULL;
    GList *ids = ax_storage_list(&error);
    if (error) {
        syslog(LOG_WARNING, "cannot list storage: %s", error->message);
        g_clear_error(&error);
    }
    for (GList *l = ids; l; l = l->next) {
        if (find_disk(l->data)) {
            g_free(l->data);
            continue;
        }
        Disk *disk = g_new0(Disk, 1);
        disk->id = l->data;
        disks = g_list_append(disks, disk);
        disk->subscription = ax_storage_subscribe(disk->id, on_status, NULL, &error);
        if (!disk->subscription) {
            syslog(LOG_WARNING, "cannot follow %s: %s", disk->id, error ? error->message : "unknown error");
            g_clear_error(&error);
            continue;
        }
        on_status(disk->id, NULL, NULL);
    }
    g_list_free(ids);
}

static gboolean on_rescan(gpointer user_data) {
    (void)user_data;
    follow_listed();
    notify_if_changed();
    return G_SOURCE_CONTINUE;
}

void storage_start(StorageChanged changed, gpointer user_data) {
    on_changed = changed;
    on_changed_data = user_data;
    follow_listed();
    if (!disks)
        syslog(LOG_INFO, "AXIS OS lists no storage yet, looking for a disk directly meanwhile");
    rescan_timer = g_timeout_add_seconds(RESCAN_S, on_rescan, NULL);
    notify_if_changed();
}

gboolean storage_pending(void) {
    return !settled;
}

void storage_settle(void) {
    if (settled)
        return;
    settled = TRUE;
    syslog(LOG_WARNING, "storage setup still running, choosing without it");
    const gchar *dir = pick_dir();
    g_free(current_dir);
    current_dir = g_strdup(dir);
}

/* Old discovery, for a device whose AXIS OS lists no storage: the largest
 * writable filesystem under /var/spool/storage. AXIS OS cannot tell the app
 * before unmounting it, so it is only a fallback. */
typedef struct {
    char mountpoint[256];
    guint64 total;
    gboolean preferred;
} Candidate;

static gboolean fstype_is_volatile(const char *fstype) {
    return strcmp(fstype, "tmpfs") == 0 || strcmp(fstype, "ramfs") == 0 ||
           strcmp(fstype, "devtmpfs") == 0 || strcmp(fstype, "vcrfs") == 0;
}

/* Each area is mounted several times with the same subtree; prefer the
 * documented "areas/<AREA>/root" on ties rather than /proc/mounts order. */
static gboolean is_area_root(const char *mountpoint) {
    return g_str_has_prefix(mountpoint, "/var/spool/storage/areas/") &&
           g_str_has_suffix(mountpoint, "/root");
}

/* Picks the largest real filesystem that looks like edge storage. */
static gboolean find_storage(char *out, gsize out_len) {
    FILE *f = fopen("/proc/mounts", "re");
    if (!f)
        return FALSE;

    Candidate best = {{0}, 0, FALSE};
    char device[128], mountpoint[256], fstype[32], options[256];

    while (fscanf(f, "%127s %255s %31s %255s %*d %*d\n", device, mountpoint, fstype, options) == 4) {
        if (fstype_is_volatile(fstype))
            continue;
        if (g_str_has_prefix(options, "ro,") || strcmp(options, "ro") == 0)
            continue;
        if (g_str_has_prefix(mountpoint, "/var/volatile"))
            continue;
        if (!g_str_has_prefix(mountpoint, "/var/spool/storage/"))
            continue;

        struct statvfs st;
        if (statvfs(mountpoint, &st) != 0 || st.f_blocks == 0)
            continue;

        guint64 total = (guint64)st.f_blocks * st.f_frsize;
        gboolean preferred = is_area_root(mountpoint);
        gboolean better = total > best.total ||
                          (total == best.total && preferred && !best.preferred);
        if (better) {
            best.total = total;
            best.preferred = preferred;
            g_strlcpy(best.mountpoint, mountpoint, sizeof(best.mountpoint));
        }
    }
    fclose(f);

    if (best.total == 0)
        return FALSE;
    g_strlcpy(out, best.mountpoint, out_len);
    return TRUE;
}

/* AXIS OS gives an app a new user on each install and may hand an old one
 * to another app, so a folder left by an earlier install can be unusable:
 * move it aside rather than stay in memory. */
static gboolean ensure_own_directory(const char *directory) {
    struct stat st;
    if (stat(directory, &st) == 0 && st.st_uid != geteuid() &&
        access(directory, R_OK | W_OK | X_OK) != 0) {
        GDateTime *now = g_date_time_new_now_local();
        gchar *stamp = g_date_time_format(now, "%Y%m%d%H%M%S");
        gchar *target = g_strdup_printf("%s.stale-%s", directory, stamp);
        gboolean moved = rename(directory, target) == 0;
        if (moved)
            syslog(LOG_WARNING, "%s belonged to another user (left by an earlier install), moved to %s",
                   directory, target);
        else
            syslog(LOG_WARNING, "cannot move unusable %s aside: %s", directory, g_strerror(errno));
        g_free(target);
        g_free(stamp);
        g_date_time_unref(now);
        if (!moved)
            return FALSE;
    }
    if (g_mkdir_with_parents(directory, 0750) != 0) {
        syslog(LOG_WARNING, "cannot create %s: %s, history stays in memory", directory, g_strerror(errno));
        return FALSE;
    }
    return TRUE;
}

static gchar *fallback_dir(void) {
    char base[256];
    if (!find_storage(base, sizeof(base)))
        return NULL;
    gchar *dir = g_build_filename(base, "Metrics", NULL);
    if (!ensure_own_directory(dir)) {
        g_free(dir);
        return NULL;
    }
    if (!fallback_logged) {
        syslog(LOG_WARNING, "AXIS OS lists no storage; using %s directly", dir);
        fallback_logged = TRUE;
    }
    return dir;
}

const char *storage_dir(void) {
    if (!disks && settled) {
        g_free(current_dir);
        current_dir = fallback_dir();
    }
    return current_dir;
}

void storage_stop(void) {
    if (rescan_timer) {
        g_source_remove(rescan_timer);
        rescan_timer = 0;
    }
    for (GList *l = disks; l; l = l->next) {
        Disk *disk = l->data;
        release(disk);
        if (disk->subscription)
            ax_storage_unsubscribe(disk->subscription, NULL);
        g_free(disk->id);
        g_free(disk->path);
        g_free(disk);
    }
    g_list_free(disks);
    disks = NULL;
    settled = FALSE;
    g_clear_pointer(&current_dir, g_free);
}

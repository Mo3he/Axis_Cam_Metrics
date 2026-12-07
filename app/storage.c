/*
 * Edge storage through AXIS OS's axstorage API. Each SD card or network share
 * is set up once it is writable, which gives the app its own folder on it. When
 * AXIS OS is about to unmount one (removal, unmount or format from the web
 * interface) it signals "exiting": the app must close its files there and
 * release it, or the unmount fails and the storage service hangs.
 */

#include "storage.h"

#include <axsdk/axstorage.h>
#include <sys/statvfs.h>
#include <syslog.h>

typedef struct {
    gchar *id;
    guint subscription;
    AXStorage *storage;
    gchar *path;
    gboolean setting_up;
} Disk;

static GList *disks;
static StorageChanged on_changed;
static gpointer on_changed_data;
static gchar *current_dir;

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

/* The largest storage that is set up, as before the app used axstorage. */
static const gchar *pick_dir(void) {
    const Disk *best = NULL;
    guint64 best_size = 0;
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

static void notify_if_changed(void) {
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
        return;
    }

    GError *path_error = NULL;
    gchar *path = ax_storage_get_path(storage, &path_error);
    if (!path) {
        syslog(LOG_WARNING, "no folder on %s: %s", disk->id, path_error ? path_error->message : "unknown error");
        g_clear_error(&path_error);
        disk->storage = storage;
        release(disk);
        return;
    }
    if (status(disk->id, AX_STORAGE_EXITING_EVENT)) {
        disk->storage = storage;
        g_free(path);
        release(disk);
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

void storage_start(StorageChanged changed, gpointer user_data) {
    on_changed = changed;
    on_changed_data = user_data;

    GError *error = NULL;
    GList *ids = ax_storage_list(&error);
    if (error) {
        syslog(LOG_WARNING, "cannot list storage: %s", error->message);
        g_clear_error(&error);
    }
    for (GList *l = ids; l; l = l->next) {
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
    if (!disks)
        syslog(LOG_INFO, "no SD card or network share, history stays in memory");
}

gboolean storage_pending(void) {
    for (GList *l = disks; l; l = l->next) {
        const Disk *disk = l->data;
        if (disk->setting_up)
            return TRUE;
    }
    return FALSE;
}

const char *storage_dir(void) {
    return current_dir;
}

void storage_stop(void) {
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
    g_clear_pointer(&current_dir, g_free);
}

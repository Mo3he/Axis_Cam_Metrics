#ifndef STORAGE_H
#define STORAGE_H

#include <glib.h>

/* Called when the folder for history changes: a storage was set up, or the
 * one in use is about to go away. Close every file in the old folder before
 * returning, since AXIS OS unmounts it right after. */
typedef void (*StorageChanged)(gpointer user_data);

void storage_start(StorageChanged changed, gpointer user_data);
/* TRUE at startup until every listed storage has finished its setup. */
gboolean storage_pending(void);
/* Stop waiting for the setups still running (startup timeout). */
void storage_settle(void);
/* The app's folder on the storage in use (the largest set up at startup),
 * or NULL when there is none. When AXIS OS lists no storage at all, a folder
 * on the largest disk found directly. */
const char *storage_dir(void);
/* Releases every storage. Close the history files first. */
void storage_stop(void);

#endif /* STORAGE_H */

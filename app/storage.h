#ifndef STORAGE_H
#define STORAGE_H

#include <glib.h>

/* Called when the folder for history changes: a storage was set up, or the
 * one in use is about to go away. Close every file in the old folder before
 * returning, since AXIS OS unmounts it right after. */
typedef void (*StorageChanged)(gpointer user_data);

void storage_start(StorageChanged changed, gpointer user_data);
/* TRUE while AXIS OS is still setting up a storage. */
gboolean storage_pending(void);
/* The app's folder on the largest set-up storage, or NULL when there is none. */
const char *storage_dir(void);
/* Releases every storage. Close the history files first. */
void storage_stop(void);

#endif /* STORAGE_H */

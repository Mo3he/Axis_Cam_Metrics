#ifndef PERSIST_H
#define PERSIST_H

#include "metrics.h"
#include "store.h"

typedef struct Persist Persist;

/* Moves a tier's file from the folder used before axstorage, unless the new
 * folder has a newer one (an older version ran in between, for instance). */
void persist_adopt(const char *legacy_directory, const char *directory, const char *filename);
/* Opens one tier's history file in a given directory. Returns NULL on failure,
 * in which case history stays memory-only. */
Persist *persist_open_in(const MetricRegistry *registry, const StoreTier *tier, const char *directory,
                         const char *filename);
void persist_close(Persist *persist);

/* Restores saved samples, remapped by metric id so a changed metric set does not
 * invalidate the file. Returns the number restored. */
guint persist_load(Persist *persist, Store *store, guint tier_index);

/* Rewrites the file for the current metric set and replays the tier. Call once
 * after persist_load so later appends line up. */
void persist_sync(Persist *persist, Store *store, guint tier_index);

/* One record write, plus a header write every HEADER_FLUSH_EVERY appends. */
void persist_append(Persist *persist, const float *values, gint64 timestamp);

const char *persist_path(const Persist *persist);

#endif /* PERSIST_H */

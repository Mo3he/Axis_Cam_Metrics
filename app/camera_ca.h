#ifndef CAMERA_CA_H
#define CAMERA_CA_H

#include <glib.h>

/* CAs that a user added to the camera are only in the camera's own list
 * (VAPIX), not in the folder that OpenSSL and curl use in an app. This keeps
 * them in a folder of the app, in the form OpenSSL searches. */
#define CAMERA_CA_DIR "/usr/local/packages/Metrics/localdata/camera-cas"

/* Reads the camera's list again. If that fails, the last copy stays. */
void camera_ca_refresh(void);

/* Called on every sample. Reads the list every 5 minutes, or every minute
 * while a TLS connection does not work, for example until a CA is added. */
void camera_ca_tick(gboolean in_use, gboolean failing);

/* Where to look for a CA: the built-in folder first, so a CA from the camera
 * can't take the place of a built-in one with the same name. */
const char *camera_ca_path(void);

/* Writes the CAs in the camera's answer to dir and removes the others.
 * Returns how many are there now, or -1 if the answer is not a list. */
int camera_ca_store(const char *json, const char *dir);

#endif /* CAMERA_CA_H */

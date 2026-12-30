/* Only what app/alerts.c uses of the event library. The functions are in
 * tests/test_outputs.c. */
#ifndef STUB_AXEVENT_H
#define STUB_AXEVENT_H

#include <glib.h>

typedef struct AXEventHandler AXEventHandler;
typedef struct AXEventKeyValueSet AXEventKeyValueSet;
typedef struct AXEvent AXEvent;
typedef enum { AX_VALUE_TYPE_BOOL, AX_VALUE_TYPE_STRING } AXEventValueType;

AXEventHandler *ax_event_handler_new(void);
void ax_event_handler_free(AXEventHandler *handler);
gboolean ax_event_handler_declare(AXEventHandler *handler, AXEventKeyValueSet *set, gboolean stateless,
                                  guint *declaration, gpointer callback, gpointer user_data, GError **error);
gboolean ax_event_handler_undeclare(AXEventHandler *handler, guint declaration, GError **error);
gboolean ax_event_handler_send_event(AXEventHandler *handler, guint declaration, AXEvent *event, GError **error);
AXEvent *ax_event_new2(AXEventKeyValueSet *set, GDateTime *time);
void ax_event_free(AXEvent *event);
AXEventKeyValueSet *ax_event_key_value_set_new(void);
void ax_event_key_value_set_free(AXEventKeyValueSet *set);
gboolean ax_event_key_value_set_add_key_value(AXEventKeyValueSet *set, const char *key, const char *space,
                                              gconstpointer value, AXEventValueType type, GError **error);
gboolean ax_event_key_value_set_add_nice_names(AXEventKeyValueSet *set, const char *key, const char *space,
                                               const char *value, const char *name, GError **error);
gboolean ax_event_key_value_set_mark_as_data(AXEventKeyValueSet *set, const char *key, const char *space,
                                             GError **error);

#endif

PROG = Metrics
SRCS = main.c param_lines.c metrics.c collect.c store.c api.c persist.c storage.c mqtt.c vapix.c alerts.c selection.c influx.c procs.c larodinfo.c camera_ca.c
OBJS = $(SRCS:.c=.o)
PKGS = axparameter axevent axstorage glib-2.0 gio-2.0 libcurl

# The manifest is the one place the version is written, so the binary reads it
# from there rather than carrying a copy that can drift.
APP_VERSION := $(shell sed -n 's/.*"version"[[:space:]]*:[[:space:]]*"\([0-9][^"]*\)".*/\1/p' manifest.json | head -1)

CFLAGS += -Wall -Wextra -Werror -DAPP_VERSION=\"$(APP_VERSION)\" $(shell pkg-config --cflags $(PKGS))
# AXIS OS 11.11 ships GLib 2.66. Newer headers otherwise turn
# g_string_free(s, FALSE) into g_string_free_and_steal(), which it lacks, and
# the app stops at start with "undefined symbol".
CFLAGS += -DGLIB_VERSION_MIN_REQUIRED=GLIB_VERSION_2_66 -DGLIB_VERSION_MAX_ALLOWED=GLIB_VERSION_2_66
LDFLAGS += -Wl,-z,noexecstack
# paho is static because AXIS OS 13 does not ship it; OpenSSL is dynamic because
# both OS versions do, and the device has a real CA trust store.
LDLIBS += $(shell pkg-config --libs $(PKGS)) -lpaho-mqtt3as -lssl -lcrypto -lpthread -lm -ldl

all: $(PROG)

$(PROG): $(OBJS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS)

clean:
	rm -f $(PROG) $(OBJS)

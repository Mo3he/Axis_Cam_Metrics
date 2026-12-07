/*
 * Unit tests for store downsampling, window-to-tier selection and series
 * queries, which fail with plausible wrong numbers rather than crashes.
 * Build and run with tests/run.sh.
 */

#include "../app/metrics.h"
#include "../app/persist.h"
#include "../app/store.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

static int failures;

#define CHECK(condition, ...)                                                    \
    do {                                                                         \
        if (condition) {                                                         \
            printf("  ok   " __VA_ARGS__);                                       \
            printf("\n");                                                        \
        } else {                                                                 \
            printf("  FAIL " __VA_ARGS__);                                       \
            printf("   (%s:%d)\n", __FILE__, __LINE__);                          \
            failures++;                                                          \
        }                                                                        \
    } while (0)

static gboolean close_enough(double a, double b) {
    return fabs(a - b) < 0.001;
}

static void register_metrics(MetricRegistry *registry, const char **ids, guint count) {
    metrics_registry_init(registry);
    for (guint i = 0; i < count; i++)
        metrics_register(registry, ids[i], ids[i], "", "test");
}

/* The coarse tiers hold the mean of the fine samples in each bucket. */
static void test_downsampling(void) {
    printf("downsampling\n");

    const char *ids[] = {"a", "b"};
    MetricRegistry registry;
    register_metrics(&registry, ids, 2);

    Store *store = store_new(&registry, 1);
    gint64 base = 1000000;

    /* 15 samples of a=10 then 15 of a=20 spans one 15s bucket boundary. */
    for (int i = 0; i < 30; i++) {
        float values[2] = {i < 15 ? 10.0f : 20.0f, (float)i};
        store_push(store, values, base + i);
    }

    float row[2] = {0};
    gint64 timestamp = 0;
    CHECK(store_tier_count(store, 0) == 30, "fine tier kept every sample");
    CHECK(store_tier_count(store, 1) >= 1, "medium tier produced a bucket");

    gboolean sampled = store_tier_sample(store, 1, 0, row, &timestamp);
    CHECK(sampled, "medium tier bucket can be read");
    /* Closes at +15s: fifteen 10s plus the first 20 that triggered the flush. */
    CHECK(sampled && row[0] > 10.0 && row[0] <= 11.0, "bucket mean sits between the two levels (%.3f)", row[0]);

    Store *sparse = store_new(&registry, 1);
    for (int i = 0; i < 20; i++) {
        float values[2] = {i % 2 ? 100.0f : NAN, 0.0f};
        store_push(sparse, values, base + i);
    }
    sampled = store_tier_sample(sparse, 1, 0, row, &timestamp);
    CHECK(sampled && close_enough(row[0], 100.0), "NaN skipped rather than averaged as zero (%.3f)", row[0]);

    store_free(store);
    store_free(sparse);
    metrics_registry_clear(&registry);
}

static void test_window_selection(void) {
    printf("window to tier selection\n");

    const char *ids[] = {"a"};
    MetricRegistry registry;
    register_metrics(&registry, ids, 1);
    Store *store = store_new(&registry, 1);

    CHECK(store_tier_for_window(store, 300) == 0, "5m uses the fine tier");
    CHECK(store_tier_for_window(store, 1800) == 0, "30m uses the fine tier");
    CHECK(store_tier_for_window(store, 3600) == 1, "1h uses the medium tier");
    CHECK(store_tier_for_window(store, 21600) == 1, "6h uses the medium tier");
    CHECK(store_tier_for_window(store, 86400) == 2, "24h uses the coarse tier");
    CHECK(store_tier_for_window(store, 604800) == 2, "7d uses the coarse tier");
    CHECK(store_tier_for_window(store, 2592000) == 2, "30d uses the coarse tier");

    store_free(store);
    metrics_registry_clear(&registry);
}

static void test_series_query(void) {
    printf("series query\n");

    const char *ids[] = {"a", "b"};
    MetricRegistry registry;
    register_metrics(&registry, ids, 2);
    Store *store = store_new(&registry, 1);

    gint64 base = 2000000;
    for (int i = 0; i < 10; i++) {
        float values[2] = {(float)i, (float)(i * 2)};
        store_push(store, values, base + i);
    }

    gint64 timestamps[16];
    float values[16];
    guint n = store_series(store, 0, 1, base + 5, timestamps, values, 16);
    CHECK(n == 5, "since filter excludes older samples (%u)", n);
    CHECK(close_enough(values[0], 10.0), "first returned value matches its timestamp (%.1f)", values[0]);
    CHECK(timestamps[0] == base + 5, "timestamps line up with values");

    n = store_series(store, 0, 0, 0, timestamps, values, 3);
    CHECK(n == 3, "max_points is respected (%u)", n);
    CHECK(timestamps[n - 1] == base + 9, "capped series still ends at the newest sample");
    CHECK(close_enough(values[0], 1.5) && close_enough(values[2], 8.5),
          "capped series averages buckets (%.1f, %.1f)", values[0], values[2]);

    store_free(store);
    metrics_registry_clear(&registry);
}

/* Changing the sample interval at runtime must keep the fine tier honest about
 * its spacing, or a 30 minute chart reads from a 5 minute buffer. */
static void test_fine_interval_change(void) {
    printf("fine interval change\n");

    const char *ids[] = {"a"};
    MetricRegistry registry;
    register_metrics(&registry, ids, 1);
    Store *store = store_new(&registry, 10);

    gint64 base = 3000000;
    for (int i = 0; i < 400; i++) {
        float values[1] = {(float)i};
        store_push(store, values, base + i * 10);
    }
    guint before = store->tiers[0].capacity;
    CHECK(store_tier_count(store, 0) == before, "10s tier filled to capacity (%u)", before);

    store_set_fine_interval(store, 1);
    CHECK(store->tiers[0].interval_s == 1, "fine tier reports the new interval");
    CHECK(store->tiers[0].capacity > before, "capacity grew for the faster rate (%u)", store->tiers[0].capacity);
    CHECK(store_tier_count(store, 0) == before, "existing samples kept (%u)", store_tier_count(store, 0));
    CHECK(store_tier_for_window(store, 1800) == 0, "30m still served by the fine tier");

    float row[1];
    gint64 timestamp = 0;
    store_tier_sample(store, 0, store_tier_count(store, 0) - 1, row, &timestamp);
    CHECK(close_enough(row[0], 399.0), "newest sample survives the resize (%.1f)", row[0]);

    float next[1] = {1000.0f};
    store_push(store, next, base + 4000);
    store_tier_sample(store, 0, store_tier_count(store, 0) - 1, row, &timestamp);
    CHECK(close_enough(row[0], 1000.0) && timestamp == base + 4000, "appends continue after the resize");

    store_set_fine_interval(store, 10);
    CHECK(store_tier_count(store, 0) == store->tiers[0].capacity, "shrinking keeps only what fits (%u)",
          store_tier_count(store, 0));
    store_tier_sample(store, 0, store_tier_count(store, 0) - 1, row, &timestamp);
    CHECK(close_enough(row[0], 1000.0), "shrinking keeps the newest samples (%.1f)", row[0]);

    store_free(store);
    metrics_registry_clear(&registry);
}

/* A full ring whose header was last flushed before the newest appends (an
 * unclean stop) must still come back in time order: the slots after the
 * stale head hold the newest samples, not the oldest. */
static void test_restore_full_ring_with_stale_header(void) {
    printf("restore full ring with stale header\n");

    const char *ids[] = {"a"};
    MetricRegistry registry;
    register_metrics(&registry, ids, 1);
    Store *store = store_new(&registry, 1);
    const guint tier = 2;
    StoreTier *coarse = &store->tiers[tier];
    guint capacity = coarse->capacity;

    char directory[] = "/tmp/metrics-persist-XXXXXX";
    CHECK(mkdtemp(directory) != NULL, "temporary directory");
    char path[600];
    g_snprintf(path, sizeof(path), "%s/history.bin", directory);
    Persist *persist = persist_open_in(&registry, coarse, directory, "history.bin");
    CHECK(persist != NULL, "history file opened");
    persist_sync(persist, store, tier); /* writes the header and metric ids, as at startup */

    gint64 base = 4000000;
    guint total = capacity + 30;
    char header[4096];
    for (guint i = 0; i < total; i++) {
        float values[1] = {(float)i};
        persist_append(persist, values, base + (gint64)i * coarse->interval_s);
        if (i + 1 == capacity) {
            /* The header as flushed when the ring filled up. */
            int f = open(path, O_RDONLY);
            CHECK(pread(f, header, sizeof(header), 0) == (ssize_t)sizeof(header), "header read");
            close(f);
        }
    }
    persist_close(persist);
    /* An unclean stop: the file keeps that older header, 30 samples behind. */
    int f = open(path, O_WRONLY);
    CHECK(pwrite(f, header, sizeof(header), 0) == (ssize_t)sizeof(header), "stale header written back");
    close(f);

    Store *reloaded = store_new(&registry, 1);
    Persist *again = persist_open_in(&registry, &reloaded->tiers[tier], directory, "history.bin");
    guint restored = persist_load(again, reloaded, tier);
    CHECK(restored == capacity, "a full ring restored (%u of %u)", restored, capacity);

    gboolean ordered = TRUE;
    gint64 previous = 0, timestamp = 0;
    float row[1];
    for (guint i = 0; store_tier_sample(reloaded, tier, i, row, &timestamp); i++) {
        if (timestamp <= previous)
            ordered = FALSE;
        previous = timestamp;
    }
    CHECK(ordered, "restored samples are in time order");
    CHECK(previous == base + (gint64)(total - 1) * coarse->interval_s, "the newest sample is the last appended");

    gint64 since = previous - 12 * 3600;
    gint64 *timestamps = g_new(gint64, capacity);
    float *values = g_new(float, capacity);
    guint n = store_series(reloaded, tier, 0, since, timestamps, values, capacity);
    CHECK(n > 0 && timestamps[0] >= since, "a 12 h query starts inside the window (%u points)", n);

    g_free(timestamps);
    g_free(values);
    persist_close(again);
    unlink(path);
    rmdir(directory);
    store_free(reloaded);
    store_free(store);
    metrics_registry_clear(&registry);
}

/* When the metric set shrinks, the file is laid out again with smaller
 * records; bytes left from the old layout must not come back as samples,
 * including in files written before the records were cleared. */
static void test_restore_after_metric_set_shrinks(void) {
    printf("restore after the metric set shrinks\n");

    const char *wide_ids[] = {"a", "b", "c"};
    const char *narrow_ids[] = {"a"};
    MetricRegistry wide, narrow;
    register_metrics(&wide, wide_ids, 3);
    register_metrics(&narrow, narrow_ids, 1);
    const guint tier = 2;
    const guint written = 100;

    char directory[] = "/tmp/metrics-persist-XXXXXX";
    CHECK(mkdtemp(directory) != NULL, "temporary directory");
    char path[600];
    g_snprintf(path, sizeof(path), "%s/history.bin", directory);

    Store *store = store_new(&wide, 1);
    StoreTier *coarse = &store->tiers[tier];
    gint64 base = 4000000;
    Persist *persist = persist_open_in(&wide, coarse, directory, "history.bin");
    persist_sync(persist, store, tier);
    for (guint i = 0; i < written; i++) {
        float values[3] = {1.0f, 1.0f, 1.0f};
        persist_append(persist, values, base + (gint64)i * coarse->interval_s);
    }
    persist_close(persist);
    store_free(store);

    /* Restart with one metric: the 100 samples move to the smaller layout. */
    store = store_new(&narrow, 1);
    persist = persist_open_in(&narrow, &store->tiers[tier], directory, "history.bin");
    CHECK(persist_load(persist, store, tier) == written, "samples restored into the smaller set");
    persist_sync(persist, store, tier);
    persist_close(persist);
    store_free(store);

    off_t records = 4096 + METRIC_ID_MAX;
    off_t record = sizeof(gint64) + sizeof(float);
    unsigned char after[64];
    int f = open(path, O_RDWR);
    CHECK(pread(f, after, sizeof(after), records + written * record) == (ssize_t)sizeof(after),
          "slots after the samples read");
    gboolean zero = TRUE;
    for (gsize i = 0; i < sizeof(after); i++)
        if (after[i])
            zero = FALSE;
    CHECK(zero, "the old layout's bytes are cleared");

    /* A file from before that clearing: old-layout bytes (here 1.0f pairs,
     * read as a timestamp far in the future) follow the samples, and the
     * header, flushed at 60, is behind them after an unclean stop. */
    float stale[64];
    for (gsize i = 0; i < G_N_ELEMENTS(stale); i++)
        stale[i] = 1.0f;
    CHECK(pwrite(f, stale, sizeof(stale), records + written * record) == (ssize_t)sizeof(stale),
          "old-layout bytes written");
    guint32 count = 60;
    CHECK(pwrite(f, &count, sizeof(count), 8 + 5 * sizeof(guint32)) == (ssize_t)sizeof(count),
          "header count set back");
    close(f);

    store = store_new(&narrow, 1);
    persist = persist_open_in(&narrow, &store->tiers[tier], directory, "history.bin");
    guint restored = persist_load(persist, store, tier);
    CHECK(restored == written, "only the samples restored (%u of %u)", restored, written);
    gint64 newest = 0, timestamp = 0;
    float row[1];
    for (guint i = 0; store_tier_sample(store, tier, i, row, &timestamp); i++)
        newest = timestamp;
    CHECK(newest == base + (gint64)(written - 1) * store->tiers[tier].interval_s,
          "the newest sample is the last written");
    persist_close(persist);
    store_free(store);

    unlink(path);
    rmdir(directory);
    metrics_registry_clear(&wide);
    metrics_registry_clear(&narrow);
}

/* After the clock is set back the ring is out of time order. Only "nothing
 * older than since" is guaranteed: samples recorded before the step are newer
 * than the clock and still come first. */
static void test_series_query_excludes_older_samples_out_of_order(void) {
    printf("series query leaves out older samples that are out of order\n");

    const char *ids[] = {"a"};
    MetricRegistry registry;
    register_metrics(&registry, ids, 1);
    Store *store = store_new(&registry, 1);

    /* Five samples at the right time, then the clock is set back a day. */
    gint64 right = 5000000, earlier = right - 86400;
    for (int i = 0; i < 5; i++) {
        float values[1] = {1.0f};
        store_push(store, values, right + i);
    }
    for (int i = 0; i < 5; i++) {
        float values[1] = {2.0f};
        store_push(store, values, earlier + i);
    }
    gint64 timestamps[16];
    float values[16];
    guint n = store_series(store, 0, 0, right, timestamps, values, 16);
    gboolean inside = TRUE;
    for (guint i = 0; i < n; i++)
        if (timestamps[i] < right)
            inside = FALSE;
    CHECK(n == 5 && inside, "only the samples inside the window (%u)", n);

    store_free(store);
    metrics_registry_clear(&registry);
}

static void set_mtime(const char *path, time_t when) {
    struct utimbuf times = {when, when};
    utime(path, &times);
}

/* History from before axstorage is moved into the app's folder, unless the
 * folder already has a newer file. */
static void test_adopt_moves_legacy_history_once(void) {
    printf("adopt moves history from the old folder unless the new one is newer\n");

    char root[] = "/tmp/metrics-adopt-XXXXXX";
    CHECK(mkdtemp(root) != NULL, "temporary directory");
    gchar *legacy = g_build_filename(root, "root", "Metrics", NULL);
    gchar *app = g_build_filename(root, "Metrics", NULL);
    g_mkdir_with_parents(legacy, 0700);
    g_mkdir_with_parents(app, 0700);

    gchar *old_coarse = g_build_filename(legacy, "history.bin", NULL);
    gchar *old_fine = g_build_filename(legacy, "history-fine.bin", NULL);
    gchar *new_coarse = g_build_filename(app, "history.bin", NULL);
    gchar *new_fine = g_build_filename(app, "history-fine.bin", NULL);
    g_file_set_contents(old_coarse, "old", -1, NULL);
    g_file_set_contents(old_fine, "old", -1, NULL);
    g_file_set_contents(new_fine, "new", -1, NULL);
    gchar *old_medium = g_build_filename(legacy, "history-medium.bin", NULL);
    gchar *new_medium = g_build_filename(app, "history-medium.bin", NULL);
    g_file_set_contents(old_medium, "newer", -1, NULL);
    g_file_set_contents(new_medium, "older", -1, NULL);
    time_t now = time(NULL);
    set_mtime(old_fine, now - 100);
    set_mtime(new_medium, now - 100);

    persist_adopt(legacy, app, "history.bin");
    persist_adopt(legacy, app, "history-fine.bin");
    persist_adopt(legacy, app, "history-medium.bin");

    gchar *data = NULL;
    CHECK(g_file_get_contents(new_coarse, &data, NULL, NULL) && strcmp(data, "old") == 0,
          "the old file moved over");
    CHECK(!g_file_test(old_coarse, G_FILE_TEST_EXISTS), "and left the old folder");
    g_free(data);
    CHECK(g_file_get_contents(new_fine, &data, NULL, NULL) && strcmp(data, "new") == 0,
          "a newer file in the new folder is kept");
    g_free(data);
    CHECK(g_file_get_contents(new_medium, &data, NULL, NULL) && strcmp(data, "newer") == 0,
          "an older file in the new folder is replaced");
    g_free(data);

    unlink(new_coarse);
    unlink(new_fine);
    unlink(old_fine);
    unlink(new_medium);
    unlink(old_medium);
    rmdir(legacy);
    rmdir(app);
    gchar *legacy_parent = g_path_get_dirname(legacy);
    rmdir(legacy_parent);
    rmdir(root);
    g_free(legacy_parent);
    g_free(old_coarse);
    g_free(old_fine);
    g_free(new_coarse);
    g_free(new_fine);
    g_free(old_medium);
    g_free(new_medium);
    g_free(legacy);
    g_free(app);
}

int main(void) {
    test_downsampling();
    test_window_selection();
    test_series_query();
    test_fine_interval_change();
    test_restore_full_ring_with_stale_header();
    test_restore_after_metric_set_shrinks();
    test_series_query_excludes_older_samples_out_of_order();
    test_adopt_moves_legacy_history_once();

    printf("\n%s\n", failures ? "FAILED" : "all tests passed");
    return failures ? 1 : 0;
}

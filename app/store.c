/*
 * Three fixed-size ring buffers: fine (live view), medium (12 h) and coarse
 * (30 days). Coarser tiers average the samples that land in each bucket.
 */

#include "store.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>

/* 30 minutes, 12 hours and 30 days. Charts cap at ~2000 points, so nothing reads
 * more than ~8 h of 15 s samples and a longer medium tier would be wasted RAM. */
static const guint TIER_INTERVAL[STORE_TIERS] = {1, 15, 300};
static const guint TIER_CAPACITY[STORE_TIERS] = {1800, 2880, 8640};
static const guint TIER_MIN_CAPACITY[STORE_TIERS] = {300, 720, 576};

/* Cap the history at a small share of RAM so a 256 MB camera stays healthy. */
#define MEMORY_BUDGET_FRACTION 0.015

static guint64 total_memory_bytes(void) {
    FILE *f = fopen("/proc/meminfo", "re");
    if (!f)
        return 0;
    char line[128];
    guint64 kb = 0;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "MemTotal: %" G_GUINT64_FORMAT " kB", &kb) == 1)
            break;
    }
    fclose(f);
    return kb * 1024;
}

/* A slower sample rate buys a longer fine window rather than more memory. */
static guint fine_capacity(guint interval_s, double memory_scale) {
    guint capacity = MAX(TIER_MIN_CAPACITY[0], TIER_CAPACITY[0] / MAX(1, interval_s));
    return MAX(TIER_MIN_CAPACITY[0], (guint)((double)capacity * memory_scale));
}

static gsize tier_bytes(const StoreTier *tier, guint n_metrics) {
    return (gsize)tier->capacity * (n_metrics * sizeof(float) + sizeof(gint64));
}

Store *store_new(const MetricRegistry *registry, guint base_interval_s) {
    guint n_metrics = registry->count;
    Store *store = g_new0(Store, 1);
    store->registry = registry;
    store->n_metrics = n_metrics;
    g_mutex_init(&store->lock);
    store->latest = g_new0(float, n_metrics);
    store->scratch = g_new0(float, n_metrics);
    store->memory_scale = 1.0;

    guint capacity[STORE_TIERS];
    for (guint i = 0; i < STORE_TIERS; i++)
        capacity[i] = TIER_CAPACITY[i];

    guint fine_interval = MAX(1, base_interval_s);
    capacity[0] = fine_capacity(fine_interval, 1.0);

    guint64 memory = total_memory_bytes();
    if (memory > 0) {
        gsize budget = (gsize)((double)memory * MEMORY_BUDGET_FRACTION);
        gsize per_sample = n_metrics * sizeof(float) + sizeof(gint64);
        gsize wanted = 0;
        for (guint i = 0; i < STORE_TIERS; i++)
            wanted += (gsize)capacity[i] * per_sample;

        if (wanted > budget) {
            double scale = (double)budget / (double)wanted;
            store->memory_scale = scale;
            for (guint i = 0; i < STORE_TIERS; i++)
                capacity[i] = MAX(TIER_MIN_CAPACITY[i], (guint)((double)capacity[i] * scale));
            syslog(LOG_WARNING,
                   "history scaled to fit %.1f MB of %.0f MB RAM: %u/%u/%u samples",
                   (double)budget / 1048576.0, (double)memory / 1048576.0,
                   capacity[0], capacity[1], capacity[2]);
        }
    }

    for (guint i = 0; i < STORE_TIERS; i++) {
        StoreTier *tier = &store->tiers[i];
        tier->interval_s = (i == 0) ? fine_interval : TIER_INTERVAL[i];
        tier->capacity = capacity[i];
        tier->timestamps = g_new0(gint64, tier->capacity);
        tier->data = g_new0(float, (gsize)tier->capacity * n_metrics);
        if (i > 0) {
            tier->acc = g_new0(double, n_metrics);
            tier->acc_n = g_new0(guint, n_metrics);
        }
    }

    syslog(LOG_INFO, "history: %u metrics, %us/%us/%us tiers, %.1f MB",
           n_metrics, store->tiers[0].interval_s, store->tiers[1].interval_s,
           store->tiers[2].interval_s, (double)store_bytes(store) / 1048576.0);

    return store;
}

void store_free(Store *store) {
    if (!store)
        return;
    for (guint i = 0; i < STORE_TIERS; i++) {
        g_free(store->tiers[i].timestamps);
        g_free(store->tiers[i].data);
        g_free(store->tiers[i].acc);
        g_free(store->tiers[i].acc_n);
    }
    g_free(store->latest);
    g_free(store->scratch);
    g_mutex_clear(&store->lock);
    g_free(store);
}

gsize store_bytes(const Store *store) {
    gsize total = 0;
    for (guint i = 0; i < STORE_TIERS; i++)
        total += tier_bytes(&store->tiers[i], store->n_metrics);
    return total;
}

guint store_tier_span_s(const Store *store, guint tier_index) {
    const StoreTier *tier = &store->tiers[tier_index];
    return tier->interval_s * tier->capacity;
}

const MetricRegistry *store_registry(const Store *store) {
    return store->registry;
}

static void tier_append(StoreTier *tier, guint n_metrics, const float *values, gint64 timestamp) {
    tier->timestamps[tier->head] = timestamp;
    memcpy(&tier->data[(gsize)tier->head * n_metrics], values, n_metrics * sizeof(float));
    tier->head = (tier->head + 1) % tier->capacity;
    if (tier->count < tier->capacity)
        tier->count++;
}

void store_set_tier_callback(Store *store, guint tier_index, StoreTierCallback callback, gpointer user_data) {
    if (tier_index >= STORE_TIERS)
        return;
    g_mutex_lock(&store->lock);
    store->tiers[tier_index].callback = callback;
    store->tiers[tier_index].callback_data = user_data;
    g_mutex_unlock(&store->lock);
}

void store_push(Store *store, const float *values, gint64 timestamp) {
    StoreTierCallback pending[STORE_TIERS] = {NULL};
    gpointer pending_data[STORE_TIERS] = {NULL};
    float *pending_values[STORE_TIERS] = {NULL};

    g_mutex_lock(&store->lock);

    memcpy(store->latest, values, store->n_metrics * sizeof(float));
    store->latest_ts = timestamp;
    store->has_latest = TRUE;

    tier_append(&store->tiers[0], store->n_metrics, values, timestamp);
    if (store->tiers[0].callback) {
        pending[0] = store->tiers[0].callback;
        pending_data[0] = store->tiers[0].callback_data;
        pending_values[0] = store_memdup(values, store->n_metrics * sizeof(float));
    }

    for (guint i = 1; i < STORE_TIERS; i++) {
        StoreTier *tier = &store->tiers[i];
        if (tier->acc_start == 0)
            tier->acc_start = timestamp;

        for (guint m = 0; m < store->n_metrics; m++) {
            if (!isnan(values[m])) {
                tier->acc[m] += values[m];
                tier->acc_n[m]++;
            }
        }

        if (timestamp - tier->acc_start >= tier->interval_s) {
            for (guint m = 0; m < store->n_metrics; m++)
                store->scratch[m] = tier->acc_n[m] ? (float)(tier->acc[m] / tier->acc_n[m]) : NAN;
            tier_append(tier, store->n_metrics, store->scratch, timestamp);
            if (tier->callback) {
                pending[i] = tier->callback;
                pending_data[i] = tier->callback_data;
                pending_values[i] = store_memdup(store->scratch, store->n_metrics * sizeof(float));
            }
            memset(tier->acc, 0, store->n_metrics * sizeof(double));
            memset(tier->acc_n, 0, store->n_metrics * sizeof(guint));
            tier->acc_start = timestamp;
        }
    }

    g_mutex_unlock(&store->lock);

    for (guint i = 0; i < STORE_TIERS; i++) {
        if (pending[i]) {
            pending[i](pending_values[i], timestamp, pending_data[i]);
            g_free(pending_values[i]);
        }
    }
}

void store_set_fine_interval(Store *store, guint interval_s) {
    interval_s = MAX(1, interval_s);
    g_mutex_lock(&store->lock);

    StoreTier *tier = &store->tiers[0];
    if (tier->interval_s != interval_s) {
        guint capacity = fine_capacity(interval_s, store->memory_scale);
        gint64 *timestamps = g_new0(gint64, capacity);
        float *data = g_new0(float, (gsize)capacity * store->n_metrics);

        guint keep = MIN(tier->count, capacity);
        guint start = (tier->head + tier->capacity - keep) % tier->capacity;
        for (guint i = 0; i < keep; i++) {
            guint slot = (start + i) % tier->capacity;
            timestamps[i] = tier->timestamps[slot];
            memcpy(&data[(gsize)i * store->n_metrics], &tier->data[(gsize)slot * store->n_metrics],
                   store->n_metrics * sizeof(float));
        }

        g_free(tier->timestamps);
        g_free(tier->data);
        tier->timestamps = timestamps;
        tier->data = data;
        tier->interval_s = interval_s;
        tier->capacity = capacity;
        tier->count = keep;
        tier->head = keep % capacity;
    }

    g_mutex_unlock(&store->lock);
}

gboolean store_latest(Store *store, float *out, gint64 *timestamp) {
    g_mutex_lock(&store->lock);
    gboolean ok = store->has_latest;
    if (ok) {
        memcpy(out, store->latest, store->n_metrics * sizeof(float));
        if (timestamp)
            *timestamp = store->latest_ts;
    }
    g_mutex_unlock(&store->lock);
    return ok;
}

void store_restore(Store *store, guint tier_index, const float *values, gint64 timestamp) {
    if (tier_index >= STORE_TIERS)
        return;
    g_mutex_lock(&store->lock);
    tier_append(&store->tiers[tier_index], store->n_metrics, values, timestamp);
    g_mutex_unlock(&store->lock);
}

guint store_tier_count(Store *store, guint tier_index) {
    if (tier_index >= STORE_TIERS)
        return 0;
    g_mutex_lock(&store->lock);
    guint count = store->tiers[tier_index].count;
    g_mutex_unlock(&store->lock);
    return count;
}

gboolean store_tier_sample(Store *store, guint tier_index, guint index, float *out, gint64 *timestamp) {
    if (tier_index >= STORE_TIERS)
        return FALSE;

    g_mutex_lock(&store->lock);
    StoreTier *tier = &store->tiers[tier_index];
    gboolean ok = index < tier->count;
    if (ok) {
        guint start = (tier->head + tier->capacity - tier->count) % tier->capacity;
        guint slot = (start + index) % tier->capacity;
        memcpy(out, &tier->data[(gsize)slot * store->n_metrics], store->n_metrics * sizeof(float));
        if (timestamp)
            *timestamp = tier->timestamps[slot];
    }
    g_mutex_unlock(&store->lock);
    return ok;
}

guint store_tier_for_window(const Store *store, guint window_s) {
    for (guint i = 0; i < STORE_TIERS; i++) {
        /* Roughly one point per pixel on a wide chart is plenty. */
        if (window_s / store->tiers[i].interval_s <= 2000)
            return i;
    }
    return STORE_TIERS - 1;
}

guint store_series(Store *store,
                   guint tier_index,
                   guint metric_index,
                   gint64 since,
                   gint64 *timestamps,
                   float *values,
                   guint max_points) {
    if (tier_index >= STORE_TIERS || metric_index >= store->n_metrics)
        return 0;

    if (max_points == 0)
        return 0;

    g_mutex_lock(&store->lock);
    StoreTier *tier = &store->tiers[tier_index];
    guint written = 0;
    guint start = (tier->head + tier->capacity - tier->count) % tier->capacity;

    /* Selected by time, not by skipping a prefix: the ring is not always in
     * time order (the clock can be set back), and samples older than the
     * window must never be included. Samples newer than the clock still are. */
    guint matched = 0;
    for (guint i = 0; i < tier->count; i++)
        if (tier->timestamps[(start + i) % tier->capacity] >= since)
            matched++;

    /* Too many samples for the cap: average fixed-size buckets so the result
     * still spans the whole window up to the newest sample. The bucketing
     * depends only on the sample count, so every metric gets the same clock. */
    guint stride = (matched + max_points - 1) / max_points;
    if (stride < 1)
        stride = 1;

    double sum = 0.0;
    guint n = 0, in_bucket = 0;
    gint64 ts = 0;
    for (guint i = 0; i < tier->count && written < max_points; i++) {
        guint slot = (start + i) % tier->capacity;
        if (tier->timestamps[slot] < since)
            continue;
        float v = tier->data[(gsize)slot * store->n_metrics + metric_index];
        if (!isnan(v)) {
            sum += v;
            n++;
        }
        ts = tier->timestamps[slot];
        if (++in_bucket == stride) {
            timestamps[written] = ts;
            values[written] = n ? (float)(sum / n) : NAN;
            written++;
            sum = 0.0;
            n = in_bucket = 0;
        }
    }
    if (in_bucket && written < max_points) {
        timestamps[written] = ts;
        values[written] = n ? (float)(sum / n) : NAN;
        written++;
    }
    g_mutex_unlock(&store->lock);
    return written;
}

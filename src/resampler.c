#include "soundio_private.h"
#include "util.h"
#include "os.h"

#include <stdlib.h>
#include <string.h>
#include <stdint.h>

struct SoundIoDriftBaseline {
    bool has_baseline;
    int64_t source_start;
    int64_t target_start;
    double time_start;
};

struct SoundIoResamplePriv {
    struct SoundIoDriftBaseline *drift;
};

static int64_t soundio_gcd_i64(int64_t a, int64_t b) {
    if (a < 0)
        a = -a;
    if (b < 0)
        b = -b;
    while (b != 0) {
        int64_t remainder = a % b;
        a = b;
        b = remainder;
    }
    return a;
}

static bool soundio_lcm_i64_checked(int64_t a, int64_t b, int64_t *out_lcm) {
    int64_t gcd = soundio_gcd_i64(a, b);
    if (gcd == 0)
        return false;
    if (a / gcd > INT64_MAX / b)
        return false;
    *out_lcm = (a / gcd) * b;
    return true;
}

static bool soundio_device_supports_rate(const struct SoundIoDevice *device,
        int sample_rate)
{
    for (int i = 0; i < device->sample_rate_count; i += 1) {
        const struct SoundIoSampleRateRange *range = &device->sample_rates[i];
        if (sample_rate >= range->min && sample_rate <= range->max)
            return true;
    }
    return false;
}

static int soundio_negotiation_device_error(const struct SoundIoDevice *device) {
    if (!device)
        return SoundIoErrorInvalid;
    if (device->probe_error != SoundIoErrorNone)
        return device->probe_error;
    if (device->sample_rate_count <= 0 || !device->sample_rates)
        return SoundIoErrorIncompatibleDevice;
    return SoundIoErrorNone;
}

static bool soundio_device_ranges_valid(const struct SoundIoDevice *device) {
    for (int i = 0; i < device->sample_rate_count; i += 1) {
        const struct SoundIoSampleRateRange *range = &device->sample_rates[i];
        if (range->min <= 0 || range->min > range->max)
            return false;
    }
    return true;
}

static bool soundio_all_devices_support_rate(
        struct SoundIoDevice *const *devices, int device_count,
        int sample_rate)
{
    for (int i = 0; i < device_count; i += 1) {
        if (!soundio_device_supports_rate(devices[i], sample_rate))
            return false;
    }
    return true;
}

static int soundio_abs_diff_int(int a, int b) {
    int diff = a - b;
    return diff >= 0 ? diff : -diff;
}

static void soundio_consider_common_rate(
        struct SoundIoDevice *const *devices, int device_count,
        int preferred_rate, int candidate_rate,
        int *best_rate, int *best_delta)
{
    if (candidate_rate < SOUNDIO_MIN_SAMPLE_RATE ||
        candidate_rate > SOUNDIO_MAX_SAMPLE_RATE)
    {
        return;
    }
    if (!soundio_all_devices_support_rate(devices, device_count, candidate_rate))
        return;

    int delta = soundio_abs_diff_int(candidate_rate, preferred_rate);
    bool closer = *best_rate < 0 || delta < *best_delta;
    bool tie_prefer_above = delta == *best_delta &&
        candidate_rate >= preferred_rate && *best_rate < preferred_rate;
    if (closer || tie_prefer_above) {
        *best_rate = candidate_rate;
        *best_delta = delta;
    }
}

static int soundio_find_common_rate(
        struct SoundIoDevice *const *devices, int device_count,
        int preferred_rate)
{
    int best_rate = -1;
    int best_delta = -1;

    soundio_consider_common_rate(devices, device_count, preferred_rate,
            preferred_rate, &best_rate, &best_delta);

    for (int device_index = 0; device_index < device_count; device_index += 1) {
        struct SoundIoDevice *device = devices[device_index];
        soundio_consider_common_rate(devices, device_count, preferred_rate,
                device->sample_rate_current, &best_rate, &best_delta);
        for (int range_index = 0; range_index < device->sample_rate_count;
                range_index += 1)
        {
            const struct SoundIoSampleRateRange *range =
                &device->sample_rates[range_index];
            soundio_consider_common_rate(devices, device_count, preferred_rate,
                    range->min, &best_rate, &best_delta);
            soundio_consider_common_rate(devices, device_count, preferred_rate,
                    range->max, &best_rate, &best_delta);
        }
    }
    return best_rate;
}

static int soundio_native_rate_for_device(
        struct SoundIoDevice *device, int fallback_rate)
{
    if (device->sample_rate_current > 0 &&
        soundio_device_supports_rate(device, device->sample_rate_current))
    {
        return device->sample_rate_current;
    }
    return soundio_device_nearest_sample_rate(device, fallback_rate);
}

static int soundio_select_target_sample_rate(
        struct SoundIoDevice *const *devices, int device_count,
        int preferred_sample_rate)
{
    int anchor_rate = preferred_sample_rate > 0 ? preferred_sample_rate : 48000;
    int common_rate = soundio_find_common_rate(
            devices, device_count, anchor_rate);
    if (common_rate > 0)
        return common_rate;

    if (preferred_sample_rate > 0)
        return preferred_sample_rate;

    int64_t lcm = 1;
    for (int i = 0; i < device_count; i += 1) {
        int native_rate = soundio_native_rate_for_device(devices[i], 48000);
        if (native_rate <= 0)
            return 48000;
        int64_t next_lcm;
        if (!soundio_lcm_i64_checked(lcm, native_rate, &next_lcm) ||
            next_lcm > SOUNDIO_MAX_SAMPLE_RATE)
        {
            return 48000;
        }
        lcm = next_lcm;
    }

    if (lcm >= SOUNDIO_MIN_SAMPLE_RATE)
        return (int)lcm;
    return 48000;
}

static struct SoundIoResampleTable *soundio_resample_table_alloc(
        int target_sample_rate, int entry_count,
        double max_latency_seconds)
{
    struct SoundIoResampleTable *table =
        ALLOCATE(struct SoundIoResampleTable, 1);
    if (!table)
        return NULL;

    table->entries = ALLOCATE(struct SoundIoResampleTableEntry, entry_count);
    table->priv = ALLOCATE(struct SoundIoResamplePriv, 1);
    if (!table->entries || !table->priv)
        goto alloc_failed;

    struct SoundIoResamplePriv *priv =
        (struct SoundIoResamplePriv *)table->priv;
    priv->drift = ALLOCATE(struct SoundIoDriftBaseline, entry_count);
    if (!priv->drift)
        goto alloc_failed;

    table->target_sample_rate = target_sample_rate;
    table->entry_count = entry_count;
    table->max_latency_seconds = max_latency_seconds;
    return table;

alloc_failed:
    if (table->priv) {
        free(((struct SoundIoResamplePriv *)table->priv)->drift);
        free(table->priv);
    }
    free(table->entries);
    free(table);
    return NULL;
}

void soundio_resample_table_destroy(struct SoundIoResampleTable *table) {
    if (!table)
        return;

    for (int i = 0; i < table->entry_count; i += 1)
        free(table->entries[i].device_id);
    free(table->entries);

    if (table->priv) {
        struct SoundIoResamplePriv *priv =
            (struct SoundIoResamplePriv *)table->priv;
        free(priv->drift);
        free(priv);
    }
    free(table);
}

const struct SoundIoResampleTableEntry *soundio_resample_table_entry(
        const struct SoundIoResampleTable *table, int index)
{
    if (!table || index < 0 || index >= table->entry_count)
        return NULL;
    return &table->entries[index];
}

static int soundio_configure_resample_points(
        struct SoundIoResampleTable *table, const int *source_rates)
{
    int64_t alignment_gcd = table->target_sample_rate;
    for (int i = 0; i < table->entry_count; i += 1)
        alignment_gcd = soundio_gcd_i64(alignment_gcd, source_rates[i]);

    bool exact = alignment_gcd > 0;
    int64_t multiplier = 1;

    if (exact && table->max_latency_seconds > 0.0) {
        double base_periods_in_budget =
            table->max_latency_seconds * (double)alignment_gcd;
        if (base_periods_in_budget >= 1.0) {
            if (base_periods_in_budget >= 1000000000.0) {
                multiplier = 1000000000;
            } else {
                multiplier = (int64_t)base_periods_in_budget;
                if (multiplier < 1)
                    multiplier = 1;
            }
        } else {
            exact = false;
        }
    }

    if (exact) {
        double point_seconds =
            (double)multiplier / (double)alignment_gcd;
        int64_t output_frames_per_point =
            multiplier * (int64_t)table->target_sample_rate / alignment_gcd;

        for (int i = 0; i < table->entry_count; i += 1) {
            struct SoundIoResampleTableEntry *entry = &table->entries[i];
            int64_t input_frames =
                multiplier * (int64_t)source_rates[i] / alignment_gcd;
            if (input_frames <= 0)
                input_frames = 1;
            if (output_frames_per_point <= 0)
                output_frames_per_point = 1;

            entry->input_frames_per_point = input_frames;
            entry->output_frames_per_point = output_frames_per_point;
            entry->resample_point_seconds = point_seconds;
            entry->resample_point_exact = true;
        }
        table->alignment_seconds = point_seconds;
        table->alignment_exact = true;
        return SoundIoErrorNone;
    }

    double latency_output_frames =
        table->max_latency_seconds * (double)table->target_sample_rate;
    int64_t output_frames;
    if (latency_output_frames >= (double)INT32_MAX)
        output_frames = INT32_MAX;
    else if (latency_output_frames > 0.0)
        output_frames = (int64_t)latency_output_frames;
    else
        output_frames = 1;

    for (int i = 0; i < table->entry_count; i += 1) {
        struct SoundIoResampleTableEntry *entry = &table->entries[i];
        int64_t input_frames =
            output_frames * (int64_t)source_rates[i] /
            (int64_t)table->target_sample_rate;
        if (input_frames < 1)
            input_frames = 1;

        entry->input_frames_per_point = input_frames;
        entry->output_frames_per_point = output_frames;
        entry->resample_point_seconds =
            (double)output_frames / (double)table->target_sample_rate;
        entry->resample_point_exact = false;
    }
    table->alignment_seconds =
        (double)output_frames / (double)table->target_sample_rate;
    table->alignment_exact = false;
    return SoundIoErrorNone;
}

int soundio_negotiate_sample_rates(
        struct SoundIo *soundio,
        struct SoundIoDevice *const *devices,
        int device_count,
        int preferred_sample_rate,
        double max_latency_seconds,
        struct SoundIoResampleTable **out_table)
{
    (void)soundio;

    if (out_table)
        *out_table = NULL;
    if (!out_table || !devices || device_count <= 0)
        return SoundIoErrorInvalid;
    if (preferred_sample_rate < 0 ||
        (preferred_sample_rate > 0 &&
         (preferred_sample_rate < SOUNDIO_MIN_SAMPLE_RATE ||
          preferred_sample_rate > SOUNDIO_MAX_SAMPLE_RATE)))
    {
        return SoundIoErrorInvalid;
    }
    if (max_latency_seconds != max_latency_seconds)
        return SoundIoErrorInvalid;

    for (int i = 0; i < device_count; i += 1) {
        int error = soundio_negotiation_device_error(devices[i]);
        if (error != SoundIoErrorNone)
            return error;
        if (!soundio_device_ranges_valid(devices[i]))
            return SoundIoErrorIncompatibleDevice;
    }

    int target_sample_rate = soundio_select_target_sample_rate(
            devices, device_count, preferred_sample_rate);
    if (target_sample_rate <= 0)
        return SoundIoErrorIncompatibleDevice;

    struct SoundIoResampleTable *table = soundio_resample_table_alloc(
            target_sample_rate, device_count, max_latency_seconds);
    if (!table)
        return SoundIoErrorNoMem;

    int *source_rates = ALLOCATE(int, device_count);
    if (!source_rates) {
        soundio_resample_table_destroy(table);
        return SoundIoErrorNoMem;
    }

    int error = SoundIoErrorNone;
    for (int i = 0; i < device_count; i += 1) {
        struct SoundIoResampleTableEntry *entry = &table->entries[i];
        struct SoundIoDevice *device = devices[i];

        int source_rate = soundio_device_nearest_sample_rate(
                device, target_sample_rate);
        if (source_rate <= 0) {
            error = SoundIoErrorIncompatibleDevice;
            break;
        }
        source_rates[i] = source_rate;

        entry->device = device;
        entry->device_id = device->id ? strdup(device->id) : strdup("");
        if (!entry->device_id) {
            error = SoundIoErrorNoMem;
            break;
        }
        entry->aim = device->aim;
        entry->device_sample_rate = source_rate;
        entry->target_sample_rate = target_sample_rate;
        entry->resample_ratio =
            (double)target_sample_rate / (double)source_rate;

        int64_t rate_lcm;
        if (!soundio_lcm_i64_checked(source_rate, target_sample_rate,
                &rate_lcm))
        {
            error = SoundIoErrorIncompatibleDevice;
            break;
        }
        entry->rate_lcm = rate_lcm;
    }

    if (error == SoundIoErrorNone) {
        for (int i = 0; i < device_count; i += 1) {
            if (source_rates[i] <= 0) {
                error = SoundIoErrorIncompatibleDevice;
                break;
            }
        }
    }
    if (error == SoundIoErrorNone)
        error = soundio_configure_resample_points(table, source_rates);

    free(source_rates);
    if (error != SoundIoErrorNone) {
        soundio_resample_table_destroy(table);
        return error;
    }

    *out_table = table;
    return SoundIoErrorNone;
}

int soundio_negotiate_streams_rates(
        struct SoundIoOutStream *outstream,
        struct SoundIoInStream *instream,
        int preferred_sample_rate,
        double max_latency_seconds,
        struct SoundIoResampleTable **out_table)
{
    if (out_table)
        *out_table = NULL;
    if (!outstream || !instream || !outstream->device || !instream->device)
        return SoundIoErrorInvalid;
    if (outstream->device->aim != SoundIoDeviceAimOutput ||
        instream->device->aim != SoundIoDeviceAimInput)
    {
        return SoundIoErrorInvalid;
    }

    struct SoundIoDevice *devices[2] = {
        outstream->device,
        instream->device,
    };
    struct SoundIoResampleTable *table = NULL;
    int error = soundio_negotiate_sample_rates(NULL, devices, 2,
            preferred_sample_rate, max_latency_seconds, &table);
    if (error != SoundIoErrorNone)
        return error;

    outstream->sample_rate = table->entries[0].device_sample_rate;
    instream->sample_rate = table->entries[1].device_sample_rate;

    if (out_table)
        *out_table = table;
    else
        soundio_resample_table_destroy(table);
    return SoundIoErrorNone;
}

int soundio_resample_table_observe(
        struct SoundIoResampleTable *table,
        int entry_index,
        int64_t source_frames,
        int64_t target_frames)
{
    if (!table || entry_index < 0 || entry_index >= table->entry_count)
        return SoundIoErrorInvalid;
    if (source_frames < 0)
        return SoundIoErrorInvalid;

    struct SoundIoResampleTableEntry *entry = &table->entries[entry_index];
    entry->source_frames = source_frames;
    if (target_frames >= 0) {
        entry->target_frames = target_frames;
    } else {
        entry->target_frames =
            (int64_t)((double)source_frames * entry->resample_ratio);
    }
    return SoundIoErrorNone;
}

int soundio_resample_table_measure_drift(
        struct SoundIoResampleTable *table,
        int entry_index,
        double monotonic_time_seconds)
{
    if (!table || entry_index < 0 || entry_index >= table->entry_count)
        return SoundIoErrorInvalid;

    struct SoundIoResamplePriv *priv =
        (struct SoundIoResamplePriv *)table->priv;
    struct SoundIoResampleTableEntry *entry = &table->entries[entry_index];
    struct SoundIoDriftBaseline *baseline = &priv->drift[entry_index];

    if (!baseline->has_baseline) {
        baseline->has_baseline = true;
        baseline->source_start = entry->source_frames;
        baseline->target_start = entry->target_frames;
        baseline->time_start = monotonic_time_seconds;
        entry->drift_frames = 0.0;
        entry->drift_seconds = 0.0;
        entry->drift_ppm = 0.0;
        return SoundIoErrorNone;
    }

    double elapsed = monotonic_time_seconds - baseline->time_start;
    if (elapsed < 0.0)
        return SoundIoErrorInvalid;

    double expected_target_frames =
        elapsed * (double)table->target_sample_rate;
    double actual_target_frames =
        (double)(entry->target_frames - baseline->target_start);
    double drift_frames = actual_target_frames - expected_target_frames;

    entry->drift_frames = drift_frames;
    entry->drift_seconds =
        drift_frames / (double)table->target_sample_rate;
    if (expected_target_frames > 0.0) {
        entry->drift_ppm =
            drift_frames / expected_target_frames * 1000000.0;
    } else {
        entry->drift_ppm = 0.0;
    }
    return SoundIoErrorNone;
}

int soundio_resample_table_measure_drift_now(
        struct SoundIoResampleTable *table,
        int entry_index)
{
    return soundio_resample_table_measure_drift(
            table, entry_index, soundio_os_get_time());
}

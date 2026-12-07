#undef NDEBUG

#include "soundio_private.h"
#include "os.h"
#include "util.h"
#include "atomics.h"

#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <limits.h>
#include <math.h>

static inline void ok_or_panic(int err) {
    if (err)
        soundio_panic("%s", soundio_strerror(err));
}

static void test_os_get_time(void) {
    ok_or_panic(soundio_os_init());
    double prev_time = soundio_os_get_time();
    for (int i = 0; i < 1000; i += 1) {
        double time = soundio_os_get_time();
        assert(time >= prev_time);
        prev_time = time;
    }
}

static void write_callback(struct SoundIoOutStream *device, int frame_count_min, int frame_count_max) { }
static void error_callback(struct SoundIoOutStream *device, int err) { }

static void test_create_outstream(void) {
    struct SoundIo *soundio = soundio_create();
    assert(soundio);
    ok_or_panic(soundio_connect(soundio));
    soundio_flush_events(soundio);
    int default_out_device_index = soundio_default_output_device_index(soundio);
    assert(default_out_device_index >= 0);
    struct SoundIoDevice *device = soundio_get_output_device(soundio, default_out_device_index);
    assert(device);
    struct SoundIoOutStream *outstream = soundio_outstream_create(device);
    outstream->format = SoundIoFormatFloat32NE;
    outstream->sample_rate = 48000;
    outstream->layout = device->layouts[0];
    outstream->software_latency = 0.1;
    outstream->write_callback = write_callback;
    outstream->error_callback = error_callback;

    ok_or_panic(soundio_outstream_open(outstream));

    soundio_outstream_destroy(outstream);
    soundio_device_unref(device);
    soundio_destroy(soundio);
    soundio = NULL;
    soundio_destroy(soundio);
}


static void test_ring_buffer_basic(void) {
    struct SoundIo *soundio = soundio_create();
    assert(soundio);
    struct SoundIoRingBuffer *rb = soundio_ring_buffer_create(soundio, 10);
    assert(rb);

    int page_size = soundio_os_page_size();

    assert(soundio_ring_buffer_capacity(rb) == page_size);

    char *write_ptr = soundio_ring_buffer_write_ptr(rb);
    int amt = sprintf(write_ptr, "hello") + 1;
    soundio_ring_buffer_advance_write_ptr(rb, amt);

    assert(soundio_ring_buffer_fill_count(rb) == amt);
    assert(soundio_ring_buffer_free_count(rb) == page_size - amt);

    char *read_ptr = soundio_ring_buffer_read_ptr(rb);

    assert(strcmp(read_ptr, "hello") == 0);

    soundio_ring_buffer_advance_read_ptr(rb, amt);

    assert(soundio_ring_buffer_fill_count(rb) == 0);
    assert(soundio_ring_buffer_free_count(rb) == soundio_ring_buffer_capacity(rb));

    soundio_ring_buffer_advance_write_ptr(rb, page_size - 2);
    soundio_ring_buffer_advance_read_ptr(rb, page_size - 2);
    amt = sprintf(soundio_ring_buffer_write_ptr(rb), "writing past the end") + 1;
    soundio_ring_buffer_advance_write_ptr(rb, amt);

    assert(soundio_ring_buffer_fill_count(rb) == amt);

    assert(strcmp(soundio_ring_buffer_read_ptr(rb), "writing past the end") == 0);

    soundio_ring_buffer_advance_read_ptr(rb, amt);

    assert(soundio_ring_buffer_fill_count(rb) == 0);
    assert(soundio_ring_buffer_free_count(rb) == soundio_ring_buffer_capacity(rb));
    soundio_ring_buffer_destroy(rb);
    soundio_destroy(soundio);
}

static struct SoundIoRingBuffer *rb = NULL;
static const int rb_size = 3528;
static long expected_write_head;
static long expected_read_head;
static struct SoundIoAtomicBool rb_done;
static struct SoundIoAtomicInt rb_write_it;
static struct SoundIoAtomicInt rb_read_it;

// just for testing purposes; does not need to be high quality random
static double random_double(void) {
    return ((double)rand() / (double)RAND_MAX);
}

static void reader_thread_run(void *arg) {
    while (!SOUNDIO_ATOMIC_LOAD(rb_done)) {
        SOUNDIO_ATOMIC_FETCH_ADD(rb_read_it, 1);
        int fill_count = soundio_ring_buffer_fill_count(rb);
        assert(fill_count >= 0);
        assert(fill_count <= rb_size);
        int amount_to_read = soundio_int_min(random_double() * 2.0 * fill_count, fill_count);
        soundio_ring_buffer_advance_read_ptr(rb, amount_to_read);
        expected_read_head += amount_to_read;
    }
}

static void writer_thread_run(void *arg) {
    while (!SOUNDIO_ATOMIC_LOAD(rb_done)) {
        SOUNDIO_ATOMIC_FETCH_ADD(rb_write_it, 1);
        int fill_count = soundio_ring_buffer_fill_count(rb);
        assert(fill_count >= 0);
        assert(fill_count <= rb_size);
        int free_count = rb_size - fill_count;
        assert(free_count >= 0);
        assert(free_count <= rb_size);
        int value = soundio_int_min(random_double() * 2.0 * free_count, free_count);
        soundio_ring_buffer_advance_write_ptr(rb, value);
        expected_write_head += value;
    }
}

static void test_ring_buffer_threaded(void) {
    struct SoundIo *soundio = soundio_create();
    assert(soundio);
    rb = soundio_ring_buffer_create(soundio, rb_size);
    expected_write_head = 0;
    expected_read_head = 0;
    SOUNDIO_ATOMIC_STORE(rb_read_it, 0);
    SOUNDIO_ATOMIC_STORE(rb_write_it, 0);
    SOUNDIO_ATOMIC_STORE(rb_done, false);

    struct SoundIoOsThread *reader_thread;
    ok_or_panic(soundio_os_thread_create(reader_thread_run, NULL, NULL, &reader_thread));

    struct SoundIoOsThread *writer_thread;
    ok_or_panic(soundio_os_thread_create(writer_thread_run, NULL, NULL, &writer_thread));

    while (SOUNDIO_ATOMIC_LOAD(rb_read_it) < 100000 || SOUNDIO_ATOMIC_LOAD(rb_write_it) < 100000) {}
    SOUNDIO_ATOMIC_STORE(rb_done, true);

    soundio_os_thread_destroy(reader_thread);
    soundio_os_thread_destroy(writer_thread);

    int fill_count = soundio_ring_buffer_fill_count(rb);
    int expected_fill_count = expected_write_head - expected_read_head;
    assert(fill_count == expected_fill_count);
    soundio_destroy(soundio);
}

static void test_mirrored_memory(void) {
    struct SoundIoOsMirroredMemory mem;
    ok_or_panic(soundio_os_init());

    static const int requested_bytes = 1024;
    ok_or_panic(soundio_os_init_mirrored_memory(&mem, requested_bytes));
    const int size_bytes = mem.capacity;

    for (int i = 0; i < size_bytes; i += 1) {
        mem.address[i] = rand() % CHAR_MAX;
    }
    for (int i = 0; i < size_bytes; i += 1) {
        assert(mem.address[i] == mem.address[size_bytes+i]);
    }

    soundio_os_deinit_mirrored_memory(&mem);
}

static void test_nearest_sample_rate(void) {
    struct SoundIoDevice device;
    struct SoundIoSampleRateRange sample_rates[2] = {
        {
            44100,
            48000
        },
        {
            96000,
            96000,
        },
    };

    device.sample_rate_count = 2;
    device.sample_rates = sample_rates;

    assert(soundio_device_nearest_sample_rate(&device, 100) == 44100);
    assert(soundio_device_nearest_sample_rate(&device, 44099) == 44100);
    assert(soundio_device_nearest_sample_rate(&device, 44100) == 44100);
    assert(soundio_device_nearest_sample_rate(&device, 45000) == 45000);
    assert(soundio_device_nearest_sample_rate(&device, 48000) == 48000);
    assert(soundio_device_nearest_sample_rate(&device, 48001) == 96000);
    assert(soundio_device_nearest_sample_rate(&device, 90000) == 96000);
    assert(soundio_device_nearest_sample_rate(&device, 96001) == 96000);
    assert(soundio_device_nearest_sample_rate(&device, 9999999) == 96000);
}

static void resample_fake_device_init(
        struct SoundIoDevice *device,
        struct SoundIoSampleRateRange *ranges,
        int range_count,
        enum SoundIoDeviceAim aim,
        const char *id,
        int current_rate)
{
    memset(device, 0, sizeof(*device));
    device->id = (char *)id;
    device->name = (char *)id;
    device->aim = aim;
    device->sample_rates = ranges;
    device->sample_rate_count = range_count;
    device->sample_rate_current = current_rate;
    device->ref_count = 1;
}

static double resample_double_abs(double value) {
    return value >= 0.0 ? value : -value;
}

static void resample_assert_double_near(double actual, double expected,
        double epsilon)
{
    assert(resample_double_abs(actual - expected) <= epsilon);
}

static void test_sample_rate_negotiation_common_rate(void) {
    struct SoundIoSampleRateRange output_ranges[1] = {{44100, 48000}};
    struct SoundIoSampleRateRange input_ranges[1] = {{48000, 96000}};
    struct SoundIoDevice output_device;
    struct SoundIoDevice input_device;
    resample_fake_device_init(&output_device, output_ranges, 1,
            SoundIoDeviceAimOutput, "output", 48000);
    resample_fake_device_init(&input_device, input_ranges, 1,
            SoundIoDeviceAimInput, "input", 48000);

    struct SoundIoDevice *devices[2] = {&output_device, &input_device};
    struct SoundIoResampleTable *table = NULL;
    ok_or_panic(soundio_negotiate_sample_rates(NULL, devices, 2,
            48000, 0.050, &table));
    assert(table);
    assert(table->target_sample_rate == 48000);
    assert(table->entry_count == 2);
    assert(table->alignment_exact);
    assert(table->alignment_seconds <= 0.0500001);
    for (int i = 0; i < table->entry_count; i += 1) {
        const struct SoundIoResampleTableEntry *entry =
            soundio_resample_table_entry(table, i);
        assert(entry);
        assert(entry->device_sample_rate == 48000);
        assert(entry->target_sample_rate == 48000);
        assert(entry->resample_ratio == 1.0);
        assert(entry->rate_lcm == 48000);
        assert(entry->resample_point_exact);
        assert(entry->input_frames_per_point == entry->output_frames_per_point);
        assert(strcmp(entry->device_id, i == 0 ? "output" : "input") == 0);
    }
    assert(soundio_resample_table_entry(table, 2) == NULL);
    assert(soundio_resample_table_entry(NULL, 0) == NULL);
    soundio_resample_table_destroy(table);
    soundio_resample_table_destroy(NULL);
}

static void test_sample_rate_negotiation_unsupported_target(void) {
    struct SoundIoSampleRateRange output_ranges[1] = {{44100, 44100}};
    struct SoundIoSampleRateRange input_ranges[1] = {{48000, 48000}};
    struct SoundIoDevice output_device;
    struct SoundIoDevice input_device;
    resample_fake_device_init(&output_device, output_ranges, 1,
            SoundIoDeviceAimOutput, "output", 44100);
    resample_fake_device_init(&input_device, input_ranges, 1,
            SoundIoDeviceAimInput, "input", 48000);

    struct SoundIoDevice *devices[2] = {&output_device, &input_device};
    struct SoundIoResampleTable *table = NULL;
    ok_or_panic(soundio_negotiate_sample_rates(NULL, devices, 2,
            48000, 0.050, &table));
    assert(table);
    assert(table->target_sample_rate == 48000);
    assert(table->alignment_exact);

    const struct SoundIoResampleTableEntry *out_entry =
        soundio_resample_table_entry(table, 0);
    const struct SoundIoResampleTableEntry *in_entry =
        soundio_resample_table_entry(table, 1);
    assert(out_entry->device_sample_rate == 44100);
    assert(out_entry->target_sample_rate == 48000);
    assert(out_entry->rate_lcm == 7056000);
    resample_assert_double_near(out_entry->resample_ratio, 160.0 / 147.0,
            1e-12);
    assert(out_entry->resample_point_exact);
    assert(out_entry->input_frames_per_point == 2205);
    assert(out_entry->output_frames_per_point == 2400);
    resample_assert_double_near(out_entry->resample_point_seconds, 0.05, 1e-12);

    assert(in_entry->device_sample_rate == 48000);
    resample_assert_double_near(in_entry->resample_ratio, 1.0, 1e-12);
    assert(in_entry->rate_lcm == 48000);
    assert(in_entry->input_frames_per_point == 2400);
    assert(in_entry->output_frames_per_point == 2400);
    soundio_resample_table_destroy(table);
}

static void test_sample_rate_negotiation_coprime(void) {
    struct SoundIoSampleRateRange output_ranges[1] = {{44100, 44100}};
    struct SoundIoSampleRateRange input_ranges[1] = {{44099, 44099}};
    struct SoundIoDevice output_device;
    struct SoundIoDevice input_device;
    resample_fake_device_init(&output_device, output_ranges, 1,
            SoundIoDeviceAimOutput, "coprime-output", 44100);
    resample_fake_device_init(&input_device, input_ranges, 1,
            SoundIoDeviceAimInput, "coprime-input", 44099);

    struct SoundIoDevice *devices[2] = {&output_device, &input_device};
    struct SoundIoResampleTable *table = NULL;
    ok_or_panic(soundio_negotiate_sample_rates(NULL, devices, 2,
            48000, 0.050, &table));
    assert(table);
    assert(table->target_sample_rate == 48000);
    assert(!table->alignment_exact);
    assert(!table->entries[0].resample_point_exact);
    assert(!table->entries[1].resample_point_exact);
    assert(table->entries[0].input_frames_per_point <= 2205);
    assert(table->entries[1].input_frames_per_point <= 2205);
    assert(table->entries[0].output_frames_per_point == 2400);
    assert(table->entries[1].output_frames_per_point == 2400);
    resample_assert_double_near(table->entries[0].resample_ratio,
            160.0 / 147.0, 1e-12);
    resample_assert_double_near(table->entries[1].resample_ratio,
            48000.0 / 44099.0, 1e-12);
    soundio_resample_table_destroy(table);
}

static void test_sample_rate_negotiation_automatic_lcm(void) {
    struct SoundIoSampleRateRange output_ranges[1] = {{32000, 32000}};
    struct SoundIoSampleRateRange input_ranges[1] = {{48000, 48000}};
    struct SoundIoDevice output_device;
    struct SoundIoDevice input_device;
    resample_fake_device_init(&output_device, output_ranges, 1,
            SoundIoDeviceAimOutput, "output", 32000);
    resample_fake_device_init(&input_device, input_ranges, 1,
            SoundIoDeviceAimInput, "input", 48000);

    struct SoundIoDevice *devices[2] = {&output_device, &input_device};
    struct SoundIoResampleTable *table = NULL;
    ok_or_panic(soundio_negotiate_sample_rates(NULL, devices, 2,
            0, 0.050, &table));
    assert(table);
    assert(table->target_sample_rate == 96000);
    assert(table->entries[0].device_sample_rate == 32000);
    assert(table->entries[1].device_sample_rate == 48000);
    assert(table->entries[0].resample_ratio == 3.0);
    assert(table->entries[1].resample_ratio == 2.0);
    assert(table->entries[0].rate_lcm == 96000);
    assert(table->entries[1].rate_lcm == 96000);
    assert(table->alignment_exact);
    assert(table->entries[0].input_frames_per_point == 1600);
    assert(table->entries[1].input_frames_per_point == 2400);
    assert(table->entries[0].output_frames_per_point == 4800);
    soundio_resample_table_destroy(table);
}

static void test_sample_rate_negotiation_base_period_without_latency(void) {
    struct SoundIoSampleRateRange output_ranges[1] = {{44100, 44100}};
    struct SoundIoSampleRateRange input_ranges[1] = {{48000, 48000}};
    struct SoundIoDevice output_device;
    struct SoundIoDevice input_device;
    resample_fake_device_init(&output_device, output_ranges, 1,
            SoundIoDeviceAimOutput, "output", 44100);
    resample_fake_device_init(&input_device, input_ranges, 1,
            SoundIoDeviceAimInput, "input", 48000);

    struct SoundIoDevice *devices[2] = {&output_device, &input_device};
    struct SoundIoResampleTable *table = NULL;
    ok_or_panic(soundio_negotiate_sample_rates(NULL, devices, 2,
            48000, 0.0, &table));
    assert(table);
    assert(table->alignment_exact);
    resample_assert_double_near(table->alignment_seconds, 1.0 / 300.0,
            1e-12);
    assert(table->entries[0].input_frames_per_point == 147);
    assert(table->entries[0].output_frames_per_point == 160);
    assert(table->entries[1].input_frames_per_point == 160);
    assert(table->entries[1].output_frames_per_point == 160);

    struct SoundIoResampleTable *negative_latency_table = NULL;
    ok_or_panic(soundio_negotiate_sample_rates(NULL, devices, 2,
            48000, -1.0, &negative_latency_table));
    assert(negative_latency_table->alignment_exact);
    assert(negative_latency_table->entries[0].input_frames_per_point == 147);
    soundio_resample_table_destroy(negative_latency_table);
    soundio_resample_table_destroy(table);
}

static void test_sample_rate_negotiation_midway_failure(void) {
    struct SoundIoSampleRateRange output_ranges[1] = {{48000, 48000}};
    struct SoundIoSampleRateRange input_ranges[1] = {{48000, 48000}};
    struct SoundIoDevice output_device;
    struct SoundIoDevice input_device;
    resample_fake_device_init(&output_device, output_ranges, 1,
            SoundIoDeviceAimOutput, "output", 48000);
    resample_fake_device_init(&input_device, input_ranges, 1,
            SoundIoDeviceAimInput, "input", 48000);
    input_device.probe_error = SoundIoErrorNoMem;

    struct SoundIoDevice *devices[2] = {&output_device, &input_device};
    struct SoundIoResampleTable *table = (struct SoundIoResampleTable *)1;
    int err = soundio_negotiate_sample_rates(NULL, devices, 2,
            48000, 0.050, &table);
    assert(err == SoundIoErrorNoMem);
    assert(!table);
}

static void test_sample_rate_negotiation_occupied_device(void) {
    struct SoundIoSampleRateRange output_ranges[1] = {{48000, 48000}};
    struct SoundIoSampleRateRange input_ranges[1] = {{48000, 48000}};
    struct SoundIoDevice output_device;
    struct SoundIoDevice input_device;
    resample_fake_device_init(&output_device, output_ranges, 1,
            SoundIoDeviceAimOutput, "output", 48000);
    resample_fake_device_init(&input_device, input_ranges, 1,
            SoundIoDeviceAimInput, "input", 48000);
    input_device.probe_error = SoundIoErrorOpeningDevice;

    struct SoundIoDevice *devices[2] = {&output_device, &input_device};
    struct SoundIoResampleTable *table = (struct SoundIoResampleTable *)1;
    int err = soundio_negotiate_sample_rates(NULL, devices, 2,
            48000, 0.050, &table);
    assert(err == SoundIoErrorOpeningDevice);
    assert(!table);

    err = soundio_negotiate_sample_rates(NULL, devices, 2,
            48000, 0.050, NULL);
    assert(err == SoundIoErrorInvalid);
}

static void test_sample_rate_negotiation_invalid_arguments(void) {
    struct SoundIoSampleRateRange ranges[1] = {{48000, 48000}};
    struct SoundIoDevice device;
    resample_fake_device_init(&device, ranges, 1,
            SoundIoDeviceAimInput, "invalid", 48000);
    struct SoundIoDevice *devices[1] = {&device};
    struct SoundIoResampleTable *table = NULL;

    assert(soundio_negotiate_sample_rates(NULL, NULL, 1,
            48000, 0.05, &table) == SoundIoErrorInvalid);
    assert(!table);
    assert(soundio_negotiate_sample_rates(NULL, devices, 0,
            48000, 0.05, &table) == SoundIoErrorInvalid);
    assert(soundio_negotiate_sample_rates(NULL, devices, 1,
            -1, 0.05, &table) == SoundIoErrorInvalid);
    assert(soundio_negotiate_sample_rates(NULL, devices, 1,
            100, 0.05, &table) == SoundIoErrorInvalid);
    assert(soundio_negotiate_sample_rates(NULL, devices, 1,
            48000, NAN, &table) == SoundIoErrorInvalid);
    assert(!table);

    device.sample_rate_count = 0;
    device.sample_rates = NULL;
    assert(soundio_negotiate_sample_rates(NULL, devices, 1,
            48000, 0.05, &table) == SoundIoErrorIncompatibleDevice);
    assert(!table);
}

static void test_negotiate_streams_rates(void) {
    struct SoundIoSampleRateRange output_ranges[1] = {{44100, 44100}};
    struct SoundIoSampleRateRange input_ranges[1] = {{48000, 48000}};
    struct SoundIoDevice output_device;
    struct SoundIoDevice input_device;
    struct SoundIoOutStream outstream;
    struct SoundIoInStream instream;
    resample_fake_device_init(&output_device, output_ranges, 1,
            SoundIoDeviceAimOutput, "output", 44100);
    resample_fake_device_init(&input_device, input_ranges, 1,
            SoundIoDeviceAimInput, "input", 48000);
    memset(&outstream, 0, sizeof(outstream));
    memset(&instream, 0, sizeof(instream));
    outstream.device = &output_device;
    instream.device = &input_device;

    struct SoundIoResampleTable *table = NULL;
    ok_or_panic(soundio_negotiate_streams_rates(
            &outstream, &instream, 48000, 0.050, &table));
    assert(table);
    assert(outstream.sample_rate == 44100);
    assert(instream.sample_rate == 48000);
    assert(table->target_sample_rate == 48000);
    soundio_resample_table_destroy(table);

    assert(soundio_negotiate_streams_rates(NULL, &instream,
            48000, 0.05, &table) == SoundIoErrorInvalid);
    assert(soundio_negotiate_streams_rates(&outstream, NULL,
            48000, 0.05, &table) == SoundIoErrorInvalid);

    struct SoundIoDevice wrong_aim_device;
    resample_fake_device_init(&wrong_aim_device, input_ranges, 1,
            SoundIoDeviceAimInput, "wrong-aim", 48000);
    struct SoundIoOutStream wrong_outstream;
    memset(&wrong_outstream, 0, sizeof(wrong_outstream));
    wrong_outstream.device = &wrong_aim_device;
    assert(soundio_negotiate_streams_rates(
            &wrong_outstream, &instream, 48000, 0.05, &table)
            == SoundIoErrorInvalid);
    assert(outstream.sample_rate == 44100);
}

static void test_drift_measurement(void) {
    struct SoundIoSampleRateRange ranges[1] = {{48000, 48000}};
    struct SoundIoDevice device;
    resample_fake_device_init(&device, ranges, 1,
            SoundIoDeviceAimInput, "drift-input", 48000);
    struct SoundIoDevice *devices[1] = {&device};

    struct SoundIoResampleTable *table = NULL;
    ok_or_panic(soundio_negotiate_sample_rates(NULL, devices, 1,
            48000, 0.050, &table));
    assert(table);

    ok_or_panic(soundio_resample_table_observe(table, 0, 0, 0));
    ok_or_panic(soundio_resample_table_measure_drift(table, 0, 100.0));
    struct SoundIoResampleTableEntry *entry = &table->entries[0];
    assert(entry->drift_frames == 0.0);
    assert(entry->drift_seconds == 0.0);
    assert(entry->drift_ppm == 0.0);

    int64_t expected_frames = (int64_t)48000 * 3600;
    int64_t observed_frames = expected_frames - 1728;
    ok_or_panic(soundio_resample_table_observe(
            table, 0, expected_frames, observed_frames));
    ok_or_panic(soundio_resample_table_measure_drift(table, 0, 3700.0));
    assert(entry->drift_frames == -1728.0);
    resample_assert_double_near(entry->drift_seconds, -0.036, 1e-12);
    resample_assert_double_near(entry->drift_ppm, -10.0, 1e-9);

    assert(soundio_resample_table_observe(NULL, 0, 1, 1)
            == SoundIoErrorInvalid);
    assert(soundio_resample_table_observe(table, 1, 1, 1)
            == SoundIoErrorInvalid);
    assert(soundio_resample_table_observe(table, 0, -1, 0)
            == SoundIoErrorInvalid);
    assert(soundio_resample_table_measure_drift(table, 0, 1.0)
            == SoundIoErrorInvalid);
    assert(soundio_resample_table_measure_drift(NULL, 0, 1.0)
            == SoundIoErrorInvalid);
    soundio_resample_table_destroy(table);
}

static void test_drift_derived_counter_and_ahead(void) {
    struct SoundIoSampleRateRange output_ranges[1] = {{44100, 44100}};
    struct SoundIoSampleRateRange input_ranges[1] = {{48000, 48000}};
    struct SoundIoDevice output_device;
    struct SoundIoDevice input_device;
    resample_fake_device_init(&output_device, output_ranges, 1,
            SoundIoDeviceAimOutput, "derived-output", 44100);
    resample_fake_device_init(&input_device, input_ranges, 1,
            SoundIoDeviceAimInput, "derived-input", 48000);
    struct SoundIoDevice *devices[2] = {&output_device, &input_device};

    struct SoundIoResampleTable *table = NULL;
    ok_or_panic(soundio_negotiate_sample_rates(NULL, devices, 2,
            48000, 0.050, &table));
    assert(table->target_sample_rate == 48000);
    assert(table->entries[0].device_sample_rate == 44100);

    ok_or_panic(soundio_resample_table_observe(table, 0, 0, -1));
    assert(table->entries[0].target_frames == 0);
    ok_or_panic(soundio_resample_table_measure_drift(table, 0, 0.0));

    int64_t source_frames = 44100 * 10 + 147;
    ok_or_panic(soundio_resample_table_observe(table, 0, source_frames, -1));
    int64_t derived = table->entries[0].target_frames;
    resample_assert_double_near((double)derived,
            (double)source_frames * (160.0 / 147.0), 1.0);
    assert(derived == 480160);

    ok_or_panic(soundio_resample_table_measure_drift(table, 0, 10.0));
    assert(table->entries[0].drift_frames > 0.0);
    resample_assert_double_near(table->entries[0].drift_frames, 160.0, 1e-9);
    assert(table->entries[0].drift_ppm > 0.0);
    soundio_resample_table_destroy(table);
}

static void test_drift_measurement_hourly_budget(void) {
    struct SoundIoSampleRateRange ranges[1] = {{48000, 48000}};
    struct SoundIoDevice device;
    resample_fake_device_init(&device, ranges, 1,
            SoundIoDeviceAimInput, "budget-input", 48000);
    struct SoundIoDevice *devices[1] = {&device};

    struct SoundIoResampleTable *table = NULL;
    ok_or_panic(soundio_negotiate_sample_rates(NULL, devices, 1,
            48000, 0.050, &table));
    assert(table);

    int64_t frames_per_second = 48000;
    double start_time = soundio_os_get_time();
    ok_or_panic(soundio_resample_table_observe(table, 0, 0, 0));
    ok_or_panic(soundio_resample_table_measure_drift_now(table, 0));
    for (int second = 1; second <= 3600; second += 1) {
        int64_t frames = frames_per_second * second;
        ok_or_panic(soundio_resample_table_observe(table, 0, frames, frames));
        ok_or_panic(soundio_resample_table_measure_drift_now(table, 0));
    }
    double elapsed = soundio_os_get_time() - start_time;
    assert(elapsed < 36.0);
    soundio_resample_table_destroy(table);
}

struct Test {
    const char *name;
    void (*fn)(void);
};

static struct Test tests[] = {
    {"os_get_time", test_os_get_time},
    {"create output stream", test_create_outstream},
    {"mirrored memory", test_mirrored_memory},
    {"soundio_device_nearest_sample_rate", test_nearest_sample_rate},
    {"sample rate negotiation common rate", test_sample_rate_negotiation_common_rate},
    {"sample rate negotiation unsupported target", test_sample_rate_negotiation_unsupported_target},
    {"sample rate negotiation coprime", test_sample_rate_negotiation_coprime},
    {"sample rate negotiation automatic lcm", test_sample_rate_negotiation_automatic_lcm},
    {"sample rate negotiation base period latency", test_sample_rate_negotiation_base_period_without_latency},
    {"sample rate negotiation midway failure", test_sample_rate_negotiation_midway_failure},
    {"sample rate negotiation occupied device", test_sample_rate_negotiation_occupied_device},
    {"sample rate negotiation invalid arguments", test_sample_rate_negotiation_invalid_arguments},
    {"negotiate streams rates", test_negotiate_streams_rates},
    {"drift measurement", test_drift_measurement},
    {"drift derived counter ahead", test_drift_derived_counter_and_ahead},
    {"drift measurement hourly budget", test_drift_measurement_hourly_budget},
    {"ring buffer basic", test_ring_buffer_basic},
    {"ring buffer threaded", test_ring_buffer_threaded},
    {NULL, NULL},
};

static void exec_test(struct Test *test) {
    fprintf(stderr, "testing %s...", test->name);
    test->fn();
    fprintf(stderr, "OK\n");
}

int main(int argc, char *argv[]) {
    const char *match = NULL;

    if (argc == 2)
        match = argv[1];

    struct Test *test = &tests[0];

    while (test->name) {
        if (!match || strstr(test->name, match))
            exec_test(test);
        test += 1;
    }

    return 0;
}

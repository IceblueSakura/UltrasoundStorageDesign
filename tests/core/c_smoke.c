/* 以纯 C11 使用共享库完成一次写入、封存、读回和核验。 */
#if !defined(_WIN32)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "uss_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) \
    do { \
        uss_status st = (expr); \
        if (st != USS_OK) { \
            fprintf(stderr, "%s:%d %s: %s\n", __FILE__, __LINE__, uss_core_error_name(st), uss_core_last_error()); \
            return 1; \
        } \
    } while (0)
#define REQUIRE(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d 不成立：%s\n", __FILE__, __LINE__, #cond); \
            return 1; \
        } \
    } while (0)

enum { FRAMES = 100, SAMPLES = 1000 };

static const char public_json[] =
    "{\"scan_id\":\"S1\",\"pattern\":{\"id\":\"uss.single-element\",\"version\":\"1.0\"},\"retention\":\"full_wave\","
    "\"events\":[{\"id\":\"E0\"}],\"groups\":[{\"name\":\"W0\",\"signal\":{\"dtype\":\"i16\",\"sample_count\":1000,"
    "\"sample_interval_ns\":10,\"start_delay_ns\":0,\"time_zero_ref\":\"trigger\",\"signal_representation\":\"raw_rf\","
    "\"adc_effective_bits\":14,\"adc_bit_alignment\":\"lsb\",\"adc_signed\":true,\"amplitude_scale_mode\":\"linear\","
    "\"raw_zero_offset\":0,\"amplitude_scale\":1,\"amplitude_unit\":\"raw_counts\"},\"streams\":[{\"id\":\"W0\",\"event\":0}]}],"
    "\"columns\":[{\"name\":\"t\",\"role\":\"timestamp_mono_ns\",\"dtype\":\"i64\",\"components\":1,\"scope\":\"frame\",\"nullable\":false}]}";
static const char pattern_json[] =
    "{\"probes\":[{\"probe_id\":\"P0\"}],\"events\":[{\"tx_probe_id\":\"P0\",\"tx_channel_id\":0}],"
    "\"streams\":[[{\"rx_probe_id\":\"P0\",\"rx_channel_id\":0}]]}";

static int32_t on_progress(void *user, uint64_t done, uint64_t total) {
    uint64_t *seen = user;
    if (done < seen[1]) return 1;
    ++seen[0], seen[1] = done, seen[2] = total;
    return 0;
}
static int32_t cancel(void *user, uint64_t done, uint64_t total) {
    (void)user;
    return done <= total;
}

int main(int argc, char **argv) {
    static int16_t waves[FRAMES * SAMPLES], back[FRAMES * SAMPLES];
    int64_t times[FRAMES], times_back[FRAMES];
    uss_writer *w = NULL;
    uss_reader *r = NULL;
    uss_report *report = NULL;
    uint32_t scan = 99, column = 99;

    if (argc < 2) return 2;
#if !defined(_WIN32)
    if (strcmp(argv[1], "--close-fail") == 0) {
        if (argc < 3) return 2;
        const char *suffixes[3] = {".fail_eio.uss", ".fail_enospc.uss", ".fail_eintr.uss"};
        const uss_status expected[3] = {USS_ERR_IO, USS_ERR_NO_SPACE, USS_ERR_IO};
        for (int i = 0; i < 3; ++i) {
            char file_path[1024];
            snprintf(file_path, sizeof file_path, "%s_%d%s", argv[2], i, suffixes[i]);
            remove(file_path);

            CHECK(uss_core_writer_create(file_path, NULL, &w));
            uss_scan_options so = {.struct_size = sizeof so, .public_json = public_json, .public_len = strlen(public_json),
                                   .pattern_json = pattern_json, .pattern_len = strlen(pattern_json)};
            CHECK(uss_core_writer_begin_scan(w, &so, &scan));
            uss_input wave = {waves, SAMPLES * sizeof(int16_t), NULL, 0}, time = {times, sizeof(int64_t), NULL, 0};
            uss_batch batch = {.struct_size = sizeof batch, .group_count = 1, .column_count = 1, .frame_count = 1, .groups = &wave, .columns = &time};
            CHECK(uss_core_writer_append(w, &batch));
            CHECK(uss_core_writer_flush(w));

            uss_status close_status = uss_core_writer_close(w);
            const char *msg = uss_core_last_error();
            REQUIRE(close_status == expected[i]);
            REQUIRE(msg != NULL && strlen(msg) > 0);

            /* 句柄与排他写者锁必须已释放，此时补封存才能拿到写者锁。 */
            CHECK(uss_core_repair_seal(file_path, -11));
            remove(file_path);
        }
        return 0;
    }
#endif
    remove(argv[1]);
    for (int f = 0; f < FRAMES; ++f) {
        times[f] = 500000LL * f;
        for (int s = 0; s < SAMPLES; ++s) waves[f * SAMPLES + s] = (int16_t)((s * 37 + f * 11) % 4001 - 2000);
    }

    CHECK(uss_core_writer_create(argv[1], NULL, &w));
    uss_scan_options so = {.struct_size = sizeof so, .public_json = public_json, .public_len = strlen(public_json),
                           .pattern_json = pattern_json, .pattern_len = strlen(pattern_json)};
    CHECK(uss_core_writer_begin_scan(w, &so, &scan));
    uss_input wave = {waves, sizeof waves, NULL, 0}, time = {times, sizeof times, NULL, 0};
    uss_batch batch = {.struct_size = sizeof batch, .group_count = 1, .column_count = 1, .frame_count = FRAMES, .groups = &wave, .columns = &time};
    CHECK(uss_core_writer_append(w, &batch));
    uss_writer_progress p = {.struct_size = sizeof p};
    CHECK(uss_core_writer_progress(w, &p));
    REQUIRE(p.accepted_frames == FRAMES && p.committed_frames == 0);
    CHECK(uss_core_writer_flush(w));
    CHECK(uss_core_writer_progress(w, &p));
    REQUIRE(p.committed_frames == FRAMES);
    CHECK(uss_core_writer_complete_scan(w, USS_END_NORMAL, 0));
    CHECK(uss_core_writer_seal(w));
    CHECK(uss_core_writer_close(w));
    CHECK(uss_core_writer_close(NULL));

    CHECK(uss_core_reader_open(argv[1], USS_OPEN_SEALED_ONLY, &r));
    uss_wave_request q = {.struct_size = sizeof q, .frame_count = FRAMES, .stream_count = 1, .sample_count = SAMPLES};
    CHECK(uss_core_reader_read_waves(r, &q, back, sizeof back, NULL, 0));
    REQUIRE(memcmp(waves, back, sizeof back) == 0);
    CHECK(uss_core_reader_find_column(r, scan, "t", &column));
    CHECK(uss_core_reader_read_column(r, scan, column, 0, FRAMES, times_back, sizeof times_back, NULL, 0));
    REQUIRE(memcmp(times, times_back, sizeof times) == 0);
    REQUIRE(uss_core_reader_find_column(r, scan, "none", &column) == USS_ERR_NOT_FOUND);
    REQUIRE(strlen(uss_core_last_error()) > 0);
    q.flags = 1u << 9;
    REQUIRE(uss_core_reader_read_waves(r, &q, back, sizeof back, NULL, 0) == USS_ERR_UNSUPPORTED_FLAG);
    uss_file_info info = {.struct_size = sizeof info};
    CHECK(uss_core_reader_file_info(r, &info));
    REQUIRE(info.format_major == 0 && info.format_minor > 0 && strstr(info.writer_version, uss_core_version()));
    uss_core_reader_close(r);

    CHECK(uss_core_verify_file(argv[1], NULL, &report));
    REQUIRE(uss_core_report_passed(report));
    uss_core_report_free(report);

    /* 进度从 0 到全部；中途返回非 0 即取消。 */
    uint64_t seen[3] = {0, 0, 0}; /* 次数、最后一次的已核对数、总数 */
    uss_verify_options v = {.struct_size = sizeof v, .progress = on_progress, .progress_user = seen};
    CHECK(uss_core_verify_file(argv[1], &v, &report));
    uss_core_report_free(report);
    REQUIRE(seen[0] >= 2 && seen[1] == seen[2] && seen[2] > sizeof waves / 10);
    v.progress = cancel;
    REQUIRE(uss_core_verify_file(argv[1], &v, &report) == USS_ERR_CANCELLED && report == NULL);
    v.struct_size = 8;
    REQUIRE(uss_core_verify_file(argv[1], &v, &report) == USS_ERR_INVALID_ARGUMENT);
    return 0;
}

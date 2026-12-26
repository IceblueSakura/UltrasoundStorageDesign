/* 写一个 Scan，封存、核验，再取回一条波。用法：quickstart <示例目录> <输出文件> */
#include <uss_core.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SAMPLES = 500, WIDTH = 40, ROWS = 25 };

static void check(uss_status s, const char *what) {
    if (s == USS_OK) return;
    fprintf(stderr, "%s：%s：%s\n", what, uss_core_error_name(s), uss_core_last_error());
    exit(1);
}

static char *read_text(const char *folder, const char *name, uint64_t *size) {
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", folder, name);
    FILE *f = fopen(path, "rb");
    if (!f) return fprintf(stderr, "打不开 %s\n", path), exit(1), NULL;
    char *text = malloc(1 << 16);
    *size = text ? fread(text, 1, 1 << 16, f) : 0;
    fclose(f);
    return text;
}

static double pulse(double t) { return exp(-t * t / 200) * cos(t * 0.63); }
/* 代替采集卡：表面回波，加上深度随位置变化的底波。 */
static void acquire(int16_t *samples, int u, int v) {
    for (int s = 0; s < SAMPLES; ++s) samples[s] = (int16_t)(8000 * (pulse(s - 60) + 0.4 * pulse(s - 260 - u * 2 - v)));
}

int main(int argc, char **argv) {
    if (argc != 3) return fprintf(stderr, "用法：quickstart <示例目录> <输出文件>\n"), 2;
    uss_scan_options scan = {.struct_size = sizeof scan, .compression = USS_COMPRESS_LZ4};
    scan.public_json = read_text(argv[1], "quickstart.public.json", &scan.public_len);
    scan.pattern_json = read_text(argv[1], "quickstart.pattern.json", &scan.pattern_len);

    uss_writer *writer = NULL;
    uint32_t index = 0;
    remove(argv[2]);
    check(uss_core_writer_create(argv[2], NULL, &writer), "新建");
    check(uss_core_writer_begin_scan(writer, &scan, &index), "开始 Scan");
    for (int row = 0; row < ROWS; ++row) {
        static int16_t waves[WIDTH][SAMPLES];
        int64_t time[WIDTH];
        int32_t cell[WIDTH][2];
        for (int i = 0; i < WIDTH; ++i) {
            acquire(waves[i], i, row);
            time[i] = (int64_t)(row * WIDTH + i) * 500000;
            cell[i][0] = i, cell[i][1] = row;
        }
        const uss_input groups[] = {{waves, sizeof waves, NULL, 0}};
        const uss_input columns[] = {{time, sizeof time, NULL, 0}, {cell, sizeof cell, NULL, 0}};
        const uss_batch batch = {.struct_size = sizeof batch, .group_count = 1, .column_count = 2, .frame_count = WIDTH, .groups = groups, .columns = columns};
        check(uss_core_writer_append(writer, &batch), "追加");                  /* 已接收，原始数据先别丢 */
        if (row % 10 == 9) check(uss_core_writer_flush(writer), "刷新"); /* 返回即已落盘 */
    }
    check(uss_core_writer_complete_scan(writer, USS_END_NORMAL, 0), "完成 Scan");
    check(uss_core_writer_seal(writer), "封存");
    check(uss_core_writer_close(writer), "关闭");

    uss_report *report = NULL;
    check(uss_core_verify_file(argv[2], NULL, &report), "核验");
    const int passed = uss_core_report_passed(report);
    uss_core_report_free(report);

    uss_reader *reader = NULL;
    check(uss_core_reader_open(argv[2], USS_OPEN_SEALED_ONLY, &reader), "打开");
    const int32_t at[3] = {12, 7, 0};
    uss_cell_hit hit = {0};
    uint64_t hits = 0;
    check(uss_core_reader_query_cells(reader, index, at, at, &hit, 1, &hits), "按网格查找");
    int16_t wave[SAMPLES], expected[SAMPLES];
    const uss_wave_request request = {.struct_size = sizeof request, .scan = index, .frame_start = hit.frame, .frame_count = 1, .stream_count = 1, .sample_count = SAMPLES};
    check(uss_core_reader_read_waves(reader, &request, wave, sizeof wave, NULL, 0), "读取波形");
    uss_core_reader_close(reader);
    acquire(expected, 12, 7);
    const int same = hits == 1 && !memcmp(wave, expected, sizeof wave);
    printf("库 %s：核验%s，网格 (12, 7) 对应第 %llu 帧，波形%s\n", uss_core_version(), passed ? "通过" : "不通过", (unsigned long long)hit.frame, same ? "逐位相同" : "不一致");
    return passed && same ? 0 : 1;
}

/*
 * uss_core.h：超声数据存储 SDK 底层引擎的 C11 接口。
 *
 * 约定：
 * - 返回 USS_OK 才算成功；失败时用 uss_core_last_error() 取本线程的说明文字。
 * - 路径与 JSON 一律为 UTF-8。长度、偏移和帧号一律为 64 位。
 * - 选项与输出结构以 struct_size 开头，调用方填 sizeof，与库不一致就报错，用来发现头文件和库不配套；
 *   保留字段填 0；不认识的 flags 位会被拒绝。
 * - 同一个句柄不能被多个线程同时使用；不同句柄之间没有共享状态。
 * - 写入接口返回后不再使用调用方的输入缓冲，但“返回”不等于“已保存”，
 *   能否释放原始数据以 uss_writer_progress.committed_frames 为准。
 */
#ifndef USS_CORE_H
#define USS_CORE_H

#include <stdint.h>

#if defined(_WIN32)
#  if defined(USS_BUILD_SHARED)
#    define USS_API __declspec(dllexport)
#  elif defined(USS_STATIC)
#    define USS_API
#  else
#    define USS_API __declspec(dllimport)
#  endif
#else
#  define USS_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef int32_t uss_status;

enum {
    USS_OK = 0,
    /* 1xx：参数与状态 */
    USS_ERR_INVALID_ARGUMENT = 100,
    USS_ERR_UNSUPPORTED_FLAG = 101,
    USS_ERR_INVALID_STATE = 102,
    USS_ERR_INVALID_DEFINITION = 103,
    USS_ERR_NOT_FOUND = 104,
    USS_ERR_OUT_OF_MEMORY = 105,
    USS_ERR_CANCELLED = 106,
    USS_ERR_INTERNAL = 199,
    /* 2xx：范围与容量 */
    USS_ERR_OUT_OF_RANGE = 200,
    USS_ERR_BUFFER_TOO_SMALL = 201,
    USS_ERR_EXCEEDS_STAGING_BUDGET = 202,
    /* 3xx：文件与锁 */
    USS_ERR_IO = 300,
    USS_ERR_ALREADY_EXISTS = 301,
    USS_ERR_LOCKED = 302,
    USS_ERR_NO_SPACE = 303,
    USS_ERR_FILE_NOT_FOUND = 304,
    /* 4xx：格式与支持范围 */
    USS_ERR_UNSUPPORTED_VERSION = 400,
    USS_ERR_UNSUPPORTED_FEATURE = 401,
    USS_ERR_UNSUPPORTED_PATTERN = 402,
    USS_ERR_NOT_SEALED = 403,
    USS_ERR_SIDECAR_MISMATCH = 404,
    /* 5xx：损坏 */
    USS_ERR_CORRUPT_HEADER = 500,
    USS_ERR_CORRUPT_DIRECTORY = 501,
    USS_ERR_CORRUPT_DATA = 502
};

typedef enum uss_dtype {
    USS_I8 = 1, USS_U8, USS_I16, USS_U16, USS_I32, USS_U32, USS_I64, USS_U64, USS_F32, USS_F64
} uss_dtype;

USS_API const char *uss_core_version(void);
USS_API const char *uss_core_error_name(uss_status status);
/* 本线程最近一次失败的说明；没有失败时为空串。下一次调用本库前有效。 */
USS_API const char *uss_core_last_error(void);

/* ---------------------------------------------------------------- 写入 */

typedef struct uss_writer uss_writer;

typedef struct uss_writer_options {
    uint32_t struct_size;
    uint32_t flags;                  /* 目前须为 0 */
    const char *container_meta_json; /* NULL 表示空对象 */
    uint64_t container_meta_len;
    uint8_t file_uuid[16];           /* 全 0 表示由库生成 */
} uss_writer_options;

/* 新建采集文件并取得写者锁。目标已存在时返回 USS_ERR_ALREADY_EXISTS，不覆盖。 */
USS_API uss_status uss_core_writer_create(const char *path, const uss_writer_options *options, uss_writer **out);

/*
 * 新建旁路文件，用来保存主文件的派生图。source_path 可以是正在写入或已封存的主文件，在关闭写者之前一直打开。
 * 身份从中读取；新建或封存旁路时主文件已封存，就另绑定其内容指纹，见 uss_file_info.binds_source_content。
 * 返回的写者只接受 add_raster、flush 和封存。来源 Scan 须已完成。
 */
USS_API uss_status uss_core_sidecar_create(const char *path, const char *source_path, const uss_writer_options *options, uss_writer **out);

/* 声明检测区域、拼接组，JSON 见 WIRE_FORMAT 第 4 节；随下一次提交生效。只能在没有活动 Scan 时调用。 */
USS_API uss_status uss_core_writer_add_region(uss_writer *writer, const char *json, uint64_t len, uint32_t *out_index);
USS_API uss_status uss_core_writer_add_scan_group(uss_writer *writer, const char *json, uint64_t len, uint32_t *out_index);

typedef enum uss_compression { USS_COMPRESS_LZ4 = 0, USS_COMPRESS_ZSTD = 1, USS_COMPRESS_NONE = 2 } uss_compression;

enum {
    /* 标为缺失的槽位若带有非零样本则拒绝整批，用来发现上游的位图错误。 */
    USS_SCAN_STRICT_MISSING = 1u << 0
};

typedef struct uss_scan_options {
    uint32_t struct_size;
    uint32_t flags;
    const char *public_json;  /* 公共定义，见 WIRE_FORMAT 5.1 */
    uint64_t public_len;
    const char *pattern_json; /* 专属定义 */
    uint64_t pattern_len;
    uint32_t compression;     /* uss_compression */
    uint32_t subchunk_bytes;  /* 以下均为 0 时取默认值；只影响物理布局 */
    uint32_t shard_bytes;
    uint32_t stream_tile;
    uint32_t zone_frames;
} uss_scan_options;

USS_API uss_status uss_core_writer_begin_scan(uss_writer *writer, const uss_scan_options *options, uint32_t *out_scan_index);

/*
 * 一组输入。valid 为 NULL 表示全部有值；否则每帧 ceil(格数/32) 个 uint32，低位在前，多余高位须为 0。
 * 波形排列为 [帧][流][样本]，列为 [帧][格][分量]。
 */
typedef struct uss_input {
    const void *data;
    uint64_t data_len;
    const uint32_t *valid;
    uint64_t valid_len; /* 字节 */
} uss_input;

typedef struct uss_batch {
    uint32_t struct_size;
    uint32_t group_count;    /* 须等于定义的组数 */
    uint32_t column_count;   /* 须等于定义的列数 */
    uint32_t reserved;
    uint64_t frame_count;
    const uss_input *groups;
    const uss_input *columns;
} uss_batch;

/* 整批先校验再接收；任一不合格则一帧也不接收。成功只表示已接收，见 uss_core_writer_flush。 */
USS_API uss_status uss_core_writer_append(uss_writer *writer, const uss_batch *batch);

/* 发布此前接收的全部帧。成功返回后，进程崩溃、系统崩溃或掉电都能恢复到此处。 */
USS_API uss_status uss_core_writer_flush(uss_writer *writer);

/*
 * 写入一张派生图并提交，成功返回即已落盘。planes 与定义逐项对应，排列为 [行][列][分量]，valid 须为 NULL。
 * 状态不是“有效”的数值按 0 保存。
 */
USS_API uss_status uss_core_writer_add_raster(uss_writer *writer, const char *json, uint64_t len, const uss_input *planes,
                                              uint32_t plane_count, uint32_t compression, uint32_t *out_index);

typedef enum uss_end_status {
    USS_END_IN_PROGRESS = 0, USS_END_NORMAL = 1, USS_END_USER_STOP = 2, USS_END_FAULT = 3, USS_END_CANCELLED_EMPTY = 4
} uss_end_status;

USS_API uss_status uss_core_writer_complete_scan(uss_writer *writer, uint32_t end_status, int32_t reason_code);
USS_API uss_status uss_core_writer_cancel_empty_scan(uss_writer *writer, int32_t reason_code);
USS_API uss_status uss_core_writer_seal(uss_writer *writer);
/* 写错误之后尽力把已提交部分封存为只读成果；不追加数据，因此磁盘写满时仍可能成功。 */
USS_API uss_status uss_core_writer_seal_with_failure(uss_writer *writer, int32_t failure_code);

typedef enum uss_writer_state {
    USS_WRITER_IDLE = 0, USS_WRITER_SCANNING = 1, USS_WRITER_FAILED = 2, USS_WRITER_SEALED = 3
} uss_writer_state;

typedef enum uss_publish_state {
    USS_PUBLISH_DONE = 0,          /* 最近一次发布已完成 */
    USS_PUBLISH_NOT_PUBLISHED = 1, /* 最近一次发布确定没有发生 */
    /*
     * 写头部或其后的同步报错，不知道有没有落盘。关闭写者后调用 uss_core_repair_seal，成功后重开核实帧数。
     * 补封存之前只读重开看到的内容可能只在系统缓存里，不能据此释放原始数据。
     */
    USS_PUBLISH_UNKNOWN = 2
} uss_publish_state;

typedef struct uss_writer_progress {
    uint32_t struct_size;
    uint32_t state;            /* uss_writer_state */
    uint32_t publish;          /* uss_publish_state */
    int32_t scan_index;        /* 最近一个 Scan，没有则为 -1 */
    uint64_t accepted_frames;  /* 该 Scan 已接收的帧数 */
    uint64_t committed_frames; /* 该 Scan 已确认发布的帧数，之前的原始数据可以释放 */
    uint64_t commit_seq;
} uss_writer_progress;

/* 任何状态下都可调用，包括写失败之后。 */
USS_API uss_status uss_core_writer_progress(const uss_writer *writer, uss_writer_progress *out);

/*
 * 关闭底层文件并释放写者句柄与锁。没有封存的文件保持原样，可用只读恢复打开。
 * 无论关闭底层文件是否报错，writer 句柄都会被销毁，调用方不得再次使用或重复关闭；writer 为 NULL 时返回 USS_OK。
 */
USS_API uss_status uss_core_writer_close(uss_writer *writer);

/* ---------------------------------------------------------------- 读取 */

typedef struct uss_reader uss_reader;

typedef enum uss_open_intent {
    USS_OPEN_SEALED_ONLY = 0,     /* 只接受已封存文件 */
    USS_OPEN_LIVE_READ = 1,       /* 另接受正在写入的文件，配合 refresh */
    USS_OPEN_RECOVER_READONLY = 2 /* 另接受崩溃后未封存的文件，只读诊断 */
} uss_open_intent;

USS_API uss_status uss_core_reader_open(const char *path, uint32_t intent, uss_reader **out);
/* 换到最新提交；失败时原视图不变。changed 可为 NULL。 */
USS_API uss_status uss_core_reader_refresh(uss_reader *reader, int32_t *changed);
USS_API void uss_core_reader_close(uss_reader *reader);

typedef struct uss_file_info {
    uint32_t struct_size;
    uint32_t lifecycle; /* 0 写入中，1 已封存，2 带失败标记封存 */
    uint32_t file_role;
    int32_t failure_code;
    uint8_t file_uuid[16];
    uint8_t source_file_uuid[16];
    uint64_t commit_seq;
    uint64_t committed_file_size;
    uint64_t root_xxh3;
    int64_t created_utc_ns;
    int64_t committed_utc_ns;
    uint32_t region_count;
    uint32_t scan_group_count;
    uint32_t scan_count; /* 含已取消 */
    uint32_t completed_scan_count;
    int32_t active_scan;
    uint32_t raster_count;
    uint32_t binds_source_content; /* 旁路是否绑定了主文件封存后的内容；0 表示只按文件标识配对 */
    uint32_t format_major;         /* 文件格式的版本 */
    uint32_t format_minor;
    char writer_version[32];       /* 最近一次提交所用的库，以 0 结尾，仅供查看 */
} uss_file_info;

USS_API uss_status uss_core_reader_file_info(uss_reader *reader, uss_file_info *out);

typedef enum uss_pattern_check {
    USS_PATTERN_NOT_CHECKED = 0, /* 本库不认识该采集类型，专属校验没有执行 */
    USS_PATTERN_VALID = 1,
    USS_PATTERN_INVALID = 2      /* 专属定义不成立；波形和列仍可读取 */
} uss_pattern_check;

typedef struct uss_scan_info {
    uint32_t struct_size;
    uint32_t storage_state; /* 0 活动，1 完成，2 已取消 */
    uint32_t end_status;
    int32_t end_reason_code;
    uint64_t frame_count;
    uint32_t event_count;
    uint32_t group_count;
    uint32_t stream_count; /* 全部组之和 */
    uint32_t column_count;
    uint32_t pattern_check; /* uss_pattern_check */
} uss_scan_info;

USS_API uss_status uss_core_reader_scan_info(uss_reader *reader, uint32_t scan, uss_scan_info *out);

typedef struct uss_group_info {
    uint32_t struct_size;
    uint32_t dtype;
    uint32_t element_size;
    uint32_t stream_count;
    uint32_t first_stream; /* 本组第 0 路的全局流号 */
    uint32_t sample_count;
} uss_group_info;

USS_API uss_status uss_core_reader_group_info(uss_reader *reader, uint32_t scan, uint32_t group, uss_group_info *out);

typedef enum uss_scope { USS_SCOPE_FRAME = 0, USS_SCOPE_EVENT = 1, USS_SCOPE_STREAM = 2 } uss_scope;

typedef struct uss_column_info {
    uint32_t struct_size;
    uint32_t dtype;
    uint32_t element_size;
    uint32_t components;
    uint32_t scope;
    uint32_t slot_count; /* 每帧格数 */
    uint32_t nullable;
    char name[64];
    char role[32];
} uss_column_info;

USS_API uss_status uss_core_reader_column_info(uss_reader *reader, uint32_t scan, uint32_t column, uss_column_info *out);
USS_API uss_status uss_core_reader_find_column(uss_reader *reader, uint32_t scan, const char *name, uint32_t *out_column);

typedef enum uss_json_kind {
    USS_JSON_CONTAINER_META = 0, USS_JSON_SCAN_PUBLIC = 1, USS_JSON_SCAN_PATTERN = 2,
    USS_JSON_REGION = 3, USS_JSON_SCAN_GROUP = 4, USS_JSON_RASTER = 5
} uss_json_kind;

/* 导出原样保存的 JSON，结果不以 0 结尾。buffer 为 NULL 时只返回长度。 */
USS_API uss_status uss_core_reader_json(uss_reader *reader, uint32_t kind, uint32_t index, char *buffer, uint64_t capacity, uint64_t *out_len);

enum {
    /* 允许边解码边写目标。出错时目标可能已被部分改写，整次结果作废。 */
    USS_READ_STREAMING_NO_ROLLBACK = 1u << 0
};

typedef struct uss_wave_request {
    uint32_t struct_size;
    uint32_t flags;
    uint32_t scan;
    uint32_t group;
    const uint64_t *frame_indices; /* 非 NULL 时读离散帧，保持顺序和重复；否则读 [frame_start, +frame_count) */
    uint64_t frame_start;
    uint64_t frame_count;
    uint32_t stream_start;
    uint32_t stream_count;
    uint32_t sample_start;
    uint32_t sample_count;
    uint64_t staging_budget;       /* 本次调用可用的暂存字节数，0 取默认 128 MiB */
} uss_wave_request;

/*
 * 目标排列为 [请求帧][所选流][所选样本]。valid 可为 NULL；否则每个请求帧给出整组的位图行，流号不重新编号。
 * 默认在写目标之前完成全部读取、校验和解码，失败时目标逐字节不变。
 */
USS_API uss_status uss_core_reader_read_waves(uss_reader *reader, const uss_wave_request *request,
                                              void *data, uint64_t data_len, uint32_t *valid, uint64_t valid_len);

/* 读取一列的连续帧，排列为 [帧][格][分量]。失败时目标不变。 */
USS_API uss_status uss_core_reader_read_column(uss_reader *reader, uint32_t scan, uint32_t column,
                                               uint64_t frame_start, uint64_t frame_count,
                                               void *data, uint64_t data_len, uint32_t *valid, uint64_t valid_len);

typedef struct uss_cell_hit {
    uint64_t frame;
    uint32_t slot; /* 按流记录的网格为全局流号，按帧记录的为 0 */
    uint32_t reserved;
} uss_cell_hit;

/*
 * 找出网格坐标落在闭区间 [cell_min, cell_max] 内的全部记录，按帧、流升序。
 * 未用分量填 0。hits 为 NULL 时只返回数量；容量不足时不写 hits，并返回所需数量。
 */
USS_API uss_status uss_core_reader_query_cells(uss_reader *reader, uint32_t scan, const int32_t cell_min[3], const int32_t cell_max[3],
                                               uss_cell_hit *hits, uint64_t capacity, uint64_t *out_count);

/* ---------------------------------------------------------------- 派生图 */

/* 核对旁路属于这个主文件；不符时返回 USS_ERR_SIDECAR_MISMATCH。 */
USS_API uss_status uss_core_reader_match_sidecar(uss_reader *main_file, uss_reader *sidecar);

typedef struct uss_raster_info {
    uint32_t struct_size;
    uint32_t plane_count;
    uint32_t height;
    uint32_t width; /* 点集为 1 */
    uint32_t tile_height;
    uint32_t tile_width;
} uss_raster_info;

USS_API uss_status uss_core_reader_raster_info(uss_reader *reader, uint32_t raster, uss_raster_info *out);
USS_API uss_status uss_core_reader_find_raster(uss_reader *reader, const char *raster_id, uint32_t *out_index);

typedef struct uss_plane_info {
    uint32_t struct_size;
    uint32_t dtype;
    uint32_t element_size;
    uint32_t components;
    int32_t of; /* 只适用于哪个数值平面，-1 表示全部 */
    char name[64];
    char role[32];
} uss_plane_info;

USS_API uss_status uss_core_reader_plane_info(uss_reader *reader, uint32_t raster, uint32_t plane, uss_plane_info *out);

/* 读取平面的一个矩形，排列为 [行][列][分量]。失败时目标不变。 */
USS_API uss_status uss_core_reader_read_plane(uss_reader *reader, uint32_t raster, uint32_t plane, uint32_t row_start, uint32_t row_count,
                                              uint32_t col_start, uint32_t col_count, void *data, uint64_t data_len);

/* ---------------------------------------------------------------- 核验与补封存 */

typedef struct uss_report uss_report;

enum {
    USS_VERIFY_STRUCTURE_ONLY = 1u << 0 /* 只核对目录、定义和各头段，不读波形与列数据 */
};

/*
 * 核验进度：已核对与应核对的字节数。返回非 0 则取消，核验随即以 USS_ERR_CANCELLED 结束。
 * 在调用核验的线程上执行，开始和结束时各一次，其间约每 50 毫秒一次；不得抛出异常或跳出。
 */
typedef int32_t (*uss_progress_fn)(void *user, uint64_t done, uint64_t total);

typedef struct uss_verify_options {
    uint32_t struct_size;
    uint32_t flags;
    uint32_t intent;          /* uss_open_intent */
    uint32_t reserved;
    uss_progress_fn progress; /* 可为 NULL */
    void *progress_user;
} uss_verify_options;

/*
 * 逐项核对所选提交，发现损坏时继续检查其他 Scan，结果写入报告。options 为 NULL 时完整核验已封存的文件。
 * 返回 USS_OK 表示核验已执行，是否通过看 uss_core_report_passed。磁盘读取出错或内存不足时核验中止并返回
 * 相应的错误，不生成报告：这时还不知道文件是否完好。
 */
USS_API uss_status uss_core_verify_file(const char *path, const uss_verify_options *options, uss_report **out);
USS_API int32_t uss_core_report_passed(const uss_report *report);
/* 报告全文，UTF-8 JSON，以 0 结尾，在释放报告前有效。 */
USS_API const char *uss_core_report_json(const uss_report *report);
USS_API void uss_core_report_free(uss_report *report);

/*
 * 为崩溃后没有写者的未封存文件补上带失败标记的封存，并保证头部已落盘。
 * 已封存的文件保持原来的封存状态，只重写头部、补齐备用槽；因此失败后可以重复调用。只修改文件头部。
 */
USS_API uss_status uss_core_repair_seal(const char *path, int32_t failure_code);

#ifdef __cplusplus
}
#endif

#endif

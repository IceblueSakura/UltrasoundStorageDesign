#include "wire.hpp"

#include <algorithm>
#include <chrono>
#include <thread>

namespace uss {
namespace {
constexpr char kMagic[8] = {'U', 'S', 'S', 'F', '0', '0', '0', '1'};
constexpr u32 kRecordMagic = 0x52535355;
constexpr u64 kSupportedFeatures = 0;

std::optional<Slot> decode_slot(const u8 *p, u64 index) {
    if (std::memcmp(p, kMagic, 8) != 0 || load<u64>(p + 248) != xxh3({p, 248})) return std::nullopt;
    Slot s;
    s.format_major = load<u16>(p + 8);
    s.format_minor = load<u16>(p + 10);
    s.file_role = p[12];
    s.lifecycle = p[13];
    s.commit_seq = load<u64>(p + 16);
    std::memcpy(s.file_uuid.data(), p + 24, 16);
    std::memcpy(s.source_file_uuid.data(), p + 40, 16);
    s.required_features = load<u64>(p + 56);
    s.optional_features = load<u64>(p + 64);
    s.committed_file_size = load<u64>(p + 72);
    s.root_offset = load<u64>(p + 80);
    s.root_xxh3 = load<u64>(p + 88);
    s.source_root_xxh3 = load<u64>(p + 96);
    s.created_utc_ns = load<i64>(p + 104);
    s.committed_utc_ns = load<i64>(p + 112);
    s.failure_code = load<i32>(p + 120);
    std::memcpy(s.writer_version.data(), p + 128, 32);
    if (s.commit_seq == 0 || (s.commit_seq - 1) % 2 != index) return std::nullopt;
    return s;
}
} // namespace

std::array<u8, kSlotSize> Slot::encode() const {
    std::array<u8, kSlotSize> b{};
    Put(b.data()).bytes(kMagic, 8)(format_major)(format_minor)(file_role)(lifecycle)(u16(0))(commit_seq)
        .bytes(file_uuid.data(), 16).bytes(source_file_uuid.data(), 16)(required_features)(optional_features)
        (committed_file_size)(root_offset)(root_xxh3)(source_root_xxh3)(created_utc_ns)(committed_utc_ns)(failure_code)(u32(0))
        .bytes(writer_version.data(), 32);
    store<u64>(b.data() + 248, xxh3({b.data(), 248}));
    return b;
}

Slot read_authoritative_slot(const File &file, bool live, std::optional<Slot> *other) {
#if defined(USS_FUZZING)
    const int attempts = 1; // 没有写入者，不必等
    (void)live;
#else
    const int attempts = live ? 8 : 1;
#endif
    for (int i = 0; i < attempts; ++i) {
        if (i) std::this_thread::sleep_for(std::chrono::milliseconds(i));
        // 先读槽再取长度：提交前数据已写入，长度只会更大。
        std::array<u8, kHeaderSize> raw;
        if (file.size() < kHeaderSize) fail(USS_ERR_CORRUPT_HEADER, "文件短于固定头部，不是可识别的 USS 文件");
        file.read_exact(0, raw.data(), raw.size());
        auto a = decode_slot(raw.data(), 0), b = decode_slot(raw.data() + kSlotSize, 1);
        if (!a && !b) continue;
        if (a && b && a->file_uuid != b->file_uuid) fail(USS_ERR_CORRUPT_HEADER, "两个头部槽属于不同的文件");
        const bool first = a && (!b || a->commit_seq > b->commit_seq);
        const Slot s = first ? *a : *b;
        if (other) *other = first ? b : a;
        if (s.format_major != kFormatMajor || s.format_minor != kFormatMinor) {
            auto name = [](u16 major, u16 minor) { return std::to_string(major) + "." + std::to_string(minor); };
            fail(USS_ERR_UNSUPPORTED_VERSION, "文件格式是 " + name(s.format_major, s.format_minor) + "，本库只支持 " + name(kFormatMajor, kFormatMinor));
        }
        if (s.required_features & ~kSupportedFeatures) fail(USS_ERR_UNSUPPORTED_FEATURE, "文件使用了本库不认识的必要能力");
        if (s.file_role != 1 && s.file_role != 2) fail(USS_ERR_CORRUPT_HEADER, "文件角色不合法");
        if (s.lifecycle > kSealedWithFailure) fail(USS_ERR_CORRUPT_HEADER, "生命周期状态不合法");
        if (s.committed_file_size > file.size()) fail(USS_ERR_CORRUPT_HEADER, "文件被截断：已提交的内容比现有文件长");
        if ((s.file_role == 2) == (s.source_file_uuid == Uuid{})) fail(USS_ERR_CORRUPT_HEADER, "旁路应声明主文件，主文件不应声明");
        if (s.failure_code && s.lifecycle != kSealedWithFailure) fail(USS_ERR_CORRUPT_HEADER, "没有按失败封存，却带有错误码");
        return s;
    }
    fail(USS_ERR_CORRUPT_HEADER, "两个头部槽都不可用");
}

std::array<u8, kEnvelopeSize> Envelope::encode() {
    std::array<u8, kEnvelopeSize> b{};
    Put(b.data())(kRecordMagic)(type)(flags)(payload_len)(payload_xxh3);
    header_xxh3 = xxh3({b.data(), 24});
    store(b.data() + 24, header_xxh3);
    return b;
}
Envelope Envelope::decode(ByteView b, uss_status err) {
    if (b.size() < kEnvelopeSize || load<u32>(b.data()) != kRecordMagic || load<u64>(b.data() + 24) != xxh3(b.first(24)))
        fail(err, "对象信封损坏");
    Envelope e;
    e.type = load<u16>(b.data() + 4);
    e.flags = load<u16>(b.data() + 6);
    e.payload_len = load<u64>(b.data() + 8);
    e.payload_xxh3 = load<u64>(b.data() + 16);
    e.header_xxh3 = load<u64>(b.data() + 24);
    return e;
}

std::array<u8, kDetailSize> ScanDetail::encode() const {
    std::array<u8, kDetailSize> d{};
    Put(d.data())(n_frames)(storage_state)(end_status)(u16(0))(end_reason_code);
    return d;
}
ScanDetail ScanDetail::decode(const std::array<u8, kDetailSize> &d) {
    ScanDetail s;
    s.n_frames = load<u64>(d.data());
    s.storage_state = d[8];
    s.end_status = d[9];
    s.end_reason_code = load<i32>(d.data() + 12);
    const bool ok = (s.storage_state == kScanActive && s.end_status == USS_END_IN_PROGRESS) ||
                    (s.storage_state == kScanCompleted && s.n_frames > 0 && s.end_status >= USS_END_NORMAL && s.end_status <= USS_END_FAULT) ||
                    (s.storage_state == kScanCancelled && s.n_frames == 0 && s.end_status == USS_END_CANCELLED_EMPTY);
    if (!ok) fail(USS_ERR_CORRUPT_DIRECTORY, "Scan 状态、结束原因与帧数互相矛盾");
    return s;
}

std::array<u8, kDetailSize> BlockDetail::encode() const {
    std::array<u8, kDetailSize> d{};
    Put p(d.data());
    p(frame_count)(head_len)(head_xxh3)(flags)(u32(0))(time_min)(time_max);
    for (auto &a : {cell_min, cell_max}) p.bytes(a.data(), 12);
    for (auto &a : {xyz_min, xyz_max}) p.bytes(a.data(), 12);
    return d;
}
BlockDetail BlockDetail::decode(const std::array<u8, kDetailSize> &d) {
    BlockDetail b;
    const u8 *p = d.data();
    b.frame_count = load<u32>(p);
    b.head_len = load<u32>(p + 4);
    b.head_xxh3 = load<u64>(p + 8);
    b.flags = load<u32>(p + 16);
    b.time_min = load<i64>(p + 24);
    b.time_max = load<i64>(p + 32);
    std::memcpy(b.cell_min.data(), p + 40, 12);
    std::memcpy(b.cell_max.data(), p + 52, 12);
    std::memcpy(b.xyz_min.data(), p + 64, 12);
    std::memcpy(b.xyz_max.data(), p + 76, 12);
    return b;
}

std::array<u8, kRootPayload> Root::encode() const {
    std::array<u8, kRootPayload> b{};
    Put(b.data()).bytes(file_uuid.data(), 16)(root_seq)(page_offset)(page_xxh3)(container_meta_offset)(container_meta_header_xxh3)
        (entry_count)(n_regions)(n_scan_groups)(n_scans)(n_scans_completed)(active_scan)(n_rasters);
    return b;
}
Root Root::decode(ByteView b) {
    if (b.size() != kRootPayload) fail(USS_ERR_CORRUPT_DIRECTORY, "目录根长度不符");
    Root r;
    const u8 *p = b.data();
    std::memcpy(r.file_uuid.data(), p, 16);
    r.root_seq = load<u64>(p + 16);
    r.page_offset = load<u64>(p + 24);
    r.page_xxh3 = load<u64>(p + 32);
    r.container_meta_offset = load<u64>(p + 40);
    r.container_meta_header_xxh3 = load<u64>(p + 48);
    r.entry_count = load<u64>(p + 56);
    r.n_regions = load<u32>(p + 64);
    r.n_scan_groups = load<u32>(p + 68);
    r.n_scans = load<u32>(p + 72);
    r.n_scans_completed = load<u32>(p + 76);
    r.active_scan = load<i32>(p + 80);
    r.n_rasters = load<u32>(p + 84);
    if ((r.page_offset == 0) != (r.entry_count == 0)) fail(USS_ERR_CORRUPT_DIRECTORY, "目录根的页引用与条目数矛盾");
    if (r.active_scan < -1 || (r.active_scan >= 0 && u32(r.active_scan) >= r.n_scans) || r.n_scans_completed > r.n_scans)
        fail(USS_ERR_CORRUPT_DIRECTORY, "目录根的 Scan 计数矛盾");
    return r;
}

} // namespace uss

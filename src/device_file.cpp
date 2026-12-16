// 本文件实现当前项目第一版的设备文件操作。
//
// 相关文件知识：
// 1. Linux 使用文件描述符 int 表示一个已经打开的文件。
//    open() 成功后返回非负文件描述符，失败返回 -1。
// 2. O_CREAT 表示文件不存在时创建文件，O_APPEND 表示每次写入前定位到文件末尾。
//    本项目假设一个设备只有一个写入者，因此第一版使用 O_APPEND 即可。
// 3. write() 返回实际写入的字节数，不保证一次写完全部数据。
//    因此 append() 必须循环处理短写。
// 4. 如果 write() 被信号中断并返回 EINTR，可以重试剩余数据。
//    如果已经写入部分数据后发生其他错误，文件中可能保留完整记录前缀，
//    不能无条件重试整批数据，否则可能造成重复记录。
// 5. write() 成功只代表数据交给了内核，不等于数据已经持久化到物理磁盘。
//    本版本暂不调用 fsync()，持久化策略将在后续单独设计。
// 6. fstat() 可以通过文件描述符获取文件大小，pread() 可以从指定偏移读取数据，
//    不会改变文件的共享偏移，因此适合实现 read_all()。
// 7. 打开文件后会检查 file_size % 16；如果存在残尾，
//    使用 ftruncate() 删除最后一个不完整记录的字节。
// 8. 取模恢复只能识别长度不完整，不能识别完整长度记录内部的数据损坏。
// 9. 稀疏索引只保存在内存中，启动时根据文件内容重新建立。
//    每隔 kSparseIndexStride 条记录保存一个时间戳和文件偏移。
// 10. 查询先用索引定位一个安全的起始偏移，再顺序扫描候选记录。

// 引入 DeviceFile 的公共声明。
#include "tsdb/device_file.h"

// 引入单条记录解码函数，用于顺序扫描文件内容。
#include "tsdb/codec.h"

// 提供 std::lower_bound。
#include <algorithm>
// 提供 errno 和 EINTR。
#include <cerrno>
// 提供 std::move。
#include <utility>
// 提供 open() 以及 O_* 文件打开标志。
#include <fcntl.h>
// 提供 fstat() 和 struct stat。
#include <sys/stat.h>
// 提供 close()、pread() 和 write()。
#include <unistd.h>

// 将实现放入 tsdb 命名空间。
namespace tsdb {

// 查询时一次读取的连续字节块大小。
// 该值是 16 字节记录大小的整数倍，避免一条记录跨越块边界。
constexpr std::size_t kQueryReadChunkSize = 1024 * 1024;

// 打开或创建一个设备文件。
DeviceFile::DeviceFile(const std::string& path)
    // 先保存路径，再将文件描述符初始化为无效值。
    : path_(path),
      fd_(-1),
      sparse_index_(),
      index_valid_(false) {
    // 以读写、创建、追加和执行时关闭的方式打开文件。
    // 0644 只在文件新建时作为初始权限使用。
    fd_ = ::open(
        path_.c_str(),
        O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC,
        0644
    );

    // 文件打开成功后立即执行尾部恢复。
    // 如果恢复失败，将文件描述符关闭，让 is_open() 返回 false。
    if (fd_ != -1 &&
        (!recover_tail() || !rebuild_index())) {
        (void)::close(fd_);
        fd_ = -1;
    }
}

// 释放 DeviceFile 持有的文件描述符。
DeviceFile::~DeviceFile() {
    // 只有打开成功的文件描述符才需要关闭。
    if (fd_ != -1) {
        // 析构函数无法向调用者返回错误，因此这里释放资源即可。
        // 当前版本没有启用 fsync() 策略。
        (void)::close(fd_);
    }
}

// 移动构造函数：转移 other 的文件描述符所有权。
DeviceFile::DeviceFile(DeviceFile&& other) noexcept
    // 移动保存的路径字符串。
    : path_(std::move(other.path_)),
      // 接管 other 当前持有的文件描述符。
      fd_(other.fd_),
      // 接管 other 的内存稀疏索引。
      sparse_index_(std::move(other.sparse_index_)),
      // 接管索引有效状态。
      index_valid_(other.index_valid_) {
    // 清空 other 的文件描述符，防止析构时重复 close。
    other.fd_ = -1;
    // 清空 other 的索引有效状态，避免误认为仍然拥有有效索引。
    other.index_valid_ = false;
}

// 移动赋值函数：先释放当前资源，再接管 other 的资源。
DeviceFile& DeviceFile::operator=(DeviceFile&& other) noexcept {
    // 防止对象对自身进行移动赋值。
    if (this == &other) {
        return *this;
    }

    // 如果当前对象持有文件描述符，先释放它。
    if (fd_ != -1) {
        (void)::close(fd_);
    }

    // 接管 other 的路径和文件描述符。
    path_ = std::move(other.path_);
    fd_ = other.fd_;

    // 接管 other 的稀疏索引和有效状态。
    sparse_index_ = std::move(other.sparse_index_);
    index_valid_ = other.index_valid_;

    // 清空 other 的文件描述符所有权。
    other.fd_ = -1;
    // 清空 other 的索引有效状态。
    other.index_valid_ = false;

    // 返回当前对象，支持连续赋值表达式。
    return *this;
}

// 判断当前对象是否拥有有效文件描述符。
bool DeviceFile::is_open() const noexcept {
    // 非负文件描述符表示 open() 成功。
    return fd_ != -1;
}

// 将文件长度修复到完整记录边界。
bool DeviceFile::recover_tail() {
    // 没有有效文件描述符时无法恢复。
    if (!is_open()) {
        return false;
    }

    // 获取当前文件状态，其中包含文件字节长度。
    struct stat file_stat {};
    if (::fstat(fd_, &file_stat) == -1) {
        return false;
    }

    // 普通文件大小不应为负数。
    if (file_stat.st_size < 0) {
        return false;
    }

    // 将记录长度转换为与 off_t 相同的有符号类型进行取模。
    const off_t record_size =
        static_cast<off_t>(kEncodedRecordSize);

    // 计算文件末尾相对于完整记录边界多出的字节数。
    const off_t remainder =
        file_stat.st_size % record_size;

    // 余数为 0，说明文件已经由完整记录组成，无需修改。
    if (remainder == 0) {
        return true;
    }

    // 保留完整记录部分，删除尾部不完整记录。
    const off_t valid_size = file_stat.st_size - remainder;

    // ftruncate() 需要可写文件描述符；本类使用 O_RDWR 打开文件。
    if (::ftruncate(fd_, valid_size) == -1) {
        return false;
    }

    // 尾部恢复成功。
    return true;
}

// 从当前文件内容重建内存稀疏索引。
bool DeviceFile::rebuild_index() const {
    // 没有有效文件描述符时无法建立索引。
    if (!is_open()) {
        index_valid_ = false;
        return false;
    }

    // 读取文件快照，索引必须对应同一份文件内容。
    std::vector<std::uint8_t> file_bytes;
    if (!read_all(file_bytes)) {
        index_valid_ = false;
        return false;
    }

    // 文件长度必须由完整的定长记录组成。
    if (file_bytes.size() % kEncodedRecordSize != 0) {
        index_valid_ = false;
        return false;
    }

    // 使用临时索引，构建失败时不破坏原有索引内容。
    std::vector<IndexEntry> rebuilt_index;

    // 计算索引项数量的上界并提前分配空间。
    rebuilt_index.reserve(
        (file_bytes.size() / kEncodedRecordSize +
         kSparseIndexStride - 1) /
        kSparseIndexStride
    );

    // 遍历文件中的每条记录，按固定间隔采样索引点。
    for (
        std::size_t record_number = 0;
        record_number < file_bytes.size() / kEncodedRecordSize;
        ++record_number
    ) {
        // 不是采样位置的记录不写入索引。
        if (record_number % kSparseIndexStride != 0) {
            continue;
        }

        // 计算当前记录的字节偏移。
        const std::size_t offset =
            record_number * kEncodedRecordSize;

        // 解码索引点对应的记录，以保存其时间戳。
        Record record{};
        if (!decode_record(
                file_bytes.data() + offset,
                kEncodedRecordSize,
                record
            )) {
            index_valid_ = false;
            return false;
        }

        // 保存时间戳和文件偏移的对应关系。
        rebuilt_index.push_back(IndexEntry{
            record.timestamp_ms,
            static_cast<std::uint64_t>(offset)
        });
    }

    // 整个索引构建成功后，一次性替换旧索引。
    sparse_index_ = std::move(rebuilt_index);

    // 标记索引与当前文件内容一致。
    index_valid_ = true;

    // 报告索引构建成功。
    return true;
}

// 从指定文件偏移读取并解码一条完整记录。
bool DeviceFile::read_record_at(
    std::uint64_t file_offset,
    Record& record
) const {
    // 准备固定长度的原始记录缓冲区。
    EncodedRecord encoded_record{};

    // 记录已经读取的字节数。
    std::size_t total_read = 0;

    // 循环读取，处理 pread() 短读。
    while (total_read < encoded_record.size()) {
        // 计算本次读取的目标地址。
        std::uint8_t* destination =
            encoded_record.data() + total_read;

        // 计算本次还需要读取的字节数。
        const std::size_t remaining =
            encoded_record.size() - total_read;

        // 从记录对应的精确文件偏移读取数据。
        const ssize_t read_count = ::pread(
            fd_,
            destination,
            remaining,
            static_cast<off_t>(file_offset + total_read)
        );

        // 正数表示本次读取成功，推进读取位置。
        if (read_count > 0) {
            total_read += static_cast<std::size_t>(read_count);
            continue;
        }

        // 被信号中断时，继续读取尚未完成的部分。
        if (read_count == -1 && errno == EINTR) {
            continue;
        }

        // 提前 EOF 或其他错误都表示无法读取完整记录。
        return false;
    }

    // 只有完整读取成功后才修改输出记录。
    return decode_record(
        encoded_record.data(),
        encoded_record.size(),
        record
    );
}

// 将完整记录字节追加到文件末尾。
bool DeviceFile::append(
    const std::vector<std::uint8_t>& data
) {
    // 没有成功打开文件时不能进行写入。
    if (!is_open()) {
        return false;
    }

    // 空数据不需要调用 write()，视为成功但不改变文件内容。
    if (data.empty()) {
        return true;
    }

    // 当前存储格式要求追加数据必须由完整的 16 字节记录组成。
    if (data.size() % kEncodedRecordSize != 0) {
        return false;
    }

    // 记录已经成功写入的字节数。
    std::size_t total_written = 0;

    // 只要还有剩余数据，就继续调用 write()。
    while (total_written < data.size()) {
        // 计算本次写入的起始地址。
        const std::uint8_t* current_data =
            data.data() + total_written;

        // 计算本次还剩多少字节需要写入。
        const std::size_t remaining =
            data.size() - total_written;

        // 尝试写入剩余数据。
        const ssize_t written = ::write(
            fd_,
            current_data,
            remaining
        );

        // 正数表示本次实际写入了 written 个字节，可能小于 remaining。
        if (written > 0) {
            // 推进数据位置，下一轮从未写入的位置继续。
            total_written += static_cast<std::size_t>(written);
            continue;
        }

        // write() 被信号中断时，继续尝试写入尚未完成的部分。
        if (written == -1 && errno == EINTR) {
            continue;
        }

        // 返回 0 或其他错误都表示本次追加无法完成。
        // 此时文件中可能已经留下 total_written 字节的有效前缀。
        return false;
    }

    // 文件内容已经发生变化，旧索引不能继续直接使用。
    index_valid_ = false;

    // 尝试根据追加后的文件内容重建索引。
    // 即使索引重建失败，数据本身已经完整写入，append() 仍报告写入成功；
    // 后续 query() 会再次尝试重建索引。
    (void)rebuild_index();

    // 所有字节都已经交给内核，报告追加成功。
    return true;
}

// 校验一批 Record 的时间顺序并将其编码后追加到文件。
bool DeviceFile::append_records(
    const std::vector<Record>& records
) {
    // 没有记录时不需要读取或修改文件，视为成功。
    if (records.empty()) {
        return true;
    }

    // 没有成功打开文件时不能进行高层追加。
    if (!is_open()) {
        return false;
    }

    // 检查当前批次内部的时间戳是否非递减。
    for (std::size_t i = 1; i < records.size(); ++i) {
        // 允许相同时间戳，但不允许后面的记录早于前面的记录。
        if (records[i].timestamp_ms <
            records[i - 1].timestamp_ms) {
            return false;
        }
    }

    // 读取文件当前快照，用于获取已有数据的最后一条记录。
    std::vector<std::uint8_t> existing_bytes;
    if (!read_all(existing_bytes)) {
        return false;
    }

    // 文件应该已经在构造时完成尾部恢复，这里继续做防御性检查。
    if (existing_bytes.size() % kEncodedRecordSize != 0) {
        return false;
    }

    // 如果文件非空，需要确保新批次不会回退到旧数据之前。
    if (!existing_bytes.empty()) {
        // 保存文件最后一条记录的解码结果。
        Record last_record{};

        // 计算最后一条记录的起始偏移。
        const std::size_t last_offset =
            existing_bytes.size() - kEncodedRecordSize;

        // 解码最后一条记录。
        if (!decode_record(
                existing_bytes.data() + last_offset,
                kEncodedRecordSize,
                last_record
            )) {
            return false;
        }

        // 新批次第一条记录可以等于旧最后一条，但不能更早。
        if (records.front().timestamp_ms <
            last_record.timestamp_ms) {
            return false;
        }
    }

    // 所有顺序校验都通过后，才将记录批量编码。
    const std::vector<std::uint8_t> encoded_records =
        encode_batch(records);

    // 调用底层字节追加函数完成实际写入。
    return append(encoded_records);
}

// 读取文件在 fstat() 时刻对应的全部字节。
bool DeviceFile::read_all(
    std::vector<std::uint8_t>& data
) const {
    // 文件没有成功打开时无法读取。
    if (!is_open()) {
        return false;
    }

    // 获取当前文件状态和文件大小。
    struct stat file_stat {};
    if (::fstat(fd_, &file_stat) == -1) {
        return false;
    }

    // 普通文件大小不应为负数，遇到异常状态时拒绝继续读取。
    if (file_stat.st_size < 0) {
        return false;
    }

    // 将文件大小转换为 vector 使用的 size_t。
    const std::size_t file_size =
        static_cast<std::size_t>(file_stat.st_size);

    // 使用临时缓冲区，只有完整读取成功后才修改调用者的 data。
    std::vector<std::uint8_t> result(file_size);

    // 记录已经读取的字节数。
    std::size_t total_read = 0;

    // 循环读取直到达到 fstat() 得到的文件大小。
    while (total_read < result.size()) {
        // 计算本次读取的目标地址。
        std::uint8_t* current_data =
            result.data() + total_read;

        // 计算本次还需要读取的字节数。
        const std::size_t remaining =
            result.size() - total_read;

        // 使用 pread() 从明确偏移读取，不改变文件共享偏移。
        const ssize_t read_count = ::pread(
            fd_,
            current_data,
            remaining,
            static_cast<off_t>(total_read)
        );

        // 正数表示读取成功，推进目标位置。
        if (read_count > 0) {
            total_read += static_cast<std::size_t>(read_count);
            continue;
        }

        // 读取被信号中断时，继续读取剩余内容。
        if (read_count == -1 && errno == EINTR) {
            continue;
        }

        // 提前遇到 EOF 或其他错误，说明没有读取完整快照。
        return false;
    }

    // 完整读取成功后，将临时结果提交给调用者。
    data = std::move(result);

    // 报告读取成功。
    return true;
}

// 使用已捕获的快照定位起点，再顺序扫描半开区间 [begin_ms, end_ms)。
bool DeviceFile::query(
    const QuerySnapshot& snapshot,
    std::int64_t begin_ms,
    std::int64_t end_ms,
    std::vector<Record>& records
) const {
    // 查询区间的左端点不能大于右端点。
    if (begin_ms > end_ms) {
        return false;
    }

    // 快照末尾必须位于完整记录边界。
    if (snapshot.committed_file_end % kEncodedRecordSize != 0) {
        return false;
    }

    // 默认从文件头开始扫描，适用于空索引或最早时间范围查询。
    std::uint64_t scan_offset = 0;

    // 文件非空且存在索引时，使用索引寻找 begin_ms 附近的安全起点。
    if (!snapshot.sparse_index.empty()) {
        // 找到第一个索引时间戳不小于 begin_ms 的索引项。
        const auto first_not_less = std::lower_bound(
            snapshot.sparse_index.begin(),
            snapshot.sparse_index.end(),
            begin_ms,
            [](const IndexEntry& entry, std::int64_t timestamp) {
                return entry.timestamp_ms < timestamp;
            }
        );

        // 如果存在前一个索引项，从前一个索引项开始扫描。
        // 这样可以覆盖 begin_ms 落在两个索引点之间的记录。
        if (first_not_less != snapshot.sparse_index.begin()) {
            scan_offset = (first_not_less - 1)->file_offset;
        }
    }

    // 使用临时结果，确保失败时不修改调用者传入的 records。
    std::vector<Record> query_result;

    // 将索引定位后的连续记录区间按块读取，而不是每条记录调用一次 pread()。
    // 这样既保留索引缩小扫描范围的优势，也保留顺序读取的低系统调用开销。
    const std::uint64_t remaining_bytes =
        snapshot.committed_file_end - scan_offset;
    std::vector<std::uint8_t> read_buffer;
    read_buffer.resize(std::min<std::uint64_t>(
        remaining_bytes,
        kQueryReadChunkSize
    ));

    // 从索引起点开始分块读取到快照末尾。
    std::uint64_t current_offset = scan_offset;
    while (current_offset < snapshot.committed_file_end) {
        // 当前块不能超过快照末尾。
        const std::size_t chunk_size = static_cast<std::size_t>(
            std::min<std::uint64_t>(
                snapshot.committed_file_end - current_offset,
                kQueryReadChunkSize
            )
        );

        // 读取一个完整连续块，处理短读和 EINTR。
        std::size_t total_read = 0;
        while (total_read < chunk_size) {
            const ssize_t read_count = ::pread(
                fd_,
                read_buffer.data() + total_read,
                chunk_size - total_read,
                static_cast<off_t>(current_offset + total_read)
            );

            // 正数表示读取了一部分数据。
            if (read_count > 0) {
                total_read += static_cast<std::size_t>(read_count);
                continue;
            }

            // 被信号中断时继续读取当前块剩余数据。
            if (read_count == -1 && errno == EINTR) {
                continue;
            }

            // 提前 EOF 或其他错误表示查询失败。
            return false;
        }

        // 在内存中按定长记录解码当前块。
        for (std::size_t buffer_offset = 0;
             buffer_offset < chunk_size;
             buffer_offset += kEncodedRecordSize) {
            // 准备当前记录。
            Record record{};
            if (!decode_record(
                    read_buffer.data() + buffer_offset,
                    kEncodedRecordSize,
                    record
                )) {
                return false;
            }

            // 时间戳达到右端点时停止扫描。
            // 该提前结束依赖文件时间戳非递减。
            if (record.timestamp_ms >= end_ms) {
                current_offset = snapshot.committed_file_end;
                break;
            }

            // 只收集时间戳不早于左端点的记录。
            if (record.timestamp_ms >= begin_ms) {
                query_result.push_back(record);
            }
        }

        // 如果当前块没有提前到达 end_ms，则继续读取下一块。
        if (current_offset != snapshot.committed_file_end) {
            current_offset += chunk_size;
        }
    }

    // 整个查询成功后，一次性提交查询结果。
    records = std::move(query_result);

    // 报告查询成功。
    return true;
}

// 捕获当前文件末尾和内存索引的稳定副本。
bool DeviceFile::capture_query_snapshot(
    QuerySnapshot& snapshot
) const {
    // 没有有效文件描述符时无法创建查询快照。
    if (!is_open()) {
        return false;
    }

    // 正常情况下索引在构造和每次追加后都已经有效。
    // 如果之前发生过索引失效，则在捕获快照时尝试恢复。
    if (!index_valid_ && !rebuild_index()) {
        return false;
    }

    // 获取当前文件状态和已经提交的文件大小。
    struct stat file_stat {};
    if (::fstat(fd_, &file_stat) == -1 || file_stat.st_size < 0) {
        return false;
    }

    // 只有完整记录组成的文件才能形成有效快照。
    if (file_stat.st_size %
        static_cast<off_t>(kEncodedRecordSize) != 0) {
        return false;
    }

    // 先写入临时快照，成功后再一次性提交给调用者。
    QuerySnapshot captured_snapshot{};

    // 保存捕获时的文件末尾。
    captured_snapshot.committed_file_end =
        static_cast<std::uint64_t>(file_stat.st_size);

    // 复制当前内存索引，避免释放锁后继续访问原索引。
    captured_snapshot.sparse_index = sparse_index_;

    // 提交完整快照。
    snapshot = std::move(captured_snapshot);

    // 报告快照捕获成功。
    return true;
}

// 捕获当前状态后执行一次普通查询。//重写
bool DeviceFile::query(
    std::int64_t begin_ms,
    std::int64_t end_ms,
    std::vector<Record>& records
) const {
    // 创建本次查询使用的快照。
    QuerySnapshot snapshot;

    // 快照创建失败时，查询也失败。
    if (!capture_query_snapshot(snapshot)) {
        return false;
    }

    // 使用快照执行实际查询。
    return query(snapshot, begin_ms, end_ms, records);
}


// 结束 tsdb 命名空间。
}  // namespace tsdb

#include "proto/PacketDiagnostics.hpp"

#include "crosslink/api/Logger.hpp"
#include "proto/Jose.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace crosslink::proto::diagnostics {
namespace {

constexpr std::size_t maxPacketBytes = 8u * 1024u * 1024u;
constexpr std::size_t maxQueueBytes = 64u * 1024u * 1024u;
constexpr std::size_t maxSnapshotBytes = 16u * 1024u * 1024u;
constexpr std::size_t maxDumpBytes = 512u * 1024u * 1024u;

struct ParseFailure { std::string message; };

class Cursor {
public:
    explicit Cursor(ByteSpan bytes) : mBytes(bytes) {}
    std::size_t offset() const { return mOffset; }
    std::size_t remaining() const { return mBytes.size() - mOffset; }
    void skip(std::size_t count) {
        if (count > remaining()) fail("truncated field");
        mOffset += count;
    }
    std::uint8_t byte() {
        if (remaining() == 0) fail("missing byte");
        return static_cast<std::uint8_t>(mBytes[mOffset++]);
    }
    std::uint64_t varint(unsigned bits = 32) {
        std::uint64_t value = 0;
        const auto count = (bits + 6) / 7;
        for (unsigned i = 0; i < count; ++i) {
            const auto next = byte();
            const auto available = std::min(7u, bits - i * 7);
            if ((next & 0x7fu) >= (1u << available)) fail("varint overflow");
            value |= std::uint64_t(next & 0x7fu) << (i * 7);
            if ((next & 0x80u) == 0) return value;
        }
        fail("unterminated varint");
    }
    void string() { const auto count = varint(); skip(static_cast<std::size_t>(count)); }
    void finish() { if (remaining() != 0) fail("unexpected trailing bytes"); }
    [[noreturn]] void fail(std::string_view reason) const {
        throw ParseFailure{std::format("{} at byte {} of {}", reason, mOffset, mBytes.size())};
    }
private:
    ByteSpan mBytes;
    std::size_t mOffset{};
};

void heightmap(Cursor& cursor) {
    const auto type = cursor.byte();
    if (type > 4) cursor.fail("unknown heightmap type");
    if (cursor.byte() != 0) {
        for (unsigned row = 0; row < 16; ++row) cursor.string();
    }
}

void subChunk(Cursor& cursor) {
    cursor.byte();
    cursor.varint();
    cursor.skip(12);
    const auto count = cursor.varint();
    if (count > 4096 || count > cursor.remaining() / 10) cursor.fail("invalid subchunk entry count");
    for (std::uint64_t i = 0; i < count; ++i) {
        cursor.skip(3);
        if (cursor.byte() > 6) cursor.fail("unknown subchunk result");
        if (cursor.byte() != 0) cursor.string();
        heightmap(cursor);
        heightmap(cursor);
        if (cursor.byte() != 0) cursor.skip(8);
    }
    cursor.finish();
}

bool sensitive(ByteSpan bytes) {
    const auto header = inspect(bytes);
    if (!header) return true;
    switch (header->header.id) {
    case PacketId::Login:
    case PacketId::ServerToClientHandshake:
    case PacketId::ClientToServerHandshake:
        return true;
    default:
        return false;
    }
}

std::string digest(ByteSpan bytes) {
    const std::array parts{bytes};
    const auto hashed = jose::sha256(parts);
    if (!hashed) return "unavailable";
    std::string text;
    for (auto byte : *hashed) text += std::format("{:02x}", static_cast<unsigned char>(byte));
    return text;
}

std::string hexDump(ByteSpan bytes) {
    std::string text;
    const auto count = std::min<std::size_t>(bytes.size(), 8192);
    for (std::size_t row = 0; row < count; row += 16) {
        text += std::format("{:08x}  ", row);
        for (std::size_t i = row; i < std::min(row + 16, count); ++i) {
            text += std::format("{:02x} ", static_cast<unsigned char>(bytes[i]));
        }
        text += '\n';
    }
    if (bytes.size() > count) text += "(hex preview truncated; binary file retains captured bytes)\n";
    return text;
}

struct Snapshot {
    std::chrono::steady_clock::time_point time;
    std::string connection;
    std::string direction;
    Bytes bytes;
};

struct Job {
    std::string stage;
    std::string reason;
    std::string connection;
    std::string direction;
    std::size_t originalSize{};
    std::size_t rewrittenSize{};
    std::string hash;
    Bytes original;
    Bytes rewritten;
    bool redacted{};
    std::vector<Snapshot> recent;
    std::uint64_t coalesced{};
    std::size_t size() const {
        auto total = original.size() + rewritten.size();
        for (auto const& snapshot : recent) total += snapshot.bytes.size();
        return total;
    }
};

void writeFile(std::filesystem::path const& path, ByteSpan bytes) {
    std::ofstream file{path, std::ios::binary};
    if (!file) throw std::runtime_error("cannot open " + path.string());
    file.write(reinterpret_cast<char const*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    file.close();
    if (!file) throw std::runtime_error("cannot write " + path.string());
}

void writeText(std::filesystem::path const& path, std::string const& text) {
    writeFile(path, ByteSpan{reinterpret_cast<std::byte const*>(text.data()), text.size()});
}

class Dumps {
public:
    Dumps() {
        (void)LoggerRegistry::instance();
        mWorker = std::thread([this] { run(); });
    }
    ~Dumps() {
        {
            std::lock_guard lock{mMutex};
            mStopping = true;
        }
        mReady.notify_all();
        mWorker.join();
    }
    static Dumps& instance() { static Dumps instance; return instance; }
    void remember(ByteSpan bytes, std::string_view connection, std::string_view direction) {
        if (bytes.size() > 256u * 1024u || sensitive(bytes)) return;
        const auto now = std::chrono::steady_clock::now();
        std::lock_guard lock{mMutex};
        pruneSnapshots(now, bytes.size());
        mSnapshots.push_back({now, std::string{connection}, std::string{direction}, Bytes{bytes.begin(), bytes.end()}});
        mSnapshotBytes += bytes.size();
    }
    void submit(Job job) {
        std::unique_lock lock{mMutex};
        if (mJobs.size() >= 8 || job.size() + 1024u * 1024u > maxQueueBytes - mQueueBytes) {
            ++mCoalesced;
            if (mCoalesced == 1) logger("packet-diagnostics").warn("diagnostic queue is full; excess events will be counted in the next report");
            return;
        }
        pruneSnapshots(std::chrono::steady_clock::now(), 0);
        std::size_t recentBytes = 0;
        for (auto it = mSnapshots.rbegin(); it != mSnapshots.rend(); ++it) {
            if (it->connection != job.connection || recentBytes + it->bytes.size() > 1024u * 1024u) continue;
            job.recent.push_back(*it);
            recentBytes += it->bytes.size();
            if (job.recent.size() == 16) break;
        }
        std::reverse(job.recent.begin(), job.recent.end());
        const auto size = job.size();
        if (mStopping) return;
        mQueueBytes += size;
        mJobs.push_back(std::move(job));
        mReady.notify_one();
    }
    void flush() {
        std::unique_lock lock{mMutex};
        mReady.notify_one();
        mSpace.wait(lock, [&] { return mJobs.empty() && !mWriting && mCoalesced == 0; });
    }
private:
    void pruneSnapshots(std::chrono::steady_clock::time_point now, std::size_t incoming) {
        while (!mSnapshots.empty() && (now - mSnapshots.front().time > std::chrono::seconds{10}
            || mSnapshots.size() >= 128 || incoming > maxSnapshotBytes - mSnapshotBytes)) {
            mSnapshotBytes -= mSnapshots.front().bytes.size();
            mSnapshots.pop_front();
        }
    }
    void pruneDisk() {
        struct Directory { std::filesystem::path path; std::uintmax_t size{}; };
        std::vector<Directory> directories;
        std::error_code ec;
        std::uintmax_t total = 0;
        for (auto const& entry : std::filesystem::directory_iterator(dumpRoot(), ec)) {
            if (entry.is_symlink(ec) || !entry.is_directory(ec) || !entry.path().filename().string().starts_with("packet-")) continue;
            if (!std::filesystem::is_regular_file(entry.path() / "crosslink-dump.json", ec)) continue;
            Directory directory{entry.path()};
            for (auto const& file : std::filesystem::directory_iterator(entry.path(), ec)) {
                if (!file.is_symlink(ec) && file.is_regular_file(ec)) directory.size += file.file_size(ec);
            }
            total += directory.size;
            directories.push_back(std::move(directory));
        }
        std::sort(directories.begin(), directories.end(), [](auto const& a, auto const& b) { return a.path < b.path; });
        for (std::size_t i = 0; i + 1 < directories.size() && (directories.size() - i > 64 || total > maxDumpBytes); ++i) {
            std::filesystem::remove_all(directories[i].path, ec);
            if (!ec) total -= directories[i].size;
        }
    }
    void save(Job const& job) {
        static std::uint64_t sequence = 0;
        const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        std::filesystem::create_directories(dumpRoot());
        auto path = dumpRoot() / std::format("packet-{}-{:06}", stamp, sequence++);
        while (!std::filesystem::create_directory(path)) path = dumpRoot() / std::format("packet-{}-{:06}", stamp, sequence++);
        struct IncompleteDump {
            std::filesystem::path path;
            bool complete{};
            ~IncompleteDump() {
                if (complete) return;
                std::error_code ignored;
                std::filesystem::remove_all(path, ignored);
            }
        } incomplete{path};
        jose::Json metadata;
        metadata["format"] = 1;
        metadata["protocol"] = CROSSLINK_PROTOCOL_VERSION;
#ifdef CROSSLINK_VERSION
        metadata["crosslink_version"] = CROSSLINK_VERSION;
#endif
        metadata["plugin_api"] = CROSSLINK_PLUGIN_API_VERSION;
        metadata["stage"] = job.stage;
        metadata["reason"] = job.reason;
        metadata["connection"] = job.connection;
        metadata["direction"] = job.direction;
        metadata["coalesced_events"] = job.coalesced;
        metadata["original_bytes"] = job.originalSize;
        metadata["rewritten_bytes"] = job.rewrittenSize;
        metadata["sha256"] = job.hash;
        metadata["redacted"] = job.redacted;
        metadata["captured_bytes"] = job.original.size();
        metadata["replayable"] = !job.redacted && job.originalSize <= maxPacketBytes;
        metadata["replay_scope"] = "header and implemented structural validators only; no network replay";
        if (const auto header = inspect(job.original)) {
            metadata["packet_id"] = packetIdValue(header->header.id);
            metadata["payload_validator"] = hasPayloadValidator(header->header.id);
            metadata["header_bytes"] = header->headerBytes;
            metadata["sender_subclient"] = header->header.senderSubClientId;
            metadata["target_subclient"] = header->header.targetSubClientId;
        }
        if (!job.original.empty()) writeFile(path / "original.bin", job.original);
        if (!job.rewritten.empty()) writeFile(path / "rewritten.bin", job.rewritten);
        for (std::size_t i = 0; i < job.recent.size(); ++i) {
            writeFile(path / std::format("recent-{:03}.bin", i), job.recent[i].bytes);
            metadata["recent"].push_back({{"file", std::format("recent-{:03}.bin", i)}, {"direction", job.recent[i].direction}});
        }
        std::string text = metadata.dump(2) + "\n\n";
        text += job.redacted ? "Payload redacted: credentials, undecodable header, or opaque transport data.\n"
                             : "Replay: crosslink.exe --replay-packet <dump-directory>/original.bin\n\n" + hexDump(job.original);
        if (!job.rewritten.empty()) text += "\nREWRITTEN\n" + hexDump(job.rewritten);
        writeText(path / "report.txt", text);
        writeText(path / "crosslink-dump.json", metadata.dump(2) + "\n");
        incomplete.complete = true;
        pruneDisk();
        logger("packet-diagnostics").error("packet diagnostic saved to {} ({})", path.string(), job.reason);
    }
    void run() {
        for (;;) {
            Job job;
            {
                std::unique_lock lock{mMutex};
                mReady.wait_for(lock, std::chrono::seconds{1}, [&] { return mStopping || !mJobs.empty() || mCoalesced != 0; });
                pruneSnapshots(std::chrono::steady_clock::now(), 0);
                if (mJobs.empty() && mCoalesced != 0) {
                    Job summary;
                    summary.stage = "diagnostic-overflow";
                    summary.reason = "events exceeded diagnostic queue capacity; individual payloads not retained";
                    summary.redacted = true;
                    mJobs.push_back(std::move(summary));
                }
                if (mJobs.empty() && mStopping) return;
                if (mJobs.empty()) continue;
                job = std::move(mJobs.front());
                mJobs.pop_front();
                job.coalesced = std::exchange(mCoalesced, 0);
                mWriting = true;
            }
            try { save(job); }
            catch (std::exception const& error) { logger("packet-diagnostics").error("cannot save packet diagnostic: {}", error.what()); }
            {
                std::lock_guard lock{mMutex};
                mQueueBytes -= job.size();
                mWriting = false;
            }
            mSpace.notify_all();
        }
    }
    std::mutex mMutex;
    std::condition_variable mReady;
    std::condition_variable mSpace;
    std::deque<Job> mJobs;
    std::deque<Snapshot> mSnapshots;
    std::size_t mQueueBytes{};
    std::size_t mSnapshotBytes{};
    std::uint64_t mCoalesced{};
    bool mStopping{};
    bool mWriting{};
    std::thread mWorker;
};

} // namespace

Result<Inspection> inspect(ByteSpan packet) {
    try {
        Cursor cursor{packet};
        const auto raw = cursor.varint();
        if (raw > 0x3fffu) cursor.fail("reserved packet header bits are set");
        if ((raw & 0x3ffu) == 0) cursor.fail("packet id zero is reserved");
        PacketHeader header{makePacketId(static_cast<std::uint16_t>(raw & 0x3ffu)),
                            static_cast<std::uint8_t>((raw >> 10) & 3), static_cast<std::uint8_t>((raw >> 12) & 3)};
        auto minimal = raw;
        std::size_t size = 1;
        while (minimal >= 128) { minimal >>= 7; ++size; }
        return Inspection{header, cursor.offset(), size == cursor.offset()};
    } catch (ParseFailure const& failure) { return std::unexpected(Error{failure.message}); }
}

bool hasPayloadValidator(PacketId id) noexcept {
    switch (id) {
    case PacketId::SubChunk:
    case PacketId::ClientToServerHandshake:
    case PacketId::RequestNetworkSettings:
    case PacketId::ClientCacheStatus:
    case PacketId::PlayStatus:
    case PacketId::SetPlayerGameType:
    case PacketId::SetDefaultGameType:
    case PacketId::UpdatePlayerGameType:
    case PacketId::SetLocalPlayerAsInitialized:
    case PacketId::Interact:
    case PacketId::PlayerAction:
    case PacketId::Respawn:
    case PacketId::ServerboundLoadingScreen:
    case PacketId::ChangeDimension:
    case PacketId::SetPlayerInventoryOptions:
        return true;
    default:
        return false;
    }
}

Result<> validatePayload(PacketId id, ByteSpan payload) {
    try {
        Cursor cursor{payload};
        switch (id) {
        case PacketId::SubChunk: subChunk(cursor); break;
        case PacketId::ClientToServerHandshake: cursor.finish(); break;
        case PacketId::RequestNetworkSettings: cursor.skip(4); cursor.finish(); break;
        case PacketId::ClientCacheStatus: cursor.skip(1); cursor.finish(); break;
        case PacketId::PlayStatus: cursor.skip(4); cursor.finish(); break;
        case PacketId::SetPlayerGameType:
        case PacketId::SetDefaultGameType: cursor.varint(); cursor.finish(); break;
        case PacketId::UpdatePlayerGameType: cursor.varint(); cursor.varint(64); cursor.varint(64); cursor.finish(); break;
        case PacketId::SetLocalPlayerAsInitialized: cursor.varint(64); cursor.finish(); break;
        case PacketId::Interact:
            cursor.byte(); cursor.varint(64);
            if (cursor.byte() != 0) cursor.skip(12);
            cursor.finish(); break;
        case PacketId::PlayerAction:
            cursor.varint(64);
            for (unsigned field = 0; field < 8; ++field) cursor.varint();
            cursor.finish(); break;
        case PacketId::Respawn: cursor.skip(13); cursor.varint(64); cursor.finish(); break;
        case PacketId::ServerboundLoadingScreen:
            cursor.varint();
            if (cursor.byte() != 0) cursor.skip(4);
            cursor.finish(); break;
        case PacketId::ChangeDimension:
            cursor.varint(); cursor.skip(13);
            if (cursor.byte() != 0) cursor.skip(4);
            cursor.finish(); break;
        case PacketId::SetPlayerInventoryOptions:
            cursor.varint(); cursor.varint(); cursor.byte(); cursor.varint(); cursor.varint(); cursor.finish(); break;
        default: break;
        }
        return {};
    } catch (ParseFailure const& failure) { return std::unexpected(Error{failure.message}); }
}

Result<> prepare(Bytes& packet, std::string_view connection, std::string_view direction) {
    if (packet.size() > maxPacketBytes) {
        report("packet-too-large", "packet exceeds the diagnostic validation limit", packet, {}, connection, direction);
        return std::unexpected(Error{"packet exceeds the validation limit"});
    }
    const auto header = inspect(packet);
    if (!header) {
        report("header-invalid", header.error().message, packet, {}, connection, direction);
        return std::unexpected(header.error());
    }
    if (!header->canonical) {
        Bytes normalized;
        writePacketHeader(normalized, header->header);
        normalized.insert(normalized.end(), packet.begin() + static_cast<std::ptrdiff_t>(header->headerBytes), packet.end());
        report("header-normalized", "non-minimal packet header; payload retained byte-for-byte", packet, normalized, connection, direction);
        packet = std::move(normalized);
    }
    if (packetIdValue(header->header.id) >= packetIdMax && !PacketCodecs::instance().hasCodec(header->header.id)) {
        report("unsupported-id", "packet id is outside the negotiated protocol and has no registered codec", packet, {}, connection, direction);
        return std::unexpected(Error{"unsupported packet id"});
    }
    const auto normalized = inspect(packet);
    const auto validated = validatePayload(header->header.id, ByteSpan{packet}.subspan(normalized->headerBytes));
    if (!validated) {
        report("payload-invalid", "payload: " + validated.error().message, packet, {}, connection, direction);
        return validated;
    }
    return {};
}

void remember(ByteSpan packet, std::string_view connection, std::string_view direction) {
    Dumps::instance().remember(packet, connection, direction);
}

void report(std::string_view stage, std::string_view reason, ByteSpan original, ByteSpan rewritten,
            std::string_view connection, std::string_view direction, bool opaque) noexcept {
    try {
        static std::mutex captureMutex;
        std::lock_guard captureLock{captureMutex};
        Job job;
        job.stage = stage;
        job.reason = std::string{reason.substr(0, 2048)};
        job.connection = std::string{connection.substr(0, 256)};
        job.direction = std::string{direction.substr(0, 64)};
        job.originalSize = original.size();
        job.rewrittenSize = rewritten.size();
        job.hash = digest(original);
        job.redacted = opaque || sensitive(original) || original.size() > maxPacketBytes;
        if (!opaque && !inspect(original)) {
            job.original.assign(original.begin(), original.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(original.size(), 5)));
        }
        if (!job.redacted) {
            job.original.assign(original.begin(), original.end());
            if (!rewritten.empty() && rewritten.size() <= maxPacketBytes && !sensitive(rewritten)) {
                job.rewritten.assign(rewritten.begin(), rewritten.end());
            }
        }
        Dumps::instance().submit(std::move(job));
    } catch (std::exception const& error) { logger("packet-diagnostics").error("cannot queue packet diagnostic: {}", error.what()); }
}

void flush() { Dumps::instance().flush(); }
std::filesystem::path dumpRoot() { return std::filesystem::path{"logs"} / "packet-dumps"; }

} // namespace crosslink::proto::diagnostics

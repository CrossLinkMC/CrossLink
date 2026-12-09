#include "proto/PacketDiagnostics.hpp"
#include "proto/BatchCodec.hpp"
#include <snappy.h>
#include <zlib.h>
#include "crosslink/api/proto/packets/PlayerInitPackets.hpp"
#include "crosslink/api/proto/packets/ChunkPackets.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {

using namespace crosslink;
namespace diagnostics = crosslink::proto::diagnostics;

void check(bool value, char const* message) {
    if (!value) throw std::runtime_error(message);
}

Bytes bytes(std::initializer_list<unsigned char> values) {
    Bytes out;
    for (auto value : values) out.push_back(static_cast<std::byte>(value));
    return out;
}

Bytes readBytes(std::filesystem::path const& path) {
    std::ifstream input{path, std::ios::binary};
    check(bool(input), "dump binary could not be opened");
    const std::string text{std::istreambuf_iterator<char>{input}, {}};
    return Bytes{reinterpret_cast<std::byte const*>(text.data()), reinterpret_cast<std::byte const*>(text.data() + text.size())};
}

} // namespace

void runPacketDiagnosticsTests() {
    const auto previous = std::filesystem::current_path();
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto work = std::filesystem::temp_directory_path() / ("crosslink-packet-tests-" + std::to_string(suffix));
    std::filesystem::create_directory(work);
    std::filesystem::current_path(work);
    try {
        const auto original = bytes({0x81, 0x81, 0x00, 0x00});
        auto repaired = original;
        check(bool(diagnostics::prepare(repaired, "connection-A", "receive")), "equivalent header could not be normalized");
        check(repaired == bytes({0x81, 0x01, 0x00}), "normalization changed payload or packet ID");
        diagnostics::flush();
        proto::ClientCacheStatusPacket::registerIn();
        auto wrapped = proto::PacketCodecs::instance().wrap(original);
        check(bool(wrapped), "overlong-header wrapping failed");
        auto* cache = proto::asOrNull<proto::ClientCacheStatusPacket>(**wrapped);
        check(cache && cache->decode() && !cache->cacheSupported(), "payload offset was not corrected after overlong header");
        diagnostics::flush();
        for (const auto& malformed : {bytes({}), bytes({0x80}), bytes({0xff, 0xff, 0xff, 0xff, 0x10}), bytes({0x80, 0x80, 0x01})}) {
            auto input = malformed;
            check(!diagnostics::prepare(input, "connection-A", "receive"), "invalid header was accepted");
            check(input == malformed, "invalid header was guessed or rewritten");
            diagnostics::flush();
        }
        auto unsupported = bytes({0xff, 0x07, 0});
        check(!diagnostics::prepare(unsupported, "connection-A", "receive"), "unsupported packet ID was guessed");
        auto truncatedMode = bytes({0x3e});
        check(!diagnostics::prepare(truncatedMode, "connection-A", "receive"), "truncated game mode accepted");
        Bytes subchunk;
        proto::writePacketHeader(subchunk, proto::PacketHeader{proto::PacketId::SubChunk});
        subchunk.insert(subchunk.end(), 14, std::byte{0});
        subchunk.push_back(std::byte{0});
        check(bool(diagnostics::prepare(subchunk, "connection-A", "send")), "valid empty SubChunk rejected");
        auto poisoned = subchunk;
        poisoned.back() = std::byte{1};
        const auto entry = bytes({0, 0, 0, 1, 1, 0xff, 0xff, 0xff, 0xff, 0x0f});
        poisoned.insert(poisoned.end(), entry.begin(), entry.end());
        poisoned.insert(poisoned.end(), 5, std::byte{0});
        check(!diagnostics::prepare(poisoned, "connection-A", "send"), "declared 4 GiB SubChunk payload accepted");
        auto oneEntry = subchunk;
        oneEntry.back() = std::byte{1};
        const auto validEntry = bytes({0, 0, 0, 1, 0, 0, 0, 0, 0, 0});
        oneEntry.insert(oneEntry.end(), validEntry.begin(), validEntry.end());
        check(bool(diagnostics::prepare(oneEntry, "connection-A", "send")), "valid optional SubChunk entry rejected");
        for (std::size_t length = 0; length < oneEntry.size(); ++length) {
            const auto header = diagnostics::inspect(oneEntry);
            if (length < header->headerBytes) continue;
            const auto payload = ByteSpan{oneEntry}.subspan(header->headerBytes, length - header->headerBytes);
            check(!diagnostics::validatePayload(proto::PacketId::SubChunk, payload), "truncated SubChunk accepted");
        }
        diagnostics::remember(repaired, "connection-A", "receive");
        auto privatePacket = bytes({1, 'p', 'r', 'i', 'v', 'a', 't', 'e'});
        diagnostics::remember(privatePacket, "connection-A", "receive");
        diagnostics::report("credential-test", "credentials must be redacted", privatePacket, {}, "connection-A", "receive");
        diagnostics::report("test-isolation", "connection-isolation", repaired, {}, "connection-B", "send");
        diagnostics::report("test-snapshot", "snapshot-present", repaired, {}, "connection-A", "send");
        diagnostics::flush();
        bool repairedFound = false;
        bool redactedFound = false;
        bool isolatedFound = false;
        bool snapshotFound = false;
        std::filesystem::path capture;
        for (auto const& directory : std::filesystem::directory_iterator(diagnostics::dumpRoot())) {
            std::ifstream input{directory.path() / "crosslink-dump.json"};
            nlohmann::json metadata;
            input >> metadata;
            if (metadata["stage"] == "header-normalized") {
                check(readBytes(directory.path() / "original.bin") == original, "original dump bytes changed");
                check(readBytes(directory.path() / "rewritten.bin") == repaired, "rewritten dump bytes changed");
                repairedFound = true;
            }
            if (metadata["stage"] == "credential-test") {
                check(metadata["redacted"] == true && metadata["replayable"] == false, "credential redaction not declared");
                check(!std::filesystem::exists(directory.path() / "original.bin"), "credentials written into dump");
                redactedFound = true;
            }
            if (metadata["reason"] == "connection-isolation") {
                check(!metadata.contains("recent"), "snapshots leaked between connections");
                isolatedFound = true;
            }
            if (metadata["reason"] == "snapshot-present") {
                check(metadata["recent"].size() == 1, "snapshot missing or credentials cached");
                snapshotFound = true;
            }
            if (metadata["stage"] == "payload-invalid" && metadata["packet_id"] == 62) capture = directory.path() / "original.bin";
        }
        check(repairedFound && redactedFound && isolatedFound && snapshotFound && !capture.empty(), "required diagnostic files missing");
        for (int i = 0; i < 70; ++i) {
            diagnostics::report("retention-test", "bounded disk retention", repaired, {}, "connection-B", "send");
            diagnostics::flush();
        }
        std::size_t count = 0;
        for (auto const& directory : std::filesystem::directory_iterator(diagnostics::dumpRoot())) {
            if (directory.is_directory()) ++count;
        }
        check(count == 64, "dump retention limit not enforced");
        const auto blocked = work / "blocked";
        std::filesystem::create_directory(blocked);
        { std::ofstream file{blocked / "logs"}; file << "not a directory"; }
        std::filesystem::current_path(blocked);
        diagnostics::report("write-failure", "test invalid log root", repaired);
        diagnostics::flush();
        std::filesystem::current_path(work);
        diagnostics::report("recovered-writer", "writer recovered after failure", repaired);
        diagnostics::flush();
        proto::BatchCodec codec;
        codec.setCompression(net::Compression::Zlib, 0);
        const Bytes large(17u * 1024u * 1024u, std::byte{0});
        z_stream stream{};
        check(deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) == Z_OK,
              "test compressor init failed");
        Bytes compressed(deflateBound(&stream, static_cast<uLong>(large.size())) + 1);
        compressed[0] = std::byte{0};
        stream.next_in = reinterpret_cast<Bytef*>(const_cast<std::byte*>(large.data()));
        stream.avail_in = static_cast<uInt>(large.size());
        stream.next_out = reinterpret_cast<Bytef*>(compressed.data() + 1);
        stream.avail_out = static_cast<uInt>(compressed.size() - 1);
        check(deflate(&stream, Z_FINISH) == Z_STREAM_END, "test deflate failed");
        compressed.resize(stream.total_out + 1);
        deflateEnd(&stream);
        check(!codec.decode(compressed, [](Bytes&) {}), "deflate output exceeded resource limit");
        std::string snappyBytes;
        snappy::Compress(reinterpret_cast<char const*>(large.data()), large.size(), &snappyBytes);
        Bytes snappyBatch{std::byte{1}};
        for (auto byte : snappyBytes) snappyBatch.push_back(static_cast<std::byte>(byte));
        check(!codec.decode(snappyBatch, [](Bytes&) {}), "snappy output exceeded resource limit");
        proto::BatchCodec plain;
        check(!plain.decode(bytes({0xff, 0xff, 0xff, 0xff, 0x10}), [](Bytes&) {}), "overflowed batch packet length accepted");
        std::vector<std::thread> reporters;
        for (int thread = 0; thread < 8; ++thread) {
            reporters.emplace_back([&] {
                for (int event = 0; event < 100; ++event) diagnostics::report("burst-test", "bounded concurrent capture", repaired);
            });
        }
        for (auto& thread : reporters) thread.join();
        diagnostics::flush();
        bool coalesced = false;
        for (auto const& directory : std::filesystem::directory_iterator(diagnostics::dumpRoot())) {
            std::ifstream input{directory.path() / "crosslink-dump.json"};
            nlohmann::json metadata;
            input >> metadata;
            coalesced = coalesced || metadata.value("coalesced_events", 0u) != 0;
        }
        check(coalesced, "burst did not exercise bounded queue coalescing");
        std::cout << "PASS always-on dumps, safe normalization, rejection, redaction, snapshots, retention and decompression bounds\n";
        std::cout << "Diagnostic test output: " << work.string() << '\n';
    } catch (...) {
        diagnostics::flush();
        std::filesystem::current_path(previous);
        throw;
    }
    std::filesystem::current_path(previous);
}

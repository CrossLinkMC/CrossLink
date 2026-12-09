#pragma once

#include "crosslink/api/Result.hpp"
#include "crosslink/api/Types.hpp"
#include "crosslink/api/proto/Packet.hpp"

#include <filesystem>
#include <string>
#include <string_view>

namespace crosslink::proto::diagnostics {

struct Inspection {
    PacketHeader header;
    std::size_t headerBytes{};
    bool canonical{};
};

[[nodiscard]] CROSSLINK_API Result<Inspection> inspect(ByteSpan packet);
[[nodiscard]] CROSSLINK_API bool hasPayloadValidator(PacketId id) noexcept;
[[nodiscard]] CROSSLINK_API Result<> validatePayload(PacketId id, ByteSpan payload);
[[nodiscard]] CROSSLINK_API Result<> prepare(Bytes& packet, std::string_view connection, std::string_view direction);
CROSSLINK_API void remember(ByteSpan packet, std::string_view connection, std::string_view direction);
CROSSLINK_API void report(
    std::string_view stage, std::string_view reason, ByteSpan original, ByteSpan rewritten = {},
    std::string_view connection = {}, std::string_view direction = {}, bool opaque = false
) noexcept;
CROSSLINK_API void flush();
[[nodiscard]] CROSSLINK_API std::filesystem::path dumpRoot();

} // namespace crosslink::proto::diagnostics

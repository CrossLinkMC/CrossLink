#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>

#include "crosslink/api/Config.hpp"
#include "crosslink/api/Logger.hpp"
#include "crosslink/api/net/Transport.hpp"
#include "net/nethernet/NetherNetSession.hpp"
#include "net/nethernet/NetherNetTransport.hpp"
#include "proto/PacketDiagnostics.hpp"
#include "proto/BatchCodec.hpp"
#include "net/nethernet/Sdp.hpp"
#include "net/nethernet/Signaling.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>

void runPacketDiagnosticsTests();

namespace {

using namespace crosslink;
namespace nn = crosslink::net::nethernet;
using namespace std::chrono_literals;

void check(bool value, std::string const& message) {
    if (!value) throw std::runtime_error(message);
}

nn::SignalingClient::Limits clientLimits() {
    nn::SignalingClient::Limits limits;
    limits.connectTimeout = 500ms;
    limits.requestTimeout = 2s;
    return limits;
}

void checkPing(std::string const& host, std::uint16_t port) {
    const auto reply = nn::SignalingClient::probe(host, port, clientLimits());
    check(bool(reply), reply ? "" : reply.error().message);
    check(reply->has_value() && (**reply).protocol == 2225 && (**reply).name == "dual-stack-test", "incorrect ping response");
}

void signalingBindings() {
    for (auto const& host : {std::string{"::"}, std::string{"[::]"}, std::string{}}) {
        std::atomic<int> joins{0};
        nn::SignalingHooks hooks;
        hooks.onPing = [](auto, auto) {
            nn::ServerPing ping;
            ping.name = "dual-stack-test";
            ping.protocol = 2225;
            ping.version = "1.26.60";
            return ping;
        };
        hooks.onJoin = [&joins](nn::JoinRequest const& request, nn::JoinResponse response) {
            if (request.networkId == "123" && request.offer == "v=0\r\n" && request.hostPort.has_value()) ++joins;
            response.answer("v=0\r\n");
        };
        nn::SignalingServer server{host, 0, hooks, {}, {}};
        const auto started = server.start();
        check(bool(started), started ? "" : started.error().message);
        check(server.port() != 0, "ephemeral listening port was not captured");
        checkPing("127.0.0.1", server.port());
        checkPing("::1", server.port());
        checkPing("[::1]", server.port());
        for (auto const& client : {std::string{"127.0.0.1"}, std::string{"::1"}, std::string{"[::1]"}}) {
            const auto answer = nn::SignalingClient::requestAnswer(client, server.port(), "123", "v=0\r\n", clientLimits());
            check(answer && *answer == "v=0", answer ? "incorrect join answer" : answer.error().message);
        }
        check(joins == 3, "IPv4/IPv6 join request parsing failed");
        nn::SignalingServer duplicate{host, server.port(), hooks, {}, {}};
        check(!duplicate.start(), "a second listener unexpectedly shared the port");
        server.stop();
        server.stop();
    }
    nn::SignalingHooks hooks;
    hooks.onPing = [](auto, auto) {
        nn::ServerPing ping;
        ping.name = "dual-stack-test";
        ping.protocol = 2225;
        return ping;
    };
    nn::SignalingServer ipv4{"127.0.0.1", 0, hooks, {}, {}};
    check(bool(ipv4.start()), "explicit IPv4 bind failed");
    checkPing("127.0.0.1", ipv4.port());
    check(!nn::SignalingClient::probe("::1", ipv4.port(), clientLimits()), "explicit IPv4 bind unexpectedly accepted IPv6");
    ipv4.stop();
    nn::SignalingServer ipv6{"[::1]", 0, hooks, {}, {}};
    check(bool(ipv6.start()), "explicit bracketed IPv6 bind failed");
    checkPing("::1", ipv6.port());
    check(!nn::SignalingClient::probe("127.0.0.1", ipv6.port(), clientLimits()), "explicit IPv6 loopback bind exposed IPv4 loopback");
    ipv6.stop();
    std::cout << "PASS IPv4/IPv6 dual-stack ping and join, bracketed hosts, explicit binds and listener cleanup\n";
}

void ipv6DataChannel() {
    nn::NetherNetSession::Config settings;
    settings.bindAddress = "::1";
    settings.gatheringTimeout = 3s;
    settings.maxSegmentBytes = 32;
    std::mutex mutex;
    std::condition_variable ready;
    int opened = 0;
    Bytes received;
    nn::NetherNetSession::Hooks dialerHooks;
    dialerHooks.onOpen = [&] {
        std::lock_guard lock{mutex};
        ++opened;
        ready.notify_all();
    };
    nn::NetherNetSession::Hooks answerHooks;
    answerHooks.onOpen = dialerHooks.onOpen;
    answerHooks.onPacket = [&](Bytes& packet) {
        std::lock_guard lock{mutex};
        received = packet;
        ready.notify_all();
    };
    const auto dialer = nn::NetherNetSession::create(settings, dialerHooks, nn::NetherNetSession::Role::Dialer);
    const auto answerer = nn::NetherNetSession::create(settings, answerHooks, nn::NetherNetSession::Role::Answerer);
    check(bool(dialer) && bool(answerer), "cannot create IPv6-only ICE peers");
    const auto offer = (*dialer)->createOffer();
    check(bool(offer), offer ? "" : offer.error().message);
    check(offer->find("::1") != std::string::npos, "IPv6 ICE offer has no IPv6 candidate");
    const auto answer = (*answerer)->acceptOffer(*offer);
    check(bool(answer), answer ? "" : answer.error().message);
    check(bool((*dialer)->acceptAnswer(*answer)), "IPv6 ICE answer was not accepted");
    {
        std::unique_lock lock{mutex};
        check(ready.wait_for(lock, 5s, [&] { return opened == 2; }), "IPv6-only data channels did not open");
    }
    const auto remote = (*dialer)->remote();
    check(remote.host.find(':') != std::string::npos && remote.port != 0, "ICE did not select an IPv6 endpoint");
    const Bytes packet{std::byte{1}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}};
    check(bool((*dialer)->send(ByteSpan{packet}, true)), "IPv6 data-channel packet send failed");
    {
        std::unique_lock lock{mutex};
        check(ready.wait_for(lock, 3s, [&] { return received == packet; }), "IPv6 data-channel packet was not delivered");
    }
    const Bytes key(32, std::byte{7});
    check(bool((*dialer)->enableEncryption(key)), "dialer encryption setup failed");
    check(bool((*answerer)->enableEncryption(key)), "answerer encryption setup failed");
    const Bytes tooLarge(9000, std::byte{0});
    check(!(*dialer)->send(tooLarge, true) && (*dialer)->closed(), "fragment overflow left an unusable session open");
    (*answerer)->close();
    proto::diagnostics::flush();
    std::cout << "PASS IPv6-only data delivery and terminal fragment overflow policy\n";
}

void guardedTransport() {
    const auto temp = std::filesystem::temp_directory_path() /
        ("crosslink-guard-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::filesystem::create_directory(temp);
    config::NetherNetConfig settings;
    settings.identityKeyFile = (temp / "identity.pem").string();
    settings.iceBindAddress = "::1";
    nn::NetherNetTransport transport{2225, "1.26.60", settings};
    std::mutex mutex;
    std::condition_variable ready;
    bool connected = false;
    bool disconnected = false;
    std::vector<Bytes> received;
    net::ConnectionHooks inbound;
    inbound.onPacket = [&](net::ConnectionPtr const&, Bytes& packet) {
        std::lock_guard lock{mutex};
        received.push_back(packet);
        ready.notify_all();
    };
    inbound.onDisconnected = [&](net::ConnectionPtr const&) {
        std::lock_guard lock{mutex};
        disconnected = true;
        ready.notify_all();
    };
    net::ListenerConfig listenerConfig;
    listenerConfig.host = "::1";
    listenerConfig.port = 0;
    nn::SignalingHooks portHooks;
    nn::SignalingServer portProbe{"::1", 0, portHooks, {}, {}};
    check(bool(portProbe.start()), "test port reservation failed");
    listenerConfig.port = portProbe.port();
    portProbe.stop();
    const auto listener = transport.listen(listenerConfig, inbound);
    check(listener && (*listener)->start(), "guarded transport listener failed");
    net::ConnectionHooks outgoing;
    outgoing.onConnected = [&](net::ConnectionPtr const&) {
        std::lock_guard lock{mutex};
        connected = true;
        ready.notify_all();
    };
    const auto connection = transport.connect(Endpoint{"::1", listenerConfig.port}, outgoing);
    check(bool(connection), "guarded transport connect failed");
    {
        std::unique_lock lock{mutex};
        check(ready.wait_for(lock, 5s, [&] { return connected; }), "guarded transport did not connect");
    }
    const Bytes nonminimal{std::byte{0x81}, std::byte{0x81}, std::byte{0}, std::byte{0}};
    const Bytes canonical{std::byte{0x81}, std::byte{1}, std::byte{0}};
    check(bool((*connection)->send(nonminimal, true)), "outbound normalizable packet was rejected");
    {
        std::unique_lock lock{mutex};
        check(ready.wait_for(lock, 3s, [&] { return received.size() == 1; }), "normalized packet never reached peer");
        check(received.front() == canonical, "peer received changed payload or noncanonical header");
    }
    const Bytes invalid{std::byte{0x3e}};
    check(!(*connection)->send(invalid, true), "outbound malformed packet was forwarded");
    const auto native = std::dynamic_pointer_cast<nn::NetherNetConnection>(*connection);
    check(native && native->session()->send(invalid, true), "inbound malformed packet fixture was not sent");
    {
        std::unique_lock lock{mutex};
        check(ready.wait_for(lock, 5s, [&] { return disconnected; }), "invalid incoming packet did not close connection");
        check(received.size() == 1, "invalid incoming packet reached application hook");
    }
    (*connection)->close();
    (*listener)->stop();
    proto::diagnostics::flush();
    std::cout << "PASS transport normalization, outbound rejection and inbound fail-closed policy\n";
}

void configAndEndpoints() {
    const auto defaults = config::defaultConfig();
    check(defaults.network.listenHost == "::" && net::ListenerConfig{}.host == "::", "new listeners are not dual-stack by default");
    check(defaults.control.listenHost == "127.0.0.1", "control plane exposure changed");
    auto json = config::toJson(defaults);
    for (auto const& server : json["servers"]) {
        check(server.size() == 3 && server.contains("id") && server.contains("gameHost") && server.contains("gamePort"),
              "server config contains fields other than its game endpoint");
    }
    json["servers"][0]["gameHost"] = "2001:db8::1";
    json["servers"][0]["agentHost"] = "unused.invalid";
    json["servers"][0]["agentPort"] = 5555;
    const auto parsed = config::fromJson(json);
    check(parsed && parsed->servers[0].gameHost == "2001:db8::1", "IPv6 backend config did not round-trip");
    const auto serialized = config::toJson(*parsed);
    check(!serialized["servers"][0].contains("agentHost") && !serialized["servers"][0].contains("agentPort"),
          "removed informational agent fields were serialized again");
    check(Endpoint{"::1", 19132}.toString() == "[::1]:19132", "IPv6 endpoint was not bracketed");
    check(Endpoint{"[::1]", 19132}.toString() == "[::1]:19132", "IPv6 endpoint was bracketed twice");
    check(Endpoint{"127.0.0.1", 19132}.toString() == "127.0.0.1:19132", "IPv4 endpoint formatting changed");
    const auto filtered = nn::sdp::withIpCandidates(
        "v=0\r\na=candidate:1 1 UDP 100 2001:db8::1 21000 typ host\r\n"
        "a=candidate:2 1 UDP 90 192.0.2.1 21001 typ host\r\n"
        "a=candidate:3 1 UDP 80 hidden.local 21002 typ host\r\n");
    check(filtered.find("2001:db8::1") != std::string::npos && filtered.find("192.0.2.1") != std::string::npos
              && filtered.find("hidden.local") == std::string::npos,
          "IPv6 ICE candidates were filtered out");
    std::cout << "PASS config cleanup, IPv6 endpoints, private control default and SDP candidate preservation\n";
}

} // namespace

int main() {
    try {
        LoggerRegistry::instance().setLevel(LogLevel::Off);
        configAndEndpoints();
        signalingBindings();
        ipv6DataChannel();
        guardedTransport();
        runPacketDiagnosticsTests();
    } catch (std::exception const& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}

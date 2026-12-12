// Copyright (c) 2026 The B3 developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <flowmesh2/cli/https_client.h>
#include <flowmesh2/core/facts.h>
#include <flowmesh2/net/https_sse_api.h>
#include <flowmesh2/netio/api_json.h>
#include <flowmesh2/sim/sim_client.h>
#include <flowmesh2/sim/sim_node.h>
#include <flowmesh2/sim/trace.h>
#include <flowmesh2/test/util/ledger_fixtures.h>
#include <flowmesh2/test/util/require.h>
#include <flowmesh2/test/util/storage_fixtures.h>
#include <univalue.h>
#include <util/fs.h>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <boost/test/unit_test.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

/** The HTTPS + SSE API (M5-API-01, O-104) over a simulated k = 1 node: TLS 1.3
 * with a self-signed certificate whose SPKI fingerprint the client pins,
 * actions posted and read back, state and health, the stream as SSE with
 * cursors and heartbeats; TLS 1.2 and plaintext refused; limits refuse the
 * excess and a timed-out request still takes its reply so nothing leaks.
 */
using namespace flowmesh2;
using namespace flowmesh2::net;
using namespace flowmesh2::sim;
using namespace flowmesh2::test;

namespace {

struct Response {
    int status{0};
    std::string body;
    std::string headers;
};

//! A blocking TLS client for the tests: one connection per request (Connection: close).
class TlsClient
{
public:
    TlsClient(uint16_t port, int min_version, int max_version) : m_port{port}, m_min{min_version}, m_max{max_version} {}
    ~TlsClient() { Disconnect(); }
    bool Connected()
    {
        Connect();
        return m_connected;
    }
    std::string PeerSpkiFingerprint()
    {
        Connect();
        if (!m_connected) return {};
        X509* cert{SSL_get1_peer_certificate(m_ssl)};
        if (cert == nullptr) return {};
        EVP_PKEY* key{X509_get0_pubkey(cert)};
        unsigned char* der{nullptr};
        const int len{i2d_PUBKEY(key, &der)};
        unsigned char digest[SHA256_DIGEST_LENGTH];
        SHA256(der, static_cast<size_t>(len), digest);
        OPENSSL_free(der);
        X509_free(cert);
        return netio::ToHex(std::span<const unsigned char>{digest, SHA256_DIGEST_LENGTH});
    }
    //! One request on its own connection, the whole reply read.
    Response Request(const std::string& method, const std::string& path, const std::string& body = {},
                     const std::string& content_type = "application/octet-stream")
    {
        Disconnect();
        Connect();
        BOOST_REQUIRE(m_connected);
        std::string request{method + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n"};
        if (!body.empty() || method == "POST") {
            request += "Content-Type: " + content_type + "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
        }
        request += "\r\n" + body;
        BOOST_REQUIRE(BIO_write(m_bio, request.data(), static_cast<int>(request.size())) == static_cast<int>(request.size()));
        std::string raw;
        char buf[4096];
        for (;;) {
            const int n{BIO_read(m_bio, buf, sizeof(buf))};
            if (n <= 0) break;
            raw.append(buf, static_cast<size_t>(n));
        }
        Disconnect();
        return Parse(raw);
    }
    //! Open a stream and read until `until` appears in the decoded body or the limit passes; the connection stays open.
    std::string Stream(const std::string& path, std::string_view until, std::chrono::milliseconds limit)
    {
        Disconnect();
        Connect();
        BOOST_REQUIRE(m_connected);
        const std::string request{"GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nAccept: text/event-stream\r\n\r\n"};
        BOOST_REQUIRE(BIO_write(m_bio, request.data(), static_cast<int>(request.size())) == static_cast<int>(request.size()));
        BOOST_REQUIRE(BIO_get_fd(m_bio, &m_stream_fd) >= 0);
        BOOST_REQUIRE(BIO_socket_nbio(m_stream_fd, 1) == 1);
        return ReadStreamUntil(until, limit);
    }

    std::string ReadStreamEnd(std::chrono::milliseconds limit)
    {
        std::string events{ReadStreamUntil({}, limit)};
        BOOST_CHECK(m_chunks.Done());
        return events;
    }

private:
    //! Read complete SSE events without losing any partial HTTP chunk or SSE event between calls.
    std::string ReadStreamUntil(std::string_view until, std::chrono::milliseconds limit)
    {
        if (m_stream_fd < 0) return {};
        char buf[4096];
        const auto deadline{std::chrono::steady_clock::now() + limit};
        while (!m_chunks.Done() && !m_chunks.Malformed()) {
            if (!until.empty() && CompleteEvents().find(until) != std::string_view::npos) break;
            const auto remaining{std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now())};
            if (remaining.count() <= 0) break;
            const int n{BIO_read(m_bio, buf, sizeof(buf))};
            if (n <= 0) {
                if (!BIO_should_retry(m_bio)) break;
                pollfd socket{m_stream_fd, static_cast<short>(BIO_should_write(m_bio) ? POLLOUT : POLLIN), 0};
                const int ready{::poll(&socket, 1, static_cast<int>(remaining.count()))};
                if (ready == 0 || (ready < 0 && errno != EINTR)) break;
                continue;
            }
            std::string_view bytes{buf, static_cast<size_t>(n)};
            if (!m_stream_head_done) {
                m_stream_head.append(bytes);
                const size_t end{m_stream_head.find("\r\n\r\n")};
                if (end == std::string::npos) continue;
                BOOST_REQUIRE_EQUAL(Parse(m_stream_head).status, 200);
                m_stream_head_done = true;
                bytes = std::string_view{m_stream_head}.substr(end + 4);
            }
            m_chunks.Feed(bytes);
        }
        BOOST_CHECK(!m_chunks.Malformed());
        std::string events{CompleteEvents()};
        m_chunks.Take(events.size());
        return events;
    }

    static Response Parse(const std::string& raw)
    {
        Response out;
        const size_t end{raw.find("\r\n\r\n")};
        if (end == std::string::npos) return out;
        out.headers = raw.substr(0, end);
        if (out.headers.size() > 12) out.status = std::atoi(out.headers.substr(9, 3).c_str());
        const std::string_view rest{std::string_view{raw}.substr(end + 4)};
        if (out.headers.find("Transfer-Encoding: chunked") != std::string::npos) {
            cli::ChunkDecoder chunks;
            chunks.Feed(rest);
            out.body = chunks.Decoded();
        } else {
            out.body = rest;
        }
        return out;
    }

    std::string_view CompleteEvents() const
    {
        const std::string_view decoded{m_chunks.Decoded()};
        const size_t end{decoded.rfind("\n\n")};
        return decoded.substr(0, end == std::string_view::npos ? 0 : end + 2);
    }

    void Connect()
    {
        if (m_bio != nullptr) return;
        m_ctx = SSL_CTX_new(TLS_client_method());
        BOOST_REQUIRE(m_ctx != nullptr);
        SSL_CTX_set_min_proto_version(m_ctx, m_min);
        SSL_CTX_set_max_proto_version(m_ctx, m_max);
        SSL_CTX_set_verify(m_ctx, SSL_VERIFY_NONE, nullptr); // the pin above replaces the CA check
        m_bio = BIO_new_ssl_connect(m_ctx);
        BOOST_REQUIRE(m_bio != nullptr);
        BIO_get_ssl(m_bio, &m_ssl);
        BOOST_REQUIRE(m_ssl != nullptr);
        const std::string target{"127.0.0.1:" + std::to_string(m_port)};
        BIO_set_conn_hostname(m_bio, target.c_str());
        m_connected = BIO_do_connect(m_bio) > 0 && BIO_do_handshake(m_bio) > 0;
    }
    void Disconnect()
    {
        if (m_bio != nullptr) BIO_free_all(m_bio);
        if (m_ctx != nullptr) SSL_CTX_free(m_ctx);
        m_bio = nullptr;
        m_ctx = nullptr;
        m_ssl = nullptr;
        m_connected = false;
        m_stream_fd = -1;
        m_stream_head.clear();
        m_stream_head_done = false;
        m_chunks = {};
    }

    uint16_t m_port;
    int m_min;
    int m_max;
    SSL_CTX* m_ctx{nullptr};
    BIO* m_bio{nullptr};
    SSL* m_ssl{nullptr};
    bool m_connected{false};
    int m_stream_fd{-1};
    std::string m_stream_head;
    bool m_stream_head_done{false};
    cli::ChunkDecoder m_chunks;
};

UniValue Json(const std::string& text)
{
    UniValue value;
    BOOST_REQUIRE_MESSAGE(value.read(text), "not JSON: " + text);
    return value;
}

//! Control event delivery while letting the real hub publish and report gaps.
class PausableStreamApi final : public ClientApi
{
public:
    explicit PausableStreamApi(ClientApi& backend) : m_backend{backend} {}

    void SetStreamDelivery(bool deliver)
    {
        std::lock_guard lock{m_mutex};
        m_deliver = deliver;
    }

    Result<RequestId> Submit(std::span<const unsigned char> frame) override { return m_backend.Submit(frame); }
    Result<RequestId> SubmitStatus(const ActionV2& action) override { return m_backend.SubmitStatus(action); }
    Result<RequestId> SubmitHealth() override { return m_backend.SubmitHealth(); }
    std::optional<ApiReply> TakeReply(RequestId id) override { return m_backend.TakeReply(id); }
    Result<ActionStatusReply> GetAction(const ActionV2& action) const override { return m_backend.GetAction(action); }
    Result<read::AccountReply> GetState(const AccountId& id) const override { return m_backend.GetState(id); }
    Result<StreamId> Subscribe(const StreamRequest& request) override { return m_backend.Subscribe(request); }
    Result<std::vector<StreamEvent>> TakeEvents(StreamId id, size_t max) override
    {
        std::lock_guard lock{m_mutex};
        return m_backend.TakeEvents(id, m_deliver ? max : 0);
    }
    Result<void> Unsubscribe(StreamId id) override { return m_backend.Unsubscribe(id); }

private:
    ClientApi& m_backend;
    std::mutex m_mutex;
    bool m_deliver{true};
};

struct Rig {
    TraceRecorder trace;
    std::unique_ptr<SimNode> node;
    std::optional<SimClient> alice;
    std::optional<SimClient> bob;
    std::optional<PausableStreamApi> backend;
    std::unique_ptr<HttpsSseApi> api;
    std::atomic<bool> pumping{true};
    std::thread pumper;
    fs::path dir;

    explicit Rig(HttpsSseConfig config = {}, const SimNodeConfig& node_config = {})
    {
        Result<std::unique_ptr<SimNode>> created{SimNode::Create(node_config, trace)};
        RequireOk(created, "SimNode::Create");
        node = std::move(created).value();
        const std::vector<MarketDescriptor> markets{node->Markets().begin(), node->Markets().end()};
        alice = SimClient::Create("alice", node->Profile(), node->Domain(), node->Seats(), markets).value();
        bob = SimClient::Create("bob", node->Profile(), node->Domain(), node->Seats(), markets).value();
        std::vector<Fact> facts;
        DepositFact a;
        a.cursor = FactCursor{SIM_BASE_HEIGHT + 1, 0};
        a.outpoint = Outpoint{SimLabelHash("fm2/test/https/T1"), 0};
        a.account = alice->Account();
        a.asset = SimAsset("rUSD");
        a.amount = 1'000'000'000;
        DepositFact b;
        b.cursor = FactCursor{SIM_BASE_HEIGHT + 1, 1};
        b.outpoint = Outpoint{SimLabelHash("fm2/test/https/T2"), 0};
        b.account = bob->Account();
        b.asset = AssetId::Native();
        b.amount = 10'000'000'000;
        facts.push_back(Fact{a});
        facts.push_back(Fact{b});
        RequireOk(node->Chain().AppendBlock(SimBlockHash(SIM_BASE_HEIGHT + 1), facts), "AppendBlock");
        RequireOk(node->SealSlot(), "SealSlot 1");
        dir = fs::PathFromString(FM2_TEST_TMP_DIR) / fs::u8path("https_sse_" + std::to_string(reinterpret_cast<uintptr_t>(this)));
        fs::remove_all(dir);
        fs::create_directories(dir);
        config.profile = node->Profile();
        config.dev_self_signed = true;
        config.self_signed_dir = fs::PathToString(dir);
        if (config.heartbeat_ms == 1'000) config.heartbeat_ms = 150;
        Result<std::unique_ptr<HttpsSseApi>> served{HttpsSseApi::Create(config, backend.emplace(node->Api()))};
        RequireOk(served, "HttpsSseApi::Create");
        api = std::move(served).value();
        StartPumper();
    }
    void StartPumper()
    {
        pumping = true;
        pumper = std::thread{[this] {
            while (pumping) {
                (void)node->Pump(16);
                api->Notify();
                std::this_thread::sleep_for(std::chrono::milliseconds{2});
            }
        }};
    }
    ~Rig()
    {
        pumping = false;
        if (pumper.joinable()) pumper.join();
        api->Stop();
        fs::remove_all(dir);
    }
    std::string Frame(const std::vector<unsigned char>& bytes) const { return std::string{bytes.begin(), bytes.end()}; }
};

} // namespace

BOOST_AUTO_TEST_SUITE(https_sse_tests)

BOOST_AUTO_TEST_CASE(posts_reads_and_streams_over_tls)
{
    Rig rig;
    const uint16_t port{rig.api->Port()};
    BOOST_CHECK_NE(port, 0);
    // The pin: the client's view of the certificate equals the server's fingerprint and the file the daemon writes.
    {
        TlsClient client{port, TLS1_3_VERSION, TLS1_3_VERSION};
        BOOST_REQUIRE(client.Connected());
        BOOST_CHECK_EQUAL(client.PeerSpkiFingerprint(), rig.api->CertificateFingerprint());
        std::ifstream fingerprint{fs::PathToString(rig.dir / fs::u8path("api.fingerprint"))};
        std::string line;
        std::getline(fingerprint, line);
        BOOST_CHECK_EQUAL(line, rig.api->CertificateFingerprint());
        const Response health{client.Request("GET", "/v2/health")};
        BOOST_CHECK_EQUAL(health.status, 200);
        const UniValue h{Json(health.body)};
        BOOST_CHECK(!h["fenced"].get_bool());
        BOOST_CHECK_EQUAL(h["published_height"].getInt<uint64_t>(), 1U);
    }
    // POST alice's bid: ADMITTED with its id; the same bytes again: DUPLICATE; GET by id: PENDING, then INCLUDED after the slot.
    const MarketDescriptor m1{SimMarketM1()};
    const std::vector<unsigned char> bid{rig.alice->Place("bid", 1, m1, Side::BUY, TimeInForce::GTC, 100, 3, 1).value()};
    std::string action_id;
    {
        TlsClient client{port, TLS1_3_VERSION, TLS1_3_VERSION};
        const Response posted{client.Request("POST", "/v2/actions", rig.Frame(bid))};
        BOOST_REQUIRE_EQUAL(posted.status, 200);
        const UniValue reply{Json(posted.body)};
        BOOST_CHECK_EQUAL(reply["code"].get_str(), "ADMITTED");
        action_id = reply["action_id"].get_str();
        BOOST_CHECK_EQUAL(action_id.size(), 64U);
    }
    {
        TlsClient client{port, TLS1_3_VERSION, TLS1_3_VERSION};
        const Response again{client.Request("POST", "/v2/actions", rig.Frame(bid))};
        BOOST_REQUIRE_EQUAL(again.status, 200);
        BOOST_CHECK_EQUAL(Json(again.body)["code"].get_str(), "DUPLICATE");
    }
    {
        TlsClient client{port, TLS1_3_VERSION, TLS1_3_VERSION};
        const Response status{client.Request("GET", "/v2/actions/" + action_id)};
        BOOST_REQUIRE_EQUAL(status.status, 200);
        BOOST_CHECK_EQUAL(Json(status.body)["status"].get_str(), "PENDING");
    }
    RequireOk(rig.node->SealSlot(), "SealSlot 2");
    {
        TlsClient client{port, TLS1_3_VERSION, TLS1_3_VERSION};
        const Response status{client.Request("GET", "/v2/actions/" + action_id)};
        BOOST_REQUIRE_EQUAL(status.status, 200);
        const UniValue s{Json(status.body)};
        BOOST_CHECK_EQUAL(s["status"].get_str(), "INCLUDED");
        BOOST_CHECK_EQUAL(s["included"]["ref"]["height"].getInt<uint64_t>(), 2U);
        BOOST_CHECK_EQUAL(s["included"]["outcome"]["code"].get_str(), "RESTING");
        BOOST_CHECK(!s["included"]["envelope"].get_str().empty());
        // The status by the original bytes too.
        const Response by_bytes{client.Request("POST", "/v2/actions/status", rig.Frame(bid))};
        BOOST_REQUIRE_EQUAL(by_bytes.status, 200);
        BOOST_CHECK_EQUAL(Json(by_bytes.body)["status"].get_str(), "INCLUDED");
    }
    {
        TlsClient client{port, TLS1_3_VERSION, TLS1_3_VERSION};
        const Response state{client.Request("GET", "/v2/state/" + rig.alice->Account().id.GetHex())};
        BOOST_REQUIRE_EQUAL(state.status, 200);
        const UniValue s{Json(state.body)};
        BOOST_CHECK_EQUAL(s["status"].get_str(), "FOUND");
        BOOST_CHECK_EQUAL(s["head"]["label"].get_str(), "CERTIFIED");
        BOOST_CHECK_EQUAL(s["head"]["height"].getInt<uint64_t>(), 2U);
        BOOST_CHECK_EQUAL(s["witness"]["leaf"]["open_orders"].getInt<uint64_t>(), 1U);
        BOOST_CHECK(!s["witness"]["proof"]["encoded"].get_str().empty());
        const Response unknown{client.Request("GET", "/v2/state/" + std::string(64, '0'))};
        BOOST_CHECK_EQUAL(unknown.status, 200);
        BOOST_CHECK_EQUAL(Json(unknown.body)["status"].get_str(), "UNKNOWN");
        const Response bad{client.Request("GET", "/v2/state/zz")};
        BOOST_CHECK_EQUAL(bad.status, 400);
        const Response missing{client.Request("GET", "/v2/nothing")};
        BOOST_CHECK_EQUAL(missing.status, 404);
        const Response garbage{client.Request("POST", "/v2/actions", "not an action")};
        BOOST_CHECK_EQUAL(garbage.status, 200); // a definite admission answer
        BOOST_CHECK_NE(Json(garbage.body)["code"].get_str(), "ADMITTED"); // a definite refusal code (WRONG_DOMAIN here: A2 before the shape)
        const Response unknown_id{client.Request("GET", "/v2/actions/" + std::string(64, 'a'))};
        BOOST_CHECK_EQUAL(unknown_id.status, 404);
    }
    // A static document.
    rig.api->AddStatic("/v2/genesis", "application/json", "{\"hello\":1}");
    {
        TlsClient client{port, TLS1_3_VERSION, TLS1_3_VERSION};
        const Response genesis{client.Request("GET", "/v2/genesis")};
        BOOST_CHECK_EQUAL(genesis.status, 200);
        BOOST_CHECK_EQUAL(genesis.body, "{\"hello\":1}");
    }
    // The stream: a snapshot of slot 2, a heartbeat, then slot 3 as a delta.
    {
        TlsClient client{port, TLS1_3_VERSION, TLS1_3_VERSION};
        std::thread sealer{[&] {
            std::this_thread::sleep_for(std::chrono::milliseconds{400});
            RequireOk(rig.node->SealSlot(), "SealSlot 3");
        }};
        const std::string events{client.Stream("/v2/stream?channel=slots", "\"head_slot\":3", std::chrono::milliseconds{5'000})};
        sealer.join();
        BOOST_CHECK(events.find("event: snapshot") != std::string::npos);
        BOOST_CHECK(events.find("event: heartbeat") != std::string::npos);
        BOOST_CHECK(events.find("event: delta") != std::string::npos);
        BOOST_CHECK(events.find("id: " + std::to_string(rig.node->Seat().Streams().StreamEpoch()) + ":1:2") != std::string::npos);
        BOOST_CHECK(events.find("\"channel\":\"slots\"") != std::string::npos);
    }
    {
        TlsClient client{port, TLS1_3_VERSION, TLS1_3_VERSION};
        const Response bad{client.Request("GET", "/v2/stream?channel=nope")};
        BOOST_CHECK_EQUAL(bad.status, 400);
        const Response filter{client.Request("GET", "/v2/stream?channel=account")};
        BOOST_CHECK_EQUAL(filter.status, 400);
    }
    const HttpsSseStatus status{rig.api->Status()};
    BOOST_CHECK_GE(status.requests_served, 12U);
    BOOST_CHECK_EQUAL(status.port, port);
}

BOOST_AUTO_TEST_CASE(older_tls_and_plaintext_are_refused)
{
    Rig rig;
    const uint16_t port{rig.api->Port()};
    TlsClient old{port, TLS1_2_VERSION, TLS1_2_VERSION};
    BOOST_CHECK(!old.Connected());
    TlsClient fresh{port, TLS1_3_VERSION, TLS1_3_VERSION};
    BOOST_CHECK(fresh.Connected());
    // Plaintext: the server speaks TLS only, so an HTTP request gets no HTTP answer.
    const int fd{::socket(AF_INET, SOCK_STREAM, 0)};
    BOOST_REQUIRE(fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    BOOST_REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    const std::string request{"GET /v2/health HTTP/1.0\r\n\r\n"};
    BOOST_REQUIRE(::send(fd, request.data(), request.size(), 0) == static_cast<ssize_t>(request.size()));
    timeval tv{1, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char buf[256];
    const ssize_t n{::recv(fd, buf, sizeof(buf), 0)};
    ::close(fd);
    const bool no_http{n <= 0 || std::string(buf, static_cast<size_t>(n)).find("HTTP/1.") == std::string::npos};
    BOOST_CHECK(no_http);
    // Refusals at Create.
    HttpsSseConfig zero_rtt;
    zero_rtt.zero_rtt = true;
    RequireRefusal(HttpsSseApi::Create(zero_rtt, rig.node->Api()), ErrorCode::INVALID_INPUT, HTTPS_ZERO_RTT, "0-RTT");
    HttpsSseConfig no_cert;
    RequireRefusal(HttpsSseApi::Create(no_cert, rig.node->Api()), ErrorCode::INVALID_INPUT, HTTPS_CERTIFICATE, "no certificate");
}

BOOST_AUTO_TEST_CASE(limits_and_timeouts_refuse_and_never_leak)
{
    {
        HttpsSseConfig config;
        config.max_connections_per_ip = 2;
        Rig rig{config};
        const uint16_t port{rig.api->Port()};
        // Two streams hold the per-IP budget; a third request is refused with 429 while they are open.
        TlsClient one{port, TLS1_3_VERSION, TLS1_3_VERSION};
        TlsClient two{port, TLS1_3_VERSION, TLS1_3_VERSION};
        (void)one.Stream("/v2/stream?channel=slots", "event: snapshot", std::chrono::milliseconds{3'000});
        (void)two.Stream("/v2/stream?channel=slots", "event: snapshot", std::chrono::milliseconds{3'000});
        TlsClient three{port, TLS1_3_VERSION, TLS1_3_VERSION};
        const Response refused{three.Request("GET", "/v2/health")};
        BOOST_CHECK_EQUAL(refused.status, 429);
        BOOST_CHECK_GE(rig.api->Status().refused, 1U);
        BOOST_CHECK_EQUAL(rig.api->Status().streams, 2U);
    }
    {
        // Without the node's pump a POST times out with 504; once the node pumps, the reply is taken: no open request stays behind.
        HttpsSseConfig config;
        config.reply_deadline_ms = 50;
        Rig rig{config};
        rig.pumping = false;
        if (rig.pumper.joinable()) rig.pumper.join();
        const MarketDescriptor m1{SimMarketM1()};
        const std::vector<unsigned char> bid{rig.alice->Place("late", 1, m1, Side::BUY, TimeInForce::GTC, 100, 1, 1).value()};
        TlsClient client{rig.api->Port(), TLS1_3_VERSION, TLS1_3_VERSION};
        const Response timed_out{client.Request("POST", "/v2/actions", rig.Frame(bid))};
        BOOST_CHECK_EQUAL(timed_out.status, 504);
        BOOST_CHECK_EQUAL(rig.node->Api().OpenRequests(), 1U);
        RequireOk(rig.node->Pump(4), "Pump");
        rig.api->Notify();
        const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{3}};
        while (rig.node->Api().OpenRequests() > 0 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        BOOST_CHECK_EQUAL(rig.node->Api().OpenRequests(), 0U);
        // The action was admitted meanwhile, so its status is known afterwards (the pump running again).
        rig.StartPumper();
        TlsClient later{rig.api->Port(), TLS1_3_VERSION, TLS1_3_VERSION};
        const Response status{later.Request("POST", "/v2/actions/status", rig.Frame(bid))};
        BOOST_CHECK_EQUAL(status.status, 200);
        BOOST_CHECK_EQUAL(Json(status.body)["status"].get_str(), "PENDING");
    }
}

BOOST_AUTO_TEST_CASE(a_gap_closes_streams_cleanly_and_new_readers_are_served)
{
    // Review of 2026-11-16, defect 5: a gap closed the stream from inside the loop over the streams map, erasing the
    // element the loop was on. Two readers fall behind at once (the node seals more slots than the hub queues
    // between two pumps); both streams end with a gap event, the map survives, and a new reader is served.
    HttpsSseConfig config;
    SimNodeConfig node_config;
    node_config.streams.max_queued_events = 8;
    Rig rig{config, node_config};
    const uint16_t port{rig.api->Port()};
    TlsClient one{port, TLS1_3_VERSION, TLS1_3_VERSION};
    TlsClient two{port, TLS1_3_VERSION, TLS1_3_VERSION};
    BOOST_CHECK(one.Stream("/v2/stream?channel=slots", "event: snapshot", std::chrono::milliseconds{3'000}).find("event: snapshot") != std::string::npos);
    BOOST_CHECK(two.Stream("/v2/stream?channel=slots", "event: snapshot", std::chrono::milliseconds{3'000}).find("event: snapshot") != std::string::npos);
    BOOST_CHECK_EQUAL(rig.api->Status().streams, 2U);
    // Hold delivery across the HTTPS timer's own pumps, so both queues overflow the cap of eight.
    rig.pumping = false;
    if (rig.pumper.joinable()) rig.pumper.join();
    rig.backend->SetStreamDelivery(false);
    for (int i{0}; i < 12; ++i) RequireOk(rig.node->SealSlot(), "SealSlot");
    rig.backend->SetStreamDelivery(true);
    rig.api->Notify();
    const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{5}};
    while (rig.api->Status().streams > 0 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds{5});
    BOOST_CHECK_EQUAL(rig.api->Status().streams, 0U);
    BOOST_CHECK(one.ReadStreamEnd(std::chrono::milliseconds{2'000}).find("event: gap\n") != std::string::npos);
    BOOST_CHECK(two.ReadStreamEnd(std::chrono::milliseconds{2'000}).find("event: gap\n") != std::string::npos);
    rig.StartPumper();
    TlsClient later{port, TLS1_3_VERSION, TLS1_3_VERSION};
    BOOST_CHECK(later.Stream("/v2/stream?channel=slots", "event: snapshot", std::chrono::milliseconds{3'000}).find("event: snapshot") != std::string::npos);
    BOOST_CHECK_EQUAL(rig.api->Status().streams, 1U);
}

BOOST_AUTO_TEST_CASE(a_slow_reader_holds_events_in_the_hub_not_in_memory)
{
    // Review of 2026-11-16, lead R2 (confirmed): events went into libevent's output buffer however slowly the client
    // read, so memory grew with the reader's lag and the hub's gap never came. Once stream_output_bytes are queued to a
    // connection its events wait in the hub; the hub's cap then ends the stream with a gap.
    HttpsSseConfig config;
    config.stream_output_bytes = 4 * 1024;
    SimNodeConfig node_config;
    node_config.streams.max_queued_events = 64;
    Rig rig{config, node_config};
    const uint16_t port{rig.api->Port()};
    TlsClient slow{port, TLS1_3_VERSION, TLS1_3_VERSION};
    BOOST_CHECK(slow.Stream("/v2/stream?channel=slots", "event: snapshot", std::chrono::milliseconds{3'000}).find("event: snapshot") != std::string::npos);
    // The reader stops reading; the node goes on sealing until the socket buffers are full and the hub's queue overflows.
    size_t most_queued{0};
    const auto deadline{std::chrono::steady_clock::now() + std::chrono::seconds{30}};
    while (rig.api->Status().streams > 0 && std::chrono::steady_clock::now() < deadline) {
        for (int i{0}; i < 50; ++i) RequireOk(rig.node->SealSlot(), "SealSlot");
        rig.api->Notify();
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
        most_queued = std::max(most_queued, rig.api->Status().stream_output_bytes);
    }
    BOOST_CHECK_EQUAL(rig.api->Status().streams, 0U);
    // Bounded by the cap plus one round of events; the lag itself stayed in the hub.
    BOOST_CHECK_LE(most_queued, config.stream_output_bytes + 64 * 1024);
    BOOST_CHECK(slow.ReadStreamEnd(std::chrono::milliseconds{3'000}).find("event: gap\n") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(stop_right_after_create_returns)
{
    // Review of 2026-11-16 (a reviewer's lead, confirmed): a Stop before the loop thread entered event_base_loop was lost,
    // because libevent clears a loopbreak on entry, and join never returned. Stop now asks the loop to stop from inside.
    Rig rig;
    for (int i{0}; i < 20; ++i) {
        HttpsSseConfig config;
        config.profile = rig.node->Profile();
        config.dev_self_signed = true;
        config.self_signed_dir = fs::PathToString(rig.dir);
        Result<std::unique_ptr<HttpsSseApi>> api{HttpsSseApi::Create(config, rig.node->Api())};
        RequireOk(api, "Create");
        const auto started{std::chrono::steady_clock::now()};
        (*api)->Stop();
        BOOST_CHECK_LT(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count(), 2'000);
    }
}

BOOST_AUTO_TEST_CASE(a_missing_dev_key_is_reported_without_replacing_the_certificate)
{
    Rig rig;
    rig.api->Stop();
    const fs::path key{rig.dir / fs::u8path("api.key")};
    const fs::path certificate{rig.dir / fs::u8path("api.crt")};
    const auto read_certificate{[&] {
        std::ifstream file{fs::PathToString(certificate)};
        return std::string{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    }};
    const std::string before{read_certificate()};
    BOOST_REQUIRE(!before.empty());
    BOOST_REQUIRE(fs::remove(key));
    HttpsSseConfig config;
    config.profile = rig.node->Profile();
    config.dev_self_signed = true;
    config.self_signed_dir = fs::PathToString(rig.dir);
    RequireRefusal(HttpsSseApi::Create(config, rig.node->Api()), ErrorCode::INVALID_INPUT, HTTPS_CERTIFICATE, "incomplete pair");
    BOOST_CHECK(!fs::exists(key));
    BOOST_CHECK_EQUAL(read_certificate(), before);
}

BOOST_AUTO_TEST_CASE(a_saved_dev_identity_is_reused_and_its_key_is_private)
{
    Rig rig;
    const std::string fingerprint{rig.api->CertificateFingerprint()};
    rig.api->Stop();
    const std::string key{fs::PathToString(rig.dir / fs::u8path("api.key"))};
    BOOST_REQUIRE_EQUAL(::chmod(key.c_str(), 0644), 0);

    HttpsSseConfig config;
    config.profile = rig.node->Profile();
    config.dev_self_signed = true;
    config.self_signed_dir = fs::PathToString(rig.dir);
    Result<std::unique_ptr<HttpsSseApi>> restarted{HttpsSseApi::Create(config, rig.node->Api())};
    RequireOk(restarted, "reload saved TLS identity");
    BOOST_CHECK_EQUAL((*restarted)->CertificateFingerprint(), fingerprint);
    struct stat info{};
    BOOST_REQUIRE_EQUAL(::stat(key.c_str(), &info), 0);
    BOOST_CHECK_EQUAL(info.st_mode & 0777, 0600);
}

BOOST_AUTO_TEST_SUITE_END()

// Copyright (c) 2026 The B3 developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <flowmesh2/netio/b3_regtest_feed.h>

#include <flowmesh2/core/state_root.h>
#include <univalue.h>
#include <util/chaintype.h>
#include <util/strencodings.h>

#include <event2/buffer.h>
#include <event2/event.h>
#include <event2/http.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace flowmesh2::netio {
namespace {

constexpr Error RPC_UNAVAILABLE{ErrorCode::NEED_DATA, "B3 regtest RPC is unavailable"};
constexpr Error RPC_REJECTED{ErrorCode::VERIFY_FAILED, "B3 regtest RPC refused the finalized feed request"};
constexpr Error BAD_FEED{ErrorCode::VERIFY_FAILED, "inconsistent B3 regtest finalized feed"};
constexpr Error BAD_VAULT{ErrorCode::VERIFY_FAILED, "B3 regtest vault does not match FlowMesh genesis"};

struct Response {
    event_base* loop;
    int status{0};
    std::string body;
};

void RequestDone(evhttp_request* req, void* context)
{
    auto& reply{*static_cast<Response*>(context)};
    if (req != nullptr) {
        reply.status = evhttp_request_get_response_code(req);
        evbuffer* buf{evhttp_request_get_input_buffer(req)};
        if (const size_t size{evbuffer_get_length(buf)}; size != 0) {
            if (const auto* body{evbuffer_pullup(buf, -1)}; body != nullptr) {
                reply.body.assign(reinterpret_cast<const char*>(body), size);
            }
        }
    }
    event_base_loopbreak(reply.loop);
}

Result<UniValue> Fetch(uint16_t port, const fs::path& cookie, const Anchor& after, uint32_t depth)
{
    std::ifstream file{static_cast<const std::filesystem::path&>(cookie)};
    std::array<char, 512> credentials{};
    if (!file.getline(credentials.data(), credentials.size()) || !std::string_view{credentials.data()}.starts_with("__cookie__:")) {
        return Error{ErrorCode::INVALID_INPUT, "could not read the B3 regtest RPC cookie"};
    }
    const std::string auth{"Basic " + EncodeBase64(std::string_view{credentials.data()})};

    UniValue params{UniValue::VARR};
    params.push_back(UniValue{static_cast<uint64_t>(after.height)});
    params.push_back(UniValue{after.hash.GetHex()});
    params.push_back(UniValue{static_cast<uint64_t>(depth)});
    params.push_back(UniValue{static_cast<uint64_t>(B3RegtestFeed::BATCH_SIZE)});
    UniValue json{UniValue::VOBJ};
    json.pushKV("jsonrpc", UniValue{"2.0"});
    json.pushKV("id", UniValue{1});
    json.pushKV("method", UniValue{"getfm2regtestchain"});
    json.pushKV("params", std::move(params));
    const std::string body{json.write()};

    std::unique_ptr<event_base, decltype(&event_base_free)> base{event_base_new(), event_base_free};
    if (!base) return RPC_UNAVAILABLE;
    Response response{base.get(), 0, {}};
    std::unique_ptr<evhttp_connection, decltype(&evhttp_connection_free)> conn{
        evhttp_connection_base_new(base.get(), nullptr, "127.0.0.1", port), evhttp_connection_free};
    if (!conn) return RPC_UNAVAILABLE;
    evhttp_connection_set_timeout(conn.get(), 5);
    evhttp_connection_set_max_body_size(conn.get(), 32 * 1024 * 1024);
    evhttp_connection_set_retries(conn.get(), 0);
    std::unique_ptr<evhttp_request, decltype(&evhttp_request_free)> req{
        evhttp_request_new(RequestDone, &response), evhttp_request_free};
    if (!req) return RPC_UNAVAILABLE;
    evkeyvalq* headers{evhttp_request_get_output_headers(req.get())};
    if (evhttp_add_header(headers, "Host", "127.0.0.1") != 0 || evhttp_add_header(headers, "Connection", "close") != 0 ||
        evhttp_add_header(headers, "Content-Type", "application/json") != 0 ||
        evhttp_add_header(headers, "Authorization", auth.c_str()) != 0 ||
        evbuffer_add(evhttp_request_get_output_buffer(req.get()), body.data(), body.size()) != 0) return RPC_UNAVAILABLE;
    if (evhttp_make_request(conn.get(), req.release(), EVHTTP_REQ_POST, "/") != 0) return RPC_UNAVAILABLE;
    const timeval deadline{6, 0};
    if (event_base_loopexit(base.get(), &deadline) != 0 || event_base_dispatch(base.get()) < 0 || response.status == 0) return RPC_UNAVAILABLE;
    UniValue answer;
    if (response.status != 200 || !answer.read(response.body) || !answer.isObject() || !answer["error"].isNull() ||
        answer["id"].getValStr() != "1" || !answer["result"].isObject()) return RPC_REJECTED;
    return Ok(answer["result"]);
}

template <typename Integer>
bool ReadNumber(const UniValue& value, Integer& result)
{
    if (!value.isNum()) return false;
    const std::string& input{value.getValStr()};
    const auto [end, err]{std::from_chars(input.data(), input.data() + input.size(), result)};
    return err == std::errc{} && end == input.data() + input.size();
}

std::optional<uint256> ReadHash(const UniValue& value)
{
    if (!value.isStr()) return std::nullopt;
    const auto hash{uint256::FromHex(value.get_str())};
    return hash && !hash->IsNull() ? hash : std::nullopt;
}

std::optional<Anchor> ReadAnchor(const UniValue& value)
{
    if (!value.isObject()) return std::nullopt;
    uint32_t height{0};
    if (!ReadNumber(value["height"], height) || height == std::numeric_limits<uint32_t>::max()) return std::nullopt;
    const auto hash{ReadHash(value["hash"])};
    if (!hash) return std::nullopt;
    return Anchor{height, *hash};
}

} // namespace

B3RegtestFeed::B3RegtestFeed(uint16_t port, fs::path cookie, const uint256& vault, uint32_t depth)
    : m_port{port}, m_cookie{std::move(cookie)}, m_vault{vault}, m_depth{depth}
{
}

Result<size_t> B3RegtestFeed::Poll(chain::B3dFinalizedAdapter& adapter) const
{
    if (adapter.Network().chain != ChainType::REGTEST || adapter.MinDepth() != 0) return BAD_FEED;
    Anchor previous{adapter.Tip()};
    Result<UniValue> reply{Fetch(m_port, m_cookie, previous, m_depth)};
    if (!reply.has_value()) return reply.error();
    if (ReadHash((*reply)["vault_id"]) != m_vault) return BAD_VAULT;

    const auto tip{ReadAnchor((*reply)["tip"])};
    if (!tip || !reply->exists("pin")) return BAD_FEED;
    const auto pin{ReadAnchor((*reply)["pin"])};
    if ((!pin && !(*reply)["pin"].isNull()) || (pin && (pin->height > tip->height || (pin->height == tip->height && pin->hash != tip->hash)))) {
        return BAD_FEED;
    }
    const uint32_t eligible{pin && tip->height >= m_depth ? std::min(pin->height, tip->height - m_depth) : 0};
    if ((previous.height != 0 && (!pin || previous.height > pin->height)) ||
        (pin && previous.height == pin->height && previous.hash != pin->hash) ||
        (previous.height == tip->height && previous.hash != tip->hash)) return BAD_FEED;
    const UniValue& blocks{(*reply)["blocks"]};
    const uint32_t pending{eligible > previous.height ? eligible - previous.height : 0};
    if (!blocks.isArray() || blocks.size() != std::min<size_t>(BATCH_SIZE, pending)) return BAD_FEED;

    const uint256 profile{adapter.CurrentAuthority().profile_hash};
    const AccountId seat_pool{SeatPoolAccount(profile)};
    const AccountId treasury{TreasuryAccount(profile)};
    for (size_t i{0}; i < blocks.size(); ++i) {
        const UniValue& block{blocks[i]};
        const auto next{ReadAnchor(block)};
        if (!next || next->height != previous.height + 1 || ReadHash(block["parent"]) != previous.hash ||
            (pin && next->height == pin->height && next->hash != pin->hash) || (next->height == tip->height && next->hash != tip->hash)) return BAD_FEED;
        const UniValue& deposits{block["deposits"]};
        if (!deposits.isArray() || deposits.size() > std::numeric_limits<uint32_t>::max()) return BAD_FEED;
        std::vector<Fact> facts;
        for (size_t j{0}; j < deposits.size(); ++j) {
            const UniValue& deposit{deposits[j]};
            const auto txid{ReadHash(deposit["txid"])};
            const auto account{ReadHash(deposit["account"])};
            uint32_t index{0};
            Atoms amount{0};
            if (!txid || !account || !ReadNumber(deposit["vout"], index) || !ReadNumber(deposit["amount"], amount) ||
                amount <= 0 || !InAtomRange(amount)) return BAD_FEED;
            const AccountId beneficiary{*account};
            if (beneficiary == seat_pool || beneficiary == treasury) continue; // protocol accounts are not deposit beneficiaries
            facts.emplace_back(DepositFact{FactCursor{next->height, static_cast<uint32_t>(facts.size())}, Outpoint{*txid, index},
                                          beneficiary, AssetId::Native(), amount});
        }
        if (const Result<void> connected{adapter.OnConnected(chain::ChainBlock{*next, previous.hash, std::move(facts), std::nullopt})};
            !connected.has_value()) return connected.error();
        // The RPC delivered only the already deep, durably finalized prefix.
        if (const Result<void> pinned{adapter.OnFinalized(*next)}; !pinned.has_value()) return pinned.error();
        previous = *next;
    }
    return Ok(blocks.size());
}

} // namespace flowmesh2::netio

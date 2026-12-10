// Copyright (c) 2026 The B3 developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <flowmesh2/cli/signer.h>

#include <flowmesh2/netio/api_json.h>
#include <flowmesh2/netio/local_files.h>
#include <random.h>
#include <support/cleanse.h>

#include <array>
#include <optional>
#include <string_view>

namespace flowmesh2::cli {

ClientKey::ClientKey(CKey key) : m_key{std::move(key)}, m_xonly{m_key.GetPubKey()}, m_account{AccountId::FromKey(m_xonly)} {}

Result<ClientKey> ClientKey::Generate(const fs::path& file)
{
    if (fs::exists(file)) return Error{ErrorCode::INVALID_INPUT, KEY_EXISTS};
    CKey key;
    key.MakeNewKey(true);
    std::array<unsigned char, 32> bytes{};
    std::copy(key.begin(), key.end(), reinterpret_cast<std::byte*>(bytes.data()));
    std::string line{netio::ToHex(bytes) + "\n"};
    memory_cleanse(bytes.data(), bytes.size());
    const bool ok{netio::WriteNewLocalFile(file, line, netio::LocalFileAccess::PRIVATE)};
    memory_cleanse(line.data(), line.size());
    if (!ok) return Error{ErrorCode::STORAGE_FATAL, KEY_WRITE_FAILED};
    return Ok(ClientKey{key});
}

Result<ClientKey> ClientKey::Load(const fs::path& file)
{
    const auto opened{netio::OpenPrivateFile(file)};
    if (!opened.has_value()) {
        if (opened.error().code == ErrorCode::INVALID_INPUT) return Error{ErrorCode::INVALID_INPUT, KEY_MODE};
        return Error{ErrorCode::DECODE, KEY_FILE};
    }
    // Read from the same file whose ownership and permissions were checked.
    std::array<char, 128> text{};
    std::setvbuf(*opened, nullptr, _IONBF, 0);
    const size_t got{std::fread(text.data(), 1, text.size(), *opened)};
    const bool read{std::ferror(*opened) == 0 && got != 0 && got != text.size()};
    std::fclose(*opened);
    if (!read) {
        memory_cleanse(text.data(), text.size());
        return Error{ErrorCode::DECODE, KEY_FILE};
    }
    std::string_view hex{text.data(), got};
    while (!hex.empty() && (hex.back() == '\n' || hex.back() == '\r' || hex.back() == ' ')) hex.remove_suffix(1);
    std::optional<std::vector<unsigned char>> bytes{netio::FromHex(hex)};
    memory_cleanse(text.data(), text.size());
    if (!bytes.has_value() || bytes->size() != 32) {
        if (bytes.has_value()) memory_cleanse(bytes->data(), bytes->size());
        return Error{ErrorCode::DECODE, KEY_FILE};
    }
    CKey key;
    key.Set(bytes->begin(), bytes->end(), true);
    memory_cleanse(bytes->data(), bytes->size());
    if (!key.IsValid()) return Error{ErrorCode::INVALID_INPUT, KEY_INVALID};
    return Ok(ClientKey{key});
}

Result<std::vector<unsigned char>> ClientKey::SignAction(ActionV2 action) const
{
    action.signer = m_xonly;
    const ActionId id{action.Id()};
    const uint256 aux{GetRandHash()};
    if (!m_key.SignSchnorr(id.id, action.sig, /*merkle_root=*/nullptr, aux)) return Error{ErrorCode::INVARIANT, KEY_SIGN};
    return Ok(action.Encode());
}

} // namespace flowmesh2::cli

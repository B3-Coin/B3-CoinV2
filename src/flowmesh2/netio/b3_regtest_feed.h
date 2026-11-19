// Copyright (c) 2026 The B3 developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef B3_FLOWMESH2_NETIO_B3_REGTEST_FEED_H
#define B3_FLOWMESH2_NETIO_B3_REGTEST_FEED_H

#include <flowmesh2/chain/b3d_adapter.h>
#include <util/fs.h>

#include <cstddef>
#include <cstdint>

namespace flowmesh2::netio {

//! Isolated regtest input over cookie-authenticated loopback RPC. Only blocks
//! below B3's durable finality pin and the configured depth reach the adapter.
class B3RegtestFeed
{
public:
    static constexpr size_t BATCH_SIZE{8};
    B3RegtestFeed(uint16_t port, fs::path cookie, const uint256& vault, uint32_t depth);
    Result<size_t> Poll(chain::B3dFinalizedAdapter& adapter) const;

private:
    uint16_t m_port;
    fs::path m_cookie;
    uint256 m_vault;
    uint32_t m_depth;
};

} // namespace flowmesh2::netio

#endif // B3_FLOWMESH2_NETIO_B3_REGTEST_FEED_H

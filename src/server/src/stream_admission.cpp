#include "stream_admission.hpp"

#include <stdexcept>

#include <asio.hpp>
#include <spdlog/spdlog.h>

namespace dcn::server
{
    StreamAdmission::StreamAdmission(const std::size_t total, const std::size_t per_peer)
        : _total(total), _per_peer(per_peer)
    {
        if(total == 0 || per_peer == 0) throw std::invalid_argument("SSE limits must be positive");
    }

    std::expected<std::unique_ptr<StreamAdmission::Lease>, StreamAdmission::Rejection> StreamAdmission::acquire(
        const std::string & peer)
    {
        std::lock_guard lock(_mutex);
        const auto it = _peers.find(peer);
        if(it != _peers.end() && it->second >= _per_peer)
        {
            // A reverse proxy the server does not trust as one makes every client behind it
            // this one loopback peer.
            std::error_code error;
            const auto address = asio::ip::make_address(peer, error);
            if(!error && address.is_loopback())
            {
                std::call_once(_loopback_limit_reported, [&peer] {
                    spdlog::warn("SSE client {} reached its stream limit. If the server is behind a reverse proxy, "
                        "list the proxy in --trusted-proxies, or every client behind it shares this one limit", peer);
                });
            }
            return std::unexpected(Rejection::PEER_LIMIT);
        }
        if(_active >= _total) return std::unexpected(Rejection::CAPACITY);

        auto lease = std::unique_ptr<Lease>(new Lease(*this, peer));
        ++_peers[peer];
        ++_active;
        return lease;
    }

    StreamAdmission::Lease::~Lease()
    {
        std::lock_guard lock(_admission._mutex);
        const auto it = _admission._peers.find(_peer);
        if(--it->second == 0) _admission._peers.erase(it);
        --_admission._active;
    }
}

#pragma once

#include <expected>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace dcn::server
{
    class StreamAdmission
    {
    public:
        enum class Rejection { PEER_LIMIT, CAPACITY };
        class Lease
        {
        public:
            ~Lease();
            Lease(const Lease &) = delete;
            Lease & operator=(const Lease &) = delete;
        private:
            friend class StreamAdmission;
            Lease(StreamAdmission & admission, std::string peer) : _admission(admission), _peer(std::move(peer)) {}
            StreamAdmission & _admission;
            std::string _peer;
        };

        explicit StreamAdmission(std::size_t total = 256, std::size_t per_peer = 16);

        // `peer` is the client key of the request (see clientKey).
        std::expected<std::unique_ptr<Lease>, Rejection> acquire(const std::string & peer);

    private:
        std::mutex _mutex;
        // Streams per client; a client is erased with its last stream, so size <= _active.
        std::map<std::string, std::size_t> _peers;
        std::size_t _active = 0;
        std::size_t _total;
        std::size_t _per_peer;
        std::once_flag _loopback_limit_reported;
    };
}

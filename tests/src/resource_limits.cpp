#include "unit-tests.hpp"

#include <array>
#include <limits>
#include <thread>
#include "loader.hpp"
#include "logging.hpp"
#include "server.hpp"
#include "storage_admission.hpp"
#include "stream_admission.hpp"
#include "temporary_directory.hpp"
#include "test_connector_helpers.hpp"

using namespace dcn;
using dcn::tests::helpers::runAwaitable;

namespace
{
    // Never read: a refused stream ends before the feed is consulted.
    struct NoFeed final : feed::IFeedRepository
    {
        feed::FeedPage getFeedPage(const feed::FeedQuery &) const override { return {}; }
        feed::StreamPage getStreamPage(const feed::StreamQuery &) const override { return {}; }
        std::int64_t minAvailableStreamSeq() const override { return 0; }
    };
}

TEST(ResourceLimits, StreamsEnforcePeerAndTotalCapacityAndRelease)
{
    server::StreamAdmission admission(3, 2);
    auto first = admission.acquire("192.0.2.1");
    ASSERT_TRUE(first);
    auto second = admission.acquire("192.0.2.1");
    ASSERT_TRUE(second);
    EXPECT_EQ(admission.acquire("192.0.2.1").error(), server::StreamAdmission::Rejection::PEER_LIMIT);
    auto third = admission.acquire("192.0.2.2");
    ASSERT_TRUE(third);
    EXPECT_EQ(admission.acquire("192.0.2.3").error(), server::StreamAdmission::Rejection::CAPACITY);
    first->reset();
    auto fourth = admission.acquire("192.0.2.2");
    ASSERT_TRUE(fourth);
    EXPECT_EQ(admission.acquire("192.0.2.1").error(), server::StreamAdmission::Rejection::CAPACITY);
}

TEST(ResourceLimits, StreamReconnectsImmediatelyAfterRelease)
{
    server::StreamAdmission admission(1, 1);
    for(int reconnect = 0; reconnect < 3; ++reconnect)
    {
        auto lease = admission.acquire("192.0.2.1");
        ASSERT_TRUE(lease);
        EXPECT_EQ(admission.acquire("192.0.2.1").error(), server::StreamAdmission::Rejection::PEER_LIMIT);
    }
}

// In a parent other users share, the directory is a direct child under an unpredictable name,
// never inside a fixed subdirectory that someone else could have created first.
TEST(ResourceLimits, TemporaryDirectoryIsAPrefixedChildRemovedWithIt)
{
    utils::TemporaryDirectory parent(std::filesystem::temp_directory_path());
    const std::string_view prefix = "dcn-probe-";
    std::filesystem::path path;
    {
        utils::TemporaryDirectory directory(parent.path(), prefix);
        path = directory.path();
        EXPECT_TRUE(std::filesystem::is_directory(path));
        EXPECT_EQ(path.parent_path(), parent.path());
        EXPECT_TRUE(path.filename().string().starts_with(prefix)) << path.string();
        EXPECT_EQ(path.filename().string().size(), prefix.size() + 8) << path.string();
        utils::TemporaryDirectory sibling(parent.path(), prefix);
        EXPECT_NE(sibling.path(), path);
    }
    EXPECT_FALSE(std::filesystem::exists(path));
}

TEST(ResourceLimits, StorageSerializesWritersAndReleasesFailedAdmission)
{
    utils::TemporaryDirectory root(std::filesystem::temp_directory_path());
    const std::string author = "0x0000000000000000000000000000000000000001";
    loader::StorageAdmission admission;
    admission.limits.free_bytes = 0;
    auto now = std::chrono::steady_clock::now();
    const auto admit = [&](const std::string & account, const std::uintmax_t bytes) {
        return admission.acquire(root.path(), account, "", bytes, now += 2s);
    };
    using Kind = pt::PTDeployError::Kind;
    const auto refusal = [](const auto & admitted) { return admitted ? Kind::UNKNOWN : admitted.error().kind; };
    auto first = admit(author, 100);
    ASSERT_TRUE(first) << std::format("{}", first.error().kind);
    const auto busy = admit(author, 100);
    ASSERT_EQ(refusal(busy), Kind::STORAGE_BUSY);
    EXPECT_EQ(busy.error().retry_after, 1s);
    first->reset();
    EXPECT_EQ(refusal(admit("invalid", 100)), Kind::INVALID_INPUT);
    EXPECT_EQ(refusal(admit(author, loader::MAX_LOCAL_DEFINITION_BYTES + 1)), Kind::DEFINITION_TOO_LARGE);
    // Refused requests do not delay the next creation.
    EXPECT_FALSE(admission.acquire(root.path(), "invalid", "", 100, now));
    EXPECT_TRUE(admission.acquire(root.path(), author, "", 100, now));
    const auto paced = admission.acquire(root.path(), author, "", 100, now + 500ms);
    ASSERT_EQ(refusal(paced), Kind::STORAGE_RATE_LIMITED);
    EXPECT_EQ(paced.error().retry_after, 1s);
    EXPECT_TRUE(admit(author, 100));
    EXPECT_EQ(refusal(admission.acquire(root.path(), author, "", 100, now)), Kind::STORAGE_RATE_LIMITED);
    admission.limits.free_bytes = std::numeric_limits<std::uintmax_t>::max();
    EXPECT_EQ(refusal(admit(author, 100)), Kind::STORAGE_LIMIT);
    // Storage the server cannot inspect is its own fault, answered 500, not exhausted capacity.
    admission.limits.free_bytes = 0;
    const auto uninspectable = admission.acquire(root.path() / "missing", author, "", 100, now += 2s);
    ASSERT_FALSE(uninspectable);
    EXPECT_EQ(uninspectable.error().kind, Kind::UNKNOWN);
    EXPECT_TRUE(admit(author, 100));
}

// An author waits after its creation at least as long as it held the slot, so back-to-back
// slow creations from one author leave the slot free for others in between.
TEST(ResourceLimits, StorageAuthorWaitsAsLongAsItHeldTheSlot)
{
    utils::TemporaryDirectory root(std::filesystem::temp_directory_path());
    const std::string author = "0x0000000000000000000000000000000000000001";
    const std::string other = "0x0000000000000000000000000000000000000002";
    loader::StorageAdmission admission;
    admission.limits.free_bytes = 0;
    admission.limits.interval = 50ms;
    const auto start = std::chrono::steady_clock::now();
    {
        auto lease = admission.acquire(root.path(), author, "", 100, start);
        ASSERT_TRUE(lease) << std::format("{}", lease.error().kind);
        std::this_thread::sleep_for(200ms);
    }
    // Held for at least 200ms: paced until at least 400ms after the start.
    const auto paced = admission.acquire(root.path(), author, "", 100, start + 300ms);
    ASSERT_FALSE(paced);
    EXPECT_EQ(paced.error().kind, pt::PTDeployError::Kind::STORAGE_RATE_LIMITED);
    EXPECT_GE(paced.error().retry_after, 1s);
    EXPECT_TRUE(admission.acquire(root.path(), other, "", 100, start + 300ms));
    EXPECT_TRUE(admission.acquire(root.path(), author, "", 100, start + 10s));
}

TEST(ResourceLimits, StorageCountsPersistedDefinitionsAndOtherFilesAcrossAdmissions)
{
    utils::TemporaryDirectory root(std::filesystem::temp_directory_path());
    const std::string author = "0x0000000000000000000000000000000000000001";
    const std::string other = "0x0000000000000000000000000000000000000002";
    const auto definition = json{{"author", author}}.dump();
    ASSERT_TRUE(file::writeFileDurably(root.path() / "transformations" / "A.json", definition));
    ASSERT_TRUE(file::writeFileDurably(root.path() / "conditions" / "B.json", definition));
    loader::StorageAdmission admission;
    admission.limits.free_bytes = 0;
    admission.limits.rescan = {};
    auto now = std::chrono::steady_clock::now();
    const auto admit = [&](const std::string & account, const std::uintmax_t bytes) {
        return admission.acquire(root.path(), account, "", bytes, now += 2s);
    };
    admission.limits.author_entities = 2;
    const auto over_count = admit(author, 100);
    ASSERT_FALSE(over_count);
    EXPECT_EQ(over_count.error().kind, pt::PTDeployError::Kind::STORAGE_AUTHOR_QUOTA);
    EXPECT_TRUE(admit(other, 100));
    admission.limits.author_entities = 3;
    admission.limits.author_definition_bytes = 2 * definition.size() + 99;
    const auto over_bytes = admit(author, 100);
    ASSERT_FALSE(over_bytes);
    EXPECT_EQ(over_bytes.error().kind, pt::PTDeployError::Kind::STORAGE_AUTHOR_QUOTA);
    admission.limits.author_definition_bytes += 1;
    EXPECT_TRUE(admit(author, 100));
    admission.limits.entities = 2;
    const auto over_entities = admit(other, 100);
    ASSERT_FALSE(over_entities);
    EXPECT_EQ(over_entities.error().kind, pt::PTDeployError::Kind::STORAGE_LIMIT);
    admission.limits.entities = 3;
    admission.limits.bytes = loader::LOCAL_WRITE_HEADROOM + 2 * definition.size();
    EXPECT_TRUE(admit(other, 100));
    // Only the entity directories count: chain data growing next to them never blocks creation.
    ASSERT_TRUE(file::writeFileDurably(root.path() / "events" / "events_hot.sqlite", std::string(4096, 'x')));
    ASSERT_TRUE(file::writeFileDurably(root.path() / "registry.sqlite-wal", "x"));
    EXPECT_TRUE(admit(other, 100));
    ASSERT_TRUE(file::writeFileDurably(root.path() / "transformations" / "notes.txt", "x"));
    EXPECT_FALSE(admit(other, 100));
    admission.limits.bytes += 1024;
    // A definition without a readable author counts toward the global budgets only.
    ASSERT_TRUE(file::writeFileDurably(root.path() / "connectors" / "C.json", "broken"));
    EXPECT_FALSE(admit(other, 100));
    admission.limits.entities = 4;
    EXPECT_TRUE(admit(other, 100));
}

TEST(ResourceLimits, ScratchCleanupPreservesOtherFilesAndDurableWritesReportFailure)
{
    utils::TemporaryDirectory root(std::filesystem::temp_directory_path());
    ASSERT_TRUE(file::writeFileDurably(root.path() / "keep.json", "saved"));
    std::filesystem::path scratch_path;
    {
        utils::TemporaryDirectory scratch(root.path());
        scratch_path = scratch.path();
        ASSERT_TRUE(file::writeFileDurably(scratch_path / "nested" / "code.bin", "00"));
    }
    EXPECT_FALSE(std::filesystem::exists(scratch_path));
    EXPECT_TRUE(std::filesystem::exists(root.path() / "keep.json"));
    EXPECT_FALSE(file::writeFileDurably(root.path() / "keep.json" / "blocked", "x"));
}

TEST(ResourceLimits, LogsRotateAcrossRestartsAndSuppressDebugAndDuplicates)
{
    utils::TemporaryDirectory root(std::filesystem::temp_directory_path());
    const auto path = root.path() / "server.log";
    {
        auto logger = utils::createLogger(path, false, 512, 2);
        logger->debug("hidden-debug-record");
        logger->info("repeated-record");
        logger->info("repeated-record");
        logger->flush();
        const auto text = file::loadTextFile(path);
        ASSERT_TRUE(text);
        EXPECT_EQ(text->find("hidden-debug-record"), std::string::npos);
        const auto first = text->find("repeated-record");
        ASSERT_NE(first, std::string::npos);
        EXPECT_EQ(text->find("repeated-record", first + 1), std::string::npos);
    }
    for(int restart = 0; restart < 2; ++restart)
    {
        auto logger = utils::createLogger(path, true, 512, 2);
        EXPECT_TRUE(logger->should_log(spdlog::level::debug));
        for(int line = 0; line < 20; ++line)
            logger->info("record {} {}", line, std::string(100, 'x'));
        logger->flush();
    }
    std::size_t files = 0;
    for(const auto & entry : std::filesystem::directory_iterator(root.path()))
    {
        ++files;
        EXPECT_LE(entry.file_size(), 512u);
    }
    EXPECT_EQ(files, 3u);
}

TEST(ResourceLimits, ClientKeyTrustsOnlyConfiguredProxies)
{
    const auto proxy = asio::ip::make_address("127.0.0.1");
    const auto key = [&proxy](const asio::ip::address & peer, const std::vector<std::string> & real_ip)
    {
        return server::clientKey(peer, real_ip, {proxy});
    };
    EXPECT_EQ(key(proxy, {"198.51.100.7"}), "198.51.100.7");
    EXPECT_EQ(key(proxy, {}), "127.0.0.1");
    EXPECT_EQ(key(proxy, {"not-an-address"}), "127.0.0.1");
    EXPECT_EQ(key(proxy, {"198.51.100.7", "198.51.100.8"}), "127.0.0.1");
    EXPECT_EQ(key(asio::ip::make_address("192.0.2.1"), {"198.51.100.7"}), "192.0.2.1");
    EXPECT_EQ(key(proxy, {"2001:db8:1:2:3:4:5:6"}), "2001:db8:1:2::/64");
    EXPECT_EQ(key(proxy, {"::ffff:198.51.100.7"}), "198.51.100.7");
    // A proxy matches whether it or its peer address is written IPv4-mapped.
    EXPECT_EQ(key(asio::ip::make_address("::ffff:127.0.0.1"), {"198.51.100.7"}), "198.51.100.7");
    EXPECT_EQ(server::clientKey(proxy, {"198.51.100.7"}, {asio::ip::make_address("::ffff:127.0.0.1")}), "198.51.100.7");
    // Without trusted proxies the header names nobody.
    EXPECT_EQ(server::clientKey(proxy, {"198.51.100.7"}, {}), "127.0.0.1");
}

// A client creating for many authors is paced as one: fresh addresses buy it no extra turns.
TEST(ResourceLimits, StorageClientIsPacedAcrossAuthors)
{
    utils::TemporaryDirectory root(std::filesystem::temp_directory_path());
    const std::string author = "0x0000000000000000000000000000000000000001";
    const std::string other = "0x0000000000000000000000000000000000000002";
    loader::StorageAdmission admission;
    admission.limits.free_bytes = 0;
    const auto start = std::chrono::steady_clock::now();
    ASSERT_TRUE(admission.acquire(root.path(), author, "198.51.100.7", 100, start));

    const auto paced = admission.acquire(root.path(), other, "198.51.100.7", 100, start + 500ms);
    ASSERT_FALSE(paced);
    EXPECT_EQ(paced.error().kind, pt::PTDeployError::Kind::STORAGE_RATE_LIMITED);
    EXPECT_EQ(paced.error().retry_after, 1s);
    EXPECT_TRUE(admission.acquire(root.path(), other, "198.51.100.8", 100, start + 500ms));
    EXPECT_TRUE(admission.acquire(root.path(), other, "198.51.100.7", 100, start + 2s));
}

TEST(ResourceLimits, FeedStreamAnswersARefusedClientWithItsStatus)
{
    server::StreamAdmission admission(2, 1);
    NoFeed feed;
    // The status line GET_feedStream answers `client` with.
    const auto status = [&](const std::string & client)
    {
        asio::io_context io_context;
        asio::ip::tcp::acceptor acceptor(io_context, {asio::ip::address_v4::loopback(), 0});
        asio::ip::tcp::socket viewer(io_context);
        viewer.connect(acceptor.local_endpoint());
        asio::ip::tcp::socket socket = acceptor.accept();

        http::Request request;
        request.setClient(client);
        std::chrono::steady_clock::time_point deadline{};
        runAwaitable(io_context, GET_feedStream(socket, request, {}, {}, deadline, feed, admission));

        asio::streambuf head;
        asio::read_until(viewer, head, "\r\n\r\n");
        const std::string text(asio::buffers_begin(head.data()), asio::buffers_end(head.data()));
        EXPECT_NE(text.find("Retry-After: 1\r\n"), std::string::npos) << text;
        return text.substr(0, text.find("\r\n"));
    };

    const auto held = admission.acquire("198.51.100.7");
    ASSERT_TRUE(held);
    EXPECT_EQ(status("198.51.100.7"), "HTTP/1.1 429 Too Many Requests");
    const auto other = admission.acquire("198.51.100.8");
    ASSERT_TRUE(other);
    EXPECT_EQ(status("198.51.100.9"), "HTTP/1.1 503 Service Unavailable");
}

TEST(ResourceLimits, DeployFailuresAnswerWithTheirOwnStatus)
{
    using Kind = pt::PTDeployError::Kind;
    const auto answer = [](const pt::PTDeployError & error)
    {
        http::Response response;
        setDeployFailure(response, "condition", error);
        return response;
    };
    const std::array<std::pair<Kind, http::Code>, 9> expected{{
        {Kind::STORAGE_BUSY, http::Code::ServiceUnavailable},
        {Kind::STORAGE_RATE_LIMITED, http::Code::TooManyRequests},
        {Kind::STORAGE_AUTHOR_QUOTA, http::Code::Forbidden},
        {Kind::DEFINITION_TOO_LARGE, http::Code::PayloadTooLarge},
        {Kind::STORAGE_LIMIT, http::Code::InsufficientStorage},
        {Kind::DEFINITION_NOT_SAVED, http::Code::InternalServerError},
        // What the server could not do itself, such as start the compiler.
        {Kind::UNKNOWN, http::Code::InternalServerError},
        {Kind::INVALID_INPUT, http::Code::BadRequest},
        {Kind::CODE_OUTSIDE_BODY, http::Code::BadRequest}}};
    for(const auto & [kind, code] : expected)
    {
        EXPECT_EQ(answer({.kind = kind}).getCode(), code) << std::format("{}", kind);
        EXPECT_TRUE(answer({.kind = kind}).getHeader(http::Header::RetryAfter).empty());
    }
    const auto paced = answer({.kind = Kind::STORAGE_RATE_LIMITED, .retry_after = 7s});
    EXPECT_EQ(paced.getHeader(http::Header::RetryAfter), std::vector<std::string>{"7"});
    const auto body = json::parse(paced.getBody(), nullptr, false);
    EXPECT_EQ(body["message"], "Failed to deploy condition. Error: Local entity creation rate limit reached; retry later");
    // A rebuild for publication reports what is wrong and where, as a creation does.
    EXPECT_EQ(deployFailureMessage("Cannot rebuild the publication",
            {.kind = Kind::INVALID_INPUT, .message = "args[1] at line 1, column 12 reads past args_count 1"}),
        "Cannot rebuild the publication. Error: Invalid input: args[1] at line 1, column 12 reads past args_count 1");
}

TEST(ResourceLimits, StorageRecountsRewrittenDefinitionsAndIgnoresCompilerScratch)
{
    utils::TemporaryDirectory root(std::filesystem::temp_directory_path());
    const std::string author = "0x0000000000000000000000000000000000000001";
    const std::string other = "0x0000000000000000000000000000000000000002";
    const auto definition = root.path() / "transformations" / "A.json";
    ASSERT_TRUE(file::writeFileDurably(definition, json{{"author", author}}.dump()));
    ASSERT_TRUE(file::writeFileDurably(root.path() / "transformations" / "build" / "dcn-tmp-1" / "A.bin", "scratch"));
    loader::StorageAdmission admission;
    admission.limits.free_bytes = 0;
    admission.limits.rescan = {};
    admission.limits.author_entities = 1;
    admission.limits.bytes = loader::LOCAL_WRITE_HEADROOM + std::filesystem::file_size(definition);
    auto now = std::chrono::steady_clock::now();
    const auto admit = [&](const std::string & account) {
        return admission.acquire(root.path(), account, "", 100, now += 2s);
    };
    EXPECT_FALSE(admit(author));
    EXPECT_TRUE(admit(other));

    ASSERT_TRUE(file::writeFileDurably(definition, json{{"author", other}, {"name", "A"}}.dump()));
    admission.limits.bytes = loader::LOCAL_WRITE_HEADROOM + std::filesystem::file_size(definition);
    EXPECT_TRUE(admit(author));
    EXPECT_FALSE(admit(other));
}

TEST(ResourceLimits, CompilerScratchCleanupKeepsSavedDefinitions)
{
    utils::TemporaryDirectory root(std::filesystem::temp_directory_path());
    const auto build = root.path() / "conditions" / "build";
    ASSERT_TRUE(file::writeFileDurably(root.path() / "conditions" / "A.json", "saved"));
    ASSERT_TRUE(file::writeFileDurably(build / "Old.bin", "00"));
    ASSERT_TRUE(file::writeFileDurably(build / "dcn-tmp-1" / "A.sol", "contract A {}"));
    const auto staged = file::stageFileDurably(root.path() / "conditions" / "B.json", "unpublished");
    ASSERT_TRUE(staged);
    // Hours old: left by a process that is gone.
    const auto old = std::filesystem::file_time_type::clock::now() - std::chrono::hours(2);
    for(const auto & path : {build / "Old.bin", build / "dcn-tmp-1", *staged})
    {
        std::filesystem::last_write_time(path, old);
    }
    // Just written: possibly another process's compile or creation in progress.
    ASSERT_TRUE(file::writeFileDurably(build / "dcn-tmp-2" / "B.sol", "contract B {}"));
    const auto in_flight = file::stageFileDurably(root.path() / "conditions" / "C.json", "publishing");
    ASSERT_TRUE(in_flight);

    loader::clearStorageScratch(root.path());
    EXPECT_FALSE(std::filesystem::exists(build / "Old.bin"));
    EXPECT_FALSE(std::filesystem::exists(build / "dcn-tmp-1"));
    EXPECT_FALSE(std::filesystem::exists(*staged));
    EXPECT_TRUE(std::filesystem::exists(build / "dcn-tmp-2" / "B.sol"));
    EXPECT_TRUE(std::filesystem::exists(*in_flight));
    EXPECT_TRUE(std::filesystem::exists(root.path() / "conditions" / "A.json"));
    EXPECT_FALSE(std::filesystem::exists(root.path() / "conditions" / "B.json"));
}

TEST(ResourceLimits, StagedFileReplacesTargetOnlyOnCommit)
{
    utils::TemporaryDirectory root(std::filesystem::temp_directory_path());
    const auto target = root.path() / "transformations" / "A.json";
    ASSERT_TRUE(file::writeFileDurably(target, "old"));
    const auto staged = file::stageFileDurably(target, "new");
    ASSERT_TRUE(staged) << staged.error();
    EXPECT_EQ(staged->parent_path(), target.parent_path());
    EXPECT_EQ(staged->extension(), ".tmp");
    EXPECT_EQ(file::loadTextFile(target), "old");
    ASSERT_TRUE(file::commitStagedFile(*staged, target));
    EXPECT_EQ(file::loadTextFile(target), "new");
    EXPECT_FALSE(std::filesystem::exists(*staged));

    const auto orphan = file::stageFileDurably(target, "lost");
    ASSERT_TRUE(orphan);
    EXPECT_FALSE(file::commitStagedFile(*orphan, root.path() / "missing" / "A.json"));
    EXPECT_FALSE(std::filesystem::exists(*orphan));
    EXPECT_EQ(file::loadTextFile(target), "new");
}

// Between walks the inventory follows the definitions saved through leases, so admission
// does not read the disk per request.
TEST(ResourceLimits, StorageTrustsInventoryBetweenRescans)
{
    utils::TemporaryDirectory root(std::filesystem::temp_directory_path());
    const std::string author = "0x0000000000000000000000000000000000000001";
    loader::StorageAdmission admission;
    admission.limits.free_bytes = 0;
    admission.limits.interval = {};
    admission.limits.author_entities = 1;
    admission.limits.rescan = 1min;
    const auto start = std::chrono::steady_clock::now();
    ASSERT_TRUE(admission.scan(root.path(), start));

    // Written behind the admission's back: unseen until the next walk.
    ASSERT_TRUE(file::writeFileDurably(root.path() / "conditions" / "A.json", json{{"author", author}}.dump()));
    EXPECT_TRUE(admission.acquire(root.path(), author, "", 100, start + 1s));
    EXPECT_FALSE(admission.acquire(root.path(), author, "", 100, start + 1min));
    std::filesystem::remove(root.path() / "conditions" / "A.json");
    EXPECT_FALSE(admission.acquire(root.path(), author, "", 100, start + 61s));
    EXPECT_TRUE(admission.acquire(root.path(), author, "", 100, start + 2min));

    // Saved through a lease: counted at once.
    {
        auto lease = admission.acquire(root.path(), author, "", 100, start + 2min);
        ASSERT_TRUE(lease) << std::format("{}", lease.error().kind);
        const auto definition = root.path() / "transformations" / "B.json";
        ASSERT_TRUE(file::writeFileDurably(definition, json{{"author", author}}.dump()));
        (*lease)->record(definition);
    }
    EXPECT_FALSE(admission.acquire(root.path(), author, "", 100, start + 2min + 1s));
}

TEST(ResourceLimits, EntityRequestsStateABoundedArgsCount)
{
    const auto refusal = [](const std::string & body, const std::uint32_t args_count = 0)
    {
        return entityCodeRefusal(body, args_count, "return x;");
    };
    EXPECT_FALSE(refusal(R"({"name": "A", "sol_src": "return x;", "args_count": 0})").has_value());
    const auto at_limit = std::format(R"({{"args_count": {}}})", pt::MAX_ENTITY_ARGS_COUNT);
    EXPECT_FALSE(refusal(at_limit, pt::MAX_ENTITY_ARGS_COUNT).has_value());

    // The parsed request reads an omitted or null args_count as 0, so it must be stated.
    EXPECT_TRUE(refusal(R"({"name": "A", "sol_src": "return x;"})").has_value());
    EXPECT_TRUE(refusal(R"({"args_count": null})").has_value());
    EXPECT_TRUE(refusal(R"([1])").has_value());
    EXPECT_TRUE(refusal("not json").has_value());
    const auto past_limit = std::format(R"({{"args_count": {}}})", pt::MAX_ENTITY_ARGS_COUNT + 1);
    EXPECT_TRUE(refusal(past_limit, pt::MAX_ENTITY_ARGS_COUNT + 1).has_value());
    EXPECT_TRUE(entityCodeRefusal(R"({"args_count": 0})", 0, "return x; // \xE2\x80\xAE").has_value());

    // A value that is not a non-negative integer never parses into a request.
    for(const auto * body : {R"({"name": "A", "args_count": -1})", R"({"name": "A", "args_count": 1.5})"})
    {
        EXPECT_FALSE(parse::parseFromJson<Transformation>(std::string(body), parse::use_protobuf).has_value()) << body;
    }
}

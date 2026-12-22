#include "../../../src/loader/src/local_pt_cache.hpp"

#include <gtest/gtest.h>

#ifndef _WIN32
namespace dcn::loader
{
namespace
{
    namespace fs = std::filesystem;

    class LocalPTCacheTest : public testing::Test
    {
    protected:
        const std::string source = "contract Art {}";
        const std::string unit = "Art.sol";
        const std::string version = "0.8.30";
        const fs::path home = fs::canonical(fs::temp_directory_path()) /
            ("dcn-pt-" + chain::bytes32ToHex(chain::keccakString(crypto::randomBytes(16))));
        const fs::path key = home / "key";
        const fs::path lib = home / "contracts/Lib.sol";
        evm::CompiledContract compiled{
            .creation_code = {1, 0, 3}, .runtime_code = {4, 5, 0},
            .sources = {{unit, chain::bytes32ToHex(chain::keccakString(source))},
                        {"Lib.sol", chain::bytes32ToHex(chain::keccakString("library Lib {}"))}}};
        std::map<std::string, std::optional<std::string>> saved;
        bool created = false;

        void configure(const char * name, const std::string & value)
        {
            if(const auto prior = std::getenv(name)) saved.emplace(name, prior);
            else saved.emplace(name, std::nullopt);
            ASSERT_EQ(setenv(name, value.c_str(), 1), 0);
        }

        void SetUp() override
        {
            created = fs::create_directory(home);
            ASSERT_TRUE(created);
            fs::permissions(home, fs::perms::owner_all);
            fs::create_directory(home / "contracts");
            std::ofstream(lib) << "library Lib {}";
            native::privateSQLiteFile(key, true);
            std::ofstream(key) << crypto::randomBytes(32);
            configure("DCN_SERVICE_MODE", "pt");
            configure("DCN_PT_BOOTSTRAP_SHA256", std::string(64, 'a'));
            configure("DCN_PT_INPUT_ID", std::string(64, 'b'));
            configure("DCN_PT_CACHE_DIR", home.string());
        }

        void TearDown() override
        {
            for(const auto & [name, value] : saved)
            {
                if(value) setenv(name.c_str(), value->c_str(), 1);
                else unsetenv(name.c_str());
            }
            if(created) fs::remove_all(home);
        }

        auto open() const { return LocalPTCache::open(version, unit, "Art", source); }
    };

    TEST_F(LocalPTCacheTest, BytecodeBoundToSourceCompilerInputsAndProfile)
    {
        const auto cache = open();
        ASSERT_TRUE(cache);
        EXPECT_FALSE(cache->load());
        cache->store(compiled, unit, home);
        const auto restored = cache->load();
        ASSERT_TRUE(restored);
        EXPECT_EQ(restored->creation_code, compiled.creation_code);
        EXPECT_EQ(restored->runtime_code, compiled.runtime_code);
        EXPECT_EQ(restored->sources, compiled.sources);
        EXPECT_FALSE(LocalPTCache::open(version, unit, "Art", source + " ")->load());
        EXPECT_FALSE(LocalPTCache::open("0.8.31", unit, "Art", source)->load());
        configure("DCN_PT_INPUT_ID", std::string(64, 'c'));
        EXPECT_FALSE(open()->load());
        configure("DCN_SERVICE_MODE", "contracts");
        EXPECT_FALSE(open());
    }

    TEST_F(LocalPTCacheTest, RejectsMutableImportsAndRebuildsAfterCorruption)
    {
        const auto cache = open();
        ASSERT_TRUE(cache);
        std::ofstream(lib) << "library Modified {}";
        cache->store(compiled, unit, home);
        EXPECT_FALSE(cache->load());
        std::ofstream(lib) << "library Lib {}";
        cache->store(compiled, unit, home);
        ASSERT_TRUE(cache->load());
        for(const auto & entry : fs::directory_iterator(home))
            if(entry.path().extension() == ".ptc") std::ofstream(entry.path(), std::ios::app) << "damage";
        EXPECT_FALSE(cache->load());
        cache->store(compiled, unit, home);
        ASSERT_TRUE(cache->load());
        fs::permissions(key, fs::perms::others_read, fs::perm_options::add);
        EXPECT_FALSE(open());
    }
}
}
#endif

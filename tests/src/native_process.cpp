#include "unit-tests.hpp"
#include "fake_solc.hpp"

#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

using namespace dcn;
using namespace dcn::tests;

#ifndef DECENTRALISED_ART_TEST_BINARY_DIR
    #error "DECENTRALISED_ART_TEST_BINARY_DIR is not defined"
#endif

TEST_F(UnitTest, Native_RunProcess_KillsAProcessThatOutlivesItsTimeout)
{
#if defined(_WIN32)
    const std::string command = "ping";
    const std::vector<std::string> args{"-n", "30", "127.0.0.1"};
#else
    const std::string command = "sleep";
    const std::vector<std::string> args{"30"};
#endif

    const auto started = std::chrono::steady_clock::now();
    const auto [exit_code, output] = native::runProcess(command, args, std::chrono::milliseconds(300));

    EXPECT_EQ(exit_code, -1);
    EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(10));
}

TEST_F(UnitTest, Native_RunProcess_ReturnsTheExitCodeOfAProcessThatFinishesInTime)
{
#if defined(_WIN32)
    const auto [exit_code, output] = native::runProcess("cmd", {"/c", "exit", "3"}, std::chrono::seconds(10));
#else
    const auto [exit_code, output] = native::runProcess("sh", {"-c", "exit 3"}, std::chrono::seconds(10));
#endif

    EXPECT_EQ(exit_code, 3);
}

TEST_F(UnitTest, Native_RunProcess_KillsEverythingAProcessStartedAtItsTimeout)
{
    const std::filesystem::path dir =
        std::filesystem::path(DECENTRALISED_ART_TEST_BINARY_DIR) / "tests" / "native_process" / currentTestName();
    std::filesystem::remove_all(dir);
    // The script stalls in a grandchild that holds the output pipe: only killing that too
    // ends the run before the stall does.
    const auto script = writeFakeSolc(dir, dir / "started", std::chrono::seconds(30));

    const auto started = std::chrono::steady_clock::now();
    const auto [exit_code, output] = native::runProcess(script.string(), {"compile"}, std::chrono::seconds(2));

    EXPECT_EQ(exit_code, -1) << output;
    EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(15));
    EXPECT_TRUE(std::filesystem::exists(dir / "started"));

    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

#if defined(_WIN32)
TEST_F(UnitTest, Native_AppendQuotedArgument_FollowsTheCrtArgvRules)
{
    const auto quoted = [](const std::string & arg)
    {
        std::string command_line;
        native::appendQuotedArgument(command_line, arg);
        return command_line;
    };

    EXPECT_EQ(quoted("plain"), "plain");
    EXPECT_EQ(quoted(R"(back\slash)"), R"(back\slash)");
    EXPECT_EQ(quoted(""), R"("")");
    EXPECT_EQ(quoted("a b"), R"("a b")");
    EXPECT_EQ(quoted("tab\there"), "\"tab\there\"");
    // Kept out of the macro arguments: MSVC's traditional preprocessor mis-lexes raw strings holding \".
    const std::string quoted_say_hi = R"("say \"hi\"")";
    const std::string backslash_quote = R"(a\"b)";
    const std::string quoted_backslash_quote = R"("a\\\"b")";
    EXPECT_EQ(quoted(R"(say "hi")"), quoted_say_hi);
    EXPECT_EQ(quoted(backslash_quote), quoted_backslash_quote);
    const std::string trailing_backslash = R"(C:\my dir\)";
    const std::string quoted_trailing_backslash = R"("C:\my dir\\")";
    EXPECT_EQ(quoted(trailing_backslash), quoted_trailing_backslash);
}
#endif

TEST_F(UnitTest, Native_RunProcess_RunsAProcessUnderAMemoryLimit)
{
    constexpr std::size_t limit = 256 * 1024 * 1024;
#if defined(_WIN32)
    const auto [exit_code, output] = native::runProcess("cmd", {"/c", "exit", "3"}, std::nullopt, limit);
#else
    const auto [exit_code, output] = native::runProcess("sh", {"-c", "exit 3"}, std::nullopt, limit);
#endif

    EXPECT_EQ(exit_code, 3) << output;
}

TEST_F(UnitTest, Native_RunProcess_AProcessCannotGrowPastItsMemoryLimit)
{
#if defined(__APPLE__)
    GTEST_SKIP() << "macOS enforces no per-process memory limit";
#else
    // Less than solc needs to start.
    const auto [exit_code, output] = native::runProcess(
        DECENTRALISED_ART_TEST_SOLC_PATH, {"--version"}, std::chrono::seconds(30), 1024 * 1024);

    EXPECT_NE(exit_code, 0) << output;
#endif
}

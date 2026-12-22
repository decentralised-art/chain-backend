#include "isolated.hpp"

#include <stdexcept>
#ifndef _WIN32
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <memory>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#endif

namespace dcn::native
{
std::string runIsolated(const std::vector<std::string>& args, const std::string& input)
{
#ifdef _WIN32
    throw std::runtime_error("Isolated compiler not available on this platform");
#else
    using namespace std::chrono;
    std::vector<char*> argv;
    for (const auto& arg : args)
        argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);
    const auto closeFile = [](std::FILE* file) noexcept { std::fclose(file); };
    std::unique_ptr<std::FILE, decltype(closeFile)> in(std::tmpfile(), closeFile), out(std::tmpfile(), closeFile);
    if (!in || !out || fwrite(input.data(), 1, input.size(), in.get()) != input.size() ||
        fseek(in.get(), 0, SEEK_SET) != 0)
        throw std::runtime_error("Cannot initialize compiler input");
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions)) throw std::runtime_error("Spawn initialization failed");
    char path[] = "PATH=/usr/bin:/bin:/usr/local/bin:/opt/homebrew/bin";
    char home[] = "HOME=/nonexistent";
    char* env[] {path, home, nullptr};
    pid_t pid {};
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr))
    {
        posix_spawn_file_actions_destroy(&actions);
        throw std::runtime_error("Spawn attribute initialization failed");
    }
    short flags = POSIX_SPAWN_SETPGROUP;
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    int err = posix_spawnattr_setflags(&attr, flags) || posix_spawnattr_setpgroup(&attr, 0) ||
              posix_spawn_file_actions_adddup2(&actions, fileno(in.get()), STDIN_FILENO) ||
              posix_spawn_file_actions_adddup2(&actions, fileno(out.get()), STDOUT_FILENO) ||
              posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) ||
              posix_spawnp(&pid, argv[0], &actions, &attr, argv.data(), env);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (err) throw std::runtime_error("Compiler launch failed");
    int status {};
    auto end = steady_clock::now() + seconds(30);
    constexpr long limit = 8 * 1024 * 1024;
    for (;;)
    {
        auto done = waitpid(pid, &status, WNOHANG);
        if (done == pid) break;
        if (done < 0 && errno != EINTR) throw std::runtime_error("Compiler wait failed");
        if (steady_clock::now() > end || lseek(fileno(out.get()), 0, SEEK_CUR) > limit)
        {
            kill(-pid, SIGKILL);
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
            {
            }
            throw std::runtime_error("Compiler exceeded resource budget");
        }
        std::this_thread::sleep_for(milliseconds(10));
    }
    auto size = lseek(fileno(out.get()), 0, SEEK_END);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || size <= 0 || size > limit || fseek(out.get(), 0, SEEK_SET))
        throw std::runtime_error("Compiler failed");
    std::string value(size, '\0');
    if (fread(value.data(), 1, size, out.get()) != value.size()) throw std::runtime_error("Incomplete compiler output");
    return value;
#endif
}
} // namespace dcn::native

#pragma once

#include <cerrno>
#include <filesystem>
#include <stdexcept>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace dcn::native
{
inline std::filesystem::path walletLeaseDirectory()
{
#ifndef _WIN32
    namespace fs = std::filesystem;
    const auto root = fs::canonical("/tmp") / ("dcn-evm-accounts-" + std::to_string(getuid()));
    if (mkdir(root.c_str(), 0700) != 0 && errno != EEXIST) throw std::runtime_error("Cannot create wallet directory");
    struct stat st {};
    if (lstat(root.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077))
        throw std::runtime_error("Unsafe wallet directory");
    return root;
#else
    throw std::runtime_error("Wallet reservations require POSIX file ownership checks");
#endif
}

// Do not open and close a second descriptor on an existing SQLite
// file. POSIX process locks on that inode would be released.
inline void privateSQLiteFile(const std::filesystem::path& path, bool create)
{
#ifndef _WIN32
    struct stat parent {};
    if (lstat(path.parent_path().c_str(), &parent) != 0 || !S_ISDIR(parent.st_mode) || parent.st_uid != getuid() ||
        (parent.st_mode & 0022))
        throw std::runtime_error("Unsafe private database directory");
    if (create)
    {
        int fd = open(path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0 || close(fd) != 0) throw std::runtime_error("Cannot create independent database");
    }
    struct stat info {};
    if (lstat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != getuid() || info.st_nlink != 1 ||
        (info.st_mode & 0077) || (info.st_mode & 0600) != 0600)
        throw std::runtime_error("Missing or unsafe private database");
#else
    (void)path;
    (void)create;
    throw std::runtime_error("Private SQLite recovery requires POSIX file ownership checks");
#endif
}
} // namespace dcn::native

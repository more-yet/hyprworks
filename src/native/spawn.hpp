#pragma once

#include <csignal>
#include <spawn.h>
#include <system_error>

namespace hyprworks::host::detail {

int reserve_child();
void release_child(int& slot) noexcept;
void adopt_child(int slot, int pidfd) noexcept;

class Spawn {
    const char* operation_;
    posix_spawn_file_actions_t actions_;

public:
    explicit Spawn(const char* operation) : operation_(operation) {
        check(posix_spawn_file_actions_init(&actions_));
    }
    Spawn(const Spawn&) = delete;
    Spawn& operator=(const Spawn&) = delete;
    ~Spawn() { posix_spawn_file_actions_destroy(&actions_); }

    void chdir(const char* path) {
        check(posix_spawn_file_actions_addchdir_np(&actions_, path));
    }
    void open(int target, const char* path, int flags, mode_t mode) {
        check(posix_spawn_file_actions_addopen(&actions_, target, path, flags, mode));
    }
    void dup2(int source, int target) {
        check(posix_spawn_file_actions_adddup2(&actions_, source, target));
    }
    int start(const char* executable, char* const argv[], char* const env[], short group, int close_from, int& slot) {
        check(posix_spawn_file_actions_addclosefrom_np(&actions_, close_from));
        posix_spawnattr_t attributes;
        check(posix_spawnattr_init(&attributes));
        struct Cleanup {
            posix_spawnattr_t& attributes;
            ~Cleanup() { posix_spawnattr_destroy(&attributes); }
        } cleanup{attributes};
        sigset_t empty, defaults;
        sigemptyset(&empty);
        sigfillset(&defaults);
        check(posix_spawnattr_setsigmask(&attributes, &empty));
        check(posix_spawnattr_setsigdefault(&attributes, &defaults));
        check(posix_spawnattr_setflags(&attributes, group | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF));

        slot = reserve_child();
        int pidfd;
        const int error = pidfd_spawn(&pidfd, executable, &actions_, &attributes, argv, env);
        if (error) release_child(slot);
        check(error);
        return pidfd;
    }

private:
    void check(int result) const {
        if (result) throw std::system_error(result, std::generic_category(), operation_);
    }
};

}

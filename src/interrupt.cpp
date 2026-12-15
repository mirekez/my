#include "interrupt.hpp"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <system_error>
#include <time.h>
#include <unistd.h>

namespace my {
namespace {

static_assert(std::atomic<Interrupt>::is_always_lock_free);
static_assert(std::atomic<pid_t>::is_always_lock_free);
static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

std::atomic<Interrupt> pending{Interrupt::none};
std::atomic<pid_t> command_group{};
std::atomic<std::uint64_t> previous_interrupt{};

void on_interrupt(int) noexcept {
    const int saved_errno = errno;
    constexpr std::uint64_t nanoseconds_per_second = 1'000'000'000;
    struct timespec time{};
    bool double_interrupt = false;
    if (::clock_gettime(CLOCK_MONOTONIC, &time) == 0) {
        const auto now = static_cast<std::uint64_t>(time.tv_sec) * nanoseconds_per_second + time.tv_nsec;
        const auto previous = previous_interrupt.exchange(now);
        double_interrupt = previous != 0 && now - previous <= 2 * nanoseconds_per_second;
    }
    if (double_interrupt) {
        pending.store(Interrupt::exit);
    } else {
        auto expected = Interrupt::none;
        pending.compare_exchange_strong(expected, Interrupt::cancel);
    }

    if (const auto group = command_group.load(); group > 0) {
        ::kill(-group, double_interrupt ? SIGKILL : SIGINT);
        // The terminal editor is inactive while a command is registered.
        if (double_interrupt) {
            ::_exit(128 + SIGINT);
        }
    }
    errno = saved_errno;
}

}  // namespace

void install_interrupt_handler() {
    struct sigaction action{};
    action.sa_handler = on_interrupt;
    ::sigemptyset(&action.sa_mask);
    if (::sigaction(SIGINT, &action, nullptr) < 0) {
        throw std::system_error(errno, std::generic_category(), "Install Ctrl+C handler");
    }
}

bool interrupt_pending() noexcept {
    return pending.load() != Interrupt::none;
}

Interrupt take_interrupt() noexcept {
    return pending.exchange(Interrupt::none);
}

void throw_if_interrupted() {
    if (interrupt_pending()) {
        throw Interrupted{};
    }
}

void set_interrupt_group(pid_t group) noexcept {
    command_group.store(group);
    if (group > 0 && interrupt_pending()) {
        ::kill(-group, SIGINT);
    }
}

}  // namespace my

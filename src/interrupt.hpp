#pragma once

#include <exception>
#include <sys/types.h>

namespace my {

enum class Interrupt { none, cancel, exit };

class Interrupted final : public std::exception {
public:
    const char* what() const noexcept override { return "Interrupted"; }
};

void install_interrupt_handler();
[[nodiscard]] bool interrupt_pending() noexcept;
[[nodiscard]] Interrupt take_interrupt() noexcept;
void throw_if_interrupted();
void set_interrupt_group(pid_t group) noexcept;

}  // namespace my

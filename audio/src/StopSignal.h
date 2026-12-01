#pragma once

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <sys/eventfd.h>
#include <system_error>
#include <unistd.h>

namespace smart_home::audio::detail {

// The owner serializes reset() against request() before starting a new I/O run.
class StopSignal {
  public:
    StopSignal() : fd_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
        if (fd_ < 0)
            throw std::system_error(errno, std::generic_category(),
                                    "audio eventfd");
    }
    ~StopSignal() { ::close(fd_); }
    StopSignal(const StopSignal &) = delete;
    StopSignal &operator=(const StopSignal &) = delete;

    void reset() noexcept {
        std::uint64_t value;
        while (::read(fd_, &value, sizeof(value)) < 0 && errno == EINTR) {
        }
        requested_.store(false);
    }
    void request() noexcept {
        requested_.store(true);
        const std::uint64_t value = 1;
        while (::write(fd_, &value, sizeof(value)) < 0 && errno == EINTR) {
        }
    }
    bool requested() const noexcept { return requested_.load(); }
    int descriptor() const noexcept { return fd_; }

  private:
    int fd_;
    std::atomic<bool> requested_{false};
};

} // namespace smart_home::audio::detail

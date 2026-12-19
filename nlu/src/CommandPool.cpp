#include "CommandPool.h"

#include "logging/Logging.h"
#include "platform/FileDescriptor.h"
#include "platform/SystemError.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace smart_home::nlu::detail {
namespace {

namespace fs = std::filesystem;

constexpr std::string_view magic = "SHNLU01\n";
constexpr std::size_t max_file_size = 128 * 1024 * 1024;
constexpr std::size_t max_key_size = 16384;

[[noreturn]] void invalidSnapshot() {
    throw std::runtime_error("Invalid NLU command-pool snapshot.");
}

std::string_view take(std::string_view &input, std::size_t count) {
    if (count > input.size())
        invalidSnapshot();
    const auto result = input.substr(0, count);
    input.remove_prefix(count);
    return result;
}

template <class Int> Int readInt(std::string_view &input) {
    Int result = 0;
    auto bytes = take(input, sizeof(Int));
    for (std::size_t i = 0; i < bytes.size(); ++i)
        result |= static_cast<Int>(static_cast<unsigned char>(bytes[i]))
                  << (i * 8);
    return result;
}

template <class Int> void appendInt(std::string &output, Int value) {
    for (std::size_t i = 0; i < sizeof(Int); ++i) {
        output.push_back(static_cast<char>(value & 0xFF));
        value >>= 8;
    }
}

std::vector<LearnedExample>
readSnapshot(const fs::path &path, std::uint64_t model_id, std::size_t width,
             const std::unordered_set<std::string> &commands) {
    platform::FileDescriptor fd(
        ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (!fd) {
        if (errno == ENOENT)
            return {};
        platform::throwSystemError("open NLU command pool");
    }
    struct stat status{};
    if (::fstat(fd.get(), &status) < 0)
        platform::throwSystemError("stat NLU command pool");
    if (!S_ISREG(status.st_mode) || (status.st_mode & 077) != 0 ||
        status.st_size < 0 ||
        static_cast<std::uintmax_t>(status.st_size) > max_file_size)
        invalidSnapshot();
    std::string bytes(static_cast<std::size_t>(status.st_size), '\0');
    for (std::size_t offset = 0; offset < bytes.size();) {
        const auto count = platform::retryInterrupted([&] {
            return ::read(fd.get(), bytes.data() + offset,
                          bytes.size() - offset);
        });
        if (count < 0)
            platform::throwSystemError("read NLU command pool");
        if (count == 0)
            invalidSnapshot();
        offset += count;
    }
    std::string_view input(bytes);
    if (take(input, magic.size()) != magic)
        invalidSnapshot();
    const auto checksum = readInt<std::uint64_t>(input);
    if (hashBytes(input, initial_hash) != checksum)
        invalidSnapshot();
    if (readInt<std::uint64_t>(input) != model_id ||
        readInt<std::uint32_t>(input) != width)
        throw std::runtime_error(
            "NLU command-pool snapshot uses another encoder.");
    std::vector<LearnedExample> entries;
    std::unordered_set<std::uint64_t> seen;
    while (!input.empty()) {
        const auto key_size = readInt<std::uint32_t>(input);
        if (!key_size || key_size > max_key_size)
            invalidSnapshot();
        std::string command(take(input, key_size));
        const auto phrase_hash = readInt<std::uint64_t>(input);
        if (width > input.size() / sizeof(float) ||
            !seen.insert(phrase_hash).second)
            invalidSnapshot();
        std::vector<float> embedding(width);
        double norm = 0.0;
        for (auto &value : embedding) {
            const auto bits = readInt<std::uint32_t>(input);
            std::memcpy(&value, &bits, sizeof(value));
            if (!std::isfinite(value))
                invalidSnapshot();
            norm += static_cast<double>(value) * value;
        }
        if (std::abs(norm - 1.0) > 0.001)
            invalidSnapshot();
        if (commands.count(command))
            entries.push_back(
                {std::move(command), phrase_hash, std::move(embedding)});
    }
    return entries;
}

void sync(int fd, const char *operation) {
    if (platform::retryInterrupted([&] { return ::fsync(fd); }) < 0)
        platform::throwSystemError(operation);
}

void publish(const fs::path &path, std::uint64_t model_id, std::size_t width,
             const std::vector<LearnedExample> &entries,
             const PoolTestHooks &hooks) {
    static_assert(sizeof(float) == sizeof(std::uint32_t));
    std::string payload;
    appendInt(payload, model_id);
    appendInt(payload, static_cast<std::uint32_t>(width));
    for (const auto &entry : entries) {
        const auto size = entry.command.size();
        if (size > max_key_size ||
            payload.size() + size + width * sizeof(float) + 32 > max_file_size)
            throw std::runtime_error("NLU command-pool snapshot is too large.");
        appendInt(payload, static_cast<std::uint32_t>(size));
        payload += entry.command;
        appendInt(payload, entry.phrase_hash);
        for (const auto value : entry.embedding) {
            std::uint32_t bits;
            std::memcpy(&bits, &value, sizeof(value));
            appendInt(payload, bits);
        }
    }
    std::string data(magic);
    appendInt(data, hashBytes(payload, initial_hash));
    data += payload;

    const auto parent = path.parent_path();
    platform::FileDescriptor directory(
        ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!directory)
        platform::throwSystemError("open NLU command-pool directory");
    auto temporary =
        (parent / ("." + path.filename().string() + ".tmp_XXXXXX")).string();
    platform::FileDescriptor output(::mkostemp(temporary.data(), O_CLOEXEC));
    if (!output)
        platform::throwSystemError("create NLU command-pool snapshot");
    bool renamed = false;
    try {
        for (std::size_t offset = 0; offset < data.size();) {
            const auto count = platform::retryInterrupted([&] {
                return ::write(output.get(), data.data() + offset,
                               data.size() - offset);
            });
            if (count <= 0)
                platform::throwSystemError("write NLU command-pool snapshot",
                                           count < 0 ? errno : EIO);
            offset += count;
        }
        sync(output.get(), "fsync NLU command-pool snapshot");
        output.close();
        if (hooks.before_publish)
            hooks.before_publish();
        if (::rename(temporary.c_str(), path.c_str()) < 0)
            platform::throwSystemError("replace NLU command-pool snapshot");
        renamed = true;
        sync(directory.get(), "fsync NLU command-pool directory");
    } catch (...) {
        if (!renamed)
            ::unlink(temporary.c_str());
        throw;
    }
}

std::uint64_t hashFile(const std::string &path, std::uint64_t hash) {
    std::ifstream file(path, std::ios::binary);
    std::array<char, 128 * 1024> buffer{};
    while (file.read(buffer.data(), buffer.size()) || file.gcount())
        hash = hashBytes(
            {buffer.data(), static_cast<std::size_t>(file.gcount())}, hash);
    if (!file.eof() || file.bad())
        throw std::runtime_error("Could not fingerprint an NLU model file.");
    return hash;
}

} // namespace

std::uint64_t hashBytes(std::string_view bytes, std::uint64_t state) {
    for (const unsigned char byte : bytes) {
        state ^= byte;
        state *= 1099511628211ULL;
    }
    return state;
}

std::uint64_t commandPoolModelId(const NluConfig &config) {
    const auto encoder = hashFile(config.fast_model_path, initial_hash);
    const auto vocabulary = hashBytes("wordpiece-russian-v1", encoder);
    return hashFile(config.fast_vocab_path, vocabulary);
}

class CommandPool::Writer {
  public:
    Writer(fs::path path, std::uint64_t model_id, std::size_t width,
           std::size_t initial_count, PoolTestHooks hooks)
        : path_(std::move(path)), model_id_(model_id), width_(width),
          hooks_(std::move(hooks)), saved_(initial_count),
          queued_(initial_count), thread_([this] { work(); }) {}

    ~Writer() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        ready_.notify_one();
        thread_.join();
    }

    void submit(const std::vector<LearnedExample> &entries, std::size_t batch) {
        std::unique_lock lock(mutex_);
        const auto reference = error_ ? saved_ : queued_;
        if (entries.size() - reference >= batch && entries.size() > queued_)
            queue(entries);
    }

    void flush(const std::vector<LearnedExample> &entries) {
        std::unique_lock lock(mutex_);
        if (saved_ == entries.size())
            return;
        if (entries.size() > queued_ || (!job_ && !writing_))
            queue(entries);
        done_.wait(lock, [&] {
            return saved_ == entries.size() || (!job_ && !writing_);
        });
        if (saved_ < entries.size())
            std::rethrow_exception(error_);
    }

  private:
    void queue(const std::vector<LearnedExample> &entries) {
        job_ = entries;
        queued_ = entries.size();
        ready_.notify_one();
    }

    void work() noexcept {
        std::unique_lock lock(mutex_);
        for (;;) {
            ready_.wait(lock, [&] { return job_ || stopping_; });
            if (!job_)
                return;
            auto entries = std::move(*job_);
            job_.reset();
            writing_ = true;
            lock.unlock();
            std::exception_ptr failure;
            try {
                publish(path_, model_id_, width_, entries, hooks_);
            } catch (const std::exception &error) {
                failure = std::current_exception();
                logging::log(logging::Level::Warn, "nlu.pool", error.what());
            } catch (...) {
                failure = std::current_exception();
                logging::log(logging::Level::Warn, "nlu.pool",
                             "Could not publish NLU command pool.");
            }
            lock.lock();
            if (!failure)
                saved_ = entries.size();
            error_ = failure;
            writing_ = false;
            done_.notify_all();
        }
    }

    const fs::path path_;
    const std::uint64_t model_id_;
    const std::size_t width_;
    const PoolTestHooks hooks_;
    std::mutex mutex_;
    std::condition_variable ready_, done_;
    std::size_t saved_, queued_;
    std::optional<std::vector<LearnedExample>> job_;
    std::exception_ptr error_;
    bool writing_ = false;
    bool stopping_ = false;
    std::thread thread_;
};

CommandPool::CommandPool(const NluConfig &config, std::size_t width,
                         const std::unordered_set<std::string> &commands,
                         PoolTestHooks hooks)
    : batch_(config.command_pool_save_every) {
    if (config.command_pool_path.empty())
        return;
    try {
        const auto path = fs::absolute(config.command_pool_path);
        const auto model_id = commandPoolModelId(config);
        auto entries = readSnapshot(path, model_id, width, commands);
        for (const auto &example : entries)
            phrases_.insert(example.phrase_hash);
        writer_ = std::make_unique<Writer>(path, model_id, width,
                                           entries.size(), std::move(hooks));
        loaded_ = entries.size();
        entries_ = std::move(entries);
    } catch (const std::exception &error) {
        unavailable_ = true;
        logging::log(logging::Level::Warn, "nlu.pool", error.what());
    }
}

CommandPool::~CommandPool() {
    try {
        flush();
    } catch (const std::exception &error) {
        logging::log(logging::Level::Warn, "nlu.pool", error.what());
    } catch (...) {
        logging::log(logging::Level::Warn, "nlu.pool",
                     "Could not flush NLU command pool.");
    }
}

void CommandPool::confirm(const LearnedExample &example) {
    const auto [it, inserted] = phrases_.insert(example.phrase_hash);
    if (!inserted)
        return;
    try {
        entries_.push_back(example);
    } catch (...) {
        phrases_.erase(it);
        throw;
    }
    if (writer_)
        writer_->submit(entries_, batch_);
}

void CommandPool::flush() {
    if (unavailable_ && entries_.size() > loaded_)
        throw std::runtime_error(
            "NLU command-pool persistence is unavailable.");
    if (writer_)
        writer_->flush(entries_);
}

} // namespace smart_home::nlu::detail

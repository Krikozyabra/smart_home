#pragma once

#include "nlu/NluConfig.h"

#include <functional>
#include <memory>
#include <unordered_set>
#include <vector>

namespace smart_home::nlu::detail {

struct LearnedExample {
    std::string command;
    std::uint64_t phrase_hash;
    std::vector<float> embedding;
};

struct PoolTestHooks {
    std::function<void()> before_publish;
};

std::uint64_t commandPoolModelId(const NluConfig &config);
std::uint64_t hashBytes(std::string_view bytes, std::uint64_t state);

inline constexpr std::uint64_t initial_hash = 14695981039346656037ULL;

class CommandPool {
  public:
    CommandPool(const NluConfig &config, std::size_t width,
                const std::unordered_set<std::string> &commands,
                PoolTestHooks hooks);
    ~CommandPool();

    const std::vector<LearnedExample> &entries() const { return entries_; }
    void confirm(const LearnedExample &example);
    void flush();

  private:
    class Writer;
    std::vector<LearnedExample> entries_;
    std::unordered_set<std::uint64_t> phrases_;
    std::unique_ptr<Writer> writer_;
    std::size_t batch_;
    bool unavailable_ = false;
    std::size_t loaded_ = 0;
};

} // namespace smart_home::nlu::detail

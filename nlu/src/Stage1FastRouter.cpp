#include "Stage1FastRouter.h"

#include <onnxruntime_cxx_api.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <limits>
#include <numeric>
#include <stdexcept>
#include <unordered_map>

namespace smart_home::nlu::detail {
namespace {

constexpr std::size_t intent_count =
    static_cast<std::size_t>(FastIntent::Count);
constexpr std::array<std::string_view, intent_count> intent_names{
    "turn_on",
    "turn_off",
    "set_brightness",
    "increase_brightness",
    "decrease_brightness",
    "set_color",
    "read_status",
    "read_on_off",
    "read_brightness",
    "read_color",
    "read_temperature",
    "read_humidity",
    "read_contact",
    "read_battery",
    "read_power",
    "scan",
    "save",
    "set_ambiguity_policy",
    "add_or_update_room",
    "assign_device_room",
    "add_device"};

constexpr std::int64_t dynamic_sequence_length = 128;

void cleanLine(std::string &line, bool first) {
    if (!line.empty() && line.back() == '\r')
        line.pop_back();
    if (first && line.compare(0, 3, "\xef\xbb\xbf") == 0)
        line.erase(0, 3);
}

Ort::Env &environment() {
    static Ort::Env instance(ORT_LOGGING_LEVEL_FATAL, "smart_home_nlu");
    return instance;
}

Ort::SessionOptions sessionOptions(int threads) {
    Ort::SessionOptions options;
    options.SetIntraOpNumThreads(threads);
    options.SetInterOpNumThreads(1);
    options.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
    options.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
    options.AddConfigEntry("session.intra_op.allow_spinning", "0");
    options.AddConfigEntry("session.inter_op.allow_spinning", "0");
    return options;
}

class WordPiece {
  public:
    explicit WordPiece(const std::string &path) {
        std::ifstream file(path);
        std::string line;
        while (std::getline(file, line)) {
            cleanLine(line, ids_.empty());
            if (!validName(line) || !ids_.emplace(line, ids_.size()).second)
                throw std::runtime_error("NLU WordPiece vocabulary contains an "
                                         "invalid or duplicate token.");
        }
        if (!file.eof() || file.bad())
            throw std::runtime_error(
                "Could not read the NLU WordPiece vocabulary.");
        pad_ = required("[PAD]");
        unknown_ = required("[UNK]");
        start_ = required("[CLS]");
        stop_ = required("[SEP]");
    }

    bool tokenize(const RussianText &text, std::vector<std::int64_t> &ids,
                  std::vector<std::int64_t> &mask) {
        std::size_t offset = 0;
        bool known = false;
        ids[offset++] = start_;
        for (const auto &word : text.words) {
            const auto begin = offset;
            if (word.text.size() <= 100) {
                if (!appendPieces(word.text, ids, offset))
                    return false;
            }
            if (begin == offset) {
                if (offset == ids.size() - 1)
                    return false;
                ids[offset++] = unknown_;
            } else {
                known = true;
            }
        }
        ids[offset++] = stop_;
        std::fill(ids.begin() + offset, ids.end(), pad_);
        std::fill(mask.begin(), mask.begin() + offset, 1);
        std::fill(mask.begin() + offset, mask.end(), 0);
        return known;
    }

  private:
    std::int64_t required(const char *token) const {
        const auto it = ids_.find(token);
        if (it == ids_.end())
            throw std::runtime_error(
                "NLU WordPiece vocabulary lacks a required special token.");
        return it->second;
    }

    bool appendPieces(std::u32string_view word, std::vector<std::int64_t> &ids,
                      std::size_t &offset) {
        pieces_.clear();
        std::size_t begin = 0;
        while (begin < word.size()) {
            std::size_t end = word.size();
            for (; end > begin; --end) {
                piece_.assign(begin == 0 ? "" : "##");
                piece_ += utf8(word.substr(begin, end - begin));
                if (const auto it = ids_.find(piece_); it != ids_.end()) {
                    pieces_.push_back(it->second);
                    break;
                }
            }
            if (end == begin)
                return true;
            begin = end;
        }
        if (pieces_.size() > ids.size() - 1 - offset)
            return false;
        std::copy(pieces_.begin(), pieces_.end(), ids.begin() + offset);
        offset += pieces_.size();
        return true;
    }

    std::unordered_map<std::string, std::int64_t> ids_;
    std::string piece_;
    std::vector<std::int64_t> pieces_;
    std::int64_t pad_ = 0;
    std::int64_t unknown_ = 0;
    std::int64_t start_ = 0;
    std::int64_t stop_ = 0;
};

class Encoder {
  public:
    explicit Encoder(const NluConfig &config)
        : vocabulary_(config.fast_vocab_path),
          session_(environment(), config.fast_model_path.c_str(),
                   sessionOptions(config.num_threads)),
          memory_(Ort::MemoryInfo::CreateCpu(OrtArenaAllocator,
                                             OrtMemTypeDefault)) {
        describeInputs();
        describeOutput();
        ids_.resize(shape_[1]);
        mask_.resize(shape_[1]);
        segments_.resize(shape_[1]);
        const auto add = [&](const char *name, auto &buffer) {
            input_names_.push_back(name);
            inputs_.push_back(Ort::Value::CreateTensor<std::int64_t>(
                memory_, buffer.data(), buffer.size(), shape_.data(),
                shape_.size()));
        };
        add("input_ids", ids_);
        add("attention_mask", mask_);
        if (has_segments_)
            add("token_type_ids", segments_);
    }

    const std::vector<float> *embed(const RussianText &text) {
        if (!vocabulary_.tokenize(text, ids_, mask_))
            return nullptr;
        const auto *name = output_name_.c_str();
        session_.Run(Ort::RunOptions{nullptr}, input_names_.data(),
                     inputs_.data(), inputs_.size(), &name, &output_, 1);
        const auto shape = output_.GetTensorTypeAndShapeInfo().GetShape();
        if ((shape.size() != 2 && shape.size() != 3) || shape.front() != 1 ||
            shape.back() <= 0 || (shape.size() == 3 && shape[1] != shape_[1]))
            throw std::runtime_error(
                "NLU encoder returned an incompatible embedding shape.");
        const auto width = static_cast<std::size_t>(shape.back());
        if (!embedding_.empty() && width != embedding_.size())
            throw std::runtime_error(
                "NLU encoder changed the embedding width.");
        embedding_.assign(width, 0.F);
        const auto *values = output_.GetTensorData<float>();
        if (shape.size() == 2) {
            std::copy_n(values, width, embedding_.begin());
        } else {
            // The subsequent L2 normalization cancels the mean's scale factor.
            for (std::size_t row = 0; row < mask_.size() && mask_[row]; ++row)
                for (std::size_t column = 0; column < width; ++column)
                    embedding_[column] += values[row * width + column];
        }
        double sum_squared = 0;
        for (const auto value : embedding_)
            sum_squared += static_cast<double>(value) * value;
        if (!std::isfinite(sum_squared) || sum_squared <= 0)
            throw std::runtime_error(
                "NLU encoder returned a non-finite or zero embedding.");
        const auto norm = std::sqrt(sum_squared);
        for (auto &value : embedding_)
            value = static_cast<float>(value / norm);
        return &embedding_;
    }

  private:
    void describeInputs() {
        Ort::AllocatorWithDefaultOptions allocator;
        bool has_ids = false;
        bool has_mask = false;
        std::int64_t fixed_length = -1;
        for (std::size_t i = 0; i < session_.GetInputCount(); ++i) {
            const auto name = session_.GetInputNameAllocated(i, allocator);
            const auto type = session_.GetInputTypeInfo(i);
            const auto tensor = type.GetTensorTypeAndShapeInfo();
            const auto dimensions = tensor.GetShape();
            if (tensor.GetElementType() !=
                    ONNX_TENSOR_ELEMENT_DATA_TYPE_INT64 ||
                dimensions.size() != 2 ||
                (dimensions[0] != -1 && dimensions[0] != 1) ||
                (dimensions[1] != -1 && dimensions[1] < 3))
                throw std::runtime_error("NLU encoder inputs must be int64 "
                                         "tensors with shape [1, sequence].");
            if (dimensions[1] != -1) {
                if (fixed_length != -1 && fixed_length != dimensions[1])
                    throw std::runtime_error(
                        "NLU encoder inputs disagree on the sequence length.");
                fixed_length = dimensions[1];
            }
            const std::string_view input(name.get());
            if (input == "input_ids")
                has_ids = true;
            else if (input == "attention_mask")
                has_mask = true;
            else if (input == "token_type_ids")
                has_segments_ = true;
            else
                throw std::runtime_error("Unknown NLU encoder input.");
        }
        if (!has_ids || !has_mask)
            throw std::runtime_error(
                "NLU encoder requires input_ids and attention_mask.");
        shape_[1] = fixed_length > 0 ? fixed_length : dynamic_sequence_length;
    }

    void describeOutput() {
        Ort::AllocatorWithDefaultOptions allocator;
        int best = 0;
        bool ambiguous = false;
        for (std::size_t i = 0; i < session_.GetOutputCount(); ++i) {
            const auto type = session_.GetOutputTypeInfo(i);
            if (type.GetONNXType() != ONNX_TYPE_TENSOR)
                continue;
            const auto tensor = type.GetTensorTypeAndShapeInfo();
            const auto dims = tensor.GetShape();
            if (tensor.GetElementType() !=
                    ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
                (dims.size() != 2 && dims.size() != 3) ||
                (dims[0] != -1 && dims[0] != 1) ||
                (dims.size() == 3 && dims[1] != -1 && dims[1] != shape_[1]))
                continue;
            const auto name = session_.GetOutputNameAllocated(i, allocator);
            const std::string_view output(name.get());
            const int priority =
                output == "sentence_embedding" ? 3
                : output == "last_hidden_state" || output == "token_embeddings"
                    ? 2
                    : 1;
            if (priority > best) {
                best = priority;
                ambiguous = false;
                output_name_ = output;
            } else if (priority == best) {
                ambiguous = true;
            }
        }
        if (best == 0 || ambiguous)
            throw std::runtime_error(
                "NLU encoder needs one identifiable float32 embedding output.");
    }

    WordPiece vocabulary_;
    Ort::Session session_;
    Ort::MemoryInfo memory_;
    bool has_segments_ = false;
    std::array<std::int64_t, 2> shape_{1, 0};
    std::string output_name_;
    std::vector<std::int64_t> ids_, mask_, segments_;
    std::vector<const char *> input_names_;
    std::vector<Ort::Value> inputs_;
    Ort::Value output_{nullptr};
    std::vector<float> embedding_;
};

} // namespace

class Stage1FastRouter::Impl {
  public:
    explicit Impl(const NluConfig &config) : encoder(config) {
        std::ifstream file(config.fast_intents_path);
        std::string line;
        bool first = true;
        while (std::getline(file, line)) {
            cleanLine(line, first);
            first = false;
            if (line.empty() || line.front() == '#')
                continue;
            const auto tab = line.find('\t');
            const auto label = std::string_view(line).substr(0, tab);
            const auto intent =
                std::find(intent_names.begin(), intent_names.end(), label);
            if (tab == std::string::npos || intent == intent_names.end())
                throw std::runtime_error("NLU intent file requires a supported "
                                         "label and a tab-separated phrase.");
            const auto phrase = std::string_view(line).substr(tab + 1);
            const auto *embedding =
                validName(phrase)
                    ? encoder.embed(parseRussianText(phrase, true))
                    : nullptr;
            if (!embedding)
                throw std::runtime_error("NLU intent file contains a phrase "
                                         "that the encoder cannot tokenize.");
            prototypes[intent - intent_names.begin()].push_back(*embedding);
        }
        if (!file.eof() || file.bad() ||
            std::all_of(prototypes.begin(), prototypes.end(),
                        [](const auto &set) { return set.empty(); }))
            throw std::runtime_error(
                "Could not read usable NLU intent prototypes.");
    }

    std::optional<FastPrediction> classify(const RussianText &text) {
        const auto *embedding = encoder.embed(text);
        if (!embedding)
            return std::nullopt;
        auto best = -std::numeric_limits<float>::infinity();
        auto runner_up = best;
        FastIntent intent = FastIntent::Count;
        for (std::size_t i = 0; i < prototypes.size(); ++i) {
            if (prototypes[i].empty())
                continue;
            auto score = -1.F;
            for (const auto &example : prototypes[i]) {
                const auto similarity = std::inner_product(
                    embedding->begin(), embedding->end(), example.begin(), 0.0);
                score = std::max(score, static_cast<float>(
                                            std::clamp(similarity, -1.0, 1.0)));
            }
            if (score > best) {
                runner_up = best;
                best = score;
                intent = static_cast<FastIntent>(i);
            } else {
                runner_up = std::max(runner_up, score);
            }
        }
        return FastPrediction{intent, best, best - std::max(runner_up, -1.F)};
    }

  private:
    Encoder encoder;
    std::array<std::vector<std::vector<float>>, intent_count> prototypes;
};

Stage1FastRouter::Stage1FastRouter(const NluConfig &config) try
    : impl_(std::make_unique<Impl>(config)) {
} catch (const Ort::Exception &error) {
    throw std::runtime_error(
        std::string("Could not load or warm up the NLU encoder: ") +
        error.what());
}

Stage1FastRouter::~Stage1FastRouter() = default;

std::optional<FastPrediction>
Stage1FastRouter::classify(const RussianText &text) try {
    return impl_->classify(text);
} catch (const Ort::Exception &error) {
    throw std::runtime_error(std::string("NLU encoder inference failed: ") +
                             error.what());
}

} // namespace smart_home::nlu::detail

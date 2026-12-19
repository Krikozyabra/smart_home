/** @file NluConfig.h
 *  @brief Настройки локального каскада NLU.
 */
#pragma once

#include "actions/ActionCatalog.h"

#include <cstddef>
#include <filesystem>
#include <map>
#include <string>

namespace smart_home::nlu {

/// @brief Правило выбора при неоднозначности цели или параметров запроса.
enum class AmbiguityPolicy {
    Clarify,      ///< Запросить уточнение без выполнения действий.
    ApplyToGroup, ///< Применить к подходящим устройствам выбранной области.
    Reject        ///< Отклонить неоднозначный запрос.
};

/// @brief Настройки моделей, порогов и начальной политики каскада.
struct NluConfig {
    std::string fast_model_path;   ///< Файл ONNX-энкодера.
    std::string fast_vocab_path;   ///< Словарь WordPiece, по токену в строке.
    std::string fast_intents_path; ///< Эталонные фразы, в формате TSV.
    std::string llm_model_path;    ///< Файл GGUF декодера с чат-шаблоном.
    int num_threads = 2;           ///< Потоки CPU, от 1 до 4.
    float fast_path_threshold = 0.78F; ///< Минимальное сходство, (0, 1].
    float fast_path_margin = 0.08F;    ///< Минимальный отрыв, [0, 1).
    int context_tokens = 1024;   ///< Размер контекста, не менее 512 токенов.
    int max_output_tokens = 128; ///< Лимит генерации с запасом контекста 384.
    float temperature = 0.0F;    ///< Температура, [0, 2]. Ноль даёт greedy.
    AmbiguityPolicy ambiguity_policy = AmbiguityPolicy::Clarify;
    actions::ActionCatalog service_actions{}; ///< Каталог, копируемый движком.
    float synonym_threshold = 0.90F; ///< Минимальная вероятность, (0.5, 1].
    std::size_t command_pool_save_every = 5; ///< Новых связей на один снимок.
    std::filesystem::path
        command_pool_path{}; ///< Пустой путь оставляет пул в RAM.
    /// Версии поведения сервисов и сценариев по ID из service_actions.
    /// Изменение версии исключает загрузку ранее выученных синонимов.
    std::map<std::string, std::string> service_command_revisions{};
};

/**
 * @brief Проверяет параметры, фразы сервисов и доступность файлов моделей.
 * @param config Настройки, действительные до возврата.
 * @throws std::invalid_argument Некорректное значение или файл пуст,
 * отсутствует либо недоступен для чтения.
 */
void validateConfig(const NluConfig &config);

} // namespace smart_home::nlu

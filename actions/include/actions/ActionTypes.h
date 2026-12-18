/** @file ActionTypes.h
 * @brief Описания, вызовы и результаты сервисных действий.
 */
#pragma once

#include "devices/types/Value.h"

#include <atomic>
#include <chrono>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace smart_home::actions {

/** @brief Допустимые точные типы аргументов из Value. */
enum class ArgumentType { String, Integer, Boolean };

/** @brief Описание одного именованного аргумента. */
struct ArgumentDescriptor {
    std::string name;     ///< Имя в формате [a-z][a-z0-9_]*.
    ArgumentType type;    ///< Ожидаемый тип.
    bool required = true; ///< Обязателен ли аргумент.
};

/** @brief Описание действия для каталога и распознавания фраз. */
struct ActionDescriptor {
    std::string id;                    ///< Две или более части через точку.
    std::string description;           ///< Описание на русском языке в UTF-8.
    std::vector<std::string> examples; ///< Один или несколько примеров в UTF-8.
    std::vector<ArgumentDescriptor> arguments; ///< Схема с уникальными именами.
};

/** @brief Вызов действия с собственными значениями аргументов. */
struct ServiceAction {
    std::string id;                         ///< Идентификатор действия.
    std::map<std::string, Value> arguments; ///< Переданные аргументы.
};

/** @brief Результат сервисного вызова с необязательной репликой в UTF-8. */
struct ActionResult {
    /** @brief Состояние сервисного вызова. */
    enum class Status {
        Success,  ///< Действие успешно завершено.
        Accepted, ///< Внешний сервис принял запрос.
        Failed    ///< Вызов завершён с ошибкой.
    };
    Status status; ///< Состояние вызова.
    std::optional<std::string> reply; ///< Собственная реплика. Пустой optional
                                      ///< при успехе означает молчание.
};

/** @brief Контекст одного вызова. Признак отмены живёт до его окончания. */
struct ActionContext {
    std::chrono::steady_clock::time_point
        deadline; ///< Абсолютный срок по монотонным часам.
    const std::atomic_bool
        &cancelled; ///< Признак отмены, доступный из другого потока.

    /** @brief Проверяет отмену или наступление срока. Потокобезопасен.
     * @return true, если действие следует прекратить.
     */
    bool expired() const noexcept;
};

} // namespace smart_home::actions

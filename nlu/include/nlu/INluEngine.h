/** @file INluEngine.h
 *  @brief Контракт интерпретации запроса пользователя.
 */
#pragma once

#include "nlu/NluTypes.h"

#include <string_view>

namespace smart_home::nlu {

/** @brief Интерпретирует запрос по снимку дома без исполнения плана.
 *  @details Все вызовы одного экземпляра сериализует вызывающий код.
 *  Инференс выполняется синхронно, вне основного потока реактора.
 */
class INluEngine {
  public:
    virtual ~INluEngine() = default;
    INluEngine(const INluEngine &) = delete;
    INluEngine &operator=(const INluEngine &) = delete;

    /**
     * @brief Возвращает проверенный план, вопрос или отказ.
     * @param user_text Текст в UTF-8, действительный до возврата.
     * @param context Неизменяемый снимок, действительный до возврата.
     * @param pending Незавершённое уточнение, действительное до возврата.
     * @return Результат по значению. Пустой ввод возвращает отказ без
     * инференса.
     * @throws std::invalid_argument Некорректный UTF-8 в user_text.
     * @throws std::runtime_error Сбой модели или инференса.
     */
    virtual NluResult interpret(
        std::string_view user_text, const HomeContextSnapshot &context,
        const std::optional<PendingClarification> &pending = std::nullopt) = 0;

    /// @brief Задаёт политику для следующих вызовов interpret().
    virtual void setAmbiguityPolicy(AmbiguityPolicy policy) noexcept = 0;

    /// @brief Возвращает текущую политику.
    virtual AmbiguityPolicy ambiguityPolicy() const noexcept = 0;

  protected:
    INluEngine() = default;
    INluEngine(INluEngine &&) noexcept = default;
    INluEngine &operator=(INluEngine &&) noexcept = default;
};

} // namespace smart_home::nlu

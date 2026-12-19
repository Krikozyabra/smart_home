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

    /** @brief Принимает окончательное решение о догадке на потоке NLU.
     *  @param guess_id Номер из результата этого экземпляра.
     *  @param confirmed Успех исполнения и завершение окна без отмены.
     *  @details Решение принимается до начала следующего вызова interpret().
     *  Неизвестные, повторные и просроченные номера игнорируются.
     */
    virtual void resolveGuess([[maybe_unused]] std::uint64_t guess_id,
                              [[maybe_unused]] bool confirmed) {}

    /** @brief Дожидается фиксации остатка подтверждений.
     *  @details Вызывать из потока NLU либо после его остановки. Сохранять
     *  блокировку каталога состояния до завершения вызова и удаления движка.
     *  @throws std::runtime_error Ошибка записи. Можно повторить вызов.
     */
    virtual void flushCommandPool() {}

  protected:
    INluEngine() = default;
    INluEngine(INluEngine &&) noexcept = default;
    INluEngine &operator=(INluEngine &&) noexcept = default;
};

} // namespace smart_home::nlu

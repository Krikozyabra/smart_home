/** @file CascadeNluEngine.h
 *  @brief Каскад локальных моделей ONNX и GGUF.
 */
#pragma once

#include "nlu/INluEngine.h"

#include <memory>

namespace smart_home::nlu {

namespace detail {
struct NluTestAccess;
}

/** @brief Последовательный движок NLU, владеющий моделями и рабочими буферами.
 *  @details После перемещения объект возвращает Clarify в ambiguityPolicy(),
 *  игнорирует setAmbiguityPolicy() и выдаёт logic_error при interpret().
 */
class CascadeNluEngine final : public INluEngine {
  public:
    /**
     * @brief Проверяет настройки, загружает и прогревает обе модели.
     * @param config Настройки каскада.
     * @throws std::invalid_argument Некорректные параметры или пути.
     * @throws std::runtime_error Ошибка чтения данных, загрузки или прогрева.
     */
    explicit CascadeNluEngine(const NluConfig &config);
    ~CascadeNluEngine() override;

    CascadeNluEngine(const CascadeNluEngine &) = delete;
    CascadeNluEngine &operator=(const CascadeNluEngine &) = delete;
    CascadeNluEngine(CascadeNluEngine &&) noexcept;
    CascadeNluEngine &operator=(CascadeNluEngine &&) noexcept;

    /** @copydoc INluEngine::interpret
     *  @throws std::logic_error Движок был перемещён.
     */
    NluResult interpret(std::string_view user_text,
                        const HomeContextSnapshot &context,
                        const std::optional<PendingClarification> &pending =
                            std::nullopt) override;
    void setAmbiguityPolicy(AmbiguityPolicy policy) noexcept override;
    AmbiguityPolicy ambiguityPolicy() const noexcept override;
    void resolveGuess(std::uint64_t guess_id, bool confirmed) override;
    void flushCommandPool() override;

  private:
    friend struct detail::NluTestAccess;
    class Impl;
    explicit CascadeNluEngine(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace smart_home::nlu

/** @file ActionRegistry.h
 * @brief Регистрация и диспетчеризация сервисных действий.
 */
#pragma once

#include "actions/ActionCatalog.h"

#include <functional>
#include <memory>
#include <vector>

namespace smart_home::actions {

/** @brief Обработчик одного вида действия, принадлежащий реестру. */
class IAction {
  public:
    /** @brief Освобождает ресурсы обработчика. */
    virtual ~IAction() = default;

    /** @brief Выполняет проверенный вызов. Обработчик учитывает отмену и срок.
     * @param action Вызов, доступный до возврата.
     * @param context Контекст, доступный до возврата.
     * @return Собственный результат действия.
     */
    virtual ActionResult execute(const ServiceAction &action,
                                 const ActionContext &context) = 0;
};

/** @brief Владеет каталогом и обработчиками сервисных действий.
 * @details Регистрируется до первого вызова. Вызовы выполняются последовательно
 * в одном потоке. Зависимости, захваченные по ссылке, живут до конца всех
 * вызовов.
 */
class ActionRegistry {
  public:
    /// Сигнатура функции с заимствованными аргументами и собственным
    /// результатом.
    using Handler = std::function<ActionResult(const ServiceAction &,
                                               const ActionContext &)>;

    /** @brief Регистрирует описание и принимает владение обработчиком.
     * @param descriptor Описание.
     * @param handler Обработчик.
     * @throws std::invalid_argument Пустой обработчик, ошибочное описание или
     * повторный ID.
     */
    void add(ActionDescriptor descriptor, std::unique_ptr<IAction> handler);

    /** @brief Регистрирует описание и принимает во владение функцию.
     * @param descriptor Описание.
     * @param handler Функция.
     * @throws std::invalid_argument Пустая функция, ошибочное описание или
     * повторный ID.
     */
    void add(ActionDescriptor descriptor, Handler handler);

    /** @brief Предоставляет каталог описаний.
     * @return Ссылка на каталог, принадлежащий реестру.
     */
    const ActionCatalog &catalog() const;

    /** @brief Вызывает один обработчик после валидации. Отмена даёт статус
     * Failed.
     * @param action Вызов.
     * @param context Контекст вызова.
     * @return Собственный результат действия.
     * @throws std::invalid_argument Неизвестное действие или ошибочные
     * аргументы.
     * @details Исключения обработчика передаются вызывающему.
     */
    ActionResult execute(const ServiceAction &action,
                         const ActionContext &context) const;

  private:
    ActionCatalog catalog_;
    std::vector<std::unique_ptr<IAction>> handlers_;
};

} // namespace smart_home::actions

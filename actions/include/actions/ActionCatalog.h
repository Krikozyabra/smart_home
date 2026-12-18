/** @file ActionCatalog.h
 * @brief Копируемый каталог описаний сервисных действий.
 */
#pragma once

#include "actions/ActionTypes.h"

#include <string_view>

namespace smart_home::actions {

/** @brief Владеет описаниями в порядке добавления.
 * @details Копии независимы. Одновременное изменение и чтение запрещено.
 */
class ActionCatalog {
  public:
    /** @brief Проверяет и добавляет описание.
     * @param descriptor Описание, передаваемое каталогу.
     * @throws std::invalid_argument Некорректное описание или повторный
     * идентификатор.
     */
    void add(ActionDescriptor descriptor);

    /** @brief Ищет описание по точному идентификатору.
     * @param id Идентификатор.
     * @return Указатель до следующего изменения или уничтожения каталога либо
     * nullptr.
     */
    const ActionDescriptor *find(std::string_view id) const;

    /** @brief Возвращает описания в порядке регистрации.
     * @return Представление, действительное до изменения или уничтожения
     * каталога.
     */
    const std::vector<ActionDescriptor> &entries() const;

    /** @brief Проверяет идентификатор, типы и значения аргументов.
     * @param action Проверяемый вызов.
     * @return true, если вызов соответствует известному описанию.
     */
    bool accepts(const ServiceAction &action) const;

  private:
    std::vector<ActionDescriptor> entries_;
};

} // namespace smart_home::actions

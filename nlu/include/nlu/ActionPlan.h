/** @file ActionPlan.h
 *  @brief Декодирование записанного плана и проверка по снимку дома.
 */
#pragma once

#include "nlu/NluTypes.h"

#include <string_view>

namespace smart_home::nlu {

/**
 * @brief Декодирует непустой JSON-массив действий без загрузки моделей.
 * @param json UTF-8 JSON, действительный до возврата функции.
 * @return Действия по значению в порядке массива.
 * @throws std::invalid_argument Неверный формат, вопрос или отказ в плане.
 */
std::vector<NluAction> decodeActionPlan(std::string_view json);

/**
 * @brief Проверяет исполнимость всех действий по актуальному дому и каталогу.
 * @param plan Проверяемый план.
 * @param home Актуальный снимок дома.
 * @param services Доступные сервисы и схемы их аргументов.
 * @return false для пустого плана, вопроса, отказа или недопустимого действия.
 * @note Функция синхронна. Входные данные нужны до возврата и не изменяются.
 */
bool validActionPlan(const std::vector<NluAction> &plan,
                     const HomeContextSnapshot &home,
                     const actions::ActionCatalog &services);

} // namespace smart_home::nlu

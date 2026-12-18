/** @file BuiltinActions.h
 * @brief Стандартные действия без внешних сервисов.
 */
#pragma once

#include "actions/ActionRegistry.h"

namespace smart_home::actions {

/** @brief Регистрирует часы, календарь и приветствие с локальным временем
 * процесса.
 * @param registry Реестр до запуска обработчиков.
 * @throws std::invalid_argument Идентификатор стандартного действия уже
 * зарегистрирован.
 */
void registerBuiltinActions(ActionRegistry &registry);

} // namespace smart_home::actions

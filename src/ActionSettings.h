/** @file ActionSettings.h
 * @brief Привязки голосовых команд одного запуска.
 */
#pragma once

#include "actions/ActionRegistry.h"
#include "nlu/NluTypes.h"

#include <map>

namespace smart_home::runtime {
/// Реестр и планы принадлежат приложению и живут до остановки worker.
struct ActionSettings {
    actions::ActionRegistry registry;
    std::map<std::string, std::vector<nlu::NluAction>> scenarios;
};

/** @brief Регистрирует локальные действия и загружает необязательные привязки.
 * @param path Путь относительно рабочего каталога или отсутствие файла
 * настроек.
 * @param[out] catalog Копия описаний с дополнительными именами сценариев.
 * @throws std::invalid_argument При ошибке файла, схемы или ссылки на сервис.
 * @pre Окружение стабильно до возврата. Вызывать до запуска потоков.
 */
ActionSettings loadActions(const std::optional<std::string> &path,
                           actions::ActionCatalog &catalog);
} // namespace smart_home::runtime

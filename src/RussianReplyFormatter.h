/** @file RussianReplyFormatter.h
 * @brief Текст голосового ответа по результату исполнения команды.
 */
#pragma once

#include "cli/DeviceOperation.h"

#include <optional>
#include <string_view>

namespace smart_home::runtime {
/** @param text Строка UTF-8, заимствованная на время вызова.
 * @return Текст для Silero с числами прописью и русскими буквами.
 * Функция не использует изменяемого общего состояния.
 */
std::string formatRussianReply(std::string_view text);
/** @brief Формирует ответ для успешно завершившейся операции.
 * @param name Отображаемое имя устройства.
 * @param operation Выполненная команда и её типизированные аргументы.
 * @param result Значение диспетчера, если оно было возвращено.
 * @return Самостоятельный текст для последующей обработки formatRussianReply().
 * При записи без результата указывает единственный переданный аргумент или
 * подтверждает выполнение команды. Входные данные заимствуются на время вызова.
 */
std::string describeDeviceResult(std::string_view name,
                                 const cli::DeviceOperation &operation,
                                 const std::optional<Value> &result);
} // namespace smart_home::runtime

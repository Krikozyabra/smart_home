/** @file ActionJson.h
 * @brief Внутренняя проверка JSON для настроек, ответов провайдера и планов.
 */
#pragma once

#include <json-c/json.h>

#include <memory>
#include <string_view>

namespace smart_home::actions::detail {
using JsonDocument = std::unique_ptr<json_object, decltype(&json_object_put)>;

/// Возвращает владеющий документ или пустой указатель при ошибке формата.
/// Отвергает повторные ключи и неоднозначные преобразования json-c.
JsonDocument parseActionJson(std::string_view bytes, int depth = 32);
} // namespace smart_home::actions::detail

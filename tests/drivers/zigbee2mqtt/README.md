# Примеры сообщений Zigbee2MQTT для тестов драйверов

Целевой формат — [Zigbee2MQTT 2.7.2](https://github.com/Koenkk/zigbee2mqtt/blob/2.7.2/lib/extension/bridge.ts#L746-L767)
с [zigbee-herdsman-converters 25.98.0](https://github.com/Koenkk/zigbee2mqtt/blob/2.7.2/package.json).
Примеры составлены вручную по описаниям моделей. Адреса, имена и показания
вымышлены. Каталог сокращён до полей, нужных для проверки. Реальный мост
и реальные устройства при подготовке примеров не использовались.

Для проверки с настоящим координатором и датчиком SNZB-06P есть
[отдельный стенд с Docker Compose](stand/README.md).

В `bridge-devices.json` лежит тело сообщения `zigbee2mqtt/bridge/devices`.
По [проекту автообнаружения](../../../specs/drivers/design.md) шесть устройств
дают семь записей в инвентаре. Два канала реле получают отдельные ключи.
У лампы оба представления цвета описывают одно свойство.

| Модель | Поля в отчётах | Ожидаемые возможности |
| --- | --- | --- |
| [Tuya TS0505](https://github.com/Koenkk/zigbee-herdsman-converters/blob/v25.98.0/src/devices/tuya.ts#L2875-L2884) | `state`, `brightness`, `color`, `color_mode` | `on_off`, `brightness`, `color` |
| [Tuya TS0002](https://github.com/Koenkk/zigbee-herdsman-converters/blob/v25.98.0/src/devices/tuya.ts#L5626-L5645) | `state_l1`, `state_l2` | По одной `on_off` на каждый канал |
| [Xiaomi WSDCGQ01LM](https://github.com/Koenkk/zigbee-herdsman-converters/blob/v25.98.0/src/devices/lumi.ts#L1477-L1490) | `temperature`, `humidity`, `battery` | `temperature`, `humidity`, `battery` |
| [SONOFF SNZB-06P](https://github.com/Koenkk/zigbee-herdsman-converters/blob/v25.98.0/src/devices/sonoff.ts#L1959-L1964) | `occupancy` | `presence` |
| [SONOFF SNZB-04PR2](https://github.com/Koenkk/zigbee-herdsman-converters/blob/v25.98.0/src/devices/sonoff.ts#L1902-L1907) | `contact` | `contact` с инверсией значения |
| [Xiaomi ZNCZ02LM](https://github.com/Koenkk/zigbee-herdsman-converters/blob/v25.98.0/src/devices/lumi.ts#L1884-L1890) | `state`, `power`, `device_temperature` | `on_off`, `power`. Температура розетки игнорируется |

В `reports.json` примеры идут в порядке приёма. Поле `topic` задаёт тему,
а `payload` содержит передаваемый JSON-объект. Поле `expected` служит
эталоном для теста и в MQTT не передаётся. Оно связывает `physical_id`
с принятыми свойствами `Device`, включая повторы значений. Цвет записан как
массив `[red, green, blue]`. Отсутствующие в эталоне свойства должны
сохранить предыдущее значение.

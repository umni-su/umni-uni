# um_peer_events

Подписанные UDP-события датчиков между доверенными устройствами UMNI.

Заменяет периодический REST-опрос `/api/state` в `um_automations`: изменение
датчика отправляется сразу, без опроса раз в 10 с. Peer-действия (`then`/`else`
с полем `peer`) остаются на REST и не затрагиваются.

## Сеть

- Протокол: UDP, порт **`5140`** (`UM_PEER_EVENT_PORT`), отдельный от syslog.
- Направление: отправитель шлёт unicast на сохранённый `last_ip` доверенного
  устройства из `trust.json`. mDNS не вызывается — адрес обновляет фоновый
  таймер `um_trust`.
- Надёжность: каждое изменение отправляется дважды, раз в 60 с рассылается
  heartbeat с последними известными значениями. Дубликаты отсекаются по
  nonce ring из `um_trust`.
- Вся тяжёлая работа (HMAC, cJSON, `sendto`, чтение DIO) выполняется в одной
  задаче `peer_pub` с собственным стеком. Обработчик `UMNI_EVENT_SENSOR_CHANGED`
  и callback таймера только кладут маленький item в очередь — стек `sys_evt` и
  `Tmr Svc` не переполняется.

## Фильтрация

Отправитель обходит `um_trust_list()` и отправляет событие только тем peer-ам,
у которых `um_trust_peer_has(peer_id, cap_name)` истинно. Например, если на
`.179` для `umni-4803a0` выданы права `inp1`, `inp2`, то `.178` получит только
эти датчики.

На первом heartbeat кэш заполняется состояниями `inpN`/`outN` через
`um_dio_get_input()` и `um_dio_get_output()` (DIO инициализируется позже
`um_peer_events_init()`). Дальше кэш обновляется из `UMNI_EVENT_SENSOR_CHANGED`.

## Формат датаграммы

```json
{
  "id": "umni-8aa578",
  "cap": "inp2",
  "sub": "",
  "v": 1,
  "b": true,
  "ts": "1795889235982",
  "n": "<hex nonce>",
  "s": "<hex HMAC-SHA256>"
}
```

Подписывается строка:

```text
<id>\n<cap>\n<sub>\n<%.3f value>
```

HMAC считается общим секретом пары из `/spiffs/trust.json` через
`um_trust_sign()` с method=`UDP`, path=`/event`. Проверка —
`um_trust_verify_datagram()`: время в окне `UM_TRUST_TS_WINDOW_MS`, nonce не
повторялся, HMAC совпал. Повторные копии и просроченные пакеты молча
отбрасываются, чужие — пишут warning в лог.

Приёмник после успешной проверки обновляет `last_ip` отправителя и публикует
`UMNI_EVENT_PEER_SENSOR_CHANGED` с `um_event_peer_sensor_payload_t`.

## Инициализация

Вызывать **после `um_network_init()`** — `socket()` требует готового TCP/IP стека.
Компонент дополнительно вызывает идемпотентный `esp_netif_init()` на случай,
если сеть ещё не поднималась. `um_automations_init()` вызывается раньше,
поэтому подписка на `UMNI_EVENT_PEER_SENSOR_CHANGED` уже создана:

```c
um_trust_init();
um_automations_init();
um_network_init();
um_peer_events_init();
```

## Логи

```text
I (...) um_peer_events: Peer events initialized on UDP port 5140
W (...) um_peer_events: Rejected UDP event from 192.168.88.179 (umni-8aa578): ESP_ERR_INVALID_RESPONSE
```

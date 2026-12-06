# План реализации подхода B для DDA MP

> **Инструкция агенту (обязательно):**
> 1. После каждой компактизации сессии **сначала прочитай этот файл
>    целиком**, затем `netplay_action_audit.md` и `netplay_render.audit.md`.
> 2. Перед изменением кода выбери задачу по ID из §5.
> 3. После каждого изменения кода обнови:
>    - §9 «Статус» (статус задачи, дата, коммит),
>    - §9 «Changelog» (что изменено),
>    - §9 «Что протестировано» (что именно проверено и чем),
>    - §10 «Риски/решения», если появилось новое ограничение.
> 4. Не помечай задачу `DONE`, пока не выполнены её acceptance criteria и
>    тесты из §8. Если тесты не запускались — ставь `DONE (not tested)` и
>    укажи причину.
> 5. Не удаляй старые записи changelog; только добавляй новые.

**Статус плана:** active
**Последнее обновление:** 2026-12-04
**Публикация:** обычные коммиты и теги заливаются на GitHub. GitHub Release
с zip-архивом публикуется по явному запросу пользователя (первый такой
релиз — `ddamp-v4.0a-377`, Windows x64); без запроса релизы не публиковать.
**Текущая оценка B:** ~45–50% архитектуры (P0+P1 закрыты), ~30–35%
«нативного UI как в одиночке», ~70–75% играбельного vertical slice на
тестовом полигоне.
**Исходные аудиты:**
- `netplay_action_audit.md` — расхождения действий/валидации.
- `netplay_render.audit.md` — расхождения рендера/UI.

---

## 1. Что считается «готовым B»

B — это не «ещё несколько intent'ов», а архитектура:

1. **Хост — единственный авторитет.** Клиент не меняет игровой мир напрямую;
   все изменения проходят через команды, хост валидирует и применяет.
2. **У клиента есть interest-managed зеркало мира**, достаточное для
   нативного UI: карта/субмапы, предметы, машины, существа, персонаж,
   календарь/погода, overmap.
3. **Нативный UI исполняется на клиенте** тем же кодом, что в одиночной игре
   (`veh_interact`, `game::examine`, `inventory_selector`, `game_menus`,
   `iexamine`, `workbench`, turrets, zones и т.д.), с клиентскими шрифтами,
   языком, темой и UI-опциями.
4. **Мутации из UI перехватываются** на высокоуровневых границах и уходят на
   хост типизированными командами; ответ — ACK/NACK + дельта состояния.
5. **Хост не блокируется на клиентских меню.** Клиент может держать UI
   открытым; хост продолжает свой цикл/ходы (с учётом turn parity).
6. **Remote UI (A-fallback)** используется только для ещё не портированных
   экранов, а не как основной путь.
7. **Моды/данные/версии согласованы** (манифест + handshake), id разрешаются
   одинаково.
8. **Реконнект/полный resync** не оставляют stale items/vehicles/creatures.
9. **Рендер:** клиент рисует нативный UI своими настройками; для одного и
   того же состояния/настроек он совпадает с single-player reference.
   Хостовый UI может отличаться настройками — это нормально для B.
10. **Безопасность/производительность:** команды валидируются, есть лимиты,
   interest radius, дельты, профилирование.

## 2. Non-goals

- Детерминированная lockstep-симуляция (вариант C) — не цель.
- Полное зеркало **всего** мира/всех z-level'ов — только interest-managed
  рабочий набор вокруг игроков.
- Замена одиночной игры; netplay-режим должен оставаться опциональным.
- Идеальный anti-cheat уровня MMO; базовая валидация и защита от случайных/
  вредоносных payload'ов — обязательны.

## 3. Целевая архитектура

### 3.1. Компоненты

1. **SessionHost (host)**
   - session registry, per-session NPC, region/player scope;
   - CommandRegistry, validators, execution, ACK/NACK;
   - state replication (interest management, deltas);
   - turn parity, AFK, reconnect.
2. **SessionClient (client)**
   - Transport/CommandSink;
   - ClientMirror (map/vehicles/items/creatures/character/weather/overmap);
   - Native UI runtime + mutation interceptors;
   - local message/event log;
   - optional RemoteUI fallback.
3. **Wire protocol**
   - `HELLO`/handshake: game version, netplay version, mod manifest, data
     manifest, tileset/data hash;
   - `SNAPSHOT`/`DELTA`: interest regions, revisions, checksums;
   - `COMMAND`/`COMMAND_RESULT`: typed id, args, generation/epoch,
     idempotency key, result;
   - `EVENT`: messages, sounds, UI requests (fallback), session state;
   - `REMOTE_UI`: only for fallback.
4. **Shared schema**
   - command IDs/payloads and state records should have one source of truth
     (JSON schema / generated code) to avoid host/client drift.

### 3.2. Границы мутаций (mutation interception)

Перехватывать не каждую строчку, а высокоуровневые операции:

- `Character::assign_activity` / activity start/finish;
- `map` mutations: bash, destroy, open/close, traps, fields, furniture,
  terrain changes, item add/remove, liquid transfer;
- `vehicle` mutations: install/remove/repair/refill/drain, controls, engines,
  turrets, electronics, cargo, labels, doors, crew;
- item transfer: pick up, drop, wield/wear, insert, unload, reload, consume;
- dialogue/trade/mission effects;
- EOC activation;
- character state changes initiated by UI (not periodic simulation).

В идеале — один `CommandSink` в клиентском UI, который вызывается из этих
точек; локальное зеркало обновляется оптимистично только там, где это
безопасно, и всегда перезаписывается дельтой хоста.

## 4. Текущее состояние (baseline)

| Слой | Состояние | Комментарий |
|---|---|---|
| Конверт интентов | PARTIAL | `intent_request`, `client_send_intent`, `host_pump_intents`; ручная цепочка `if` |
| Авторитет/scoping | PARTIAL | `region_scope`, player/prompt scope, generation checks; валидация неполная |
| Зеркало персонажа | PARTIAL/GOOD | `CHARACTER_JSON`, `mp_uid`, нативные inventory/@/craft/pickup; не все поля применяются |
| Карта/предметы | PARTIAL | клетки/тайлы/свет; предметы упрощённые; нет полного `map`-зеркала |
| Машины | PARTIAL/WEAK | только `vehicle_parts` sprites; нет `vehicle`-объекта |
| Существа | PARTIAL | NPC/monster JSON; внешний вид/анимации могут отличаться |
| Погода/overmap | PARTIAL/WEAK | `weather_id`/turn; overmap только seen-блок |
| Нативный UI | PARTIAL/GOOD | inventory/@/craft/pickup/vehicle (native `veh_interact` по умолчанию); остальное — uilist/A-fallback/disabled |
| Command registry | TODO | нет типизированного registry/валидаторов |
| Delta/interest/reconcile | TODO | снапшоты/статусы, без дельт/ACK/отката |
| Mod/data manifest | TODO | клиент грузит свои данные; проверки совпадения нет |
| Render data completeness | PARTIAL | сайдбар/лог/миникарта/overmap/погода/опции неполные |

---

## 5. Workstreams и задачи

Статусы: `TODO` / `WIP` / `PARTIAL` (есть legacy-реализация) / `DONE` /
`BLOCKED` / `DONE (not tested)`.

### P0. Тестовый стенд и baseline

| ID | Задача | Файлы/области | Зависимости | Acceptance | Статус |
|---|---|---|---|---|---|
| P0-1 | Создать тестовый мод `netplay_test` с картой-полигоном | `data/mods/netplay_test/*` | — | мод грузится, сценарий стартует в полигоне | DONE |
| P0-2 | Создать тестовый мир `Netplay Test` + host/client userdir | `mptest/*`, скрипты | P0-1 | host/client стартуют в фиксированных точках | DONE (join + нативный кадр) |
| P0-3 | Тестовый драйвер: последовательности клавиш/intent'ов, reset, assert | `netplay/test_driver.*`, env hooks | P0-2 | сценарий выполняется без ручного UI | TODO |
| P0-4 | Single-player reference baselines для UI/рендера | скриншоты/логи | P0-1 | есть эталоны для каждого экрана/настроек | TODO |
| P0-5 | Диагностика: state hash, command log, mirror diff, desync detector | netplay diag | P1/P2 | по логу видно расхождение | TODO |
| P0-6 | Матрица тестов и CI/скрипты | docs/scripts | P0-1..5 | матрица из §8 автоматизирована | TODO |

### P1. Command bus / registry / validation

| ID | Задача | Файлы/области | Зависимости | Acceptance | Статус |
|---|---|---|---|---|---|
| P1-1 | Схема команды: id, args, generation/epoch, actor, target, idempotency | `netplay.h`, schema | — | одна схема для host/client | DONE (`command_id`, args, generation, sid) |
| P1-2 | `CommandRegistry` на хосте; замена ручной цепочки `host_pump_intents` | `netplay_world.cpp` | P1-1 | новые действия регистрируются без `if` | DONE (все известные intent'ы в registry; fallback только для неизвестных) |
| P1-3 | `CommandSink` на клиенте + wrappers | `netplay_ui.cpp` | P1-1 | UI вызывает sink, не пишет напрямую | TODO |
| P1-4 | ACK/NACK/result/error model; таймауты/retry | protocol | P1-1 | клиент видит успех/ошибку | TODO |
| P1-5 | Generation/epoch/revision; stale rejection | protocol | P1-1 | устаревшая команда не применяется | PARTIAL (exact duplicate drop by `command_id`; generation/revision legacy) |
| P1-6 | Rate limit/backpressure/per-session queue | host | P1-2 | очередь не растёт бесконечно | TODO |
| P1-7 | Портировать все текущие intent'ы в команды (список из action audit) | `netplay_world.cpp` | P1-2 | legacy intents только shim | TODO |
| P1-8 | Idempotency/duplicate suppression | protocol | P1-4 | retry не применяет дважды | TODO |

### P2. Client world mirror

| ID | Задача | Файлы/области | Зависимости | Acceptance | Статус |
|---|---|---|---|---|---|
| P2-1 | Дополнить character mirror: moves/view_offset/avatar-only/state | `netplay_ui.cpp` | P1-1 | sidebar/UI видят те же значения | TODO |
| P2-2 | Полное map/submap-зеркало: terrain/furniture/traps/fields/memory | client mirror | P2-9 | `map` пригоден для UI | PARTIAL (terrain/furniture/trap/graffiti/полный field list/map memory; transient items/fields/traps вне кадра инвалидируются; item contents — TODO) |
| P2-3 | Полные items: contents/ammo/rot/ownership/color/variant/uid/deltas | item serializer | P2-2 | item UI/actions точны | PARTIAL (ground items: type/variant/damage/seed/filthy/corpse flags/charges/rot/active/uid/owner/ammo metadata; on-demand ITEM_JSON gives full contents/ammo; freshness refresh and contents-edit routing — TODO) |
| P2-4 | Полные vehicles: serialize/deserialize, parts/tools/cargo/crew/labels/doors | `vehicle` JSON | P2-2 | `veh_interact` работает | DONE (vehicle JSON mirror under avatar, 91 parts; plus on-demand `VEHICLE_JSON` for any visible vehicle, multiple real vehicle objects in the mirror, look-panel request, full object checksum; extra objects are refreshed on re-request, dropped when they overlap the primary vehicle, and TTL-pruned after their parts leave the frame; native UI — P3-4) |
| P2-5 | Creatures: NPC/monster mirror, appearance/equipment/effects/visibility | creature JSON | P2-2 | существа и их UI совпадают | DONE (visible creatures stream as full JSON; client tracker/compass verified: monster type/HP/effect/attitude, NPC arm HP/effect/wielded/worn backpack/attitude; appearance from tile cells/JSON; NPC character_id is not preserved by npc serialization, so the checksum uses type/pos/HP/attitude/facing) |
| P2-6 | Calendar/weather: turn/type/intensity/temp/wind | snapshot | — | погода/время/виджеты | TODO |
| P2-7 | Overmap: known/seen, cities/roads/specials/notes/markers/tracking | overmap | P2-2 | overmap UI пригоден | TODO |
| P2-8 | Interest management: per-player bubble, z, submap priorities | replication | P2-2 | трафик ограничен | TODO |
| P2-9 | Snapshot/delta protocol + revision + checksum + full resync | replication | P2-2 | нет stale/пропусков | PARTIAL (per-session revision; checksum over visible terrain/furniture/trap/fields/items/creatures/vehicle parts and full on-demand vehicle objects; mismatch log/resync request; deltas — TODO) |
| P2-10 | Mirror lifecycle: reset/reconnect; no local turn simulation | client | P2-9 | reconnect чистый | TODO |
| P2-11 | Map cache/lighting invalidation after deltas | client | P2-2 | нет чёрных/старых клеток | TODO |
| P2-12 | Инвалидация transient-слоёв (items/fields/traps) при сдвиге interest-frame; map memory — только terrain/decoration/symbol, без предметов | client mirror | P2-2 | вне кадра нет stale items/fields | DONE (items/fields/traps/graffiti очищаются при выходе клетки из кадра; terrain/furniture остаются в mirror/map memory) |

### P3. Native UI integration

| ID | Задача | Файлы/области | Зависимости | Acceptance | Статус |
|---|---|---|---|---|---|
| P3-1 | `SessionWorld`/`GameView` или mirror-game mode | client | P2 | UI читает зеркало | TODO |
| P3-2 | Перехват мутаций (activities/map/vehicle/item/character/dialogue/EOC) | client | P3-1/P1 | UI не меняет мир напрямую | TODO |
| P3-3 | Перевести native inventory/@/craft/pickup на command bus | client | P1/P3-2 | actions идут через registry | PARTIAL |
| P3-4 | Native `veh_interact` на клиенте | `veh_interact` | P2-4/P3-2 | все examine-действия локальны | DONE (native UI; `e` → direction prompt → `examine_at` → `interact_with`-меню, `EXAMINE_VEHICLE` — нативный `veh_interact`; repair/refuel/rename/relabel/remove/mend/install/siphon/unload/shape/crew через command bus) |
| P3-5 | Native `vehicle::interact_with` (верхнее меню) | `vehicle_use` | P2-4 | без JSON-моста | DONE (vehicle_menu_here + client actions: EXAMINE_VEHICLE/USE_WORKBENCH/FAUCET_FILL/LOCKPICK/USE_TOOL/SMART_ENGINE/TURRET_RELOAD/TURRET_AIM/ACTIVATE_EOC; turret single/all/auto aim; остальные строки — safe host callbacks) |
| P3-6 | Native `game::examine`/`iexamine` + выбор клетки | `game`/`iexamine` | P2-2/P3-2 | контекстное меню как в SP | PARTIAL (direction prompt и highlighted `can_examine_at`; host `examine_at` для vehicle/part_con/trap/terrain/furniture/pickup; питомцы/mech/paybot/friendly-монстры — нативные меню; NPC — нативное меню с Talk через dialogue bridge; консоли — native computer_session с bridged uilist/query, текст терминала остаётся на хосте) |
| P3-7 | Native action/main/ESC menus | `handle_action`/`main_menu` | P3-2 | меню/действия как в SP | PARTIAL (client main menu: help/keybindings/options/autopickup/safemode/color/world mods/long wait/disconnect; action menu по категориям + suggested actions по зеркалу; native `handle_action_menu`/точные веса — TODO) |
| P3-8 | Native item menu (`inventory_item_menu`) | `game_inventory` | P2-3 | заменить `mp_client_item_menu` | DONE (native `game::inventory_item_menu` on the mirror; host actions routed by `mp_uid`, container/recipe/auto-pickup stay local; old custom menu removed) |
| P3-9 | Native trade/dialogue/mission UI | `npctalk`/`trade`/`mission` | P2-5 | без uilist-замен | DONE (native NPC menu, host dialogue bridged per topic, native trade_ui + uid commit, native mission_ui over serialized missions; accept/turn-in идут через dialogue) |
| P3-10 | Native zone manager | `clzones`/`zonemap` | P2-2 | создание/редактирование зон | DONE (native `zone_manager_ui` на клиенте поверх mirror обычных зон хоста; commit через `zones_commit` + generation hash; autopilot follow/stop/pre-collision/patrol; vehicle/personal зоны остаются host-authoritative) |
| P3-11 | Native overmap UI | `overmap_ui` | P2-7 | полная карта/маркеры | PARTIAL (stock `ui::omap::display()` по seen-блоку с хоста; редактирование заметок/маршрутов на клиенте — TODO) |
| P3-12 | Native construction UI | `construction` | P2-2 | требования/превью | DONE (нативный `construction_menu(false)` на клиенте: категории, стадии, требования/инструменты/время, доступность по зеркалу, превью и выбор клетки; commit-хук вместо локального расхода компонентов шлёт intent `construct`, host повторно проверяет и строит; старый uilist — fallback при `DDA_MP_NATIVE_RENDER=0`) |
| P3-13 | Native workbench/tools/liquid/smart controller/turrets/EOC/bike rack/capture/tiedown/harness/planter/tool attach | `iexamine`/`vehicle`/`turret`/`smart_controller_ui` | P2/P3-2 | каждый экран локально | DONE (workbench, tools, liquid, smart controller, turrets, EOC, planter, tiedown, harness, capture, bike rack и tool attach — рантайм; attach ищет инструмент во всём дереве инвентаря, host валидирует toolkit/allowed) |
| P3-14 | Local prompts: query_yn/query_int/uilist/string_input/popup/direction | client | P3-1 | без prompt bridge | PARTIAL (uilist retval, цепочка uilist→query_int и direction bridge исправлены/покрыты regression-тестами; popup/остальные prompt-типы — по мере надобности) |
| P3-15 | Remote UI fallback только для unported screens | `netplay_ui` | P5 | fallback маркирован | PARTIAL (prompt) |
| P3-16 | Удалить/выключить per-action uilist-замены по мере портирования | netplay_ui | P3-3..13 | нет дублирующих меню | PARTIAL (удалён мёртвый `mp_run_view_recipe`; пункты `Vehicle status`/`Vehicle parts` клиентского action-меню и строка `parts` верхнего меню `^` открывают нативный `veh_interact` на зеркале, а не второй хостовый uilist; legacy `vehicle_info`/`vehicle_parts` остались только fallback'ом и тест-хуками (`DDA_MP_TEST_CLIENT_ACTION=vehicle_info/vehicle_parts`). Осознанно не переведены экраны, где нативный UI мутировал бы клиентское зеркало или не имеет хостового моста: dialogue/mission offers/journal, bionics/mutations, `control_engines`, workbench-in-vehicle, autopilot, spellbook; они не дублируют другой экран. `movement mode` переведён на нативный пикер: общий `choose_movement_mode` (тот же `uilist`, что и в SP) строится по зеркалу персонажа, выбор уходит интентом `movement_mode` на хост, включая строку «Cycle move mode»; старый uilist удалён. `(s)mash` тоже переведён: клиент вызывает тот же `choose_adjacent(«Smash where?»)`/`choose_direction`, что и хост (нативный static_popup, стрелки и клик мышью по тайлу), больше не рисует собственный hint и подсветку восьми тайлов; выбранное смещение уходит интентом `smash`, хост валидирует и запускает bash/pulp) |

### P4. Рендер и данные нативного UI

| ID | Задача | Файлы/области | Зависимости | Acceptance | Статус |
|---|---|---|---|---|---|
| P4-1 | Native sidebar из полного зеркала; `SIDEBAR` оставлен только fallback (`DDA_MP_NATIVE_SIDEBAR=0`) | `netplay_ui`, `panels` | P2-1/P2-2 | панели, лог и миникарта как SP, значения полные | DONE (`game::draw_panels()`; fallback сохранён) |
| P4-2 | Единый native message log (host events + local), без дублей/потерь | client log | P2 | лог как SP, scroll/aging | DONE (EVENT_TEXT -> `Messages` -> `draw_messages`; ImGui-лог только fallback) |
| P4-3 | Native minimap/overmap panel | client | P2-7 | позиция/размер/zoom как SP | DONE (native `draw_mminimap`; `pixel_minimap` читает streamed block) |
| P4-4 | Native aim/look panels | client | P2 | без host `AIM_PANEL` или fallback | PARTIAL (native look `x` через `g->look_around()`; native aim panel — TODO) |
| P4-5 | Tileset/data manifest + mod id resolution/fallback | handshake | P6 | одинаковые id/спрайты | PARTIAL (data hash, mod versions, tileset id в WELCOME и `manifest_check`; content hash tileset — TODO) |
| P4-6 | Light/weather/visibility sync для native renderer | client | P2-6 | нет расхождений света | PARTIAL (чёрный кадр устранён; остались артефакты панелей) |
| P4-7 | Политика UI style/font/language/theme (клиентские настройки) | docs/options | — | нет mixed-language/чужих шрифтов | PARTIAL (клиентское меню Options/Colors/Keybindings работает локально; синхронизация стиля/шрифтов host↔client не форсируется) |
| P4-8 | Camera/layout/framing под native UI | `netplay_ui` | P2/P3 | соответствует SP | PARTIAL |
| P4-9 | Screenshot/golden image harness | tests | P0-4 | матрица скриншотов | PARTIAL (`DDA_MP_TEST_SCREENSHOT` сохраняет кадр клиента; golden-сравнение — TODO) |

### P5. Remote UI fallback

| ID | Задача | Файлы/области | Зависимости | Acceptance | Статус |
|---|---|---|---|---|---|
| P5-1 | Протокол RemoteUI: ImGui draw lists / curses cells + input | netplay | P1 | один канал | TODO |
| P5-2 | Per-session UI lifecycle/modal/blocking policy | host | P5-1 | хост не блокируется без нужды | TODO |
| P5-3 | Texture/font/scale sync; security | netplay | P5-1 | корректный рендер | TODO |
| P5-4 | Список fallback-экранов; deprecate по мере P3 | docs | P3 | fallback только явно | TODO |

### P6. Mods/version/data

| ID | Задача | Файлы/области | Зависимости | Acceptance | Статус |
|---|---|---|---|---|---|
| P6-1 | `HELLO`: game/netplay version, mod list/order/versions, data hash | protocol | P1 | несовместимый клиент отклонён | DONE (protocol v4: HELLO game/netplay; WELCOME mod versions + FNV hash; client `manifest_check`) |
| P6-2 | Data/tileset manifest; id validation; fallback | client | P6-1 | нет missing-id крашей | PARTIAL (моды/версии/hash и tileset id проверяются; content-hash tileset ещё нет) |
| P6-3 | Save/world/character compatibility | session | P6-1 | reconnect/старые сейвы | TODO |

### P7. Robustness/security/performance

| ID | Задача | Файлы/области | Зависимости | Acceptance | Статус |
|---|---|---|---|---|---|
| P7-1 | Матрица валидации команд: distance/LOS/ownership/tools/skills/state/turn | host | P1/P3 | нет auto-target/range дыр | PARTIAL (control vehicle theft/hands/reins, fire range/LOS, reach/butcher/NPC distance; tools/skills/state неполные) |
| P7-2 | Anti-cheat/rate limit/JSON sanitization | host | P1 | вредоносный клиент ограничен | TODO |
| P7-3 | Desync detection: state hashes/revision/resync | netplay | P2-9 | расхождение обнаруживается | PARTIAL (`snapshot::mirror_hash` over map/items/fields/creatures/vehicle parts + full on-demand vehicle-object hash + per-session revision; client logs host/client and requests a resync snapshot on mismatch; deltas — TODO) |
| P7-4 | Reconnect/crash recovery/multi-client | netplay | P2-10 | 2–4 клиента стабильны | PARTIAL (reconnect/resume PASS: `avatar resume nick=player id=5 sid=2`; 2 клиента PASS: `sessions=2 avatars=2 alive=2`; 3 клиента PASS: `sessions=3 avatars=3 alive=3`; остаётся 4-й клиент, soak и независимые send-очереди для медленных соединений) |
| P7-5 | Performance: delta size, interest radius, host CPU, client RAM | profiling | P2-8 | бюджет соблюдается | TODO |
| P7-6 | Host UI blocking policy: никаких клиентских модалок на хосте | host | P3 | хост не ждёт меню | TODO |

### P8. Regression/release

| ID | Задача | Файлы/области | Зависимости | Acceptance | Статус |
|---|---|---|---|---|---|
| P8-1 | Action regression matrix из `netplay_action_audit.md` | tests | P3/P7 | все действия покрыты | PARTIAL (20 suites pass: prompt_chain/direction/planter/audit/workbench/suggest/item_menu/npc/dialogue/computer/trade/trade_ui/mission_ui/char_parity/tiedown/harness/capture/bikerack/pet/zones + autopilot runtime; render - TODO) |
| P8-2 | Render regression matrix из `netplay_render.audit.md` | tests | P4 | все экраны/настройки | TODO |
| P8-3 | Single-player reference + client-native comparison | tests | P0-4/P4 | golden screenshots | TODO |
| P8-4 | Mod compatibility tests | tests | P6 | набор модов проходит | TODO |
| P8-5 | Long-run/stress/reconnect | tests | P7 | без утечек/десинков | PARTIAL (20-мин soak host+1 client PASS: 573 шага, sessions=1, 0 disconnect/error/death, host WS 1303–1309 MB, delta −2.8 MB; multi-client soak — позже) |
| P8-6 | Release checklist | docs | all | готовность B | TODO |

---

## 6. Traceability: аудит → задачи

### 6.1. `netplay_action_audit.md`

| Аудит | Проблема | Решение в B | Задачи |
|---|---|---|---|
| 1.1 Examine | uilist вместо `veh_interact`; ходы/детали | native vehicle mirror + native `veh_interact` + commands | P2-4, P3-4, P4-1 |
| 1.2 Top-level `^` | часть строк disabled/кастомные | native `interact_with` on mirror; commands | P3-5, P3-13 |
| 1.3 Legacy vehicle intents | дубли/неполные проверки | удалить после native; команды с валидацией | P1-7, P3-4, P7-1 |
| 2 Control vehicle | обход locked/theft/two-handed/reins; optimistic flag | `ACTION_CONTROL_VEHICLE` → command + host stock checks; ACK | P7-1, P3-5 |
| 3 movement_mode | нет стоимости смены режима | native action path/command validator | P3-7, P7-1 |
| 3 ACTION_SLEEP/MOVE | упрощения vs stock | native action handlers on mirror | P3-7 |
| 4 pickup by type | неверный предмет при одинаковом типе | uid-based pickup rows + full item mirror | P2-3, P1-3 |
| 4 fire/reach | нет range/LOS валидации | command validators | P7-1 |
| 5 autoattack | reimplementation vs stock | native `avatar_action` path on client + command | P3-7, P7-1 |
| 5 suicide/sort/default ammo | упрощения | native UI + host validation | P3-7, P7-1 |
| 6 NPC distance | нет range проверки | command validators + native dialogue/trade | P7-1, P3-9 |
| 7 Hotkeys | int вместо input_event | native UI (локальные hotkeys) | P3-4/P3-5/P4-7 |
| 8 Verified | generation/uid проверки | сохранить, перенести в command framework | P1-5/P1-8 |

Статус на `ddamp-v4.0a-355`: control vehicle закрыт полностью (hotwire, theft/hands/reins, ванильная engine-start activity), стоимость `movement_mode`, stable uid для pickup (подтверждено рантаймом на двух одинаковых предметах с разным damage), range/LOS для `fire`/`reach_attack`/`butcher`, дистанция NPC talk/trade/mission, siphon/faucet fill с выбором контейнера, refuel по выбранной детали/предмету, `query_int` bridge, washing machine/dishwasher и planter (рантайм); пункт 7 (hotkeys) закрыт для bridged-меню полным `input_event`; LOCKPICK pick-only; `e` → `interact_with`-меню → нативный `veh_interact` (проверено скриншотом и снаружи), workbench, `Use <tool>`, smart controller, turret reload, turret aim (single/all/auto) и EOC (проверено рантаймом). P3-5 закрыт по строкам меню. `e` использует нативный direction prompt: клиент подсвечивает клетки через `can_examine_at`, выбранное направление уходит как `examine_at`; host открывает vehicle-меню или выполняет part_con/trap/iexamine и пересылает сообщения. Общее action menu (Enter) считает suggested actions по клиентскому зеркалу, как vanilla; предметное меню — настоящий `game::inventory_item_menu` на mirror с uid-маршрутизацией host-действий. NPC examine открывает нативное меню, Talk идёт через host dialogue с bridged uilist (реплика + ответы). Консоли запускают native `computer_session`, меню и yes/no идут через prompt bridge. Trade — настоящий `trade_ui` на клиенте с NPC-зеркалом и uid-commit на host; mission UI — настоящий `mission_ui` на сериализованных миссиях. Соседняя машина стримится по выбранной клетке (host-скан остаётся fallback). Протокол — v4 с data manifest: HELLO game/netplay, WELCOME mod versions + hash + tileset id, preflight missing/version check, post-load `manifest_check`; ошибки показываются как join error. Prompt bridge: исправлен сброс `uilist` retval (`query_setup`/`clear`), цепочка `uilist → query_int` проверена; `choose_direction` на хосте уходит клиенту как `direction`-prompt и возвращает выбранное смещение (нужно вложенным действиям: tiedown/harness/размещение мебели). Planter: seed-UI и `query_int` отвечаются клиентом, семена уходят в cargo seed drill (`seeds=1 ground=0`); прямой тестовый install теперь обновляет vehicle-кэш карты, как это делает activity-путь. Строки vehicle-меню с host-callback могут помечаться `client_action` и исполняться хостом по индексу; tiedown, harness, capture и bike rack проверены рантаймом. `examine_at` для существ открывает нативные `pet_menu`/`mfriend_menu`/mech/paybot; NPC-диалоги и консоли остаются TODO. EOC-эффекты выполняются на сессионном аватаре; `u_message` в EOC не показывается, потому что talker — NPC.

Аудит состояния персонажа (`ddamp-v4.0a-343`/`344`): HP конечностей, боль, мораль, фокус, навыки/exercise, рецепты и идентификация книг совпадают host/client. `learned_recipes` теперь сохраняется для NPC-сессии, `items_identified` и `player_identification` — per-session у session-аватара; клиент получает набор в зеркале. Найденный stale-cache морали исправлен в 344: `player_morale::load` очищает points и сбрасывает `level_is_valid`, поэтому повторный deserialize пересчитывает уровень. Остальные найденные расхождения — в 9.6.

### 6.2. `netplay_render.audit.md`

| Аудит | Проблема | Решение в B | Задачи |
|---|---|---|---|
| 1.1 SIDEBAR dead | host cells не используются | native sidebar from mirror; `SIDEBAR` удалить/fallback | P4-1, P2-1/2 |
| 1.2 avatar/npc | типы персонажа расходятся | mirror-game/`Character` view с правильным типом | P3-1, P4-1 |
| 1.3 layout only names/toggle | widths/heights/options не синхронизированы | native panel definitions/options on client | P4-1, P4-7 |
| 1.4 curses/pixel | разные слои/метрики | native UI layout как SP | P4-1, P4-8 |
| 1.5 bg/colors | хостовые фоны/цвета теряются | native client theme for native UI | P4-1, P4-7 |
| 1.6 width/clipping | host/client TERM различаются | native client layout | P4-1, P4-8 |
| 1.8 missing fields | moves/vehicle/map/global | full mirror fields | P2-1, P2-2, P2-4 |
| 2 Log | host log не стримится; local diffs | единый native log + event stream | P4-2 |
| 3.1 prompt bridge | title/desc/colors/callbacks | native UI; fallback RemoteUI only | P3-14, P5 |
| 3.2 veh_menu title/desc | теряются | native `veh_menu` on mirror | P3-5 |
| 3.3 examine uilist | не native | P3-4 | P2-4, P3-4 |
| 3.8 vehicle menu fields | symbol/colors/desc hint | native menu | P3-5 |
| 4.1 EXAMINE | DONE: direction prompt + `examine_at`; консоли/существа — TODO | native `game::examine`/target cursor | P3-6 |
| 4.2 OPEN/CLOSE | auto-target | native action/target | P3-6/P3-7 |
| 4.3 EXAMINE_AND_PICKUP | DONE: prompt + pickup listing; консоли/существа — TODO | native examine + pickup | P3-6 |
| 4.4 action menu | custom | native `game::action_menu` | P3-7 |
| 4.5 main/ESC | custom | native `main_menu` in session mode | P3-7 |
| 4.6 inventory | item menu custom | native `inventory_item_menu` | P3-8 |
| 4.7 craft | partial | native crafting + workbench | P3-3/P3-13 |
| 4.8 construction | native construction UI | native construction UI | P3-12 |
| 4.9 dialogue/trade/mission | custom uilist | native UIs | P3-9 |
| 4.10 zones | read-only | native zone manager | P3-10/P3-11 |
| 4.11 vehicle info/parts/engine | custom | native `veh_interact` | P3-4/P3-5 |
| 4.12 pickup | scratch selector | native pickup on mirror | P2-3/P3-3 |
| 4.13 other context | custom/absent | native action UIs | P3-6/P3-7 |
| 5.1 tileset/data | client own | data manifest/handshake | P4-5/P6 |
| 5.2 light/color/visibility | client renderer/options | native renderer + synced light/weather | P2-6/P4-6 |
| 5.3 items | simplified | full item mirror | P2-3 |
| 5.4 corpses | simplified | full item mirror | P2-3 |
| 5.5 vehicles | sprites only | full vehicle mirror | P2-4 |
| 5.6 creatures | partial appearance | full creature mirror | P2-5 |
| 5.7 fields/terrain | partial | full map mirror | P2-2 |
| 5.8 weather | only id | full weather/temperature | P2-6 |
| 5.9 animations | independent | native render timing | P4-8 |
| 5.10 camera | full-window vs host | native camera/layout | P4-8 |
| 5.11 overmap | sparse | full overmap mirror/UI | P2-7/P3-11 |
| 5.12 minimap | pixel fixed | native minimap panel | P4-3 |
| 5.13 aim/look | host panel | native aim/look | P4-4 |
| 6.x missing host screens | absent | native ports | P3-13 |
| 7.x options/font/lang | unsynced | client-native policy + manifest | P4-5/P4-7/P6 |
| 8.x host anchor/log/popup | host side effects | commands/event stream, no host modals | P7-6/P4-2 |
| 9.x ASCII fallback | different | native renderer/fallback | P4-5/P4-8 |

---

## 7. Пользовательская карта/мод для тестов

**Ответ: да, это возможно и оптимально.** Чистого JSON «на все случаи» не
хватит, но тестовый мод + сценарий + mapgen + тестовые хуки покрывают
практически все actions/UI/render.

### 7.1. Структура мода

`data/mods/netplay_test/`:

- `modinfo.json` — id `netplay_test`, зависимость `dda`.
- `scenarios.json` — сценарий `netplay_test_scenario`.
- `professions.json` — профессия со всеми навыками/инструментами/предметами.
- `start_locations.json` — старт в тестовом бункере.
- `mapgen/` — `netplay_test_facility.json` (palette + rooms).
- `overmap/` — `overmap_terrain`, `overmap_special`, city/road.
- `npcs.json` / `npc_classes.json` — союзник, торговец, mission-giver,
  враг, животное.
- `missions.json` — тестовая миссия (accept/turn-in).
- `item_groups.json` — наборы инструментов/жидкостей/семян/патронов.
- `monstergroups.json` — тестовые монстры.
- `eocs.json` — reset/setup/teleport/zone/weather при необходимости.
- `vehicles` — использовать существующие прототипы + тестовый хук для
  установки конкретных частей/повреждений.

### 7.2. Планировка полигона

Один OMT/бункер с зонами:

1. **Hub/спавн** — профессия, locker, debug-консоль, точка респавна.
2. **Vehicle garage** — все прототипы машин с интервалом; машины с
   controls, engines, turrets, autopilot, smart controller, electronics,
   reactors, batteries, solar, cargo, seats, curtains, doors, locks, alarms,
   immobilizer, bike rack, animal harness, planter, workbench, tools,
   tanks, faucet, purifier, autoclave, washing machine, dishwasher, MWS,
   boiler, cameras, stereos, lights.
3. **Examine hall** — по одному terrain/furniture/trap/field: workbench,
   computer, ATM, vending, door/window, bed, crafting station, EOC terminal,
   locked door, curtain, liquid source.
4. **NPC hall** — ally, trader, mission giver, enemy, animal, monster;
   дистанции для dialogue/trade/mission/harness/capture.
5. **Liquid lab** — tanks, faucet, purifier, containers, funnels, spills,
   clean/dirty water, fuel.
6. **Crafting hall** — workbench, tools, components, light/dark, nearby
   items, recipe variants.
7. **Turret/aim hall** — turrets with controls, ammo, manual/auto modes,
   target dummies, smart controller.
8. **Zones/overmap room** — patrol/loot zones, notes, overmap special,
   roads/city.
9. **Render lab** — dark/bright rooms, windows, different z-levels, weather
   exposure, graffiti, item variants, vehicle rotations, NPC worn/wielded,
   corpses, liquids, fields, map memory.
10. **Vehicle damage/examine bay** — damaged/broken/reinforced parts,
    missing parts, tools/lift/jack, all part categories.
11. **Lock/security room** — locked doors, alarm, immobilizer, hotwire,
    ownership/theft.
12. **Reconnect/death room** — safe area for session tests.

### 7.3. Что покрывается JSON, а что хуками

JSON/mapgen:
- terrain/furniture/traps/fields/items/monsters/NPC templates/vehicles
  (размещение), overmap special, scenario/profession/start, missions,
  item groups, EOC.

Тестовые хуки (обязательны):
- создать/удалить зоны; выставить погоду/время/свет;
- выдать точные предметы/части машин/повреждения;
- заспавнить NPC с нужным отношением/миссией/товаром;
- телепортировать host/client в точку сценария;
- открыть/закрыть конкретный UI, отправить клавиши/intent;
- сбросить состояние между кейсами (reload save/snapshot);
- сделать скриншот и state dump.

### 7.4. Почему это лучший стенд

- Фиксированные координаты/состояния → воспроизводимость.
- Один мир → все экраны и действия в одном сценарии.
- Можно держать host и client в разных комнатах/на разных персонажах.
- Можно сравнивать native client UI с single-player reference на том же
  состоянии и настройках.
- Регресс: golden screenshots + логи команд/состояний.

### 7.5. Ограничения

- Не всё задаётся чистым JSON (зоны, погода, точные части машин, UI state).
- RNG/анимации/погода могут давать flaky-скриншоты; нужен freeze через
  тестовые хуки.
- Мод должен быть изолирован; не влиять на обычные сохранения.
- Для полного покрытия «всех действий» потребуется матрица, а не один
  линейный сценарий.

---

## 8. Тестовая стратегия

### 8.1. Уровни

1. **Unit**: сериализация команд/состояний, валидаторы, generation,
   idempotency.
2. **Integration host+client**: команда → ACK → дельта → состояние.
3. **UI/native**: каждый экран на клиенте, локальные настройки.
4. **Render regression**: golden screenshots single-player vs client.
5. **Multi-client**: 2–4 клиента, разные регионы/UI.
6. **Reconnect/stress**: обрыв, resync, длинная сессия.
7. **Mods/data**: разные наборы модов/версии/тайлсеты.

### 8.2. Матрица действий

- Все строки `^`: examine, tracking, hotwire, alarm, release, engine,
  handbrake, individual engines, autopilot, electronics, smart controller,
  turrets (modes/aim/reload/unload), horn, cables, tools, autoclave/washer/
  dishwasher/MWS/boiler, pickup, curtains, faucet, purify, capture, tiedown,
  bike rack, harness, planter, workbench, tool attach, fold, locks, EOC.
- Examine actions: install/repair/remove/refill/siphon/unload/mend/rename/
  relabel/crew/shape.
- Inventory: wield/wear/take off/drop/insert/unload/reload/consume/read/
  activate/mend/disassemble/favorite/pocket settings.
- Context: examine/open/close/pickup/smash/butcher/fire/reach/use.
- NPC: talk/dialogue choices/trade buy/sell/missions accept/turn-in/journal.
- Crafting/construction/workbench.
- Zones/overmap.
- Movement/vehicle driving/turn passing.
- Death/suicide/reconnect.

### 8.3. Матрица рендера

Для каждого экрана/состояния:
- tileset: стандартный/альтернативный;
- theme/colors;
- font/language/UI scale;
- sidebar position/spacers/layout;
- zoom;
- weather/light/dark;
- 1 и 2 клиента;
- host/client same/different settings.
Сравнивать client native UI с single-player reference, а не с host UI
(для B host UI может отличаться настройками).

### 8.4. Автоматизация

- `DDA_MP_TEST_*` env/CLI: сценарий, reset, assert, screenshot.
- Логи: `netplay_control.log`, `netplay_actions.log`, state hash,
  command id/result, mirror diff.
- Golden images + image diff с маскированием анимаций/погоды.
- CI/локальные скрипты: host+client, 2–4 клиента.
- Каждый баг/audit finding → regression case.

---

## 9. Статус и журнал

### 9.1. Статус по фазам

| Фаза | Статус | Комментарий |
|---|---|---|
| P0 test harness | TODO | плана/мода пока нет |
| P1 command bus | TODO | текущие intents — legacy |
| P2 world mirror | PARTIAL | character strong; map/vehicles weak |
| P3 native UI | PARTIAL/GOOD | inventory/@/craft/pickup/vehicle native; остальное uilist/disabled |
| P4 render data | GOOD | native map/panels/sidebar/log/minimap из packet-backed состояния; overmap widgets частично |
| P5 remote UI | PARTIAL | prompt bridge — primitive fallback |
| P6 mods/version | TODO | нет manifest/handshake |
| P7 robustness | PARTIAL | scoping/generation есть; validation gaps |
| P8 regression | TODO | нет полигона/матрицы |

### 9.2. Changelog

| Дата | Коммит | Изменение | Тесты |
|---|---|---|---|
| 2026-11-25 | ddamp-v4.0a-289 | Создан план B; baseline по аудитам | not tested (план) |
| 2026-11-25 | ddamp-v4.0a-289 | Полигон `netplay_test`: сценарий/профессия/стартовая локация, 4 OMT, NPC-шаблоны; исправлены JSON (`skills.level`, `items`/`item`, `charges`); мир `Netplay Test` создаётся и сохраняется | мод грузится без JSON-ошибок; персонаж и 3 NPC созданы; карты сгенерированы |
| 2026-11-25 | ddamp-v4.0a-289 | Фикстура: 6-я машина гаража больше не въезжает в стену; дверь лаборатории совмещена с дверью гаража; `rotate:false` у overmap_special | подтверждено на свежем мире: 6/6 машин, `t_reb_cage` нет, двери `(23,11)`↔`(0,11)` совпадают, стартовый special без поворота |
| 2026-11-25 | ddamp-v4.0a-289 | Protocol fix: крупные строки снапшота (`status`, `weather`, creature JSON, `critter_overlays`, `graffiti`) переведены на 32-битную длину; причина — переполнение `uint16_t` на JSON аватара >65 КБ | `rx snap #1 tiles=1568` вместо `tiles=0`; `canvas=1`; tile-секция парсится |
| 2026-11-25 | ddamp-v4.0a-289 | Host+client auto-run: `--mpclient`, `DDA_MP_TEST_AVATAR=player`, `DDA_MP_TEST_AVATAR_AUTO=1`; клиент получает снапшот и привязывает аватара | TCP `Established`, `avatar op kind=3`, `panels: host layout applied`, `snapapply #1` |
| 2026-11-25 | ddamp-v4.0a-289 | `background_pane` в `run_view_loop`: `stdscr` ack-ается до tile-canvas; устранён чёрный кадр из input-pump между двумя корректными present'ами | replay и native: `netplay_present_client_*` стабильно ~273 КБ, карта и native-sidebar видны; `drawwin stdscr` больше не каждый кадр |
| 2026-11-25 | ddamp-v4.0a-289 | Версия netplay-протокола поднята до 2 из-за несовместимого формата снапшота (32-битные длины строк); старый клиент получает явный DENY | host/client одной сборки соединяются; несовместимый клиент отклоняется |
| 2026-11-25 | ddamp-v4.0a-290 | P1: `intent_request::command_id` (опциональный trailing u32) и точное отбрасывание дублей; первый `CommandRegistry` с обработчиками `help`/`test.registry` | host/client: `intent tx test.registry` → `registry ok sid=1 cmd=1 action=test.registry`; `rx snap tiles=1568` |
| 2026-11-25 | ddamp-v4.0a-291 | P1-2: в registry перенесены vehicle control/menu/engine/info, suicide, sort_armor, movement_mode, zones, grab/grab-test, haul/autohaul | сборка; host/client с `test.registry` — `registry ok`, `rx snap tiles=1568` |
| 2026-11-25 | ddamp-v4.0a-292 | P1-2: в registry перенесены smash, reach_attack, use_winch, butcher, construct, workout; legacy-блоки удалены | сборка; host/client с `test.registry` — `registry ok`, `rx snap tiles=1568` |
| 2026-11-25 | ddamp-v4.0a-293 | P1-2: в registry перенесены vehicle parts/repair/refuel, pick_style, default_ammo, recraft | сборка; host/client с `test.registry` — `registry ok`, `rx snap tiles=1568` |
| 2026-11-25 | ddamp-v4.0a-294 | P1-2: в registry перенесены craft/craft.all, test_spell_cast, cast_spell, mission_journal | сборка; host/client с `test.registry` — `registry ok`, `rx snap tiles=1568` |
| 2026-11-25 | ddamp-v4.0a-295 | P1-2: в registry перенесены autoattack, fire, chat | сборка; host/client с `test.registry` — `registry ok`, `rx snap tiles=1568` |
| 2026-11-25 | ddamp-v4.0a-296 | P1-2: в registry перенесены talk_npc и dialogue_choice | сборка; host/client с `test.registry` — `registry ok`, `rx snap tiles=1568` |
| 2026-11-25 | ddamp-v4.0a-297 | P1-2 завершён: в registry перенесены миссии (offers/accept/turnin-list/turnin) и торговля (list/buy/sell); legacy-цепочка пуста | host/client с `test.registry` — `registry ok`, `rx snap tiles=1568` |
| 2026-11-25 | ddamp-v4.0a-298 | P2-4 WIP: снапшот несёт полный `vehicle_json` + абсолютную позицию; клиент собирает `vehicle` (91 часть) из пустого прототипа; broadcast-кадры больше не затирают зеркало | host отправляет JSON ~50 КБ; клиент: `vehicle: mirror applied parts=91`; `veh_at` пока 0 |
| 2026-11-25 | ddamp-v4.0a-299 | P2-4 WIP: кэш vehicle JSON по session-origin, fallback-создание submap, empty-prototype deserialize; добавлена диагностика `veh_at` | автономные прогоны приостановлены по просьбе; сборка проверяется отдельно |
| 2026-11-25 | ddamp-v4.0a-300 | P2-4: origin для `vehicle_json` всегда берётся из session-кадра/кэша; fallback на `snap.origin`, если `veh_ox/oy/oz` нулевые | сборка успешна; автономный тест не запускался |
| 2026-11-25 | ddamp-v4.0a-301 | P2-4 подтверждён: клиент собирает реальный `vehicle` из JSON (91 часть) и `veh_at(avatar)` возвращает 1 | `vehicle: mirror applied parts=91 pos=... veh_at=1` |
| 2026-11-25 | ddamp-v4.0a-302 | P3-4 WIP: native `veh_interact` на клиенте за `DDA_MP_NATIVE_VEH_INTERACT`; ремонт/заправка отправляются интентами, остальные действия пока блокируются | сборка; автономный прогон не выполнялся |
| 2026-11-26 | ddamp-v4.0a-303 | P3-4: тестовый хук `DDA_MP_TEST_CLIENT_VEH_INTERACT` (спавн машины + открытие native `veh_interact`); полноэкранный vehicle UI на клиенте подтверждён | `action: native veh_interact`; `netplay_present_client_200.png` — части/двигатель/колёса/баки/описание |
| 2026-11-26 | ddamp-v4.0a-304 | P3-4: `vehicle_rename` и `vehicle_relabel` добавлены в registry; native UI отправляет их на хост | `intent tx vehicle_rename`; host `vehicle rename sid=1 name=Netplay Test Car` |
| 2026-11-26 | ddamp-v4.0a-305 | P3-4: `vehicle_remove` и `vehicle_mend` добавлены в registry; native UI отправляет индекс части, хост запускает activity/починку на авторитетной машине | `intent tx vehicle_remove`; host `vehicle remove sid=1 part=90` |
| 2026-11-26 | ddamp-v4.0a-306 | P3-4 closeout: `vehicle_install/siphon/unload/shape/crew` в registry; исправлен учёт слива (`handle_npc_liquid` по значению); native `veh_interact` включён по умолчанию | suite: `install installed=79 parts=92`, `siphon drained=200`, `unload fuel=none`, `shape part=0 variant=cover`, `crew part=1 npc=0 assigned=1`; клиент получил зеркало `parts=92` |
| 2026-11-26 | ddamp-v4.0a-307 | Аудит-фиксы: control vehicle parity (locked/theft/двуручное оружие/`RESTRICT_HANDS`/вожжи), stable uid для `pickup.action`, проверки дистанции `fire`/`reach_attack`/`butcher`/NPC-talk-trade-mission, стоимость `movement_mode`, refuel по выбранной детали и предмету | golf cart: `take drv=1 engine=1`; suite без регрессий (`install parts=92`, `siphon drained=200`); pickup/fire — сборка + код-ревью, без рантайм-прогона |
| 2026-11-26 | ddamp-v4.0a-308 | Siphon parity: клиент выбирает контейнер (или «на пол»), хост переливает в выбранный item по uid; refuel принимает выбранную деталь и uid топлива | suite: `siphon via_uid=1 drained=200` (бутылка), `refuel part=78 after=200`; install/shape/crew/unload без регрессий |
| 2026-11-26 | ddamp-v4.0a-309 | Locked vehicle/hotwire: запертая машина борт-ит сессионного аватара и открывает host-меню `interact_with`; HOTWIRE выполняется на хосте. Плюс runtime-тесты аудита (fire range, NPC distance, pickup uid) | `menu ... HOTWIRE safe=1 enabled=1`; `test hotwire locked=1->0`; повторный `^` → `take ... drv=1 engine=1`; `Target out of range`; `That NPC is too far away`; pickup `uids=1 uid=30767` |
| 2026-11-26 | ddamp-v4.0a-310 | Engine-start parity: вместо `start_engines_direct()` используется ванильный `start_engines()` activity (время/условия); сообщения activity пересылаются клиенту после завершения; тесты GOLF/HOTWIRE завершают activity синхронно | `take ... drv=1 engine=1 starting=1` (hotwire и golf); меню/ручник/гудок/трекинг без регрессий |
| 2026-11-26 | ddamp-v4.0a-311 | P3-5: мост `query_int` (host prompt → client), включён `USE_PLANTER` (query_seed uilist + int); washing machine/dishwasher используют сессионного персонажа и включены в safe-меню | `test int prompt sid=1 ok=1 value=77`; planter/washer — сборка, без рантайм-прогона (нужны детали машины) |
| 2026-11-26 | ddamp-v4.0a-312 | P3-5: faucet fill — клиентский выбор контейнера (`faucet_fill` client action) + intent `vehicle_faucet_fill`; тестовый сценарий `DDA_MP_TEST_FAUCET` (отдельный водяной бак, faucet part, пустая бутылка) | `vehicle menu row ... FAUCET_FILL enabled=1`; `vehicle faucet fill sid=1 part=80 filled=2`; клиент: `You fill the ... with water` |
| 2026-11-26 | ddamp-v4.0a-313 | Аудит §7: bridged-меню `^` передаёт полный `input_event` (type/sequence/modifiers), клиент восстанавливает его в `uilist_entry.hotkey` | faucet suite: `key=101 evkey=101 evtype=2` (и все строки совпали); `FAUCET_FILL` и fill без регрессий |
| 2026-11-26 | ddamp-v4.0a-314 | P3-5: LOCKPICK переведён на pick-only intent `vehicle_lockpick` (`locked_object_pickable`); host-side pry-ветка `iuse::crowbar`/`choose_adjacent_highlight` больше не вызывается из меню | сборка; faucet-регрессия (`filled=2`); отдельный locked-door сценарий пока не прогонялся |
| 2026-11-26 | ddamp-v4.0a-315 | P3-5: `e` на машине теперь открывает `interact_with`-меню (как в ванили); `EXAMINE_VEHICLE` → нативный `veh_interact` на клиенте; `USE_WORKBENCH` → нативное меню крафта; новый intent `vehicle_menu_here` | workbench suite: `test workbench part=24 mount=0,1`; `USE_WORKBENCH` row enabled; клиент: 4 пункта меню (3 активны) |
| 2026-11-26 | ddamp-v4.0a-316 | Диагностика меню: `client_action` в строках, логи `examine_vehicle -> native/closed/no vehicle`; подтверждён native-экран через `e` → меню → `EXAMINE_VEHICLE` | `shots/client.png` (150с) — полноэкранный `veh_interact` golf cart; в логе `examine_vehicle -> native` без `closed` |
| 2026-11-26 | ddamp-v4.0a-317 | Pickup uid подтверждён рантаймом: тестовые близнецы переведены с `rock` (count_by_charges, damage не работает) на `screwdriver`; клиент авто-выбирает повреждённую строку; host логирует id/damage/uid каждой строки списка | `pickup list row 0 id=screwdriver dmg=0 uid=8386`; `row 1 ... dmg=1 uid=8389`; client `pickup: auto uid row=1 ... dmg=1`; host `pickup take ... uid=8389 dmg=1` |
| 2026-11-26 | ddamp-v4.0a-318 | P3-5: «Use <tool>» на `VEH_TOOLS` — client action `use_tool:<itype>` + intent `vehicle_use_tool`; host создаёт pseudo-tool, заряжает от машины и вызывает ванильный `use_vehicle_tool` на сессионном аватаре. Плюс таргет меню по соседней клетке: `vehicle_menu_here` принимает dx,dy, offset хранится на сессию и используется select/faucet/lockpick; клиентский examine предпочитает соседнюю клетку с `VEH_TOOLS`/`WORKBENCH` | tool suite: `test station part=24 mount=0,1 tool=mp_test_tool`; row 2 `client=use_tool:mp_test_tool` key=84 enabled=1; client `You use the netplay test tool.`; host `vehicle tool sid=1 tool=mp_test_tool pos=63,69 ok=1`; workbench: `vehicle_menu_here 0,1`, меню 0-2 enabled; vehicle suite: install/siphon без регрессий |
| 2026-11-26 | ddamp-v4.0a-319 | P3-5: smart controller — client action `smart_engine` открывает нативный `smart_controller_ui` на клиенте; intent `vehicle_smart_engine` передаёт enabled/lo/hi, host пишет `smart_controller_cfg` и включает все `SMART_ENGINE_CONTROLLER` | smart suite: `test smart engine part=79 pos=64,63`; row 10 `action=CONTROL_SMART_ENGINE client=smart_engine enabled=1`; client `enabled=1 lo=10 hi=70`; host `vehicle smart engine ... parts=1` |
| 2026-11-26 | ddamp-v4.0a-320 | P3-5: turret reload — клиент выбирает магазин нативным `select_ammo` на зеркале, отправляет uid; host строит `reload_option` и запускает `reload_activity_actor` на сессионном аватаре. Меню теперь передаёт `target_dx/dy`, client actions используют точную клетку меню. Тестовая машина: `turret_mount` + `turret_m249` + `stanag10` в рюкзаке | turret suite: `test turret part=80`; row 9 `action=RELOAD_TURRET client=turret_reload`; `turret_reload: target 66,64 menu=1`; host `vehicle turret reload ... ok=1 activity=1`; после завершения `mag=1 ammo=10 activity=0` |
| 2026-11-26 | ddamp-v4.0a-321 | P3-5: turret aim — client action `turret_aim` открывает reticle; подтверждение шлёт `vehicle_turret_fire`; host проверяет ready/range/LOS и вызывает `turret_data::fire` на сессионном аватаре. Тестовая машина заряжает магазин в turret m249 | turret aim suite: row 15 `TURRET_SINGLE_FIRE client=turret_aim enabled=1`; client `turret_fire 3,0`; host `vehicle turret fire ... shots=4 ammo=6` |
| 2026-11-26 | ddamp-v4.0a-322 | P3-5: EOC activation — строка `Activate <part>` стала client action `activate_eoc:<part_index>`; host запускает `activatable_eoc` через `dialogue` с talker сессионного аватара. Тестовый EOC-модуль в `netplay_test` | eoc suite: `test eoc part=79`; row `client=activate_eoc:79`; client `action: activate_eoc 79`; host `vehicle eoc ... var=activated` |
| 2026-11-26 | ddamp-v4.0a-323 | P3-5 closeout: массовый и автоматический turret aim. `Aim turrets manually` стреляет всеми manual-турелями в выбранную клетку; `Aim automatic turrets` ставит target автоматическим (нужен `TURRET_CONTROLS`). Все строки верхнего меню теперь safe или client actions | all-manual: `mode=1 turrets=1 shots=4 ammo=6`; auto: `turret aim auto ... targeted=1 enabled=1 power_disabled=0` (тестовая машина с `controls_turret`) |
| 2026-11-26 | ddamp-v4.0a-324 | Runtime-тест washing machine/dishwasher: тестовый `mp_utility_cart` (2×2) с баком, батареей, машинами, грязной вещью/посудой и детергентом; host-интент `test_vehicle_utility` вызывает оба callback на сессионном аватаре | `test utility pos=...`; host `test utility sid=1 wm=11/1 dw=10/1`; клиент получил оба сообщения о заливке/детергенте |
| 2026-11-26 | ddamp-v4.0a-325 | P3-5/P3-6: examine машины снаружи. Клиент замечает соседние streamed vparts и шлёт `vehicle_menu_here {-128,-128}`; host выбирает соседнюю клетку (приоритет `VEH_TOOLS`/`WORKBENCH`), стримит её vehicle JSON и строит меню. Добавлен mirror-fallback для `veh_at` на границе submap; client actions используют точную клетку меню | suite: `test outside pos=...`; client `vehicle_menu_here scan adjacent`; menu `EXAMINE_VEHICLE`; `vehicle: mirror applied ... veh_at=0 p0=target`; `examine_vehicle -> native` |
| 2026-11-26 | ddamp-v4.0a-326 | P6-1/P6-2: протокол v4 и data manifest. HELLO несёт game/netplay версии; WELCOME — manifest активных модов с версиями и FNV-hash; клиент после загрузки модов шлёт `manifest_check`, host сверяет hash и кикает при несовпадении. Старый клиент получает DENY с версиями | audit suite: `manifest check sid=1 ok=1 client=... host=...`; client `Data manifest OK.`; pickup без регрессий |
| 2026-11-26 | ddamp-v4.0a-327 | P6-2: preflight-валидация host-модов до загрузки. Клиент проверяет наличие каждого мода и версии из WELCOME; при mismatch пишет понятную ошибку в join error и отключается; после загрузки локальный hash сравнивается с host hash | missing-mod suite: `tiles: Missing mod data: missing_mod_netplay_test. Install the same mods as the host.`; host sessions=0 |
| 2026-11-27 | ddamp-v4.0a-328 | P6-2: tileset в WELCOME. Host отправляет id текущего tileset (`TILES`), клиент сохраняет и логирует host/local после загрузки данных | audit suite: `tiles: manifest ... netplay=4.0a-328`; `tiles: tileset host=UltimateCataclysm local=UltimateCataclysm`; pickup без регрессий |
| 2026-11-27 | ddamp-v4.0a-329 | Prompt bridge: исправлен возврат `uilist` — `query_setup()` вызывает `clear()` и сбрасывал `ret` в `UILIST_WAIT_INPUT` уже после ответа клиента; теперь retval/выбор применяются после `query_setup()`. Добавлен regression-тест `uilist → query_int` | `test prompt chain sid=1 choice=1 ok=1 value=77`; client `auto uilist idx=1 ret=1` и `auto int 77`; `manifest check sid=1 ok=1 client=86cb7a28441e55f6 host=86cb7a28441e55f6` |
| 2026-11-27 | ddamp-v4.0a-330 | P3-13: planter runtime. Клиент отвечает на seed-UI и `query_int`, host кладёт семена в cargo seed drill. Прямой тестовый install теперь вызывает `add_vehicle_to_cache`, иначе `veh_at` не видел новую клетку и семена падали на землю | `test utility sid=1 wm=12/1 dw=11/1 planter=10 seeds=1 ground=0`; spawn `seed=10 cargo=1`; client `auto uilist idx=1 ret=1`, `auto int 77` |
| 2026-11-27 | ddamp-v4.0a-331 | P3-6: нативный examine. Клиент показывает direction prompt, подсвечивает клетки через `can_examine_at` и отправляет выбранное направление как `examine_at`; host повторяет `game::examine` для vehicle-меню, part_con, trap, terrain/furniture и pickup-listing. Движение в машине осматривает текущую клетку без prompt. Добавлен headless-хук выбора клетки для pickup-tile теста | examine adjacent: `examine_at auto -1,1` → host `examine_at ... vehicle=1` → `examine_vehicle -> native`; workbench: `examine_at auto 0,1` → `USE_WORKBENCH` и строки верстака; prompt-путь: `examine_at testdir -1,1`; audit: `pickup take ... uid=33883 dmg=1` |
| 2026-11-27 | ddamp-v4.0a-332 | P3-14: direction bridge. `choose_direction` при активном host prompt owner отправляет клиенту новый `prompt_type::direction`; клиент отвечает локальным `choose_direction` (стрелки, `5`, уровни, мышь). Это чинит вложенные host-действия, которым нужно направление (tiedown/harness/размещение мебели) | `test direction prompt sid=1 ok=1 dx=0 dy=-1 dz=0`; client `prompt: auto dir 0,-1`; `manifest check ... client=83911c1bd21e1a7e host=83911c1bd21e1a7e` |
| 2026-11-27 | ddamp-v4.0a-333 | P3-13: menu rows with host callbacks can opt into client execution via `client_action`; host executes such rows by index when the client selects them. Tiedown/harness/capture/bike-rack rows now go through this path, `choose_adjacent_highlight` centers on the scoped session character, and monster-capture invokes the item on that character | tiedown suite: `test tiedown cargo=12 mount=0,-1 furn=1`; menu `USE_TIEDOWN_FURNITURE_VEH client=tiedown`; `test tiedown verify part=12 stored=1` |
| 2026-11-27 | ddamp-v4.0a-334 | P3-13: harness и capture. `USE_ANIMAL_CTRL` привязывает friendly-лошадь к yoke; `USE_CAPTURE_MONSTER_VEH` через `livestock_stall` выбирает существо direction-мостом и кладёт его в base предмета. Оба действия идут через `client_action`-строки vehicle-меню | harness: `test harness yoke=11 mount=0,-1 horse=1`; menu `USE_ANIMAL_CTRL client=harness`; `test harness verify part=11 on_part=1 harnessed=1`. capture: `test capture stall=12 mount=0,-1 animal=1`; menu `USE_CAPTURE_MONSTER_VEH client=monster_capture`; `test capture verify part=12 contained=1 animal=1` |
| 2026-11-28 | ddamp-v4.0a-335 | P3-13: bike rack. Три rack-детали в линии и штатный `bicycle` рядом; выбор auto-hotkey строки `bikerack` запускает `ACT_BIKERACK_RACKING`, завершение merge выставляет carrying flag. Это закрывает последний пункт P3-13, кроме tool attach | `test bikerack rack=12 bike=1`; menu `client=bikerack`; `test bikerack verify rack=12 started=1 racked=1 carrying=3 parts=19->32` |
| 2026-11-28 | ddamp-v4.0a-336 | P3-6: меню существ в examine. `examine_at` для питомца открывает нативный `pet_menu` (mech/paybot/friendly — тот же путь), клиент выбирает строку через новый `DDA_MP_TEST_PROMPT_UILIST_RET`. Проверен mount: аватар садится на лошадь | `test pet horse=1 pos=... av=...`; client `prompt: auto uilist ret=21 idx=8`; host `test pet verify mounted=1` |
| 2026-11-28 | ddamp-v4.0a-337 | P3-7: suggested actions в общем action menu (Enter). Меню считает веса по клиентскому зеркалу (hostiles, run/crouch/prone, vehicle, nearby open/close/examine, butcher, haul) и ставит действия с весом ≥200 в начало, как vanilla | `test suggest n=2 ids=90,35` после спавна тележки; manifest hash совпадает |
| 2026-11-28 | ddamp-v4.0a-338 | P3-8: полностью нативный `inventory_item_menu`. Клиент открывает настоящий `game::inventory_item_menu` на mirror-предмете; host-действия (`a/R/E/W/w/c/T/d/U/r/p/m/D/f/g/t`) уходят по `mp_uid`, контейнер/рецепт/auto-pickup остаются локальными, pocket settings синхронизируются. Старый `mp_client_item_menu` удалён | item-menu suite: `action: native uid key=f`; host `test item menu verify uid=5212800.1 ok=1` |
| 2026-11-28 | ddamp-v4.0a-339 | P3-9: NPC examine menu и dialogue bridge. `examine_at` для NPC показывает нативное меню (swap/push/attack работают, не портированные строки disabled). Talk запускает host dialogue; текущая реплика + 8 ответов уходят клиенту через bridged uilist, выбор применяется на хосте | npc suite: `test npc verify swapped=1`; dialogue suite: `dialogue prompt n=1 responses=8`, client два `prompt: auto uilist ret=0` |
| 2026-11-28 | ddamp-v4.0a-340 | P3-6: консоли. `examine_at` запускает настоящий `computer_session` для session-аватара; root menu и `query_any`/`query_ynq` идут через prompt bridge, hack/действия выполняются на хосте. Текст терминала пока не стримится | computer suite: `test computer comp=1 pos=... options=1`; host `computer select=0 action=25`; client три `prompt: auto uilist ret=0` |
| 2026-11-28 | ddamp-v4.0a-341 | P3-9: native trade UI. Host стримит NPC-снимок с `mp_uid` на предметах, клиент запускает настоящий `trade_ui` на mirror; выбранные uid/count уходят как `trade_commit`, host пересчитывает цены и применяет обмен через `npc_trading::apply_trade`. Trade из NPC-меню и из dialogue effects идёт этим путём | trade suite: `test trade verify ... ok=1 av=0 npc=1`; UI suite: `native trade: npc=... dx=1 dy=1`, `native trade: traded=0` (cancel) |
| 2026-11-28 | ddamp-v4.0a-342 | P3-9: native mission UI. Host сериализует миссии сессии; клиент десериализует их, раскладывает по active/completed/failed на mirror-аватаре и открывает настоящий `game::list_missions()`/`mission_ui`; после закрытия векторы очищаются. `ACTION_MISSIONS` теперь идёт этим путём, журнал остался diag-fallback | mission suite: `missions: native open n=1`; `missions: native closed`; `test: mission ui done` |
| 2026-11-28 | ddamp-v4.0a-343 | P8-1/P1: аудит персонажа. `learned_recipes` перенесён в `Character::store/load` для не-аватаров, чтобы хостовый session-NPC сохранял рецепты и отдавал их клиенту. Идентификация книг стала per-session: у netplay-аватара есть `player_identification` и `items_identified`, `npc_read` сначала опознаёт незнакомую книгу, статус несёт набор клиенту; обычные NPC остаются always-identified. Регрессионный suite `char_parity` сравнивает HP конечности, боль, мораль, фокус, fabrication/exercise, число рецептов и флаг книги до/после опознания | host/client: `arm_l=28/84 hp=952 pain=12 focus=77 fab=3/4567 recipes=1193 wp=1 book=0->1`; мораль host=15, client=0 — stale cache `player_morale::level_is_valid` (не исправлено) |
| 2026-11-28 | ddamp-v4.0a-344 | P8-1/P1: исправлен stale-cache морали. `player_morale::load()` очищает `points` и сбрасывает `level_is_valid`, поэтому повторный `deserialize` клиентского зеркала пересчитывает уровень, а не отдаёт закэшированный 0 | `char_parity`: host/client `arm_l=28/84 hp=952 pain=12 morale=15 focus=77 fab=3/4567 recipes=1193 wp=1 book=0->1` |
| 2026-11-29 | ddamp-v4.0a-345 | P1/P8-1: рекомендуемые исправления 10 пунктов. Trade получает явный `Character &player` и `delta_bank`; session-аватары обрабатываются в `host_round_done` через `Character::process_turn()`; профессия/hobbies/scenario и translocators перенесены в Character-состояние; `avatar::invalidate_mirror_caches()` чистит morale/mon_visible/recipes; консольные миссии/e-storage идут через `get_player_character()`/`missions_for`; dialogue mission effects — через acting player; `trap::examine` принимает `Character&`, translocator использует `you`; чтение session-аватара идёт через `player_read`/`player_readma(Character&)`; добавлена миграция идентификации; autoattack больше не запускает host safe mode | `char_parity` PASS: host/client `arm_l=28/84 hp=952 pain=12 morale=15 focus=77 fab=3/4567 recipes=1193 wp=1 book=0->1`; чистая сборка K482 |
| 2026-11-29 | ddamp-v4.0a-346 | P8-1/P1: закрытие leaks из аудита. `mp_player_character_scope` добавлен в `host_round_done`, `ACTION_EXAMINE` и inventory pump; consume activity использует `Character& guy`; unload/recoil и keg/mill работают на `*this`/`you`; ledge jump/glide, slip_down/climb_down, knockback и ridden-ловушки больше не двигают host; pet-меню/intercom/console emergency/legacy dialogue/conditions используют acting player | `char_parity` PASS на K485; окна тестовых процессов перемещаются на левый монитор (−1920/−976, y=143) |
| 2026-11-29 | ddamp-v4.0a-347 | P1/P8-1: inventory selectors. Добавлены overloads `game::inv_map_splice(Character&,...)` и `game_menus::inv::pickup(Character&,...)`; nanofab, tree maple, CBM/water/toolmod/heating/gun-repair/inscribe, deploy furniture, reveal map и workbench используют acting character. `DefaultRemovePartHandler` и arcade-callback больше не берут host-аватар | сборка K489; trade suite PASS (`test npc target=1 ... ok=1 av=0 npc=1`); окна на левом мониторе |
| 2026-11-29 | ddamp-v4.0a-348 | P1: tick/item paths. Fish trap, geiger, grenade/incendiary и multicooker tick используют `Character *p`; remote vehicle controller сохраняет `p->view_offset`, а не host view | сборка K490; `char_parity` PASS |
| 2026-11-29 | ddamp-v4.0a-349 | P8-1: buy-path regression. `trade_test` с `DDA_MP_TEST_NATIVE_TRADE_AUTO=buy` покупает первый tagged-item трейдера; host проверяет, что предмет попал на session-аватар и отсутствует у NPC/host | сборка K491; buy-suite: `test trade buy verify ... ok=1 av=1 npc=0 host=0` |
| 2026-11-29 | ddamp-v4.0a-350 | P1: host-side `g->peek()` для peephole/curtain/ledge больше не запускается для session-аватара; клиент получает сообщение использовать look-режим | сборка K492 |
| 2026-11-29 | ddamp-v4.0a-351 | P1: последний read-only avatar leak — `learn_spell_actor::info` uses `get_player_character()` instead of `get_avatar()` | сборка K493 |
| 2026-11-29 | ddamp-v4.0a-352 | P3-10: autopilot controls. `CONTROL_AUTOPILOT` теперь client_action; клиент открывает свой uilist (follow/stop/pre-collision), host-intent `vehicle_autopilot` меняет `autopilot_on`/`is_following`/`precollision_on` и engine state для session-аватара. Host-side `veh_menu` больше не блокирует хост | сборка K495 |
| 2026-11-29 | ddamp-v4.0a-353 | P3-10: runtime autopilot test. Клиентский test-action `autopilot` спавнит машину, включает follow, переключает pre-collision и останавливает автопилот; host-intent находит машину по vehicle-menu target/позиции аватара | сборка K496; runtime PASS: `mode=0 on=1 follow=1`, `mode=2 cas=1->0`, `mode=1 on=0 follow=0` |
| 2026-11-29 | ddamp-v4.0a-354 | P3-10: native zone manager. Host отправляет обычные зоны игрока JSON-ом с generation hash; клиент наполняет локальный `zone_manager` и запускает штатный `zone_manager_ui` (создание/редактирование/удаление/вкл-выкл), затем коммитит набор обратно; host проверяет hash и применяет через `zone_manager::replace_regular_zones`, vehicle/personal зоны остаются host-authoritative. Autopilot «Patrol» (intent mode 3) создаёт `VEHICLE_PATROL` зону у машины, если рядом нет, и включает patrol | сборка K498; zones PASS (`zones commit applied=1`, клиентский mirror `target=1`, host `found=1`); patrol runtime PASS (`mode=3 on=1 patrol=1`) |
| 2026-11-30 | ddamp-v4.0a-356 | P8-1: pet fixture использует явный `examine_at 1,1` (авто-выбор цели уходил на тестовую машину); восстановлены env матрицы (`UTILITY/SPAWN_CAR/PROMPT_UILIST_RET/VEHICLE_MENU/TURRET/CONTAINER_AUTO`) | сборка K500; аудит host+1 выявил критические edge-case'ы, фиксы идут в 357+ |
| 2026-11-30 | ddamp-v4.0a-357 | P1/P8-1: критический аудит host+1. `mp_uid`: persisted `item::uid()` + repair дублей после `split()`/restart, engine uid принимается при lookup. Prompt bridge: 16-bit текст/опции до 4 KiB с UTF-8-safe обрезкой, timeout/disconnect = cancel без host-fallback, abort при исчезновении owner-сессии, pump в `ui_manager::redraw` для нативных модалей, string-input через bridge. `cleanup_at_end` → `host_stop()` с BYE и очисткой per-sid (аватары/миссии/очереди). Split-region save: fold вокруг `MAPBUFFER.save()` + rebuild; живые монстры переносятся в host-store при merge. Session-аватар: `your_followers` + `is_ally` как player, body/morale tick, миссии process против аватара и ключ по avatar id (rebuild на reconnect, очистка на respawn). Прочее: overmap travel через host-intent (driving отклонён), `active_mission` reset, vehicle-part re-resolve по id+mount, registry marker validation, barter без raw `item*`; trade UI временно inventory-only (ground/vehicle/shop — 358) | сборка K515; uid split PASS (`total=4 unique=4 inherited=1 ok=1`); mission rebind PASS (`rebuilt=1 probe=1 kept=1 attributed=1 ok=1`); body tick PASS (`before=552.00 after=551.72 ok=1`); prompt timeout PASS (`ok=0 value=42 ms=5004 pass=1`, client `prompt: dropped`); split save PASS (`scheduled region=10` → `test save maps ok=1`, fold/rebuild завершены; синтетический teleport-фикстур может уводить аватара в опасную зону и вызывать respawn, сам save не падает); регрессии K515 PASS: char_parity, trade sell/buy, npc, dialogue, item_menu |
| 2026-11-30 | ddamp-v4.0a-358 | P3-9/P8-1: полный trade для ground/vehicle/shop-zone. Host собирает remote-строки (`mp_collect_trade_remote`) с `mp_uid` для предметов у аватара, owned-vehicle cargo (`your_followers`), nearby-предметов и лут-зоны скупщика + vehicle cargo в этих точках; цена role-aware (`trading_price_player_buys/sells`). Клиентский native `trade_ui` больше не ограничен инвентарём: host JSON несёт `remote[]` с полным item JSON, клиент кладёт копии на scratch-тайлы, `add_remote_map_items` добавляет строки в панели, `mp_trade_price` фиксирует цену; commit резолвит uid обратно в character/map/vehicle/shop-zone и применяет через существующий `apply_trade`. Локальная карта клиента по-прежнему не используется для строк | сборка K532; remote shop-zone buy PASS (`uid=69872 avatar=1 rt=0 ok=1`); ground sell PASS (`uid=25214 avatar=0 rt=1 ok=1`); vehicle cargo sell PASS (`uid=45273 avatar=0 rt=1 ok=1`); native UI с remote-строкой PASS (`remote rows added=1`, cancel); inventory trade sell/buy PASS (`8321/4073`) |
| 2026-11-30 | ddamp-v4.0a-359 | P1/P8-2: player-path / split tick / autopilot / medium fixes. Session movement: small passages, mount will-move + animal ride exertion, swimming (deep water, water items, stamina/oxygen, boarding), `on_move_effects(Character&)` для bionic/stamina/martial arts, stairs/ramps с traps/fields. Split regions: per-submap tick filter; host владеет перекрытием для fields/items/falling/vehicles, регион тикает только свои внешние субмапы. Autopilot follow хранит per-vehicle target (аватар клиента). NPC AI больше не толкает session-аватар. Монстры на своём ходу выбирают ближайшего игрока (host или session-аватар) для `get_player_character()`. Pickup: vehicle cargo + частичные стеки через `uid:count`. Осталось: stale spatial/vehicle intents, driving overmap travel | сборка K537; тесты не запускались по просьбе |
| 2026-11-30 | ddamp-v4.0a-360 | P1/P8-2: stale spatial intents + driving overmap travel. Intent wire carries the mirror-avatar absolute anchor; пространственные handlers отклоняют интент, если живой session-аватар уже не на этой клетке (`The world changed. Try that again.`). Driving travel: host проверяет машину/водителя, строит vehicle-specific overmap path (air/water/land params) и выдаёт `autodrive_activity_actor`; autodrive/travel больше не вызывают host `force_quit` для session-аватара | сборка K538; тесты не запускались по просьбе |
| 2026-11-30 | ddamp-v4.0a-361 | P8-2: host view после bind клиента. Хост не перестраивал свой map/light/seen cache после появления session-аватара, пока сам не делал ход; `u.sees` для NPC использовал старый кэш, поэтому тело клиента могло не рисоваться на экране хоста. При bind/resume теперь перестраиваются host map/visibility cache + redraw; session-аватары рисуются при чистом host LOS даже если light cache отстал. | сборка K539; regression K538 PASS: char_parity, trade sell/buy, remote buy/sell/vehicle, npc, dialogue, item_menu, uid, mission_rebind, prompt_timeout, body; refresh log `active=1 seen=1 dist=1` |
| 2026-12-01 | ddamp-v4.0a-362 | P1/P8-2: audit fixes + targeted pair tests. Host view invalidated after remote keys/actions/intents (host sees client-spawned vehicles without taking a turn). New avatars clamp `last_updated` and session `on_load` skips offline needs; oxygen starts full. Cargo-only tiles reachable from normal pickup; partial pickup checks the selected quantity. Underwater clears on surfacing and swim drenches; run mode resets for NPC avatars. Follow/autopilot cleaned on disconnect/death/vehicle detach. LOS fallback honours invisibility/underwater. Stale intents mark the session acted; spatial anchor list completed. `autodrive` finish null-check. | build K552; pair tests PASS: swim, stairs, ramp, mount_swim, mount_stairs, stale_anchor, autopilot_follow, cargo partial (30 rocks, take 2 / left 28), travel ACT_AUTODRIVE, split filter tick_overlap=0, char_parity; host car visible without host step |
| 2026-12-01 | ddamp-v4.0a-363 | P1/P8-2: overlapping split regions + full walk_move path. Every loaded submap is assigned to the host or exactly one region (nearest center, lowest id on ties) before ticks, so two regions can overlap without fields/items/vehicles ticking twice. Session direction keys now go through `avatar_action::move()` and the Character overload of `game::walk_move()`/`place_player()`: full movement cost, doors, vehicles, traps, fields, drenching, dangerous-tile prompts, mount/water checks. Fixed recursive `npc::attitude_to()` between two session avatars (host stack overflow on second client). Two-client smoke: region 1 owned=6, region 2 owned=71, both `tick_overlap=0`. | build K562; body movement `srv walk` steps PASS; stairs/mount_swim/char_parity PASS; two clients create two regions with overlap ownership PASS |
| 2026-12-01 | ddamp-v4.0a-364 | P1/P8-2: remote vehicle dragging + NPC phasing. `grabbed_veh_move`/stairs now take a Character, so session avatars can push/pull vehicles with the same strength/angle/wheels rules; `phasing_move`/`phasing_move_enchant` now take a Character, so NPC avatars can use Probability Travel and PHASE_DISTANCE through walls. Test hooks: `DDA_MP_TEST_VEHICLE_DRAG`, `DDA_MP_TEST_PLAYER_PATH=phase`, `DDA_MP_TEST_PROMPT_YN`. | build K573; vehicle drag: bicycle moved 1876,798 -> 1875,798, avatar/move log ok; phase: avatar moved 60,67 -> 62,67 through wall with active bionic; char_parity PASS |
| 2026-12-02 | ddamp-v4.0a-365 | P4: fully native client sidebar. `mp_draw_native_sidebar()` now delegates to `game::draw_panels( true )`, so widget panels, the message log and the pixel minimap are all drawn by the engine. The log uses the client's `Messages` history (fed by `mp_log_add()` from EVENT_TEXT and local events); the minimap uses the packet-backed branch already present in `pixel_minimap::build_batches`. The ImGui sidebar sheet/log/minimap remains only for `DDA_MP_NATIVE_SIDEBAR=0` and the pre-mirror fallback. Added `DDA_MP_TEST_SCREENSHOT`. | build K578; native screenshot shows widgets + native log (`Data manifest OK.`, grab message) + 121x121 streamed minimap; fallback screenshot with `DDA_MP_NATIVE_SIDEBAR=0` keeps log/minimap; no client errors |
| 2026-12-02 | ddamp-v4.0a-366 | P2-2: full field list in the map mirror. The snapshot now carries every field on a visible cell (MPFL section: type + intensity) in addition to the legacy displayed field; the client applies all of them, so `field_at()`/`field_count()` and the native renderer match the host for fire+smoke, blood+smoke, etc. Added test action `multi_field` + host intent `test_multi_field`. | build K580; host `test multi field host ... fields=2 blood=1 smoke=2`; client `test multi field client fields=2 blood=1 smoke=2 ok=1`; no client errors |
| 2026-12-02 | ddamp-v4.0a-367 | P2-12: transient-layer invalidation on interest-frame movement. The client remembers the last streamed frame; when a cell leaves it, ground items, fields, traps and graffiti are cleared. Terrain/furniture stay in the mirror/map memory, matching SP (map memory never stores items/fields). Traps are also cleared for in-frame cells that stop reporting one. Added test action `frame_invalidate` + host intent `test_frame_invalidate`. | build K581; host `test frame invalidate setup ... items=1 fields=1`; client `before items=1 fields=1`, frame shifted to `view=30,0`, `after items=0 fields=0 ok=1`; avatar stayed at `3309,2720`; no client errors |
| 2026-12-02 | ddamp-v4.0a-368 | P2-3: compact ground-item state in the mirror. `item_desc` now carries `charges`, `rot` (turns) and `active` in the MPIT section; the client applies them when rebuilding ground items (and corpse rot). Contents/ammo/uid/ownership are still not streamed per frame — full container trees would be too large. Added test action `item_state` + host intent `test_item_state`. | build K583; host `test item state host ... type=mp_test_tool charges=42 rot=3600 active=1`; client `test item state client count=1 found=1 charges=42 rot=3600 active=1 ok=1`; char_parity PASS |
| 2026-12-02 | ddamp-v4.0a-369 | P2-3: uid/owner/ammo metadata + on-demand item JSON. The compact MPIT descriptor now carries `item::uid()`, faction owner, `ammo_current` and `ammo_remaining`. New `ITEM_JSON` frame (host→client) and `item_json` intent (client→host) fetch a ground item's full serialized tree when needed; the client caches it by uid, replaces the mirror item, reuses it across snapshots, and prunes it when the item leaves the interest frame. Added test action `item_contents` + host intents `test_item_contents`/`item_json`. | build K586; host `uid=6118 owner=your_followers ammo=556 remaining=7 contents=2`, `item json found=1 bytes=646`; client `compact uid=6118 ammo=556 remaining=7`, then `full ... owner=your_followers ammo=556 remaining=7 contents=2 ok=1`; item_state/char_parity regression PASS |
| 2026-12-02 | ddamp-v4.0a-370 | P2-3/P4-4: on-demand item JSON from the native look panel. `mp_draw_cursor_info()` now asks `item_json` for every ground item on the look cursor tile whose full tree is not cached (5-second debounce per uid); the existing ITEM_JSON cache/replace path applies the response, so the look panel shows contents/ammo instead of the compact descriptor. Added test action `look_item_contents`. | build K587; host `test item contents ... uid=... ammo=556 remaining=7 contents=2`, `item json found=1`; client `item json request`, `item json: uid=...`, `test look item contents ... ammo=556 remaining=7 contents=2 ok=1` |
| 2026-12-02 | ddamp-v4.0a-371 | P2-5: creature mirror parity verified. Host streams every visible monster/NPC as full JSON; the client rebuilds real `monster`/`npc` objects in the tracker, and `mon_info_update()`/`mp_native_fill_mon_visible()` feed the compass/sidebar list. Test action `creature_state` + host intent `test_creature_state` spawn a zombie (HP 37, stunned, hostile) and an NPC (arm_l HP 7, stunned, `NPCATT_NULL`, wielded screwdriver, worn backpack). | build K592; host `mon=1 hp=37 stunned=1 attitude=0 npc=1 id=6 arm_l=7 stunned=1 wield=screwdriver bp=1 attitude=0`; client `mon=1 hp=37 stunned=1 attitude=0 npc=1 arm_l=7 stunned=1 wield=screwdriver worn=1 attitude=0 list_mon=1 list_npc=2 ok=1` |
| 2026-12-02 | ddamp-v4.0a-372 | P2-9/P7-3: mirror checksum + desync detection. The snapshot carries a 64-bit FNV hash of the visible frame (terrain/furniture/trap/fields/ground items); the client recomputes it after applying and logs `mirror hash host=... client=... ok=...`. On mismatch it requests a full resync snapshot (5 s debounce). Added test action `mirror_hash`. | build K595; `test multi field` frame; client `mirror hash host=8b8a8d4f2653f3e2 client=8b8a8d4f2653f3e2 ok=1`, `test mirror hash ... ok=1`; no errors |
| 2026-12-02 | ddamp-v4.0a-373 | P2-9/P7-3: creature/vehicle checksum + per-session revision. `creature_frame` now carries canonical mirror-hash facts (type/HP/attitude/facing) and the host/client hash covers creatures and vehicle parts; `snapshot::revision` is stamped per session, and the client detects jumps/out-of-order frames. Added test actions `mirror_hash` (now spawns field+creature+vehicle) and `revision`. | build K600; `mirror hash host=2fc47d58fef62613 client=2fc47d58fef62613 ok=1`; `test revision first=2 last=4 gaps=0 ok=1`; no errors |
| 2026-12-02 | ddamp-v4.0a-374 | P2-4: on-demand full vehicle objects. New `VEHICLE_JSON` frame + `vehicle_json` intent; host serializes the vehicle at a requested avatar-relative tile; client attaches an extra real `vehicle` to its mirror submap, keeps multiple extra vehicles, and requests the full JSON from the look panel when the cursor is on a streamed vpart. Test action `vehicle_mirror` spawns/refuels a car and verifies `veh_at` with 91 parts. | build K602; host `vehicle json ... found=1 veh=2106,2369 bytes=41375`; client `test vehicle mirror pos=66,65 parts=91 ok=1`; no errors |
| 2026-12-02 | ddamp-v4.0a-375 | P2-4/P2-9: full vehicle-object checksum + real extra-vehicle test. The VEHICLE_JSON frame now carries a hash of the whole vehicle object (parts, mounts, damage, ammo, attached tools); the client compares it after deserializing. `test_vehicle_extra` spawns a bicycle 2 tiles away (not under the avatar) so the mirror must create an extra object, and the test asserts `already=0` + hash match. | build K610; client `vehicle json: parts=11 ... hash=71481c03fd5fe13b/71481c03fd5fe13b ok=1`; `test vehicle mirror pos=71,60 parts=11 already=0 hash=... ok=1` |
| 2026-12-02 | ddamp-v4.0a-376 | P3-13: tool attach through the client. The vehicle menu row is a `client_action`; the client picks a tool and sends `vehicle_tool_attach` with its `mp_uid`, the host searches the whole carried tree (not just top-level `inv_dump()`), validates the toolkit and allowed types, removes the item and attaches it. The test fixture puts the tool into the avatar's backpack, then checks the host tool count. | build K616; host `test tool attach fixture items=1->2 found=1 uid=8042`; `vehicle tool attach sid=1 part=24 uid=8042 tools=1 ok=1`; client `tool attach: candidate type=mp_test_tool uid=8042` → `action: tool attach part=24 uid=8042`; no errors |
| 2026-12-02 | ddamp-v4.0a-377 | P2-4: extra vehicle lifecycle. The client tracks when each extra vehicle object was last seen in the vpart cache (`mp_extra_vehicle_seen`, `mp_extra_vehicle_gen`) and prunes objects whose parts are absent for more than `MP_EXTRA_VEHICLE_TTL=3` snapshots; extras overlapping the primary vehicle under the avatar are dropped immediately, and a repeated `VEHICLE_JSON` for an already attached extra replaces it with the fresh object instead of ignoring it. Added host intent `test_vehicle_extra_destroy` and client test action `vehicle_extra_ttl`. | build K617; host `test vehicle extra ... parts=11`; `test vehicle extra destroy ... ok=1 parts=11`; client `vehicle json ... hash=... ok=1`; `test vehicle extra ttl pre ... ok=1`; `test vehicle extra ttl pos=65,67 was=11 present=0 extras=0 ok=1`; `vehicle_mirror` regression PASS (parts=11, already=0, hash match); `mirror_hash` regression PASS (`host=a6186ad13f993feb client=a6186ad13f993feb ok=1`) |
| 2026-12-02 | ddamp-v4.0a-377 | Release: published the Windows x64 archive on user request — `Cataclysm-DDA-NetPlay-v4.0a-377-win64.zip` (197,922,034 bytes, 9758 entries, 44 languages, no `config`/`save`/`cache`), GitHub asset digest matches the local SHA256. | zip `d8dfab87febab8c5c9950f8c7bfe4cfac138f6071f9cc8556e75b1b323f5c061`; `7z t` OK; release https://github.com/WerewolfieMod/CDDA_NetPlay/releases/tag/ddamp-v4.0a-377 |
| 2026-12-03 | ddamp-v4.0a-378 | P7-1/P2-5: three release bugs. (1) A direction key after the order finished (WAIT/step) moved, opened or steered the avatar again because `avatar_action::move` does not require positive moves; new `av_order_finished()` refuses walk, bump-open and steering while the pool is empty (AFK/long wait exempt), acceleration/braking stay allowed. (2) Monsters had no stable sprite variant seed: `get_variant_seed` used the heap address, so a mirrored monster rebuilt from network JSON flipped its sprite every snapshot; the host assigns `monster::mp_sprite_seed` once and ships it in `creature_frame.seed`, the client uses it in `get_variant_seed`. (3) Engine lines from client actions stayed in the host log in a shared bubble; walk, open/close door and pickup now forward new messages to the acting session (`mp_msg_forward_guard` for pickup's early exits). Wire format changed, so `NETPLAY_VERSION` is `4.0a-378`. | build K623; `test turn gate ... stayed=1 ok=1`; `test creature host ... seed=2` / `test creature client ... seed=2 ... ok=1`; walk `clientlog: WALKCLIENTMSG`; smash `clientlog: GLOBALCLIENTMSG`, `HOSTMARK` absent; `vehicle_mirror ... parts=11 hash=71481c03fd5fe13b/71481c03fd5fe13b ok=1`; `mirror_hash ... ok=1` |
| 2026-12-03 | ddamp-v4.0a-378 | Release: published the Windows x64 archive on user request — `Cataclysm-DDA-NetPlay-v4.0a-378-win64.zip` (197,923,896 bytes, 8682 files, 1076 folders, 44 languages, no `config`/`save`/`cache`), GitHub asset digest matches the local SHA256. | zip `62c4da8e57f04da1c27efc6a93760f8ff6e9814c95d5bae7b446d8de85a0b681`; `7z t` OK; release https://github.com/WerewolfieMod/CDDA_NetPlay/releases/tag/ddamp-v4.0a-378 |
| 2026-12-06 | ddamp-v4.0a-383 | Release: published the Windows x64 archive on user request — `Cataclysm-DDA-NetPlay-v4.0a-383-win64.zip` (199,343,723 bytes, 8683 files, 1076 folders, 44 languages, no `config`/`save`/`cache`), `7z t` OK, GitHub asset digest matches the local SHA256. | `sha256:a5a2906c05e5a232dda1ed22cd49832efa3ff636f92f39d0b4bc90eba9fbc529`; https://github.com/WerewolfieMod/CDDA_NetPlay/releases/tag/ddamp-v4.0a-383 |
| 2026-12-06 | ddamp-v4.0a-383 | P4: first join no longer requires a local copy of the host's world. The fat client loads the host's mods into a virtual `WORLD` and makes it the active world, but `avatar_create_flow()` still required that world to be present in `world_generator->get_all_worlds()`, so a fresh client that had never saved the host world got "The host world '...' is not available on this machine" instead of the character creator. The gate now checks `DynamicDataLoader::is_data_finalized()` and `world_generator->active_world != nullptr`; resuming an existing avatar was already independent of it. Added a `join: native avatar creation in world '...'` diagnostic. | build K633; fresh client (no `save`, `DDA_MP_TEST_AVATAR_AUTO=0`): `tiles: fat client loading world 'Netplay Test'` → `tiles: virtual world from host mods (2)` → `tiles: fat client world data ok` → `join: fat client data done` → `join: native avatar creation in world 'Netplay Test'`; before the fix the log stopped at `join: fat client data done`. Auto-avatar regression `char_parity`: host/client values match, client `test: char parity done`, `mirror hash ... ok=1`, manifest `netplay=4.0a-383/...` |
| 2026-12-05 | ddamp-v4.0a-382 | Release: published the Windows x64 archive on user request — `Cataclysm-DDA-NetPlay-v4.0a-382-win64.zip` (197,930,370 bytes, 8683 files, 1076 folders, 44 languages, no `config`/`save`/`cache`), `7z t` OK, GitHub asset digest matches the local SHA256. | `sha256:7f5ed071c6b317846860a6f8ad5b20ecda16551390457bf7bdc51ab34a1f9049`; https://github.com/WerewolfieMod/CDDA_NetPlay/releases/tag/ddamp-v4.0a-382 |
| 2026-12-05 | ddamp-v4.0a-382 | P3-7/P4: "Join by IP" digit input. The `STRING_INPUT` bindings map both the arrow keys and the character keys `8`/`2` to `UP`/`DOWN`, so those digits moved the field selection instead of being typed into the host address/nickname. The join dialog now checks the raw input text first: while a text field is selected, a key that produced printable text is appended to the field, and only keys without text (real arrows/gamepad) navigate. Added a shared `append_field_text` lambda so `ANY_INPUT` and the digit path use the same UTF-8/filter/length logic. | build K632; manual check of the join dialog: `192.168.2.8` types correctly, arrows still switch fields; pair regression `vehicle_info_native` + `DDA_MP_TEST_GOLF=1`: `vehicle ui: native (test dismissed)`, `test: client action vehicle_info_native`, `mirror hash ... ok=1`, manifest `netplay=4.0a-382/...` |
| 2026-12-05 | ddamp-v4.0a-381 | P3-16: removed the first duplicated per-action vehicle menus. Deleted the dead `mp_run_view_recipe` (no callers since the native item menu). `MP_ACTION_VEHICLE_INFO`/`MP_ACTION_VEHICLE_PARTS` and the `parts` row of the host-streamed `^` menu now call `mp_open_native_vehicle_ui()`, which opens the stock `veh_interact` on the streamed mirror (`map::veh_at`, mirror fallback, `mp_action_target`), instead of requesting `vehicle_info`/`vehicle_parts` uilists from the host. Those host intents and their client renderers remain only as a fallback when no vehicle is locally known and for the headless tests (`DDA_MP_TEST_CLIENT_ACTION=vehicle_info/vehicle_parts`, `test_vehicle_parts`). New test actions `vehicle_info_native`/`vehicle_parts_native`; `DDA_MP_TEST_DISMISS_MENUS` short-circuits the native screen so auto-runs do not block. | build K631; `vehicle_info_native` with `DDA_MP_TEST_GOLF=1`: client `vehicle ui: native (test dismissed)`, `action: vehicle_info native`, `test: client action vehicle_info_native`, `mirror hash ... ok=1`; `vehicle_parts_native`: `action: vehicle_parts native`, `mirror hash ... ok=1`; legacy `vehicle_parts`: host `vehicle parts sid=1 shown=40 total=91`, client keeps listing `vehicle part: ...`; `char_parity` client `test: char parity done`, `mirror hash ... ok=1`; construction e2e regression `test construct done ... ter=t_thconc_floor furn=f_bench partial=0`, `mirror hash ... ok=1` |
| 2026-12-04 | ddamp-v4.0a-380 | P3-12: native construction UI on the client. `ACTION_CONSTRUCT` runs the stock `construction_menu(false)` against the streamed mirror: categories, groups, stages/variants, skills, tools, components, time, availability, and the map preview with `choose_adjacent`. A new `construction_commit` hook (`std::function<void(const construction &, const tripoint_bub_ms &)>`, default empty) makes `place_construction()` hand the verified choice to the netplay client instead of consuming components locally; the client sends the `construct` intent (group + dx/dy) and the host re-validates with `place_construction_at`, consumes the session avatar's components and starts the activity. The blocking menu installs the main `ui_adaptor` like the native look screen; the old group/direction uilist remains only as the `DDA_MP_NATIVE_RENDER=0` fallback. Test hooks `DDA_MP_TEST_CLIENT_CONSTRUCT_NATIVE`, `DDA_MP_TEST_CONSTRUCT_GROUP`, `DDA_MP_TEST_CONSTRUCT_DIR`, `DDA_MP_TEST_CONSTRUCT_AUTO` and `DDA_MP_TEST_CONSTRUCT_SHOT`; a `build_mp_test_bench` construction (10 s, no components, `t_thconc_floor` → `f_bench`) was added to `netplay_test`. The host now logs `test construct done` with the final terrain/furniture, so completion is testable. | build K630; menu run: `action: native construction open`, `test: construction screenshot ...construct_menu_379.png`, `closed after 2526 ms` (screenshot shows the native «Строительство» screen with stages/requirements/tools/map preview); e2e with `DDA_MP_TEST_HOST_WAIT=120`: client `action: native construction build_mp_test_bench at 1,0`, host `test construct sid=1 group=build_mp_test_bench at=67,69 ok=1 partial=1` → `test construct done sid=1 at=67,69 ter=t_thconc_floor furn=f_bench partial=0`; regressions: `char_parity` values match on both sides, `mirror hash ... ok=1`; native look `action: native look closed after 2500 ms`, `look_native_380.png`, `mirror hash ... ok=1` |
| 2026-12-04 | ddamp-v4.0a-379 | P4-4/P4-8: native Examine/Look screen (`x`) on the client. `ACTION_LOOK` now calls `mp_run_client_look_around()`, which installs the game's main `ui_adaptor` (`g->create_or_get_main_ui_adaptor()`) for the blocking UI, so `game::look_around()` renders the streamed mirror, the native sidebar, the cursor and its own hints exactly like single player; aim/fire (`ACTION_PEEK`-style cursor, `ACTION_LIST_ITEMS`) stay on the old path. The adaptor is released and the streamed camera/layout is restored on the next snapshot. Test hooks `DDA_MP_TEST_CLIENT_LOOK_NATIVE`, `DDA_MP_TEST_LOOK_SHOT` and `DDA_MP_TEST_LOOK_AUTO`: a few synthetic `0` (CENTER) keys force a later redraw for the screenshot callback, and the nudge timer is removed when the screen closes so nothing leaks into the netplay loop. | build K626; client `test: native look begin`, `action: native look open`, `test: look screenshot ...look_native_379.png`, `action: native look closed after 2502 ms`, `test: native look done`; `snapapply #1 origin=2833,2608` → `#2 origin=2834,2608` (walk after look), `mirror hash host=2744c011735e7a04 client=2744c011735e7a04 ok=1` → `host=6efabfc6caf4950e client=6efabfc6caf4950e ok=1`; `postlook_379.png` shows the restored sidebar and camera |
| 2026-11-29 | ddamp-v4.0a-355 | P7-4/P8-1: reconnect/multi-client harness + тест-фиксы. Host логирует `avatar resume nick=... id=...`; клиентский test-action `multiclient` трижды шлёт verify; `reconnect`-раннер убивает клиента и поднимает нового с тем же ником; item_menu получил `DDA_MP_TEST_ITEM_MENU_ACTION=f`; npc/dialogue/computer используют явный `examine_at 1,1`; восстановлены env `UTILITY/SPAWN_CAR/PROMPT_UILIST_RET/VEHICLE_MENU/TURRET` для фикстур | сборка K499; item_menu PASS `ok=1`; npc PASS `swapped=1`; computer PASS (`computer select=0 action=25 options=1`, one-shot); dialogue PASS (`dialogue prompt n=1 responses=8`); workbench PASS (`workbench menu row 0..3`); turret reload PASS (`ok=1`, `mag=1 ammo=10`); reconnect PASS (`avatar create nick=player` → kill A → `avatar resume nick=player id=5 sid=2`, B mirror/panels applied); multi-client PASS (5× `ok=1 sessions=2 avatars=2 alive=2`, sid=1 player_a и sid=2 player_b) |

### 9.3. Что протестировано

| Дата | Область | Тест | Результат |
|---|---|---|---|
| 2026-11-25 | P0-1 | Создание мира `Netplay Test` (`DDA_MP_TEST_WORLD`), сценарий `netplay_test_scenario`, профессия `netplay_tester` | мир и персонаж сохраняются; старт в `netplay_test_hub`; 3 NPC в зале; 6/6 машин; двери совмещены; `rotate:false`; JSON-ошибок нет |
| 2026-11-25 | P0-2 | Host+client: host слушает `24224`, клиент `--mpclient 127.0.0.1:24224` + `DDA_MP_TEST_AVATAR_AUTO=1` | TCP established; аватар привязан (`avatar op kind=3`), `rx snap tiles=1568`, `snapapply #1`; стабильный кадр карты |
| 2026-11-25 | P4-6 | Replay/native renderer клиента после `background_pane` | native: карта + панели, `render geom`, `snapapply`; `present_client_*` ~273 КБ без чёрных кадров |
| 2026-11-25 | P1-1/P1-2 | `command_id` + registry: `DDA_MP_TEST_CLIENT_INTENT=test.registry` | `intent tx test.registry`; host `registry ok sid=1 cmd=1 action=test.registry`; client `test: intent test.registry` |
| 2026-11-25 | P1-2 | Registry batch: vehicle/simple actions after migration | сборка успешна; host/client прогон: `registry ok`, `rx snap tiles=1568`, соединение стабильно |
| 2026-11-25 | P1-2 | Registry batch: smash/reach/winch/butcher/construct/workout | сборка успешна; host/client: `registry ok`, `rx snap tiles=1568` |
| 2026-11-25 | P1-2 | Registry batch: vehicle parts/repair/refuel, pick_style, default_ammo, recraft | сборка успешна; host/client: `registry ok`, `rx snap tiles=1568` |
| 2026-11-25 | P1-2 | Registry batch: craft, spells, mission_journal | сборка успешна; host/client: `registry ok`, `rx snap tiles=1568` |
| 2026-11-25 | P1-2 | Registry batch: autoattack, fire, chat | сборка успешна; host/client: `registry ok`, `rx snap tiles=1568` |
| 2026-11-25 | P1-2 | Registry batch: talk_npc, dialogue_choice | сборка успешна; host/client: `registry ok`, `rx snap tiles=1568` |
| 2026-11-25 | P1-2 | Registry complete: missions, trade, fallback-only legacy chain | сборка; host/client: `registry ok`, `rx snap tiles=1568` |
| 2026-11-25 | P2-4 | Vehicle JSON mirror (`test_vehicle_refuel` + `DDA_MP_TEST_SPAWN_CAR=1`) | host JSON ~50 КБ; client `vehicle: mirror applied parts=91`; `veh_at` пока 0 (координатный/кэш-дефект) |
| 2026-11-25 | P2-4 | WIP submap/cache fixes | автономный прогон не выполнялся по просьбе; нужен следующий тест после фикса координат |
| 2026-11-25 | P2-4 | Vehicle origin fallback + session cache | сборка успешна; ожидается `veh_at=1` после следующего разрешённого прогона |
| 2026-11-25 | P2-4 | Vehicle JSON mirror (`test_vehicle_refuel` + spawn car) | `vehicle: mirror applied parts=91 pos=3810,3368 z0 veh_at=1`; host/client стабильны |
| 2026-11-26 | P3-4 | Native `veh_interact` build (`DDA_MP_NATIVE_VEH_INTERACT`) | только сборка; игровой прогон не выполнялся |
| 2026-11-26 | P3-4 | Native `veh_interact` render on client mirror (`DDA_MP_TEST_CLIENT_VEH_INTERACT=1`) | `vehicle: mirror applied parts=91 veh_at=1`; `action: native veh_interact`; полноэкранный UI (части/двигатель/колёса/баки) |
| 2026-11-26 | P3-4 | `vehicle_rename` через native command bus (`DDA_MP_TEST_CLIENT_ACTION=vehicle_rename`) | `intent tx vehicle_rename`; host `vehicle rename sid=1 name=Netplay Test Car` |
| 2026-11-26 | P3-4 | `vehicle_remove` через native command bus (`DDA_MP_TEST_CLIENT_ACTION=vehicle_remove`) | `intent tx vehicle_remove gen=0 args=1`; host `vehicle remove sid=1 part=90` |
| 2026-11-26 | P3-4 | Vehicle command suite (`DDA_MP_TEST_CLIENT_ACTION=vehicle_suite`): unload → shape → crew → install → siphon | `vehicle unload ... fuel=none`; `shape part=0 variant=cover`; `crew part=1 npc=0 assigned=1`; `install part=beeper installed=79 parts=92 activity=0`; `siphon part=78 drained=200`; client mirror `parts=92` |
| 2026-11-26 | P3-4 | Native `veh_interact` по умолчанию, без `DDA_MP_NATIVE_VEH_INTERACT` | `action: native veh_interact`; `shots/client.png` — полноэкранные части/двигатель/баки 200 мл/колёса/описание; fallback `DDA_MP_LEGACY_VEH_INTERACT` |
| 2026-11-26 | P7-1 | Golf cart control после parity-правок (`DDA_MP_TEST_GOLF` + `DDA_MP_TEST_CLIENT_VEHICLE`) | `ctrl ... take ... drv=1 engine=1`; drive/turn/menu/handbrake/horn/tracking/release в `netplay_control.log` |
| 2026-11-26 | P3-4 | Vehicle suite regression после ddamp-v4.0a-307 | `install installed=79 parts=92`; `siphon drained=200`; `shape/crew/unload` без изменений |
| 2026-11-26 | P3-4 | Siphon через выбранный контейнер (`vehicle_siphon` + uid) | `vehicle siphon ... drained=200 via_uid=1`; refuel `part=78 before=0 after=200`; клиентское зеркало `parts=92` |
| 2026-11-26 | P3-5/P7-1 | Locked vehicle + hotwire (`DDA_MP_TEST_HOTWIRE`) | `ctrl in=0` → `menu HOTWIRE safe=1` → `test hotwire locked=1->0` → второй `^` `take ... drv=1 engine=1` |
| 2026-11-26 | P7-1 | Audit runtime: fire range, далёкий NPC, pickup uid | `clientlog: Target out of range.`; `clientlog: That NPC is too far away.`; `pickup take ... uids=1 uid=30767` |
| 2026-11-26 | P7-1 | Engine start через ванильную activity | hotwire/golf: `take ... drv=1 engine=1 starting=1`; меню/ручник/гудок/трекинг без регрессий |
| 2026-11-26 | P3-5 | `query_int` bridge + auto-answer (`DDA_MP_TEST_PROMPT_INT`) | host `test int prompt sid=1 ok=1 value=77`; client `prompt: auto int 77` |
| 2026-11-26 | P3-5 | Faucet fill через меню (`DDA_MP_TEST_FAUCET`) | `vehicle menu row ... FAUCET_FILL enabled=1`; `vehicle faucet fill sid=1 part=80 filled=2`; client `You fill the ... with water` |
| 2026-11-26 | P3-5 | Полный `input_event` в bridged vehicle menu | все строки: `key == evkey`, `evtype=2`; `FAUCET_FILL` и fill без регрессий |
| 2026-11-26 | P3-5 | LOCKPICK pick-only intent | сборка; faucet-регрессия без изменений; locked-door сценарий не автоматизирован |
| 2026-11-26 | P3-5 | `e` → interact_with menu, native examine/workbench | workbench suite: `test workbench part=24 mount=0,1`; `USE_WORKBENCH` row enabled; client menu rows 0-2 enabled, row 3 disabled |
| 2026-11-26 | P3-5 | Native `veh_interact` через `e` → меню → `EXAMINE_VEHICLE` | `client_action=examine_vehicle`; `examine_vehicle -> native`; `shots/client.png` — полноэкранный vehicle UI |
| 2026-11-26 | P7-1 | Deterministic pickup damage-twin по uid | host list: `screwdriver dmg=0 uid=8386` / `dmg=1 uid=8389`; client choose `dmg=1`; host take `uid=8389 dmg=1` |
| 2026-11-26 | P3-5 | Use vehicle tool через соседнюю клетку | `vehicle_menu_here 0,1`; row `use_tool:mp_test_tool` enabled; host `vehicle tool ... ok=1`; client `You use the netplay test tool.`; workbench/vehicle suites без регрессий |
| 2026-11-26 | P3-5 | Smart controller settings | `test smart engine part=79`; row `CONTROL_SMART_ENGINE client=smart_engine`; client `enabled=1 lo=10 hi=70`; host `vehicle smart engine ... parts=1` |
| 2026-11-26 | P3-5 | Turret reload через client ammo selector | меню target `66,64`; row `RELOAD_TURRET client=turret_reload`; host `vehicle turret reload ... ok=1`; после activity `mag=1 ammo=10 activity=0` |
| 2026-11-26 | P6-1/P6-2 | Protocol v4 data manifest | `manifest check sid=1 ok=1 client=... host=...`; client `Data manifest OK.`; pickup без регрессий |
| 2026-11-26 | P6-2 | Missing host mod preflight | `tiles: Missing mod data: missing_mod_netplay_test. Install the same mods as the host.`; клиент отключается до загрузки, host sessions=0 |
| 2026-11-27 | P6-2 | Tileset manifest | `tiles: manifest ... netplay=4.0a-328/4.0a-328`; `tiles: tileset host=UltimateCataclysm local=UltimateCataclysm` |
| 2026-11-27 | P3-14 | Chained host prompts: uilist → query_int | `test prompt chain sid=1 choice=1 ok=1 value=77`; client `prompt: auto uilist idx=1 ret=1`, `prompt: auto int 77`; audit/pickup без регрессий |
| 2026-11-27 | P3-13 | Planter seed UI → cargo | `test utility sid=1 wm=12/1 dw=11/1 planter=10 seeds=1 ground=0`; spawn `seed=10 cargo=1`; client `auto uilist idx=1 ret=1`, `auto int 77` |
| 2026-11-27 | P3-6 | Examine direction prompt + native vehicle examine | client `examine_at auto -1,1` / `examine_at testdir -1,1`; host `examine_at sid=1 dx=-1 dy=1 vehicle=1`; client `examine_vehicle -> native` |
| 2026-11-27 | P3-6 | Workbench through the examine prompt | client `examine_at auto 0,1`; host `examine_at sid=1 dx=0 dy=1 vehicle=1`; menu `USE_WORKBENCH` и строки верстака |
| 2026-11-27 | P3-6 | Pickup tile auto in headless audit | `pickup take sid=1 gen=1 nodes=1 uids=1 what=1 equip=0 uid=33883 dmg=1`; client `pickup: auto uid row=1` |
| 2026-11-27 | P3-14 | Direction bridge | `test direction prompt sid=1 ok=1 dx=0 dy=-1 dz=0`; client `prompt: auto dir 0,-1`; manifest hash matching |
| 2026-11-27 | P3-13 | Tiedown furniture through client-executed menu row | `test tiedown cargo=12 mount=0,-1 furn=1`; client selects `USE_TIEDOWN_FURNITURE_VEH client=tiedown`; host `test tiedown verify part=12 stored=1` |
| 2026-11-27 | P3-13 | Harness a friendly horse through the menu row | `test harness yoke=11 mount=0,-1 horse=1`; client selects `USE_ANIMAL_CTRL client=harness`; host `test harness verify part=11 on_part=1 harnessed=1` |
| 2026-11-27 | P3-13 | Capture a friendly creature into the livestock stall | `test capture stall=12 mount=0,-1 animal=1`; client selects `USE_CAPTURE_MONSTER_VEH client=monster_capture`; host `test capture verify part=12 contained=1 animal=1` |
| 2026-11-28 | P3-13 | Bike rack attach through an auto-hotkey row | `test bikerack rack=12 bike=1`; client selects `client=bikerack`; host `test bikerack verify rack=12 started=1 racked=1 carrying=3 parts=19->32` |
| 2026-11-28 | P3-6 | Pet menu through examine_at | `test pet horse=1`; client `prompt: auto uilist ret=21 idx=8`; host `test pet verify mounted=1`; avatar moved onto the horse tile |
| 2026-11-28 | P3-7 | Suggested actions in the action menu | after cart spawn: client `test suggest n=2 ids=90,35`; manifest hash matching |
| 2026-11-28 | P3-8 | Native `inventory_item_menu` action routing | client `action: native uid key=f`; host `test item menu verify uid=5212800.1 ok=1` |
| 2026-11-28 | P3-9 | NPC examine menu (swap positions) | `test npc target=1`; client `prompt: auto uilist ret=1`; host `test npc verify swapped=1` |
| 2026-11-28 | P3-9 | Host dialogue bridged to the client | `dialogue prompt n=1 responses=8`; client `prompt: auto uilist ret=0`; `test: dialogue done` |
| 2026-11-28 | P3-6 | Console via native computer_session | `test computer comp=1 options=1`; host `computer select=0 action=25`; client three auto-uils |
| 2026-11-28 | P3-9 | Native trade commit | client `native trade auto: sell uid=...`; host `test trade verify ... ok=1 av=0 npc=1` |
| 2026-11-28 | P3-9 | Native trade UI construction/cancel | client `native trade: npc=... dx=1 dy=1`, `native trade: traded=0` |
| 2026-11-28 | P3-9 | Native mission_ui | client `missions: native open n=1`; `missions: native closed`; `test: mission ui done` |
| 2026-11-28 | P8-1 | Character parity round-trip | host/client `arm_l=28/84 hp=952 pain=12 morale=15 focus=77 fab=3/4567 recipes=1193 wp=1 book=0->1` | PASS |
| 2026-11-28 | P8-1 | Book identification sync | client `book=0` before, `book=1` after host `identify`; `wp=1`, `recipes=1193` on both sides | PASS |
| 2026-11-26 | P3-5 | Turret aim/fire | row `TURRET_SINGLE_FIRE client=turret_aim enabled=1`; client `turret_fire 3,0`; host `vehicle turret fire ... shots=4 ammo=6` |
| 2026-11-26 | P3-5 | EOC activation | row `client=activate_eoc:79`; client `action: activate_eoc 79`; host `vehicle eoc ... var=activated` |
| 2026-11-26 | P3-5 | Mass/auto turret aim | all-manual: `mode=1 turrets=1 shots=4`; auto: `targeted=1 enabled=1 power_disabled=0` |
| 2026-11-26 | P3-13 | Washing machine + dishwasher runtime | `test utility sid=1 wm=11/1 dw=10/1`; оба сообщения заливки/детергента доставлены клиенту |
| 2026-11-26 | P3-5/P3-6 | Examine машины снаружи | `test outside pos=...`; client `scan adjacent`; `mirror applied ... veh_at=0`; menu target exact; `examine_vehicle -> native` |
| 2026-11-30 | P8-1 | Split-region save fold/rebuild | host: `test save maps scheduled sid=1 region=10` → `save step maps` → `test save maps sid=1 ok=1`; регион пересоздан после save | PASS |
| 2026-11-30 | P8-1 | uid split / duplicate repair | host: `test uid split sid=1 total=4 unique=4 inherited=1 ok=1` | PASS |
| 2026-12-02 | P3-13 | Vehicle tool attach (tool inside a backpack) | host `test tool attach fixture items=1->2 found=1 uid=8042`; client `candidate type=mp_test_tool uid=8042`; host `vehicle tool attach sid=1 part=24 uid=8042 tools=1 ok=1` | PASS |
| 2026-11-30 | P8-1 | mission journal rebind | host: `test mission rebind sid=1 avatar=5 mission=2 rebuilt=1 probe=1 kept=1 attributed=1 created=1 ok=1` | PASS |
| 2026-11-30 | P8-1 | session body/weather tick | host: `test body setup parts=12 sum=552.00`; затем `test body verify before=552.00 after=551.72 turn=5212875 ok=1` | PASS |
| 2026-11-30 | P8-1 | prompt timeout/cancel | client `prompt: dropped type=3 id=1`; host `test prompt timeout sid=1 ok=0 value=42 ms=5004 pass=1`; host-menu fallback не сработал | PASS |
| 2026-11-30 | P8-1 | K515 regression | char_parity `arm_l=28/84 hp=952 ... wp=1 book=1`; trade sell `uid=15362 ok=1 av=0 npc=1`; trade buy `uid=26136 ok=1 av=1 npc=0 host=0`; npc `swapped=1`; dialogue `n=1 responses=8`; item_menu `uid=16309 ok=1` | PASS |

| 2026-11-30 | P3-9 | Remote shop-zone buy | host: `trade commit built you=0 trader=1`; verify `uid=69872 avatar=1 npc=0 rp=0 rt=0 ok=1` | PASS |
| 2026-11-30 | P3-9 | Remote ground sell | host: `trade commit built you=1 trader=0`; verify `uid=25214 avatar=0 rt=1 ok=1` | PASS |
| 2026-11-30 | P3-9 | Remote vehicle-cargo sell | host: `trade commit built you=1 trader=0`; verify `uid=45273 avatar=0 rt=1 ok=1` | PASS |
| 2026-11-30 | P3-9 | Native trade UI remote rows | client: `native trade: remote=1`, `remote rows added=1`, `traded=0 balance=0` (cancel smoke) | PASS |
| 2026-11-30 | P3-9 | Trade inventory regression | host: sell `uid=8321 ok=1 av=0 npc=1`; buy `uid=4073 ok=1 av=1 npc=0 host=0`; `remote=0` | PASS |

| 2026-11-30 | P8-2 | Host sees bound client avatar | host: `host view refresh sid=1 active=1 seen=1 dist=1`; char_parity PASS | PASS |
| 2026-12-01 | P8-2 | Host + client audit fixes | host sees remote car without host turn; avatar needs 0 on join; cargo take 2/left 28; travel ACT_AUTODRIVE; split tick_overlap=0; autopilot target ok | PASS |
| 2026-12-01 | P8-2 | Overlapping regions + walk_move | two clients -> regions 1/2 owned 6/71, tick_overlap=0; body/stairs/mount/swim/char_parity PASS | PASS |
| 2026-12-01 | P8-2 | Remote vehicle dragging + NPC phasing | vehicle drag moved bicycle 1 tile; phase moved avatar through wall; char_parity PASS | PASS |
| 2026-12-02 | P4 | Fully native client sidebar | native `game::draw_panels`: widget panels + `Messages` log + packet minimap; `panels native:` lists Log/Map; `minimap panel: streamed block 121x121`; screenshot saved; fallback `DDA_MP_NATIVE_SIDEBAR=0` keeps log/minimap | PASS |
| 2026-12-02 | P2-2 | Full multi-field map mirror | host `test multi field host ... fields=2 blood=1 smoke=2`; client `test multi field client fields=2 blood=1 smoke=2 ok=1` | PASS |
| 2026-12-02 | P2-12 | Interest-frame transient invalidation | host `test frame invalidate setup ... items=1 fields=1`; client `before items=1 fields=1` → `after items=0 fields=0 ok=1`; avatar unchanged at `3309,2720` | PASS |
| 2026-12-02 | P2-3 | Compact ground-item state mirror | host `test item state host ... charges=42 rot=3600 active=1`; client `count=1 found=1 charges=42 rot=3600 active=1 ok=1` | PASS |
| 2026-12-02 | P2-3 | UID/owner/ammo + on-demand contents | host `uid=6118 owner=your_followers ammo=556 remaining=7 contents=2`, `item json found=1 bytes=646`; client compact `uid=6118 ammo=556 remaining=7`, full `owner=your_followers ammo=556 remaining=7 contents=2 ok=1` | PASS |
| 2026-12-02 | P2-3/P4-4 | Look panel requests full item JSON | host `test item contents ... ammo=556 remaining=7`, `item json found=1`; client `item json request`, then `test look item contents ... ammo=556 remaining=7 contents=2 ok=1` | PASS |
| 2026-12-02 | P2-5 | Creature mirror parity | host `mon=1 hp=37 stunned=1 attitude=0 npc=1 arm_l=7 stunned=1 wield=screwdriver bp=1 attitude=0`; client same + `list_mon=1 list_npc=2 ok=1` | PASS |
| 2026-12-02 | P2-9/P7-3 | Mirror checksum / desync detection | client `mirror hash host=8b8a8d4f2653f3e2 client=8b8a8d4f2653f3e2 ok=1`; `test mirror hash ... ok=1` | PASS |
| 2026-12-02 | P2-9/P7-3 | Creature/vehicle checksum + revision | host env `DDA_MP_TEST_SPAWN_CAR=1`; client `mirror hash host=2fc47d58fef62613 client=2fc47d58fef62613 ok=1`; `test revision first=2 last=4 gaps=0 ok=1` | PASS |
| 2026-12-02 | P2-4 | On-demand full vehicle object | host env `DDA_MP_TEST_SPAWN_CAR=1`; host `vehicle json ... found=1 bytes=41375`; client `test vehicle mirror pos=66,65 parts=91 ok=1` | PASS |
| 2026-12-02 | P2-4/P2-9 | Extra vehicle + full-object hash | host `test vehicle extra ... parts=11`; client `already=0`, `vehicle json parts=11 hash=71481c03fd5fe13b/71481c03fd5fe13b ok=1`, `test vehicle mirror ... parts=11 ok=1` | PASS |
| 2026-12-02 | P2-4 | Extra vehicle TTL/invalidation | host `test vehicle extra ... parts=11`, `test vehicle extra destroy ... ok=1 parts=11`; client `test vehicle extra ttl pre ... ok=1`, `test vehicle extra ttl pos=65,67 was=11 present=0 extras=0 ok=1`; `vehicle_mirror` regression PASS (parts=11, already=0, hash match); `mirror_hash` regression PASS (`host=a6186ad13f993feb client=a6186ad13f993feb ok=1`) | PASS |
| 2026-12-02 | Release | Windows x64 archive published | `Cataclysm-DDA-NetPlay-v4.0a-377-win64.zip`: 197,922,034 bytes, 9758 entries, 44 languages, no `config`/`save`/`cache`; `7z t` OK; GitHub asset digest `sha256:d8dfab87febab8c5c9950f8c7bfe4cfac138f6071f9cc8556e75b1b323f5c061` matches local | PASS |
| 2026-12-03 | ddamp-v4.0a-378 | Turn gate после завершения хода | Раунд удерживается открытым (`DDA_MP_TEST_HOLD_ROUND=1`), клиент шлёт `WAIT`, затем через 1.5 с `UP`: `test turn gate from=1115,62 to=1115,62 stayed=1 ok=1`. Гейт `av_order_finished()` стоит перед walk, bump-open двери и steering; acceleration/braking не гейтятся | PASS |
| 2026-12-03 | ddamp-v4.0a-378 | Стабильный seed спрайта монстра | host `test creature host ... seed=2`, client `test creature client ... seed=2 ... ok=1`; seed приходит в `creature_frame.seed`, `cata_tiles::get_variant_seed` берёт его вместо адреса объекта | PASS |
| 2026-12-03 | ddamp-v4.0a-378 | Сообщения клиента в логе хоста | walk: client `clientlog: WALKCLIENTMSG`; smash: client `clientlog: GLOBALCLIENTMSG`, `HOSTMARK` отсутствует во всех логах; дверь и pickup используют тот же forward (RAII-guard), split region без дублей | PASS |
| 2026-12-03 | ddamp-v4.0a-378 | Регрессии frame/seed | `vehicle_mirror`: `test vehicle extra ... ok=1 parts=11`, `test vehicle mirror ... parts=11 hash=71481c03fd5fe13b/71481c03fd5fe13b ok=1` (один прогон дал `parts=0` из-за занятой клетки `+2,0`, повтор PASS); `mirror_hash host=d9bf9707e54e0cf1 client=d9bf9707e54e0cf1 ok=1` | PASS |
| 2026-12-03 | Release | Windows x64 archive published | `Cataclysm-DDA-NetPlay-v4.0a-378-win64.zip`: 197,923,896 bytes, 8682 files, 1076 folders, 44 languages, no `config`/`save`/`cache`; `7z t` OK; GitHub asset digest `sha256:62c4da8e57f04da1c27efc6a93760f8ff6e9814c95d5bae7b446d8de85a0b681` matches local | PASS |
| 2026-12-06 | ddamp-v4.0a-386 | Нативное меню `(s)mash` на клиенте | Самодельный клиентский prompt (`mp_smash_prompt`, подсветка всех восьми тайлов, только стрелки) заменён на тот же `choose_adjacent( _("Smash where?") )`/`choose_direction`, который вызывает хостовый `smash()`. Клиент показывает нативный static_popup «Что разбить? (нажмите клавишу направления или мышь)», поддерживает клик мышью по тайлу; выбранное смещение уходит интентом `smash`, хост валидирует и запускает bash/pulp. `smash_native` + `DDA_MP_TEST_SMASH_DIR=1,0` (SDL-таймер жмёт RIGHT): client `smash: target 1,0`, host `smash pulp ...`, `damage=3900→4000 pulped=1 activity=-`; screenshot `smash_native_386.png` — нативный popup без лишней подсветки. Регресс: `smash_corpse`, `smash_corpse_spam` (1 `smash pulp`), `movement_mode_native`, `char_parity` PASS, манифест `netplay=4.0a-386/4.0a-386` | PASS |
| 2026-12-06 | ddamp-v4.0a-385 | P3-16: нативный пикер режима движения на клиенте | Старый клиентский uilist с четырьмя захардкоженными строками заменён на общий со SP `choose_movement_mode()` (тот же `uilist`, названия/текущий режим/стоимость переключения из зеркала персонажа), хост применяет выбор. `movement_mode_native` + `DDA_MP_TEST_MOVEMENT_PICK=3`: client `action: movement_mode run`, host `movement mode sid=1 mode=run`; pick=1027: client `action: movement_mode cycle`, host `movement mode ... mode=run` (cycle-строка). Регресс: `char_parity` PASS, манифест `netplay=4.0a-385/4.0a-385` | PASS |
| 2026-12-06 | ddamp-v4.0a-384 | Спам `smash` по трупу больше не плодит pulp-активности | `smash_corpse_spam` + `DDA_MP_TEST_HOST_WAIT`/`CORPSE_DAMAGE=3900`: 166 интентов → 1 `smash pulp`, `backlog=0`, `damage=3900→4000 pulped=1 activity=-`; RAM хоста 1305→1300 МБ (до фикса: 101 активность, backlog 99, рост ~50 МБ/с). `smash_corpse`: 1 `smash pulp`, `pulped=1`. Регресс: `char_parity` PASS | PASS |
| 2026-12-06 | ddamp-v4.0a-383 | Создание аватара без локального мира | Свежий клиент (удалён `save`, `DDA_MP_TEST_AVATAR_AUTO=0`): `tiles: fat client loading world 'Netplay Test'` → `tiles: virtual world from host mods (2)` → `tiles: fat client world data ok` → `join: fat client data done` → `join: native avatar creation in world 'Netplay Test'`; до фикса лог обрывался на `join: fat client data done` (popup). Регресс: `char_parity` PASS (`test char host-verify ...`), `mirror hash ... ok=1`, манифест `netplay=4.0a-383/...` | PASS |
| 2026-12-06 | Release | Windows x64 archive published | `Cataclysm-DDA-NetPlay-v4.0a-383-win64.zip`: 199,343,723 bytes, 8683 files, 1076 folders, 44 languages, no `config`/`save`/`cache`; `7z t` OK; GitHub asset digest `sha256:a5a2906c05e5a232dda1ed22cd49832efa3ff636f92f39d0b4bc90eba9fbc529` matches local | PASS |
| 2026-12-05 | Release | Windows x64 archive published | `Cataclysm-DDA-NetPlay-v4.0a-382-win64.zip`: 197,930,370 bytes, 8683 files, 1076 folders, 44 languages, no `config`/`save`/`cache`; `7z t` OK; GitHub asset digest `sha256:7f5ed071c6b317846860a6f8ad5b20ecda16551390457bf7bdc51ab34a1f9049` matches local | PASS |
| 2026-12-04 | ddamp-v4.0a-379 | Нативный экран Examine/Look (`x`) | `DDA_MP_TEST_CLIENT_LOOK_NATIVE=1;LOOK_AUTO=1;LOOK_SHOT=...;SCREENSHOT=...;CLIENT_MOVE=2`: `action: native look open`, `test: look screenshot` (панель «Смотреться», место, описание тайла, подсказки), Escape через 2502 мс, `test: native look done`; после закрытия `snapapply #2` сдвинул аватар 2833→2834, `mirror hash ... ok=1`; `postlook_379.png` — восстановленные камера и сайдбар | PASS |
| 2026-12-05 | ddamp-v4.0a-382 | Join by IP: ввод цифр `2`/`8` | В диалоге подключения цифры `2`/`8` больше не трактуются как UP/DOWN: при выбранном текстовом поле печатаются в адрес/ник, стрелки по-прежнему переключают поля. Проверено вручную на адресе `192.168.2.8`. Парный регресс: `vehicle_info_native` + `DDA_MP_TEST_GOLF=1` → `vehicle ui: native (test dismissed)`, `test: client action vehicle_info_native`, `mirror hash ... ok=1`; манифест `netplay=4.0a-382/...` | PASS |
| 2026-12-05 | ddamp-v4.0a-381 | P3-16: нативный маршрут vehicle status/parts | `vehicle_info_native` + `DDA_MP_TEST_GOLF=1`: client `vehicle ui: native (test dismissed)` → `action: vehicle_info native` → `test: client action vehicle_info_native`, `mirror hash ... ok=1`; `vehicle_parts_native`: `action: vehicle_parts native`, `mirror hash ... ok=1`. Legacy-путь не сломан: host `vehicle parts sid=1 shown=40 total=91`, client `vehicle part: ...`. Регрессии: `char_parity` PASS, construction e2e (f_bench) PASS | PASS |
| 2026-12-04 | ddamp-v4.0a-380 | Нативный construction UI (`*`/меню действий) | Screenshot-прогон: `DDA_MP_TEST_CLIENT_CONSTRUCT_NATIVE=1;CONSTRUCT_SHOT=...;CONSTRUCT_AUTO=1` → `action: native construction open`, `test: construction screenshot` (категории, группы, стадии, требования/инструменты, время, превью карты), закрытие через 2526 мс. E2E: `CONSTRUCT_GROUP=build_mp_test_bench;CONSTRUCT_DIR=2` + `DDA_MP_TEST_HOST_WAIT=120` → client `action: native construction build_mp_test_bench at 1,0`, host `test construct ... ok=1 partial=1` → `test construct done ... ter=t_thconc_floor furn=f_bench partial=0`. Регрессии: `char_parity` совпал, `mirror hash ... ok=1`, native look PASS | PASS |

### 9.4. Следующие задачи

1. P1: косметический `learn_spell_actor::info` (read-only подсказка об известных заклинаниях).
2. P3-10: zone manager/autopilot — DONE (`ddamp-v4.0a-354`).
2a. P3-16 (остаток): убрать последние клиентские uilist-копии, когда появятся хостовые мосты для их действий — dialogue/mission offers/journal (`mp_run_dialogue`/`mp_run_mission_*`), `vehicle::control_engines`, workbench-in-vehicle и autopilot; bionics/mutations/spellbook остаются read-only по зеркалу, пока нет intent'ов активации. `movement mode` и `(s)mash` уже переведены на нативные меню (385/386).
3. P8-2/P4-9: render-матрица и golden screenshots.
4. P7-4: reconnect/crash recovery, 2 и 3 клиента — PASS; остаётся 4-й клиент, длинный soak и независимые send-очереди (`run_reconnect_test_pair.ps1`, `run_multiclient_test_pair.ps1`, `run_multiclient3_test_pair.ps1`, `run_soak_test_pair.ps1`).
5. P8-6: release checklist (после полной играбельной версии).

### 9.5. Regression matrix

Прогон на `ddamp-v4.0a-336` (K451), по одному suite на чистый тестовый мир. Скрипт: `W:\Users\Sanyok\AppData\Local\Temp\opencode\mptest\run_matrix.ps1`; результат: `matrix_result.txt`.

| Suite | Проверяемое действие | Маркер | Результат |
|---|---|---|---|
| prompt_chain | uilist → query_int | `choice=1 ok=1 value=77` | PASS |
| direction | `choose_direction` bridge | `ok=1 dx=0 dy=-1 dz=0` | PASS |
| planter | seed UI → cargo | `planter=10 seeds=1 ground=0` | PASS |
| audit_pickup | pickup по uid с damage | `pickup take ... dmg=1` | PASS |
| workbench | `USE_WORKBENCH` → native меню | client `workbench menu row` | PASS |
| suggest | suggested actions в общем action menu (Enter) | `test suggest n=2 ids=90,35` | PASS |
| item_menu | native `inventory_item_menu` + host action | host `test item menu verify ... ok=1` | PASS |
| npc_menu | NPC examine menu + swap | host `test npc verify swapped=1` | PASS |
| dialogue | host dialogue bridged via uilist | `dialogue prompt n=1 responses=8` | PASS |
| computer | native computer_session + bridged prompts | host `computer select=0 action=25` | PASS |
| trade | native trade commit by uid | host `test trade verify ... ok=1` | PASS |
| trade_ui | native trade_ui construction/cancel | client `native trade: traded=0` | PASS |
| mission_ui | native mission_ui over streamed missions | client `missions: native open n=1` | PASS |
| char_parity | host/client character state + book identification | `arm_l=28/84 ... morale=15 ... recipes=1193 wp=1 book 0->1` | PASS |
| tiedown | `USE_TIEDOWN_FURNITURE_VEH` | `stored=1` | PASS |
| harness | `USE_ANIMAL_CTRL` | `harnessed=1` | PASS |
| capture | `USE_CAPTURE_MONSTER_VEH` | `contained=1 animal=1` | PASS |
| bikerack | auto-hotkey `bikerack` | `racked=1 carrying=3` | PASS |
| pet | native `pet_menu` + mount | `mounted=1` | PASS |
| smash_corpse | pulp a zombie corpse from one client order | `smash_corpse` + `HOST_WAIT`: one `smash pulp`, `damage=3900->4000 pulped=1 activity=- backlog=0` | PASS |
| smash_corpse_spam | repeated smash orders must not stack pulp activities | 166 intents → 1 `smash pulp`, `backlog=0`, host working set flat (1305→1300 MB) | PASS |
| movement_mode_native | native stock movement-mode picker over the mirror | `movement_mode_native` + `DDA_MP_TEST_MOVEMENT_PICK=3`: client `action: movement_mode run`, host `movement mode sid=1 mode=run`; pick=1027: client `action: movement_mode cycle`, host applies next switchable mode | PASS |
| smash_native | native stock smash target picker (popup, direction or mouse tile choice) | `smash_native` + `DDA_MP_TEST_SMASH_DIR=1,0` (SDL timer presses RIGHT): client `smash: target 1,0`, host `smash pulp`, `damage=3900->4000 pulped=1 activity=-`; `smash_native_386.png` shows the native popup and no extra 8-tile highlight | PASS |

Не покрыто матрицей: zone manager/autopilot, полная render-матрица, reconnect/multi-client.

### 9.6. Найденные логические расхождения (не исправлены)

Аудит после `ddamp-v4.0a-343`. После `ddamp-v4.0a-345` пункты 1, 2, 4, 5, 6, 7, 8, 9 и 10 закрыты; пункт 3 закрыт частично (profession/scenario/hobbies/translocators теперь зеркалятся, followers/POI/calorie diary/snippets остаются локальными). Остаточные проблемы — в 9.7.

| # | Область | Проблема | Последствие |
|---|---|---|---|
| 1 | Native trade | `npc_trading::apply_trade()` берёт `get_player_character()` без `mp_player_character_scope`; `mp_cmd_trade_commit` scope не ставит. `will_exchange_items_freely()`/`is_player_ally()` тоже смотрят на host-аватара. `trade_commit` не передаёт `delta_bank` | При покупке предметы уходят в инвентарь host-аватара, cash/долг/practice меняются у host; банковская часть сделки теряется. Тест `trade` проверял только продажу (`trader=[]`) |
| 2 | Session avatar turn | `do_turn.cpp` пропускает `process_npc_turn()` для netplay-аватаров, а `host_round_done()` вызывает `Character::process_turn()` только для аватара вне bubble | У аватара в bubble не тикают эффекты, боль, голод/жажда, сон, лечение, `npc_update_body()`/`review_rest()`; вне bubble — тикают. Поведение зависит от расстояния до host |
| 3 | Character mirror | Payload — `npc::serialize()`, поэтому нет avatar-only полей: `profession`, `scenario`, `hobbies`, `followers`, `faction_representatives`, `translocators`, `grab_point/type`, `assigned_invlet`, `snippets_read`, `points_of_interest`, `calorie_diary` | Клиент получает `profession::generic()`, принудительный `scenario=evacuee`, пустые followers/POI/translocators; часть UI и скриптовой логики расходится с single-player |
| 4 | Mirror caches | Повторный `deserialize` в живой `g->u` не сбрасывает кэши: `player_morale::load()` теперь очищает points и сбрасывает `level_is_valid` (344); `mon_visible` не очищается; `cached_recipe_subset` может остаться с прошлого состояния | Мораль исправлена: host/client 15/15 в `char_parity`. Остаются `mon_visible` — вероятная причина падения клиента в compass-widget в первом прогоне K475 — и возможный stale recipe cache |
| 5 | Consoles | `computer_session` использует `get_avatar()` для миссий и e-storage (`action_complete_disable_external_power`, `action_repeater_mod`, `pick_estorage`) | Действия клиента читают/меняют host-инвентарь и host-миссии; часть терминальных действий не та, что у клиента |
| 6 | Dialogue effects | `f_assign_mission`, `f_finish_mission`, `f_remove_active_mission` и translocator-эффект используют `get_avatar()`; scoped `mp_player_character_scope` в `mp_cmd_dialogue_choice` не ставится | Выбор клиента в диалоге может назначить/завершить миссию или перенести транслокатор host-аватара |
| 7 | Examine | `iexamine::translocator()` и `trap::examine()` вызывают `get_avatar()`; `mp_player_character_scope` подменяет только `get_player_character()` | Ловушки/транслокаторы у клиента обрабатываются на host-аватаре |
| 8 | Reading | `npc_read()` не умеет martial-arts manuals; `display_messages` требует follower-фракцию и видимость host; `npc::identify()` даёт только первую строку «You skim…» | Клиент не может учить стили из книг, не видит progress/learn-сообщения чтения; меньше информации при опознании |
| 9 | Migration | У старых netplay-аватаров `items_identified`/`player_identification` не сохранялись | После обновления книги считаются неопознанными до повторного чтения |
| 10 | Autoattack | `check_safe_mode_allowed()` в `mp_cmd_autoattack` использует host-настройки/аватар | Safe-mode проверка клиента может сработать по host-состоянию |

### 9.7. Остаточные avatar/acting-player leaks (аудит после 345)

Полный отчёт субагента: session `ses_dda12009cffeJq0vliib4MiZW8`. В `ddamp-v4.0a-346`–`350` закрыты пункты 1–14, tick-пути и host-side `g->peek()`; остаётся только косметический `learn_spell_actor::info` (read-only подсказка об известных заклинаниях).

| Приоритет | Место | Проблема |
|---|---|---|
| High | `netplay_world.cpp:11707` `host_round_done` | `process_activity()` идёт без `mp_player_character_scope`; activity/EOC внутри снова видят host `get_player_character()` |
| High | `netplay_world.cpp:5507` `ACTION_EXAMINE` | examine-ветка без scope; `iexamine`/trap/computer внутри снова host-bound |
| High | `netplay_world.cpp:4149` inventory pump | item actions (`U/a/R/D/...`) без scope; unload/recoil/inventory selectors могут уйти на host |
| High | `iexamine.cpp:5608` `ledge` jump | `g->place_player()` двигает host-аватара вместо `you` |
| High | `iexamine.cpp:5656` `ledge` glide | `you.as_avatar()->grab()` — для session-NPC `as_avatar()` null → crash |
| High | `game.cpp:11258` `slip_down`, `:11444` `climb_down_using` | используют `game::u`, `vertical_move`, `on_move_effects`; клиент может уронить/телепортировать host |
| High | `melee.cpp:1875` `knockback_follow` | `g->place_player(prev_pos)` переносит host при melee-технике клиента |
| High | `trapfunc.cpp:527` tripwire (ridden) | `player_character`/`g->update_map` — host, а не rider |
| High | `activity_actor.cpp:6160` `consume_activity_actor::finish` | `get_avatar().consume()` — еду/воду потребляет host |
| High | `monexamine.cpp:83,211,287`; `iexamine.cpp:711,3647,4528,7312` | inventory selectors (`titled_filter_menu`, `inv_map_splice`, `pickup`) открываются/меняют host-инвентарь |
| Medium | `computer_session.cpp:1713` `action_emerg_ref_center` | `get_avatar().get_completed_missions()` и assign — host |
| Medium | `npctalk.cpp` legacy `talk_function::assign_mission`/`lead_to_safety` | legacy-эффекты используют `get_avatar()`; modern bridge их не покрывает |
| Medium | `condition.cpp:585` `f_u_has_mission`/`f_u_safe_mode_trigger` | условия диалога/EOC читают host missions/mon_visible |
| Medium | `vehicle.cpp:166` `DefaultRemovePartHandler` | отмена activity/grab у host вместо удаляющего |
| Low | `vehicle_use.cpp:399` arcade callback | захватывает `get_avatar()` при построении меню; сейчас строка disabled, латентно |

### 9.8. Известный баг: pickup на клиенте (не воспроизводится, код не менялся)

Из отчёта по `ddamp-v4.0a-377`: «В некоторых случаях предмет не исчезал с тайла, но и в инвентарь не брался. Сейчас сделал новый тест, подобралось корректно. Не уверен, с чем связано.»

Статус: причина не установлена, правок нет — по договорённости баг только зафиксирован. При следующем появлении собрать `netplay_actions.log` + `netplay_inventory.log` с моментом pickup и проверить по порядку:

1. `mp_uid` предмета на клиенте и на хосте (пересоздание uid при merge/split стека или при пересборке зеркала тайла);
2. `generation` списка pickup (`av_pick_gen`): устаревший ответ отбрасывается, и предмет остаётся и на тайле, и вне инвентаря;
3. момент прихода `ACTION_PICKUP` относительно TTL/инвалидации extra-объектов и interest-frame;
4. непустой ли ответ `host_send_pickup_tiles_to_sid` (пустой список = «нечего брать», клиент мог показать меню по устаревшему кадру).

### 9.9. Исправлено: спам `smash` по трупу (v4.0a-384)

Симптом из отчёта: «При разбивании трупа зомби на клиенте труп не разбивается, продолжается атака трупа каждый ход, процесс нельзя остановить; на хосте забирается ~50 МБ ОЗУ в секунду».

Причина: `smash` — это intent, а не клавиша, поэтому он не проходил через правило «любая клавиша отменяет активность». Каждое повторное нажатие (`s` с направлением или удержание) вызывало `host_smash_at()` → новую `pulp_activity_actor` поверх текущей. Новая активность сбрасывала обработку хода, старая уходила в неограниченный `backlog`, и на каждый дубль хост отправлял полную картину сессии — отсюда рост памяти. Пул хода оставался полным, поэтому хост ждал новый приказ каждый раунд.

Исправление:

1. `host_smash_at()` игнорирует `smash`, пока у аватара есть активность (помечает ход и шлёт только статус);
2. pulp сразу списывает ход (`av_move_pool[sid]=0`, `set_moves(0)`);
3. `host_note_world_turn()` после `process_activity()` зеркалит остаток ходов в пул сессии.

Проверка: `smash_corpse_spam` (166 интентов) → один `smash pulp`, `backlog=0`, труп `damage=4000 pulped=1 activity=-`, RAM 1305→1300 МБ; `smash_corpse` → `pulped=1`; `char_parity` PASS.

Отдельно в `ddamp-v4.0a-386` меню выбора тайла для этого действия переведено на нативный `choose_adjacent("Smash where?")` (см. changelog): клиент больше не рисует свою подсветку восьми тайлов и показывает тот же popup, что и хост.

---

## 10. Риски и решения

| Риск | Влияние | Решение |
|---|---|---|
| Полное зеркало мира дорого | трафик/память | interest management, дельты, субмапы, приоритеты |
| UI завязан на глобальный `game` | сложно запустить нативно | mirror-game mode или `SessionWorld` + перехваты |
| Перехват мутаций неполный | клиент меняет локальный мир | единый CommandSink + тесты на каждую границу |
| Native UI требует полного `vehicle` | examine/workbench не работают | P2-4, сериализация vehicle |
| Моды/данные расходятся | missing ids/краши | P6 manifest/handshake |
| Remote UI блокирует хост | фризы | P5 per-session UI/лимиты; fallback только временно |
| RNG/анимации ломают golden | flaky tests | freeze time/weather/seed через hooks |
| Сложность валидации | дыры/читы | P7-1 матрица, unit/integration |
| Turn-based даёт задержки | UX | local native UI, хост не ждёт меню |

---

## 11. Milestones / Definition of Done

- **M1 (вертикальный срез B):** полное зеркало машины + карты вокруг +
  предметов + персонажа; native `veh_interact` на клиенте; команды
  install/repair/remove/refill/siphon/unload/mend/rename/relabel/crew/shape;
  тесты на полигоне.
- **M2:** native `game::examine`/open/close/pickup/smash/butcher/fire;
  native item menu; command registry/validation; render baseline.
- **M3:** native trade/dialogue/missions/zones/construction/overmap.
- **M4:** native workbench/turrets/smart controller/tools/liquid/EOC/bike
  rack/capture/tiedown/harness/planter/tool attach.
- **M5:** delta/interest/reconnect/multi-client/mod manifest/performance.
- **M6:** полная regression-матрица (actions+render), 2–4 клиента,
  golden screenshots, документация; B считается готовым по §1.

---

## 12. Правило обновления плана

После любого изменения кода:

1. Найди затронутые task ID.
2. Обнови статус в §5 (и §9.1).
3. Добавь строку в §9.2 Changelog.
4. Добавь/обнови строку в §9.3 «Что протестировано».
5. Если появился новый риск/ограничение — §10.
6. Если изменился порядок — §9.4.
7. Не удаляй историю; план должен быть самодостаточным после компактизации.

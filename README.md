# ZenthrilDB

[![C++ build and tests](https://github.com/ax1plee11/ZenthrilDB/actions/workflows/ci.yml/badge.svg)](https://github.com/ax1plee11/ZenthrilDB/actions/workflows/ci.yml)

**C++23　/　0.1.0　/　Stage 11　/　Windows и Linux**

[Stage 11](docs/STAGE11_RU.md) добавляет бюджет истории снимков и чтение диапазона. [Статус работ и проверки Fortress](docs/FORTRESS_STAGE11_RU.md) описывают текущие ограничения. Сейчас работа сосредоточена на ядре и диагностике.

ZenthrilDB — экспериментальный движок для локального хранения пар «ключ — значение». Из командной строки можно создать базу, записать данные, проверить целостность файлов и сделать резервную копию.

[Команды CLI](docs/CLI_RU.md) · [Восстановление](docs/OPERATIONS_RU.md) · [Stage 10](docs/STAGE10_INTEGRATION_RU.md) · [Дорожная карта](docs/ROADMAP.md)

## Сборка

Нужны CMake 3.20 или новее и компилятор с поддержкой C++23. Выполните из корня репозитория в PowerShell или Bash.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DZENTHRILDB_BUILD_TESTS=ON
cmake --build build --config Release --parallel 3
ctest --test-dir build -C Release --output-on-failure
cmake --install build --config Release --prefix stage
```

## Первая запись

Используйте свободное имя базы. Значения передаются в шестнадцатеричном виде. В примере ключу `unit` соответствует строка `2B`.

```sh
./stage/bin/zenthrildb create yorha.zdb
./stage/bin/zenthrildb create-table yorha.zdb archive
./stage/bin/zenthrildb put yorha.zdb archive unit 3242
./stage/bin/zenthrildb get yorha.zdb archive unit
./stage/bin/zenthrildb verify yorha.zdb
```

Ожидаемый ответ `get` — `3242`. Перед проверкой остановите запись в базу. Команда `verify` требует связанный WAL и может создать служебные файлы блокировки. Файлы данных она не исправляет. Если требуется восстановление, сохраните копию базы вместе с журналом и следуйте [инструкции](docs/OPERATIONS_RU.md). Команда `check` может изменить данные при восстановлении.

## О движке

| Подсистема | Как устроена |
| --- | --- |
| [Данные](docs/RECORD_FORMAT_RU.md) | Файл `.zdb`, страницы по 8192 байта, little-endian, CRC32. Запись должна помещаться на одной странице. |
| Буферный пул | BufferManager вытесняет страницы по LRU. BufferPageGuard управляет закреплением страницы. |
| Журнал | Отдельный `.wal`, номера LSN, контрольные точки и физическое REDO/UNDO для поддерживаемых образов страниц. |
| [Снимки](docs/SNAPSHOT_FOUNDATION_RU.md) | Базовый снимок с манифестом и независимой проверкой. При восстановлении применяются последующие записи WAL. |
| [Индексы](docs/roadmap/STAGE_9_BPTREE_RU.md) | Для пустой таблицы можно включить B+Tree по первичному ключу через `create-index`. |
| Блокировки | Локальные разделяемые и исключительные блокировки, очередь ожидания, тайм-ауты и граф ожидания. |

## Stage 10

В C++ API появились пакетное чтение `getMany` до 256 ключей и транзакционные снимки `beginSnapshot` до восьми таблиц. Компактный индекс включается отдельно через `enableCompactIndex`. До 192 ссылок помещаются в корне. Перед обновлением проверьте [совместимость форматов](docs/STAGE10_INTEGRATION_RU.md) на копии базы.

### Проверка сборки

Локальная приёмка [096f9f9](https://github.com/ax1plee11/ZenthrilDB/commit/096f9f9) на Windows x64 и Ubuntu 24.04 в Debug и Release дала 56/56 групп CTest и 36/36 сценариев CLI. В Debug дополнительно проверены 30 аварийных остановок процесса и 180 сравнений SHA-256. Эти испытания не моделируют потерю питания накопителя.

## Fortress　/　Диагностика

Пять обработчиков [Fortress CTest](docs/FORTRESS_STAGE11_RU.md) параллельно проверяют полноту отчёта JUnit по 14 группам тестов. Результат `review` требует оценки инженером. Это отдельный инструмент от трёх обработчиков журналов Stage 9.1.

Прототип Stage 9.1 читает журналы испытаний. Три обработчика проверяют блокировки, порядок вытеснения страниц и очистку остаточных байтов при обновлении записи. Результат — JSON для инженерного разбора. Обработчики не подключаются к базе и не принимают решение о выпуске.

```sh
python -B tools/test_stage91_agents.py
```

[Архитектура Fortress](docs/security/fortress-autonomous-defense.md) · [Запуск](docs/STAGE91_AGENTS_RU.md) · [12 сценариев](docs/security/fortress-phase0-lab.html) · [Наблюдения CSV](docs/security/fortress-observations.csv)

Для интерактивного разбора откройте локальный файл `docs/security/fortress-phase0-lab.html` в браузере.

## Готовность

До промышленного внедрения остаются многостраничные значения, SQL, полная транзакционная изоляция и испытания аппаратной долговечности. Длительные транзакционные снимки могут удерживать прежние версии записей в памяти.

[План интеграции с Zenthril](docs/IPC_INTEGRATION.md) предусматривает отдельный процесс и IPC. Первый кандидат — некритичные журналы событий. В этой схеме PostgreSQL остаётся основной базой, Redis обслуживает сессии, кэш и ограничения запросов. Перенос аккаунтов, сообщений и ключей в ZenthrilDB не предусмотрен.

[Целевая архитектура v1.0 и Fortress‑20](docs/architecture/DATABASE_ARCHITECTURE.md) · [Критерии выпуска](docs/RELEASE_ACCEPTANCE_RU.md)

# ZenthrilDB 0.1.0 — Stage 8: Metadata Atomicity & Free-Page Consistency

Дата: 21 ноября 2026 года. Рабочая папка: `C:\Users\User\Desktop\дс аналонг\zenthrildb-push`.

## 1. Исходное состояние

Аудит начат на `main`, HEAD `045fa2762451a125eb3fc5f19bcfc16e345cd699`, с незакоммиченными результатами Stage 5–7. До правок сохранены `build-21/stage8/status-before.txt`, `before.patch`, `head.txt`. Пользовательские базы не использовались. По отдельному запросу владельца именно исходное состояние до Stage 8 опубликовано коммитом `6a7a464b0b4b40246f70e806b8fcd52f245eb4ca`; Stage 8 в него не включён. Исходная рабочая папка не сбрасывалась.

## 2. Результаты аудита

Изучены FileManager, DatabaseFileLock, BufferManager/Guard, FreePageManager/FreePageList, MetadataManager, PageManager, RecordManager, WAL, TransactionManager, StorageMutationCoordinator, RecoveryCoordinator/Engine, CheckpointService, снимки, reduction/installation и существующие тесты. GitNexus impact для менеджеров возвращал неоднозначные/UNKNOWN результаты; зависимости дополнительно проверены по исходникам. Ruflo MCP среди доступных инструментов отсутствовал; успешный запуск Ruflo не заявляется.

Главное: механизм атомарности уже существовал. `persistDirectory()` объединяет страницы данных, catalog, directory и free-list в одну физическую WAL-транзакцию. Создавать вторую систему журналирования не требовалось. Производственный Runtime работает через RecordManager/PageManager и прямой FileManager, а не через BufferManager.

## 3. Обнаруженные проблемы

- Прямой FreePageManager мог принимать недопустимые ID и освобождать каталогизированные страницы в обход связанного обновления каталога.
- Загрузка free-list не проверяла все сочетания длины, повторов и физического типа страниц.
- После изменения RAM и последующей ошибки часть менеджеров могла продолжать работу с неподтверждённым состоянием.
- Читающие методы каталога не проверяли poisoned FileManager.
- Низкоуровневое изменение table ID/root и типа выделенной страницы могло нарушить ссылки.
- Открытый атомарный helper unlink/free позволял обойти безопасный Record API.
- Кэш мог удерживать старую страницу после изменения диска и затем записать её поверх новой.
- Проверка цепочек не доказывала достижимость всех выделенных Overflow-страниц.
- Отсутствовала отдельная независимая проверка сохранённого формата и полная metadata-specific матрица отказов.

## 4. Архитектура до Stage 8

Runtime получает OS ownership, выполняет recovery до построения рабочего графа менеджеров. Runtime recursive mutex сериализует record/table operations. StorageMutationCoordinator использует прежние BEGIN, DatabaseHeaderImageWritten, PageImageWritten, COMMIT. Поддерживаются физические REDO/UNDO, CRC, Page LSN, generation/UUID, checkpoint и snapshot baseline.

## 5. Архитектура после Stage 8

Сохранены формат файлов, типы WAL, последовательность разработки и модель single-writer. Исправлены границы проверок и отказов. Deferred allocate/free и связанный unlink закрыты для внешних вызовов; ими пользуются владельцы существующего графа. При неуспешной мутации handle закрывается для дальнейших операций до переоткрытия. Проверенные предусловия безопасных Runtime table/record API, например имя rename, проверяются до изменения RAM. Более поздний отказ сериализации low-level mutation может блокировать handle вместо локального RAM rollback.

BufferManager остаётся низкоуровневым вспомогательным кэшем: чистый незакреплённый образ обновляется с диска; изменившийся грязный/закреплённый образ вызывает отказ. Для WAL-bound базы dirty cache writes запрещены: долговечные изменения должны идти через существующий coordinator. Автоматическое включение кэша в transactional write path не реализовывалось.

Совместимость на диске сохранена; миграция `.zdb`, WAL или snapshots не нужна и не выполнялась. Контракт небезопасных low-level вызовов намеренно сужен: внешние обращения к deferred allocate/free/complete и freePageAndWrite теперь не компилируются, поскольку это внутренние helpers. Прямой free каталогизированной страницы, изменение root/ID/type и dirty cache write bound-базы отклоняются. Риск для сторонних custom graphs — необходимость перевести эти обращения на существующий Runtime/RecordManager; автоматическое переписывание стороннего кода не выполнялось. Стабильные CLI/Runtime record/table операции сохраняют свои команды и сигнатуры.

## 6. Инварианты страниц

Страницы 0–3 зарезервированы: identity, metadata, directory, free-list. Пользовательские ID начинаются с 4. Проверяются CRC, слот/ID, тип, версия, usedBytes, Page LSN, границы файла. Free ID уникален, существует и физически имеет тип Free; не пересекается с занятой страницей или metadata continuation. Root и record chain принадлежат своей таблице, циклы и недостижимые Overflow запрещены. Standalone Reserved — отдельное поддерживаемое состояние низкоуровневого allocator, а не потерянная страница.

## 7. Протокол Allocate

Под общей lifecycle operation allocator резервирует свободный ID либо следующий ID за концом файла. В RAM обновляются pending reservation/directory; затем coordinator записывает BEGIN с sync, before/after header при расширении и before/after images изменённых страниц, каждое изображение с sync WAL до записи data page. Directory continuation выделяется в той же транзакции. После sync data pages записывается и синхронизируется COMMIT. Только после этого снимается pending reservation и возвращается успех. Ошибка после изменения RAM блокирует handle; новое открытие выполняет recovery.

## 8. Протокол Free

RecordManager в одной транзакции обновляет predecessor/root, переводит освобождаемую страницу в Free, меняет directory и free-list. Generic free запрещён для страниц существующей таблицы. Прямой standalone free принимает только некаталогизированный Reserved; повторное освобождение уже свободной страницы идемпотентно. Переполнение free-list проверяется до изменения структуры. FreePageList сохраняет сильную гарантию при ошибке вставки в индекс.

## 9. Протокол Delete Table

Удаление root, всех принадлежащих таблице Overflow, записи catalog, directory и free-list входит в одну транзакцию. До изменения проверяется вместимость списка свободных страниц. Страницы другой таблицы не освобождаются. Metadata continuation остаётся частью directory и не попадает во free-list. Нормальное удаление не укорачивает файл. При отсутствии корректной полной COMMIT-записи восстанавливается старое состояние; подтверждённый durable COMMIT сохраняет полностью удалённую таблицу. Ошибка sync неподтверждённого COMMIT оставляет исход неопределённым, см. раздел 10.

## 10. WAL integration

Новых record types и версий формата нет. Порядок: RAM preparation → durable BEGIN → durable header image (если нужен) → header write → для каждой страницы durable image → page write → data flush/system sync → COMMIT append/flush/system sync → успешный ответ. `write()` сам по себе не считается долговечностью. Windows использует FlushFileBuffers, Linux — fsync.

Неуспешный COMMIT sync означает неопределённый исход для вызывающего: нельзя считать транзакцию ни подтверждённой, ни гарантированно отменённой. В детерминированном тесте сохраняется полный frame в OS cache и recovery видит COMMIT; реальное отключение питания может дать другой допустимый исход для неподтверждённой транзакции.

## 11. Recovery

Используется существующий recovery, без нового координатора. UUID/generation/baseline и физический план проверяются до изменений. Незавершённая операция отменяется; подтверждённая сохраняется. Оборванный допустимый хвост обрабатывается прежним протоколом; повреждённая полная запись не принимается молча. После восстановления загружаются metadata/free-list и проверяются цепочки. При отсутствии достаточной информации допустим отказ. Повторное открытие корректной базы не меняет `.zdb` и `.wal`.

## 12. Crash scenarios

`tests/test_metadata_crash.cpp` запускает отдельные процессы через CreateProcessW или fork/exec. Debug hooks вызывают `_Exit(91)` без stack unwinding и деструкторов. Это реальные аварийные завершения процесса, но не аппаратное отключение питания.

Проверяются create/allocate, reuse/put, erase/free, drop, rename: RAM preparation, durable BEGIN, durable image, отдельные data/catalog/directory/free-list writes, durable data, до и после COMMIT, частичный BEGIN/image WAL frame. Отдельно проверяется расширение directory 92 → 93 entries, header и continuation. Два последовательных процесса прерываются после фактического исправления повреждённых directory/free-list страниц при recovery. Затем каждый сценарий открывается ещё в двух новых процессах, проверяется независимым inspector и побайтовым сравнением после повторного открытия.

## 13. I/O injection

Расширен существующий IoFaultInjector, второй механизм не создавался. Debug-only hooks отмечают подготовку RAM, durable BEGIN/image, header/page write, sync data и COMMIT. `armCrash` поддерживает положительный occurrence для конкретной страницы batch. Release отвергает arm/armCrash; assertions тестов включены через /UNDEBUG или -UNDEBUG.

Матрица включает WAL write, частичную запись, WAL sync BEGIN и COMMIT, page write/sync, ENOSPC, pre/post-commit ошибки, HeaderWrite при directory growth. Проверяются исключение, запрет дальнейшего чтения неподтверждённого RAM, новое открытие и восстановленное содержимое. ENOSPC имитируется системной ошибкой; заполнение реального диска не выполнялось. Ошибка sync инжектируется в существующей точке непосредственно перед системным вызовом, а не посредством физического отказа устройства.

## 14. Тестовая матрица

Промежуточные неуспехи сохранены: ранние Windows сборки получили LNK2019/LNK1120, поскольку дополнительный integrity test был добавлен после первоначальной configure; повторная configure включает новый source. Первый полный Ubuntu Release прогон: 8/9, падение ZenthrilDBTests в существующем двухпоточном test_page_manager; ранний Windows Debug также упал в этом тесте. Причина — новый lifecycle guard брался до PageManager mutex и отклонял второй корректный concurrent call. Исправлен порядок: mutex менеджера → fail-fast ownership operation, тест не изменялся. Старый Windows Debug runner после известного отказа остановлен до окончания остальных групп; его частичный результат не выдаётся за полный прогон. Финальные результаты ниже относятся к новым полным прогонам после исправления. Логи неуспехов — `windows-*-early-build.log`, `ubuntu-Release-early-ctest.log`, `windows-Debug-early-ctest.log` в `build-21/stage8`.

Новые тесты: `test_metadata_atomicity.cpp` — граничные ID, повторное освобождение, запрет низкоуровневых обходов, immutable root/ID/type, безопасный rename, poisoned catalog, кэш, CRC-valid повреждённая free-list и недостижимые Overflow. `test_metadata_integrity.cpp` — 12 независимых отрицательных случаев и последовательность drop/reuse/checkpoint/snapshot/reduction/install/reopen. `test_metadata_crash.cpp` — процессные аварии, I/O и четыре потока с create/put/erase/reuse/drop и последующим повторным открытием.

`IndependentStorageInspector.hpp` читает закрытую physical pair напрямую: собственные little-endian parser и table-based CRC, без MetadataManager, FreePageManager, PageDirectory deserializer, BinaryIO и production CRC. Проверяет header/extent, все страницы, WAL identity/frame CRC/LSN/transaction chains/images, free-list, directory v1/v2, catalog roots и достижимость записей. Для selector-based installation проверяется физическая выбранная пара. Исторические checkpoint могут иметь прежнее поколение; первый reduced anchor обязан соответствовать текущему поколению.

Восемь старых CTest groups сохранены; добавлена девятая ZenthrilDBMetadata. Её timeout 600 секунд учитывает объём новых процессных проверок: ранний запуск Debug занял 249,39 секунды ещё до расширения матрицы. Проверки не отключены.

Карта изменений Stage 8 относительно опубликованного состояния `6a7a464` (корень указан в начале документа):

| Файлы | Существенное изменение |
|---|---|
| `core/BufferManager.cpp`, `core/BufferManager.hpp` | Базовый образ, проверка устаревшего cache, отказ dirty bound writes и poisoned cache |
| `core/FileManager.hpp` | Проверка пригодности handle для RAM readers |
| `core/FreePageManager.cpp`, `core/FreePageManager.hpp` | Проверки FPL и ID, private deferred helpers, защита catalog-owned pages, poisoned failures |
| `core/MetadataManager.cpp`, `core/MetadataManager.hpp` | Границы RAM/error, immutable identity/root, rename preconditions, guard readers, overflow ID |
| `core/PageManager.cpp`, `core/PageManager.hpp` | Целая lifecycle operation, корректный lock order, private unlink, сохранение type и владельца |
| `core/RecordManager.cpp` | Проверка достижимости всех InUse Overflow |
| `storage/FreePageList.cpp` | Согласованность deque/set при исключении вставки |
| `storage/IoFaultInjector.cpp`, `storage/IoFaultInjector.hpp` | 8 mutation hooks и occurrence для process crash |
| `transaction/StorageMutationCoordinator.cpp` | Управляемые границы существующего atomic protocol, без новых WAL types |
| `CMakeLists.txt`, `tests/test_main.cpp` | Регистрация группы, sources, child dispatch и установка отчёта |
| `LIMITATIONS.md`, `docs/OPERATIONS_RU.md` | Контракты error/reopen/cache и ссылка на текущие ограничения |
| **Новые:** `tests/IndependentStorageInspector.hpp` | Независимый raw validator |
| **Новые:** `tests/test_metadata_atomicity.cpp`, `tests/test_metadata_crash.cpp`, `tests/test_metadata_integrity.cpp` | Boundary, crash/I/O, negative format и integration/concurrency tests |
| **Новый:** `docs/STATUS_STAGE_8_METADATA_ATOMICITY_RU.md` | Этот отчёт |

Итого 18 изменённых и 5 новых файлов Stage 8. До Stage 8 уже существовавшие изменения сохранены; новый список scope — `build-21/stage8/changes-vs-published-stage7.txt`. Исходный и итоговый Git status находятся рядом. Оригинальный branch/index не сбрасывался к опубликованному worktree: полный `git status` поэтому также показывает прежние Stage 5–7 изменения. Это не означает их повторную реализацию в Stage 8.

## 15. Результаты Windows

Финальные configure/build/CTest/install завершены с exit 0:

| Конфигурация | CTest | Общее время | Metadata group | Stage 8 injection |
|---|---|---|---|---|
| Debug | 9/9 | 566,75 s | 180,23 s | 67 process crashes, 68 I/O failures |
| Release | 9/9 | 232,66 s | 53,30 s | hooks отключены; functional/integrity/concurrency/reopen и старые regression tests пройдены |

Логи: `build-21/stage8/windows-CONFIG-{configure,build,ctest,install}.log`, raw test output — `windows-CONFIG-last-test.log`. Release не выдаётся за прогон Debug-only injection.

Среда: Windows x64, Visual Studio 18 2026, MSVC 19.51.36260.0, SDK 10.0.26100.0, CMake 4.4.4. Из рабочей папки выполнялись команды ниже; CONFIG заменяется на Debug либо Release. Полные native CTest запускались последовательно, без `-j`.

```powershell
$cmake = Join-Path $env:APPDATA 'Python\Python313\site-packages\cmake\data\bin\cmake.exe'
$ctest = Join-Path (Split-Path $cmake) 'ctest.exe'
& $cmake -S . -B build-21-win/stage8-CONFIG -G 'Visual Studio 18 2026' -A x64 -DZENTHRILDB_BUILD_TESTS=ON
& $cmake --build build-21-win/stage8-CONFIG --config CONFIG --parallel 4
& $ctest --test-dir build-21-win/stage8-CONFIG -C CONFIG --output-on-failure --no-tests=error --timeout 300
& $cmake --install build-21-win/stage8-CONFIG --config CONFIG --prefix build-21/stage8/windows-CONFIG-install
```

Отдельный установленный Windows Release CLI проверен на новой базе внутри `build-21/stage8/installed-cli-<GUID>`: create/create-table/put/rename-table/erase/reuse/drop-table/checkpoint/reduce-wal/install-wal/put/get/check. Исходная подтверждённая запись и новая запись после installation сохранены. Итоговый check: `{"pages_checked":8,"wal_records_checked":7,"transactions_checked":1}`, exit 0.

## 16. Результаты Ubuntu

Предварительно: первый Debug regression 8/8 — 279,11 s; ранний metadata-only Debug — 1/1, 249,39 s. Focused-тесты и independent integration отдельно завершились с exit 0. Эти результаты не заменяют финальный полный прогон после последних изменений. Ubuntu запускается в Docker, тестовые базы располагаются в native `/tmp`, source mount read-only.

Финальные configure/build/CTest/install завершены с exit 0:

| Конфигурация | CTest | Общее время | Metadata group | Stage 8 injection |
|---|---|---|---|---|
| Debug | 9/9 | 423,27 s | 243,57 s | 67 process crashes, 68 I/O failures |
| Release | 9/9 | 78,76 s | 20,49 s | hooks отключены; functional/integrity/concurrency/reopen и старые regression tests пройдены |

Release не выдаётся за отдельный прогон Debug-only injection. Старые process-crash tests, которые не требуют injector, сохраняются и выполняются в Release в базовой группе. Для финального Debug сохранён raw `ubuntu-Debug-last-test.log`, для Release — `ubuntu-Release-last-test.log`.

Образ: `zenthrildb-ci-ubuntu:local`, `sha256:b61ff7136d5dd1a488f7adc0a81ace52389e72af5c0dd41a4512a16254302249`; Ubuntu 24.04.5, GCC 13.3.0, CMake 3.28.3. В отдельных контейнерах Debug и Release:

```sh
cmake -S /src -B /tmp/build -DCMAKE_BUILD_TYPE=CONFIG -DZENTHRILDB_BUILD_TESTS=ON
cmake --build /tmp/build -j 3
ctest --test-dir /tmp/build --output-on-failure --no-tests=error --timeout 300
cmake --install /tmp/build --prefix /logs/ubuntu-CONFIG-install
```

Снаружи: `docker run --name zdb-stage8-final-CONFIG -v "${PWD}:/src:ro" -v "${PWD}/build-21/stage8:/logs" zenthrildb-ci-ubuntu:local sh -c '<команды выше>'`. Все configure/build/ctest/install логи — `build-21/stage8/ubuntu-CONFIG-*.log`. Указанный global timeout 300 не отменяет target property 600 для расширенной metadata-группы. Raw вывод группы и счётчики сохраняются в `*-last-test.log`.

## 17. Ограничения

Модель — один writable Runtime на базе, согласованный локальный storage и соблюдение порядка sync операционной системой/устройством. Проверены process crashes и программные ошибки; power-loss, лживый controller cache, повреждение секторов вне покрытого образами диапазона и злонамеренный одновременный доступ к файлам не моделируются. CRC не является криптографической защитой от подмены или rollback пары.

Raw loadMetadata/load предназначены для startup/internal graph; прямые ссылки на внутренние структуры не являются самостоятельным конкурентным API. Legacy unbound cache writes не получают гарантий WAL-транзакций. Незакреплённая clean cache запись проверяется при следующем обращении, живые C++ ссылки не становятся автоматически синхронизированными snapshot. Independent inspector — test oracle для закрытой bound pair, не новый пользовательский инструмент и не универсальный parser всех legacy форматов.

## 18. Незакрытые риски

Сохраняются пределы размера БД/WAL, одностраничного free-list и catalog, полный page-image WAL и стоимость replay. RecordManager не поддерживает статистические recordCount/pageCount поля TableMetadata как актуальные SQL-статистики; inspector не принимает эти поля за доказательство количества записей. Нет multi-writer, MVCC, криптографической аутентификации WAL, аппаратного anti-rollback и доказательства устойчивости к реальному отключению питания. Это не готовность всей СУБД к production release.

Строгая загрузка free-list читает указанные свободные страницы и проверяет их CRC/тип; проверка кэша дополнительно читает диск. Эти проверки имеют стоимость I/O/CPU. Отдельное сравнение производительности Stage 8 со Stage 7 не выполнялось, отсутствие замедления не заявляется. Ubuntu проверяется в Docker, а не на отдельной физической Linux-машине.

## 19. Статус Stage 8

**COMPLETE WITH LIMITATIONS** — в описанной single-writer/process-crash/I/O модели, с отдельными Debug-only injection и без утверждения аппаратной долговечности.

| Критерий | Фактическое подтверждение |
|---|---|
| Аудит актуального графа и сохранение предыдущих изменений | До правок сохранены status/patch/HEAD; scope сверён с отдельной публикационной копией Stage 7 |
| Metadata/FPL allocation/free/drop atomicity | Сохранён существующий физический WAL protocol, добавлены граничные проверки и fail-closed RAM contract |
| WAL/recovery/repeated recovery | 67 process crashes и 68 I/O failures на каждой Debug платформе, два новых проверяющих процесса и byte equality после reopen |
| Independent integrity | Собственный parser/CRC; 12 отрицательных форматов, reachability и free/occupied classification |
| Concurrency | Сохранён старый двухпоточный allocator test; четыре Runtime worker threads с allocate/free/reuse/drop и durable surviving records |
| Snapshot/checkpoint/reduction/installation | Новый связанный integration workload и все прежние regression groups |
| Windows Debug/Release | configure/build, 9/9, install, отдельный installed Release CLI workload |
| Ubuntu Debug/Release | configure/build, 9/9, install в native Docker filesystem |
| Git/docs | 18 изменённых + 5 новых Stage 8 файлов; diff check exit 0; Stage 8 commit/push не выполнялись |
| Ограничения | Hardware power loss, hostile tampering, raw custom API и source compatibility описаны отдельно |

Движок готов к рассмотрению владельцем следующего согласованного этапа в рамках этой модели. Это не production release всей ZenthrilDB и не разрешение на перенос реальных пользовательских данных. **Stage 9 не начат.** Stage 8 остаётся локальным согласно указанию владельца.

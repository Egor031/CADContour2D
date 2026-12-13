# Project Manifest v2

## Статус и область

06.5-T1 предоставляет opt-in codec в `cadcontour_persistence`.
06.5-T2 добавляет подготовку Open на worker, проверку привязок и
получение отпечатка при Build.
Рабочие Save/Open/Autosave/Recovery используют строгую [схему v1](project-manifest-format.md).
Recovery envelope версионируется отдельно. Этапы интеграции описаны в
[плане 06.5](implementation-plan.md#065-saveopenrecovery).

## Точная схема

Все поля обязательны, в том числе поля с допустимым `null`. Порядок свойств JSON
несущественен. Во всех объектах неизвестные и повторяющиеся decoded keys отклоняются.
Все общие поля имеют грамматику и ограничения [manifest v1](project-manifest-format.md#точная-схема),
за исключением значения `version`.

```json
{
  "format": "CADContour2D",
  "version": 2,
  "projectId": "e3fa43cb-04a2-42be-ae60-91263ea74616",
  "storageId": "bd1422a6-a982-471b-800d-b466154a2637",
  "snapshotId": "a5b3c605-a6c7-40af-94d3-4096eb536293",
  "units": "mm",
  "parameters": { "cell": "0.10000000000000002" },
  "source": { "path": "D:/Измерения/Деталь.xyz", "bytes": "1234", "lines": "20" },
  "state": {
    "pointCacheId": "e7f25d97-cb8e-44d3-8760-682ad575c958",
    "activeDensityMapId": "89d92bef-1abe-4db9-aca6-fb6d027dc5d0",
    "densityMaps": [{
      "densityMapId": "89d92bef-1abe-4db9-aca6-fb6d027dc5d0",
      "cacheId": "e7f25d97-cb8e-44d3-8760-682ad575c958",
      "cell": "0.5",
      "bounds": { "minX": "-0", "minY": "-4", "maxX": "3", "maxY": "2" },
      "width": "6",
      "height": "12",
      "mapping": "rasterGrid06.1",
      "method": "C1",
      "tileSide": "256",
      "constructionGroupSide": "512",
      "rough": {}
    }]
  },
  "datasets": [{
    "kind": "pointCache",
    "formatVersion": 1,
    "cacheId": "e7f25d97-cb8e-44d3-8760-682ad575c958",
    "path": "data/bd1422a6-a982-471b-800d-b466154a2637/datasets/e7f25d97-cb8e-44d3-8760-682ad575c958.pc2dcache",
    "pointCount": "3",
    "hasNonZeroZ": false,
    "bounds": { "minX": "-0", "minY": "-4", "maxX": "3", "maxY": "2" },
    "omission": null
  }, {
    "kind": "densityCount",
    "formatVersion": 1,
    "densityMapId": "89d92bef-1abe-4db9-aca6-fb6d027dc5d0",
    "path": "data/bd1422a6-a982-471b-800d-b466154a2637/datasets/89d92bef-1abe-4db9-aca6-fb6d027dc5d0.pc2ddensity",
    "fingerprint": {
      "fileSize": "128",
      "envelopeSha256": "738dc4858f41ae2df55ff341b5339241cf97a2ccb4f6d3d33297d1bc66620e2c"
    },
    "omission": null
  }]
}
```

`state.densityMaps` хранит порядок версий. `densityMapId` уникален в каталоге и
связывает карту ровно с одним descriptor `densityCount`. Лишние descriptors
отклоняются. Одинаковые сетки и байты D допустимы у разных IDs.
`activeDensityMapId` содержит ID из каталога либо `null`. Пустой каталог содержит
`"densityMaps": []`, `"activeDensityMapId": null` и один descriptor Point Cache.

Ровно один descriptor `pointCache` восстанавливает логические метаданные кэша
проекта. `state.pointCacheId` и `cacheId` каждой карты ссылаются на него. Вместе с
корневым `source` эта ссылка задаёт build-time provenance. Границы карты совпадают
побитово с bounds исходного кэша. В текущей модели Build использует те же логические
исходные данные после Save As. Физическая ссылка на прежний файл кэша удерживается
в runtime. `source.path` служит справочным именем исходного облака.

`parameters.cell` относится к следующему Build. Для каждой карты её собственный
`cell` и minimum из `bounds` задают шаг и origin. Mapping `rasterGrid06.1` следует
[контракту сетки](algorithms.md#6-построение-density-map), включая правило принадлежности
точки на максимальной границе. Текущий профиль — C1, D v1, tile side 256 и
construction group side 512. `rough` допускает только пустой объект. Непустое
Rough-состояние отклоняется при проекции. ROI подключается в 06.7, остальные поля
Rough — по мере появления соответствующих операций.

## Ссылки, отпечаток и пропуск при переносе

Каждый descriptor имеет канонический переносимый путь под
`data/<storageId>/datasets/`. Имя Point Cache равно `<cacheId>.pc2dcache`, имя D —
`<densityMapId>.pc2ddensity`. IDs и имена каталогов совпадают с канонической lowercase
записью UUID. Проверки запрещают в том числе traversal, ADS, абсолютные пути,
Win32 aliases и подмену ожидаемого имени файла именем другого ID. Путь разрешается
и проверяется на файловой системе при дальнейшем открытии или сохранении.

Отпечаток D v1 состоит из ожидаемого `fileSize` в диапазоне от 80 до `INT64_MAX`
и `envelopeSha256`, ровно 64 lowercase hex characters. Digest вычисляется по
конкатенации исходных 80 байт завершённого заголовка и исходного полного индекса
`[indexOffset, fileSize)` в физическом порядке. Digest охватывает только эти области.
Проверка содержимого D и получение отпечатка выполняются отдельно под защитой
проверяемого файлового объекта. Отпечаток идентифицирует ожидаемый envelope
и индекс. Целостность занятого тайла проверяется при чтении его payload.
[Байтовая схема D v1](density-count-format.md#байтовая-схема).

`omission` принимает `null`, `"missing"`, `"corrupt"`, `"inaccessible"` либо
`"unsupportedVersion"`. Строка фиксирует причину подтверждённого пропуска dataset
при частичной публикации. Descriptor сохраняет ожидаемый локальный слот
и исходные метаданные, включая отпечаток D. Текущая доступность определяется
отдельной проверкой ожидаемого файла, в том числе после доставки оригинала.
Кодек сохраняет значение `omission`, а согласие пользователя и проверку переноса
обрабатывает слой публикации. [Контракт Save As](architecture.md#284-будущее-расширение-density-persistence-065).

## Числа и проверки

- `version` и `formatVersion` проверяются по raw unsigned integer JSON token до
  Qt conversion. Для корневого `version` поддерживается 2, для обоих `formatVersion`
  поддерживается 1. Дробные, экспоненциальные и переполняющиеся tokens отклоняются.
- Binary64 (`cell` и bounds) представлены десятичными строками по правилам v1.
  Round-trip сохраняет signed zero и конечные subnormal. Каждый `cell` конечен
  и положителен. Bounds конечны и упорядочены по обеим осям.
- Все `uint64_t`, включая размеры сетки и `fileSize`, представлены каноническими
  десятичными строками. Размер каждой оси в ячейках ограничен 1..2^53 по математическому
  контракту. Кодек проверяет, что указанная конечная граница каждой оси конечна,
  представима и первой достигает либо превышает максимум. Вырожденная ось содержит
  одну ячейку с положительной шириной. При установке каталога из файла worker строит
  проверенный `RasterGrid` с общим бюджетом и отменой, включая проверку строгого
  возрастания соседних границ.

## Интерфейс, ресурсы и ошибки

`captureSnapshotV2` формирует перспективный snapshot с указанными `storageId`
и `snapshotId` по применённым метаданным `ProjectState` и отпечаткам,
удерживаемым в описаниях принятых карт. Для подготовленных метаданных есть
перегрузка с явным `DensityMapFingerprint` на карту. Переданные IDs должны
совпадать с IDs в порядке каталога. `encodeManifestV2`, `decodeManifestV2` и `readManifestV2`
используют `ProjectSnapshotV2`. `decodeManifestV2` и `readManifestV2` принимают только
версию 2. Старые `encodeManifest`, `decodeManifest` и `readManifest` работают со
схемой 1. Availability, история, drafts, worker state и runtime stamps остаются
данными сеанса.

Все точки входа v2 получают caller-selected `ManifestLimits {maxBytes, maxTokens,
maxDepth}`. Нулевой бюджет запрещает приём. Бюджеты охватывают весь каталог
до создания DOM. Encoder также проверяет фактические UTF-8 bytes после записи.
В tokens входят имена полей, scalars и открывающие containers. Сравнение и
связывание IDs выполняется по индексам. Бюджеты ограничивают admission, а пиковый
RSS включает также накладные расходы DOM и проверок.

`readManifestV2` принимает открытый nonsequential binary `QIODevice` в позиции 0.
Проверка размера предшествует ограниченному блочному чтению. По запросу reader
возвращает SHA-256 исходных принятых bytes manifest, рассчитанный по тому же
буферу. Digest выдаётся только при успешном чтении и проверке manifest.

Ошибка кодека содержит `code`, `field`, `detail` и признак исчерпания бюджета
приёма для `ResourceExhausted`. Правила bounded read и категории ошибок кодека описаны в
[документе v1](project-manifest-format.md#ресурсы-и-ошибки).

### Подготовка Open v2

`loadProjectV2` возвращает snapshot, canonical manifest path/root, SHA-256 принятых
байт, привязку Point Cache и упорядоченный каталог с проверенными `RasterGrid`.
Build provenance восстановленных карт использует ожидаемый слот Point Cache от
прочитанного root. Рабочий ID и исторические `omission` остаются в snapshot,
в том числе при недоступном файле выбранной карты. Каталог удерживает O(числа версий)
записей с сетками, привязками и диагностикой. Они разделяют корень проекта и
используют общую build provenance. Файловые handles, индексы и декодированные
тайлы освобождаются на worker.

Доступность Point Cache и каждой карты наблюдается отдельно. Для D
`AvailableLimited` подтверждает envelope/index, физический размер и ожидаемый
отпечаток. Неуспешная проверка сохраняет ожидаемую привязку и диагностирует
конкретный файл. `probeDensity` повторяет ограниченную проверку,
а `openDensityReader` передаёт потребителю Reader с действующим read guard.
Отказ чтения занятого тайла возвращается потребителю. Канонический виртуальный
ноль выдаётся для допустимого ключа, отсутствующего в проверенном индексе.

Рабочий budget `maxBoundaryComparisons` общий для всех сеток и обеих осей.
Быстрый критерий требует ноль точных сравнений. `TileBudgets` ограничивает
размер файла и пиковые буферы одной карты. В Open codec budget может быть нулём.
Суммарные логические transfers валидных D составляют сумму `80 + 32 × storedTiles`.
Point Cache читает envelope и корневую страницу. D и Point Cache обрабатываются
последовательно с пиком в два native handles. Второй handle кратковременно
наблюдает identity текущего имени. Чтение идёт с исходного защищённого объекта.

У подготовки есть отдельные исходы `BudgetExceeded`, `ResourceExhausted` и
`Cancelled`. Native path/open/identity calls сохраняют `systemCode`, когда
Win32 его возвращает. Отмена проверяется между фазами и картами, в точном обходе
границ и блоках индекса. Системные вызовы, разбор ограниченного manifest и
сортировка индекса между checkpoints выполняются целиком.

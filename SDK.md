# TWFC-VR Multiplayer Modding SDK

Полное руководство по созданию, сборке, валидации и сетевому запуску пользовательских модов для **Transformers: War for Cybertron (TWFC-VR)** — работает как в **VR**, так и в плоском режиме **`-flat`** по **Steam P2P**, **LAN** и **прямому IP**.

[← Назад к README (RU)](README.ru.md) · [README (EN)](README.md)

## Содержание
- [1. Возможности и структура каталогов](#1-возможности-и-структура-каталогов)
- [2. Быстрый старт и CLI (`twfc_sdk.py`)](#2-быстрый-старт-и-cli-twfc_sdkpy)
- [3. Пайплайн для Blender 3.x / 4.x (`io_twfc_sdk.py`)](#3-пайплайн-для-blender-3x--4x-io_twfc_sdkpy)
- [4. Схемы JSON-описаний](#4-схемы-json-описаний)
  - [4.1 Манифест мода (`manifest.json`)](#41-манифест-мода-manifestjson)
  - [4.2 Карта (`maps/<id>.wfcmap`)](#42-карта-mapsidwfcmap)
  - [4.3 Режим игры (`modes/<id>.wfcmod`)](#43-режим-игры-modesidwfcmod)
  - [4.4 Персонаж и броня (`chars/<id>.wfcchar`)](#44-персонаж-и-броня-charsidwfcchar)
- [5. Формат `.wfcspec` и сборка из `.obj`](#5-формат-wfcspec-и-сборка-из-obj)
- [6. Бинарный формат `.wfcb` (v1)](#6-бинарный-формат-wfcb-v1)
- [7. Игра с друзьями и отладка](#7-игра-с-друзьями-и-отладка)

---

## 1. Возможности и структура каталогов

SDK поддерживает три типа контента:
1. **Кастомные карты** (`.wfcmap` + бинарный контейнер `.wfcb` из Blender / `.obj` / `.wfcspec`, а также готовые пакеты `.xxx` Unreal Engine 3).
2. **Кастомные режимы игры** (`.wfcmod`: гравитация, скорость, множители здоровья и урона, instagib, таймеры, лимиты игроков и очков, базовые правила UE3).
3. **Кастомные персонажи и 3D-броня на кости** (`.wfcchar` + `.wfcb`: накладные шлемы, крылья, клинки, цвета и модификаторы характеристик, автоматически синхронизируемые по сети между игроками).

```text
<Папка игры>/
├── Mods/
│   ├── cybertron_sky_arena/        # Пример 3D-карты (платформы, рампы, трамплин, укрытия)
│   │   ├── manifest.json
│   │   ├── maps/cybertron_sky_arena.wfcmap
│   │   ├── maps/cybertron_sky_arena.wfcb
│   │   └── sources/cybertron_sky_arena.wfcspec
│   ├── turbo_arena_mode/           # Пример режима с низкой гравитацией
│   │   ├── manifest.json
│   │   └── modes/turbo_arena.wfcmod
│   └── vanguard_prime_char/        # Пример персонажа со светящейся бронёй на костях
│       ├── manifest.json
│       ├── chars/vanguard_prime.wfcchar
│       ├── chars/vanguard_armor.wfcb
│       └── sources/vanguard_armor.wfcspec
├── TransGame/CookedPC/CustomMaps/  # Папка для внешних скомпилированных карт UE3 (.xxx)
├── SDK.md                          # Это руководство
└── TWFC_SDK/
    ├── blender/io_twfc_sdk.py      # Аддон для Blender 3.x / 4.x
    ├── tools/twfc_sdk.py           # CLI-компилятор и валидатор (Python 3.8+, без pip-зависимостей)
    └── examples/                   # Стартовый пример .obj/.mtl
```

**Файлы инструментов в репозитории:**
- Аддон Blender 3.x / 4.x: [`TWFC_SDK/blender/io_twfc_sdk.py`](TWFC_SDK/blender/io_twfc_sdk.py)
- CLI-компилятор и валидатор: [`TWFC_SDK/tools/twfc_sdk.py`](TWFC_SDK/tools/twfc_sdk.py)
- Стартовый шаблон геометрии: [`TWFC_SDK/examples/cube_arena.obj`](TWFC_SDK/examples/cube_arena.obj) и [`TWFC_SDK/examples/cube_arena.mtl`](TWFC_SDK/examples/cube_arena.mtl)

---

## 2. Быстрый старт и CLI (`twfc_sdk.py`)

Утилита [`TWFC_SDK/tools/twfc_sdk.py`](TWFC_SDK/tools/twfc_sdk.py) написана на чистом **Python 3.8+** и не требует установки внешних пакетов (`pip`).

Выполняйте команды из корневой папки игры:

```powershell
# Создать заготовку нового мода в Mods/<mod_id> и сразу собрать .wfcb
python TWFC_SDK\tools\twfc_sdk.py init my_arena

# Скомпилировать исходники (.wfcspec / .obj) в бинарные .wfcb (все моды или один)
python TWFC_SDK\tools\twfc_sdk.py build all
python TWFC_SDK\tools\twfc_sdk.py build my_arena

# Проверить JSON-схемы, наличие донорских .xxx карт и заголовки .wfcb
python TWFC_SDK\tools\twfc_sdk.py validate all

# Показать список установленных модов и .xxx карт из CustomMaps
python TWFC_SDK\tools\twfc_sdk.py list

# Установить скомпилированную карту Unreal Engine 3 (.xxx) в TransGame\CookedPC\CustomMaps
python TWFC_SDK\tools\twfc_sdk.py install-xxx D:\MyBuilds\MP_MyMap_BASE_m.xxx
```

### Перезагрузка модов в игре на лету
Новые или пересобранные моды можно подхватить без перезапуска игры:
- В меню **Игра по сети → Браузер серверов → вкладка `МОДЫ`** нажмите **`ОБНОВИТЬ MODS`** (или `F5`).
- Либо в режиме отладки отправьте команду `sdk reload` через `BinariesVR\twfcvr_cmd.txt`.

---

## 3. Пайплайн для Blender 3.x / 4.x (`io_twfc_sdk.py`)

### Установка аддона
1. Скачайте [`TWFC_SDK/blender/io_twfc_sdk.py`](TWFC_SDK/blender/io_twfc_sdk.py).
2. Откройте **Blender 3.x или 4.x** → `Edit → Preferences → Add-ons → Install...` и выберите `io_twfc_sdk.py`.
3. Включите галочку **TWFC-VR Multiplayer Modding SDK**.
4. В 3D-окне нажмите `N` и откройте вкладку **`TWFC SDK`** (экспорт также доступен через `File → Export`).

### Масштаб и оси координат
- Масштаб по умолчанию: **1 метр в Blender = 50 Unreal Units (UU)** (`scale = 50.0`).
- Преобразование осей при экспорте из Blender в TWFC (UE3):
  - `+Y` в Blender (вперёд) → `+X` в TWFC
  - `+X` в Blender (вправо) → `+Y` в TWFC
  - `+Z` в Blender (вверх) → `+Z` в TWFC

### Специальные префиксы объектов

#### Коллайдеры
| Префикс имени объекта | Назначение |
|---|---|
| `COL_BOX_*` | Ориентированный 3D-бокс коллизии (OBB, поддерживает повороты для рамп и стен). Используется физикой игрока, камерой и трассировкой пуль. |
| `COL_MESH_*` | Точный треугольный коллайдер для сложной геометрии (арки, мосты). Рекомендуется держать в пределах нескольких тысяч треугольников. |

> [!TIP]
> Обычные меши без префикса `COL_` отображаются визуально, но не участвуют в физике и трассировке. Для высокой производительности делайте простую коллизию через `COL_BOX_*`.

#### Маркеры геймплея (`Empty` или меш)
| Префикс имени | Назначение |
|---|---|
| `SPAWN_AUTOBOT_*` | Точка появления автоботов |
| `SPAWN_DECEPTICON_*` | Точка появления десептиконов |
| `SPAWN_FFA_*` | Универсальная точка появления (DM / FFA) |
| `SPAWN_BOSS_*` | Точка появления босса (Дестроер 1v4) |
| `JUMPPAD_*` | Трамплин: направление объекта задаёт вектор полёта, custom property `twfc_param` — скорость импульса (по умолчанию `1100`) |
| `PICKUP_HEALTH_*` | Энергон-аптечка (восстанавливает здоровье, перезарядка 10 сек) |
| `PICKUP_AMMO_*` | Точка боеприпасов |

#### Привязка брони персонажа к костям
- Назовите меш брони **`ATTACH_<ИмяКости>_*`** (например, `ATTACH_C_Spine02_Wings`, `ATTACH_Head_Crest`, `ATTACH_RightForeArm_Blade`) — при экспорте аддон запишет целевую кость в соответствующий сабмеш `.wfcb`.

#### Материалы, текстуры и свечение
- Любая текстура `Image Texture` (`.png`), подключённая в нодах материала, автоматически упаковывается в RGBA внутрь `.wfcb`.
- Если имя материала содержит `EMISSIVE`, `GLOW`, `NEON` или в `Principled BSDF` выставлено `Emission Strength > 0.25` (либо используется нода `Emission`) — объект помечается как светящийся неон.
- Если имя материала содержит `ADD` — включается аддитивное смешивание (`SUB_ADDITIVE`).

---

## 4. Схемы JSON-описаний

### 4.1 Манифест мода (`manifest.json`)
Лежит в корне папки мода `Mods/<mod_id>/manifest.json`:

```json
{
  "id": "cybertron_sky_arena",
  "name": "Cybertron Sky Arena",
  "name_ru": "Небесная арена Кибертрона",
  "author": "TWFC-VR SDK",
  "version": "1.0.0",
  "description": "Multi-tier Cybertronian combat platform with ramps, cover pillars, jump pads, and energon pickups."
}
```

### 4.2 Карта (`maps/<id>.wfcmap`)
```json
{
  "id": "cybertron_sky_arena",
  "name": "Cybertron Sky Arena",
  "name_ru": "Небесная арена Кибертрона",
  "donor_pkg": "MP_ORB_Debris_BASE_m",
  "source": "sources/cybertron_sky_arena.wfcspec",
  "wfcb": "maps/cybertron_sky_arena.wfcb",
  "spawn_offset": [0.0, 0.0, 22000.0],
  "tdm": true,
  "dm": true,
  "boss": true
}
```

- **`donor_pkg`**: имя базового `.xxx` пакета из `TransGame\CookedPC\` (или `CustomMaps\`), который движок загружает как сетевую основу. `MP_ORB_Debris_BASE_m` идеально подходит для открытых орбитальных арен на высоте `spawn_offset: [0, 0, 22000]`.
- **`source`** *(опционально)*: путь к `.wfcspec` или `.obj` внутри папки мода для автоматической компиляции командой `twfc_sdk.py build`. Для `.obj` можно также задать `source_scale` (по умолчанию `50.0`).
- Рантайм автоматически поднимает `WorldInfo.StallZ` выше границ арены и опускает `KillZ`, чтобы игроки не погибали на нативных точках спавна и могли свободно сражаться на платформе.

### 4.3 Режим игры (`modes/<id>.wfcmod`)
```json
{
  "id": "turbo_arena",
  "tag": "ARENA",
  "base_rule": "TDM",
  "name": "Turbo Arena (Low-G)",
  "name_ru": "Турбо-Арена (Low-G)",
  "forced_map": "",
  "gravity_scale": 0.48,
  "speed_scale": 1.32,
  "damage_scale": 1.5,
  "health_scale": 1.25,
  "instagib": false,
  "max_players": 10,
  "time_limit": 12,
  "points_to_win": 35
}
```

- **`base_rule`**: нативные правила UE3 — `"TDM"`, `"DM"`, `"DOM"`, `"CTF"`, `"KOTH"`, `"SV"`, `"DEST"`.
- **`tag`**: короткий тег режима (до 12 символов), передаётся в LAN-маяках, Steam-лобби и отображается в браузере серверов.
- **`forced_map`**: если указан `id` карты, режим принудительно запускается на ней; если пусто — можно выбрать любую карту.

### 4.4 Персонаж и броня (`chars/<id>.wfcchar`)
```json
{
  "id": "vanguard_prime",
  "name": "Vanguard Prime",
  "name_ru": "Авангард Прайм",
  "base_chassis": "Leader",
  "source": "sources/vanguard_armor.wfcspec",
  "attachment_wfcb": "chars/vanguard_armor.wfcb",
  "primary_rgb": "#2EA0FF",
  "secondary_rgb": "#F03224",
  "energon_rgb": "#48E8FF",
  "scale": 1.06,
  "health_scale": 1.15,
  "speed_scale": 1.1,
  "damage_scale": 1.12
}
```

#### Кости скелета TWFC и алиасы SDK
В `ATTACH_<Bone>_*` (Blender) и поле `"bone"` (`.wfcspec`) можно указывать как точные имена костей TWFC, так и короткие алиасы:

| Часть тела | Точная кость TWFC | Алиасы SDK | Примечание |
|---|---|---|---|
| Голова | `C_Spine04_Head_XB` | `Head`, `b_Head` | В 1P VR скрывается только для самого игрока; в 3P и другим игрокам видна |
| Торс / спина | `C_Spine02`, `C_Spine03` | `Spine2` | Подходит для крыльев, ранцев, наплечников |
| Таз | `C_Spine00_Hips` | `Hips` | Пояс, юбка брони |
| Правая рука / оружие | `R_Arm03_Elbow_XB`, `R_Arm04_Hand_XB`, `R_Weapon01_Wpn` | `RightForeArm`, `RightHand` | Наручи, клинки, щиты |
| Левая рука | `L_Arm03_Elbow_XB`, `L_Arm04_Hand_XB` | `LeftForeArm`, `LeftHand` | Наручи, энергощиты |

---

## 5. Формат `.wfcspec` и сборка из `.obj`

`.wfcspec` — это JSON-описание сцены или комплекта брони, которое компилируется в `.wfcb` командой `python TWFC_SDK\tools\twfc_sdk.py build all` без запуска Blender.

Поддерживаемые секции `.wfcspec`:
- **`textures`**: процедурные кибертронские плиты (`{"id": "plate", "procedural": "cybertron_plate", "size": 256, "base_rgb": [24, 42, 58], "line_rgb": [62, 208, 255]}`) или внешние PNG (`{"id": "wall", "png": "wall.png"}`).
- **`boxes`**: ориентированные 3D-боксы с автоматическим OBB-коллайдером (`name`, `center`, `size`, `rot_deg`, `texture`, `color_rgba`, `emissive`, `additive`, `collider`, `uv_tile`).
- **`objs`**: импорт внешних `.obj` / `.mtl` (`path`, `scale` по умолчанию `50.0`, `axis_preset`: `"blender_zup"`, `texture`, `bone`).
- **`attachments`**: накладные детали брони на кости (`name`, `bone`, `offset`, `size`, `rot_deg`, `texture`, `color_rgba`, `emissive`).
- **`markers`**: точки спавна, трамплины и подборы (`kind`, `pos`, `dir`, `radius`, `param`, `name`).

### Пример арены (`.wfcspec`)
```json
{
  "textures": [
    {"id": "deck_plate", "procedural": "cybertron_plate", "size": 256, "base_rgb": [24, 42, 58], "line_rgb": [62, 208, 255]}
  ],
  "boxes": [
    {"name": "MainDeck", "center": [0, 0, -40], "size": [3400, 3400, 80], "texture": "deck_plate", "collider": true, "uv_tile": 320},
    {"name": "RampNW", "center": [-760, 820, 118], "size": [520, 320, 36], "rot_deg": [26, 0, 0], "texture": "deck_plate", "collider": true},
    {"name": "TrimGlow", "center": [1612, 0, 160], "size": [22, 3260, 22], "color_rgba": [0.22, 0.88, 1.0, 1.0], "emissive": 2.6, "collider": false}
  ],
  "markers": [
    {"kind": "SPAWN_AUTOBOT", "pos": [-1150, -350, 25], "dir": [1, 0, 0], "name": "Spawn_Aut_1"},
    {"kind": "SPAWN_DECEPTICON", "pos": [1150, 350, 25], "dir": [-1, 0, 0], "name": "Spawn_Dec_1"},
    {"kind": "JUMPPAD", "pos": [0, 0, 45], "dir": [0, 0.25, 1.0], "radius": 115, "param": 1150, "name": "JumpPad_Core"},
    {"kind": "PICKUP_HEALTH", "pos": [1100, 0, 25], "radius": 95, "param": 350, "name": "Energon_East"}
  ]
}
```

### Пример брони персонажа (`.wfcspec`)
```json
{
  "textures": [
    {"id": "hero_plate", "procedural": "cybertron_plate", "size": 128, "base_rgb": [42, 86, 148], "line_rgb": [88, 226, 255]}
  ],
  "attachments": [
    {"name": "HeadCrestCenter", "bone": "C_Spine04_Head_XB", "offset": [2, 0, 22], "size": [14, 6, 14], "texture": "hero_plate", "emissive": 0.9},
    {"name": "BackWingLeft", "bone": "C_Spine02", "offset": [-28, -28, 22], "size": [8, 22, 34], "rot_deg": [0, 16, 26], "texture": "hero_plate", "emissive": 1.6},
    {"name": "EnergonArmBlade", "bone": "R_Arm03_Elbow_XB", "offset": [20, 8, 2], "size": [34, 5, 9], "color_rgba": [0.22, 0.92, 1.0, 0.95], "emissive": 2.4}
  ]
}
```

---

## 6. Бинарный формат `.wfcb` (v1)

Файлы `.wfcb` имеют компактный little-endian заголовок размером **64 байта**:
- `magic`: `0x42434657` (`"WFCB"`)
- `version`: `1`
- Счётчики секций: `textures`, `submeshes`, `boxes` (OBB), `tris` (треугольные коллайдеры), `markers`
- `boundsMin[3]`, `boundsMax[3]` (ограничивающий объём в UU)

Далее последовательно идут:
1. **Текстуры**: `width`, `height`, `name[32]`, сырые пиксели `RGBA8`.
2. **Сабмеши**: `name[32]`, `boneName[32]`, `texIndex`, `flags` (`1=EMISSIVE`, `2=DOUBLE_SIDED`, `4=ADDITIVE`), `colorRGBA[4]`, `emissiveBoost`, вершины (`pos[3]`, `norm[3]`, `uv[2]`, `bgra`) и 32-битные индексы.
3. **OBB-боксы**: `center[3]`, `halfExtents[3]`, `axis[3][3]`, `flags` (`1=SOLID`, `2=NO_TRACE`, `4=FLOOR`).
4. **Треугольные коллайдеры**: `a[3]`, `b[3]`, `c[3]`, `norm[3]`.
5. **Маркеры**: `kind` (`1..7`), `pos[3]`, `dir[3]`, `radius`, `param`, `name[32]`.

---

## 7. Игра с друзьями и отладка

1. Для игры на кастомной карте `.wfcmap` или с накладной бронёй `.wfcchar` **у всех игроков** в папке `Mods/<mod_id>/` должен лежать одинаковый мод.
2. Если у клиента отсутствует нужная карта, браузер серверов заранее покажет красную пометку **`[НЕТ КАРТЫ]`** и не позволит подключиться в пустоту.
3. Активная карта, режим и выбранный кастомный персонаж синхронизируются между хостом и клиентами автоматически (включая подключение через **Прямой IP**).
4. **Консольные команды отладки** (через `BinariesVR\twfcvr_cmd.txt`):
   - `sdk status` — текущее состояние SDK, список загруженных модов, активная арена и координаты павна
   - `sdk reload` — перезагрузка `Mods/` на лету
   - `sdk tp` — телепортация локального павна на стартовую точку активной арены
   - `sdk char vanguard_prime` / `sdk char none` — смена или сброс кастомного персонажа
   - `sdk d3dtrace 2` — запись трассировки переключений D3D9 render-target в `twfcvr.log`

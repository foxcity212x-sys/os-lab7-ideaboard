# IdeaBoard — Багатопроцесна система командного мозкового штурму та голосування

Лабораторна робота № 7 з дисципліни «Операційні системи» (НУ «Львівська політехніка», кафедра ПЗ).  
**Варіант:** № 4 (`IdeaBoard`)  
**Цільова ОС:** Windows (Win32 API, Winsock2)  
**Середовище розробки та стандарт:** Visual Studio 2022 (MSVC), ISO C++17 (`/std:c++17`)

---

## 1. Архітектура системи та механізми IPC

Система складається з **5+ незалежних процесів** (окремих PID), що взаємодіють за допомогою **двох різних нативних механізмів IPC** операційної системи Windows:

1. **`BoardServer` (`BoardServer.exe`, 1 процес — координатор):**
   - Керує життєвим циклом сеансу (`IDLE` $\rightarrow$ `IDEAS` $\rightarrow$ `VOTING` $\rightarrow$ `CLOSED`).
   - Відстежує дедлайни фаз за монотонним годинником (`std::chrono::steady_clock`).
   - Обслуговує конкурентні підключення клієнтів (окремий потік `std::thread` на кожного клієнта).
   - Запускає допоміжний процес `TallyService.exe` і керує обміном із ним.
2. **`ParticipantClient` (`ParticipantClient.exe`, $\ge 3$ незалежні процеси: `A`, `B`, `C`):**
   - Підтримують постійне TCP-з'єднання із сервером.
   - У фоновому потоці приймають асинхронні push-сповіщення (`EVT;...`) без опитування сервера (`POLL`).
3. **`TallyService` (`TallyService.exe`, 1 окремий дочірній процес):**
   - Створюється сервером через `CreateProcessW` із перенаправленням стандартних потоків вводу/виводу (`STARTF_USESTDHANDLES`).
   - Виконує перевірку доступності (`PROBE`), підраховує рейтинг голосування після фази `VOTING` та зберігає підсумковий файл `ranking.csv`.

### Використані механізми IPC (Windows)
* **IPC № 1 (`ParticipantClient` $\leftrightarrow$ `BoardServer`): TCP Loopback (`127.0.0.1`, порт за замовчуванням `50707`) через Winsock2 (`Ws2_32.lib`).** Забезпечує надійний двобічний потік байтів між незалежними клієнтськими процесами та сервером.
* **IPC № 2 (`BoardServer` $\leftrightarrow$ `TallyService`): Два анонімні канали (`CreatePipe`) з перенаправленням `STDIN` та `STDOUT` дочірнього процесу.** Канал `to_tally` передає команди від сервера у `stdin` помічника; канал `from_tally` повертає результати зі `stdout` помічника серверу. Діагностика помічника виводиться у `stderr` та файл логу.

---

## 2. Структура рішення Visual Studio (`IdeaBoard.sln`)

Усі 4 виконувані модулі ізольовані в окремих проєктах `.vcxproj` усередині спільного рішення `IdeaBoard.sln`, щоб уникнути конфліктів злиття в Git:

```text
os-lab7-ideaboard/
├── IdeaBoard.sln                 # Спільне рішення Visual Studio (4 проєкти)
├── README.md                     # Архітектура, контракт протоколу, інструкція запуску
├── TEAM_AND_AI_GUIDE.md          # Покрокова інструкція для команди та ШІ-агентів
├── common/                       # Спільні заголовкові/вихідні модулі (розробляє Тімлід)
│   ├── protocol.h                # Константи, фреймінг (\n), парсинг, send_all/recv_line (Winsock2)
│   └── logger.h                  # Потокобезпечне журналювання у форматі CSV
├── BoardServer/                  # Проєкт №1 — Студент 1 (Тімлід) -> x64/Release/BoardServer.exe
│   ├── BoardServer.vcxproj
│   ├── main.cpp
│   ├── board_server.h / .cpp     # TCP-сервер, синхронізація стану (std::mutex), таймер фаз
│   └── tally_bridge.h / .cpp     # CreatePipe, SetHandleInformation, CreateProcessW, ReadFile/WriteFile
├── ParticipantClient/            # Проєкт №2 — Студент 2 -> x64/Release/ParticipantClient.exe
│   ├── ParticipantClient.vcxproj
│   ├── main.cpp
│   └── participant.h / .cpp      # CLI-інтерфейс, фоновий потік читання EVT/RES, обробка відключень
├── TallyService/                 # Проєкт №3 — Студент 3 -> x64/Release/TallyService.exe
│   ├── TallyService.vcxproj
│   ├── main.cpp
│   └── tally_engine.h / .cpp     # Обробка протоколу stdin/stdout, сортування рейтингу, ranking.csv
└── LoadTester/                   # Проєкт №4 — Студент 4 -> x64/Release/LoadTester.exe
    ├── LoadTester.vcxproj
    ├── main.cpp                  # Навантажувальний тест T7 (N=1,5,10, RTT, GetProcessTimes, WorkingSet)
    ├── run_t1_t6.ps1             # PowerShell-скрипт автоматизованих інтеграційних тестів T1–T6
    └── merge_logs.ps1            # Об'єднання логів усіх процесів у єдиний journal.csv
```

---

## 3. Контракт комунікації (Єдиний протокол)

### 3.1. Загальні правила фреймінгу
* **Кодування:** UTF-8 / ASCII.
* **Розділювач полів:** `;` (крапка з комою). Поля запитів/тексту ідеї **не можуть** містити `;`, `\r` або `\n`.
* **Кінець кадру:** `\n` (LF, `0x0A`).
* **Обмеження розміру:** запит `REQ` — до **512 байтів** включно з `\n`; відповідь `RES` та подія `EVT` — до **4096 байтів** включно з `\n`. Перевищення ліміту повертає `ERR;BAD_REQUEST`.
* **Потокова передача:** Оскільки TCP та анонімні канали є потоками байтів, обидві сторони використовують буферизацію вхідних даних до символу `\n` та гарантовану відправку в циклі (`send_all` / `write_all`).

### 3.2. Протокол клієнт — сервер (TCP)

* **Запит клієнта:** `REQ;<request_id>;<client_id>;<OP>[;<arg1>;...]\n`
  *(Клієнт тримає не більше 1 активного запиту на з'єднання одночасно).*
* **Відповідь сервера:** `RES;<request_id>;OK[;<data1>;...]\n` або `RES;<request_id>;ERR;<error_code>\n`
* **Асинхронна подія сервера:** `EVT;<event_type>[;<data1>;...]\n`

| Команда (`OP`) | Аргументи | Умови та правила виконання | Відповідь `OK` | Коди помилок `ERR` |
| :--- | :--- | :--- | :--- | :--- |
| **`HELLO`** | — | Перший запит після `connect`. Реєструє `<client_id>` (`A`, `B`, `C`, `L1`..`L10`). | `RES;<id>;OK;WELCOME` | `DUPLICATE` (ID вже зайнятий), `BAD_STATE` (повторний HELLO), `BAD_REQUEST` |
| **`PROBE`** | `<token>` | Пересилає `<token>` у `TallyService` через анонімний канал і повертає підтвердження без зміни стану. | `RES;<id>;OK;<token>` | `HELPER_ERROR` (помічник недоступний/тайм-аут 5 с), `BAD_REQUEST` |
| **`START`** | `<ideas_ms>;<vote_ms>` | Дозволено лише клієнту `A` у фазі `IDLE`. Тривалість кожної фази: `5000..60000` мс. Переводить у `IDEAS`. | `RES;<id>;OK;IDEAS` | `CONFLICT` (не `A`), `BAD_STATE` (сеанс вже триває), `BAD_REQUEST` (час поза `5000..60000`) |
| **`ADD`** | `<idea_id>;<text>` | Дозволено лише у фазі `IDEAS`. `<idea_id>` унікальний (1..16 симв.), `<text>` (1..80 симв.), ліміт ідей — **20**. | `RES;<id>;OK;<idea_id>` | `BAD_STATE` (не `IDEAS`), `DUPLICATE` (`idea_id` існує), `BAD_REQUEST` (формат/довжина), `BUSY` ($\ge 20$ ідей) |
| **`VOTE`** | `<idea_id>` | Дозволено лише у фазі `VOTING`. Клієнт може віддати **до 3 голосів за різні ідеї**. | `RES;<id>;OK;<idea_id>` | `BAD_STATE` (не `VOTING`), `NOT_FOUND` (немає ідеї), `DUPLICATE` (повторний голос за цю ідею), `CONFLICT` (ліміт 3 голоси) |
| **`LIST`** | — | Доступно у фазах `IDEAS`, `VOTING`, `CLOSED`. Повертає список ідей через кому: `I1:Text1,I2:Text2` (або `EMPTY`). | `RES;<id>;OK;<items>` | `BAD_STATE` (фаза `IDLE`) |
| **`RESULTS`** | — | Доступно лише у фазі `CLOSED` після отримання рейтингу від `TallyService`. | `RES;<id>;OK;<top3_csv>;<full_csv>` *(напр. `I3,I4,I1;I3=3,I4=2,I1=1,I2=1`)* | `BAD_STATE` (фаза не `CLOSED` або ще йде підрахунок), `HELPER_ERROR` (збій `TallyService`) |
| **`QUIT`** | — | Завершення сеансу клієнта, звільнення `client_id` та закриття з'єднання. | `RES;<id>;OK;BYE` | `BAD_REQUEST` |

#### Push-події (`EVT`), які сервер розсилає всім підключеним клієнтам:
* `EVT;PHASE;IDEAS` — при старті сеансу командою `START`.
* `EVT;PHASE;VOTING` — автоматично по закінченню таймера `ideas_ms`.
* `EVT;PHASE;CLOSED` — автоматично по закінченню таймера `vote_ms`.
* `EVT;RESULT_READY` — одразу після того, як `TallyService` зберіг `ranking.csv` і повернув результат серверу.

### 3.3. Протокол сервер — помічник (`BoardServer` $\leftrightarrow$ `TallyService` через Pipes)
* **Перевірка зв'язку:**  
  Сервер $\rightarrow$ Помічник: `PING;<token>\n`  
  Помічник $\rightarrow$ Сервер: `ACK;<token>\n`
* **Підрахунок рейтингу:**  
  Сервер $\rightarrow$ Помічник: `TALLY;<ideas_cnt>;<votes_cnt>;<id1>=<text1>,<id2>=<text2>;<client1>:<id1>,<client2>:<id3>\n`  
  *(Примітка: якщо ідей або голосів 0, передається `NONE`).*  
  Помічник виконує сортування: за кількістю голосів **за спаданням**, при однаковій кількості голосів — за `idea_id` **лексикографічно за зростанням** (`I1` перед `I2`). Записує `ranking.csv` та відповідає:  
  Помічник $\rightarrow$ Сервер: `RANKED;<top3_csv>;<full_csv>\n`
* **Коректне завершення:**  
  Сервер $\rightarrow$ Помічник: `SHUTDOWN\n`  
  Помічник $\rightarrow$ Сервер: `BYE\n` (після чого помічник завершує процес з кодом `0`).

### 3.4. Формат журналів (`journal.csv`) та файлу результатів (`ranking.csv`)
* **Логи процесів (`logs/server.csv`, `logs/tally.csv`, `logs/client_<id>.csv`):**
  ```csv
  timestamp_ms,pid,role,client_id,id_or_event,operation,result
  ```
* **Файл результатів (`ranking.csv`, генерує `TallyService`):**
  ```csv
  rank,idea_id,text,votes,is_top3
  1,I3,AI Code Review,3,YES
  2,I4,Auto Deploy,2,YES
  3,I1,Dark Theme,1,YES
  4,I2,Fast Search,1,NO
  SUMMARY,ideas=4,votes=7,top3=I3|I4|I1,winner=I3
  ```

---

## 4. Правила синхронізації та обробки помилок

1. **Захист стану сервера:** Стан сеансу захищається `std::mutex state_mutex`. М'ютекс **ніколи** не утримується під час мережевого введення-виведення (`send`/`recv`) або очікування відповіді від `TallyService` (`ReadFile`).
2. **Захист TCP-потоку від перемішування:** Кожне клієнтське з'єднання має власний `std::mutex write_mutex`, який блокується лише на час виклику `send_all()`, щоб відповідь `RES` та асинхронна подія `EVT` не наклалися одна на одну.
3. **Серіалізація каналу помічника:** Звернення потоків сервера до анонімних каналів `TallyService` захищаються `std::mutex pipe_mutex`.
4. **Детектування падіння помічника (Тест T6):** При `ReadFile` із каналу помічника `ERROR_BROKEN_PIPE` або `0` прочитаних байтів трактується як аварійне завершення `TallyService`. Сервер не зависає і повертає клієнтам `RES;<id>;ERR;HELPER_ERROR`.
5. **Очищення ресурсів Windows:** Усі `SOCKET` закриваються через `shutdown(s, SD_SEND)` + `closesocket(s)` + `WSACleanup()`. Усі дескриптори каналів і процесів (`HANDLE`) закриваються через `CloseHandle()`, а неуспадковувані кінці каналів на боці батька позначаються через `SetHandleInformation(..., HANDLE_FLAG_INHERIT, 0)`.

---

## 5. Збирання та запуск у Visual Studio 2022

### Збирання
1. Відкрийте `IdeaBoard.sln` у Visual Studio 2022.
2. Оберіть конфігурацію **Release | x64** (для фінального тестування продуктивності T7) або **Debug | x64** (для налагодження).
3. Натисніть **Build $\rightarrow$ Build Solution** (`Ctrl + Shift + B`).
4. Усі виконувані файли (`BoardServer.exe`, `ParticipantClient.exe`, `TallyService.exe`, `LoadTester.exe`) зберуться в папку `x64\Release\` (або `x64\Debug\`).
   *(Примітка: `BoardServer.exe` шукає `TallyService.exe` у тій самій директорії, де розташований сам виконуваний файл сервера).*

### Запуск контрольного сценарію (4 вікна термінала із папки `x64\Release\`)
1. **Вікно 1 (Сервер — автоматично запустить `TallyService.exe`):**
   ```cmd
   BoardServer.exe --port 50707
   ```
2. **Вікно 2 (Клієнт A):**
   ```cmd
   ParticipantClient.exe --port 50707 --id A
   ```
3. **Вікно 3 (Клієнт B):**
   ```cmd
   ParticipantClient.exe --port 50707 --id B
   ```
4. **Вікно 4 (Клієнт C):**
   ```cmd
   ParticipantClient.exe --port 50707 --id C
   ```

---

## 6. Команда проєкту та розподіл внеску

* **Студент 1 (Тімлід):** Архітектура Solution, спільні заголовки (`common/`), `BoardServer`, Win32 Anonymous Pipes (`tally_bridge`), синхронізація та таймер фаз.
* **Студент 2:** Клієнтський застосунок (`ParticipantClient`), багатопотокове читання `EVT`/`RES`, парсинг CLI-команд.
* **Студент 3:** Допоміжний процес (`TallyService`), обмін через `stdin`/`stdout`, алгоритм рейтингування, генерація `ranking.csv`.
* **Студент 4:** Інтеграційне тестування (T1–T6), навантажувальний клієнт (`LoadTester` T7), замір продуктивності (`GetProcessTimes`, `GetProcessMemoryInfo`), агрегація логів.
# Пользовательская документация: ngx_healthcheck

Модуль **ngx_healthcheck** (состоит из `ngx_http_healthcheck_module` и `ngx_stream_healthcheck_module`) реализует активные проверки здоровья (active health checks) для upstream-серверов в nginx (HTTP и STREAM).

Состояние peer'ов хранится в разделяемой памяти (SHM-zone), что позволяет всем worker-процессам видеть единый статус (up/down) и корректно учитывать consecutive fails/passes.

---

## Возможности модуля

- **Активные проверки здоровья** для peer'ов upstream'ов:

  - HTTP-контекст: протоколы `http`, `https`, `grpc`, `grpcs`
  - STREAM-контекст: протоколы `tcp`, `tls`, `udp`

- **Общая SHM-зона** на контекст (HTTP / STREAM) - состояние peer'ов (down-флаг, счётчики rise/fall, время следующей проверки, ownership и т.д.) разделяется между worker'ами.

- **Гибкая настройка расписания и порогов**:

  - `interval` - период между проверками
  - `jitter` - опциональная случайная добавка к interval (0 = ровный interval, как Plus)
  - `timeout` - единый таймаут probe на connect / write / read (по умолчанию `5s`)
  - `fails` - сколько подряд неудачных проверок нужно, чтобы пометить peer down
  - `passes` - сколько подряд успешных проверок нужно, чтобы вернуть peer в up
  - `mandatory` - peer при первом появлении стартует в состоянии **down** (пока не пройдёт успешные проверки)
  - `port` - порт, на который отправляется probe (может отличаться от порта upstream)
  - `uri` (только HTTP) - путь HTTP-запроса проверки

- **Блоки** `match` - декларативное описание критериев успешности ответа:

  - HTTP: `status` (коды/диапазоны, отрицание), `header` (наличие/отсутствие, = / != / \~ / !\~; отсутствие для =/!=/~/!~ = fail), `body` (= / != / \~ / !\~)
  - STREAM: `send` (что отправить) + один или несколько `expect` (= / != / \~ / !\~)
  - STREAM **без** `match`: pure TCP/TLS - success после connect; pure UDP - probe `"nginx health check"`, любой ответ -> UP

- **Несколько `health_check` на один upstream** - как в NGINX Plus: все директивы активны (в том числе в одном `location`/`server`). Peer DOWN, если не прошла хотя бы одна проверка. Полные дубликаты на тот же upstream - ошибка конфигурации.

- **Отчёт о состоянии** (`health_check_report [text|prometheus]`) - дамп того же снимка SHM-зоны в двух форматах: компактный text (диагностика, stress) и Prometheus exposition 0.0.4. В снимке: размер зоны, peers, generation, per-worker counters (checks/walks) и активность `[p]`/`[r]`, список peer'ов, `rt` последнего probe.

- **Безопасная модель ownership и ссылок** - probe'ы берут ownership peer'а, используют reference counting; peer никогда не освобождается, пока refs > 0.

- **Совместимость с upstream zone** (динамические peer'ы) - модуль умеет ходить по peer'ам как из статической, так и из shared upstream-зоны.

---

## Перечень директив

Директивы доступны в соответствующих контекстах HTTP и/или STREAM. Параметры, записываемые в виде `ключ=значение`, указываются через пробел после имени директивы (порядок не важен).

### 1. `health_check_shm`

**Контекст:** `http` (main) / `stream` (main)\
**Синтаксис:** `health_check_shm [size=размер];`

Создаёт shared-memory зону, в которой хранится состояние всех health-check peer'ов данного контекста.

Имена зон фиксированы:
- HTTP - `http_healthcheck_zone`
- STREAM - `stream_healthcheck_zone`

| Параметр | Описание | Значение по умолчанию |
| --- | --- | --- |
| `size` | Размер зоны (поддерживаются суффиксы k/m) | ~ 1m (+ небольшой запас, зависящий от generation) |

**Пример:**

```nginx
http {
    health_check_shm size=4m;
    ...
}

stream {
    health_check_shm size=4m;
    ...
}
```

Рекомендуется задавать достаточный `size`, если ожидается большое количество peer'ов.

---

### 2. `health_check`

**Контекст:**

- HTTP - `location` (обычно вместе с `proxy_pass` на upstream)
- STREAM - `server`

**Синтаксис (HTTP):**\
`health_check type=... [interval=...] [jitter=...] [timeout=...] [fails=...] [passes=...] [mandatory] [port=...] [uri=...] [keepalive_time=...] [match=имя];`

**Синтаксис (STREAM):**\
`health_check type=... upstream=имя [interval=...] [jitter=...] [timeout=...] [fails=...] [passes=...] [mandatory] [port=...] [match=имя];`

Основная директива, включающая проверки для peer'ов соответствующего upstream'а.

#### Общие параметры

| Параметр | Описание | По умолчанию | Примечания |
| --- | --- | --- | --- |
| `type` | Протокол проверки | **обязательный** | HTTP: `http` / `https` / `grpc` / `grpcs`<br>STREAM: `tcp` / `tls` / `udp` |
| `interval` | Интервал между проверками | `5s` | Поддерживается синтаксис времени nginx (`1s`, `500ms`, `2m` ...) |
| `jitter` | Случайная добавка к `interval` | `0` | При `>0`: next = interval + U[0, jitter]. При `0` (как Plus): ровный interval |
| `timeout` | Таймаут одной probe-фазы (connect, write и read) | `5s` | Одно значение на все фазы; синтаксис времени nginx |
| `fails` | Число подряд неудачных проверок -> peer **down** | `1` |  |
| `passes` | Число подряд успешных проверок -> peer **up** | `1` |  |
| `mandatory` | Флаг (без значения) | отсутствует | Новый peer стартует в состоянии **down** |
| `port` | Порт, на который идёт probe | порт peer'а из upstream | Позволяет проверять отдельный health-порт |
| `match` | Имя блока `match` | - | Если не указан: HTTP/HTTPS - 2xx/3xx; gRPC - SERVING; STREAM TCP/TLS - pure connect; STREAM UDP - `"nginx health check"` + any reply |

#### Параметры только HTTP

| Параметр | Описание | По умолчанию |
| --- | --- | --- |
| `uri` | Путь HTTP-запроса проверки | `/` |
| `keepalive_time` | Макс. возраст TCP/TLS-соединения проверки (`http`/`https`). Нет параметра = выкл. Успешный ответ с `Content-Length` паркует fd; следующая проба переиспользует его | выкл. |

#### Параметры только STREAM

| Параметр | Описание | Примечания |
| --- | --- | --- |
| `upstream` | Имя `upstream`-блока, peer'ы которого проверяются | **обязательный** |

**Особенности размещения:**

- В HTTP директива ставится в `location`, в котором есть `proxy_pass` на именованный upstream. Модуль находит этот upstream и подписывается на его peer'ы.
- В STREAM директива ставится в `server` и **обязательно** указывает `upstream=...`.
- На один upstream можно указать несколько `health_check` (в одном location/server или в разных). Каждая проверка имеет собственное расписание и пороги. Peer недоступен для трафика, если любая из проверок в DOWN.

**Pure TCP/TLS / UDP (STREAM без `match`):**

- `tcp` / `tls`: success сразу после handshake. Данные не отправляются.
- `udp`: отправляется probe `"nginx health check"`. Любой ответ в пределах `timeout` -> UP; тишина -> DOWN.
  (UDP не имеет handshake, поэтому pure-UDP без обмена данными был бы бессмысленным.)

**Примеры:**

```nginx
# HTTP
location /api {
    proxy_pass http://backend;
    health_check type=http interval=2s timeout=3s fails=3 passes=2 match=m_ok mandatory;
}

location /grpc {
    grpc_pass grpc://grpc_backend;
    health_check type=grpc interval=5s;
}

# STREAM: с match
server {
    listen 12345;
    proxy_pass backend_stream;
    health_check type=tcp interval=3s fails=2 passes=2 match=m_tcp upstream=backend_stream;
}

# STREAM: pure TCP connect-only (без match)
server {
    listen 12346;
    proxy_pass backend_stream;
    health_check type=tcp interval=5s timeout=2s upstream=backend_stream;
}

# STREAM: pure UDP (без match) - probe + any reply
server {
    listen 12347 udp;
    proxy_pass backend_udp;
    health_check type=udp interval=5s timeout=2s upstream=backend_udp;
}
```

---

### 3. `match`

**Контекст:** `http` (main) / `stream` (main)\
**Синтаксис:** `match имя { ... }`

Именованный блок критериев, на который ссылается `health_check ... match=имя`.

#### HTTP-блок `match`

Внутри блока допустимы директивы:

`status [!] код|диапазон [код|диапазон ...];`

- `200` - точный код
- `200-299` - диапазон
- `! 500-599` - отрицание (код **не** должен попадать в указанные)

Можно указать несколько значений/диапазонов. Все условия объединяются логикой "подходит хотя бы одно" (с учётом флага `!`).

`header Имя;` - заголовок должен присутствовать\
`header ! Имя;` - заголовок должен отсутствовать\
`header Имя = значение;` - заголовок должен присутствовать и значение равно (сравнение case-sensitive)\
`header Имя != значение;` - заголовок должен присутствовать и значение не равно (case-sensitive)\
`header Имя ~ regex;` - заголовок должен присутствовать и значение совпадает с regex (case-insensitive)\
`header Имя !~ regex;` - заголовок должен присутствовать и значение не совпадает с regex

Как в NGINX Plus: для `=`, `!=`, `~`, `!~` и `header Имя;` отсутствие заголовка - провал проверки. Успех при отсутствии только у `header ! Имя;`.

Имя заголовка и значения в `=` / `!=` сравниваются case-sensitive (`ngx_healthcheck_strcmp_str`). Regex (`~` / `!~`) по-прежнему case-insensitive.

`body = "строка";` - точное равенство (case-sensitive)\
`body != "строка";` - неравенство (case-sensitive)\
`body ~ regex;`\
`body !~ regex;`

Все условия внутри одного `match` должны выполниться одновременно (AND).

**Пример:**

```nginx
match m_healthy {
    status 200-299;
    header X-Health = ok;
    body ~ "ready|alive";
}
```

#### STREAM-блок `match`

`send "данные";` - что отправить peer'у. Если не задан, ничего не шлётся (сервер может говорить первым).

`expect = "строка";` - точное равенство всего ответа (case-sensitive)\
`expect != "строка";` - неравенство (case-sensitive)\
`expect ~ regex;`\
`expect !~ regex;`

Можно указать несколько `expect` - все должны выполниться.

Комбинации как в NGINX Plus:
- нет `send`, нет `expect` (или нет `match`) - TCP/TLS connect-only; UDP - дефолтный probe `"nginx health check"`
- есть `send`, нет `expect` - отправили, на тело ответа не смотрим
- нет `send`, есть `expect` - ничего не шлём, проверяем то, что прислал сервер
- есть оба - `send`, затем `expect`

Если `health_check` **без** `match`, блок не нужен: pure TCP/TLS connect-only или pure UDP probe (см. выше).

**Пример:**

```nginx
match m_tcp_ok {
    send "PING\r\n";
    expect ~ "(?i)PONG";
    expect !~ "ERROR";
}
```

---

### 4. `health_check_report`

**Контекст:**
* HTTP - `location`
* STREAM - `server`

**Синтаксис:** `health_check_report [text|prometheus];`

Без аргумента — `text`. Два location на одном `server` могут отдавать разные форматы.

Включает в данном location/server обработчик дампа SHM-зоны healthcheck.

- `text` — компактный человекочитаемый отчёт (диагностика, stress). Буфер ответа ~64 KiB, хвост может обрезаться (`... truncated`).
- `prometheus` — Prometheus exposition format 0.0.4, те же поля снимка. HTTP `Content-Type: text/plain; version=0.0.4; charset=utf-8`. Буфер до ~1 MiB; если peer-серии не влезли, в конце `report_truncated=1` и `report_peers_omitted`.

Обработчик не открывает listen и не задаёт URI: порт берётся из `listen` блока `server`, путь — из `location`.

**HTTP-статусы (только HTTP-контекст):**

| Ситуация | text | prometheus |
|---|---|---|
| GET / HEAD, зона жива | 200 | 200 |
| POST и прочие методы | 405 | 405 |
| зона не сконфигурирована / не инициализирована | 404 | 404 |
| зона повреждена (bad hash / нет timers) | 200 + diagnostic | 500 |
| зона пустая | 200, шапка и `(none)` | 200, валидный scrape, `peers 0` |

STREAM-контекст статус-кодов не имеет: тело пишется сразу после accept. Если зона сломана, prometheus на STREAM откатывается в text-диагностику, чтобы не отдать обрезанный exposition.

**Пример конфигурации (HTTP):**
```nginx
location /hc-status {
    health_check_report;
}
location /hc-metrics {
    health_check_report prometheus;
}
```

**Пример конфигурации (STREAM):**
```nginx
server {
    listen 127.0.0.1:19000;
    health_check_report;
}
server {
    listen 127.0.0.1:19001;
    health_check_report prometheus;
}
```

#### Примеры запросов

HTTP:
```bash
curl http://127.0.0.1/hc-status
curl http://127.0.0.1/hc-metrics
```

STREAM:
```bash
nc 127.0.0.1 19000
nc 127.0.0.1 19001
# отчёт приходит сразу после TCP-connect
```

#### Пример ответа

```
healthcheck shm "http_healthcheck_zone"
  size=4m used~18k free~4m peers=3/~250 buckets=128 gen=2 shm_gen=1 workers=4
  w0:1842/12[p] w1:1799/12[r] w2:1811/11 w3:1805/12[p]

peers:
  127.0.0.1:18101 up=u_h01 hc=0 free down=0 refs=1 int=1000 jit=0 f=0/1 p=1/1 rt=12
  127.0.0.1:18102 up=u_h02 hc=0 checking(12345) down=1 refs=2 int=1000 jit=0 f=1/1 p=0/1 rt=23
  127.0.0.1:18211 up=u_p01 hc=1 free down=0 refs=1 int=2000 jit=500 f=0/3 p=2/2 rt=-
  ...
```

#### Поля шапки

| Поле | Описание |
|------|----------|
| `size` / `used~` / `free~` | размер зоны и оценка занятости (компактно: `64m`, `18k`, ...) |
| `peers=N/~M` | текущее число peer'ов / оценка вместимости |
| `buckets` | число bucket'ов hash-таблицы |
| `gen` | поколение reconcile (количествео синхронизаций peers) |
| `shm_gen` | количство nginx reload |
| `workers` | число worker-процессов |
| `wN:Ci/Wi` | для worker N: **Ci** - сколько probe'ов он стартовал, **Wi** - сколько reconcile-walk'ов выполнил |
| `[p]` | worker сейчас ведёт probe (есть ownership хотя бы одного peer) |
| `[r]` | worker сейчас выполняет reconcile/walk |
| *(без метки)* | worker idle |

#### Поля строки peer'а

| Поле | Описание |
|------|----------|
| `up=` | имя upstream |
| `hc=` | индекс `health_check` на этом upstream (`hc_id`, с нуля) |
| `free` / `checking(PID)` | свободен или проверяется worker'ом с данным PID |
| `down=0\|1` | 0 = up, 1 = down |
| `refs` | число активных strong-ссылок |
| `int` / `jit` | interval / jitter (msec) |
| `f=cur/thr` | consecutive fails / порог `fails` |
| `p=cur/thr` | consecutive passes / порог `passes` |
| `rt=` | msec последнего **завершённого** probe: от сборки запроса (в т.ч. пустого у connect-only) до полного ответа или ошибки. `-` если ни один probe ещё не завершился. Не обновляется, если probe не стартовал. Пока probe в полёте — предыдущий sample |

#### Prometheus

Те же поля снимка, имена метрик стабильны. Label'ы зоны: `zone`. Label'ы peer: `zone`, `upstream`, `peer`, `hc_id`. Label'ы worker: `zone`, `worker`.

Пример (фрагмент):

```
# HELP nginx_healthcheck_peers Number of peer objects in the zone
# TYPE nginx_healthcheck_peers gauge
nginx_healthcheck_peers{zone="http_healthcheck_zone"} 3
# TYPE nginx_healthcheck_peer_down gauge
nginx_healthcheck_peer_down{zone="http_healthcheck_zone",upstream="u_h01",peer="127.0.0.1:18101",hc_id="0"} 0
# TYPE nginx_healthcheck_peer_rt_milliseconds gauge
nginx_healthcheck_peer_rt_milliseconds{zone="http_healthcheck_zone",upstream="u_h01",peer="127.0.0.1:18101",hc_id="0"} 12
```

| Метрика | Тип | Что это в text |
|---|---|---|
| `nginx_healthcheck_shm_size_bytes` | gauge | `size` (байты, не `4m`) |
| `nginx_healthcheck_shm_used_bytes` | gauge | `used~` |
| `nginx_healthcheck_shm_free_bytes` | gauge | `free~` |
| `nginx_healthcheck_peers` | gauge | `peers=N` |
| `nginx_healthcheck_peers_capacity` | gauge | `~M` |
| `nginx_healthcheck_hash_buckets` | gauge | `buckets` |
| `nginx_healthcheck_generation` | gauge | `gen` |
| `nginx_healthcheck_shm_generation` | gauge | `shm_gen` |
| `nginx_healthcheck_workers` | gauge | `workers` |
| `nginx_healthcheck_worker_checks_total` | counter | `Ci` в `wN:Ci/Wi` |
| `nginx_healthcheck_worker_walks_total` | counter | `Wi` |
| `nginx_healthcheck_worker_probing` | gauge | `[p]` |
| `nginx_healthcheck_worker_reconciling` | gauge | `[r]` |
| `nginx_healthcheck_worker_pid` | gauge | pid слота |
| `nginx_healthcheck_peer_down` | gauge | `down=` |
| `nginx_healthcheck_peer_checking` | gauge | 1 при `checking(...)` |
| `nginx_healthcheck_peer_owner_pid` | gauge | PID из `checking`, иначе 0 |
| `nginx_healthcheck_peer_refs` | gauge | `refs` |
| `nginx_healthcheck_peer_interval_milliseconds` | gauge | `int` |
| `nginx_healthcheck_peer_jitter_milliseconds` | gauge | `jit` |
| `nginx_healthcheck_peer_fall` / `peer_fails` | gauge | `f=cur/thr` |
| `nginx_healthcheck_peer_rise` / `peer_passes` | gauge | `p=cur/thr` |
| `nginx_healthcheck_peer_rt_milliseconds` | gauge | `rt=` (series нет, пока `rt=-`) |
| `nginx_healthcheck_report_truncated` | gauge | 1, если peer-серии обрезаны |
| `nginx_healthcheck_report_peers_omitted` | gauge | сколько объектов не попало в scrape |

`used` / `free` — оценка по модели стоимости, не `slab.used`. Два подряд scrape (text и Prom) — два разных снимка: `checking` и `rt` могут разъехаться на один probe.

---

### 5. `health_check_stress` (опционально)

**Контекст:** `http` (main) / `stream` (main)
**Доступность:** только при сборке с `-DNGX_HEALTHCHECK_STRESS`

**Синтаксис:** `health_check_stress [peers=N] [delay=время] [overlap=0..100] [interval=время];`

Включает stress-режим: вместо реальных probe'ов модуль генерирует большое количество фиктивных peer'ов (127.0.0.x) и имитирует цикл проверок. Используется для нагрузочного тестирования SHM, reference counting, ownership и т.п.

| Имя        | Тип    | Значение по умолчанию | Описание |
|------------|--------|-----------------------|----------|
| `peers`    | число  | -                     | Сколько peer'ов создавать на каждый walk (рекомендуется десятки-тысячи) |
| `delay`    | время  | -                     | Длительность "stub"-таймера вместо реального probe |
| `overlap`  | число  | -                     | Процент peer'ов, которые пересекаются с предыдущим батчем (диапазон 0...100) |
| `interval` | время  | -                     | Интервал, записываемый в peer |

В stress-режиме реальные сетевые проверки отключены.

---

## Сборка

Файл `config` - addon-скрипт nginx (`--add-module` / `--add-dynamic-module`). Режим задаётся **до** `./configure`.

| Переменная | Значения | По умолчанию |
| --- | --- | --- |
| `NGX_HEALTHCHECK_DEBUG` | `1` / `yes` / `on` / `true` | выкл. (production) |

Пустое значение, `0`, `no`, `off`, `false` - production. `--with-debug` nginx (отладочный лог) от этого переключателя не зависит.

Флаги дописываются в `CFLAGS` / `NGX_CC_OPT` / `NGX_LD_OPT`: у stock nginx нет per-addon CFLAGS, и для ASan/UBSan нужно инструментировать весь бинарник.

**Production:** `-O2 -Wall -Wextra -Werror`, `_FORTIFY_SOURCE=2`, `-fstack-protector-strong`, RELRO/NOW; для статической сборки ещё `-fPIE` / `-pie` (на `.so` не ставятся).

**Debug:** `-O0 -g3 -fno-omit-frame-pointer -DNGX_HEALTHCHECK_DEBUG=1`, ASan+UBSan; `-fanalyzer` только если компилятор - gcc.

```sh
# production
./configure --with-stream --add-module=/path/to/ngx_healthcheck

# debug + ASan/UBSan
NGX_HEALTHCHECK_DEBUG=1 ./configure \
    --with-debug --with-stream --add-module=/path/to/ngx_healthcheck
```

Если ASan валит feature-тест `./configure`: `ASAN_OPTIONS=detect_leaks=0:abort_on_error=0`. На запуске утечки на exit у nginx нормальны: `ASAN_OPTIONS=detect_leaks=0:abort_on_error=1`. CI (`tests/test-ci-hc.sh`) при `detect_leaks=1` отбрасывает LSan cycle-pool (`ngx_palloc` из `ngx_init_cycle` / `ngx_conf_parse`, в том числе массивы `match`/`health_check`) и не зовёт `dump_nginx_crash`, если suite сам по себе прошёл. Нужны `libasan`/`libubsan` (или runtime clang).

После смены режима - `make clean` и заново `./configure`. `-Werror` действует на весь nginx, собранный этим configure.

---

## Limitations

Известные ограничения модуля. Это не баги конфигурации, а текущие границы дизайна.

### Конфигурация и модель проверок

- **Несколько `health_check` на один upstream** работают независимо (отдельный SHM-объект на пару peer×директива, ключ `(upstream, sockaddr, hc_id)`). Агрегация для балансировщика - OR. Идентичные директивы на тот же upstream отвергаются при загрузке конфига.

- **На каждом reload создаётся новая SHM-зона** (размер зоны зависит от generation).
  Состояние peer'ов (down, rise/fall) после reload не сохраняется - все peer'ы стартуют заново (с учётом `mandatory`).

### Probe / протоколы

- **TLS на стороне probe базовый.**
  Используется `SSL_VERIFY_NONE`, нет client certificate, нет настройки CA / verify depth / cipher suite специально для healthcheck. Для mutual TLS или строгой проверки сертификата бэкенда модуль пока не подходит.

- **gRPC - минимальный клиент, не полный HTTP/2 стек.**
  Разбираются фреймы DATA/HEADERS на stream 1, protobuf `HealthCheckResponse.status`, опционально literal `grpc-status` в trailers.
  Не поддерживаются: compressed DATA, CONTINUATION, полноценный HPACK, SETTINGS ACK на read-path, произвольный service/method (зашит `grpc.health.v1.Health/Check`).

- **Обычный HTTP healthcheck - только HTTP/1.1.**
  HTTP/2 используется лишь в gRPC-пути.

- **`keepalive_time` — HTTP/1.1 keep-alive только для `type=http|https`.**
  Соединение паркуется после успешного ответа с `Content-Length` и переиспользуется следующей пробой того же worker'а, пока не истечёт `keepalive_time`. Мёртвый reuse один раз тихо переоткрывается в той же пробе. Chunked и ответы без CL / с `Connection: close` не паркуются. Пул процесс-локальный, на reload сносится.

- **Pure UDP (без `match`)** шлёт `"nginx health check"` и ждёт любой ответ в пределах `timeout`.
  Тишина или закрытый порт -> DOWN. Это не проверка "порт слушает" в смысле TCP handshake: без ответа приложения UDP остаётся DOWN.

- **Размер ответа ограничен ~256 KiB.**
  Более крупные ответы приводят к ошибке probe.

### Concurrency / SHM

- **Зависший или очень долгий probe держит peer.**
  Ownership снимается принудительно только если worker мёртв (`kill(pid,0) -> ESRCH`).
  Живой worker с "залипшим" probe продолжает держать peer: другие worker'ы его не проверяют, пока probe не завершится или процесс не умрёт.
  Это сознательный компромисс ради отсутствия use-after-free.

- **Pure lookup refs никогда не force-clear'ятся.**
  Если процесс взял `lookup`/`add_peer` и умер, не сделав `peer_release`, peer может остаться с `refs > 0` до пересоздания зоны. При короткоживущих pure-ref (как в `is_peer_down`) на практике не проявляется.

- **Нехватка slab-памяти на timer-node.**
  Peer может временно остаться без таймера; восстановление - на следующем reconcile.

- **Буфер text-отчёта ~64 KiB.**
  При очень большом числе peer'ов список обрезается (`... truncated`).
- **Буфер prometheus-отчёта до ~1 MiB** (растёт с числом peer'ов, не меньше 64 KiB).
  Обрезка не ломает exposition: оставшиеся peer-серии просто не выводятся, в конце `nginx_healthcheck_report_truncated` / `report_peers_omitted`.

### Прочее

- **Нет отдельной интеграции с passive `max_fails`.**
  Модуль отдаёт active-статус через `is_peer_down`; политику смешивания с passive-логикой upstream задаёт сам nginx/конфиг.

- **Unix/abstract sockets** формально поддерживаются через `sockaddr`+`socklen`, но отдельно не выверялись на всех edge-case'ах abstract-имён.

---

## Система тестов

В репозитории есть готовый набор сценариев для проверки модуля end-to-end.

### Состав

| Файл | Назначение |
|------|------------|
| `test-run-hc.sh` | Основной runner: поднимает backend + nginx, прогоняет сценарии, проверяет UP/DOWN |
| `test-nginx-hc.conf` | Конфиг nginx со всеми сценариями (HTTP + STREAM) |
| `test-back-server-hc.conf` | Конфиг backend-сервера (какие ответы отдавать на каких портах) |
| `back-server.py` | Универсальный backend (HTTP/HTTPS/gRPC/TCP/TLS/UDP), управляемый через control API |

### Что покрывается

Сценарии сгруппированы по префиксам:

| Префикс | Что проверяется |
|---------|-----------------|
| **H** | HTTP match: status (код/диапазон/отрицание), header (= / != / ~ / !~ / present / absent; отсутствие для =/!=/~/!~/present -> DOWN), body |
| **G** | gRPC / gRPCS health probes (статус SERVING) |
| **S** | STREAM match: tcp / tls / udp, `send` + `expect` (= / != / ~ / !~) |
| **M** | флаг `mandatory` (peer стартует down) |
| **P** | параметр `port=` (probe идёт на отдельный порт) |
| **F** | `fails=` - consecutive failures перед переходом в down |
| **R** | `passes=` - consecutive successes перед переходом в up |
| **U** | параметр `uri=` |
| **D** | динамическая смена ответа backend'а mid-test (через control API) |
| **C** | недоступный peer (connect fail -> down) |
| **MP** | multi-peer upstream (один up, один down) |
| **I** | `interval=` (значение в отчёте + относительная частота probe'ов) |
| **J** | `jitter=` (значение видно в SHM-отчёте) |
| **CO** | pure TCP/UDP (без `match`): TCP open/closed; UDP probe+reply / silence |
| **T** | `timeout=` (единый таймаут probe; smoke - peer остаётся UP) |
| **X** | multi-HC: X01–X04 плюс X05 mandatory на 2-й; X06 разные interval; X07 HTTP+gRPC; X08 keepalive uri; X09 STREAM fail-any; X10 дубликат |
| **K** | `keepalive_time=` для HTTP/HTTPS: reuse (мало accept/handshake при многих request), close-path без флага, сервер `Connection: close` |

Проверки идут двумя способами:
* через клиентский запрос к location/server (curl / nc) - ожидается 2xx или 502/503;
* напрямую по SHM-отчёту (`health_check_report`) - поле `down=0|1`.

Runner также следит за живостью nginx (master/worker) и немедленно прерывает прогон при падении.

### Как запускать

Исходники модуля - `module/`, сценарии и раннеры - `tests/`.
Оркестратор сборки и прогонов - `tests/test-ci-hc.sh` (`./test-ci-hc.sh -h`).

Требования: `python3`, `curl`, `nc`, дерево исходников nginx (`auto/configure`), компилятор с libasan/libubsan/libtsan при сборке asan/tsan.

Четыре режима сборки: `release`, `debug`, `asan`, `tsan`.
На gcc в `debug` / `asan` / `tsan` после `configure` в Makefile добавляется `-fanalyzer` только на `ngx_healthcheck_*.o` (не на ядро nginx; не в `release`; clang пропускается).
Два режима запуска на уже собранный `--build-nginx`: `conformance` (сценарии `test-run-hc.sh` + `test-*.conf`) и `stress` (`nginx.stress.conf` как есть).
В `release` нет `NGX_HEALTHCHECK_STRESS` - доступен только conformance.

```bash
cd tests
chmod +x test-run-hc.sh test-ci-hc.sh

# --- сборка (четыре варианта) ---
./test-ci-hc.sh build release --build-nginx ../../build.ci/release --src-nginx ../../nginx-vanilla
./test-ci-hc.sh build debug   --build-nginx ../../build.ci/debug   --src-nginx ../../nginx-vanilla
./test-ci-hc.sh build asan    --build-nginx ../../build.ci/asan    --src-nginx ../../nginx-vanilla
./test-ci-hc.sh build tsan    --build-nginx ../../build.ci/tsan    --src-nginx ../../nginx-vanilla

# --- запуск: conformance | stress ---
./test-ci-hc.sh run conformance --build-nginx ../../build.ci/release
# ./test-ci-hc.sh run stress --build-nginx ../../build.ci/release   # нельзя: нет STRESS

./test-ci-hc.sh run conformance --build-nginx ../../build.ci/debug
./test-ci-hc.sh run stress      --build-nginx ../../build.ci/debug

./test-ci-hc.sh run conformance --build-nginx ../../build.ci/asan
./test-ci-hc.sh run stress      --build-nginx ../../build.ci/asan

# TSan: на хосте временно выключить ASLR, иначе
# FATAL: ThreadSanitizer: unexpected memory mapping
sudo sysctl -w kernel.randomize_va_space=0
./test-ci-hc.sh run conformance --build-nginx ../../build.ci/tsan
./test-ci-hc.sh run stress      --build-nginx ../../build.ci/tsan
sudo sysctl -w kernel.randomize_va_space=2

# conformance без оркестратора
NGINX_BIN=../../build.ci/release/nginx ./test-run-hc.sh
```

`run stress` на `release` завершится ошибкой (нет stress-кода). `--mode` на `run` не обязателен: читается `--build-nginx/BUILD_MODE`.

Полезные переменные окружения:

| Переменная | По умолчанию | Описание |
|------------|--------------|----------|
| `NGINX_BIN` | `nginx` | Путь к бинарнику nginx |
| `NGINX_PREFIX` | каталог `NGINX_BIN` | Префикс `-p` (от него ищутся `load_module` и логи) |
| `WAIT_SEC` | `5` | Пауза после старта nginx, пока health-check'и успеют отработать |
| `BACK_SERVER_QUIET` | `1` | `0` - показывать stdout/stderr backend'а |

В конце выводится сводка вида `Results: N passed, M failed`. При любом fail скрипт завершается с кодом 1.

> **Сборка:** после изменений в `ngx_healthcheck_conf.h` (новые поля в структурах HC, например `timeout`) нужна **полная** пересборка обоих модулей. Иначе возможны смещения полей (`mandatory`, `passes`, ...) и ложные падения тестов вроде M01.

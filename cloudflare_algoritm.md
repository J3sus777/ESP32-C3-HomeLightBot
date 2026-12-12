# Бот Cloudflare для HomeLightBot (Cloudflare Workers)

Плата раз на 5 хв надсилає пінг скрипту на Cloudflare. Якщо пінгу немає **60 хв**, скрипт надсилає
сповіщення в Telegram (окремим ботом) власнику і, якщо задано, в групу. Коли пінг відновиться — ще одне
сповіщення з тривалістю обриву.

Сповіщення надсилає Cloudflare, тому воно приходить саме тоді, коли сама плата нічого надіслати не може:
немає інтернету, живлення роутера чи плати.

```
Плата ──(раз на 5 хв)──► https://webhookhomelightbot.<піддомен>.workers.dev/ping?key=СЕКРЕТ
                                │  записує час останнього пінгу в KV-сховище
Cloudflare Cron (раз на 5 хв) ──┤  перевіряє: пінгу немає ≥ 60 хв?
                                └─► так → «⚠️ Зв'язок з HomeLightBot втрачено» (власнику і в групу)
Пінг знову прийшов ─────────────► «🟢 Зв'язок відновлено, не було на зв'язку 2 год. 15 хв.»
```

> Кроки 0–7 налаштовують і перевіряють сторону Cloudflare, [крок 8](#крок-8-пінг-із-плати) — плату
> (веб-інтерфейс, вкладка «Налаштування синхронізації», картка «Налаштування Cloudflare»).

## Безкоштовні ліміти

| Сервіс | Безкоштовно | Наше використання (пінг раз на 5 хв) |
|---|---|---|
| Workers | 100 000 запитів на добу | ~576 (288 пінгів + 288 запусків Cron) |
| KV — читання | 100 000 на добу | ~1 000 |
| KV — записи | **1 000 на добу** | ~288 — тому пінгувати **не частіше раз на 2 хв** |
| Cron Triggers | доступні | 1 |

Банківська картка і власний домен не потрібні. Ліміти можуть змінитися — актуальні на сторінці тарифів
Cloudflare.

---

## Крок 0. Telegram-бот для сповіщень

1. У @BotFather створіть окремого бота (`/newbot`) і збережіть його **токен**.
2. **Власник:** відкрийте нового бота і натисніть **Start** (`/start`) — Telegram не дозволяє ботові
   першим писати людині.
3. **Група (необов'язково):** додайте нового бота в групу (Учасники → Додати). Адміністратором робити не
   потрібно.
4. **Chat ID** власника і **Group ID** групи (`-100…`) — ті самі, що на платі (веб-інтерфейс, вкладка
   «Налаштування синхронізації»): ID не залежать від бота.

## Крок 1. Акаунт Cloudflare

1. Зареєструйтеся на `dash.cloudflare.com` (email + пароль).
2. Ліворуч — **Workers & Pages**. При першому вході Cloudflare запропонує вибрати безкоштовний піддомен
   `<щось>.workers.dev`.

## Крок 2. Сховище KV

1. **Storage & Databases → Workers KV → Create**
2. Назва: `WebHook_HomeLightBot` → **Create**.

## Крок 3. Worker і код

1. **Compute → Workers & Pages → Create → Create Worker** (шаблон «Hello World»).
2. Назва: `webhookhomelightbot` → **Deploy**. Адреса Worker'а:
   `https://webhookhomelightbot.<піддомен>.workers.dev` (видно на сторінці Worker'а, поле *Domains & Routes*
   / *Visit*).
3. **Edit code** → видаліть усе, вставте код нижче → **Deploy**.

```js
// HomeLightBot watchdog: плата пінгує /ping; якщо пінгу немає TIMEOUT_MIN хвилин — сповіщення в Telegram
// власнику (CHAT_ID) і, якщо задано, в групу (GROUP_ID).
// Діагностика: /diag — що налаштовано (без секретів); /test?key=… — тестове повідомлення в Telegram.
export default {
  async fetch(req, env) {
    const url = new URL(req.url);

    // 1. Діагностика налаштувань — без ключа, секретів не показує
    if (url.pathname === '/diag') {
      const last = env.KV ? Number(await env.KV.get('last_ping') || 0) : 0;
      return json({
        PING_KEY: env.PING_KEY ? `задано, ${String(env.PING_KEY).trim().length} символів` : 'НЕ ЗАДАНО',
        PING_KEY_ok_chars: env.PING_KEY ? /^[A-Za-z0-9]+$/.test(String(env.PING_KEY).trim()) : null,
        TG_TOKEN: env.TG_TOKEN ? 'задано' : 'НЕ ЗАДАНО',
        CHAT_ID: env.CHAT_ID || 'НЕ ЗАДАНО',
        GROUP_ID: env.GROUP_ID || '(не задано — лише власнику)',
        TIMEOUT_MIN: Number(env.TIMEOUT_MIN || 60),
        KV: env.KV ? 'підключено' : 'НЕ ПІДКЛЮЧЕНО (Bindings → KV namespace, Variable name = KV)',
        last_ping: last ? fmt(last) : 'ще не було',
        down: env.KV ? !!(await env.KV.get('down')) : null,
      });
    }

    if (url.pathname !== '/ping' && url.pathname !== '/test') return new Response('Not found', { status: 404 });

    // 2. Перевірка ключа (пробіли й переноси по краях ігноруються)
    const expected = String(env.PING_KEY || '').trim();
    const got = String(url.searchParams.get('key') || '').trim();
    if (!expected) return new Response('Forbidden: PING_KEY не задано (Settings → Variables and Secrets, потім Deploy)', { status: 403 });
    if (got !== expected)
      return new Response(`Forbidden: неправильний ключ (отримано ${got.length} символів, очікується ${expected.length}). ` +
        'Ключ — лише латинські літери й цифри, без < > і пробілів.', { status: 403 });

    // 3. Тест зв'язку з Telegram: надсилає повідомлення і показує відповідь Telegram
    if (url.pathname === '/test') {
      const text = `✅ Тест бота Cloudflare HomeLightBot\n🕐 ${fmt(Date.now())}`;
      const owner = await send(env, env.CHAT_ID, text);
      const group = env.GROUP_ID ? await send(env, env.GROUP_ID, text) : '(GROUP_ID не задано)';
      return json({ owner, group });
    }

    // 4. Пінг від плати
    if (!env.KV) return new Response('KV не підключено: Settings → Bindings → KV namespace, Variable name = KV', { status: 500 });
    const now = Date.now();
    const prev = Number(await env.KV.get('last_ping') || 0);
    await env.KV.put('last_ping', String(now));
    if (await env.KV.get('down')) {
      const r = await notify(env,
        `🟢 Зв'язок з HomeLightBot відновлено\n\n` +
        `⏱ Не було на зв'язку: ${dur(now - prev)}\n` +
        `🕐 Останній пінг перед обривом: ${fmt(prev)}`);
      if (r) await env.KV.delete('down');
    }
    return new Response('ok');
  },

  // Cron: перевірка, чи давно був пінг
  async scheduled(event, env, ctx) {
    if (!env.KV) return;
    const last = Number(await env.KV.get('last_ping') || 0);
    if (!last) return;                                   // плата ще жодного разу не пінгувала
    const timeoutMs = Number(env.TIMEOUT_MIN || 60) * 60000;
    if (Date.now() - last < timeoutMs) return;
    if (await env.KV.get('down')) return;                // уже повідомили
    const ok = await notify(env,
      `⚠️ Зв'язок з HomeLightBot втрачено\n\n` +
      `📵 Плата не виходить на зв'язок вже ${dur(Date.now() - last)}\n` +
      `🕐 Останній пінг: ${fmt(last)}\n\n` +
      `Можливо, немає інтернету або відсутнє живлення роутера чи плати.`);
    if (ok) await env.KV.put('down', String(Date.now())); // власник не отримав — спробуємо в наступному Cron
  },
};

// Власнику і (якщо задано) в групу; true — якщо власник отримав. Помилка з групою не блокує власника.
async function notify(env, text) {
  const owner = await send(env, env.CHAT_ID, text);
  if (env.GROUP_ID) await send(env, env.GROUP_ID, text);
  return owner === 'ok';
}

// 'ok' або текст помилки від Telegram
async function send(env, chatId, text) {
  if (!env.TG_TOKEN) return 'TG_TOKEN не задано';
  if (!chatId) return 'chat_id не задано';
  try {
    const r = await fetch(`https://api.telegram.org/bot${String(env.TG_TOKEN).trim()}/sendMessage`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ chat_id: String(chatId).trim(), text }),
    });
    if (r.ok) return 'ok';
    const body = await r.text();
    console.log(`Telegram ${chatId}: HTTP ${r.status} ${body}`);
    return `HTTP ${r.status}: ${body}`;
  } catch (e) {
    console.log(`Telegram ${chatId}: ${e}`);
    return String(e);
  }
}

function json(o) {
  return new Response(JSON.stringify(o, null, 2), { headers: { 'Content-Type': 'application/json; charset=utf-8' } });
}

function fmt(ms) {
  return new Date(ms).toLocaleString('uk-UA', { timeZone: 'Europe/Kyiv' });
}

function dur(ms) {
  const m = Math.floor(ms / 60000), d = Math.floor(m / 1440), h = Math.floor((m % 1440) / 60);
  return (d ? `${d} д. ` : '') + (d || h ? `${h} год. ` : '') + `${m % 60} хв.`;
}
```

## Крок 4. Прив'язати сховище KV

Worker `webhookhomelightbot` → **Settings → Bindings → Add → KV namespace**:
*Variable name* **`KV`**, namespace **`WebHook_HomeLightBot`** → **Save**.

> ⚠️ *Variable name* — саме **`KV`** (великими літерами), а не назва сховища: код звертається до нього як
> `env.KV`. Назва сховища (`WebHook_HomeLightBot`) вибирається у списку *KV namespace*. Якщо змінна
> називатиметься інакше, пінг відповідатиме помилкою 500 (`Cannot read properties of undefined`).

## Крок 5. Змінні

Worker → **Settings → Variables and Secrets → Add**:

| Назва | Тип | Значення | Обов'язково |
|---|---|---|---|
| `TG_TOKEN` | **Secret** | токен **нового** бота від @BotFather | так |
| `CHAT_ID` | **Secret** | Chat ID власника | так |
| `GROUP_ID` | **Secret** | Group ID групи (`-100…`) | ні — без неї сповіщення лише власнику |
| `PING_KEY` | **Secret** | довгий випадковий рядок, **лише латинські літери й цифри** (`A–Z a–z 0–9`), 32 символи — без нього чужі могли б «пінгувати» замість плати | так |
| `TIMEOUT_MIN` | Text | `60` — через скільки хвилин без пінгу сповіщати | ні (типово 60) |

> ⚠️ **У `PING_KEY` — жодних спецсимволів** (`+ & # % ? / =`, пробілів, кирилиці). Ключ передається в
> адресі (`?key=…`), а там `+` перетворюється на пробіл, а все після `&` чи `#` відкидається — і Worker
> відповідає `Forbidden`, хоча ключ «правильний». Приклад придатного ключа: `k7Qm2xR9vT4nB8wL3pZ6cY1hJ5dF0sGa`
> (не використовуйте цей — згенеруйте свій, наприклад менеджером паролів, вимкнувши символи).

Тип **Secret** — значення зашифроване, після збереження його не видно навіть вам. Після **Add** натисніть
**Deploy** — без цього Worker працює з попередньою версією, де змінних ще немає.

## Крок 6. Розклад перевірки (Cron)

Worker → **Settings → Trigger Events → Add → Cron Triggers** → `*/5 * * * *` (кожні 5 хв) → **Add**.

## Крок 7. Перевірка

Нижче `<PING_KEY>` — ваш ключ **без** кутових дужок: `…/ping?key=k7Qm2x…`.

1. `https://webhookhomelightbot.<піддомен>.workers.dev/diag` — що Worker бачить (див.
   [Діагностика](#діагностика)); усе має бути «задано» / «підключено», `PING_KEY_ok_chars: true`.
2. `…/test?key=<PING_KEY>` — тестове повідомлення «✅ Тест бота Cloudflare HomeLightBot» власнику і в групу;
   у браузері — `{ "owner": "ok", "group": "ok" }`.
3. `…/ping?key=<PING_KEY>` — має бути **`ok`**.
4. Тимчасово поставте `TIMEOUT_MIN` = `2` і зачекайте 5–10 хв, нічого не відкриваючи — має прийти
   «⚠️ Зв'язок з HomeLightBot втрачено» **власнику і в групу**.
5. Ще раз відкрийте посилання з пункту 3 — обом прийде «🟢 Зв'язок відновлено».
6. Поверніть `TIMEOUT_MIN` = `60`.

## Діагностика

| Адреса | Ключ | Що робить |
|---|---|---|
| `/diag` | не потрібен | показує, чи задані змінні й чи підключено KV, довжину ключа і чи він лише з літер і цифр, час останнього пінгу. **Значень секретів не показує** |
| `/test?key=…` | потрібен | надсилає тестове повідомлення власнику і в групу, у браузері — відповідь Telegram для кожного |
| `/ping?key=…` | потрібен | пінг (те, що робитиме плата) |

**`Forbidden`** — текст після нього пояснює причину:

| Відповідь | Причина і що робити |
|---|---|
| `PING_KEY не задано` | змінна не збережена або не задеплоєна, або назва не точно `PING_KEY` → Add, потім **Deploy** |
| `неправильний ключ (отримано 0 символів…)` | у адресі немає `?key=` |
| `неправильний ключ (отримано N, очікується M)` | ключ у адресі й у Secret різний. Найчастіше — **спецсимволи в ключі** (`+ & # %` …): задайте новий лише з літер і цифр |
| `/diag` → `PING_KEY_ok_chars: false` | у ключі є спецсимволи — замініть його |

**Помилки Telegram** (у відповіді `/test` або у Worker → **Logs**, рядки `Telegram …: HTTP …`):

| Помилка | Причина |
|---|---|
| `HTTP 401: Unauthorized` | неправильний `TG_TOKEN` |
| `HTTP 403: … bot was blocked by the user` / `HTTP 400: … chat not found` для власника | не натиснули **Start** у новому боті або неправильний `CHAT_ID` |
| `HTTP 400: … chat not found` / `bot is not a member` для групи | бота не додали в групу або неправильний `GROUP_ID` |

Помилка з групою не заважає сповіщенню власнику і не викликає повторів.

**`KV не підключено`** (помилка 500 на `/ping`) — Settings → Bindings → KV namespace, *Variable name* = `KV`.

## Крок 8. Пінг із плати

Плата має раз на 5 хв робити HTTPS-запит:

```
GET https://webhookhomelightbot.<піддомен>.workers.dev/ping?key=<PING_KEY>
```

Налаштування на платі:

1. Веб-інтерфейс плати → вкладка **«Налаштування синхронізації»** → картка **«Налаштування Cloudflare»**:
   - **Адреса Worker'а:** `https://webhookhomelightbot.<піддомен>.workers.dev` (`/ping` плата додасть сама);
   - **Ключ (PING_KEY):** той самий, що у Worker'і;
   - **Зберегти**. Перший пінг — за кілька секунд.

   Або в Serial Monitor: `ping_set https://webhookhomelightbot.<піддомен>.workers.dev КЛЮЧ`.
2. Перевірка: кнопка **«Перевірити зв'язок зараз»** (команда `ping`) — за кілька секунд під кнопками
   з'явиться «Зв'язок з Cloudflare: останній успішний о ГГ:ХХ». У `/status` у Telegram — «🛡 Синхронізація
   з Cloudflare: налаштовано, остання відповідь о ГГ:ХХ». На вкладці «Стан» → «Пристрій»: «Синхронізація
   з Cloudflare — налаштовано».
3. У Worker'і `/diag` → `last_ping` — час останнього пінгу від плати.

Якщо стан — `немає з'єднання з Worker'ом`, а з телефона/ПК адреса відкривається: перевірте, чи відкривається
вона **з тієї самої Wi-Fi мережі, що й плата** (телефон підключіть до неї). Деякі роутери, гостьові / IoT-мережі
або провайдери не пропускають з'єднання з адресами Cloudflare (104.16.x.x – 104.31.x.x). Журнал плати покаже
адресу, до якої вона намагалася під'єднатися: `ping: DNS: … -> …`. Інші помилки — див. README, розділ
«Бот Cloudflare».

## Як це поводиться в різних ситуаціях

| Ситуація | Що буде |
|---|---|
| Зникло світло, роутер вимкнувся, плата на акумуляторі | плата сама повідомити не може → через 60 хв сповіщення від Cloudflare |
| Пропав інтернет у провайдера | те саме — сповіщення через 60 хв |
| Плата зависла або вимкнулася | те саме |
| Зв'язок повернувся | «🟢 Зв'язок відновлено» з тривалістю обриву; плата окремо надішле свої відкладені сповіщення |
| Обрив коротший за 60 хв | Cloudflare нічого не надсилає |
| Плата на зв'язку з Telegram, але не може достукатися до Cloudflare | через 15 хв плата сама надішле «⚠️ Немає зв'язку з Cloudflare» (а Worker через годину — хибне «Зв'язок втрачено») |
| Telegram тимчасово недоступний для Cloudflare | сповіщення повториться в наступному запуску Cron (через 5 хв) |

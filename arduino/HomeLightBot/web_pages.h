// Згенеровано web_src/gen_pages.py з web_src/*.html — не редагувати вручну
#pragma once

// app.html
static const char kAppHtml[] = R"HLBPAGE(<!DOCTYPE html>
<html lang="uk">
<head>
<meta name="theme-color" content="#0a3f84">
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>HomeLightBot</title>
<style>
:root{color-scheme:dark}
body{font-family:system-ui,-apple-system,sans-serif;background:#0f141a;margin:0;color:#e6e9ee}
a{color:#5ea8ff}
.header{background:#0a3f84;color:#fff;padding:22px 20px 0;text-align:center;border-bottom:4px solid #FFD700}
.header h2{margin:0;font-size:22px}
nav{display:flex;justify-content:center;gap:4px;margin-top:16px;flex-wrap:wrap}
nav button{background:transparent;color:#fff;border:none;padding:10px 14px;font-size:14px;font-weight:600;cursor:pointer;border-radius:8px 8px 0 0;opacity:.75}
nav button.on{background:#0f141a;color:#5ea8ff;opacity:1}
.content{padding:20px;max-width:520px;margin:0 auto;box-sizing:border-box}
.card{background:#1a212b;border:1px solid #252e3a;border-radius:12px;padding:18px;margin-bottom:16px}
.card h3{margin:0 0 12px;font-size:16px;color:#5ea8ff}
.big{font-size:22px;font-weight:700;margin-bottom:4px}
.ok{color:#66bb6a}.bad{color:#ef5350}.muted{color:#9aa4b2;font-size:13px}
.row{display:flex;justify-content:space-between;padding:7px 0;border-bottom:1px solid #252e3a;font-size:14px}
.row span:first-child{color:#b4bcc8}
.row:last-child{border-bottom:none}.row span:last-child{font-weight:600;text-align:right;word-break:break-all;padding-left:10px}
label{font-size:13px;font-weight:600;color:#b4bcc8;display:block;margin-bottom:6px}
input,select{width:100%;padding:12px 15px;margin-bottom:14px;box-sizing:border-box;border:1px solid #2f3a47;border-radius:8px;font-size:15px;outline:none;background:#11171f;color:#e6e9ee}
input::placeholder{color:#6b7684}
input:focus,select:focus{border-color:#5ea8ff;background:#141b24;box-shadow:0 0 0 3px rgba(94,168,255,.18)}
.btn{width:100%;background:#1f6fd1;color:#fff;border:none;border-radius:8px;padding:14px;font-size:15px;font-weight:bold;cursor:pointer;margin-top:6px}
.btn:hover{background:#2a7fe6}.btn.sec{background:#243142;color:#cfe3ff}.btn.sec:hover{background:#2c3b50}.btn.warn{background:#b3261e}
.msg{margin-top:10px;font-size:14px;min-height:18px}
.code{font-family:ui-monospace,monospace;font-size:20px;letter-spacing:1px;background:#11171f;padding:10px;border-radius:8px;text-align:center;margin:8px 0}
.warnbox{background:#2a2412;color:#f1e6c2;border-left:4px solid #FFD700;padding:10px 12px;font-size:13px;line-height:1.5;border-radius:6px;margin-top:10px}
#st>.warnbox{margin:0 0 16px}
.hidden{display:none}
.bt2:not(.hidden){display:flex;gap:10px}
.nethead{display:flex;justify-content:space-between;align-items:center;margin:14px 0 6px}
.nethead label{margin:0}
.mini{background:#243142;color:#cfe3ff;border:none;border-radius:6px;padding:7px 12px;font-size:13px;font-weight:600;cursor:pointer}
.mini:hover{background:#2c3b50}.mini:disabled{opacity:.5;cursor:default}
.nets{border:1px solid #2f3a47;border-radius:8px;margin-bottom:6px;max-height:300px;overflow-y:auto;background:#11171f}
.net{display:flex;justify-content:space-between;align-items:center;padding:12px 14px;border-bottom:1px solid #252e3a;cursor:pointer;font-size:15px}
.net:last-child{border-bottom:none}.net:hover{background:#141b24}
.net.sel{background:#1b2a40;box-shadow:inset 3px 0 0 #5ea8ff}
.net .nm{overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.net .tag{color:#66bb6a;font-size:12px;margin-left:6px}
.net .sig{color:#9aa4b2;font-size:13px;white-space:nowrap;padding-left:10px;display:flex;align-items:center;gap:6px}
.nets .empty{padding:14px;color:#9aa4b2;font-size:14px;text-align:center}
.bars{display:inline-flex;align-items:flex-end;gap:2px;height:14px}
.bars i{display:block;width:3px;background:#3a4656;border-radius:1px}
.bars i.on{background:#5ea8ff}
.dlg{position:fixed;inset:0;background:rgba(0,0,0,.65);display:flex;align-items:center;justify-content:center;z-index:10;padding:20px}
.dlg.hidden{display:none}
.dlgbox{background:#1a212b;border:1px solid #2f3a47;border-radius:12px;padding:20px;max-width:420px;width:100%;box-sizing:border-box;white-space:pre-line;font-size:15px;line-height:1.5}
.dlgbtns{display:flex;gap:10px;margin-top:18px}.dlgbtns .btn{margin-top:0}
.inf{width:20px;height:20px;margin-left:8px;padding:0;border:1.5px solid #5ea8ff;border-radius:50%;background:none;color:#5ea8ff;font:italic 700 13px/1 Georgia,serif;cursor:pointer;vertical-align:middle}
.inf:hover,.inf[aria-expanded=true]{background:#5ea8ff;color:#0f141a}
.scaninfo{font-size:12px;color:#6b7684;margin-bottom:12px;min-height:15px}
</style>
</head>
<body>
<div class="header">
<h2>HomeLightBot</h2>
<nav>
<button data-t="st" class="on">Стан</button>
<button data-t="tg">Налаштування синхронізації</button>
<button data-t="wf">Wi-Fi</button>
<button data-t="sec">Безпека</button>
<button data-t="upd">Оновлення</button>
</nav>
</div>
<div class="content">

<section id="st">
<div class="warnbox hidden" id="nopw">🔓 <b>Пароль веб-інтерфейсу не задано.</b> Будь-хто у вашій Wi-Fi мережі може відкрити цю сторінку, змінити налаштування Telegram і перезавантажити пристрій. <a href="#" id="nopwlink">Задати пароль</a></div>
<div class="warnbox hidden" id="apbox"></div>
<div class="card">
<div class="big" id="pw">…</div>
<div class="muted" id="since"></div>
</div>
<div class="card">
<h3>Статистика</h3>
<div class="row"><span>Кількість відключень</span><span id="outages"></span></div>
<div class="row"><span>Останнє відключення</span><span id="last"></span></div>
<div class="row"><span>Поточний час</span><span id="time"></span></div>
<div class="row" id="dstnrow"><span id="dstnl">Перехід на літній час</span><span id="dstn"></span></div>
<button class="btn sec" id="clear">Очистити статистику</button>
<div class="msg" id="stm"></div>
</div>
<div class="card">
<h3>Пристрій<button type="button" class="inf" data-i="i_dev" aria-label="Пояснення" aria-expanded="false">i</button></h3>
<div class="row"><span>Wi-Fi</span><span id="wifi"></span></div>
<div class="row"><span>IP</span><span id="ip"></span></div>
<div class="row"><span>MAC</span><span id="mac"></span></div>
<div class="row"><span>NTP-сервер</span><span id="ntp"></span></div>
<div class="row"><span>Синхронізація з Telegram</span><span id="tgst"></span></div>
<div class="row"><span>Синхронізація з Cloudflare</span><span id="pingst"></span></div>
<div class="row"><span>Дзеркало ДТЕК</span><span id="mirst">—</span></div>
<div class="row"><span>Канал ДТЕК</span><span id="chst">—</span></div>
<div class="row"><span>RAM</span><span id="heap"></span></div>
<div class="row"><span>Flash</span><span id="flash"></span></div>
<div class="row"><span>Працює</span><span id="uptime"></span></div>
<div class="row"><span>Прошивка</span><span id="fw"></span></div>
<button class="btn sec" id="restart">Перезавантажити</button>
<div class="msg" id="svm"></div>
<p class="muted hidden" id="i_dev">Кнопка BOOT (дія після відпускання): 1–4 с — увімкнути точку доступу для налаштування;
5–9 с — скинути Telegram і пароль; 10 с — забути мережу Wi-Fi.</p>
</div>
</section>

<section id="tg" class="hidden">
<div class="card">
<h3>Налаштування Telegram</h3>
<div class="warnbox hidden" id="tgwarn">Токен або chat ID не задано — сповіщення в Telegram не надсилаються.</div>
<form id="tgf">
<label>Токен бота</label>
<input type="password" name="token" id="token" autocomplete="off" placeholder="порожньо — не змінювати">
<label>Власник (Chat ID)</label>
<input type="text" name="chat_id" id="chat_id" inputmode="numeric" autocomplete="off" required>
<label>Група (Group ID)</label>
<input type="text" name="group_id" id="group_id" inputmode="numeric" autocomplete="off">
<input type="submit" class="btn" value="ЗБЕРЕГТИ">
</form>
<button class="btn sec" id="tgchk">Перевірити зв'язок зараз</button>
<button class="btn sec hidden" id="tggoff">Прибрати групу</button>
<button class="btn sec" id="test">Надіслати тестове повідомлення</button>
<div class="msg" id="tgm"></div>
</div>
<div class="card">
<h3>Налаштування Cloudflare<button type="button" class="inf" data-i="i_cf" aria-label="Пояснення" aria-expanded="false">i</button></h3>
<form id="pgf">
<label>Адреса Worker'а</label>
<input type="url" name="url" id="purl" maxlength="120" autocomplete="off" placeholder="https://назва.піддомен.workers.dev">
<label>Ключ (PING_KEY)</label>
<input type="password" name="key" id="pkey" maxlength="64" autocomplete="off" placeholder="лише латинські літери й цифри">
<label>Періодичність ping кожні Х сек.</label>
<input type="number" name="interval" id="pint" min="120" max="300" step="1" inputmode="numeric" required>
<div class="muted" id="pinth"></div>
<input type="submit" class="btn" value="ЗБЕРЕГТИ">
</form>
<button class="btn sec" id="ptest">Перевірити зв'язок зараз</button>
<button class="btn sec" id="poff">Вимкнути синхронізацію з Cloudflare</button>
<div class="msg" id="pgm"></div>
<p class="muted hidden" id="i_cf">Плата пінгує Worker із заданою періодичністю (від 120 сек. = 2 хв до 300 сек. = 5 хв;
частіше — перевищить безкоштовний ліміт Cloudflare). Якщо пінгу немає 15 хв (немає світла,
інтернету чи плата зависла), Worker сам надішле сповіщення в Telegram окремим ботом. Як налаштувати
Worker — cloudflare_algoritm.md у проєкті. Порожнє поле ключа — не змінювати.</p>
</div>
<div class="card">
<h3>Графік відключень ДТЕК<button type="button" class="inf" data-i="i_dtek" aria-label="Пояснення" aria-expanded="false">i</button></h3>
<div class="warnbox hidden" id="emerg"></div>
<div class="row"><span>Розташування</span><span id="sreg">—</span></div>
<label for="sregsel">Місце розташування</label>
<select id="sregsel"><option value="kyiv-region">Київська область</option><option value="kyiv">Київ</option></select>
<button class="btn sec" id="sregbtn">Змінити розташування</button>
<div id="sdwrap" class="hidden">
<div class="row"><span>Район</span><span id="sdist">—</span></div>
<label for="sdsel">Район області<button type="button" class="inf" data-i="i_dist" aria-label="Пояснення" aria-expanded="false">i</button></label>
<select id="sdsel"><option value="0">Не вибрано (вся область)</option><option value="1">Білоцерківський</option><option value="2">Бориспільський</option><option value="3">Броварський</option><option value="4">Бучанський</option><option value="5">Вишгородський</option><option value="6">Обухівський</option><option value="7">Фастівський</option></select>
<button class="btn sec" id="sdbtn">Змінити район</button>
<p class="muted hidden" id="i_dist">ДТЕК часто вводить екстрені відключення лише в частині районів. З вибраним районом бот сповіщає про
пости каналу ДТЕК, що стосуються його або всієї області.</p>
</div>
<div id="sgwrap">
<div class="row"><span>Канал ДТЕК перевірено</span><span id="schan">—</span></div>
<div class="row"><span>Черга</span><span id="sg">—</span></div>
<div class="row"><span>Сьогодні</span><span id="stoday">—</span></div>
<div class="row"><span>Завтра</span><span id="stom">—</span></div>
<div class="row"><span>Графік ДТЕК від</span><span id="ssrc">—</span></div>
<div class="row"><span>Завантажено</span><span id="sfetch">—</span></div>
<label for="sgsel">Змінити чергу</label>
<select id="sgsel"></select>
<button class="btn sec" id="sgbtn">Змінити чергу</button>
<button class="btn sec" id="sgchk">Перевірити зв'язок зараз</button>
<button class="btn sec" id="soff">Вимкнути синхронізацію</button>
</div>
<div class="msg" id="sgm"></div>
<p class="muted hidden" id="i_dtek">Свою чергу можна дізнатися на сайті ДТЕК за адресою (у Києві — черги 1.1…60.1, в області — 1.1…6.2).
Графік береться з відкритого дзеркала outage-data-ua і оновлюється кожні 30 хв. Після зміни черги чи розташування
старий графік видаляється, новий завантажується одразу. Синхронізація необов'язкова: без неї плата так само
повідомляє про зникнення й появу світла, лише без оцінок «за графіком», попереджень і графіка в повідомленнях.</p>
</div>
</section>

<section id="wf" class="hidden">
<div class="card">
<h3>Мережа Wi-Fi<button type="button" class="inf" data-i="i_wf" aria-label="Пояснення" aria-expanded="false">i</button></h3>
<div class="row"><span>Збережена мережа</span><span id="wssid">—</span></div>
<div class="row"><span>Стан</span><span id="wstate">—</span></div>
<div class="nethead"><label>Доступні мережі</label><button type="button" class="mini" id="scan">🔄 Оновити</button></div>
<div class="nets" id="nets"><div class="empty">Натисніть «Оновити», щоб знайти мережі</div></div>
<div class="scaninfo" id="scaninfo"></div>
<form id="wff">
<label>Назва мережі (SSID)</label>
<input type="text" name="ssid" id="ssid" maxlength="32" autocomplete="off" required placeholder="виберіть у списку або введіть (прихована мережа)">
<label>Пароль Wi-Fi</label>
<input type="password" name="pass" id="wpass" maxlength="63" autocomplete="off" placeholder="порожньо — відкрита мережа">
<input type="submit" class="btn" value="ЗБЕРЕГТИ І ПІДКЛЮЧИТИСЯ">
</form>
<div class="msg" id="wfm"></div>
<p class="muted hidden" id="i_wf">Після збереження пристрій перезавантажиться і підключиться до нової мережі. Якщо пароль
неправильний, через 3 хв знову ввімкнеться точка доступу.</p>
</div>
<div class="card">
<h3>Точка доступу для налаштування<button type="button" class="inf" data-i="i_ap" aria-label="Пояснення" aria-expanded="false">i</button></h3>
<div class="row"><span>Стан</span><span id="apst">—</span></div>
<div class="row"><span>Мережа</span><span id="apssid">—</span></div>
<div class="row"><span>Пароль</span><span><span id="appass">••••••••</span> <a href="#" id="apshow">показати</a></span></div>
<button class="btn sec" id="apbtn">Увімкнути</button>
<form id="apf">
<label style="margin-top:14px">Новий пароль точки доступу</label>
<input type="password" name="ap_pass" minlength="8" maxlength="63" autocomplete="new-password" required>
<input type="submit" class="btn sec" value="ЗМІНИТИ ПАРОЛЬ ТОЧКИ ДОСТУПУ">
</form>
<div class="msg" id="apm"></div>
<p class="muted hidden" id="i_ap">Точка доступу захищена паролем і вимикається сама через <span id="apmin">10</span> хв
(поки до неї хтось під'єднаний — не раніше, ніж він від'єднається, але не довше 30 хв).
Увімкнути її можна тут, кнопкою BOOT (1–4 с) або командою ap у Serial Monitor. Адреса сторінки в ній — http://192.168.4.1</p>
</div>
</section>

<section id="sec" class="hidden">
<div class="card">
<h3><span id="pwh">Зміна пароля</span><button type="button" class="inf" data-i="pwrsth" aria-label="Пояснення" aria-expanded="false">i</button></h3>
<form id="pwf">
<div id="curwrap">
<label>Поточний пароль</label>
<input type="password" name="current" id="cur" autocomplete="current-password" required>
</div>
<label>Новий пароль</label>
<input type="password" name="new" minlength="8" maxlength="64" autocomplete="new-password" required>
<label>Повторіть новий пароль</label>
<input type="password" name="repeat" minlength="8" maxlength="64" autocomplete="new-password" required>
<input type="submit" class="btn" id="pwbtn" value="ЗМІНИТИ ПАРОЛЬ">
</form>
<button class="btn sec" id="pwrst">Скинути пароль</button>
<div class="msg" id="pwm"></div>
<p class="muted hidden" id="pwrsth">Для скидання введіть поточний пароль у поле «Поточний пароль». Забули пароль —
команда <code>pw_reset</code> у Serial Monitor (через USB).</p>
</div>
<div class="card">
<h3>PIN-код для Telegram<button type="button" class="inf" data-i="i_pin" aria-label="Пояснення" aria-expanded="false">i</button></h3>
<div class="row"><span>Стан</span><span id="pinst">—</span></div>
<form id="pinf">
<label>Новий PIN-код (4–8 цифр)</label>
<input type="password" name="pin" id="tgpin" inputmode="numeric" pattern="[0-9]{4,8}" minlength="4" maxlength="8" autocomplete="new-password" required>
<input type="submit" class="btn" value="ЗБЕРЕГТИ PIN-КОД">
</form>
<button class="btn sec hidden" id="pinrst">Скинути PIN-код</button>
<div class="msg" id="pinm"></div>
<p class="muted hidden" id="i_pin">PIN-код потрібен власнику для /status у Telegram: стан плати й кнопки, щоб змінити чергу чи регіон,
поставити паузу або перезавантажити плату. Він окремий від пароля веб-інтерфейсу. Без PIN-коду кнопок не буде.</p>
</div>
<div class="card" id="logoutc"><button class="btn sec" id="logout">Вийти</button></div>
</section>

<section id="upd" class="hidden">
<div class="card">
<h3>Прошивка</h3>
<div class="row"><span>Поточна</span><b id="ocur">—</b></div>
<div id="osch" class="warnbox hidden"></div>
<div id="oschb" class="bt2 hidden">
<button class="btn" id="onow" type="button">Оновити зараз</button>
<button class="btn sec" id="ocan" type="button">Скасувати</button>
</div>
<div id="ouns" class="warnbox hidden">Поточна схема розділів пам'яті не має місця для оновлення через мережу.
Один раз прошийте плату через USB зі схемою «Minimal SPIFFS (1.9MB APP with OTA)» — далі оновлення працюватимуть
віддалено.</div>
</div>
<div id="opw" class="warnbox hidden">Оновлення прошивки працює лише із заданим паролем веб-інтерфейсу — інакше
залити прошивку міг би будь-хто у вашій мережі. Задайте пароль у вкладці «Безпека».</div>
<div class="card" id="oupc">
<h3>Завантажити нову прошивку<button type="button" class="inf" data-i="i_upd" aria-label="Пояснення" aria-expanded="false">i</button></h3>
<form id="of">
<label>Файл прошивки (.bin)</label>
<input type="file" id="ofile" accept=".bin" required>
<label>Коли оновити</label>
<select id="owhen"><option value="now">Зараз</option><option value="at">Запланувати на час…</option></select>
<input type="datetime-local" id="oat" class="hidden">
<button class="btn" id="obtn">Завантажити й оновити</button>
</form>
<progress id="oprog" class="hidden" max="100" value="0" style="width:100%;margin-top:10px"></progress>
<div class="msg" id="om"></div>
<p class="muted hidden" id="i_upd">Перед оновленням бот ставиться на паузу й надсилає сповіщення власнику та в групу, після
перезапуску — повідомляє, що оновлення пройшло успішно, і знімає паузу. Файл — <code>HomeLightBot.ino.bin</code>
з теки збірки Arduino IDE (Скетч → Експортувати скомпільований бінарний файл). Якщо нова прошивка не запуститься,
плата повернеться до попередньої.</p>
</div>
</section>

</div>
<div class="dlg hidden" id="dlg" role="dialog" aria-modal="true"><div class="dlgbox">
<div id="dlgt"></div>
<div class="dlgbtns"><button type="button" class="btn sec" id="dlgno">Скасувати</button><button type="button" class="btn" id="dlgok">OK</button></div>
</div></div>
<script>
const $=id=>document.getElementById(id);
const set=(id,t)=>{$(id).textContent=t;};
// Пояснення — за кружечком «i»
document.querySelectorAll('.inf').forEach(b=>{const p=$(b.dataset.i);b.parentNode.after(p);
 b.onclick=e=>{e.preventDefault();b.setAttribute('aria-expanded',!p.classList.toggle('hidden'));};});
function msg(id,t,ok){const e=$(id);e.textContent=t;e.className='msg '+(ok?'ok':'bad');}
// Власне вікно підтвердження: вбудований браузер входу в мережу (captive portal) на телефонах
// не показує confirm()/alert() — кнопки «тихо» нічого не робили б
function ask(t){return new Promise(res=>{
 set('dlgt',t);$('dlg').classList.remove('hidden');
 const done=v=>{$('dlg').classList.add('hidden');$('dlgok').onclick=$('dlgno').onclick=null;res(v);};
 $('dlgok').onclick=()=>done(true);$('dlgno').onclick=()=>done(false);$('dlgok').focus();});}
async function api(url,data){
 const o=data?{method:'POST',headers:{'X-LW':'1'},body:new URLSearchParams(data)}:{};
 const r=await fetch(url,o);
 if(r.status===401){location.reload();throw new Error('auth');}
 return r.json();
}
document.querySelectorAll('nav button').forEach(b=>b.onclick=()=>{
 document.querySelectorAll('nav button').forEach(x=>x.classList.toggle('on',x===b));
 document.querySelectorAll('section').forEach(s=>s.classList.toggle('hidden',s.id!==b.dataset.t));
 if(b.dataset.t==='tg'){loadTg();loadPing();}
 if(b.dataset.t==='wf'){loadWifi();if(!scanned)scan();}
 if(b.dataset.t==='sec')loadPin();
 if(b.dataset.t==='upd')loadOta();
});
const tgRes=['','надсилається…','тестове повідомлення доставлено ✅','не вдалося надіслати ❌'];
let lastTest=0;
let hasPw=true;
let curGroup='';
let curRegion=null;
let curDist=null;
// Черги розташування: Київ — 1.1…60.1, область — 1.1…6.2
function fillGroups(reg){const s=$('sgsel');s.innerHTML='';const kyiv=reg==='kyiv';
 for(let a=1;a<=(kyiv?60:6);a++)for(let b=1;b<=(kyiv?1:2);b++){const o=document.createElement('option');o.value=o.textContent=a+'.'+b;s.appendChild(o);}}
async function loadSched(){
 try{const g=await api('/api/schedule');
  if(g.region!==curRegion){curRegion=g.region;fillGroups(g.region||'kyiv-region');curGroup=null;
   if(g.region)$('sregsel').value=g.region;}
  const on=!!g.region;set('sreg',on?(g.region==='kyiv'?'Київ':'Київська область'):'синхронізацію вимкнено');
  $('sgwrap').classList.toggle('hidden',!on);$('sregbtn').textContent=on?'Змінити розташування':'Увімкнути синхронізацію';
  if(g.group!==curGroup){curGroup=g.group;if(g.group)$('sgsel').value=g.group;}
  set('sg',g.group||'не задана');
  $('sdwrap').classList.toggle('hidden',g.region!=='kyiv-region');
  if(g.district!==curDist){curDist=g.district;$('sdsel').value=g.district;}
  set('sdist',$('sdsel').options[g.district].text);set('schan',g.chan||'ще не прочитано');
  const st={loading:'завантажується…',error:'помилка: '+g.err,nogroup:'—'}[g.state];
  set('stoday',g.today||st||'немає даних');set('stom',g.tomorrow||st||'немає даних');
  set('mirst',!g.group?'не налаштовано':g.state==='ok'?'синхронізовано':st);
  set('chst',!g.group?'не налаштовано':!g.chan?'ще не прочитано':g.chan.startsWith('помилка')?g.chan:'синхронізовано');
  const en=['','аварійні','екстрені','аварійні та екстрені'][g.emerg&3];
  set('emerg',en?('🚨 ДТЕК оголосив '+en+' відключення — графік зараз може не діяти'):'');$('emerg').classList.toggle('hidden',!en);
  set('ssrc',g.src||'—');set('sfetch',g.fetched?(g.fetched+(g.state==='error'?' (останнє оновлення не вдалося)':'')):(st||'—'));
 }catch(e){}
}
$('sregbtn').onclick=async()=>{const r=$('sregsel').value,nm=r==='kyiv'?'Київ':'Київська область';
 if(r===curRegion){msg('sgm','Розташування «'+nm+'» вже вибрано',true);return;}
 if(!await ask((curRegion?'Змінити розташування на «'+nm+'»?':'Увімкнути синхронізацію з графіками ДТЕК («'+nm+'»)?')+'\nПоточний графік буде видалено, новий завантажиться з дзеркала. Перевірте чергу після завантаження.'))return;
 try{const j=await api('/api/schedule',{region:r});
  msg('sgm',j.ok?'Розташування: '+nm+', графік завантажується…':j.error,j.ok);loadSched();}catch(x){}};
$('sdbtn').onclick=async()=>{const s=$('sdsel'),d=+s.value,nm=s.options[d].text;
 if(d===curDist){msg('sgm','Район «'+nm+'» уже вибрано',true);return;}
 try{const j=await api('/api/schedule',{district:d});
  msg('sgm',j.ok?'Район: '+nm:j.error,j.ok);loadSched();}catch(x){}};
$('soff').onclick=async()=>{
 if(!await ask('Вимкнути синхронізацію з графіками ДТЕК?\nСповіщення про зникнення й появу світла працюватимуть як і раніше, але без оцінок «за графіком», попереджень і графіка.'))return;
 try{const j=await api('/api/schedule',{region:'off'});
  msg('sgm',j.ok?'Синхронізацію з графіками ДТЕК вимкнено':j.error,j.ok);loadSched();}catch(x){}};
$('sgbtn').onclick=async()=>{const g=$('sgsel').value;
 if(g===curGroup){msg('sgm','Черга '+g+' вже вибрана',true);return;}
 if(!await ask('Змінити чергу '+(curGroup||'—')+' → '+g+'?\nПоточний графік буде видалено, новий завантажиться з дзеркала.'))return;
 try{const j=await api('/api/schedule',{group:g});
  msg('sgm',j.ok?'Чергу змінено на '+g+', графік завантажується…':j.error,j.ok);loadSched();}catch(x){}};
// Перевірка зв'язку з дзеркалом графіка: завантажити графік зараз і показати результат
$('sgchk').onclick=async()=>{try{const j=await api('/api/schedule/check',{});
 if(!j.ok){msg('sgm',j.error,false);return;}
 msg('sgm','Перевіряю зв\'язок і завантажую графік…',true);
 for(let i=0;i<40;i++){await new Promise(r=>setTimeout(r,1000));
  const c=await api('/api/schedule/check');
  if(c.state>=2){msg('sgm',(c.state===2?'Зв\'язок з дзеркалом графіка є ✅ ':'Немає зв\'язку з дзеркалом графіка ❌ ')+c.text,c.state===2);loadSched();return;}}
 msg('sgm','Дзеркало не відповіло за 40 с — перевірте журнал плати',false);}catch(x){}};
function applyPw(p){
 hasPw=p;$('nopw').classList.toggle('hidden',p);
 $('curwrap').classList.toggle('hidden',!p);$('cur').required=p;
 set('pwh',p?'Зміна пароля':'Задати пароль');$('pwbtn').value=p?'ЗМІНИТИ ПАРОЛЬ':'ЗАДАТИ ПАРОЛЬ';
 $('logoutc').classList.toggle('hidden',!p);
 $('pwrst').classList.toggle('hidden',!p);$('pwh').nextSibling.classList.toggle('hidden',!p);if(!p)$('pwrsth').classList.add('hidden');
}
$('nopwlink').onclick=e=>{e.preventDefault();document.querySelector('nav button[data-t="sec"]').click();};
async function refresh(){
 try{
  const s=await api('/api/status');
  const p=$('pw');p.textContent=s.power?'🟢 Світло присутнє':'🔴 Світло відсутнє';p.className='big '+(s.power?'ok':'bad');
  set('since',(s.power?'З ':(s.since.startsWith('невідомо')?'Початок відключення: ':'Відключення з '))+s.since+(s.cur_out?' · триває '+s.cur_out:''));
  set('outages',s.outages);set('last',s.last_out);set('time',s.time);
  set('wifi',s.wifi?(s.ssid+', '+s.rssi+' dBm'):(s.ssid?'немає з\'єднання з «'+s.ssid+'»':'мережу не задано'));
  set('ip',s.ip||'—');set('mac',s.mac||'—');
  const ab=$('apbox');ab.classList.toggle('hidden',!s.ap&&!!s.ssid);
  ab.innerHTML='';
  const t=document.createElement('span');
  t.textContent=s.ap?('📡 Увімкнена точка доступу для налаштування'+(s.ap_left?' — вимкнеться приблизно через '+Math.ceil(s.ap_left/60)+' хв':' — вимкнеться, щойно всі від\'єднаються')+'. '):'📶 Мережу Wi-Fi не задано. ';
  ab.appendChild(t);
  if(!s.ssid){const a=document.createElement('a');a.href='#';a.textContent='Налаштувати Wi-Fi';
   a.onclick=e=>{e.preventDefault();document.querySelector('nav button[data-t="wf"]').click();};ab.appendChild(a);}
  set('tgst',s.tg?'налаштовано':'не налаштовано');
  set('pingst',s.ping_on?'налаштовано':'не налаштовано');
  const kb=b=>Math.floor(b/1024),mb=b=>(b/1048576).toFixed(1).replace('.',','),used=kb(s.heap_total-s.heap),tot=kb(s.heap_total);
  set('heap','зайнято '+used+' з '+tot+' КБ ('+Math.round(used*100/tot)+' %)');
  set('flash',s.fl_total?'прошивка займає '+mb(s.fl_used)+' з '+mb(s.fl_total)+' МБ ('+Math.round(s.fl_used*100/s.fl_total)+' %)':'—');
  set('uptime',s.uptime);set('ntp',s.ntp);
  $('dstnrow').classList.toggle('hidden',!s.dst_next);
  set('dstnl','Перехід на '+(s.dst_to_summer?'літній':'зимовий')+' час');set('dstn',s.dst_next||'—');set('fw',s.fw);
  $('tgwarn').classList.toggle('hidden',s.tg);
  if(s.pw!==hasPw)applyPw(s.pw);
  loadSched();
  if(!$('wf').classList.contains('hidden'))loadWifi();
  if(s.tg_test!==lastTest){lastTest=s.tg_test;if(s.tg_test>0)msg('tgm',tgRes[s.tg_test],s.tg_test===2);}
 }catch(e){}
}
async function loadTg(){
 try{const t=await api('/api/telegram');
  $('token').placeholder=t.token_hint?('…'+t.token_hint+' (порожньо — не змінювати)'):'вставте токен від @BotFather';
  // Самі номери плата не віддає; порожнє поле — не змінювати
  $('chat_id').value=$('group_id').value='';$('chat_id').required=!t.chat;
  $('chat_id').placeholder=t.chat?'Дані задано':'лише цифри';$('group_id').placeholder=t.group?'Дані задано':'-100…';
  $('tggoff').classList.toggle('hidden',!t.group);}catch(e){}
}
async function loadPing(){
 try{const p=await api('/api/ping');
  $('purl').value=p.url;$('pint').value=p.interval_s;$('pint').min=p.interval_min_s;$('pint').max=p.interval_max_s;pintHint();
  $('pkey').placeholder=p.key_hint?('…'+p.key_hint+' (порожньо — не змінювати)'):'лише латинські літери й цифри';
  $('poff').classList.toggle('hidden',!p.url);}catch(e){}
}
// Результат пінгу — через кілька секунд, у повідомленні під кнопками
function pingResult(){setTimeout(async()=>{try{const s=await api('/api/status');
 if(s.ping_on)msg('pgm','Зв\'язок з Cloudflare: '+s.ping,!s.ping.startsWith('помилка'));refresh();}catch(x){}},5000);}
// Підказка: секунди -> хвилини і кількість пінгів на добу
function pintHint(){const v=+$('pint').value;
 set('pinth',v>0?('= '+(v/60).toFixed(v%60?1:0)+' хв, ~'+Math.round(86400/v)+' пінгів на добу'):'');}
$('pint').oninput=pintHint;
$('pgf').onsubmit=async e=>{e.preventDefault();
 const k=$('pkey').value.trim(),iv=+$('pint').value;
 if(!(iv>=+$('pint').min&&iv<=+$('pint').max)){msg('pgm','Періодичність — від '+$('pint').min+' до '+$('pint').max+' сек.',false);return;}
 if(!$('purl').value.trim()){msg('pgm','Введіть адресу Worker\'а',false);return;}
 if(k&&!/^[A-Za-z0-9]{8,64}$/.test(k)){msg('pgm','Ключ — лише латинські літери й цифри (8–64 символи): спецсимволи в адресі ламаються',false);return;}
 try{const j=await api('/api/ping',{url:$('purl').value.trim(),key:k,interval:String(iv)});
  if(j.ok){$('pkey').value='';msg('pgm','Збережено ✅ Перевіряю зв\'язок…',true);loadPing();pingResult();}
  else msg('pgm',j.error,false);}catch(x){}
};
$('ptest').onclick=async()=>{try{const j=await api('/api/ping/test',{});
 msg('pgm',j.ok?'Перевіряю зв\'язок…':j.error,j.ok);if(j.ok)pingResult();}catch(x){}};
$('poff').onclick=async()=>{if(!await ask('Вимкнути синхронізацію з Cloudflare?\nПлата перестане пінгувати Worker — через 15 хв він вирішить, що зв\'язку немає, і надішле сповіщення.'))return;
 try{const j=await api('/api/ping',{url:'',key:''});
  msg('pgm',j.ok?'Синхронізацію з Cloudflare вимкнено':j.error,j.ok);loadPing();refresh();}catch(x){}};
$('tgf').onsubmit=async e=>{e.preventDefault();
 try{const j=await api('/api/telegram',new FormData(e.target));
  if(j.ok){$('token').value='';msg('tgm','Збережено ✅',true);loadTg();refresh();}else msg('tgm',j.error,false);}catch(x){}
};
$('tggoff').onclick=async()=>{if(!await ask('Прибрати групу?\nСповіщення надходитимуть лише власнику.'))return;
 try{const j=await api('/api/telegram',{group_off:1});
  msg('tgm',j.ok?'Групу прибрано':j.error,j.ok);loadTg();}catch(x){}};
// Перевірка зв'язку з Telegram без повідомлень у чат: токен, чат власника, група
$('tgchk').onclick=async()=>{try{const j=await api('/api/telegram/check',{});
 if(!j.ok){msg('tgm',j.error,false);return;}
 msg('tgm','Перевіряю зв\'язок…',true);
 for(let i=0;i<15;i++){await new Promise(r=>setTimeout(r,1000));
  const c=await api('/api/telegram/check');
  if(c.state>=2){msg('tgm',(c.state===2?'Зв\'язок з Telegram є ✅ ':'Немає зв\'язку з Telegram ❌ ')+c.text,c.state===2);return;}}
 msg('tgm','Telegram не відповів за 15 с — перевірте журнал плати',false);}catch(x){}};
$('test').onclick=async()=>{try{const j=await api('/api/telegram/test',{});
 msg('tgm',j.ok?tgRes[1]:j.error,j.ok);}catch(x){}};
// PIN-код команд Telegram
// Оновлення прошивки
let otaMax=0,otaWait=null;
async function loadOta(){try{const o=await api('/api/ota');otaMax=o.max;
 set('ocur',o.running);
 $('ouns').classList.toggle('hidden',o.supported);$('oupc').classList.toggle('hidden',!o.supported||!o.pw);
 $('opw').classList.toggle('hidden',!o.supported||o.pw);$('onow').classList.toggle('hidden',!o.pw);
 const s=o.sched>0;$('osch').classList.toggle('hidden',!s);$('oschb').classList.toggle('hidden',!s);
 if(s)set('osch','🗓 Заплановано оновлення до '+o.staged+' на '+o.sched_txt+'. Перед оновленням бот стане на паузу.');
 const d=new Date(Date.now()+3600e3);d.setMinutes(0,0,0);
 if(!$('oat').value)$('oat').value=new Date(d-d.getTimezoneOffset()*6e4).toISOString().slice(0,16);
}catch(e){}}
$('owhen').onchange=()=>$('oat').classList.toggle('hidden',$('owhen').value!=='at');
// Після перезапуску чекаємо, поки плата знову відповість
function otaReboot(){let n=0;msg('om','Плата оновлюється й перезапускається… (1–2 хв)',true);
 clearInterval(otaWait);otaWait=setInterval(async()=>{n++;
  try{const r=await fetch('/api/ota');
   if(r.status===401&&n>3){clearInterval(otaWait);location.reload();return;}   // сесії скидаються після перезапуску
   if(r.ok&&n>3){clearInterval(otaWait);const o=await r.json();
   msg('om','Готово ✅ Працює прошивка '+o.running,true);loadOta();}}catch(x){}
  if(n>60){clearInterval(otaWait);msg('om','Плата не відповідає — перевірте її живлення і Wi-Fi',false);}},5000);}
$('of').onsubmit=async e=>{e.preventDefault();const f=$('ofile').files[0];if(!f)return;
 if(f.size>otaMax){msg('om','Файл завеликий: '+f.size+' Б, максимум '+otaMax+' Б',false);return;}
 let when=0;
 if($('owhen').value==='at'){when=Math.floor(new Date($('oat').value).getTime()/1000);
  if(!(when>Date.now()/1000+60)){msg('om','Оберіть час щонайменше на 1 хв пізніше від зараз',false);return;}}
 if(!await ask(when?('Запланувати оновлення на '+new Date(when*1000).toLocaleString('uk-UA')+'?\nФайл: '+f.name):
  ('Оновити прошивку зараз?\nФайл: '+f.name+'\nБот стане на паузу, плата перезапуститься.')))return;
 const x=new XMLHttpRequest();x.open('POST','/api/ota/upload');x.setRequestHeader('X-LW','1');x.setRequestHeader('X-When',String(when));
 $('obtn').disabled=true;$('oprog').classList.remove('hidden');$('oprog').value=0;msg('om','Завантаження…',true);
 x.upload.onprogress=ev=>{if(ev.lengthComputable)$('oprog').value=Math.round(ev.loaded*100/ev.total);};
 x.onload=()=>{$('obtn').disabled=false;$('oprog').classList.add('hidden');let j={};try{j=JSON.parse(x.responseText);}catch(q){}
  if(x.status===401){location.reload();return;}
  if(!j.ok){msg('om',j.error||('Помилка '+x.status),false);return;}
  $('of').reset();$('oat').classList.add('hidden');
  if(when){msg('om','Прошивку завантажено, оновлення заплановано ✅',true);loadOta();}else otaReboot();};
 x.onerror=()=>{$('obtn').disabled=false;$('oprog').classList.add('hidden');msg('om','Зв\'язок обірвався під час завантаження',false);};
 x.send(f);};
$('onow').onclick=async()=>{if(!await ask('Оновити прошивку зараз?\nБот стане на паузу, плата перезапуститься.'))return;
 try{const j=await api('/api/ota/now',{});if(j.ok)otaReboot();else msg('om',j.error,false);}catch(x){}};
$('ocan').onclick=async()=>{if(!await ask('Скасувати заплановане оновлення?'))return;
 try{const j=await api('/api/ota/cancel',{});if(j.ok){msg('om','Оновлення скасовано',true);loadOta();}else msg('om',j.error,false);}catch(x){}};
async function loadPin(){try{const p=await api('/api/tgpin');
 set('pinst',p.pin_set?'задано ✅':'не задано — керування з Telegram вимкнено');$('pinrst').classList.toggle('hidden',!p.pin_set);}catch(e){}}
$('pinf').onsubmit=async e=>{e.preventDefault();
 try{const j=await api('/api/tgpin',{pin:$('tgpin').value});$('tgpin').value='';
  if(j.ok){msg('pinm','PIN-код збережено ✅',true);loadPin();}else msg('pinm',j.error,false);}catch(x){}};
$('pinrst').onclick=async()=>{if(!await ask('Скинути PIN-код?\nКнопок під /status у Telegram не буде, доки не задасте новий.'))return;
 try{const j=await api('/api/tgpin/reset',{});
  if(j.ok){msg('pinm','PIN-код скинуто',true);loadPin();}else msg('pinm',j.error,false);}catch(x){}};
$('pwf').onsubmit=async e=>{e.preventDefault();const fd=new FormData(e.target);
 if(fd.get('new')!==fd.get('repeat')){msg('pwm','Паролі не збігаються',false);return;}
 const first=!hasPw;if(first)fd.delete('current');
 try{const j=await api(first?'/api/setup':'/api/password',fd);
  if(j.ok){e.target.reset();msg('pwm',first?'Пароль задано ✅':'Пароль змінено ✅',true);if(first)applyPw(true);}
  else msg('pwm',j.error,false);}catch(x){}
};
$('pwrst').onclick=async()=>{const c=$('cur').value;
 if(!c){msg('pwm','Введіть поточний пароль у поле «Поточний пароль»',false);$('cur').focus();return;}
 if(!await ask('Скинути пароль веб-інтерфейсу?\nСторінку зможе відкрити будь-хто у вашій Wi-Fi мережі, доки не задасте новий пароль.'))return;
 try{const j=await api('/api/password/reset',{current:c});
  if(j.ok){$('pwf').reset();applyPw(false);msg('pwm','Пароль скинуто. Задайте новий, щоб захистити сторінку',true);}
  else msg('pwm',j.error,false);}catch(x){}};
let apPass='',apOn=false,apShown=false,savedSsid='',scanned=false,scanning=false,netList=[];
async function loadWifi(){
 try{const w=await api('/api/wifi');
  if((w.ssid||'')!==savedSsid){savedSsid=w.ssid||'';if(netList.length)renderNets();}
  set('wssid',w.ssid||'не задано');
  set('wstate',w.connected?'підключено ✅':(w.ssid?'немає з\'єднання':'—'));
  if(!$('ssid').value&&w.ssid)$('ssid').value=w.ssid;
  apOn=w.ap;apPass=w.ap_pass;set('apmin',w.ap_min);
  set('apst',w.ap?('увімкнена'+(w.ap_left?', ще ~'+Math.ceil(w.ap_left/60)+' хв':'')+', клієнтів: '+w.ap_clients):'вимкнена');
  set('apssid',w.ap_ssid);set('appass',apShown?apPass:'••••••••');
  $('apbtn').textContent=w.ap?'Вимкнути точку доступу':'Увімкнути на '+w.ap_min+' хв';
 }catch(e){}
}
$('apshow').onclick=e=>{e.preventDefault();apShown=!apShown;set('appass',apShown?apPass:'••••••••');
 $('apshow').textContent=apShown?'сховати':'показати';};
function netEmpty(t){const d=$('nets');d.innerHTML='';const e=document.createElement('div');e.className='empty';e.textContent=t;d.appendChild(e);}
function renderNets(){
 const d=$('nets');d.innerHTML='';
 if(!netList.length){netEmpty('Мереж не знайдено. Натисніть «Оновити»');return;}
 const cur=$('ssid').value;
 netList.forEach(n=>{
  const r=document.createElement('div');r.className='net'+(n.s===cur?' sel':'');r.title=n.r+' dBm';
  const nm=document.createElement('span');nm.className='nm';nm.textContent=n.s;
  if(n.s===savedSsid){const t=document.createElement('span');t.className='tag';t.textContent='збережена';nm.appendChild(t);}
  const sg=document.createElement('span');sg.className='sig';
  const q=n.r>=-55?4:n.r>=-67?3:n.r>=-75?2:1;
  const b=document.createElement('span');b.className='bars';
  for(let i=1;i<=4;i++){const x=document.createElement('i');x.style.height=(2+i*3)+'px';if(i<=q)x.className='on';b.appendChild(x);}
  sg.append(n.l?'🔒':'відкрита',b);
  r.append(nm,sg);
  r.onclick=()=>{$('ssid').value=n.s;$('wpass').value='';
   $('wpass').placeholder=n.l?'пароль від «'+n.s+'»':'відкрита мережа — пароль не потрібен';
   renderNets();if(n.l)$('wpass').focus();};
  d.appendChild(r);});
}
async function scan(){
 if(scanning)return;scanning=true;scanned=true;
 const btn=$('scan');btn.disabled=true;btn.textContent='⏳ Пошук…';
 if(!netList.length)netEmpty('Пошук мереж… (до 5 с)');
 set('scaninfo','Пошук мереж… (до 5 с)');
 try{const r=await fetch('/api/wifi/scan');
  if(r.status===401){location.reload();return;}
  const j=await r.json();
  if(!Array.isArray(j)){set('scaninfo',j.error||'Помилка пошуку');if(!netList.length)netEmpty('Не вдалося знайти мережі. Натисніть «Оновити»');return;}
  netList=j.sort((a,b)=>b.r-a.r);renderNets();
  set('scaninfo','Знайдено мереж: '+j.length+' · оновлено о '+new Date().toLocaleTimeString('uk-UA'));
 }catch(x){set('scaninfo','Помилка пошуку — спробуйте ще раз');if(!netList.length)netEmpty('Не вдалося знайти мережі. Натисніть «Оновити»');}
 finally{scanning=false;btn.disabled=false;btn.textContent='🔄 Оновити';}
}
$('scan').onclick=scan;
$('ssid').oninput=()=>{if(netList.length)renderNets();};
$('wff').onsubmit=async e=>{e.preventDefault();const fd=new FormData(e.target);
 if(!await ask('Підключитися до «'+fd.get('ssid')+'»?\nПристрій перезавантажиться, точка доступу вимкнеться.'))return;
 msg('wfm','Зберігаю…',true);
 try{const j=await api('/api/wifi',fd);
  if(j.ok){$('wpass').value='';msg('wfm','✅ Збережено. Пристрій перезавантажується і підключається до «'+fd.get('ssid')+
   '». Телефон від\'єднається від точки доступу. Поверніться у свою мережу і відкрийте http://homelightbot.local. '+
   'Якщо пароль неправильний, точка доступу знову ввімкнеться приблизно через 3 хв.',true);}
  else msg('wfm',j.error||'Помилка',false);}
 catch(x){if(x.message!=='auth')msg('wfm','Немає відповіді від пристрою — перевірте, що телефон під\'єднаний до його точки доступу, і спробуйте ще раз',false);}};
$('apbtn').onclick=async()=>{
 if(apOn&&!await ask('Вимкнути точку доступу? Якщо ви зараз під\'єднані через неї, сторінка перестане відкриватися.'))return;
 try{const j=await api('/api/wifi/ap',{action:apOn?'off':'on'});
  msg('apm',j.ok?(apOn?'Точку доступу вимкнено':'Точку доступу увімкнено'):j.error,j.ok);setTimeout(loadWifi,1500);}catch(x){}};
$('apf').onsubmit=async e=>{e.preventDefault();
 try{const j=await api('/api/wifi/ap',new FormData(e.target));
  if(j.ok){e.target.reset();msg('apm','Пароль змінено ✅ Діятиме з наступного ввімкнення точки доступу',true);loadWifi();}
  else msg('apm',j.error,false);}catch(x){}};
$('logout').onclick=async()=>{try{await api('/api/logout',{});}catch(x){}location.href='/';};
$('clear').onclick=async()=>{if(!await ask('Очистити статистику й журнал? Повернути їх не вийде'))return;
 try{const j=await api('/api/clear_stats',{});msg('stm',j.ok?'Статистику й журнал очищено':j.error,j.ok);setTimeout(refresh,500);}catch(x){}};
$('restart').onclick=async()=>{if(!await ask('Перезавантажити пристрій?'))return;
 try{await api('/api/restart',{});msg('svm','Перезавантаження… оновіть сторінку за ~20 с',true);}catch(x){}};
refresh();setInterval(refresh,5000);
</script>
</body>
</html>
)HLBPAGE";

// login.html
static const char kLoginHtml[] = R"HLBPAGE(<!DOCTYPE html>
<html lang="uk">
<head>
<meta name="theme-color" content="#0a3f84">
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>HomeLightBot — вхід</title>
<style>
:root{color-scheme:dark}
body{font-family:system-ui,-apple-system,sans-serif;background:#0f141a;color:#e6e9ee;margin:0;display:flex;flex-direction:column;min-height:100vh}
.header{background:#0a3f84;color:#fff;padding:30px 20px;text-align:center;border-bottom:4px solid #FFD700}
.header h2{margin:0;font-size:24px}.header p{margin:8px 0 0;font-size:14px;opacity:.9}
.content{padding:30px 20px;width:100%;max-width:400px;margin:0 auto;box-sizing:border-box;flex:1}
label{font-size:13px;font-weight:600;color:#b4bcc8;display:block;margin-bottom:6px}
input{width:100%;padding:12px 15px;margin-bottom:18px;box-sizing:border-box;border:1px solid #2f3a47;border-radius:8px;font-size:15px;outline:none;background:#11171f;color:#e6e9ee}
input:focus{border-color:#5ea8ff;background:#141b24;box-shadow:0 0 0 3px rgba(94,168,255,.18)}
.btn{width:100%;background:#1f6fd1;color:#fff;border:none;border-radius:8px;padding:15px;font-size:16px;font-weight:bold;cursor:pointer;margin-top:10px}
.btn:hover{background:#2a7fe6}
.msg{margin-top:14px;font-size:14px;min-height:20px}.err{color:#ef5350}
</style>
</head>
<body>
<div class="header"><h2>HomeLightBot</h2><p>Вхід у веб-інтерфейс</p></div>
<div class="content">
<form id="f">
<label>Пароль</label>
<input type="password" name="password" maxlength="64" autocomplete="current-password" required autofocus>
<input type="submit" class="btn" value="УВІЙТИ">
<div class="msg" id="m"></div>
</form>
</div>
<script>
document.getElementById('f').onsubmit=async e=>{
 e.preventDefault();const m=document.getElementById('m');
 try{const r=await fetch('/api/login',{method:'POST',headers:{'X-LW':'1'},body:new URLSearchParams(new FormData(e.target))});const j=await r.json();
  if(j.ok){location.href='/';}else{m.className='msg err';m.textContent=j.error||'Помилка';}}
 catch(x){m.className='msg err';m.textContent='Немає зв\'язку з пристроєм';}
};
</script>
</body>
</html>
)HLBPAGE";

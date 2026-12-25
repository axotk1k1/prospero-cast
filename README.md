# ProsperoCast

**Прямые эфиры из игр на PS5 в YouTube — без входа в PlayStation Network.**

[English](#english) · [Скачать последнюю версию](https://github.com/axotk1k1/prospero-cast/releases/latest)

ProsperoCast — небольшая программа для **взломанной PS5**. Она берёт картинку и звук игры и отправляет
их прямо на ваш канал YouTube. Компьютер и карта захвата не нужны: управлять эфиром можно с телефона
или прямо с геймпада.

![Меню поверх игры](docs/screenshots/menu.png)

*Меню поверх игры. Картинка нарисована на компьютере теми же элементами, что использует программа; это не
фото с телевизора.*

## Что она умеет

- Вести эфир в качестве 1080p, 60 кадров в секунду, со звуком игры.
- Сама создавать трансляцию на вашем канале с названием и описанием, которые вы задали.
- Подставлять в название эфира запущенную игру («Название игры Streaming Gameplay»).
- Открывать меню поверх игры: начать и остановить эфир, пауза, кто видит трансляцию, ссылка, состояние.
- Работать с телефона или компьютера через страницу в браузере (на русском и английском).

| С компьютера | С телефона |
|---|---|
| ![Страница управления на компьютере](docs/screenshots/panel.png) | <img src="docs/screenshots/phone.png" alt="Страница управления на телефоне" width="260"> |

## Что нужно

- Взломанная PS5. Программа рассчитана на **любую версию прошивки**; проверена пока только на 12.40, поэтому
  на других версиях захват картинки может не сработать.
- Возможность запускать на ней сторонние программы (файлы `.elf`).
- Канал YouTube, на котором [включены прямые трансляции](https://support.google.com/youtube/answer/2474026).
  После первого включения YouTube может заставить подождать сутки.
- Быстрый интернет: отдача от **25 Мбит/с**.
- Телефон или компьютер в той же домашней сети, что и приставка.

## Первая настройка (один раз, минут 15)

### 1. Настройте приставку

В настройках съёмки PS5 выберите для видеороликов формат **WebM** и разрешение **1080p**.

### 2. Запустите программу

Скачайте `prospero-cast.elf` со страницы
[выпусков](https://github.com/axotk1k1/prospero-cast/releases/latest) и запустите его так же, как другие
свои программы на взломанной PS5 (например, через Payload Guest или отправкой с компьютера на порт 9021).
На экране появится сообщение, что ProsperoCast запущен.

### 3. Откройте страницу управления

Узнайте IP-адрес приставки (в её настройках сети) и откройте на телефоне `http://АДРЕС_PS5:8083`.

### 4. Получите «пропуск» к своему YouTube

YouTube пускает программы только с личным файлом-пропуском. Он бесплатный, делается на сайте Google:

1. Откройте [эту страницу](https://console.cloud.google.com/apis/library/youtube.googleapis.com), создайте
   проект (название любое) и нажмите **Enable / Включить**.
2. Настройте «экран согласия» (OAuth consent screen): тип **External**, в список тестовых пользователей
   добавьте свою почту.
3. На странице [Credentials](https://console.cloud.google.com/apis/credentials) нажмите
   **Create credentials → OAuth client ID**, тип **TVs and Limited Input devices**, и скачайте файл JSON.

Пока проект в режиме *Testing*, Google отключает привязку каждые **7 дней**. Чтобы этого не было,
переведите проект в режим *In production* (при входе появится предупреждение — это ваш собственный проект).

> Этот файл — ваш личный ключ. Никому его не отправляйте и не выкладывайте в интернет.

### 5. Привяжите канал

На странице управления: **Settings → Загрузить JSON из Google Cloud → Привязать аккаунт по QR-коду**.
Наведите камеру телефона на код и разрешите доступ.

## Как провести эфир

1. Запустите игру.
2. Нажмите **Go Live** — на странице управления или в меню поверх игры.
3. На геймпаде: кнопка **Create → Начать новую запись**. Без этого картинка не пойдёт.
4. Чтобы закончить, нажмите **Stop Stream**.

Одна запись на PS5 длится не больше 60 минут. После этого начните новую.

## Меню поверх игры

Зажмите **L1 + R1 и нажмите на сенсорную панель**, подержите 2 секунды. Стрелки ◀ ▶ — выбор, ✕ — действие,
○ — назад или закрыть. Чтобы начать эфир, остановить его или выйти, ✕ нужно нажать два раза.

Если меню выглядит криво или не появляется, управляйте эфиром с телефона.

**Если у вас версия 0.1.0, обновитесь и перезагрузите приставку:** в ней из-за меню некоторые игры при запуске
показывали «ошибку программного обеспечения».

## Важно знать

- **Сначала сделайте пробный эфир с видимостью Private** (видите только вы) и посмотрите, что попало в
  запись: голос с микрофона, чат друзей и всплывающие уведомления зависят от настроек приставки.
- Страница управления **без пароля**. Пользуйтесь только домашней сетью, которой доверяете, и не
  открывайте её в интернет.
- Это неофициальная программа, она не связана с Sony и Google. Всё на ваш страх и риск: возможны
  зависания приставки или игры.
- Долгие эфиры, пауза и переход через ограничение в 60 минут проверены мало.

## English

**Stream PS5 gameplay to YouTube Live without signing in to PlayStation Network.**

ProsperoCast is a small program for a **jailbroken PS5**, meant for **any firmware** (tested on 12.40 only, so capture may fail elsewhere). It sends the game's
picture and sound (1080p60) straight to your YouTube channel; you control it from a phone or with the
controller. No PC or capture card is needed.

1. In the PS5 capture settings choose **WebM** and **1080p** for video clips.
2. Download `prospero-cast.elf` from [Releases](https://github.com/axotk1k1/prospero-cast/releases/latest)
   and start it with your ELF loader (port 9021).
3. Open `http://PS5_ADDRESS:8083` on a phone or computer in the same network.
4. In [Google Cloud](https://console.cloud.google.com/apis/library/youtube.googleapis.com) enable the
   YouTube Data API, create an OAuth client of type **TVs and Limited Input devices**, download its JSON,
   then in **Settings** load it and link your account by QR code. While the Google project is in *Testing*,
   the link lasts 7 days.
5. Press **Go Live**, then on the PS5 **Create → Start new recording**.

In-game menu: hold **L1 + R1 + Touchpad** for 2 seconds. 

Try a **Private** broadcast first: microphone, party chat and notifications depend on your capture
settings. The control page has no password: use a trusted home network only. Unofficial software, use at
your own risk.

## Для разработчиков

Как это устроено, сборка из исходников и статус проверок: [docs/TECHNICAL.md](docs/TECHNICAL.md),
журнал исследований: [docs/AUDIT.md](docs/AUDIT.md).

## Лицензия

[GNU GPL](LICENSE) версии 3 или новее, без каких-либо гарантий. Использованы
[ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) и
[elfldr](https://github.com/ps5-payload-dev/elfldr) (GPL-3.0),
[OpenSSL](https://www.openssl.org) (Apache-2.0), список корневых сертификатов Mozilla (MPL-2.0) и шрифт
[Inter](https://github.com/rsms/inter) ([SIL OFL](tools/shell_overlay/Inter-LICENSE.txt)). Раскладка
буферов в исследованиях опирается на [ps5-mvfg](https://github.com/Swordpdf/ps5-mvfg).

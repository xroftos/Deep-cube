/*
 * DeepCube v3.6 — «куб для сна» на NodeMCU ESP8266
 *
 * Железо:
 *   D5 (GPIO14) --[100 Ом]--> затвор IRLZ44N; сток -> катушка электромагнита;
 *   второй провод катушки -> VIN; SS16 параллельно катушке (катод/полоса к VIN);
 *   10 кОм между затвором и GND; питание — USB 5 В от зарядки 1–2 А.
 *
 * Возможности:
 *   - 10 программ поля: 8 программ оригинального кубика deep.r (слайды
 *     https://deep.online/sleep_pr.pdf) + Медитация и Пробуждение из v2.0.
 *     Профили оригинала реконструированы по графикам слайдов и текстовым
 *     описаниям (на слайдах частоты не подписаны)
 *   - Режим теста генератора: страница /test прогоняет все частоты прошивки
 *     по кругу с подсказками для приложения-магнитометра (Metal Detector /
 *     Physics Toolbox) — что должно быть видно на каждом шаге
 *   - Автозапуск «Просто сон» в заданное время (по NTP-часам)
 *   - Будильник-рампа: за 30 мин до будильника плавный подъём частоты,
 *     на будильнике — гамма-сегмент 40 Гц
 *   - Веб-интерфейс: http://deepcube.local (или точка доступа DeepCube)
 *   - JSON API для внешних пультов (/api/status, /api/start, /api/stop,
 *     /api/test/*) — под форк somn (feature/cube) и любые скрипты
 *   - Дневник сна на 4 пользователей: отход ко сну + утренний опрос
 *     (3 оценки по шкале 1–5 + сны + заметка), история, статистика за
 *     7 дней, экспорт CSV
 *   - Слепой тест: ночью поле случайно (50/50) реально включено или тихо
 *     выключено, факт пишется в CSV — честная проверка эффекта
 *   - v3.3: обновление прошивки по Wi-Fi (страница /update) и «тихий ход» —
 *     рамповые фронты тока вместо жёсткого меандра, катушка почти не щёлкает
 *   - v3.4: /update открывается без всплывающего логина (пароль прямо в
 *     форме — всплывающая Basic Auth не показывалась на части телефонов),
 *     фронт рампы увеличен до 25 мс — катушка ещё тише на низких частотах
 *   - v3.5: пароль OTA убран совсем (кубик живёт в домашней Wi-Fi сети);
 *     «самочувствие днём» спрашивается вечером при отбой, а не утром;
 *     повторная запись отбоя/опроса обновляет строку вместо второй ночи;
 *     выбранный пользователь запоминается по кукам
 *   - v3.6: 4 пользователя (дневник, кука dcu, страница настроек);
 *     рассвет на лампе GyverLamp2 (форк Deep-lamp): когда стартует фаза
 *     пробуждения (рампа будильника или утренняя рампа ночного плана),
 *     кубик шлёт HTTP GET на лампу — та запускает встроенный рассвет.
 *     IP лампы задаётся в настройках, проверка — /lamp/test.
 *     Сам код лампы в кубик не входит: кубик только отправляет команду.
 *   - v3.6.1: JSON API дневника для somn — /api/diary?u=userN&event=SURVEY
 *     (опросник, заполненный в приложении, попадает в дневник выбранного
 *     пользователя) и имена пользователей u1..u4 в /api/status — приложение
 *     показывает их в селекте «кто с этим телефоном» и пишет опросник под
 *     этим именем. Раньше пользователь опросника из somn не передавался
 *     вообще: дневник вёл себя так, будто заполняет тот, кто выбран на
 *     странице /diary самого кубика.
 *
 * Библиотеки: только стандартный пакет esp8266 для Arduino IDE.
 */

#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>
#include <ESP8266HTTPClient.h>  // команда рассвета на лампу GyverLamp2
#include <WiFiClient.h>
#include <Updater.h>            // OTA-обновление прошивки по Wi-Fi
#include <LittleFS.h>
#include <time.h>

extern "C" {
#include "user_interface.h"     // timer1_* — генерация частоты поля
}

// Веб-сервер — один глобальный объект. Объявлен до всех функций: Arduino IDE
// не генерирует «прототипы» для переменных, и без этой строки компилятор
// ругается «'server' was not declared in this scope» на каждом обработчике.
ESP8266WebServer server(80);

// Шаг программы: частота поля (Гц) и длительность (мин). Объявление стоит ДО
// первой функции скетча: Arduino IDE вставляет автопрототипы всех функций
// перед первым определением функции, а curSteps() возвращает const Step* —
// при позднем объявлении структуры компиляция падает с
// «'Step' does not name a type».
struct Step { float hz; uint16_t minutes; };

// ---------------- Пины ----------------
const int COIL_PIN = 14;        // D5 на NodeMCU -> 100 Ом -> затвор IRLZ44N
const char FW_VERSION[] = "3.6.1";  // видна в /api/status («fw») и на /settings

// ---------------- Конфигурация ----------------
struct Config {
  char user1[20];
  char user2[20];
  char user3[20];
  char user4[20];
  char lampIP[16];         // IP лампы GyverLamp2 (рассвет на фазе пробуждения)
  uint8_t alarmH, alarmM;  bool alarmOn;   // будильник-рампа
  uint8_t bedH,   bedM;    bool bedOn;     // автозапуск «Засыпания»
  int8_t  tz;                              // смещение от UTC, часы
  bool    blind;                           // слепой тест
  uint8_t wakeWin;                         // окно пробуждения «Просто сна», мин (5–45)
} cfg;

void configDefaults() {
  strncpy(cfg.user1, "Пользователь 1", sizeof(cfg.user1));
  strncpy(cfg.user2, "Пользователь 2", sizeof(cfg.user2));
  strncpy(cfg.user3, "Пользователь 3", sizeof(cfg.user3));
  strncpy(cfg.user4, "Пользователь 4", sizeof(cfg.user4));
  cfg.lampIP[0] = 0;                 // пусто — рассвет на лампе не отправляется
  cfg.alarmH = 7;  cfg.alarmM = 30;  cfg.alarmOn = false;
  cfg.bedH   = 23; cfg.bedM   = 30;  cfg.bedOn   = false;
  cfg.tz     = 5;                    // Asia/Yekaterinburg = UTC+5
  cfg.blind  = false;
  cfg.wakeWin = 15;                  // последние 15 минут до будильника — рампа
}

void saveConfig() {
  File f = LittleFS.open("/config.txt", "w");
  if (!f) return;
  f.printf("user1=%s\n", cfg.user1);
  f.printf("user2=%s\n", cfg.user2);
  f.printf("user3=%s\n", cfg.user3);
  f.printf("user4=%s\n", cfg.user4);
  f.printf("lampip=%s\n", cfg.lampIP);
  f.printf("alarm=%02u:%02u\n", cfg.alarmH, cfg.alarmM);
  f.printf("alarmOn=%d\n", (int)cfg.alarmOn);
  f.printf("bed=%02u:%02u\n", cfg.bedH, cfg.bedM);
  f.printf("bedOn=%d\n", (int)cfg.bedOn);
  f.printf("tz=%d\n", (int)cfg.tz);
  f.printf("blind=%d\n", (int)cfg.blind);
  f.printf("wakewin=%u\n", (unsigned)cfg.wakeWin);
  f.close();
}

void loadConfig() {
  configDefaults();
  File f = LittleFS.open("/config.txt", "r");
  if (!f) return;
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    int eq = line.indexOf('=');
    if (eq <= 0) continue;
    String k = line.substring(0, eq);
    String v = line.substring(eq + 1);
    if      (k == "user1")  strncpy(cfg.user1, v.c_str(), sizeof(cfg.user1) - 1);
    else if (k == "user2")  strncpy(cfg.user2, v.c_str(), sizeof(cfg.user2) - 1);
    else if (k == "user3")  strncpy(cfg.user3, v.c_str(), sizeof(cfg.user3) - 1);
    else if (k == "user4")  strncpy(cfg.user4, v.c_str(), sizeof(cfg.user4) - 1);
    else if (k == "lampip") strncpy(cfg.lampIP, v.c_str(), sizeof(cfg.lampIP) - 1);
    else if (k == "alarm")  { sscanf(v.c_str(), "%hhu:%hhu", &cfg.alarmH, &cfg.alarmM); }
    else if (k == "alarmOn")cfg.alarmOn = (v.toInt() != 0);
    else if (k == "bed")    { sscanf(v.c_str(), "%hhu:%hhu", &cfg.bedH, &cfg.bedM); }
    else if (k == "bedOn")  cfg.bedOn = (v.toInt() != 0);
    else if (k == "tz")     cfg.tz = (int8_t)v.toInt();
    else if (k == "blind")  cfg.blind = (v.toInt() != 0);
    else if (k == "wakewin") cfg.wakeWin = constrain(v.toInt(), 5, 45);
  }
  f.close();
}

// ---------------- Генерация поля (аппаратный таймер, loop не блокируется) ----------------
// v3.4 «тихий ход»: поле включается половиной периода (как и раньше, средняя
// мощность не изменилась), но фронт не жёсткий 0↔1, а рампа — до 25 мс
// ступенями ШИМ 2,5 кГц (период ШИМ = 4 тика, уровни силы 0..4). Резкий рывок
// тока давал механический щелчок катушки на каждом полупериоде — в ночной
// тишине он слышен и выдаёт слепой тест. Растянутый во времени фронт гасит
// щелчок; якорь соленоида двигается плавно, а не бьётся о стопор.
volatile uint32_t halfTicks = 0;   // тиков по 100 мкс на полупериод; 0 = поле выкл
volatile uint32_t tickCnt   = 0;
volatile bool     coilLevel = false;   // чётный полупериод — поле, нечётный — пауза
volatile uint16_t rampTicks = 0;    // длина фронта в тиках (до 25 мс)
volatile uint8_t  pwmTick   = 0;    // позиция внутри периода ШИМ (0..3)
volatile bool     pinHigh   = false; // состояние ноги (пишем только при смене)

void IRAM_ATTR coilISR() {
  if (halfTicks == 0) {                        // тишина: выход держим в нуле
    if (pinHigh) { digitalWrite(COIL_PIN, LOW); pinHigh = false; }
    return;
  }
  if (++tickCnt >= halfTicks) {                // истекла половина периода
    tickCnt = 0;
    coilLevel = !coilLevel;
  }
  // Огибающая: на «полевой» половине — рампа вверх, плато, рампа вниз;
  // на паузной — тишина. Страховка r*2 >= halfTicks даёт чистый меандр.
  uint8_t lvl = 0;
  if (coilLevel) {
    uint16_t r = rampTicks;
    uint32_t t = tickCnt;
    if (r == 0 || (uint32_t)r * 2 >= halfTicks) {
      lvl = 4;
    } else if (t < (uint32_t)r) {
      lvl = (uint8_t)((t * 5) / r);            // 0..4 за r тиков
      if (lvl > 4) lvl = 4;
    } else if (t >= halfTicks - (uint32_t)r) {
      lvl = (uint8_t)(((halfTicks - t) * 5) / r);
      if (lvl > 4) lvl = 4;
    } else {
      lvl = 4;
    }
  }
  if (++pwmTick >= 4) pwmTick = 0;             // ШИМ 1/4: 2,5 кГц
  bool high = pwmTick < lvl;
  if (high != pinHigh) { digitalWrite(COIL_PIN, high ? HIGH : LOW); pinHigh = high; }
}

void setField(float hz) {                      // 0.0 = выключить
  noInterrupts();
  tickCnt  = 0;
  pwmTick  = 0;
  halfTicks = (hz > 0.05f) ? (uint32_t)(5000.0f / hz + 0.5f) : 0;
  if (halfTicks > 0) {                         // фронт до 25 мс и ≤ ¼ полупериода
    uint32_t want = halfTicks / 4;
    if (want > 250) want = 250;
    rampTicks = (uint16_t)want;
    coilLevel = true;                          // начинаем с «полевой» половины
  } else {
    rampTicks = 0;
  }
  interrupts();
}

// ---------------- Программы ----------------
// Профили программ оригинального кубика (слайды https://deep.online/sleep_pr.pdf):
// на слайдах частоты не подписаны — это «пианино» столбиков без осей, поэтому
// ступени ниже — реконструкция: форма профиля взята с графика слайда,
// опорные частоты — из текстовых описаний (8 Гц для засыпания, диапазон
// 2–20 Гц у «Ловца снов», 40 Гц в последней четверти у Dream Kit и т.д.).
// struct Step объявлена в начале файла — см. комментарий там.

// 0. Просто сон (базовая ночь ~8 ч): альфа 8 Гц при засыпании -> короткий 4 Гц
//    -> дельта 2 Гц всю ночь -> затяжной утренний подъём 30 -> 40 Гц
const Step PROG_JUST[]    = { {8,18},{4,30},{2,390},{30,24},{40,18} };            // 480 мин
// 1. Сон медведя (~6 ч 42 мин): максимум дельты: 1.5/2 Гц чередованием всю ночь,
//    короткая рампа 4 -> 8 Гц в самом конце
const Step PROG_BEAR[]    = { {6,12},{1.5,30},{2,30},{1.5,30},{2,30},{1.5,30},{2,30},
                              {1.5,30},{2,30},{1.5,30},{2,30},{1.5,30},{2,30},{4,15},{8,15} };
// 2. Ловец снов (~7 ч 35 мин): дельта 2 Гц -> «горка» 8/12 Гц блоками по 20 мин
//    -> финал 20 Гц (диапазон 2–20 Гц по описанию)
const Step PROG_CATCH[]   = { {2,240},{8,20},{12,20},{8,20},{12,20},{8,20},{12,20},
                              {8,20},{12,20},{8,20},{12,20},{20,15} };            // 455 мин
// 3. Dream Kit (~7 ч 15 мин): короткая дельта -> быстрый набор частоты ->
//    последняя четверть сна на 40 Гц (яркие/люцидные сновидения под утро)
const Step PROG_DREAMKIT[] = { {10,20},{6,10},{2,150},{4,60},{8,15},{12,15},{15,15},
                               {20,15},{25,15},{40,120} };                        // 435 мин
// 4. Сон совы (~7 ч 50 мин): длительная стимуляция 8 Гц (долгое засыпание),
//    вторая половина ночи на повышенной частоте, рампа к пробуждению
const Step PROG_OWL[]     = { {8,240},{12,180},{15,30},{30,10},{40,10} };         // 470 мин
// 5. Сонная пилюля (~7 ч 35 мин): 8 Гц при засыпании -> дельта -> плато 8 Гц
//    на 4–5 утра (против ночных пробуждений) -> рампа к пробуждению
const Step PROG_PILL[]    = { {8,40},{2,240},{8,90},{2,60},{15,10},{30,10},{40,5} };
// 6. Волны сна (6 ч 40 мин): непрерывное «переливание» 1–8 Гц волнами по 10 мин
//    — для засыпания на тревожных мыслях; цикл 80 мин повторяется всю ночь
const Step PROG_WAVES[]   = { {1,10},{2,10},{4,10},{6,10},{8,10},{6,10},{4,10},{2,10},
                              {1,10},{2,10},{4,10},{6,10},{8,10},{6,10},{4,10},{2,10},
                              {1,10},{2,10},{4,10},{6,10},{8,10},{6,10},{4,10},{2,10},
                              {1,10},{2,10},{4,10},{6,10},{8,10},{6,10},{4,10},{2,10},
                              {1,10},{2,10},{4,10},{6,10},{8,10},{6,10},{4,10},{2,10} }; // 400 мин
// 7. Дневной сон (60 мин): быстрое засыпание -> сразу рампа пробуждения (power nap)
const Step PROG_NAP[]     = { {8,10},{2,15},{4,4},{6,4},{8,4},{10,4},{12,4},{15,4},{30,5},{40,6} };
// 8. Медитация (30 мин, из v2.0): тета -> альфа
const Step PROG_MEDIT[]   = { {4,5},{6,15},{10,10} };
// 9. Пробуждение (рампа будильника, 37 мин): 30 мин подъёма + 7 мин гаммы 40 Гц
const Step PROG_WAKE[]    = { {2,5},{4,5},{6,5},{8,5},{10,5},{15,5},{40,7} };

const uint8_t PROG_WAKE_IDX = 9;              // будильник всегда стартует рампу

const Step*   PROGS[10]    = { PROG_JUST, PROG_BEAR, PROG_CATCH, PROG_DREAMKIT, PROG_OWL,
                               PROG_PILL, PROG_WAVES, PROG_NAP, PROG_MEDIT, PROG_WAKE };
const uint8_t PROGN[10]    = { 5, 15, 12, 10, 5, 7, 40, 10, 3, 7 };
const char*   PROGNAME[10] = { "Просто сон", "Сон медведя", "Ловец снов", "Dream Kit", "Сон совы",
                               "Сонная пилюля", "Волны сна", "Дневной сон", "Медитация", "Пробуждение" };

// Состояние программы
int8_t   progIdx     = -1;      // -1 = ожидание
uint8_t  stepIdx     = 0;
uint32_t stepStart   = 0;
bool     fieldSilent = false;   // слепой тест: программа идёт, поле выключено
// v3.6: рассвет на лампе уже отправлен за эту ночь (см. блок «Лампа GyverLamp2»)
bool     lampSunriseSent = false;
long     lastAlarmDay = -1;
long     lastBedDay   = -1;
// somn-сессия: true только пока ночь запущена через /api/start?i=0. Пока хоть
// один телефон с somn в трекинге шлёт /api/beat раз в минуту — ночь живёт;
// последний выключил (все прекратили биться — глушим через 10 минут).
// Старт из веба или автозапуска под это правило не попадает.
bool     nightManaged = false;
uint32_t lastBeat     = 0;
const uint32_t BEAT_TIMEOUT_MS = 10UL * 60UL * 1000UL;
// Ночь с авто-длительностью: «Просто сон» подгоняется под (будильник − старт),
// рампа пробуждения занимает последние nightWin минут до будильника. План
// строится на старте; если somn/второй телефон присылает более ранний будильник,
// план пересчитывается на лету (replanNight) без перезапуска и без монетки.
Step     nightPlan[5];
uint8_t  nightPlanN      = 0;
bool     nightPlanActive = false;
int      nightAlarmAbs   = -1;     // цель в «абсолютных» минутах (0..2879, через полночь)
int      nightStartMin   = -1;     // минуты дня на старте ночи
uint8_t  nightWinMin     = 15;
uint32_t progStart       = 0;

String alarmHM(int absMin) {
  absMin %= 1440;
  char b[8];
  sprintf(b, "%02d:%02d", absMin / 60, absMin % 60);
  return String(b);
}

// План ночи повторяет форму «Просто сна» оригинала (8 -> 4 -> дельта 2 Гц ->
// рампа 30 -> 40 Гц), но общая длина подгоняется под (будильник − старт), а
// рампа занимает последние win минут. Короткая ночь (< 4 ч) — окно сжимается
// до 10 минут, совсем короткая (< 40 мин) — без рампы вовсе.
void buildNightPlan(int totalMin, int winMin) {
  if (totalMin < 40) {
    nightPlan[0] = { 2.0f, (uint16_t)max(totalMin, 1) };
    nightPlanN = 5;                        // шаги 1..4 нулевые — механика не споткнётся
    for (uint8_t k = 1; k < 5; k++) nightPlan[k] = { 40.0f, 0 };
    nightWinMin = 0;
    return;
  }
  int win = constrain(winMin, 5, 45);
  if (totalMin < 240) win = min(win, 10);
  win = min(win, totalMin / 2);
  int sleep = totalMin - win;
  int i8 = min(18, max(5, sleep / 8));
  int i4 = min(30, max(5, sleep / 6));
  if (i8 + i4 > sleep - 5) {
    i4 = max(0, min(i4, sleep - 5 - i8));
    if (i8 + i4 > sleep - 5) i8 = max(0, sleep - 5 - i4);
  }
  int delta = max(sleep - i8 - i4, 0);
  int r1 = win * 6 / 10;
  nightPlan[0] = { 8.0f,  (uint16_t)i8 };
  nightPlan[1] = { 4.0f,  (uint16_t)i4 };
  nightPlan[2] = { 2.0f,  (uint16_t)delta };
  nightPlan[3] = { 30.0f, (uint16_t)r1 };
  nightPlan[4] = { 40.0f, (uint16_t)max(win - r1, 0) };
  nightPlanN = 5;
  nightWinMin = (uint8_t)win;
}

// Шаги активной программы: у «Просто сна» с авто-планом — nightPlan,
// у остальных — статическая таблица.
const Step* curSteps(uint8_t& n) {
  if (progIdx == 0 && nightPlanActive) { n = nightPlanN; return nightPlan; }
  n = PROGN[progIdx];
  return PROGS[progIdx];
}

void stopProgram() {
  // v3.6: рампу пробуждения остановили раньше времени — гасим и рассвет лампы.
  // Штатное окончание рампы не трогаем: у лампы своё время рассвета и послесвечение.
  if (lampSunriseSent && remainingMin() > 1 &&
      (progIdx == PROG_WAKE_IDX || (progIdx == 0 && nightPlanActive && stepIdx >= 3)))
    lampStop();
  progIdx = -1;
  nightManaged = false;
  nightPlanActive = false;
  nightAlarmAbs = -1;
  fieldSilent = false;
  setField(0.0f);
}

// inheritSilent=true только для будильника, сработавшего ночью: рампа наследует
// слепое/реальное состояние ночи, чтобы не раскрывать слепой тест
void startProgram(int idx, bool inheritSilent) {
  progIdx   = idx;
  stepIdx   = 0;
  stepStart = millis();
  progStart = stepStart;
  nightManaged = false;                        // somn-режим ставит только /api/start?i=0
  if (idx == 0) lampSunriseSent = false;       // новая ночь — рассвет ещё не отправляли
  if (idx == 0 && cfg.blind) {
    fieldSilent = (random(0, 2) == 0);         // монетка 50/50
  } else if (!inheritSilent) {
    fieldSilent = false;
  }
  float hz0 = (idx == 0 && nightPlanActive) ? nightPlan[0].hz : PROGS[idx][0].hz;
  setField(fieldSilent ? 0.0f : hz0);
}

// Пересчёт ночи на лету: somn прислал новый будильник. Правило «ночь идёт по
// самому раннему пробуждению»: цель принимается, только если она раньше
// текущей (возвращает true, если план пересчитан). Полная длина ночи считается
// от фактического старта, план перестраивается, текущая позиция отображается
// на новый план. Монетка и слепота не трогаются.
bool replanNight(int rawAlarmMin, int winMin) {
  if (!nightPlanActive || progIdx != 0) return false;
  int target = rawAlarmMin;
  if (target <= nightStartMin) target += 1440;   // будильник «завтра» относительно старта ночи
  if (nightAlarmAbs >= 0 && target >= nightAlarmAbs) return false;
  int total = target - nightStartMin;
  uint32_t elapsedMs = millis() - progStart;
  if (total <= 0 || elapsedMs >= (uint32_t)total * 60000UL) {
    // будильник оказался в прошлом — гасим ночь
    int fWas = fieldSilent ? 0 : 1;
    stopProgram();
    logRow("auto", "STOP", "", 0, 0, 0, "", "somn: будильник сместился в прошлое", fWas);
    return false;
  }
  buildNightPlan(total, winMin);
  nightAlarmAbs = target;
  uint32_t cum = 0;
  bool placed = false;
  for (uint8_t k = 0; k < nightPlanN; k++) {
    uint32_t next = cum + (uint32_t)nightPlan[k].minutes * 60000UL;
    if (elapsedMs < next) {
      stepIdx   = k;
      stepStart = progStart + cum;
      placed = true;
      break;
    }
    cum = next;
  }
  if (!placed) {                               // время вышло — последний шаг закроет ночь
    stepIdx   = nightPlanN - 1;
    stepStart = progStart + cum;
  }
  setField(fieldSilent ? 0.0f : nightPlan[stepIdx].hz);
  logRow("auto", "ALARM", "", 0, 0, 0, "", "somn: будильник -> " + alarmHM(target) + " (пересчёт)", fieldSilent ? 0 : 1);
  return true;
}

// ---------------- Лампа GyverLamp2 (рассвет на фазе пробуждения) ----------------
// v3.6: кубик не содержит кода лампы — только шлёт HTTP GET на её API
// /api/v1/cube?cmd=sunrise (форк Deep-lamp). Таймаут 2 с: лампа могла
// выключиться, ночному полю это мешать не должно.
// Флаг lampSunriseSent объявлен выше, рядом с прочим состоянием программы.

bool lampCall(const String& url) {
  if (!cfg.lampIP[0] || WiFi.status() != WL_CONNECTED) return false;
  WiFiClient client;
  HTTPClient http;
  http.setTimeout(2000);
  if (!http.begin(client, url)) return false;
  int code = http.GET();
  http.end();
  Serial.print("[lamp] ");
  Serial.print(url);
  Serial.print(" -> ");
  Serial.println(code);
  return code > 0;
}

bool lampSunrise(int minutes) {
  if (minutes < 1) minutes = 1;
  bool ok = lampCall(String("http://") + cfg.lampIP + "/api/v1/cube?cmd=sunrise&min=" +
                     String(minutes) + "&post=10");
  if (ok) lampSunriseSent = true;
  return ok;
}

void lampStop() {
  lampCall(String("http://") + cfg.lampIP + "/api/v1/cube?cmd=stop");
  lampSunriseSent = false;
}

void tickProgram() {
  if (progIdx < 0) return;
  uint8_t n;
  const Step* s = curSteps(n);
  uint32_t elapsedMin = (millis() - stepStart) / 60000UL;
  if (elapsedMin >= s[stepIdx].minutes) {
    stepIdx++;
    if (stepIdx >= n) { stopProgram(); return; }
    stepStart = millis();
    setField(fieldSilent ? 0.0f : s[stepIdx].hz);
    // v3.6: ночная рампа («Просто сон» с авто-планом, шаг 30 Гц) — старт фазы
    // пробуждения, разбуди и лампу. Один раз за ночь.
    if (progIdx == 0 && nightPlanActive && stepIdx == 3 && !lampSunriseSent)
      lampSunrise(nightWinMin);
  }
}

int  remainingMin() {
  if (progIdx < 0) return 0;
  uint8_t n;
  const Step* s = curSteps(n);
  int total = 0;
  for (uint8_t i = stepIdx; i < n; i++) total += s[i].minutes;
  total -= (int)((millis() - stepStart) / 60000UL);
  return total > 0 ? total : 0;
}

// ---------------- Режим теста генератора ----------------
// Прогоняет все частоты прошивки по кругу с подсказками для приложения-
// магнитометра (Metal Detector / Physics Toolbox). Не бросает монетку слепого
// теста и не пишет в дневник — проверять железо можно в любой момент.
struct TestStep { float hz; const char* where; const char* hint; uint8_t seconds; };

const TestStep TESTSEQ[] = {
  {0,   "Пауза",                  "ровная линия без колебаний — база для сравнения", 6},
  {1,   "Волны сна",              "1 колебание/с — стрелка компаса ползёт влево-вправо, считай вслух", 10},
  {1.5, "Сон медведя",            "1,5 кол/с — чуть быстрее; компас ещё различим глазом", 10},
  {2,   "Просто сон, Дневной сон","2 кол/с — считай дёрганья стрелки, они чёткие", 10},
  {4,   "Dream Kit, Медитация",   "4 кол/с — компас мелко дрожит", 10},
  {6,   "Медитация, Дневной сон", "6 кол/с — график магнитометра дрожит, FFT: пик на 6 Гц", 10},
  {8,   "Просто сон, Сон совы",   "8 кол/с — FFT пик на 8 Гц; по описанию оригинала лучшая частота засыпания", 10},
  {10,  "Dream Kit, Медитация",   "10 кол/с — почти дрожь; верь графику FFT, не глазам", 10},
  {12,  "Сон совы, Ловец снов",   "12 кол/с — FFT пик 12 Гц", 10},
  {15,  "Dream Kit, Пробуждение", "15 кол/с — у части телефонов FFT уже начинает врать", 10},
  {20,  "Ловец снов, Dream Kit",  "20 кол/с — глазу недоступно; светодиод на D5 мерцает слишком быстро", 10},
  {25,  "Dream Kit",              "25 кол/с — только мультиметр в режиме Hz", 10},
  {30,  "Просто сон, Сонная пилюля","30 кол/с — светодиод: ровное тусклое свечение", 10},
  {40,  "Пробуждение, Dream Kit", "40 кол/с — ровный полумрак светодиода; телефон алиасит, верь мультиметру", 12},
  {0,   "Финал",                  "поле выключено — линия вернулась к ровной. Тест пройден", 6},
};
const uint8_t TESTN = sizeof(TESTSEQ) / sizeof(TESTSEQ[0]);

bool     testActive = false;
uint8_t  testIdx    = 0;
// testStartedAt: момент старта текущего шага теста. Имя testStart нельзя
// использовать для переменной — в скетче есть ФУНКЦИЯ testStart(), и Arduino
// IDE генерирует прототип «void testStart()», после чего выражение
// «millis() - testStart» перестаёт компилироваться (void в арифметике).
uint32_t testStartedAt = 0;

void testStart() {
  if (progIdx >= 0) stopProgram();        // тест вытесняет запущенную программу
  testActive = true;
  testIdx    = 0;
  testStartedAt = millis();
  setField(TESTSEQ[0].hz);
}

void testStop() {
  testActive = false;
  setField(0.0f);
}

void tickTest() {
  if (!testActive) return;
  if ((millis() - testStartedAt) / 1000UL >= TESTSEQ[testIdx].seconds) {
    testIdx++;
    if (testIdx >= TESTN) { testStop(); return; }
    testStartedAt = millis();
    setField(TESTSEQ[testIdx].hz);
  }
}

// ---------------- OTA-обновление прошивки по Wi-Fi (v3.5) ----------------
// Страница /update без пароля: кубик живёт в домашней Wi-Fi сети, прошить
// может только тот, кто к ней подключён. История: v3.3 — всплывающий Basic
// Auth (не показывался на части телефонов), v3.4 — пароль в форме, v3.5 —
// пароль убран совсем по пожеланию владельца. Перед прошивкой тест,
// программы и поле глушатся автоматически.
static bool otaUploading = false;

void otaUpload() {                             // вызывается на каждый кусок POST
  HTTPUpload& up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    otaUploading = true;
    testStop();                                // тишина перед прошивкой
    if (progIdx >= 0) stopProgram();
    setField(0.0f);
    size_t maxSketch = ESP.getFreeSketchSpace();
    if (!Update.begin(maxSketch)) Update.printError(Serial);
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (Update.write(up.buf, up.currentSize) != up.currentSize) Update.printError(Serial);
  } else if (up.status == UPLOAD_FILE_END) {
    if (Update.end(true))
      Serial.printf("[OTA] Готово: %u байт, перезагрузка...\n", up.totalSize);
  }
}

void handleOtaPage() {
  String s = head("Обновление", false);
  s += "<h1>Обновление прошивки (OTA)</h1>";
  s += "<p>Выбери файл прошивки (.bin) и нажми «Обновить». Поле и программы выключаются "
       "автоматически, после загрузки кубик сам перезагрузится.</p>";
  s += "<form method=POST action=/update enctype=multipart/form-data>";
  s += "<label>Файл прошивки (.bin)<input type=file name=firmware accept=.bin></label>";
  s += "<input class=btn type=submit value='Обновить'></form>";
  s += "<p class=muted style='margin-top:14px'>Пароль не нужен: обновление доступно только устройствам "
       "твоей домашней Wi-Fi сети. Не закрывай страницу, пока не появится «Прошивка загружена» "
       "(~30–60 с). Текущая версия — на странице Настройки.</p>";
  s += foot();
  server.send(200, "text/html; charset=utf-8", s);
}

void handleOtaResult() {
  if (Update.isFinished() && !Update.hasError()) {
    String s = head("Обновление", false);
    s += "<h1>Прошивка загружена</h1><p>Кубик перезагружается…</p>";
    s += "<p><a href=/>Через минуту обнови страницу управления</a></p>" + foot();
    server.send(200, "text/html; charset=utf-8", s);
    delay(1000);
    ESP.restart();
  } else {
    String err = "Ошибка OTA, код " + String(Update.getError());
    Update.printError(Serial);
    server.send(500, "text/plain; charset=utf-8", err);
    Update.clearError();
  }
}

// ---------------- Время ----------------
bool timeValid() { return time(nullptr) > 100000; }

String nowHM() {
  time_t t = time(nullptr);
  struct tm tv; localtime_r(&t, &tv);
  char b[8]; strftime(b, sizeof(b), "%H:%M", &tv);
  return String(b);
}

String nowDate() {
  time_t t = time(nullptr);
  struct tm tv; localtime_r(&t, &tv);
  char b[16]; strftime(b, sizeof(b), "%Y-%m-%d", &tv);
  return String(b);
}

// ---------------- Дневник ----------------
// CSV: date,time,user,event,bedtime,q_sleep,q_wake,q_morning,dreams,note,field
// user: user1 / user2; event: BED, SURVEY, SLEEP, ALARM; field: 1/0/-1
// v3.5: q_morning («самочувствие за день») заполняется в вечерней записи BED,
// в утреннем опросе SURVEY этот столбец всегда 0.
void ensureDiary() {
  if (LittleFS.exists("/diary.csv")) return;
  File f = LittleFS.open("/diary.csv", "w");
  if (!f) return;
  f.println("date,time,user,event,bedtime,q_sleep,q_wake,q_morning,dreams,note,field");
  f.close();
}

String sanitize(String s) {
  s.replace(",", " ");
  s.replace("\"", "'");
  s.replace("\r", " ");
  s.replace("\n", " ");
  return s;
}

void logRow(const char* user, const char* event, const char* bedtime,
            int qs, int qw, int qm, const String& dreams,
            const String& note, int field) {
  time_t t = time(nullptr);
  struct tm tv; localtime_r(&t, &tv);
  char date[16], hm[8];
  strftime(date, sizeof(date), "%Y-%m-%d", &tv);
  strftime(hm,   sizeof(hm),   "%H:%M",   &tv);
  File f = LittleFS.open("/diary.csv", "a");
  if (!f) return;
  f.printf("%s,%s,%s,%s,%s,%d,%d,%d,%s,%s,%d\n",
           date, hm, user, event, bedtime, qs, qw, qm,
           sanitize(dreams).c_str(), sanitize(note).c_str(), field);
  f.close();
}

// v3.5: повторная запись того же события (двойное нажатие «записать отбой»)
// не создаёт вторую строку: строка с той же датой, пользователем и типом
// события заменяется новой. Возвращает true, если запись уже была (её
// обновили) — страничка-подтверждение об этом честно сообщает.
bool upsertDiaryRow(const char* user, const char* event, const String& row) {
  time_t t = time(nullptr);
  struct tm tv; localtime_r(&t, &tv);
  char today[16]; strftime(today, sizeof(today), "%Y-%m-%d", &tv);
  String todayS(today);
  File f = LittleFS.open("/diary.csv", "r");
  String out; bool existed = false;
  if (f) {
    while (f.available()) {
      String line = f.readStringUntil('\n');
      line.trim();
      if (!line.length() || line.startsWith("date,")) continue;
      String p[11]; splitCsv(line, p);
      if (p[0] == todayS && p[2] == user && p[3] == event) { existed = true; continue; }
      out += line + "\n";
    }
    f.close();
  }
  out += row + "\n";
  File w = LittleFS.open("/diary.csv", "w");
  if (w) { w.print(out); w.close(); }
  return existed;
}

// v3.5: выбранный в формах дневника пользователь запоминается по куке
// dcu=userN (год). На странице настроек имя можно сменить — кука хранит
// только номер, поэтому автоподстановка переживёт переименование.
// v3.6: пользователей четыре (user1..user4).
String cookieUser() {
  if (!server.hasHeader("Cookie")) return "";
  String c = server.header("Cookie");
  int i = c.indexOf("dcu=");
  if (i < 0) return "";
  c = c.substring(i + 4);
  int e = c.indexOf(';');
  if (e >= 0) c = c.substring(0, e);
  c.trim();
  if (c == "user1" || c == "user2" || c == "user3" || c == "user4") return c;
  return "";
}

int userIndex(const String& tok) {
  if (tok == "user2") return 1;
  if (tok == "user3") return 2;
  if (tok == "user4") return 3;
  return 0;
}

const char* userTok(int idx) {
  switch (idx & 3) {
    case 1: return "user2";
    case 2: return "user3";
    case 3: return "user4";
  }
  return "user1";
}

String userSelect() {                          // select пользователя, дефолт по куке
  int cur = userIndex(cookieUser());
  String s = "<select name=u>";
  const char* names[4] = { cfg.user1, cfg.user2, cfg.user3, cfg.user4 };
  for (int u = 0; u < 4; u++)
    s += "<option value=" + String(u) + (u == cur ? " selected" : "") + ">" + String(names[u]) + "</option>";
  return s + "</select>";
}

void splitCsv(const String& line, String p[11]) {
  int from = 0;
  for (int i = 0; i < 10; i++) {
    int c = line.indexOf(',', from);
    if (c < 0) {
      p[i] = line.substring(from);
      for (int j = i + 1; j < 11; j++) p[j] = "";
      return;
    }
    p[i] = line.substring(from, c);
    from = c + 1;
  }
  p[10] = line.substring(from);
}

String userName(const String& tok) {
  if (tok == "user1") return String(cfg.user1);
  if (tok == "user2") return String(cfg.user2);
  if (tok == "user3") return String(cfg.user3);
  if (tok == "user4") return String(cfg.user4);
  return tok;
}

String eventName(const String& tok) {
  if (tok == "BED")    return "Лёг спать";
  if (tok == "SURVEY") return "Утренний опрос";
  if (tok == "SLEEP")  return "Ночь: старт";
  if (tok == "ALARM")  return "Будильник-рампа";
  return tok;
}

String fieldStr(const String& tok) {
  if (tok == "1") return "вкл";
  if (tok == "0") return "выкл";
  return "–";
}

// ---------------- Планировщик (будильник + автозапуск ночи) ----------------
void tickScheduler() {
  if (!timeValid()) return;
  time_t t = time(nullptr);
  struct tm tv; localtime_r(&t, &tv);
  int nowMin  = tv.tm_hour * 60 + tv.tm_min;
  long dayKey = (long)(tv.tm_year + 1900) * 1000 + tv.tm_yday;

  // Будильник-рампа: старт за 30 мин до времени будильника
  if (cfg.alarmOn) {
    int startMin = cfg.alarmH * 60 + cfg.alarmM - 30;
    if (startMin < 0) startMin += 1440;
    int diff = (nowMin - startMin + 1440) % 1440;
    if (diff < 37 && lastAlarmDay != dayKey &&
        (progIdx < 0 || (progIdx == 0 && !nightPlanActive))) {
      // Ночь с авто-планом рампу не перебивает: её собственная рампа уже
      // заканчивается ровно к будильнику.
      lastAlarmDay = dayKey;
      startProgram(PROG_WAKE_IDX, true);        // наследует слепое состояние ночи
      logRow("auto", "ALARM", nowHM().c_str(), 0, 0, 0, "", "", fieldSilent ? 0 : 1);
      lampSunrise(37);                          // v3.6: рассвет на лампе — старт фазы пробуждения
    }
  }

  // Автозапуск «Засыпания» в заданное время
  if (cfg.bedOn) {
    int bedMin = cfg.bedH * 60 + cfg.bedM;
    int diff = (nowMin - bedMin + 1440) % 1440;
    if (diff < 2 && lastBedDay != dayKey && progIdx != 0) {
      lastBedDay = dayKey;
      if (cfg.alarmOn && timeValid()) {        // авто-план: длина ночи до будильника
        time_t t = time(nullptr);
        struct tm tv;
        localtime_r(&t, &tv);
        int nowMin = tv.tm_hour * 60 + tv.tm_min;
        int target = cfg.alarmH * 60 + cfg.alarmM;
        if (target <= nowMin) target += 1440;
        buildNightPlan(target - nowMin, cfg.wakeWin);
        nightPlanActive = true;
        nightAlarmAbs   = target;
        nightStartMin   = nowMin;
        startProgram(0, false);
        logRow("auto", "SLEEP", "auto", 0, 0, 0, "", "авто " + alarmHM(target) + "+" + String(nightWinMin) + "м", fieldSilent ? 0 : 1);
      } else {
        startProgram(0, false);
        logRow("auto", "SLEEP", "auto", 0, 0, 0, "", "авто", fieldSilent ? 0 : 1);
      }
    }
  }
}

// somn-сессия: «первый запустил, последний выключил». Пока /api/beat приходит
// хотя бы от одного телефона в трекинге — ночь продолжается; 10 минут тишины
// означают, что все трекинги завершились (или телефоны умерли) — глушим поле.
// Ночь, запущенная из веба или автозапуском, не под этим правилом.
void tickNightWatch() {
  if (!nightManaged || progIdx != 0) return;
  if (millis() - lastBeat > BEAT_TIMEOUT_MS) {
    int fWas = fieldSilent ? 0 : 1;
    stopProgram();
    logRow("auto", "STOP", "", 0, 0, 0, "", "somn: все трекинги завершены (таймаут)", fWas);
  }
}

// ---------------- Веб-интерфейс ----------------
String connStr() {
  if (WiFi.status() == WL_CONNECTED)
    return "WiFi: " + WiFi.SSID() + " · " + WiFi.localIP().toString();
  return "точка доступа DeepCube (пароль sleep123)";
}

String head(const char* title, uint8_t refreshSec) {
  String s = "<!doctype html><html><head><meta charset=utf-8>"
             "<meta name=viewport content='width=device-width,initial-scale=1'>"
             "<title>"; s += title; s += "</title>";
  if (refreshSec) { s += "<meta http-equiv=refresh content=" + String(refreshSec) + ">"; }
  s += "<style>"
       "body{background:#11151a;color:#dfe6ee;font-family:system-ui,sans-serif;padding:14px;max-width:640px;margin:0 auto}"
       "h1{font-size:1.35rem;margin:.2rem 0}h2{font-size:1.05rem;margin:18px 0 6px}"
       ".muted{color:#8fa0b3;font-size:.9rem}"
       ".btn{display:block;box-sizing:border-box;width:100%;padding:14px;margin:10px 0;font-size:1.05rem;"
       "border-radius:12px;border:0;background:#2b3a4d;color:#fff;text-align:center;text-decoration:none}"
       ".btn.red{background:#6b2f2f}.btn.green{background:#2f5e3a}"
       "input,select{box-sizing:border-box;padding:10px;margin:4px 0;border-radius:8px;"
       "border:1px solid #3a4a5c;background:#1a2129;color:#fff;font-size:1rem;max-width:100%}"
       "label{display:block;margin-top:10px}"
       "table{width:100%;border-collapse:collapse;font-size:.8rem}"
       "td,th{border-bottom:1px solid #2a3542;padding:5px 3px;text-align:left}"
       ".cur td{background:#24354a}"
       ".big{font-size:2.2rem;font-weight:700;margin:6px 0}"
       ".bar{height:8px;background:#1a2129;border-radius:4px;overflow:hidden;margin:8px 0}"
       ".bar div{height:100%;background:#2f5e3a}"
       ".nav a{color:#7fb2ff;margin-right:14px}"
       "</style></head><body>"
       "<div class=nav><a href=/>Управление</a><a href=/diary>Дневник</a>"
       "<a href=/test>Тест</a><a href=/settings>Настройки</a><a href=/update>Обновление</a>"
       "<a href=/wifi>WiFi</a></div>";
  return s;
}

String foot() { return "</body></html>"; }

String fmtRemaining(int min) {
  if (min < 60) return String(min) + " мин";
  return String(min / 60) + " ч " + String(min % 60) + " мин";
}

void handleRoot() {
  String s = head("DeepCube", 15);
  s += "<h1>DeepCube</h1>";
  s += "<div class=muted>" + (timeValid() ? nowHM() + " · " : String("время не синхронизировано · ")) + connStr() + "</div>";

  if (progIdx >= 0) {
    uint8_t n;
    const Step* cs = curSteps(n);
    s += "<p>Идёт программа <b>«" + String(PROGNAME[progIdx]) + "»</b>, шаг " +
         String(stepIdx + 1) + "/" + String(n) + ", " +
         String(cs[stepIdx].hz, 1) + " Гц, осталось " +
         fmtRemaining(remainingMin());
    if (progIdx == 0 && nightPlanActive)
      s += " · ночь до " + alarmHM(nightAlarmAbs) + ", окно " + String(nightWinMin) + " мин";
    if (!cfg.blind) s += " (поле " + String(fieldSilent ? "выкл" : "вкл") + ")";
    s += "</p>";
  } else {
    s += "<p class=muted>Режим ожидания.</p>";
  }
  if (testActive)
    s += "<p>Идёт <b>тест генератора</b>: " + String(TESTSEQ[testIdx].hz, 1) +
         " Гц, шаг " + String(testIdx + 1) + "/" + String(TESTN) +
         " — <a href=/test>открыть</a></p>";

  String bedStr = cfg.bedOn ? String(cfg.bedH) + ":" + (cfg.bedM < 10 ? "0" : "") + cfg.bedM : String("выкл");
  String alStr  = cfg.alarmOn ? String(cfg.alarmH) + ":" + (cfg.alarmM < 10 ? "0" : "") + cfg.alarmM : String("выкл");
  s += "<p class=muted>Автостарт ночи: " + bedStr + " · будильник: " + alStr + "</p>";
  if (cfg.blind)
    s += "<p class=muted>Слепой тест включён: старт «Просто сон» ночью подбрасывает монетку 50/50, "
         "факт каждой ночи — в CSV. Проверки железа — через <a href=/test>Тест</a>, он не влияет на жребий.</p>";

  s += "<h2>Ночные программы (оригинал deep·r)</h2>";
  for (int i = 0; i <= 7; i++)
    s += "<a class=btn href='/p?i=" + String(i) + "'>▶ " + PROGNAME[i] + "</a>";
  s += "<h2>Днём</h2>";
  for (int i = 8; i < 10; i++)
    s += "<a class=btn href='/p?i=" + String(i) + "'>▶ " + PROGNAME[i] + "</a>";
  s += "<a class='btn red' href=/stop>■ Стоп</a>";
  s += foot();
  server.send(200, "text/html; charset=utf-8", s);
}

void handleProgram() {
  int i = server.arg("i").toInt();
  if (i >= 0 && i < 10) {
    if (testActive) testStop();
    // «Просто сон» уже идёт — перезапуск запрещён: он бросил бы монету слепого
    // теста заново и сдвинул профиль ночи. Защита и от двойного старта из somn.
    if (i == 0 && progIdx == 0) {
      server.sendHeader("Location", "/", true);
      server.send(303);
      return;
    }
    // Веб-старт ночи: если в настройках задан будильник — длительность
    // подгоняется под него (авто-план), иначе — фиксированный профиль 8 ч.
    String note = "вручную";
    if (i == 0 && cfg.alarmOn && timeValid()) {
      time_t t = time(nullptr);
      struct tm tv;
      localtime_r(&t, &tv);
      int nowMin = tv.tm_hour * 60 + tv.tm_min;
      int target = cfg.alarmH * 60 + cfg.alarmM;
      if (target <= nowMin) target += 1440;
      buildNightPlan(target - nowMin, cfg.wakeWin);
      nightPlanActive = true;
      nightAlarmAbs   = target;
      nightStartMin   = nowMin;
      note = "веб " + alarmHM(target) + "+" + String(nightWinMin) + "м";
    }
    startProgram(i, false);
    if (i == 0) logRow("auto", "SLEEP", "manual", 0, 0, 0, "", note, fieldSilent ? 0 : 1);
    if (i == PROG_WAKE_IDX) lampSunrise(37);   // v3.6: ручной старт рампы — тоже рассвет на лампе
  }
  server.sendHeader("Location", "/", true);
  server.send(303);
}

void handleStop() {
  if (testActive) testStop();
  if (progIdx >= 0) {
    int fWas = fieldSilent ? 0 : 1;
    stopProgram();
    logRow("auto", "STOP", "", 0, 0, 0, "", "стоп: веб", fWas);
  }
  server.sendHeader("Location", "/", true);
  server.send(303);
}

// ---------------- Тест генератора (/test) ----------------
void handleTest() {
  String s = head("Тест генератора", testActive ? 2 : 0);
  s += "<h1>Тест генератора поля</h1>";
  s += "<p class=muted>Прогон всех частот прошивки с подсказками для приложения-магнитометра "
       "(<b>Metal Detector</b> или Physics Toolbox Sensor Suite). Держи телефон в 20–30 см от "
       "торца катушки. Тест не бросает монетку слепого теста и не пишет в дневник.</p>";

  if (testActive) {
    const TestStep& ts = TESTSEQ[testIdx];
    uint32_t elapsed = (millis() - testStartedAt) / 1000UL;
    uint32_t left = elapsed >= ts.seconds ? 0 : ts.seconds - elapsed;
    s += "<div class=big>" + String(ts.hz, 1) + " Гц</div>";
    s += "<p><b>" + String(ts.where) + "</b></p>";
    s += "<p>В магнитометре должно быть: " + String(ts.hint) + "</p>";
    s += "<div class=bar><div style='width:" + String(100 - 100L * left / ts.seconds) + "%'></div></div>";
    s += "<p class=muted>Шаг " + String(testIdx + 1) + "/" + String(TESTN) +
         " · осталось " + String(left) + " с · страница обновляется сама</p>";
    s += "<a class='btn red' href=/test/stop>■ Остановить тест</a>";
  } else {
    s += "<p class=muted>Последовательность: 15 шагов по 6–12 с (пауза, все частоты 1–40 Гц, финал) — "
         "всего около 3 минут. Запуск остановит текущую программу, если она идёт.</p>";
    s += "<a class='btn green' href=/test/start>▶ Запустить тест</a>";
  }

  s += "<h2>Что должно быть в детекторе</h2><table><tr><th>Частота</th><th>Где встречается</th><th>Ожидание в магнитометре</th></tr>";
  for (uint8_t i = 0; i < TESTN; i++) {
    s += String("<tr") + (testActive && i == testIdx ? " class=cur>" : ">") +
         "<td>" + (TESTSEQ[i].hz ? String(TESTSEQ[i].hz, 1) + " Гц" : String("—")) + "</td><td>" +
         TESTSEQ[i].where + "</td><td>" + TESTSEQ[i].hint + "</td></tr>";
  }
  s += "</table>";
  s += "<p class=muted>Низкие частоты (1–4 Гц): стрелка компаса дёргается в такт. "
       "Средние (6–15 Гц): график/FFT магнитометра показывает пик. "
       "Высокие (20–40 Гц): телефон врёт (алиасинг) — сверяй мультиметром в режиме Hz "
       "на D5 или светодиодом на затворе.</p>";
  s += foot();
  server.send(200, "text/html; charset=utf-8", s);
}

void handleTestStart() {
  testStart();
  server.sendHeader("Location", "/test", true);
  server.send(303);
}

void handleTestStop() {
  testStop();
  server.sendHeader("Location", "/test", true);
  server.send(303);
}

// ---------------- JSON API для внешних пультов (somn) ----------------
// Достаточно для форка somn (feature/cube) и любых скриптов. CORS открыт —
// для нативного приложения он не нужен, но не мешает браузерным опытам.
void apiHeaders() { server.sendHeader("Access-Control-Allow-Origin", "*"); }

void handleApiStatus() {
  apiHeaders();
  // Слепота: если идёт ночной слепой запуск (idx 0) или унаследовавшая жребий
  // рампа будильника — факт включения поля наружу не отдаётся (silent = -1).
  bool blindNow = cfg.blind && (progIdx == 0 || progIdx == PROG_WAKE_IDX);
  String s = "{\"ok\":1";
  s += ",\"fw\":\"" + String(FW_VERSION) + "\"";
  s += ",\"prog\":" + String(progIdx);
  s += ",\"progname\":\"" + String(progIdx >= 0 ? PROGNAME[progIdx] : "") + "\"";
  uint8_t nSteps = 0;
  float   curHz  = 0.0f;
  if (progIdx >= 0) {
    const Step* cs = curSteps(nSteps);
    curHz = cs[stepIdx].hz;
  }
  s += ",\"step\":" + String(progIdx >= 0 ? stepIdx + 1 : 0);
  s += ",\"steps\":" + String(progIdx >= 0 ? nSteps : 0);
  s += ",\"hz\":" + String(curHz, 1);
  s += ",\"remain_min\":" + String(remainingMin());
  s += ",\"alarm\":\"" + String(progIdx == 0 && nightPlanActive ? alarmHM(nightAlarmAbs) : String("")) + "\"";
  s += ",\"wake_win\":" + String(progIdx == 0 && nightPlanActive ? nightWinMin : cfg.wakeWin);
  s += ",\"blind\":" + String(cfg.blind ? 1 : 0);
  s += ",\"lamp\":\"" + String(cfg.lampIP) + "\"";
  // v3.6.1: имена пользователей дневника — somn показывает их в селекте
  // «кто с этим телефоном» и пишет опросник через /api/diary под своим.
  s += ",\"u1\":\"" + String(cfg.user1) + "\"";
  s += ",\"u2\":\"" + String(cfg.user2) + "\"";
  s += ",\"u3\":\"" + String(cfg.user3) + "\"";
  s += ",\"u4\":\"" + String(cfg.user4) + "\"";
  s += ",\"blind_night\":" + String(blindNow ? 1 : 0);
  s += ",\"silent\":" + String(blindNow ? -1 : (fieldSilent ? 1 : 0));
  s += ",\"time\":\"" + (timeValid() ? nowHM() : String("--:--")) + "\"";
  s += ",\"test\":{\"active\":" + String(testActive ? 1 : 0);
  s += ",\"idx\":" + String(testIdx);
  s += ",\"hz\":" + String(testActive ? TESTSEQ[testIdx].hz : 0.0f, 1);
  s += ",\"where\":\"" + String(testActive ? TESTSEQ[testIdx].where : "") + "\"";
  s += ",\"hint\":\"" + String(testActive ? TESTSEQ[testIdx].hint : "") + "\"";
  s += ",\"left_s\":" + String(testActive
           ? (uint32_t)((millis() - testStartedAt) / 1000UL >= TESTSEQ[testIdx].seconds
                            ? 0 : TESTSEQ[testIdx].seconds - (millis() - testStartedAt) / 1000UL)
           : 0);
  s += "}";
  if (WiFi.status() == WL_CONNECTED) {
    s += ",\"ip\":\"" + WiFi.localIP().toString() + "\"";
    s += ",\"rssi\":" + String(WiFi.RSSI());
  }
  s += ",\"heap\":" + String(ESP.getFreeHeap());
  s += "}";
  server.send(200, "application/json; charset=utf-8", s);
}

void handleApiStart() {
  apiHeaders();
  int i = server.arg("i").toInt();
  // Параметры будильника ah/am (опционально w — окно пробуждения 5–45 мин):
  // длительность «Просто сна» подгоняется под (будильник − фактический старт),
  // рампа пробуждения занимает последние w минут. Без ah/am — фиксированный
  // профиль 8 ч, как в оригинале.
  int ah = server.arg("ah").toInt(), am = server.arg("am").toInt();
  bool hasAlarm = server.hasArg("ah") && server.hasArg("am") &&
                  ah >= 0 && ah < 24 && am >= 0 && am < 60 && timeValid();
  int w = server.arg("w").toInt();
  bool hasW = w >= 5 && w <= 45;
  if (i >= 0 && i < 10) {
    // Двойной старт ночной программы — no-op: монета не перебрасывается, профиль
    // ночи продолжается с того же места. Важно для somn-автоматики, которая
    // стартует «Просто сон» и на отходе ко сну, и на детекте засыпания — кубик
    // сам гарантирует ровно один старт за ночь. Второй телефон с более ранним
    // будильником пересчитывает план: ночь идёт по самому раннему пробуждению.
    if (i == 0 && progIdx == 0) {
      lastBeat = millis();                     // второй телефон подключился к ночи
      String extra = "";
      if (hasAlarm) {
        if (!nightPlanActive) {
          // Ночь шла по фиксированному профилю (веб/автостарт без будильника) —
          // переводим её на авто-план. Монетка уже брошена — не трогаем.
          time_t t = time(nullptr);
          struct tm tv;
          localtime_r(&t, &tv);
          int nowMin = tv.tm_hour * 60 + tv.tm_min;
          int elapsedMin = (millis() - progStart) / 60000UL;
          int startMin = nowMin - elapsedMin;
          while (startMin < 0) startMin += 1440;
          nightStartMin   = startMin;
          nightPlanActive = true;
          nightAlarmAbs   = 32767;             // первый будильник ночи — принимаем любой
        }
        if (replanNight(ah * 60 + am, hasW ? w : cfg.wakeWin))
          extra = ",\"alarm\":\"" + alarmHM(nightAlarmAbs) + "\",\"replan\":1";
        else if (nightPlanActive && nightAlarmAbs >= 0 && nightAlarmAbs != 32767)
          extra = ",\"alarm\":\"" + alarmHM(nightAlarmAbs) + "\",\"replan\":0";
      }
      server.send(200, "application/json; charset=utf-8",
                  "{\"ok\":1,\"prog\":0,\"already\":1" + extra + "}");
      return;
    }
    if (testActive) testStop();
    String note = "somn/api";
    if (i == 0 && hasAlarm) {
      time_t t = time(nullptr);
      struct tm tv;
      localtime_r(&t, &tv);
      int nowMin = tv.tm_hour * 60 + tv.tm_min;
      int target = ah * 60 + am;
      if (target <= nowMin) target += 1440;
      buildNightPlan(target - nowMin, hasW ? w : cfg.wakeWin);
      nightPlanActive = true;
      nightAlarmAbs   = target;
      nightStartMin   = nowMin;
      note = "somn/api " + alarmHM(target) + "+" + String(nightWinMin) + "м";
    }
    startProgram(i, false);
    if (i == 0) {
      nightManaged = true;                     // somn-сессия: живёт на /api/beat
      lastBeat = millis();
      logRow("auto", "SLEEP", "manual", 0, 0, 0, "", note, fieldSilent ? 0 : 1);
    }
    if (i == PROG_WAKE_IDX) lampSunrise(37);   // v3.6: рампа через API — рассвет на лампе
    String extra = (i == 0 && nightPlanActive)
        ? ",\"alarm\":\"" + alarmHM(nightAlarmAbs) + "\",\"win\":" + String(nightWinMin)
        : "";
    server.send(200, "application/json; charset=utf-8",
                "{\"ok\":1,\"prog\":" + String(i) + extra + "}");
  } else {
    server.send(400, "application/json; charset=utf-8", "{\"ok\":0,\"err\":\"bad index\"}");
  }
}

void handleApiStop() {
  apiHeaders();
  if (testActive) testStop();
  if (progIdx >= 0) {
    int fWas = fieldSilent ? 0 : 1;
    stopProgram();
    logRow("auto", "STOP", "", 0, 0, 0, "", "стоп: somn", fWas);
  }
  server.send(200, "application/json; charset=utf-8", "{\"ok\":1}");
}

// Heartbeat somn-сессии: раз в минуту, пока идёт хоть один трекинг сна
// (первый запустил — последний выключил). Ничего не включает и не бросает.
void handleApiBeat() {
  apiHeaders();
  lastBeat = millis();
  server.send(200, "application/json; charset=utf-8", "{\"ok\":1}");
}

// Живой перенос будильника идущей ночи (somn передвинул будильник / второй
// телефон лёг с другим подъёмом). Ночь идёт по самому раннему пробуждению:
// более ранний будильник пересчитывает план, более поздний игнорируется.
void handleApiAlarm() {
  apiHeaders();
  int ah = server.arg("ah").toInt(), am = server.arg("am").toInt();
  if (!server.hasArg("ah") || !server.hasArg("am") || ah < 0 || ah > 23 || am < 0 || am > 59) {
    server.send(400, "application/json; charset=utf-8", "{\"ok\":0,\"err\":\"need ah=0..23&am=0..59\"}");
    return;
  }
  int w = server.arg("w").toInt();
  bool hasW = w >= 5 && w <= 45;
  bool applied = false;
  String cur = "";
  if (progIdx == 0 && nightPlanActive) {
    if (replanNight(ah * 60 + am, hasW ? w : cfg.wakeWin)) applied = true;
    cur = alarmHM(nightAlarmAbs);
  }
  String extra = (progIdx == 0 && nightPlanActive) ? ",\"win\":" + String(nightWinMin) : "";
  server.send(200, "application/json; charset=utf-8",
              "{\"ok\":1,\"applied\":" + String(applied ? 1 : 0) +
              ",\"alarm\":\"" + cur + "\"" + extra +
              ",\"remain_min\":" + String(remainingMin()) + "}");
}

void handleApiTestStart() {
  apiHeaders();
  testStart();
  server.send(200, "application/json; charset=utf-8", "{\"ok\":1,\"steps\":" + String(TESTN) + "}");
}

void handleApiTestStop() {
  apiHeaders();
  testStop();
  server.send(200, "application/json; charset=utf-8", "{\"ok\":1}");
}

// RE-08 (20.12.2026): JSON API дневника для somn — телефон пишет опросник
// (и отбой) от имени выбранного в приложении пользователя. Так четыре
// пользователя могут по-очереди пользоваться кубом, а записи из somn
// попадают в дневник каждому под своим именем, а не под тем, что выбрано
// в веб-интерфейсе на кубе.
//   GET /api/diary?u=user1..4&event=SURVEY&qs=1..5&qw=1..5&dr=да|нет&nt=...
//   GET /api/diary?u=user1..4&event=BED&t=HH:MM&qm=1..5
// Формат строк тот же, что у /logbed и /logmorning; повторная запись за
// тот же день того же события обновляет строку (upsertDiaryRow).
void handleApiDiary() {
  apiHeaders();
  String uTok = server.arg("u");
  if (uTok != "user1" && uTok != "user2" && uTok != "user3" && uTok != "user4") {
    server.send(400, "application/json; charset=utf-8", "{\"ok\":0,\"err\":\"need u=user1..user4\"}");
    return;
  }
  String event = server.arg("event");
  event.toUpperCase();
  if (event != "SURVEY" && event != "BED") {
    server.send(400, "application/json; charset=utf-8", "{\"ok\":0,\"err\":\"need event=SURVEY|BED\"}");
    return;
  }
  const char* user = userTok(userIndex(uTok));
  time_t tt = time(nullptr);
  struct tm tv; localtime_r(&tt, &tv);
  char date[16], hm[8];
  strftime(date, sizeof(date), "%Y-%m-%d", &tv);
  strftime(hm,   sizeof(hm),   "%H:%M",   &tv);
  String row;
  if (event == "SURVEY") {
    int qs = constrain(server.arg("qs").toInt(), 1, 5);
    int qw = constrain(server.arg("qw").toInt(), 1, 5);
    String dr = sanitize(server.arg("dr"));
    String nt = sanitize(server.arg("nt"));
    row = String(date) + "," + hm + "," + user + ",SURVEY,," +
          String(qs) + "," + String(qw) + ",0," + dr + "," + nt + ",-1";
  } else {
    String t = server.arg("t");
    if (t.length() < 4) t = nowHM();
    int qm = server.arg("qm").toInt();
    if (qm < 1 || qm > 5) qm = 3;
    row = String(date) + "," + hm + "," + user + ",BED," + t + ",0,0," +
          String(qm) + ",,,-1";
  }
  bool existed = upsertDiaryRow(user, event.c_str(), row);
  server.send(200, "application/json; charset=utf-8",
              String("{\"ok\":1,\"updated\":") + (existed ? 1 : 0) +
              ",\"user\":\"" + user + "\"}");
}

void handleSettings() {
  String s = head("Настройки", false);
  s += "<h1>Настройки</h1>";
  s += "<p>Прошивка: <b>v" + String(FW_VERSION) + "</b> · "
       "<a href=/update>Обновление по Wi-Fi (OTA)</a></p>";
  s += "<form action=/save>";
  s += "<label>Имя пользователя 1<input name=u1 value='" + String(cfg.user1) + "'></label>";
  s += "<label>Имя пользователя 2<input name=u2 value='" + String(cfg.user2) + "'></label>";
  s += "<label>Имя пользователя 3<input name=u3 value='" + String(cfg.user3) + "'></label>";
  s += "<label>Имя пользователя 4<input name=u4 value='" + String(cfg.user4) + "'></label>";
  s += "<label>IP лампы GyverLamp2 (рассвет на пробуждении), напр. 192.168.1.50<input name=lampip value='" + String(cfg.lampIP) + "'></label>";
  char al[8], bd[8];
  sprintf(al, "%02u:%02u", cfg.alarmH, cfg.alarmM);
  sprintf(bd, "%02u:%02u", cfg.bedH, cfg.bedM);
  s += "<label>Будильник-рампа (время подъёма)<input type=time name=al value='" + String(al) + "'></label>";
  s += "<label><input type=checkbox name=alon" + String(cfg.alarmOn ? " checked" : "") + "> Включить будильник</label>";
  s += "<label>Автозапуск «Засыпания» (время)<input type=time name=bed value='" + String(bd) + "'></label>";
  s += "<label><input type=checkbox name=bedon" + String(cfg.bedOn ? " checked" : "") + "> Включить автозапуск</label>";
  s += "<label>Часовой пояс (UTC+)<select name=tz>";
  for (int z = 2; z <= 12; z++)
    s += "<option value=" + String(z) + (cfg.tz == z ? " selected" : "") + ">" + String(z) + "</option>";
  s += "</select></label>";
  s += "<label><input type=checkbox name=blind" + String(cfg.blind ? " checked" : "") + "> Слепой тест: ночью поле случайно вкл/выкл (50/50)</label>";
  s += "<label>Окно пробуждения «Просто сна», минут (5–45)<input type=number name=ww min=5 max=45 value='" + String(cfg.wakeWin) + "'></label>";
  s += "<input class=btn type=submit value='Сохранить'></form>";
  s += "<p class=muted>Лампа: проверка связи — <a href=/lamp/test>пробный рассвет на 1 минуту</a>. Команда уходит, когда стартует рампа пробуждения (будильник или утренняя рампа ночи).</p>";
  s += foot();
  server.send(200, "text/html; charset=utf-8", s);
}

void handleSave() {
  if (server.hasArg("u1")) strncpy(cfg.user1, server.arg("u1").c_str(), sizeof(cfg.user1) - 1);
  if (server.hasArg("u2")) strncpy(cfg.user2, server.arg("u2").c_str(), sizeof(cfg.user2) - 1);
  if (server.hasArg("u3")) strncpy(cfg.user3, server.arg("u3").c_str(), sizeof(cfg.user3) - 1);
  if (server.hasArg("u4")) strncpy(cfg.user4, server.arg("u4").c_str(), sizeof(cfg.user4) - 1);
  if (server.hasArg("lampip")) strncpy(cfg.lampIP, server.arg("lampip").c_str(), sizeof(cfg.lampIP) - 1);
  if (server.hasArg("al"))  sscanf(server.arg("al").c_str(), "%hhu:%hhu", &cfg.alarmH, &cfg.alarmM);
  if (server.hasArg("bed")) sscanf(server.arg("bed").c_str(), "%hhu:%hhu", &cfg.bedH, &cfg.bedM);
  cfg.alarmOn = server.hasArg("alon");
  cfg.bedOn   = server.hasArg("bedon");
  cfg.blind   = server.hasArg("blind");
  if (server.hasArg("tz")) {
    int z = server.arg("tz").toInt();
    if (z >= 2 && z <= 12) cfg.tz = (int8_t)z;
  }
  if (server.hasArg("ww")) {
    int w = server.arg("ww").toInt();
    if (w >= 5 && w <= 45) cfg.wakeWin = (uint8_t)w;
  }
  saveConfig();
  configTime(cfg.tz * 3600, 0, "pool.ntp.org", "time.nist.gov");
  server.sendHeader("Location", "/", true);
  server.send(303);
}

String row5(const char* name) {
  String s = "";
  for (int v = 1; v <= 5; v++) {
    s += "<label style='display:inline-block;margin:0 10px'><input type=radio name=" +
         String(name) + " value=" + v + (v == 3 ? " checked" : "") + ">" + String(v) + "</label>";
  }
  return s;
}

void handleDiary() {
  if (server.hasArg("wipe") && server.arg("wipe") == "1") {
    LittleFS.remove("/diary.csv");
    ensureDiary();
  }
  String s = head("Дневник", false);
  s += "<h1>Дневник сна</h1>";

  s += "<h2>Вечер — отход ко сну</h2><form action=/logbed>"
       + userSelect() +
       "<label>Самочувствие за день (1 — плохо … 5 — бодр)</label>" + row5("qm") +
       "<input type=time name=t value='" + nowHM() + "'>"
       "<input class='btn green' type=submit value='Записать «ложусь спать»'></form>";

  s += "<h2>Утро — опрос (3 вопроса)</h2><form action=/logmorning>"
       + userSelect() +
       "<label>1. Как спалось? (1 — ужасно … 5 — отлично)</label>" + row5("qs") +
       "<label>2. Как проснулся? (1 — разбит … 5 — легко выспался)</label>" + row5("qw") +
       "<label>3. Снились сны?</label><select name=dr>"
       "<option>не помню</option><option>да</option><option>нет</option></select>"
       "<label>Заметка (необязательно)</label><input name=nt maxlength=80>"
       "<input class='btn green' type=submit value='Записать утро'></form>";

  // Статистика за 7 дней
  s += "<h2>Статистика за 7 дней</h2>";
  int beds[4] = {0, 0, 0, 0}, surv[4] = {0, 0, 0, 0};
  int sq[4] = {0, 0, 0, 0}, wq[4] = {0, 0, 0, 0}, mq[4] = {0, 0, 0, 0}, mqN[4] = {0, 0, 0, 0};
  int fOn = 0, fOff = 0;
  time_t t = time(nullptr) - 6 * 86400L;
  struct tm tv; localtime_r(&t, &tv);
  char d7[16]; strftime(d7, sizeof(d7), "%Y-%m-%d", &tv);
  File f = LittleFS.open("/diary.csv", "r");
  if (f) {
    while (f.available()) {
      String line = f.readStringUntil('\n');
      line.trim();
      if (!line.length() || line.startsWith("date,")) continue;
      String p[11]; splitCsv(line, p);
      if (p[0] < String(d7)) continue;
      int u = userIndex(p[2]);
      if      (p[3] == "BED")    {
        beds[u]++;
        int m = p[7].toInt();                    // v3.5: «самочувствие за день» пишется вечером
        if (m > 0) { mq[u] += m; mqN[u]++; }
      }
      else if (p[3] == "SURVEY") { surv[u]++; sq[u] += p[5].toInt(); wq[u] += p[6].toInt(); }
      else if (p[3] == "SLEEP")  { if (p[10] == "1") fOn++; else if (p[10] == "0") fOff++; }
    }
    f.close();
  }
  s += "<table><tr><th>Пользователь</th><th>Ночей</th><th>Спалось</th><th>Пробуждение</th><th>Самочувствие</th></tr>";
  for (int u = 0; u < 4; u++) {
    s += "<tr><td>" + userName(userTok(u)) + "</td><td>" + String(beds[u]) + "</td>";
    s += "<td>" + String(surv[u] ? (float)sq[u] / surv[u] : 0.0f, 1) + "</td>";
    s += "<td>" + String(surv[u] ? (float)wq[u] / surv[u] : 0.0f, 1) + "</td>";
    s += "<td>" + String(mqN[u] ? (float)mq[u] / mqN[u] : 0.0f, 1) + "</td></tr>";
  }
  s += "</table>";
  if (cfg.blind || fOn + fOff > 0)
    s += "<p class=muted>Слепой тест: ночей с полем — " + String(fOn) + ", без поля — " + String(fOff) +
         ". Факт по каждой ночи — в CSV (колонка field).</p>";

  // История: последние 30 строк
  s += "<h2>История (последние 30 записей)</h2><table>"
       "<tr><th>Дата</th><th>Время</th><th>Кто</th><th>Событие</th><th>Отход</th><th>Оценки</th><th>Сны</th><th>Заметка</th><th>Поле</th></tr>";
  File h = LittleFS.open("/diary.csv", "r");
  if (h) {
    uint32_t lines = 0;
    while (h.available()) if (h.read() == '\n') lines++;
    uint32_t skip = lines > 30 ? lines - 30 : 0;
    h.seek(0);
    uint32_t i = 0;
    while (h.available()) {
      String line = h.readStringUntil('\n');
      if (i++ < skip) continue;
      line.trim();
      if (!line.length() || line.startsWith("date,")) continue;
      String p[11]; splitCsv(line, p);
      s += "<tr><td>" + p[0] + "</td><td>" + p[1] + "</td><td>" + userName(p[2]) +
           "</td><td>" + eventName(p[3]) + "</td><td>" + p[4] + "</td><td>" +
           p[5] + "/" + p[6] + "/" + p[7] + "</td><td>" + p[8] + "</td><td>" +
           p[9] + "</td><td>" + fieldStr(p[10]) + "</td></tr>";
    }
    h.close();
  }
  s += "</table>";
  s += "<a class=btn href=/diary.csv>Скачать CSV для компьютера</a>";
  s += "<p><a href='/diary?wipe=1' onclick=\"return confirm('Удалить весь дневник?')\">Очистить дневник</a></p>";
  s += foot();
  server.send(200, "text/html; charset=utf-8", s);
}

void handleLogBed() {
  int u = userIndex(server.arg("u"));
  String t = server.arg("t");
  if (t.length() < 4) t = nowHM();
  int qm = server.arg("qm").toInt();           // v3.5: самочувствие за день — вечером
  if (qm < 1 || qm > 5) qm = 3;
  const char* user = userTok(u);
  time_t tt = time(nullptr);
  struct tm tv; localtime_r(&tt, &tv);
  char date[16], hm[8];
  strftime(date, sizeof(date), "%Y-%m-%d", &tv);
  strftime(hm,   sizeof(hm),   "%H:%M",   &tv);
  String row = String(date) + "," + hm + "," + user + ",BED," + t + ",0,0," +
               String(qm) + ",,,-1";
  bool existed = upsertDiaryRow(user, "BED", row);
  server.sendHeader("Set-Cookie", String("dcu=") + user + "; Max-Age=31536000; Path=/");
  String s = head("Записано", false);
  s += "<h1>Записал</h1>";
  s += "<p>Отбой в <b>" + t + "</b>, самочувствие за день: <b>" + String(qm) + "/5</b> — " +
       userName(user) + ".</p>";
  if (existed)
    s += "<p class=muted>Сегодня ты уже записывался — я обновил запись, второй ночи не появилось.</p>";
  s += "<p><a class='btn green' href=/diary>В дневник</a> <a class=btn href=/>На управление</a></p>";
  s += foot();
  server.send(200, "text/html; charset=utf-8", s);
}

void handleLogMorning() {
  int u = userIndex(server.arg("u"));
  int qs = constrain(server.arg("qs").toInt(), 1, 5);
  int qw = constrain(server.arg("qw").toInt(), 1, 5);
  String dr = sanitize(server.arg("dr"));
  String nt = sanitize(server.arg("nt"));
  const char* user = userTok(u);
  time_t tt = time(nullptr);
  struct tm tv; localtime_r(&tt, &tv);
  char date[16], hm[8];
  strftime(date, sizeof(date), "%Y-%m-%d", &tv);
  strftime(hm,   sizeof(hm),   "%H:%M",   &tv);
  String row = String(date) + "," + hm + "," + user + ",SURVEY,," +
               String(qs) + "," + String(qw) + ",0," + dr + "," + nt + ",-1";
  bool existed = upsertDiaryRow(user, "SURVEY", row);
  server.sendHeader("Set-Cookie", String("dcu=") + user + "; Max-Age=31536000; Path=/");
  String s = head("Записано", false);
  s += "<h1>Записал</h1>";
  s += "<p>Утренний опрос: спалось <b>" + String(qs) + "/5</b>, проснулся <b>" + String(qw) +
       "/5</b>, сны: «" + dr + "» — " + userName(user) + ".</p>";
  if (existed)
    s += "<p class=muted>Утренний опрос сегодня уже был — я обновил его вместо второй записи.</p>";
  s += "<p><a class='btn green' href=/diary>В дневник</a> <a class=btn href=/>На управление</a></p>";
  s += foot();
  server.send(200, "text/html; charset=utf-8", s);
}

void handleLampTest() {
  bool ok = lampSunrise(1);                     // пробный рассвет на 1 минуту
  String s = head("Лампа", false);
  s += "<h1>Рассвет на лампе</h1>";
  if (!cfg.lampIP[0])
    s += "<p>IP лампы не задан — укажи его в <a href=/settings>настройках</a>.</p>";
  else if (ok)
    s += "<p>Команда отправлена на " + String(cfg.lampIP) + " — лампа включила рассвет на 1 минуту.</p>";
  else
    s += "<p>Лампа " + String(cfg.lampIP) + " не ответила: устройство выключено или IP неверный.</p>";
  s += "<p><a class=btn href=/settings>Назад в настройки</a></p>";
  s += foot();
  server.send(200, "text/html; charset=utf-8", s);
}

void handleDiaryCsv() {
  File f = LittleFS.open("/diary.csv", "r");
  if (!f) { server.send(404, "text/plain", "no diary"); return; }
  server.sendHeader("Content-Disposition", "attachment; filename=deepcube_diary.csv");
  server.streamFile(f, "text/csv; charset=utf-8");
  f.close();
}

void handleWifi() {
  String s = head("WiFi", false);
  s += "<h1>Подключение к домашней сети</h1>"
       "<p class=muted>Сейчас: " + connStr() + "</p>"
       "<p class=muted>Домашняя сеть нужна для часов (NTP), будильника и доступа по deepcube.local.</p>"
       "<form action=/wifisave>"
       "<label>Имя сети (SSID)<input name=ssid maxlength=32></label>"
       "<label>Пароль<input name=pass type=password maxlength=64></label>"
       "<input class=btn type=submit value='Сохранить и перезагрузиться'></form>";
  s += foot();
  server.send(200, "text/html; charset=utf-8", s);
}

void handleWifiSave() {
  String ssid = server.arg("ssid");
  String pass = server.arg("pass");
  String s = head("WiFi", false) + "<h1>Сохранено</h1><p>Перезагрузка через 2 с…</p>" + foot();
  server.send(200, "text/html; charset=utf-8", s);
  delay(1000);
  if (ssid.length()) {
    WiFi.persistent(true);
    WiFi.begin(ssid.c_str(), pass.c_str());
    delay(1000);
  }
  ESP.restart();
}

void handleNotFound() {
  if (WiFi.status() != WL_CONNECTED) {
    server.sendHeader("Location", "http://192.168.4.1/", true);
    server.send(303);
  } else {
    server.send(404, "text/plain; charset=utf-8", "Страница не найдена");
  }
}

// ---------------- WiFi ----------------
void startWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin();                       // кредиты из флеша (после /wifisave)
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
    delay(250);
    Serial.print('.');
  }
  if (WiFi.status() != WL_CONNECTED) {
    WiFi.mode(WIFI_AP);
    WiFi.softAP("DeepCube", "sleep123");
    Serial.println("\nAP mode: 192.168.4.1");
  }
  Serial.printf("\nIP: %s\n", WiFi.localIP().toString().c_str());
}

// ---------------- Setup / Loop ----------------
void setup() {
  Serial.begin(115200);
  pinMode(COIL_PIN, OUTPUT);
  digitalWrite(COIL_PIN, LOW);        // до первого включения поле гарантированно off

  if (!LittleFS.begin()) { LittleFS.format(); LittleFS.begin(); }
  loadConfig();
  ensureDiary();

  startWiFi();
  configTime(cfg.tz * 3600, 0, "pool.ntp.org", "time.nist.gov");
  if (MDNS.begin("deepcube")) MDNS.addService("http", "tcp", 80);
  const char* headerKeys[] = { "Cookie" };     // v3.5: кука dcu для автоподстановки пользователя
  server.collectHeaders(headerKeys, sizeof(headerKeys) / sizeof(headerKeys[0]));

  server.on("/", handleRoot);
  server.on("/p", handleProgram);
  server.on("/stop", handleStop);
  server.on("/test", handleTest);
  server.on("/test/start", handleTestStart);
  server.on("/test/stop", handleTestStop);
  server.on("/settings", handleSettings);
  server.on("/save", handleSave);
  server.on("/lamp/test", handleLampTest);
  server.on("/diary", handleDiary);
  server.on("/logbed", handleLogBed);
  server.on("/logmorning", handleLogMorning);
  server.on("/diary.csv", handleDiaryCsv);
  server.on("/wifi", handleWifi);
  server.on("/wifisave", handleWifiSave);
  server.on("/api/status", handleApiStatus);
  server.on("/api/start", handleApiStart);
  server.on("/api/stop", handleApiStop);
  server.on("/api/beat", handleApiBeat);
  server.on("/api/alarm", handleApiAlarm);
  server.on("/api/diary", handleApiDiary);
  server.on("/api/test/start", handleApiTestStart);
  server.on("/api/test/stop", handleApiTestStop);
  server.on("/update", HTTP_GET, handleOtaPage);
  server.on("/update", HTTP_POST, handleOtaResult, otaUpload);
  server.onNotFound(handleNotFound);
  server.begin();

  // Аппаратный таймер: прерывание каждые 100 мкс (TIM_DIV16 = 5 МГц, 500 тиков)
  timer1_attachInterrupt(coilISR);
  timer1_enable(TIM_DIV16, TIM_EDGE, TIM_LOOP);
  timer1_write(500);

  randomSeed(ESP.getCycleCount() ^ micros());
  Serial.print("DeepCube v");
  Serial.print(FW_VERSION);
  Serial.println(" started");
}

void loop() {
  server.handleClient();
  MDNS.update();
  tickProgram();
  tickTest();
  tickScheduler();
  tickNightWatch();
  delay(2);
}

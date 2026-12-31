#pragma once

#include <Arduino.h>
#include <HalClock.h>
#include <HalStorage.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "CrossPointSettings.h"
#include "util/DictionaryRegistry.h"
#include "x4pro_study.h"

namespace X4ProRuntime {

// ---------------------------------------------------------------------------
// Line Guide v3 (CrossInk / CrossPink style + Vertical Guide + Presets)
// ---------------------------------------------------------------------------
enum class LineGuideMode : uint8_t {
  Off = 0,
  FineDots = 1,
  SparseDots = 2,
  Dashed = 3,
  Solid = 4,
  Thick = 5,
  Double = 6
};
enum class ReadingPreset : uint8_t { Normal = 0, Focus = 1, Night = 2 };
enum class WarmScheduleMode : uint8_t { Off = 0, Evening19 = 1, Evening20 = 2, Evening21 = 3 };

inline constexpr uint8_t LINE_GUIDE_MODE_COUNT = 7;
inline constexpr int8_t LINE_GUIDE_OFFSETS_PX[] = {
    -6, -5, -4, -3, -2, -1, 0, 1, 2, 3, 4, 5, 6};  // index 9 (+3 px) protects Vietnamese low diacritics
inline constexpr uint8_t LINE_GUIDE_DEFAULT_OFFSET_IDX = 9;
inline constexpr uint8_t LINE_GUIDE_OFFSET_COUNT = 13;
inline constexpr char LINE_GUIDE_CFG_PATH[] = "/.crosspoint/line_guide.cfg";
inline constexpr char WARM_SCHED_CFG_PATH[] = "/.crosspoint/frontlight_sched.cfg";
inline constexpr char STATS_PATH[] = "/.crosspoint/reading_stats.json";
inline constexpr char STATS_TMP_PATH[] = "/.crosspoint/reading_stats.json.tmp";
inline constexpr char DICT_HISTORY_PATH[] = "/.crosspoint/dict_history.tsv";
inline constexpr char DICT_HISTORY_TMP_PATH[] = "/.crosspoint/dict_history.tsv.tmp";
inline constexpr char DICT_HISTORY_BAK_PATH[] = "/.crosspoint/dict_history.tsv.bak";
inline constexpr size_t DICT_HISTORY_MAX_ITEMS = 100;
inline constexpr char BATTERY_LOG_PATH[] = "/.crosspoint/battery_log.tsv";
inline constexpr size_t BATTERY_LOG_MAX_BYTES = 16384;
inline constexpr char STATS_BAK_PATH[] = "/.crosspoint/reading_stats.json.bak";
inline constexpr char VOCAB_TSV_PATH[] = "/Vocab/reading.tsv";
inline constexpr char VOCAB_COMMON_TSV_PATH[] = "/Vocab/5000_common.tsv";
inline constexpr char VOCAB_PREFS_PATH[] = "/.crosspoint/vocab_prefs.cfg";
inline constexpr char VOCAB_HARD_TSV_PATH[] = "/Vocab/hard_words.tsv";
inline constexpr char VOCAB_LAPSE_PATH[] = "/.crosspoint/vocab_lapses.tsv";
inline constexpr char LAST_LIBRARY_DIR_PATH[] = "/.crosspoint/last_lib_dir.txt";
inline constexpr char VOCAB_DECK_NAME_PATH[] = "/.crosspoint/vocab_deck.txt";
inline constexpr char FINISHED_BOOKS_PATH[] = "/.crosspoint/finished_books.txt";
inline constexpr uint32_t IDLE_CUTOFF_MS = 180000UL;  // 3 minutes idle guard

struct RuntimeState {
  bool cfgLoaded = false;
  LineGuideMode guideMode = LineGuideMode::Off;
  uint8_t guideOffsetIdx = LINE_GUIDE_DEFAULT_OFFSET_IDX;
  bool verticalGuide = false;
  ReadingPreset preset = ReadingPreset::Normal;
  bool touchLocked = false;
  bool statusBarHidden = false;
  // Home dashboard blocks (More menu)
  bool homeWeather = true;
  bool homeSuggest = true;
  bool readerRecap = true;
  WarmScheduleMode warmSched = WarmScheduleMode::Off;

  // Pomodoro state (hidden when mode == 0)
  uint8_t pomoMinutes = 0;  // 0=Off, 15, 25, 45
  bool pomoRunning = false;
  bool pomoInBreak = false;
  int32_t pomoRemainSec = 0;
  uint32_t pomoLastTickMs = 0;
  bool pomoLoaded = false;  // restored from the card after a reboot / deep sleep

  // Reading stats + 180s idle guard
  bool statsLoaded = false;
  uint32_t lastActivityMs = 0;
  uint32_t activeMsAccum = 0;
  uint32_t pageShownMs = 0;
  bool pagePending = false;
  uint32_t todayMinutes = 0;
  uint32_t todayPages = 0;
  uint32_t dailyGoalMinutes = 30;
  uint32_t streakDays = 0;
  uint32_t bestStreak = 0;
  uint32_t lastEpochDay = 0;
  uint32_t weekMinutes[7] = {0, 0, 0, 0, 0, 0, 0};
  uint32_t monthMinutes = 0;
  uint32_t yearMinutes = 0;
  uint32_t lastYearMonth = 0;  // e.g. 202612
  uint16_t lastYear = 0;
  uint16_t monthBooks = 0;
  uint16_t yearBooks = 0;
  uint32_t weekVocabReviews[7] = {0, 0, 0, 0, 0, 0, 0};
};

inline RuntimeState& state() {
  static RuntimeState s;
  return s;
}

inline bool isRtcValid(time_t nowSec) {
  if (nowSec < 1767225600) return false;  // 2026-01-01 00:00:00 UTC
  struct tm localTm{};
  localtime_r(&nowSec, &localTm);
  return localTm.tm_year >= 126;
}

// Time shown on screen. Read the battery-backed RTC (same source as the status bar):
// the system clock can drift during deep sleep. Falls back to it without an RTC.
inline time_t wallClockNow() {
  time_t rtc;
  if (halClock.utcNow(rtc) && isRtcValid(rtc)) return rtc;
  return time(nullptr);
}

inline uint32_t currentEpochDay() {
  // Cached for 10 s: vocab loading asks once per word, too often for the RTC bus.
  static time_t cached = 0;
  static uint32_t cachedAtMs = 0;
  if (cached == 0 || millis() - cachedAtMs >= 10000UL) {
    cached = wallClockNow();
    cachedAtMs = millis();
  }
  const time_t nowSec = cached;
  if (!isRtcValid(nowSec)) return 0;
  // Day number of the LOCAL calendar date, so the day rolls at local midnight
  // (nowSec / 86400 rolled at 00:00 UTC = 07:00 in Vietnam).
  struct tm t{};
  localtime_r(&nowSec, &t);
  const int y = t.tm_year + 1900 - (t.tm_mon < 2 ? 1 : 0);
  const int m = t.tm_mon + 1;
  const int era = y / 400;
  const int yoe = y - era * 400;
  const int doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + t.tm_mday - 1;
  const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return static_cast<uint32_t>(era * 146097 + doe - 719468);
}

inline constexpr char READER_UI_CFG_PATH[] = "/.crosspoint/reader_ui.cfg";

inline void loadConfigs() {
  auto& s = state();
  if (s.cfgLoaded) return;
  s.cfgLoaded = true;

  HalFile uf;
  if (Storage.openFileForRead("X4P", READER_UI_CFG_PATH, uf)) {
    s.touchLocked = uf.read() == 1;
    s.statusBarHidden = uf.read() == 1;
    uf.close();
  }

  HalFile hf;
  if (Storage.openFileForRead("X4P", "/.crosspoint/home_ui.cfg", hf)) {
    s.homeWeather = hf.read() != 0;
    s.homeSuggest = hf.read() != 0;
    s.readerRecap = hf.read() != 0;  // -1 on an older 2-byte file: stays on
    hf.close();
  }

  HalFile f;
  if (Storage.openFileForRead("X4P", LINE_GUIDE_CFG_PATH, f)) {
    const int m = f.read();
    if (m >= 0 && m < LINE_GUIDE_MODE_COUNT) s.guideMode = static_cast<LineGuideMode>(m);
    const int o = f.read();
    if (o >= 0 && o < LINE_GUIDE_OFFSET_COUNT) s.guideOffsetIdx = static_cast<uint8_t>(o);
    const int v = f.read();
    if (v == 0 || v == 1) s.verticalGuide = (v == 1);
    const int p = f.read();
    if (p >= 0 && p <= 2) s.preset = static_cast<ReadingPreset>(p);
    f.close();
  }

  HalFile wf;
  if (Storage.openFileForRead("X4P", WARM_SCHED_CFG_PATH, wf)) {
    const int w = wf.read();
    if (w >= 0 && w <= 3) s.warmSched = static_cast<WarmScheduleMode>(w);
    wf.close();
  }
}

inline void saveLineGuideCfg() {
  auto& s = state();
  s.cfgLoaded = true;
  HalFile f;
  if (Storage.openFileForWrite("X4P", LINE_GUIDE_CFG_PATH, f)) {
    const uint8_t buf[4] = {
        static_cast<uint8_t>(s.guideMode),
        s.guideOffsetIdx < LINE_GUIDE_OFFSET_COUNT ? s.guideOffsetIdx : LINE_GUIDE_DEFAULT_OFFSET_IDX,
        static_cast<uint8_t>(s.verticalGuide ? 1 : 0),
        static_cast<uint8_t>(s.preset),
    };
    f.write(buf, 4);
    f.close();
  }
}

inline void saveReaderUiCfg() {
  auto& s = state();
  HalFile f;
  if (Storage.openFileForWrite("X4P", READER_UI_CFG_PATH, f)) {
    const uint8_t buf[2] = {static_cast<uint8_t>(s.touchLocked ? 1 : 0),
                            static_cast<uint8_t>(s.statusBarHidden ? 1 : 0)};
    f.write(buf, 2);
    f.close();
  }
}

constexpr const char* HOME_UI_CFG_PATH = "/.crosspoint/home_ui.cfg";

inline void saveHomeUiCfg() {
  const auto& st = state();
  const uint8_t data[3] = {static_cast<uint8_t>(st.homeWeather ? 1 : 0), static_cast<uint8_t>(st.homeSuggest ? 1 : 0),
                           static_cast<uint8_t>(st.readerRecap ? 1 : 0)};
  if (!Storage.exists("/.crosspoint")) Storage.mkdir("/.crosspoint");
  HalFile f;
  if (Storage.openFileForWrite("X4P", HOME_UI_CFG_PATH, f)) f.write(data, sizeof(data));
}

inline void saveWarmScheduleCfg() {
  auto& s = state();
  s.cfgLoaded = true;
  HalFile f;
  if (Storage.openFileForWrite("X4P", WARM_SCHED_CFG_PATH, f)) {
    const uint8_t b = static_cast<uint8_t>(s.warmSched);
    f.write(&b, 1);
    f.close();
  }
}

inline const char* guideLabel(LineGuideMode m) {
  switch (m) {
    case LineGuideMode::FineDots:
      return "Chấm mịn";
    case LineGuideMode::SparseDots:
      return "Chấm thưa";  // Sparse Dots
    case LineGuideMode::Dashed:
      return "Gạch đứt";
    case LineGuideMode::Solid:
      return "Gạch liền";
    case LineGuideMode::Thick:
      return "Gạch dày";
    case LineGuideMode::Double:
      return "Gạch đôi";
    case LineGuideMode::Off:
    default:
      return "Tắt";
  }
}

inline const char* offsetLabel(uint8_t idx) {
  static const char* const kLabels[LINE_GUIDE_OFFSET_COUNT] = {"-6 px", "-5 px", "-4 px", "-3 px", "-2 px",
                                                               "-1 px", "0 px",  "+1 px", "+2 px", "+3 px",
                                                               "+4 px", "+5 px", "+6 px"};
  return kLabels[idx < LINE_GUIDE_OFFSET_COUNT ? idx : LINE_GUIDE_DEFAULT_OFFSET_IDX];
}

inline const char* presetLabel(ReadingPreset p) {
  switch (p) {
    case ReadingPreset::Focus:
      return "Tập trung";
    case ReadingPreset::Night:
      return "Đêm";
    case ReadingPreset::Normal:
    default:
      return "Thường";
  }
}

inline const char* warmSchedLabel(WarmScheduleMode w) {
  switch (w) {
    case WarmScheduleMode::Evening19:
      return "19-06";
    case WarmScheduleMode::Evening20:
      return "20-06";
    case WarmScheduleMode::Evening21:
      return "21-06";
    case WarmScheduleMode::Off:
    default:
      return "Tắt";
  }
}

inline bool isWarmScheduleActiveNow() {
  loadConfigs();
  const auto w = state().warmSched;
  if (w == WarmScheduleMode::Off) return false;
  const time_t nowSec = wallClockNow();
  if (!isRtcValid(nowSec)) return false;
  struct tm localTm{};
  localtime_r(&nowSec, &localTm);
  const int startHour = (w == WarmScheduleMode::Evening19) ? 19 : (w == WarmScheduleMode::Evening20 ? 20 : 21);
  return (localTm.tm_hour >= startHour || localTm.tm_hour < 6);
}

// ---------------------------------------------------------------------------
// Reading Stats + 180s Idle Guard + Atomic Write (.tmp -> rename + .bak)
// ---------------------------------------------------------------------------
inline void currentYearMonth(uint32_t& ymOut, uint16_t& yOut) {
  ymOut = 0;
  yOut = 0;
  const time_t nowSec = wallClockNow();
  if (!isRtcValid(nowSec)) return;
  struct tm localTm{};
  localtime_r(&nowSec, &localTm);
  const uint32_t y = static_cast<uint32_t>(localTm.tm_year + 1900);
  const uint32_t m = static_cast<uint32_t>(localTm.tm_mon + 1);
  yOut = static_cast<uint16_t>(y);
  ymOut = y * 100UL + m;
}

inline void rollDayIfNeeded(uint32_t today) {
  auto& s = state();
  uint32_t curYm = 0;
  uint16_t curY = 0;
  currentYearMonth(curYm, curY);
  // Counters reset only when time moves forward: a wrong or rewound clock must not wipe them.
  if (curYm != 0 && s.lastYearMonth != curYm) {
    if (s.lastYearMonth != 0 && curYm > s.lastYearMonth) {
      s.monthMinutes = 0;
      s.monthBooks = 0;
    }
    s.lastYearMonth = curYm;
  }
  if (curY != 0 && s.lastYear != curY) {
    if (s.lastYear != 0 && curY > s.lastYear) {
      s.yearMinutes = 0;
      s.yearBooks = 0;
    }
    s.lastYear = curY;
  }

  if (today == 0 || s.lastEpochDay == today) return;
  if (s.lastEpochDay > 0 && today < s.lastEpochDay) {  // clock moved back
    s.lastEpochDay = today;
    return;
  }
  if (s.lastEpochDay > 0 && today > s.lastEpochDay) {
    const uint32_t gap = today - s.lastEpochDay;
    // Count the last reading day first, then break the streak if days were skipped.
    s.streakDays = s.todayMinutes >= s.dailyGoalMinutes ? s.streakDays + 1 : 0;
    if (s.streakDays > s.bestStreak) s.bestStreak = s.streakDays;
    if (gap > 1) s.streakDays = 0;
    for (uint32_t step = 0; step < std::min<uint32_t>(gap, 7); ++step) {
      for (int i = 0; i < 6; ++i) {
        s.weekMinutes[i] = s.weekMinutes[i + 1];
        s.weekVocabReviews[i] = s.weekVocabReviews[i + 1];
      }
      s.weekMinutes[6] = 0;
      s.weekVocabReviews[6] = 0;
    }
  }
  s.lastEpochDay = today;
  s.todayMinutes = 0;
  s.todayPages = 0;
}

// streakDays only counts finished days; add today as soon as its goal is met.
inline uint32_t currentStreak() {
  const auto& s = state();
  return s.streakDays + (s.todayMinutes >= s.dailyGoalMinutes ? 1 : 0);
}

// Power-loss safe file writes: write .tmp, keep the old file as .bak, then rename.
inline void recoverFromBak(const char* path) {
  if (Storage.exists(path)) return;
  const std::string bak = std::string(path) + ".bak";
  if (Storage.exists(bak.c_str())) Storage.rename(bak.c_str(), path);
}

inline bool writeFileAtomic(const char* path, const uint8_t* data, size_t size) {
  const std::string tmp = std::string(path) + ".tmp";
  const std::string bak = std::string(path) + ".bak";
  HalFile f;
  if (!Storage.openFileForWrite("X4P", tmp.c_str(), f)) return false;
  const size_t written = size > 0 ? f.write(data, size) : 0;
  f.close();
  if (written != size) {
    Storage.remove(tmp.c_str());  // clean stale partial temp file
    return false;                 // keep the old file untouched
  }
  bool movedOld = false;
  if (Storage.exists(path)) {
    if (Storage.exists(bak.c_str())) Storage.remove(bak.c_str());
    if (!Storage.rename(path, bak.c_str())) {
      Storage.remove(tmp.c_str());
      return false;
    }
    movedOld = true;
  }
  if (!Storage.rename(tmp.c_str(), path)) {
    if (movedOld && !Storage.exists(path)) Storage.rename(bak.c_str(), path);
    Storage.remove(tmp.c_str());
    return false;
  }
  return true;
}

inline void saveStatsAtomic() {
  auto& s = state();
  char buf[448];
  const int n = snprintf(
      buf, sizeof(buf),
      "{\"d\":%lu,\"m\":%lu,\"p\":%lu,\"g\":%lu,\"st\":%lu,\"bs\":%lu,"
      "\"w\":[%lu,%lu,%lu,%lu,%lu,%lu,%lu],"
      "\"mm\":%lu,\"ym\":%lu,\"ymk\":%lu,\"yk\":%u,\"mb\":%u,\"yb\":%u,\"vw\":[%lu,%lu,%lu,%lu,%lu,%lu,%lu]}\n",
      static_cast<unsigned long>(s.lastEpochDay), static_cast<unsigned long>(s.todayMinutes),
      static_cast<unsigned long>(s.todayPages), static_cast<unsigned long>(s.dailyGoalMinutes),
      static_cast<unsigned long>(s.streakDays), static_cast<unsigned long>(s.bestStreak),
      static_cast<unsigned long>(s.weekMinutes[0]), static_cast<unsigned long>(s.weekMinutes[1]),
      static_cast<unsigned long>(s.weekMinutes[2]), static_cast<unsigned long>(s.weekMinutes[3]),
      static_cast<unsigned long>(s.weekMinutes[4]), static_cast<unsigned long>(s.weekMinutes[5]),
      static_cast<unsigned long>(s.weekMinutes[6]), static_cast<unsigned long>(s.monthMinutes),
      static_cast<unsigned long>(s.yearMinutes), static_cast<unsigned long>(s.lastYearMonth),
      static_cast<unsigned>(s.lastYear), static_cast<unsigned>(s.monthBooks), static_cast<unsigned>(s.yearBooks),
      static_cast<unsigned long>(s.weekVocabReviews[0]), static_cast<unsigned long>(s.weekVocabReviews[1]),
      static_cast<unsigned long>(s.weekVocabReviews[2]), static_cast<unsigned long>(s.weekVocabReviews[3]),
      static_cast<unsigned long>(s.weekVocabReviews[4]), static_cast<unsigned long>(s.weekVocabReviews[5]),
      static_cast<unsigned long>(s.weekVocabReviews[6]));
  if (n <= 0 || n >= static_cast<int>(sizeof(buf))) return;
  writeFileAtomic(STATS_PATH, reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(n));
}

inline void loadStats() {
  auto& s = state();
  if (s.statsLoaded) return;
  s.statsLoaded = true;

  char buf[448];
  const auto readValid = [&buf](const char* path) -> bool {
    HalFile f;
    if (!Storage.openFileForRead("X4P", path, f)) return false;
    const int got = f.read(reinterpret_cast<uint8_t*>(buf), sizeof(buf) - 1);
    f.close();
    if (got <= 0) return false;
    buf[got] = '\0';
    return buf[0] == '{' && strchr(buf, '}') != nullptr;
  };
  if (!readValid(STATS_PATH) && !readValid(STATS_BAK_PATH)) {
    s.lastEpochDay = currentEpochDay();
    return;
  }

  unsigned long d = 0, m = 0, p = 0, g = 30, st = 0, bs = 0;
  unsigned long w[7] = {0};
  if (sscanf(buf, "{\"d\":%lu,\"m\":%lu,\"p\":%lu,\"g\":%lu,\"st\":%lu,\"bs\":%lu,\"w\":[%lu,%lu,%lu,%lu,%lu,%lu,%lu]}",
             &d, &m, &p, &g, &st, &bs, &w[0], &w[1], &w[2], &w[3], &w[4], &w[5], &w[6]) >= 6) {
    s.lastEpochDay = d;
    s.todayMinutes = m;
    s.todayPages = p;
    s.dailyGoalMinutes = g > 0 ? g : 30;
    s.streakDays = st;
    s.bestStreak = bs;
    for (int i = 0; i < 7; ++i) s.weekMinutes[i] = w[i];
  }
  unsigned long mm = 0, ym = 0, ymk = 0;
  unsigned int yk = 0;
  if (const char* pmm = strstr(buf, "\"mm\":")) {
    if (sscanf(pmm, "\"mm\":%lu", &mm) == 1) s.monthMinutes = mm;
  }
  if (const char* pym = strstr(buf, "\"ym\":")) {
    if (sscanf(pym, "\"ym\":%lu", &ym) == 1) s.yearMinutes = ym;
  }
  if (const char* pymk = strstr(buf, "\"ymk\":")) {
    if (sscanf(pymk, "\"ymk\":%lu", &ymk) == 1) s.lastYearMonth = ymk;
  }
  if (const char* pyk = strstr(buf, "\"yk\":")) {
    if (sscanf(pyk, "\"yk\":%u", &yk) == 1) s.lastYear = static_cast<uint16_t>(yk);
  }
  unsigned int mb = 0, yb = 0;
  if (const char* pmb = strstr(buf, "\"mb\":")) {
    if (sscanf(pmb, "\"mb\":%u", &mb) == 1) s.monthBooks = static_cast<uint16_t>(mb);
  }
  if (const char* pyb = strstr(buf, "\"yb\":")) {
    if (sscanf(pyb, "\"yb\":%u", &yb) == 1) s.yearBooks = static_cast<uint16_t>(yb);
  }
  if (const char* pvw = strstr(buf, "\"vw\":[")) {
    unsigned long vw[7] = {0};
    if (sscanf(pvw, "\"vw\":[%lu,%lu,%lu,%lu,%lu,%lu,%lu]", &vw[0], &vw[1], &vw[2], &vw[3], &vw[4], &vw[5], &vw[6]) ==
        7) {
      for (int i = 0; i < 7; ++i) s.weekVocabReviews[i] = vw[i];
    }
  }
  uint32_t wsum = 0;
  for (int i = 0; i < 7; ++i) wsum += s.weekMinutes[i];
  // Only for old files without month/year fields: the 7-day sum can span two months.
  if (!strstr(buf, "\"mm\":") && s.monthMinutes < wsum) s.monthMinutes = wsum;
  if (!strstr(buf, "\"ym\":") && s.yearMinutes < s.monthMinutes) s.yearMinutes = s.monthMinutes;
  rollDayIfNeeded(currentEpochDay());
}

// Daily reading goal in minutes. step +1 / -1 walks the list and wraps around.
inline uint32_t stepDailyGoal(int step) {
  static constexpr uint32_t GOALS[] = {10, 15, 20, 30, 45, 60, 90, 120};
  constexpr int N = sizeof(GOALS) / sizeof(GOALS[0]);
  loadStats();
  rollDayIfNeeded(currentEpochDay());
  auto& s = state();
  int i = 0;
  while (i < N - 1 && GOALS[i] < s.dailyGoalMinutes) ++i;
  i = (i + (step >= 0 ? 1 : N - 1)) % N;
  s.dailyGoalMinutes = GOALS[i];
  saveStatsAtomic();
  return s.dailyGoalMinutes;
}

inline void savePomodoro();

// Writes unsaved reading time to the card; deep sleep loses RAM.
inline void flushStats() {
  savePomodoro();
  if (!state().statsLoaded) return;  // nothing in RAM to save
  rollDayIfNeeded(currentEpochDay());
  saveStatsAtomic();
}

// Reading time runs between signs of life in the reader: page changes, touches and key presses.
// A longer silence is credited as IDLE_CUTOFF_MS, so a slowly read page is not lost entirely.
inline constexpr uint32_t PAGE_DWELL_MS = 3000UL;  // shorter than this is flipping, not reading

inline void creditReadingTime(uint32_t nowMs, bool creditLongGap) {
  auto& s = state();
  if (s.lastActivityMs == 0) return;
  uint32_t deltaMs = nowMs - s.lastActivityMs;
  if (deltaMs > IDLE_CUTOFF_MS) deltaMs = creditLongGap ? IDLE_CUTOFF_MS : 0;
  s.activeMsAccum += deltaMs;
  while (s.activeMsAccum >= 60000UL) {
    s.activeMsAccum -= 60000UL;
    ++s.todayMinutes;
    ++s.weekMinutes[6];
    ++s.monthMinutes;
    ++s.yearMinutes;
  }
}

inline void countPendingPage(uint32_t nowMs) {
  auto& s = state();
  if (!s.pagePending) return;
  s.pagePending = false;
  if (nowMs - s.pageShownMs < PAGE_DWELL_MS) return;
  ++s.todayPages;
  if ((s.todayPages % 5UL) == 0UL) saveStatsAtomic();
}

// A new page is on screen.
inline void recordPageActivity(uint32_t nowMs) {
  loadStats();
  auto& s = state();
  rollDayIfNeeded(currentEpochDay());
  creditReadingTime(nowMs, true);
  countPendingPage(nowMs);
  s.pagePending = true;
  s.pageShownMs = nowMs;
  s.lastActivityMs = nowMs;
}

// A touch or key press in the reader.
inline void recordReadingInput(uint32_t nowMs) {
  auto& s = state();
  // A held finger reports on every loop pass; once a second is plenty.
  if (s.lastActivityMs != 0 && nowMs - s.lastActivityMs < 1000UL) return;
  loadStats();
  rollDayIfNeeded(currentEpochDay());
  creditReadingTime(nowMs, true);
  s.lastActivityMs = nowMs;
}

// The reader is closing (exit or sleep). A long silence before this means nobody was reading.
inline void stopReadingClock(uint32_t nowMs) {
  auto& s = state();
  if (s.statsLoaded) {
    rollDayIfNeeded(currentEpochDay());
    creditReadingTime(nowMs, false);
    countPendingPage(nowMs);
  }
  s.pagePending = false;
  s.lastActivityMs = 0;
}

// ---------------------------------------------------------------------------
// Pomodoro Focus Timer (Off / 15 / 25 / 45 min, 5 min break)
// ---------------------------------------------------------------------------
inline constexpr char POMODORO_PATH[] = "/.crosspoint/pomodoro.txt";
// A session left asleep longer than this is over, not still running.
inline constexpr uint32_t POMODORO_STALE_SEC = 2 * 3600;

inline void advancePomodoro(uint32_t elapsedSec);
// Defined further down with the other small-file helpers.
inline std::string readSmallFileText(const char* path, size_t maxBytes);
inline void writeSmallFileText(const char* path, const std::string& content);

// Saves "minutes,inBreak,remainingSec,savedAtUtc".
inline void writePomodoro() {
  const auto& s = state();
  if (!s.pomoLoaded) return;  // never overwrite a saved session we have not read
  const time_t now = wallClockNow();
  char buf[64];
  snprintf(buf, sizeof(buf), "%u,%u,%ld,%lu\n", static_cast<unsigned>(s.pomoRunning ? s.pomoMinutes : 0),
           static_cast<unsigned>(s.pomoInBreak ? 1 : 0), static_cast<long>(s.pomoRemainSec),
           static_cast<unsigned long>(isRtcValid(now) ? now : 0));
  writeSmallFileText(POMODORO_PATH, buf);
}

inline void loadPomodoro(uint32_t nowMs) {
  auto& s = state();
  if (s.pomoLoaded) return;
  s.pomoLoaded = true;
  const std::string data = readSmallFileText(POMODORO_PATH, 64);
  unsigned minutes = 0, inBreak = 0;
  long remain = 0;
  unsigned long savedAt = 0;
  if (sscanf(data.c_str(), "%u,%u,%ld,%lu", &minutes, &inBreak, &remain, &savedAt) != 4) return;
  if (minutes != 15 && minutes != 25 && minutes != 45) return;
  if (remain <= 0 || remain > static_cast<long>(minutes) * 60) return;
  const time_t now = wallClockNow();
  // Without a trustworthy clock the time spent asleep is unknown.
  if (savedAt == 0 || !isRtcValid(now) || now < static_cast<time_t>(savedAt)) return;
  const uint32_t away = static_cast<uint32_t>(now - static_cast<time_t>(savedAt));
  if (away > POMODORO_STALE_SEC) return;
  s.pomoMinutes = static_cast<uint8_t>(minutes);
  s.pomoInBreak = inBreak != 0;
  s.pomoRemainSec = static_cast<int32_t>(remain);
  s.pomoRunning = true;
  s.pomoLastTickMs = nowMs;
  advancePomodoro(away);
}

inline void cyclePomodoro(uint32_t nowMs) {
  loadPomodoro(nowMs);
  auto& s = state();
  if (s.pomoMinutes == 0) {
    s.pomoMinutes = 15;
  } else if (s.pomoMinutes == 15) {
    s.pomoMinutes = 25;
  } else if (s.pomoMinutes == 25) {
    s.pomoMinutes = 45;
  } else {
    s.pomoMinutes = 0;
  }

  if (s.pomoMinutes == 0) {
    s.pomoRunning = false;
    s.pomoInBreak = false;
    s.pomoRemainSec = 0;
  } else {
    s.pomoRunning = true;
    s.pomoInBreak = false;
    s.pomoRemainSec = static_cast<int32_t>(s.pomoMinutes) * 60;
    s.pomoLastTickMs = nowMs;
  }
  writePomodoro();
}

inline uint8_t& pomodoroNotice() {
  static uint8_t n = 0;  // 1 = focus finished, 2 = break finished
  return n;
}

inline void tickPomodoro(uint32_t nowMs) {
  loadPomodoro(nowMs);
  auto& s = state();
  if (!s.pomoRunning || s.pomoMinutes == 0) return;
  if (s.pomoLastTickMs == 0 || nowMs <= s.pomoLastTickMs) {
    s.pomoLastTickMs = nowMs;
    return;
  }
  const uint32_t elapsedSec = (nowMs - s.pomoLastTickMs) / 1000UL;
  if (elapsedSec == 0) return;
  s.pomoLastTickMs += elapsedSec * 1000UL;
  const bool wasBreak = s.pomoInBreak;
  advancePomodoro(elapsedSec);
  if (wasBreak != s.pomoInBreak) writePomodoro();
}

inline void advancePomodoro(uint32_t elapsedSec) {
  auto& s = state();
  if (s.pomoMinutes == 0) {
    s.pomoRunning = false;
    s.pomoInBreak = false;
    s.pomoRemainSec = 0;
    return;
  }

  // Carry the overshoot across phases (O(1) even after very long sleep).
  const int64_t focusSec = static_cast<int64_t>(s.pomoMinutes) * 60;
  const int64_t breakSec = 5 * 60;
  const int64_t cycleSec = focusSec + breakSec;
  int64_t rem = static_cast<int64_t>(s.pomoRemainSec) - static_cast<int64_t>(elapsedSec);
  if (rem <= 0 && cycleSec > 0) {
    const int64_t over = (-rem) % cycleSec;
    const int64_t fullCycles = (-rem) / cycleSec;
    rem = -over;
    if (fullCycles > 0) pomodoroNotice() = s.pomoInBreak ? 2 : 1;
  }
  while (rem <= 0) {
    pomodoroNotice() = s.pomoInBreak ? 2 : 1;
    s.pomoInBreak = !s.pomoInBreak;
    rem += s.pomoInBreak ? breakSec : focusSec;
  }
  s.pomoRemainSec = static_cast<int32_t>(rem);
}

// Called right before sleep: bring the countdown up to date, then store it.
inline void savePomodoro() {
  if (!state().pomoLoaded) return;
  tickPomodoro(millis());
  writePomodoro();
}

inline std::string pomodoroValueLabel() {
  loadPomodoro(millis());
  const auto& s = state();
  if (s.pomoMinutes == 0) return "Tắt";
  char buf[24];
  snprintf(buf, sizeof(buf), "%um", static_cast<unsigned>(s.pomoMinutes));
  return std::string(buf);
}

inline std::string pomodoroStatusBadge() {
  const auto& s = state();
  if (!s.pomoRunning || s.pomoMinutes == 0) return "";
  const int32_t sec = std::max<int32_t>(0, s.pomoRemainSec);
  char buf[24];
  snprintf(buf, sizeof(buf), "%s %02d:%02d", s.pomoInBreak ? "BRK" : "P", static_cast<int>(sec / 60),
           static_cast<int>(sec % 60));
  return std::string(buf);
}

// ---------------------------------------------------------------------------
// Quick Dictionary Swap (A-V <-> V-A or cycle discovered StarDict entries)
// ---------------------------------------------------------------------------
inline std::string cycleDictionary() {
  std::vector<DictionaryEntry> dicts;
  DictionaryRegistry::discover(dicts);
  if (dicts.empty()) return "Không có";

  int curIdx = -1;
  for (size_t i = 0; i < dicts.size(); ++i) {
    if (dicts[i].name == SETTINGS.dictionaryName) {
      curIdx = static_cast<int>(i);
      break;
    }
  }
  const size_t nextIdx = static_cast<size_t>((curIdx + 1) % static_cast<int>(dicts.size()));
  strncpy(SETTINGS.dictionaryName, dicts[nextIdx].name.c_str(), sizeof(SETTINGS.dictionaryName) - 1);
  SETTINGS.dictionaryName[sizeof(SETTINGS.dictionaryName) - 1] = '\0';
  SETTINGS.saveToFile();
  return dicts[nextIdx].name;
}

inline std::string shortDictLabel() {
  if (SETTINGS.dictionaryName[0] == '\0') return "Không có";
  std::string s(SETTINGS.dictionaryName);
  const size_t slash = s.rfind('/');
  if (slash != std::string::npos && slash + 1 < s.size()) s = s.substr(slash + 1);
  if (s.size() > 12) {
    size_t cut = 12;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) --cut;
    s.resize(cut);
  }
  return s;
}

// ---------------------------------------------------------------------------
// ---- Vocabulary row parsing (/Vocab/*.tsv) ----
struct VocabRow {
  std::string word, meaning, ipa, example, hanviet;
};

inline std::string vocabTrim(const std::string& s) {
  const size_t a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
}

// Only real markup: dictionary labels such as <nhạc> or <thgt> are part of the meaning.
inline bool vocabIsHtmlTag(const std::string& s, size_t i) {
  if (++i < s.size() && s[i] == '/') ++i;
  std::string name;
  while (i < s.size() && name.size() < 8 && std::isalpha(static_cast<unsigned char>(s[i])))
    name.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(s[i++]))));
  if (i >= s.size() || (s[i] != '>' && s[i] != ' ' && s[i] != '/')) return false;
  for (const char* t : {"a",  "b",  "i",   "u",   "p",   "br",   "hr",   "ul",    "ol",    "li",    "em",
                        "tr", "td", "div", "sup", "sub", "span", "font", "small", "table", "strong"}) {
    if (name == t) return true;
  }
  return false;
}

inline bool vocabSameAscii(const std::string& a, const std::string& b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    const char x = (a[i] >= 'A' && a[i] <= 'Z') ? a[i] + 32 : a[i];
    const char y = (b[i] >= 'A' && b[i] <= 'Z') ? b[i] + 32 : b[i];
    if (x != y) return false;
  }
  return true;
}

// Dictionary text ("@hello /he'lou/ *  thán từ - chào ...") starts with the headword and IPA,
// which hides the meaning on a card. Keep only the first few senses.
inline std::string cleanVocabMeaning(const std::string& word, const std::string& raw, std::string* ipaOut) {
  std::string s;
  for (size_t i = 0; i < raw.size(); ++i) {
    char c = raw[i];
    if (c == '<' && vocabIsHtmlTag(raw, i)) {
      const size_t e = raw.find('>', i);
      i = (e == std::string::npos) ? raw.size() : e;
      c = ' ';
    }
    if (static_cast<unsigned char>(c) <= ' ') {
      if (!s.empty() && s.back() != ' ') s.push_back(' ');
    } else {
      s.push_back(c);
    }
  }
  s = vocabTrim(s);
  if (!s.empty() && s[0] == '@') s = vocabTrim(s.substr(1));
  if (s.size() >= word.size() && vocabSameAscii(s.substr(0, word.size()), word)) {
    const std::string rest = vocabTrim(s.substr(word.size()));
    if (rest.empty() || rest[0] == '/' || rest[0] == '*') s = rest;
  }
  if (!s.empty() && s[0] == '/') {
    const size_t e = s.find('/', 1);
    if (e != std::string::npos && e < 80) {
      if (ipaOut && ipaOut->empty()) *ipaOut = s.substr(0, e + 1);
      s = vocabTrim(s.substr(e + 1));
    } else if (e == std::string::npos) {
      s.clear();  // cut off inside the pronunciation
    }
  }
  const bool dict = s.rfind("* ", 0) == 0 || (s.find(" * ") != std::string::npos && s.find(" - ") != std::string::npos);
  if (dict) {
    const std::string t = " " + s;
    const auto isMark = [&](size_t i) {
      if (t[i] != ' ' || i + 1 >= t.size()) return false;
      const char m = t[i + 1];
      if (m == '=' || m == '!') return true;
      return (m == '*' || m == '-') && i + 2 < t.size() && t[i + 2] == ' ';
    };
    std::string out, pos;
    int senses = 0;
    for (size_t i = 0; i < t.size() && senses < 3;) {
      if (!isMark(i)) {
        ++i;
        continue;
      }
      const char m = t[i + 1];
      size_t j = i + 2;
      while (j < t.size() && !isMark(j)) ++j;
      const std::string part = vocabTrim(t.substr(i + 2, j - i - 2));
      i = j;
      if (m == '!' && senses > 0) break;  // idioms section
      if (m == '*') pos = part;
      if (m != '-' || part.empty()) continue;
      if (!out.empty()) out += "; ";
      if (!pos.empty()) {
        out += "(" + pos + ") ";
        pos.clear();
      }
      out += part;
      ++senses;
    }
    s = out;
  }
  if (s.size() > 600) {
    size_t n = 600;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    s.resize(n);
    s += "...";
  }
  return s;
}

// Shared daily new-word limit presets and 64-bit FNV-1a hash for low-RAM deduplication.
inline constexpr uint8_t VOCAB_DAILY_NEW_LIMITS[3] = {20, 30, 50};

inline uint64_t vocabHash64(const std::string& s) {
  uint64_t h = 14695981039346656037ULL;
  for (const unsigned char c : s) {
    h ^= static_cast<uint64_t>(c);
    h *= 1099511628211ULL;
  }
  return h;
}

// Returns false for headers and for rows that carry no meaning at all.
inline bool parseVocabRow(const std::string& line, VocabRow& row) {
  row = VocabRow();
  if (line.empty() || line[0] == '#') return false;
  std::string f[5];
  int n = 0;
  size_t start = 0;
  while (n < 5) {
    const size_t tab = (n < 4) ? line.find('\t', start) : std::string::npos;
    f[n++] = vocabTrim(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
    if (tab == std::string::npos) break;
    start = tab + 1;
  }
  // The header row; "word" is also a real entry, whose second column is its IPA.
  const bool header = (f[0] == "word" || f[0] == "Word") && (f[1].empty() || f[1][0] != '/');
  if (n < 2 || f[0].empty() || header) return false;
  row.word = f[0];
  const bool stamp = f[4].find_first_not_of("0123456789") == std::string::npos;
  const bool lookupRow =
      n == 5 && stamp && (!f[4].empty() || vocabSameAscii(f[0], f[1]) || f[2].find("* ") != std::string::npos);
  std::string meaning = f[1];
  if (lookupRow) {  // word, headword, definition, book, timestamp
    meaning = f[2];
    row.example = f[3];
  } else {
    const auto isIpa = [](const std::string& s) {
      return s.size() > 1 && ((s.front() == '/' && s.back() == '/') || (s.front() == '[' && s.back() == ']'));
    };
    if (n >= 3 && !f[2].empty() && (f[1].empty() || isIpa(f[1]))) {  // word, ipa, meaning, ...
      row.ipa = f[1];
      meaning = f[2];
      row.example = f[3];
      row.hanviet = f[4];
    } else if (n == 3) {
      if (!f[2].empty() && f[2][0] == '/')
        row.ipa = f[2];
      else
        row.example = f[2];
    } else {
      row.ipa = f[2];
      row.example = f[3];
      row.hanviet = f[4];
    }
  }
  row.meaning = cleanVocabMeaning(f[0], meaning, &row.ipa);
  if (row.meaning.empty() && !row.example.empty()) {  // decks that only give a translated example
    row.meaning = row.example;
    row.example.clear();
  }
  return !row.meaning.empty();
}

// Compact meaning for Quiz options: strip <...> dictionary tags and keep the first sense (before '|' or ';').
inline std::string compactVocabQuizMeaning(const std::string& raw) {
  std::string stripped;
  stripped.reserve(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '<') {
      const size_t close = raw.find('>', i + 1);
      if (close != std::string::npos && (close - i) <= 24) {
        i = close;
        if (!stripped.empty() && stripped.back() != ' ') stripped.push_back(' ');
        continue;
      }
    }
    stripped.push_back(raw[i]);
  }
  const size_t cutPipe = stripped.find('|');
  const size_t cutSemi = stripped.find(';');
  size_t cut = std::string::npos;
  if (cutPipe != std::string::npos) cut = cutPipe;
  if (cutSemi != std::string::npos && (cut == std::string::npos || cutSemi < cut)) cut = cutSemi;
  if (cut != std::string::npos) stripped.resize(cut);
  std::string out;
  out.reserve(stripped.size());
  for (char c : stripped) {
    if (static_cast<unsigned char>(c) <= ' ') {
      if (!out.empty() && out.back() != ' ') out.push_back(' ');
    } else {
      out.push_back(c);
    }
  }
  out = vocabTrim(out);
  while (!out.empty() && (out.back() == ',' || out.back() == ';' || out.back() == ':' || out.back() == '-')) {
    out.pop_back();
  }
  out = vocabTrim(out);
  return out.empty() ? vocabTrim(raw) : out;
}

// SM-2 Flashcard SRS helper (compatible with /Vocab/reading.tsv)
// ---------------------------------------------------------------------------
struct SrsState {
  int reps = 0;
  int intervalDays = 0;
  float ease = 2.5f;
};

inline SrsState sm2Update(SrsState st, int quality) {
  if (quality < 3) {
    st.reps = 0;
    st.intervalDays = 0;
  } else {
    if (st.reps == 0) {
      st.intervalDays = (quality >= 5) ? 6 : ((quality == 4) ? 3 : 1);
    } else if (st.reps == 1) {
      st.intervalDays = (quality >= 5) ? 10 : ((quality == 4) ? 6 : 3);
    } else {
      const float mult = (quality >= 5) ? (st.ease * 1.3f) : ((quality == 4) ? st.ease : 1.2f);
      st.intervalDays = std::max(st.intervalDays + 1, static_cast<int>(st.intervalDays * mult + 0.5f));
    }
    st.intervalDays = std::min(st.intervalDays, 3650);  // unbounded growth overflows int
    ++st.reps;
  }
  const float q = static_cast<float>(quality);
  st.ease = std::max(1.3f, st.ease + (0.1f - (5.0f - q) * (0.08f + (5.0f - q) * 0.02f)));
  return st;
}

// ---------------------------------------------------------------------------
// Optional Sleep Screen Data Helpers (real SD data only — never fake data)
// ---------------------------------------------------------------------------
struct CachedWeather {
  bool valid = false;
  char city[48] = "";
  char temp[16] = "";
  char desc[48] = "";
  char hiLo[48] = "";
  char humidity[32] = "";
  char updated[16] = "";
  char day1[32] = "";
  char day2[32] = "";
  int code = 3;
  uint32_t fetchedAt = 0;  // UTC epoch of the download; 0 = unknown
};

// Older readings are hidden rather than shown as current
inline constexpr uint32_t WEATHER_MAX_AGE_SEC = 6 * 3600;

struct WeatherLocationCfg {
  char city[48] = "Dĩ An";
  char lat[16] = "10.9068";
  char lon[16] = "106.7694";
  bool hasSaved = false;
};

inline std::string readSmallFileText(const char* path, size_t maxBytes = 16384) {
  recoverFromBak(path);
  HalFile f;
  if (!Storage.openFileForRead("X4P", path, f)) return "";
  std::string out;
  char chunk[256];
  size_t total = 0;
  while (total < maxBytes) {
    const int n = f.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
    if (n <= 0) break;
    out.append(chunk, static_cast<size_t>(n));
    total += static_cast<size_t>(n);
  }
  f.close();
  return out;
}

inline void writeSmallFileText(const char* path, const std::string& content) {
  writeFileAtomic(path, reinterpret_cast<const uint8_t*>(content.data()), content.size());
}

inline bool loadWeatherLocationCfg(WeatherLocationCfg& out) {
  out = WeatherLocationCfg{};
  const std::string data = readSmallFileText("/.crosspoint/weather_cfg.txt", 256);
  if (data.empty()) return false;
  std::vector<std::string> lines;
  std::string cur;
  for (char c : data) {
    if (c == '\r') continue;
    if (c == '\n') {
      lines.push_back(cur);
      cur.clear();
    } else
      cur.push_back(c);
  }
  if (!cur.empty()) lines.push_back(cur);
  if (lines.size() < 3 || lines[1].empty() || lines[2].empty()) return false;
  auto cp = [](char* dst, size_t n, const std::string& src) {
    strncpy(dst, src.c_str(), n - 1);
    dst[n - 1] = '\0';
  };
  cp(out.city, sizeof(out.city), lines[0].empty() ? "Dĩ An" : lines[0]);
  cp(out.lat, sizeof(out.lat), lines[1]);
  cp(out.lon, sizeof(out.lon), lines[2]);
  out.hasSaved = true;
  return true;
}

inline void saveWeatherLocationCfg(const WeatherLocationCfg& cfg) {
  std::string s = std::string(cfg.city) + "\n" + cfg.lat + "\n" + cfg.lon + "\n";
  writeSmallFileText("/.crosspoint/weather_cfg.txt", s);
}

inline bool loadCachedWeather(CachedWeather& out) {
  out = CachedWeather{};
  HalFile f;
  if (!Storage.openFileForRead("X4P", "/.crosspoint/weather.txt", f)) return false;
  char buf[512];
  const int got = f.read(reinterpret_cast<uint8_t*>(buf), sizeof(buf) - 1);
  f.close();
  if (got <= 0) return false;
  buf[got] = '\0';

  std::vector<std::string> lines;
  std::string cur;
  for (int i = 0; i < got; ++i) {
    const char c = buf[i];
    if (c == '\r') continue;
    if (c == '\n') {
      lines.push_back(cur);
      cur.clear();
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty()) lines.push_back(cur);
  if (lines.size() < 3 || lines[1].empty()) return false;

  auto cp = [](char* dst, size_t n, const std::string& src) {
    strncpy(dst, src.c_str(), n - 1);
    dst[n - 1] = '\0';
  };
  cp(out.city, sizeof(out.city), lines[0]);
  cp(out.temp, sizeof(out.temp), lines[1]);
  cp(out.desc, sizeof(out.desc), lines[2]);
  if (lines.size() > 3) cp(out.hiLo, sizeof(out.hiLo), lines[3]);
  if (lines.size() > 4) cp(out.humidity, sizeof(out.humidity), lines[4]);
  if (lines.size() > 5) cp(out.updated, sizeof(out.updated), lines[5]);
  if (lines.size() > 6) cp(out.day1, sizeof(out.day1), lines[6]);
  if (lines.size() > 7) cp(out.day2, sizeof(out.day2), lines[7]);
  if (lines.size() > 8) out.code = static_cast<int>(strtol(lines[8].c_str(), nullptr, 10));
  if (lines.size() > 9) out.fetchedAt = static_cast<uint32_t>(strtoul(lines[9].c_str(), nullptr, 10));
  const time_t nowSec = wallClockNow();
  const int64_t ageSec = static_cast<int64_t>(nowSec) - static_cast<int64_t>(out.fetchedAt);
  if (out.fetchedAt == 0 || !isRtcValid(nowSec) || ageSec > WEATHER_MAX_AGE_SEC || ageSec < -3600) {
    return false;
  }
  out.valid = true;
  return true;
}

inline bool loadRandomHighlightQuote(std::string& quoteOut, std::string& bookOut) {
  quoteOut.clear();
  bookOut.clear();

  const char* paths[2] = {"/.crosspoint/highlights.txt", "/My Clippings.txt"};
  HalFile f;
  int foundPath = -1;
  for (int i = 0; i < 2; ++i) {
    if (Storage.openFileForRead("X4P", paths[i], f)) {
      foundPath = i;
      break;
    }
  }
  if (foundPath < 0) return false;

  // Read the latest MAX_BYTES (tail) so newly added clippings always show up.
  constexpr size_t MAX_BYTES = 16384;
  const size_t fsize = static_cast<size_t>(f.size());
  bool fromTail = false;
  if (fsize > MAX_BYTES) {
    f.seek(static_cast<uint32_t>(fsize - MAX_BYTES));
    fromTail = true;
  }
  std::string data;
  char chunk[512];
  size_t total = 0;
  while (total < MAX_BYTES) {
    const int n = f.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
    if (n <= 0) break;
    data.append(chunk, static_cast<size_t>(n));
    total += static_cast<size_t>(n);
  }
  f.close();
  if (data.empty()) return false;

  // Strip UTF-8 BOM if present at start of file
  if (!fromTail && data.size() >= 3 && static_cast<unsigned char>(data[0]) == 0xEF &&
      static_cast<unsigned char>(data[1]) == 0xBB && static_cast<unsigned char>(data[2]) == 0xBF) {
    data.erase(0, 3);
  }

  std::vector<std::pair<std::string, std::string>> quotes;
  if (foundPath == 0) {
    // Simple TSV format: quote \t book
    size_t pos = 0;
    if (fromTail) {
      const size_t nl = data.find('\n');
      if (nl != std::string::npos) pos = nl + 1;
    }
    while (pos < data.size()) {
      size_t eol = data.find('\n', pos);
      if (eol == std::string::npos) eol = data.size();
      std::string line = data.substr(pos, eol - pos);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      pos = eol + 1;
      if (line.size() < 12) continue;
      const size_t tab = line.find('\t');
      if (tab != std::string::npos) {
        quotes.emplace_back(line.substr(0, tab), line.substr(tab + 1));
      } else {
        quotes.emplace_back(line, "");
      }
      if (quotes.size() > 60) quotes.erase(quotes.begin());
    }
  } else {
    // Kindle/CrossPoint My Clippings.txt separated by "=========="
    size_t pos = 0;
    if (fromTail) {
      const size_t firstSep = data.find("==========");
      if (firstSep != std::string::npos) pos = firstSep + 10;
    }
    while (pos < data.size()) {
      size_t sep = data.find("==========", pos);
      std::string block = (sep == std::string::npos) ? data.substr(pos) : data.substr(pos, sep - pos);
      if (sep == std::string::npos)
        pos = data.size();
      else
        pos = sep + 10;

      std::vector<std::string> bl;
      size_t bp = 0;
      while (bp < block.size()) {
        size_t eol = block.find('\n', bp);
        if (eol == std::string::npos) eol = block.size();
        std::string line = block.substr(bp, eol - bp);
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty()) bl.push_back(line);
        bp = eol + 1;
      }
      if (bl.size() >= 3) {
        std::string book = bl[0];
        if (book.size() >= 3 && static_cast<unsigned char>(book[0]) == 0xEF &&
            static_cast<unsigned char>(book[1]) == 0xBB && static_cast<unsigned char>(book[2]) == 0xBF) {
          book.erase(0, 3);
        }
        // Join all quote lines (bl[2..]) so multi-paragraph clippings stay complete
        std::string q;
        for (size_t k = 2; k < bl.size(); ++k) {
          if (!q.empty()) q += " ";
          q += bl[k];
        }
        if (q.size() >= 18) quotes.emplace_back(q, book);
        if (quotes.size() > 60) quotes.erase(quotes.begin());
      }
    }
  }

  if (quotes.empty()) return false;
  const time_t nowSec = wallClockNow();
  const size_t idx = (nowSec > 0 ? static_cast<size_t>(nowSec / 60) : 0) % quotes.size();
  quoteOut = quotes[idx].first;
  bookOut = quotes[idx].second;
  return true;
}

// ---------------------------------------------------------------------------
// Persistent Book Favorites (/.crosspoint/favorites.txt)
// ---------------------------------------------------------------------------
inline constexpr char FAVORITES_PATH[] = "/.crosspoint/favorites.txt";
inline constexpr char VOCAB_SRS_PATH[] = "/.crosspoint/vocab_srs.tsv";
// Must cover the whole file: saveVocabSrs() rewrites it from what was loaded.
inline constexpr size_t VOCAB_SRS_MAX_BYTES = 131072;

inline std::vector<std::string>& favoritesList() {
  static std::vector<std::string> favs;
  return favs;
}

inline bool& favoritesLoadedFlag() {
  static bool loaded = false;
  return loaded;
}

inline void loadFavorites() {
  if (favoritesLoadedFlag()) return;
  favoritesLoadedFlag() = true;
  auto& favs = favoritesList();
  favs.clear();
  HalFile f;
  recoverFromBak(FAVORITES_PATH);
  if (!Storage.openFileForRead("X4P", FAVORITES_PATH, f)) return;
  std::string data;
  char chunk[256];
  size_t total = 0;
  while (total < 65536) {
    const int n = f.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
    if (n <= 0) break;
    data.append(chunk, static_cast<size_t>(n));
    total += static_cast<size_t>(n);
  }
  f.close();
  size_t pos = 0;
  while (pos < data.size()) {
    size_t eol = data.find('\n', pos);
    if (eol == std::string::npos) eol = data.size();
    std::string line = data.substr(pos, eol - pos);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (!line.empty()) favs.push_back(line);
    pos = eol + 1;
  }
}

inline void saveFavorites() {
  std::string out;
  for (const auto& p : favoritesList()) {
    if (p.empty()) continue;
    out += p;
    out += '\n';
  }
  writeSmallFileText(FAVORITES_PATH, out);
}

inline bool isFavoriteBook(const std::string& path) {
  if (path.empty()) return false;
  loadFavorites();
  const auto& favs = favoritesList();
  return std::find(favs.begin(), favs.end(), path) != favs.end();
}

inline bool toggleFavoriteBook(const std::string& path) {
  if (path.empty()) return false;
  loadFavorites();
  auto& favs = favoritesList();
  auto it = std::find(favs.begin(), favs.end(), path);
  bool added = false;
  if (it != favs.end()) {
    favs.erase(it);
  } else {
    favs.push_back(path);
    added = true;
  }
  saveFavorites();
  return added;
}

// ---------------------------------------------------------------------------
// Persistent Vocab Preferences (/.crosspoint/vocab_prefs.cfg)
// Stores daily new-word limit (20/30/50), active deck index, quiz direction (0=En->Vi, 1=Vi->En, 2=Mixed),
// and today's newly learned word counter.
// ---------------------------------------------------------------------------
struct VocabPrefs {
  uint8_t dailyNewLimit = 20;  // 20, 30, or 50
  uint8_t deckIdx = 0;
  uint8_t quizDir = 0;  // 0=Anh - Viet, 1=Viet - Anh, 2=2 chieu
  uint32_t newTodayDay = 0;
  uint16_t newTodayCount = 0;
  uint8_t shuffle = 0;  // 0=in order, 1=shuffle deck
  uint8_t hideIpa = 0;  // 0=show IPA, 1=hide IPA on front & quiz
};

inline VocabPrefs& vocabPrefsState() {
  static VocabPrefs p;
  return p;
}

inline bool& vocabPrefsLoadedFlag() {
  static bool loaded = false;
  return loaded;
}

inline uint8_t normalizeVocabNewLimit(uint8_t v) {
  if (v <= 20) return 20;
  if (v <= 30) return 30;
  return 50;
}

inline void loadVocabPrefs() {
  auto& p = vocabPrefsState();
  if (vocabPrefsLoadedFlag()) {
    const uint32_t today = currentEpochDay();
    if (today > 0 && p.newTodayDay != today) {
      p.newTodayDay = today;
      p.newTodayCount = 0;
    }
    return;
  }
  vocabPrefsLoadedFlag() = true;
  HalFile f;
  if (Storage.openFileForRead("X4P", VOCAB_PREFS_PATH, f)) {
    char buf[64];
    const int n = f.read(reinterpret_cast<uint8_t*>(buf), sizeof(buf) - 1);
    f.close();
    if (n > 0) {
      buf[n] = '\0';
      unsigned lim = 20, deck = 0, dir = 0, cnt = 0, shuf = 0, hide = 0;
      unsigned long day = 0;
      if (sscanf(buf, "%u %u %u %lu %u %u %u", &lim, &deck, &dir, &day, &cnt, &shuf, &hide) >= 3) {
        p.dailyNewLimit = normalizeVocabNewLimit(static_cast<uint8_t>(lim));
        p.deckIdx = static_cast<uint8_t>(deck);
        p.quizDir = static_cast<uint8_t>(dir <= 2 ? dir : 0);
        p.newTodayDay = static_cast<uint32_t>(day);
        p.newTodayCount = static_cast<uint16_t>(cnt);
        p.shuffle = shuf ? 1 : 0;
        p.hideIpa = hide ? 1 : 0;
      }
    }
  }
  const uint32_t today = currentEpochDay();
  if (today > 0 && p.newTodayDay != today) {
    p.newTodayDay = today;
    p.newTodayCount = 0;
  }
}

inline void saveVocabPrefs() {
  auto& p = vocabPrefsState();
  char buf[64];
  const int n = snprintf(buf, sizeof(buf), "%u %u %u %lu %u %u %u\n", static_cast<unsigned>(p.dailyNewLimit),
                         static_cast<unsigned>(p.deckIdx), static_cast<unsigned>(p.quizDir),
                         static_cast<unsigned long>(p.newTodayDay), static_cast<unsigned>(p.newTodayCount),
                         static_cast<unsigned>(p.shuffle ? 1 : 0), static_cast<unsigned>(p.hideIpa ? 1 : 0));
  if (n <= 0) return;
  HalFile f;
  if (Storage.openFileForWrite("X4P", VOCAB_PREFS_PATH, f)) {
    f.write(reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(n));
    f.close();
  }
}

inline void setVocabDailyNewLimit(uint8_t lim) {
  loadVocabPrefs();
  vocabPrefsState().dailyNewLimit = normalizeVocabNewLimit(lim);
  saveVocabPrefs();
}

inline void cycleVocabDailyNewLimit() {
  loadVocabPrefs();
  const uint8_t cur = vocabPrefsState().dailyNewLimit;
  vocabPrefsState().dailyNewLimit = (cur == 20) ? 30 : (cur == 30 ? 50 : 20);
  saveVocabPrefs();
}

inline uint8_t vocabDailyNewLimit() {
  loadVocabPrefs();
  return vocabPrefsState().dailyNewLimit;
}

inline uint16_t vocabNewTodayCount() {
  loadVocabPrefs();
  return vocabPrefsState().newTodayCount;
}

inline uint32_t vocabDailyNewRemaining() {
  loadVocabPrefs();
  const auto& p = vocabPrefsState();
  return (p.newTodayCount >= p.dailyNewLimit) ? 0u : static_cast<uint32_t>(p.dailyNewLimit - p.newTodayCount);
}

inline uint8_t vocabDeckIdxPref() {
  loadVocabPrefs();
  return vocabPrefsState().deckIdx;
}

inline void setVocabDeckIdx(uint8_t idx) {
  loadVocabPrefs();
  vocabPrefsState().deckIdx = idx;
  saveVocabPrefs();
}

inline uint8_t vocabQuizDir() {
  loadVocabPrefs();
  return vocabPrefsState().quizDir;
}

inline const char* vocabQuizDirLabel(uint8_t dir) {
  if (dir == 1) return "Việt - Anh";
  if (dir == 2) return "2 chiều";
  return "Anh - Việt";
}

inline void cycleVocabQuizDir() {
  loadVocabPrefs();
  vocabPrefsState().quizDir = static_cast<uint8_t>((vocabPrefsState().quizDir + 1) % 3);
  saveVocabPrefs();
}

inline bool vocabShuffle() {
  loadVocabPrefs();
  return vocabPrefsState().shuffle != 0;
}

inline void toggleVocabShuffle() {
  loadVocabPrefs();
  vocabPrefsState().shuffle = vocabPrefsState().shuffle ? 0 : 1;
  saveVocabPrefs();
}

inline bool vocabHideIpa() {
  loadVocabPrefs();
  return vocabPrefsState().hideIpa != 0;
}

inline void toggleVocabHideIpa() {
  loadVocabPrefs();
  vocabPrefsState().hideIpa = vocabPrefsState().hideIpa ? 0 : 1;
  saveVocabPrefs();
}

// ---------------------------------------------------------------------------
// Persistent lapse counter (/.crosspoint/vocab_lapses.tsv) & auto Hard Words notebook (/Vocab/hard_words.tsv)
// ---------------------------------------------------------------------------
inline std::unordered_map<std::string, uint16_t>& vocabLapseMap() {
  static std::unordered_map<std::string, uint16_t> m;
  return m;
}

inline bool& vocabLapsesLoadedFlag() {
  static bool loaded = false;
  return loaded;
}

inline std::string vocabSanitizeTsvField(const std::string& raw) {
  std::string out;
  out.reserve(raw.size());
  for (char c : raw) {
    if (c == '\t' || c == '\r' || c == '\n')
      out.push_back(' ');
    else
      out.push_back(c);
  }
  return vocabTrim(out);
}

inline void loadVocabLapses() {
  if (vocabLapsesLoadedFlag()) return;
  vocabLapsesLoadedFlag() = true;
  auto& m = vocabLapseMap();
  m.clear();
  HalFile f;
  if (!Storage.openFileForRead("X4P", VOCAB_LAPSE_PATH, f)) return;
  std::string data;
  char chunk[512];
  size_t total = 0;
  while (total < 65536) {
    const int n = f.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
    if (n <= 0) break;
    data.append(chunk, static_cast<size_t>(n));
    total += static_cast<size_t>(n);
  }
  f.close();
  size_t pos = 0;
  while (pos < data.size()) {
    size_t eol = data.find('\n', pos);
    if (eol == std::string::npos) eol = data.size();
    std::string line = data.substr(pos, eol - pos);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    pos = eol + 1;
    const size_t t = line.find('\t');
    if (t == std::string::npos || t == 0) continue;
    const unsigned cnt = static_cast<unsigned>(strtoul(line.c_str() + t + 1, nullptr, 10));
    if (cnt > 0) m[line.substr(0, t)] = static_cast<uint16_t>(std::min<unsigned>(cnt, 65000));
  }
}

inline void saveVocabLapses() {
  const auto& m = vocabLapseMap();
  std::string out;
  out.reserve(m.size() * 20);
  char tail[24];
  for (const auto& kv : m) {
    if (kv.first.empty() || kv.second == 0) continue;
    const int n = snprintf(tail, sizeof(tail), "\t%u\n", static_cast<unsigned>(kv.second));
    if (n <= 0) continue;
    out += kv.first;
    out += tail;
  }
  HalFile f;
  if (Storage.openFileForWrite("X4P", VOCAB_LAPSE_PATH, f)) {
    f.write(reinterpret_cast<const uint8_t*>(out.data()), out.size());
    f.close();
  }
}

inline bool appendHardWordTsv(const std::string& word, const std::string& ipa, const std::string& meaning,
                              const std::string& example) {
  const std::string w = vocabSanitizeTsvField(word);
  if (w.empty()) return false;
  std::string existing;
  HalFile rf;
  if (Storage.openFileForRead("X4P", VOCAB_HARD_TSV_PATH, rf)) {
    char chunk[512];
    size_t total = 0;
    while (total < 131072) {
      const int n = rf.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
      if (n <= 0) break;
      existing.append(chunk, static_cast<size_t>(n));
      total += static_cast<size_t>(n);
    }
    rf.close();
  }
  const std::string needle = w + "\t";
  size_t pos = 0;
  while (pos < existing.size()) {
    size_t eol = existing.find('\n', pos);
    if (eol == std::string::npos) eol = existing.size();
    if (eol - pos >= needle.size() && existing.compare(pos, needle.size(), needle) == 0) {
      return false;
    }
    pos = eol + 1;
  }
  if (existing.empty()) {
    existing = "# Sổ từ khó (tự lưu khi bấm Quên >= 2 lần)\n# word\tIPA\tmeaning\texample\n";
  } else if (existing.back() != '\n') {
    existing.push_back('\n');
  }
  existing += w;
  existing.push_back('\t');
  existing += vocabSanitizeTsvField(ipa);
  existing.push_back('\t');
  existing += vocabSanitizeTsvField(meaning);
  existing.push_back('\t');
  existing += vocabSanitizeTsvField(example);
  existing.push_back('\n');
  HalFile wf;
  if (!Storage.openFileForWrite("X4P", VOCAB_HARD_TSV_PATH, wf)) return false;
  wf.write(reinterpret_cast<const uint8_t*>(existing.data()), existing.size());
  wf.close();
  return true;
}

inline std::string loadVocabDeckPath() {
  HalFile f;
  if (!Storage.openFileForRead("X4P", VOCAB_DECK_NAME_PATH, f)) return "";
  char buf[256];
  const int n = f.read(reinterpret_cast<uint8_t*>(buf), sizeof(buf) - 1);
  f.close();
  if (n <= 0) return "";
  buf[n] = '\0';
  return vocabTrim(std::string(buf));
}

inline void saveVocabDeckPath(const std::string& path) {
  if (path.empty() || path.size() > 250) return;
  HalFile f;
  if (!Storage.openFileForWrite("X4P", VOCAB_DECK_NAME_PATH, f)) return;
  f.write(reinterpret_cast<const uint8_t*>(path.data()), path.size());
  f.close();
}

inline bool removeHardWordTsv(const std::string& word) {
  const std::string w = vocabSanitizeTsvField(word);
  if (w.empty()) return false;
  HalFile rf;
  if (!Storage.openFileForRead("X4P", VOCAB_HARD_TSV_PATH, rf)) return false;
  std::string existing;
  char chunk[512];
  size_t total = 0;
  while (total < 131072) {
    const int n = rf.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
    if (n <= 0) break;
    existing.append(chunk, static_cast<size_t>(n));
    total += static_cast<size_t>(n);
  }
  rf.close();
  const std::string needle = w + "\t";
  std::string out;
  out.reserve(existing.size());
  bool removed = false;
  size_t pos = 0;
  while (pos < existing.size()) {
    size_t eol = existing.find('\n', pos);
    const size_t next = (eol == std::string::npos) ? existing.size() : (eol + 1);
    const size_t lineLen = (eol == std::string::npos) ? (existing.size() - pos) : (eol - pos);
    if (lineLen >= needle.size() && existing.compare(pos, needle.size(), needle) == 0) {
      removed = true;
    } else {
      out.append(existing, pos, next - pos);
    }
    pos = next;
  }
  if (!removed) return false;
  HalFile wf;
  if (!Storage.openFileForWrite("X4P", VOCAB_HARD_TSV_PATH, wf)) return false;
  wf.write(reinterpret_cast<const uint8_t*>(out.data()), out.size());
  wf.close();
  return true;
}

inline void resetVocabLapse(const std::string& word) {
  if (word.empty()) return;
  loadVocabLapses();
  auto& m = vocabLapseMap();
  auto it = m.find(word);
  if (it != m.end()) {
    m.erase(it);
    saveVocabLapses();
  }
}

inline bool recordVocabForget(const std::string& word, const std::string& ipa, const std::string& meaning,
                              const std::string& example) {
  if (word.empty()) return false;
  loadVocabLapses();
  auto& m = vocabLapseMap();
  const uint16_t cnt = ++m[word];
  saveVocabLapses();
  if (cnt >= 2) {
    return appendHardWordTsv(word, ipa, meaning, example);
  }
  return false;
}

// ---------------------------------------------------------------------------
// Persistent SM-2 Vocab SRS Progress (/.crosspoint/vocab_srs.tsv)
// Format per line: word \t reps \t intervalDays \t ease_x100 \t dueEpochDay
// ---------------------------------------------------------------------------
struct VocabSrsEntry {
  std::string word;
  int reps = 0;
  int intervalDays = 0;
  int easeX100 = 250;
  uint32_t dueDay = 0;
};

inline std::vector<VocabSrsEntry>& vocabSrsList() {
  static std::vector<VocabSrsEntry> entries;
  return entries;
}

// word -> position in vocabSrsList(): big decks looked up every word with a linear scan.
inline std::unordered_map<std::string, size_t>& vocabSrsIndex() {
  static std::unordered_map<std::string, size_t> idx;
  return idx;
}

inline bool& vocabSrsLoadedFlag() {
  static bool loaded = false;
  return loaded;
}

inline void loadVocabSrs() {
  if (vocabSrsLoadedFlag()) return;
  vocabSrsLoadedFlag() = true;
  auto& entries = vocabSrsList();
  entries.clear();
  vocabSrsIndex().clear();
  HalFile f;
  recoverFromBak(VOCAB_SRS_PATH);
  if (!Storage.openFileForRead("X4P", VOCAB_SRS_PATH, f)) return;
  std::string data;
  char chunk[512];
  size_t total = 0;
  while (total < VOCAB_SRS_MAX_BYTES) {
    const int n = f.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
    if (n <= 0) break;
    data.append(chunk, static_cast<size_t>(n));
    total += static_cast<size_t>(n);
  }
  f.close();
  size_t pos = 0;
  while (pos < data.size()) {
    size_t eol = data.find('\n', pos);
    if (eol == std::string::npos) eol = data.size();
    std::string line = data.substr(pos, eol - pos);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    pos = eol + 1;
    const size_t t1 = line.find('\t');
    if (t1 == std::string::npos || t1 == 0) continue;
    VocabSrsEntry e;
    e.word = line.substr(0, t1);
    unsigned long due = 0;
    if (sscanf(line.c_str() + t1 + 1, "%d\t%d\t%d\t%lu", &e.reps, &e.intervalDays, &e.easeX100, &due) >= 3) {
      e.dueDay = static_cast<uint32_t>(due);
      vocabSrsIndex().emplace(e.word, entries.size());  // first entry wins
      entries.push_back(e);
    }
  }
}

inline void saveVocabSrs() {
  std::string out;
  out.reserve(vocabSrsList().size() * 32);
  char tail[64];
  for (const auto& e : vocabSrsList()) {
    if (e.word.empty()) continue;
    const int n = snprintf(tail, sizeof(tail), "\t%d\t%d\t%d\t%lu\n", e.reps, e.intervalDays, e.easeX100,
                           static_cast<unsigned long>(e.dueDay));
    if (n <= 0) continue;
    out += e.word;
    out += tail;
  }
  writeSmallFileText(VOCAB_SRS_PATH, out);
}

inline void recordVocabReview(const std::string& word, int quality) {
  if (word.empty()) return;
  loadVocabSrs();
  auto& entries = vocabSrsList();
  VocabSrsEntry* found = nullptr;
  const auto hit = vocabSrsIndex().find(word);
  if (hit != vocabSrsIndex().end()) found = &entries[hit->second];
  if (!found) {
    VocabSrsEntry e;
    e.word = word;
    vocabSrsIndex().emplace(word, entries.size());
    entries.push_back(e);
    found = &entries.back();
  }
  const bool firstTimeLearning = (found->reps == 0);
  SrsState st;
  st.reps = found->reps;
  st.intervalDays = found->intervalDays;
  st.ease = static_cast<float>(found->easeX100) / 100.0f;
  st = sm2Update(st, quality);
  found->reps = st.reps;
  found->intervalDays = st.intervalDays;
  found->easeX100 = static_cast<int>(st.ease * 100.0f + 0.5f);
  const uint32_t today = currentEpochDay();
  const bool wasNewWord = firstTimeLearning;
  if (wasNewWord) {
    loadVocabPrefs();
    auto& p = vocabPrefsState();
    if (today > 0 && p.newTodayDay != today) {
      p.newTodayDay = today;
      p.newTodayCount = 0;
    }
    ++p.newTodayCount;
    saveVocabPrefs();
  }
  found->dueDay = (quality < 3) ? today : (today + static_cast<uint32_t>(std::max(1, st.intervalDays)));
  loadStats();
  rollDayIfNeeded(currentEpochDay());
  ++state().weekVocabReviews[6];
  saveStatsAtomic();
  saveVocabSrs();
}

inline void getVocabSrsSummary(uint32_t totalWords, uint32_t& dueOut, uint32_t& learnedOut) {
  loadVocabSrs();
  const uint32_t today = currentEpochDay();
  uint32_t learned = 0;
  uint32_t notDue = 0;
  for (const auto& e : vocabSrsList()) {
    if (e.reps > 0) ++learned;
    if (today > 0 && e.dueDay > today) ++notDue;
  }
  learnedOut = std::min(learned, totalWords);
  dueOut = (totalWords > notDue) ? (totalWords - notDue) : 0;
}

inline const VocabSrsEntry* findVocabSrsEntry(const std::string& word) {
  loadVocabSrs();
  const auto hit = vocabSrsIndex().find(word);
  return hit == vocabSrsIndex().end() ? nullptr : &vocabSrsList()[hit->second];
}

inline bool isVocabWordLearned(const std::string& word) {
  const VocabSrsEntry* e = findVocabSrsEntry(word);
  return e != nullptr && e->reps > 0;
}

inline bool isVocabWordDue(const std::string& word) {
  const VocabSrsEntry* e = findVocabSrsEntry(word);
  if (!e) return true;
  const uint32_t today = currentEpochDay();
  return (today == 0) || (e->dueDay <= today);
}

inline int previewVocabIntervalDays(const std::string& word, int quality) {
  if (quality < 3) return 0;
  const VocabSrsEntry* e = findVocabSrsEntry(word);
  SrsState st;
  if (e) {
    st.reps = e->reps;
    st.intervalDays = e->intervalDays;
    st.ease = static_cast<float>(e->easeX100) / 100.0f;
  }
  return std::max(1, sm2Update(st, quality).intervalDays);
}

// ---------------------------------------------------------------------------
// Deduplicated Finished-Book Tracker (/.crosspoint/finished_books.txt)
// ---------------------------------------------------------------------------
inline std::string& finishedBooksCache() {
  static std::string cache;
  return cache;
}
inline bool& finishedBooksLoaded() {
  static bool loaded = false;
  return loaded;
}
// ---------------------------------------------------------------------------
// Last visited Folder path in LibraryListActivity (/.crosspoint/last_lib_dir.txt)
// ---------------------------------------------------------------------------
inline std::string& lastSavedLibraryDirCache() {
  static std::string cached;
  return cached;
}

inline std::string loadLastLibraryDir() {
  HalFile f;
  if (!Storage.openFileForRead("X4P", LAST_LIBRARY_DIR_PATH, f)) return "/";
  char buf[256];
  const int n = f.read(reinterpret_cast<uint8_t*>(buf), sizeof(buf) - 1);
  f.close();
  if (n <= 0) return "/";
  buf[n] = '\0';
  std::string out = vocabTrim(std::string(buf));
  if (out.empty() || out[0] != '/') return "/";
  lastSavedLibraryDirCache() = out;
  return out;
}

inline void saveLastLibraryDir(const std::string& dir) {
  std::string d = dir.empty() ? std::string("/") : dir;
  if (d[0] != '/') return;
  if (d.size() > 250) return;
  std::string& cached = lastSavedLibraryDirCache();
  if (cached == d) return;
  HalFile f;
  if (!Storage.openFileForWrite("X4P", LAST_LIBRARY_DIR_PATH, f)) return;
  f.write(reinterpret_cast<const uint8_t*>(d.data()), d.size());
  f.close();
  cached = std::move(d);
}

inline bool isBookFinished(const std::string& path) {
  if (path.empty()) return false;
  if (!finishedBooksLoaded()) {
    finishedBooksLoaded() = true;
    std::string& cache = finishedBooksCache();
    cache.clear();
    HalFile rf;
    recoverFromBak(FINISHED_BOOKS_PATH);
    if (Storage.openFileForRead("X4P", FINISHED_BOOKS_PATH, rf)) {
      char chunk[256];
      size_t total = 0;
      while (total < 65536) {
        const int n = rf.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
        if (n <= 0) break;
        cache.append(chunk, static_cast<size_t>(n));
        total += static_cast<size_t>(n);
      }
      rf.close();
    }
  }
  const std::string& cache = finishedBooksCache();
  if (cache.empty()) return false;
  size_t pos = 0;
  while (pos < cache.size()) {
    size_t nl = cache.find('\n', pos);
    const size_t end = (nl == std::string::npos) ? cache.size() : nl;
    size_t len = end - pos;
    if (len > 0 && cache[pos + len - 1] == '\r') --len;
    if (len == path.size() && cache.compare(pos, len, path) == 0) return true;
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  return false;
}

inline void recordBookFinished(const std::string& path) {
  if (path.empty()) return;
  loadStats();
  auto& s = state();
  uint32_t curYm = 0;
  uint16_t curY = 0;
  currentYearMonth(curYm, curY);

  std::string data;
  HalFile rf;
  recoverFromBak(FINISHED_BOOKS_PATH);
  if (Storage.openFileForRead("X4P", FINISHED_BOOKS_PATH, rf)) {
    char chunk[256];
    size_t total = 0;
    while (total < 65536) {
      const int n = rf.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
      if (n <= 0) break;
      data.append(chunk, static_cast<size_t>(n));
      total += static_cast<size_t>(n);
    }
    rf.close();
  }
  // Whole-line match: one path can be the tail of another
  if (("\n" + data).find("\n" + path + "\n") != std::string::npos) return;

  writeSmallFileText(FINISHED_BOOKS_PATH, data + path + "\n");
  ++s.monthBooks;
  ++s.yearBooks;
  if (curYm != 0) s.lastYearMonth = curYm;
  if (curY != 0) s.lastYear = curY;
  finishedBooksLoaded() = false;
  saveStatsAtomic();
}

// Toggle finished status for a book (returns true if now marked finished)
// Books the reader has un-marked; the Home screen must not mark them again.
static constexpr const char* UNFINISHED_PATH = "/.crosspoint/unfinished.txt";

inline std::string& autoFinishBlockCache() {
  static std::string cache;
  return cache;
}

inline bool isAutoFinishBlocked(const std::string& path) {
  std::string& cache = autoFinishBlockCache();
  if (cache.empty()) cache = "\n" + readSmallFileText(UNFINISHED_PATH, 16384);
  return cache.find("\n" + path + "\n") != std::string::npos;
}

inline void blockAutoFinish(const std::string& path) {
  if (isAutoFinishBlocked(path)) return;
  const std::string data = readSmallFileText(UNFINISHED_PATH, 16384) + path + "\n";
  writeSmallFileText(UNFINISHED_PATH, data);
  autoFinishBlockCache() = "\n" + data;
}

inline bool toggleBookFinished(const std::string& path) {
  if (path.empty()) return false;
  if (!isBookFinished(path)) {
    recordBookFinished(path);
    return true;
  }
  loadStats();
  auto& s = state();
  std::string data;
  HalFile rf;
  recoverFromBak(FINISHED_BOOKS_PATH);
  if (Storage.openFileForRead("X4P", FINISHED_BOOKS_PATH, rf)) {
    char chunk[256];
    size_t total = 0;
    while (total < 65536) {
      const int n = rf.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
      if (n <= 0) break;
      data.append(chunk, static_cast<size_t>(n));
      total += static_cast<size_t>(n);
    }
    rf.close();
  }
  std::string out;
  out.reserve(data.size());
  size_t pos = 0;
  bool removed = false;
  while (pos < data.size()) {
    size_t nl = data.find('\n', pos);
    const size_t end = (nl == std::string::npos) ? data.size() : nl;
    size_t len = end - pos;
    if (len > 0 && data[pos + len - 1] == '\r') --len;
    if (len == path.size() && data.compare(pos, len, path) == 0) {
      removed = true;
    } else if (len > 0) {
      out.append(data, pos, len);
      out.push_back('\n');
    }
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
  if (removed) {
    blockAutoFinish(path);
    writeSmallFileText(FINISHED_BOOKS_PATH, out);
    if (s.monthBooks > 0) --s.monthBooks;
    if (s.yearBooks > 0) --s.yearBooks;
    finishedBooksLoaded() = false;
    saveStatsAtomic();
  }
  return false;
}

// --- "Where was I" reminder: last day each book was open -------------------
inline constexpr char LAST_READ_PATH[] = "/.crosspoint/last_read.tsv";

// Records that `path` was opened today and returns the days since the time before (0 if unknown).
inline uint32_t noteBookOpened(const std::string& path) {
  const uint32_t today = currentEpochDay();
  if (path.empty() || today == 0) return 0;
  const std::string old = readSmallFileText(LAST_READ_PATH, 12288);
  std::string out = path + "\t" + std::to_string(today) + "\n";
  uint32_t last = 0;
  size_t kept = 1;
  for (size_t pos = 0, nl; (nl = old.find('\n', pos)) != std::string::npos; pos = nl + 1) {
    const size_t tab = old.find('\t', pos);
    if (tab == std::string::npos || tab > nl) continue;
    if (old.compare(pos, tab - pos, path) == 0) {
      last = static_cast<uint32_t>(strtoul(old.c_str() + tab + 1, nullptr, 10));
    } else if (kept < 48 && out.size() + (nl - pos) < 12000) {
      out.append(old, pos, nl - pos + 1);
      ++kept;
    }
  }
  if (last != today) writeSmallFileText(LAST_READ_PATH, out);
  return (last != 0 && today > last) ? today - last : 0;
}

// --- Finish-by goal: one book, one date ------------------------------------
inline constexpr char FINISH_GOAL_PATH[] = "/.crosspoint/finish_goal.txt";

struct FinishGoal {
  std::string path;
  uint32_t dueDay = 0;
  uint32_t stampDay = 0;  // day startPct was taken
  int startPct = 0;
};

inline FinishGoal& finishGoal() {
  static FinishGoal goal;
  static bool loaded = false;
  if (!loaded) {
    loaded = true;
    const std::string data = readSmallFileText(FINISH_GOAL_PATH, 1024);
    const size_t nl = data.find('\n');
    if (nl != std::string::npos) {
      const char* p = data.c_str() + nl + 1;
      char* end = nullptr;
      goal.dueDay = static_cast<uint32_t>(strtoul(p, &end, 10));
      goal.stampDay = static_cast<uint32_t>(strtoul(end, &end, 10));
      goal.startPct = static_cast<int>(strtol(end, &end, 10));
      if (goal.dueDay != 0) goal.path = data.substr(0, nl);
    }
  }
  return goal;
}

inline void saveFinishGoal() {
  const FinishGoal& g = finishGoal();
  writeSmallFileText(FINISH_GOAL_PATH, g.path.empty()
                                           ? std::string()
                                           : g.path + "\n" + std::to_string(g.dueDay) + "\n" +
                                                 std::to_string(g.stampDay) + "\n" + std::to_string(g.startPct) + "\n");
}

// days == 0 removes the goal. Returns false when the clock is not set.
inline bool setFinishGoal(const std::string& path, const uint32_t days, const int pct) {
  const uint32_t today = currentEpochDay();
  if (days != 0 && today == 0) return false;
  FinishGoal& g = finishGoal();
  g.path = days ? path : std::string();
  g.dueDay = days ? today + days - 1 : 0;
  g.stampDay = days ? today : 0;
  g.startPct = pct > 0 ? pct : 0;
  saveFinishGoal();
  return true;
}

// Takes today's starting point the first time the goal book is seen each day.
inline void touchFinishGoal(const std::string& path, const int pct) {
  FinishGoal& g = finishGoal();
  const uint32_t today = currentEpochDay();
  if (g.path.empty() || g.path != path || today == 0 || g.stampDay == today || pct < 0) return;
  g.stampDay = today;
  g.startPct = pct;
  saveFinishGoal();
}

// Short line for the reading card; empty when this book has no goal.
inline std::string finishGoalLabel(const std::string& path, const int pct) {
  const FinishGoal& g = finishGoal();
  const uint32_t today = currentEpochDay();
  if (g.path.empty() || g.path != path || today == 0) return {};
  if (pct >= 99) return "đã đọc xong";
  touchFinishGoal(path, pct);
  if (today > g.dueDay) return "quá hạn " + std::to_string(today - g.dueDay) + " ngày";
  const int left = x4study::dailyTarget(g.startPct, today, g.dueDay) - (pct - g.startPct);
  if (left <= 0) return "đã đạt hôm nay";
  return "nay đọc thêm " + std::to_string(left) + "%";
}

// --- Vocabulary in context: the sentence a saved word came from ------------
inline constexpr char VOCAB_SENTENCE_PATH[] = "/.crosspoint/vocab_sentences.tsv";
inline constexpr size_t VOCAB_SENTENCE_MAX_BYTES = 98304;  // about 450 words

// Calls fn(line) for each complete line until it returns false. Reads in small
// chunks, so the file is never held in RAM.
template <typename Fn>
inline void forEachVocabSentenceLine(Fn fn) {
  recoverFromBak(VOCAB_SENTENCE_PATH);
  HalFile f;
  if (!Storage.openFileForRead("X4P", VOCAB_SENTENCE_PATH, f)) return;
  char chunk[512];
  std::string line;
  size_t total = 0;
  bool more = true;
  while (more && total < VOCAB_SENTENCE_MAX_BYTES) {
    const int n = f.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
    if (n <= 0) break;
    total += static_cast<size_t>(n);
    for (int i = 0; more && i < n; ++i) {
      if (chunk[i] != '\n') {
        if (line.size() < 1024) line.push_back(chunk[i]);
        continue;
      }
      more = fn(line);
      line.clear();
    }
  }
  f.close();
}

// Rows are "word \t term as printed \t sentence", newest first.
inline void saveVocabSentence(const std::string& word, const std::string& term, const std::string& sentence) {
  if (word.empty() || term.empty() || sentence.empty()) return;
  const std::string key = x4study::lowered(word) + "\t";
  const std::string row = key + term + "\t" + sentence + "\n";
  const std::string tmp = std::string(VOCAB_SENTENCE_PATH) + ".tmp";
  const std::string bak = std::string(VOCAB_SENTENCE_PATH) + ".bak";
  if (!Storage.exists("/.crosspoint")) Storage.mkdir("/.crosspoint");
  HalFile out;
  if (!Storage.openFileForWrite("X4P", tmp.c_str(), out)) return;
  size_t total = 0;
  bool ok = true;
  const auto put = [&](const std::string& data) {
    ok = ok && out.write(reinterpret_cast<const uint8_t*>(data.data()), data.size()) == data.size();
    total += data.size();
  };
  put(row);
  forEachVocabSentenceLine([&](const std::string& line) {
    if (line.compare(0, key.size(), key) == 0) return true;
    if (total + line.size() + 1 > VOCAB_SENTENCE_MAX_BYTES) return false;
    put(line + "\n");
    return ok;
  });
  out.close();
  if (!ok) {
    Storage.remove(tmp.c_str());  // card full: keep the old file
    return;
  }
  if (Storage.exists(VOCAB_SENTENCE_PATH)) {
    if (Storage.exists(bak.c_str())) Storage.remove(bak.c_str());
    if (!Storage.rename(VOCAB_SENTENCE_PATH, bak.c_str())) return;
  }
  Storage.rename(tmp.c_str(), VOCAB_SENTENCE_PATH);
}

// Splits a row into its three fields.
inline bool parseVocabSentence(const std::string& line, std::string& word, std::string& term, std::string& sentence) {
  const size_t a = line.find('\t');
  if (a == std::string::npos) return false;
  const size_t b = line.find('\t', a + 1);
  if (b == std::string::npos) return false;
  word = line.substr(0, a);
  term = line.substr(a + 1, b - a - 1);
  sentence = line.substr(b + 1);
  return true;
}

inline void saveCachedWeather(const CachedWeather& w) {
  HalFile f;
  if (!Storage.openFileForWrite("X4P", "/.crosspoint/weather.txt", f)) return;
  auto wr = [&](const char* s) {
    if (s && s[0] != '\0') f.write(reinterpret_cast<const uint8_t*>(s), strlen(s));
    const uint8_t nl = '\n';
    f.write(&nl, 1);
  };
  wr(w.city);
  wr(w.temp);
  wr(w.desc);
  wr(w.hiLo);
  wr(w.humidity);
  wr(w.updated);
  wr(w.day1);
  wr(w.day2);
  char cb[16];
  snprintf(cb, sizeof(cb), "%d", w.code);
  wr(cb);
  snprintf(cb, sizeof(cb), "%lu", static_cast<unsigned long>(w.fetchedAt));
  wr(cb);
  f.close();
}

inline const char* wmoWeatherDescVi(int code) {
  if (code == 0) return "Trời quang";
  if (code == 1 || code == 2) return "Ít mây";
  if (code == 3) return "Nhiều mây";
  if (code == 45 || code == 48) return "Sương mù";
  if (code >= 51 && code <= 57) return "Mưa phùn";
  if (code >= 61 && code <= 67) return "Có mưa";
  if (code >= 71 && code <= 77) return "Có tuyết";
  if (code >= 80 && code <= 82) return "Mưa rào";
  if (code >= 95) return "Giông bão";
  return "Có mây";
}

// ---------------------------------------------------------------------------
// Single-File Personal Backup & Restore (/.crosspoint/x4pro_backup.txt)
// Never includes Wi-Fi passwords or credentials.
// ---------------------------------------------------------------------------
inline constexpr char BACKUP_PATH[] = "/.crosspoint/x4pro_backup.txt";

inline bool exportPersonalBackup(std::string& statusOut) {
  // Load first: saving an unloaded (empty) list would wipe the file on the card.
  loadConfigs();
  loadStats();
  loadFavorites();
  loadVocabSrs();
  saveStatsAtomic();
  saveFavorites();
  saveVocabSrs();
  const auto& s = state();

  std::string backup;
  auto wr = [&](const std::string& str) { backup += str; };
  auto wrSection = [&](const char* tag, const std::string& body) {
    wr(std::string("[") + tag + "]\n");
    wr(body);
    if (body.empty() || body.back() != '\n') wr("\n");
    wr("[END]\n");
  };

  wr("# X4PRO_PERSONAL_BACKUP_V1 (no wifi passwords)\n");
  char cfgBuf[64];
  snprintf(cfgBuf, sizeof(cfgBuf), "%u,%u,%u,%u,%u\n", static_cast<unsigned>(s.guideMode),
           static_cast<unsigned>(s.guideOffsetIdx), static_cast<unsigned>(s.verticalGuide ? 1 : 0),
           static_cast<unsigned>(s.preset), static_cast<unsigned>(s.warmSched));
  wrSection("CFG", cfgBuf);
  wrSection("STATS", readSmallFileText(STATS_PATH, 1024));
  wrSection("FAVS", readSmallFileText(FAVORITES_PATH, 65536));
  wrSection("FINISHED", readSmallFileText(FINISHED_BOOKS_PATH, 65536));
  wrSection("SRS", readSmallFileText(VOCAB_SRS_PATH, VOCAB_SRS_MAX_BYTES));
  wrSection("UNFINISHED", readSmallFileText(UNFINISHED_PATH, 16384));
  wrSection("DICT_HISTORY", readSmallFileText(DICT_HISTORY_PATH, 8192));
  if (!writeFileAtomic(BACKUP_PATH, reinterpret_cast<const uint8_t*>(backup.data()), backup.size())) {
    statusOut = "Không ghi được file sao lưu";
    return false;
  }
  statusOut = "Đã sao lưu vào thẻ nhớ";
  return true;
}

inline bool importPersonalBackup(std::string& statusOut) {
  std::string data = readSmallFileText(BACKUP_PATH, 196608);
  if (data.empty()) {
    statusOut = "Không tìm thấy x4pro_backup.txt";
    return false;
  }
  // A file edited on Windows has CRLF line ends.
  data.erase(std::remove(data.begin(), data.end(), '\r'), data.end());
  if (data.find("X4PRO_PERSONAL_BACKUP") == std::string::npos) {
    statusOut = "File sao lưu không đúng định dạng";
    return false;
  }
  auto extract = [&](const char* tag) -> std::string {
    const std::string head = std::string("[") + tag + "]\n";
    const size_t p1 = data.find(head);
    if (p1 == std::string::npos) return "";
    const size_t start = p1 + head.size();
    const size_t p2 = data.find("[END]\n", start);
    if (p2 == std::string::npos) return "";
    return data.substr(start, p2 - start);
  };

  const std::string cfg = extract("CFG");
  unsigned gm = 0, go = 2, vg = 0, pr = 0, ws = 0;
  if (!cfg.empty() && sscanf(cfg.c_str(), "%u,%u,%u,%u,%u", &gm, &go, &vg, &pr, &ws) == 5) {
    auto& s = state();
    if (gm < LINE_GUIDE_MODE_COUNT) s.guideMode = static_cast<LineGuideMode>(gm);
    if (go < LINE_GUIDE_OFFSET_COUNT) s.guideOffsetIdx = static_cast<uint8_t>(go);
    s.verticalGuide = (vg == 1);
    if (pr <= 2) s.preset = static_cast<ReadingPreset>(pr);
    if (ws <= 3) s.warmSched = static_cast<WarmScheduleMode>(ws);
    saveLineGuideCfg();
    saveWarmScheduleCfg();
  }
  const std::string st = extract("STATS");
  if (!st.empty()) {
    writeSmallFileText(STATS_PATH, st);
    state().statsLoaded = false;
    loadStats();
  }
  const std::string fav = extract("FAVS");
  if (!fav.empty()) {
    writeSmallFileText(FAVORITES_PATH, fav);
    favoritesLoadedFlag() = false;
    loadFavorites();
  }
  const std::string fin = extract("FINISHED");
  if (!fin.empty()) {
    writeSmallFileText(FINISHED_BOOKS_PATH, fin);
    finishedBooksLoaded() = false;
  }
  const std::string unf = extract("UNFINISHED");
  if (!unf.empty()) {
    writeSmallFileText(UNFINISHED_PATH, unf);
    autoFinishBlockCache().clear();
  }
  const std::string srs = extract("SRS");
  if (!srs.empty()) {
    writeSmallFileText(VOCAB_SRS_PATH, srs);
    vocabSrsLoadedFlag() = false;
    loadVocabSrs();
  }
  const std::string dh = extract("DICT_HISTORY");
  if (!dh.empty()) {
    writeSmallFileText(DICT_HISTORY_PATH, dh);
  }
  statusOut = "Đã khôi phục dữ liệu cá nhân";
  return true;
}

// ============================================================
// Dictionary lookup history (/.crosspoint/dict_history.tsv)
// Atomic write (.tmp -> rename + .bak), deduplicated, newest first
// ============================================================
inline std::vector<std::string> loadDictHistory(size_t maxItems = DICT_HISTORY_MAX_ITEMS) {
  std::vector<std::string> out;
  const std::string raw = readSmallFileText(DICT_HISTORY_PATH, 8192);
  if (raw.empty() || maxItems == 0) return out;
  size_t pos = 0;
  while (pos < raw.size() && out.size() < maxItems) {
    size_t nl = raw.find('\n', pos);
    if (nl == std::string::npos) nl = raw.size();
    std::string line = raw.substr(pos, nl - pos);
    pos = nl + 1;
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
    size_t lead = 0;
    while (lead < line.size() && (line[lead] == ' ' || line[lead] == '\t')) ++lead;
    if (lead > 0) line.erase(0, lead);
    if (!line.empty()) out.push_back(std::move(line));
  }
  return out;
}

inline void recordDictHistory(const std::string& rawWord) {
  std::string word = rawWord;
  for (char& c : word) {
    if (c == '\t' || c == '\n' || c == '\r') c = ' ';
  }
  while (!word.empty() && word.back() == ' ') word.pop_back();
  size_t lead = 0;
  while (lead < word.size() && word[lead] == ' ') ++lead;
  if (lead > 0) word.erase(0, lead);
  if (word.empty()) return;
  if (word.size() > 80) {
    size_t cut = 80;
    while (cut > 0 && (static_cast<unsigned char>(word[cut]) & 0xC0) == 0x80) --cut;
    word.resize(cut);
    while (!word.empty() && word.back() == ' ') word.pop_back();
  }

  auto lowerEq = [](const std::string& a, const std::string& b) -> bool {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
      unsigned char ca = static_cast<unsigned char>(a[i]);
      unsigned char cb = static_cast<unsigned char>(b[i]);
      if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca + 32);
      if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb + 32);
      if (ca != cb) return false;
    }
    return true;
  };

  std::vector<std::string> prev = loadDictHistory(DICT_HISTORY_MAX_ITEMS);
  std::string out;
  out.reserve(std::min<size_t>(4096, (prev.size() + 1) * 24));
  out += word;
  out += '\n';
  size_t kept = 1;
  for (const auto& item : prev) {
    if (kept >= DICT_HISTORY_MAX_ITEMS) break;
    if (lowerEq(item, word)) continue;
    out += item;
    out += '\n';
    ++kept;
  }

  if (!Storage.exists("/.crosspoint")) Storage.mkdir("/.crosspoint");
  HalFile f;
  if (!Storage.openFileForWrite("X4P", DICT_HISTORY_TMP_PATH, f)) return;
  const size_t written = f.write(reinterpret_cast<const uint8_t*>(out.data()), out.size());
  f.close();
  if (written != out.size()) return;
  if (Storage.exists(DICT_HISTORY_PATH)) {
    if (Storage.exists(DICT_HISTORY_BAK_PATH)) Storage.remove(DICT_HISTORY_BAK_PATH);
    Storage.rename(DICT_HISTORY_PATH, DICT_HISTORY_BAK_PATH);
  }
  Storage.rename(DICT_HISTORY_TMP_PATH, DICT_HISTORY_PATH);

  // Mirror newly looked-up word into dedicated /.crosspoint/dict_history.jsonl (never truncates upstream
  // /vocabulary.jsonl)
  auto jsonEscape = [](const std::string& in) -> std::string {
    std::string e;
    e.reserve(in.size() + 4);
    for (unsigned char c : in) {
      if (c == '"' || c == '\\') {
        e.push_back('\\');
        e.push_back(static_cast<char>(c));
      } else if (c < 0x20)
        e.push_back(' ');
      else
        e.push_back(static_cast<char>(c));
    }
    return e;
  };
  const std::string needle = "\"word\":\"" + jsonEscape(word) + "\"";
  std::string existing;
  {
    HalFile jf;
    if (Storage.openFileForRead("X4P", "/.crosspoint/dict_history.jsonl", jf)) {
      char chunk[256];
      size_t total = 0;
      while (total < 65536) {
        const int n = jf.read(reinterpret_cast<uint8_t*>(chunk), sizeof(chunk));
        if (n <= 0) break;
        existing.append(chunk, static_cast<size_t>(n));
        total += static_cast<size_t>(n);
      }
      jf.close();
    }
  }
  if (existing.find(needle) == std::string::npos) {
    std::string line = "{\"word\":\"" + jsonEscape(word) + "\",\"source\":\"zenix_dict_history\"}\n";
    // Drop the oldest whole lines so the file stays under 16 KB.
    while (!existing.empty() && existing.size() + line.size() > 16384) {
      const size_t nl = existing.find('\n');
      existing.erase(0, nl == std::string::npos ? existing.size() : nl + 1);
    }
    HalFile wf;
    if (Storage.openFileForWrite("X4P", "/.crosspoint/dict_history.jsonl", wf)) {
      if (!existing.empty()) wf.write(reinterpret_cast<const uint8_t*>(existing.data()), existing.size());
      wf.write(reinterpret_cast<const uint8_t*>(line.data()), line.size());
      wf.close();
    }
  }
}

inline void clearDictHistory() {
  if (Storage.exists(DICT_HISTORY_PATH)) Storage.remove(DICT_HISTORY_PATH);
  // Also drop the backup, or recoverFromBak() would bring the history back.
  if (Storage.exists(DICT_HISTORY_BAK_PATH)) Storage.remove(DICT_HISTORY_BAK_PATH);
}

// ============================================================
// CrossInk ports: Dark Mode Schedule (persisted), Battery Log
// (Auto Page Turn uses native CrossPoint autoTurnOption)
// ============================================================
inline constexpr char DARK_SCHED_PATH[] = "/.crosspoint/dark_sched.cfg";
inline bool& darkSchedLoaded() {
  static bool loaded = false;
  return loaded;
}
inline bool& darkSchedEnabled() {
  static bool en = false;
  if (!darkSchedLoaded()) {
    darkSchedLoaded() = true;
    const std::string raw = readSmallFileText(DARK_SCHED_PATH, 16);
    en = (!raw.empty() && raw[0] == '1');
  }
  return en;
}
inline void saveDarkSchedCfg() {
  if (!Storage.exists("/.crosspoint")) Storage.mkdir("/.crosspoint");
  writeSmallFileText(DARK_SCHED_PATH, darkSchedEnabled() ? "1\n" : "0\n");
}
inline int8_t& darkSchedLastActive() {
  static int8_t prev = -1;  // -1 unknown, 0 inactive, 1 active
  return prev;
}

inline void logBatteryEvent(int percent, const char* tag) {
  if (!Storage.exists("/.crosspoint")) Storage.mkdir("/.crosspoint");
  std::string existing = readSmallFileText(BATTERY_LOG_PATH, BATTERY_LOG_MAX_BYTES);
  if (existing.size() > BATTERY_LOG_MAX_BYTES - 128) {
    const size_t cut = existing.find('\n', existing.size() / 2);
    existing = (cut != std::string::npos) ? existing.substr(cut + 1) : std::string{};
  }
  char line[64];
  const time_t now = wallClockNow();
  snprintf(line, sizeof(line), "%lld\t%d%%\t%s\n", static_cast<long long>(now), percent, tag ? tag : "EVT");
  existing += line;
  writeSmallFileText(BATTERY_LOG_PATH, existing);
}

// Lightweight cached reading progress for Zenix Sleep screen bar (0..100)
inline int& cachedLastBookPct() {
  static int v = -1;
  return v;
}
inline void setLastBookProgress(int pct) {
  pct = std::clamp(pct, 0, 100);
  if (cachedLastBookPct() == pct) return;
  cachedLastBookPct() = pct;
  HalFile f;
  if (Storage.openFileForWrite("X4P", "/.crosspoint/last_book_pct.txt", f)) {
    const uint8_t b = static_cast<uint8_t>(pct);
    f.write(&b, 1);
    f.close();
  }
}
inline int getLastBookProgress() {
  if (cachedLastBookPct() >= 0) return cachedLastBookPct();
  cachedLastBookPct() = 0;
  HalFile f;
  if (Storage.openFileForRead("X4P", "/.crosspoint/last_book_pct.txt", f)) {
    const int v = f.read();
    if (v >= 0 && v <= 100) cachedLastBookPct() = v;
    f.close();
  }
  return cachedLastBookPct();
}

// ---------------------------------------------------------------------------
// Time-left estimate from the reader's own pace in each book
// Line format: path \t lastPct \t markMinutes \t sumMinutes \t sumPct
// ---------------------------------------------------------------------------
struct BookPace {
  std::string path;
  int lastPct = 0;
  unsigned long mark = 0, sumMin = 0, sumPct = 0;
};

// Folds one observation into the record. Returns minutes left, or -1 while
// there is not enough data to say anything.
inline int updateBookPace(BookPace& r, int pct, unsigned long nowMin) {
  pct = std::clamp(pct, 0, 100);
  const int dp = pct - r.lastPct;
  if (dp < 0 || dp > 30 || nowMin < r.mark) {  // jumped around, or counter reset
    r.lastPct = pct;
    r.mark = nowMin;
  } else if (dp > 0) {
    const unsigned long dm = nowMin - r.mark;
    // Progress without (enough) counted reading time is a jump, not reading
    if (dm > 0) {
      r.sumMin += dm;
      r.sumPct += static_cast<unsigned long>(dp);
    }
    r.lastPct = pct;
    r.mark = nowMin;
  }
  if (r.sumPct < 2 || r.sumMin < 5 || pct >= 100) return -1;
  return static_cast<int>((100UL - pct) * r.sumMin / r.sumPct);
}

inline int estimateMinutesLeft(const std::string& path, int pct) {
  constexpr char PACE_PATH[] = "/.crosspoint/book_pace.tsv";
  if (path.empty() || pct < 0) return -1;
  loadStats();
  const unsigned long nowMin = state().yearMinutes;

  BookPace cur;
  cur.path = path;
  cur.lastPct = pct;
  cur.mark = nowMin;
  std::string others;
  int kept = 0;
  const std::string data = readSmallFileText(PACE_PATH, 8192);
  size_t pos = 0;
  while (pos < data.size()) {
    size_t eol = data.find('\n', pos);
    if (eol == std::string::npos) eol = data.size();
    const std::string line = data.substr(pos, eol - pos);
    pos = eol + 1;
    const size_t tab = line.find('\t');
    if (tab == std::string::npos) continue;
    if (line.compare(0, tab, path) == 0 && tab == path.size()) {
      sscanf(line.c_str() + tab + 1, "%d\t%lu\t%lu\t%lu", &cur.lastPct, &cur.mark, &cur.sumMin, &cur.sumPct);
    } else if (kept < 15) {
      others += line;
      others += '\n';
      ++kept;
    }
  }
  const int left = updateBookPace(cur, pct, nowMin);
  char tail[80];
  snprintf(tail, sizeof(tail), "\t%d\t%lu\t%lu\t%lu\n", cur.lastPct, cur.mark, cur.sumMin, cur.sumPct);
  const std::string out = cur.path + tail + others;
  if (out != data) writeSmallFileText(PACE_PATH, out);
  return left;
}

// ---------------------------------------------------------------------------
// Classic Quote Library (100 curated quotes) & Sleep Quote Source Mode
// ---------------------------------------------------------------------------
inline constexpr char QUOTE_MODE_PATH[] = "/.crosspoint/quote_mode.txt";
inline constexpr char QUOTE_LAST_PATH[] = "/.crosspoint/quote_last.txt";

// 0 = Danh ngôn, 1 = Ghi chú sách, 2 = Cả hai (default)
inline int8_t& quoteSourceModeCache() {
  static int8_t sMode = -1;
  return sMode;
}

inline uint8_t loadQuoteSourceMode() {
  int8_t& sMode = quoteSourceModeCache();
  if (sMode >= 0) return static_cast<uint8_t>(sMode);
  const std::string data = readSmallFileText(QUOTE_MODE_PATH, 16);
  if (!data.empty()) {
    const int v = atoi(data.c_str());
    if (v >= 0 && v <= 2) {
      sMode = static_cast<int8_t>(v);
      return static_cast<uint8_t>(sMode);
    }
  }
  sMode = 2;
  return 2;
}

inline uint8_t cycleQuoteSourceMode() {
  const uint8_t next = static_cast<uint8_t>((loadQuoteSourceMode() + 1) % 3);
  quoteSourceModeCache() = static_cast<int8_t>(next);
  char buf[8];
  snprintf(buf, sizeof(buf), "%u\n", static_cast<unsigned>(next));
  writeSmallFileText(QUOTE_MODE_PATH, buf);
  return next;
}

inline const char* quoteSourceModeLabel(uint8_t mode) {
  switch (mode) {
    case 0:
      return "Danh ngôn";
    case 1:
      return "Ghi chú sách";
    default:
      return "Cả hai";
  }
}

struct ClassicQuoteEntry {
  const char* text;
  const char* author;
};

inline constexpr ClassicQuoteEntry kClassicQuotes[100] = {
    {"Hãy sống như thể bạn sẽ chết vào ngày mai. Hãy học như thể bạn sẽ sống mãi mãi.", "Mahatma Gandhi"},
    {"Hạnh phúc phụ thuộc vào chính chúng ta.", "Aristotle"},
    {"Cuộc đời không được suy ngẫm thì không đáng sống.", "Socrates"},
    {"Người chinh phục chính mình mạnh hơn người thắng nghìn trận chiến.", "Đức Phật"},
    {"Người ta chỉ nhìn rõ bằng trái tim. Điều cốt lõi thì mắt thường không thấy được.", "Hoàng Tử Bé — Saint-Exupéry"},
    {"Điều duy nhất ta phải sợ chính là nỗi sợ hãi.", "Franklin D. Roosevelt"},
    {"Không ai có thể khiến bạn cảm thấy thấp kém nếu không có sự đồng ý của bạn.", "Eleanor Roosevelt"},
    {"Giữa mùa đông lạnh giá, tôi nhận ra trong mình có một mùa hè bất diệt.", "Albert Camus"},
    {"Người có một lý do để sống có thể chịu đựng hầu như mọi cách để sống.", "Đi Tìm Lẽ Sống — Viktor Frankl"},
    {"Chúng ta là những gì chúng ta lặp đi lặp lại. Sự xuất sắc không phải hành động mà là thói quen.", "Aristotle"},
    {"Tâm trí bạn trở thành điều bạn thường xuyên nghĩ đến.", "Suy Tưởng — Marcus Aurelius"},
    {"Hạnh phúc của đời người phụ thuộc vào chất lượng những suy nghĩ của bạn.", "Suy Tưởng — Marcus Aurelius"},
    {"Đừng mất thời gian tranh cãi xem người tốt phải như thế nào. Hãy trở thành người tốt.",
     "Suy Tưởng — Marcus Aurelius"},
    {"Chướng ngại trên đường chính là con đường.", "Suy Tưởng — Marcus Aurelius"},
    {"Chúng ta thường đau khổ trong tưởng tượng nhiều hơn trong thực tế.", "Seneca"},
    {"Không phải chúng ta có ít thời gian, mà là chúng ta lãng phí quá nhiều.", "Seneca"},
    {"May mắn là nơi sự chuẩn bị gặp gỡ cơ hội.", "Seneca"},
    {"Không phải sự việc làm ta khổ sở, mà là cách ta nhìn nhận về sự việc ấy.", "Epictetus"},
    {"Trước hết hãy tự nói với mình bạn muốn trở thành ai, rồi hãy làm những gì cần làm.", "Epictetus"},
    {"Hành trình vạn dặm bắt đầu từ một bước chân.", "Đạo Đức Kinh — Lão Tử"},
    {"Biết người là trí, biết mình là sáng.", "Đạo Đức Kinh — Lão Tử"},
    {"Học mà không suy nghĩ thì uổng công, suy nghĩ mà không học thì nguy hiểm.", "Khổng Tử"},
    {"Không quan trọng bạn đi chậm thế nào, miễn là đừng dừng lại.", "Khổng Tử"},
    {"Đừng tìm lỗi lầm, hãy tìm giải pháp.", "Henry Ford"},
    {"Trí tưởng tượng quan trọng hơn kiến thức.", "Albert Einstein"},
    {"Cuộc sống giống như đi xe đạp. Để giữ thăng bằng, bạn phải tiếp tục di chuyển.", "Albert Einstein"},
    {"Người chưa từng mắc sai lầm là người chưa từng thử điều gì mới.", "Albert Einstein"},
    {"Thế giới là một cuốn sách, ai không đi du lịch chỉ đọc mỗi một trang.", "Thánh Augustine"},
    {"Một căn phòng không có sách như một cơ thể không có linh hồn.", "Cicero"},
    {"Đọc sách hay là trò chuyện với những bộ óc vĩ đại nhất của các thế kỷ trước.", "René Descartes"},
    {"Tôi đọc sách để biết mình không hề đơn độc.", "C.S. Lewis"},
    {"Mọi thứ đều có thể bị tước đoạt khỏi con người, trừ tự do cuối cùng: lựa chọn thái độ của mình.",
     "Đi Tìm Lẽ Sống — Viktor Frankl"},
    {"Bạn không thể vượt qua đại dương nếu không dám rời mắt khỏi bờ biển.", "André Gide"},
    {"Mỗi khi bạn làm một việc, hãy tự hỏi: mình có muốn làm việc này suốt phần đời còn lại không.",
     "Tự Sự — Leo Tolstoy"},
    {"Ai cũng muốn thay đổi thế giới, nhưng không ai nghĩ đến việc thay đổi chính mình.", "Leo Tolstoy"},
    {"Sống một đời tử tế là bài học lớn nhất của con người.", "Leo Tolstoy"},
    {"Cái đẹp sẽ cứu rỗi thế giới.", "Chàng Ngốc — Fyodor Dostoevsky"},
    {"Linh hồn được chữa lành khi ở bên trẻ thơ.", "Fyodor Dostoevsky"},
    {"Hãy yêu sự sống hơn ý nghĩa của sự sống.", "Anh Em Nhà Karamazov — Dostoevsky"},
    {"Con người có thể bị hủy diệt nhưng không thể bị đánh bại.", "Ông Già Và Biển Cả — Ernest Hemingway"},
    {"Mọi cuốn sách hay đều giống nhau ở điểm nó chân thật hơn cả chuyện có thật.", "Ernest Hemingway"},
    {"Thế giới làm gãy vụn mọi người, và sau đó nhiều người trở nên mạnh mẽ hơn ở chính chỗ bị gãy.",
     "Giã Từ Vũ Khí — Hemingway"},
    {"Cách tốt nhất để đoán trước tương lai là tự tạo ra nó.", "Peter Drucker"},
    {"Nếu bạn không thiết kế kế hoạch cuộc đời mình, rất có thể bạn sẽ rơi vào kế hoạch của người khác.", "Jim Rohn"},
    {"Hãy là sự thay đổi mà bạn muốn thấy trên thế giới.", "Mahatma Gandhi"},
    {"Kẻ yếu không bao giờ biết tha thứ. Tha thứ là phẩm chất của kẻ mạnh.", "Mahatma Gandhi"},
    {"Thời gian của bạn có hạn, đừng lãng phí nó để sống cuộc đời của người khác.", "Steve Jobs"},
    {"Hãy cứ khát khao, hãy cứ dại khờ.", "Steve Jobs"},
    {"Sự giản dị là đỉnh cao của sự tinh tế.", "Leonardo da Vinci"},
    {"Khi bạn thực sự khao khát điều gì, cả vũ trụ sẽ hợp lực giúp bạn đạt được điều đó.",
     "Nhà Giả Kim — Paulo Coelho"},
    {"Chỉ có một điều khiến giấc mơ trở nên bất khả thi: nỗi sợ thất bại.", "Nhà Giả Kim — Paulo Coelho"},
    {"Cuộc đời có thể là một cuộc phiêu lưu táo bạo, hoặc chẳng là gì cả.", "Helen Keller"},
    {"Điều tốt đẹp nhất trên đời không thể nhìn thấy hay chạm vào, chỉ có thể cảm nhận bằng trái tim.", "Helen Keller"},
    {"Mọi người sẽ quên bạn nói gì và làm gì, nhưng sẽ không bao giờ quên cảm giác bạn mang lại cho họ.",
     "Maya Angelou"},
    {"Không có nỗi đau nào lớn hơn việc mang theo một câu chuyện chưa được kể trong lòng.", "Maya Angelou"},
    {"Hãy hướng mặt về phía ánh nắng, bạn sẽ không thấy bóng tối.", "Walt Whitman"},
    {"Thành công không phải đích đến cuối cùng, thất bại cũng chẳng chết người; lòng can đảm bước tiếp mới là điều "
     "đáng kể.",
     "Winston Churchill"},
    {"Nếu bạn đang đi qua địa ngục, hãy cứ đi tiếp.", "Winston Churchill"},
    {"Biết mình không biết gì là khởi đầu của trí tuệ.", "Socrates"},
    {"Kiên nhẫn là đắng cay, nhưng trái ngọt của nó rất dịu.", "Aristotle"},
    {"Hãy trở thành chính mình, vì mọi người khác đều đã có chủ rồi.", "Oscar Wilde"},
    {"Kinh nghiệm chỉ là tên người ta đặt cho những sai lầm của mình.", "Oscar Wilde"},
    {"Hãy đi con đường ít người qua, điều đó tạo nên mọi sự khác biệt.", "Robert Frost"},
    {"Điều tồi tệ nhất mà tôi có thể nói về cuộc sống là nó vẫn tiếp diễn.", "Robert Frost"},
    {"Một ngày nào đó bạn sẽ đủ lớn để bắt đầu đọc lại truyện cổ tích.", "C.S. Lewis"},
    {"Không bao giờ là quá muộn để trở thành người mà bạn đáng lẽ có thể trở thành.", "George Eliot"},
    {"Hy vọng là điều có cánh đậu trong tâm hồn, hát giai điệu không lời và chẳng bao giờ ngừng nghỉ.",
     "Emily Dickinson"},
    {"Cho đến khi bạn biến vô thức thành ý thức, nó sẽ điều khiển cuộc đời bạn và bạn gọi đó là định mệnh.",
     "Carl Jung"},
    {"Nhìn ra ngoài là mơ ngủ, nhìn vào trong là tỉnh thức.", "Carl Jung"},
    {"Không phải kẻ mạnh nhất hay thông minh nhất sẽ tồn tại, mà là kẻ thích nghi tốt nhất với thay đổi.",
     "Charles Darwin"},
    {"Tự do không đáng có nếu nó không bao gồm tự do được mắc sai lầm.", "Mahatma Gandhi"},
    {"Đôi khi câu trả lời hay nhất là im lặng và mỉm cười.", "Khuyết danh"},
    {"Hãy chậm lại. Không chỉ cảnh sắc vụt qua, mà cả ý nghĩa chuyến đi cũng bị bỏ lỡ.", "Eddie Cantor"},
    {"Hạnh phúc là khi điều bạn nghĩ, điều bạn nói và điều bạn làm hòa làm một.", "Mahatma Gandhi"},
    {"Bạn không vươn tới tầm cao của mục tiêu, bạn rơi xuống tầm thấp của hệ thống thói quen.",
     "Thói Quen Nguyên Tử — James Clear"},
    {"Mỗi hành động bạn làm là một lá phiếu cho con người mà bạn muốn trở thành.", "Thói Quen Nguyên Tử — James Clear"},
    {"Những thay đổi nhỏ 1% mỗi ngày sẽ tạo nên khác biệt phi thường theo thời gian.",
     "Thói Quen Nguyên Tử — James Clear"},
    {"Những khoảnh khắc đẹp nhất đời người thường đến khi cơ thể hay tâm trí được đẩy đến giới hạn tự nguyện để làm "
     "điều khó khăn và đáng giá.",
     "Flow — Mihaly Csikszentmihalyi"},
    {"Chất lượng trải nghiệm cuộc sống phụ thuộc vào nơi bạn đặt sự chú ý của mình.", "Flow — Mihaly Csikszentmihalyi"},
    {"Cái cách bạn sống từng ngày chính là cách bạn sống cả cuộc đời.", "Annie Dillard"},
    {"Mỗi buổi sáng chúng ta được sinh ra thêm một lần nữa. Điều ta làm hôm nay mới quan trọng nhất.", "Đức Phật"},
    {"Hạnh phúc không phải là không có vấn đề, mà là khả năng đối diện với chúng.", "Steve Maraboli"},
    {"Người biết đủ là người giàu có nhất.", "Đạo Đức Kinh — Lão Tử"},
    {"Sự tĩnh lặng mang lại sức mạnh cho những người biết lắng nghe.", "Khuyết danh"},
    {"Và khi mặt trời lặn, tôi hiểu rằng mỗi ngày đều đáng để sống trọn vẹn.", "Haruki Murakami"},
    {"Nếu bạn chỉ đọc những cuốn sách ai cũng đọc, bạn chỉ có thể nghĩ những điều ai cũng nghĩ.",
     "Rừng Na Uy — Haruki Murakami"},
    {"Nỗi đau là điều không thể tránh khỏi, nhưng đau khổ là một lựa chọn.",
     "Tôi Nói Gì Khi Nói Về Chạy Bộ — Murakami"},
    {"Kẻ lữ hành thông thái biết mang hành lý thật nhẹ.", "Câu Chuyện Dòng Sông — Hermann Hesse"},
    {"Một người biết chờ đợi, biết suy tư và biết nhịn đói sẽ tìm thấy bình yên.",
     "Câu Chuyện Dòng Sông — Hermann Hesse"},
    {"Sự giàu có thực sự là không bị lệ thuộc vào vật chất.", "Henry David Thoreau"},
    {"Tôi vào rừng vì muốn sống có chủ đích, chỉ đối diện với những điều cốt lõi của cuộc sống.",
     "Walden — Henry David Thoreau"},
    {"Bạn không thể tắm hai lần trên cùng một dòng sông.", "Heraclitus"},
    {"Sự thật sẽ giải phóng bạn, nhưng trước hết nó sẽ khiến bạn khó chịu.", "Gloria Steinem"},
    {"Đời người ngắn ngủi, hãy trân trọng những người khiến bạn mỉm cười chân thành.", "Khuyết danh"},
    {"Thiện căn ở tại lòng ta, chữ tâm kia mới bằng ba chữ tài.", "Truyện Kiều — Nguyễn Du"},
    {"Khi ta thay đổi cách nhìn thế giới, thế giới ta nhìn cũng sẽ thay đổi.", "Wayne Dyer"},
    {"Yêu thương không phải nhìn nhau, mà là cùng nhau nhìn về một hướng.", "Cõi Người Ta — Saint-Exupéry"},
    {"Mọi thứ bạn từng mơ ước đều nằm ở phía bên kia của nỗi sợ.", "George Addair"},
    {"Lòng biết ơn biến những gì ta đang có thành đủ đầy.", "Melody Beattie"},
    {"Sống chậm lại, nghĩ sâu hơn, yêu thương nhiều hơn.", "Khuyết danh"}};

inline bool loadRandomClassicQuote(std::string& quoteOut, std::string& bookOut) {
  constexpr uint32_t kCount = 100;
  int lastIdx = -1;
  const std::string lastStr = readSmallFileText(QUOTE_LAST_PATH, 16);
  if (!lastStr.empty()) lastIdx = atoi(lastStr.c_str());

  const uint32_t seed = static_cast<uint32_t>(millis()) ^ static_cast<uint32_t>(wallClockNow()) ^
                        (static_cast<uint32_t>(lastIdx + 7) * 2654435761u);
  uint32_t idx = seed % kCount;
  if (static_cast<int>(idx) == lastIdx) idx = (idx + 1 + ((seed >> 8) % 13)) % kCount;

  char buf[16];
  snprintf(buf, sizeof(buf), "%lu\n", static_cast<unsigned long>(idx));
  writeSmallFileText(QUOTE_LAST_PATH, buf);

  quoteOut = kClassicQuotes[idx].text;
  bookOut = kClassicQuotes[idx].author;
  return true;
}

inline bool loadSleepQuote(std::string& quoteOut, std::string& bookOut) {
  const uint8_t mode = loadQuoteSourceMode();
  if (mode == 0) return loadRandomClassicQuote(quoteOut, bookOut);
  if (mode == 1) {
    if (loadRandomHighlightQuote(quoteOut, bookOut)) return true;
    return loadRandomClassicQuote(quoteOut, bookOut);
  }
  // Mode 2: alternate / pick randomly between Classic and Personal Notes
  const uint32_t coin = (static_cast<uint32_t>(millis()) ^ static_cast<uint32_t>(wallClockNow())) & 1u;
  if (coin == 0 && loadRandomHighlightQuote(quoteOut, bookOut)) return true;
  if (loadRandomClassicQuote(quoteOut, bookOut)) return true;
  return loadRandomHighlightQuote(quoteOut, bookOut);
}

}  // namespace X4ProRuntime

#pragma once

#include <Arduino.h>
#include <HalClock.h>
#include <HalStorage.h>

#include <algorithm>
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

namespace X4ProRuntime {

// ---------------------------------------------------------------------------
// Line Guide v3 (CrossInk / CrossPink style + Vertical Guide + Presets)
// ---------------------------------------------------------------------------
enum class LineGuideMode : uint8_t { Off = 0, FineDots = 1, SparseDots = 2, Dashed = 3, Solid = 4, Thick = 5, Double = 6 };
enum class ReadingPreset : uint8_t { Normal = 0, Focus = 1, Night = 2 };
enum class WarmScheduleMode : uint8_t { Off = 0, Evening19 = 1, Evening20 = 2, Evening21 = 3 };

inline constexpr uint8_t LINE_GUIDE_MODE_COUNT = 7;
inline constexpr int8_t LINE_GUIDE_OFFSETS_PX[] = {0, 2, 3, 4, 6};  // index 2 (+3 px) protects Vietnamese low diacritics
inline constexpr uint8_t LINE_GUIDE_DEFAULT_OFFSET_IDX = 2;
inline constexpr uint8_t LINE_GUIDE_OFFSET_COUNT = 5;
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
inline constexpr char FINISHED_BOOKS_PATH[] = "/.crosspoint/finished_books.txt";
inline constexpr uint32_t IDLE_CUTOFF_MS = 180000UL;  // 3 minutes idle guard

struct RuntimeState {
  bool cfgLoaded = false;
  LineGuideMode guideMode = LineGuideMode::Off;
  uint8_t guideOffsetIdx = LINE_GUIDE_DEFAULT_OFFSET_IDX;
  bool verticalGuide = false;
  ReadingPreset preset = ReadingPreset::Normal;
  bool touchLocked = false;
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
  uint32_t activeSecAccum = 0;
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
  struct tm localTm {};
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
  struct tm t {};
  localtime_r(&nowSec, &t);
  const int y = t.tm_year + 1900 - (t.tm_mon < 2 ? 1 : 0);
  const int m = t.tm_mon + 1;
  const int era = y / 400;
  const int yoe = y - era * 400;
  const int doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + t.tm_mday - 1;
  const int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return static_cast<uint32_t>(era * 146097 + doe - 719468);
}

inline void loadConfigs() {
  auto& s = state();
  if (s.cfgLoaded) return;
  s.cfgLoaded = true;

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
  switch (idx) {
    case 0:
      return "+0 px";
    case 1:
      return "+2 px";
    case 2:
      return "+3 px";
    case 3:
      return "+4 px";
    case 4:
      return "+6 px";
    default:
      return "+3 px";
  }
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
  struct tm localTm {};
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
  struct tm localTm {};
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
  if (written != size) return false;  // keep the old file
  if (Storage.exists(path)) {
    if (Storage.exists(bak.c_str())) Storage.remove(bak.c_str());
    if (!Storage.rename(path, bak.c_str())) return false;
  }
  return Storage.rename(tmp.c_str(), path);
}

inline void saveStatsAtomic() {
  auto& s = state();
  char buf[448];
  const int n = snprintf(buf, sizeof(buf),
                         "{\"d\":%lu,\"m\":%lu,\"p\":%lu,\"g\":%lu,\"st\":%lu,\"bs\":%lu,"
                         "\"w\":[%lu,%lu,%lu,%lu,%lu,%lu,%lu],"
                         "\"mm\":%lu,\"ym\":%lu,\"ymk\":%lu,\"yk\":%u,\"mb\":%u,\"yb\":%u,\"vw\":[%lu,%lu,%lu,%lu,%lu,%lu,%lu]}\n",
                         static_cast<unsigned long>(s.lastEpochDay), static_cast<unsigned long>(s.todayMinutes),
                         static_cast<unsigned long>(s.todayPages), static_cast<unsigned long>(s.dailyGoalMinutes),
                         static_cast<unsigned long>(s.streakDays), static_cast<unsigned long>(s.bestStreak),
                         static_cast<unsigned long>(s.weekMinutes[0]), static_cast<unsigned long>(s.weekMinutes[1]),
                         static_cast<unsigned long>(s.weekMinutes[2]), static_cast<unsigned long>(s.weekMinutes[3]),
                         static_cast<unsigned long>(s.weekMinutes[4]), static_cast<unsigned long>(s.weekMinutes[5]),
                         static_cast<unsigned long>(s.weekMinutes[6]),
                         static_cast<unsigned long>(s.monthMinutes), static_cast<unsigned long>(s.yearMinutes),
                         static_cast<unsigned long>(s.lastYearMonth), static_cast<unsigned>(s.lastYear), static_cast<unsigned>(s.monthBooks), static_cast<unsigned>(s.yearBooks),
                         static_cast<unsigned long>(s.weekVocabReviews[0]), static_cast<unsigned long>(s.weekVocabReviews[1]),
                         static_cast<unsigned long>(s.weekVocabReviews[2]), static_cast<unsigned long>(s.weekVocabReviews[3]),
                         static_cast<unsigned long>(s.weekVocabReviews[4]), static_cast<unsigned long>(s.weekVocabReviews[5]),
                         static_cast<unsigned long>(s.weekVocabReviews[6]));
  if (n <= 0) return;

  HalFile f;
  if (!Storage.openFileForWrite("X4P", STATS_TMP_PATH, f)) return;
  f.write(reinterpret_cast<const uint8_t*>(buf), static_cast<size_t>(n));
  f.close();

  if (Storage.exists(STATS_PATH)) {
    Storage.remove(STATS_BAK_PATH);
    Storage.rename(STATS_PATH, STATS_BAK_PATH);
  }
  Storage.rename(STATS_TMP_PATH, STATS_PATH);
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
    if (sscanf(pvw, "\"vw\":[%lu,%lu,%lu,%lu,%lu,%lu,%lu]",
               &vw[0], &vw[1], &vw[2], &vw[3], &vw[4], &vw[5], &vw[6]) == 7) {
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

inline void recordPageActivity(uint32_t nowMs) {
  loadStats();
  auto& s = state();
  rollDayIfNeeded(currentEpochDay());
  ++s.todayPages;

  if (s.lastActivityMs != 0 && nowMs > s.lastActivityMs) {
    const uint32_t deltaMs = nowMs - s.lastActivityMs;
    // Idle guard: ignore gaps longer than 3 minutes (never count away/idle time)
    if (deltaMs <= IDLE_CUTOFF_MS) {
      s.activeSecAccum += deltaMs / 1000UL;
      while (s.activeSecAccum >= 60UL) {
        s.activeSecAccum -= 60UL;
        ++s.todayMinutes;
        ++s.weekMinutes[6];
        ++s.monthMinutes;
        ++s.yearMinutes;
      }
    }
  }
  s.lastActivityMs = nowMs;
  if ((s.todayPages % 5UL) == 0UL) {
    saveStatsAtomic();
  }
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

  // Carry the overshoot across phases (O(1) even after very long sleep).
  const int32_t focusSec = static_cast<int32_t>(s.pomoMinutes) * 60;
  const int32_t breakSec = 5 * 60;
  const int32_t cycleSec = focusSec + breakSec;
  int32_t rem = s.pomoRemainSec - static_cast<int32_t>(elapsedSec);
  if (rem <= 0 && cycleSec > 0) {
    const int32_t over = (-rem) % cycleSec;
    const int32_t curPhase = s.pomoInBreak ? breakSec : focusSec;
    const int32_t fullCycles = (-rem) / cycleSec;
    // Flip at most twice across the remainder.
    rem = -over;
    if (fullCycles > 0) pomodoroNotice() = s.pomoInBreak ? 2 : 1;
    (void)curPhase;
  }
  s.pomoRemainSec = rem;
  while (s.pomoRemainSec <= 0) {
    pomodoroNotice() = s.pomoInBreak ? 2 : 1;
    s.pomoInBreak = !s.pomoInBreak;
    s.pomoRemainSec += s.pomoInBreak ? breakSec : focusSec;
  }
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
    if (c == '\n') { lines.push_back(cur); cur.clear(); }
    else cur.push_back(c);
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
      if (sep == std::string::npos) pos = data.size();
      else pos = sep + 10;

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
  SrsState st;
  st.reps = found->reps;
  st.intervalDays = found->intervalDays;
  st.ease = static_cast<float>(found->easeX100) / 100.0f;
  st = sm2Update(st, quality);
  found->reps = st.reps;
  found->intervalDays = st.intervalDays;
  found->easeX100 = static_cast<int>(st.ease * 100.0f + 0.5f);
  const uint32_t today = currentEpochDay();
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
  auto wr = [&](const std::string& str) {
    backup += str;
  };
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

  // Mirror newly looked-up word into dedicated /.crosspoint/dict_history.jsonl (never truncates upstream /vocabulary.jsonl)
  auto jsonEscape = [](const std::string& in) -> std::string {
    std::string e;
    e.reserve(in.size() + 4);
    for (unsigned char c : in) {
      if (c == '"' || c == '\\') { e.push_back('\\'); e.push_back(static_cast<char>(c)); }
      else if (c < 0x20) e.push_back(' ');
      else e.push_back(static_cast<char>(c));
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

}  // namespace X4ProRuntime

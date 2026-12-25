#pragma once

#include <HalStorage.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "util/DictionaryRegistry.h"

namespace X4ProRuntime {

// ---------------------------------------------------------------------------
// Line Guide v3 (CrossInk / CrossPink style + Vertical Guide + Presets)
// ---------------------------------------------------------------------------
enum class LineGuideMode : uint8_t { Off = 0, FineDots = 1, SparseDots = 2, Dashed = 3, Solid = 4 };
enum class ReadingPreset : uint8_t { Normal = 0, Focus = 1, Night = 2 };
enum class WarmScheduleMode : uint8_t { Off = 0, Evening19 = 1, Evening20 = 2, Evening21 = 3 };

inline constexpr uint8_t LINE_GUIDE_MODE_COUNT = 5;
inline constexpr int8_t LINE_GUIDE_OFFSETS_PX[] = {0, 2, 3, 4, 6};  // index 2 (+3 px) protects Vietnamese low diacritics
inline constexpr uint8_t LINE_GUIDE_DEFAULT_OFFSET_IDX = 2;
inline constexpr uint8_t LINE_GUIDE_OFFSET_COUNT = 5;
inline constexpr char LINE_GUIDE_CFG_PATH[] = "/.crosspoint/line_guide.cfg";
inline constexpr char WARM_SCHED_CFG_PATH[] = "/.crosspoint/frontlight_sched.cfg";
inline constexpr char STATS_PATH[] = "/.crosspoint/reading_stats.json";
inline constexpr char STATS_TMP_PATH[] = "/.crosspoint/reading_stats.json.tmp";
inline constexpr char STATS_BAK_PATH[] = "/.crosspoint/reading_stats.json.bak";
inline constexpr char VOCAB_TSV_PATH[] = "/Vocab/reading.tsv";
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

inline uint32_t currentEpochDay() {
  const time_t nowSec = time(nullptr);
  if (!isRtcValid(nowSec)) return 0;
  return static_cast<uint32_t>(nowSec / 86400);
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
      return "Fine Dots";
    case LineGuideMode::SparseDots:
      return "Sparse Dots";
    case LineGuideMode::Dashed:
      return "Dashed";
    case LineGuideMode::Solid:
      return "Solid";
    case LineGuideMode::Off:
    default:
      return "Off";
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
      return "Focus";
    case ReadingPreset::Night:
      return "Night";
    case ReadingPreset::Normal:
    default:
      return "Normal";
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
      return "Off";
  }
}

inline bool isWarmScheduleActiveNow() {
  loadConfigs();
  const auto w = state().warmSched;
  if (w == WarmScheduleMode::Off) return false;
  const time_t nowSec = time(nullptr);
  if (!isRtcValid(nowSec)) return false;
  struct tm localTm {};
  localtime_r(&nowSec, &localTm);
  const int startHour = (w == WarmScheduleMode::Evening19) ? 19 : (w == WarmScheduleMode::Evening20 ? 20 : 21);
  return (localTm.tm_hour >= startHour || localTm.tm_hour < 6);
}

// ---------------------------------------------------------------------------
// Reading Stats + 180s Idle Guard + Atomic Write (.tmp -> rename + .bak)
// ---------------------------------------------------------------------------
inline void rollDayIfNeeded(uint32_t today) {
  auto& s = state();
  if (today == 0 || s.lastEpochDay == today) return;
  if (s.lastEpochDay > 0 && today > s.lastEpochDay) {
    const uint32_t gap = today - s.lastEpochDay;
    if (gap == 1 && s.todayMinutes >= s.dailyGoalMinutes) {
      ++s.streakDays;
    } else if (gap > 1 || s.todayMinutes < s.dailyGoalMinutes) {
      s.streakDays = 0;
    }
    if (s.streakDays > s.bestStreak) s.bestStreak = s.streakDays;
    for (uint32_t step = 0; step < std::min<uint32_t>(gap, 7); ++step) {
      for (int i = 0; i < 6; ++i) s.weekMinutes[i] = s.weekMinutes[i + 1];
      s.weekMinutes[6] = 0;
    }
  }
  s.lastEpochDay = today;
  s.todayMinutes = 0;
  s.todayPages = 0;
}

inline void saveStatsAtomic() {
  auto& s = state();
  char buf[256];
  const int n = snprintf(buf, sizeof(buf),
                         "{\"d\":%lu,\"m\":%lu,\"p\":%lu,\"g\":%lu,\"st\":%lu,\"bs\":%lu,"
                         "\"w\":[%lu,%lu,%lu,%lu,%lu,%lu,%lu]}\n",
                         static_cast<unsigned long>(s.lastEpochDay), static_cast<unsigned long>(s.todayMinutes),
                         static_cast<unsigned long>(s.todayPages), static_cast<unsigned long>(s.dailyGoalMinutes),
                         static_cast<unsigned long>(s.streakDays), static_cast<unsigned long>(s.bestStreak),
                         static_cast<unsigned long>(s.weekMinutes[0]), static_cast<unsigned long>(s.weekMinutes[1]),
                         static_cast<unsigned long>(s.weekMinutes[2]), static_cast<unsigned long>(s.weekMinutes[3]),
                         static_cast<unsigned long>(s.weekMinutes[4]), static_cast<unsigned long>(s.weekMinutes[5]),
                         static_cast<unsigned long>(s.weekMinutes[6]));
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

  HalFile f;
  if (!Storage.openFileForRead("X4P", STATS_PATH, f) && !Storage.openFileForRead("X4P", STATS_BAK_PATH, f)) {
    s.lastEpochDay = currentEpochDay();
    return;
  }
  char buf[256];
  const int got = f.read(reinterpret_cast<uint8_t*>(buf), sizeof(buf) - 1);
  f.close();
  if (got <= 0) return;
  buf[got] = '\0';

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
  rollDayIfNeeded(currentEpochDay());
}

inline void recordPageActivity(uint32_t nowMs) {
  loadStats();
  auto& s = state();
  rollDayIfNeeded(currentEpochDay());
  ++s.todayPages;

  if (s.lastActivityMs != 0 && nowMs > s.lastActivityMs) {
    const uint32_t deltaMs = nowMs - s.lastActivityMs;
    // Idle guard: ignore gaps longer than 3 minutes unless Pomodoro is actively running
    if (deltaMs <= IDLE_CUTOFF_MS || (s.pomoRunning && !s.pomoInBreak)) {
      s.activeSecAccum += deltaMs / 1000UL;
      while (s.activeSecAccum >= 60UL) {
        s.activeSecAccum -= 60UL;
        ++s.todayMinutes;
        ++s.weekMinutes[6];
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
inline void cyclePomodoro(uint32_t nowMs) {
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
}

inline void tickPomodoro(uint32_t nowMs) {
  auto& s = state();
  if (!s.pomoRunning) return;
  if (s.pomoLastTickMs == 0 || nowMs <= s.pomoLastTickMs) {
    s.pomoLastTickMs = nowMs;
    return;
  }
  const uint32_t elapsedSec = (nowMs - s.pomoLastTickMs) / 1000UL;
  if (elapsedSec == 0) return;
  s.pomoLastTickMs += elapsedSec * 1000UL;

  s.pomoRemainSec -= static_cast<int32_t>(elapsedSec);
  if (!s.pomoInBreak) {
    loadStats();
    s.activeSecAccum += elapsedSec;
    while (s.activeSecAccum >= 60UL) {
      s.activeSecAccum -= 60UL;
      ++s.todayMinutes;
      ++s.weekMinutes[6];
    }
  }
  if (s.pomoRemainSec <= 0) {
    if (!s.pomoInBreak) {
      s.pomoInBreak = true;
      s.pomoRemainSec = 5 * 60;  // 5-minute break
      saveStatsAtomic();
    } else {
      s.pomoInBreak = false;
      s.pomoRemainSec = static_cast<int32_t>(s.pomoMinutes) * 60;
    }
  }
}

inline std::string pomodoroValueLabel() {
  const auto& s = state();
  if (s.pomoMinutes == 0) return "Off";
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
  if (dicts.empty()) return "None";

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
  if (SETTINGS.dictionaryName[0] == '\0') return "None";
  std::string s(SETTINGS.dictionaryName);
  const size_t slash = s.rfind('/');
  if (slash != std::string::npos && slash + 1 < s.size()) s = s.substr(slash + 1);
  if (s.size() > 12) s = s.substr(0, 12);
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
    st.intervalDays = 1;
  } else {
    if (st.reps == 0)
      st.intervalDays = 1;
    else if (st.reps == 1)
      st.intervalDays = 6;
    else
      st.intervalDays = static_cast<int>(st.intervalDays * st.ease + 0.5f);
    ++st.reps;
  }
  const float q = static_cast<float>(quality);
  st.ease = std::max(1.3f, st.ease + (0.1f - (5.0f - q) * (0.08f + (5.0f - q) * 0.02f)));
  return st;
}

}  // namespace X4ProRuntime

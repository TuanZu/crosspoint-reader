#include "DictionaryRegistry.h"

#include <HalStorage.h>
#include <Logging.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "StringUtils.h"

namespace DictionaryRegistry {
namespace {

constexpr const char* DICT_ROOTS[] = {"/dictionaries", "/.dictionaries"};

bool hasDictData(const std::string& basePath) {
  return Storage.exists((basePath + ".dict").c_str()) || Storage.exists((basePath + ".dict.dz").c_str());
}

void collectValidStems(const char* folderPath, std::vector<std::string>& stemsOut) {
  stemsOut.clear();
  auto dir = Storage.open(folderPath);
  if (!dir || !dir.isDirectory()) return;

  dir.rewindDirectory();
  char name[MAX_NAME_BYTES];
  for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
    entry.getName(name, sizeof(name));
    if (entry.isDirectory() || strncmp(name, "._", 2) == 0 || name[0] == '.') continue;

    const size_t len = strlen(name);
    if (len <= 4 || strcmp(name + len - 4, ".idx") != 0) continue;

    name[len - 4] = '\0';
    const std::string stem(name);
    const std::string base = std::string(folderPath) + "/" + stem;
    if (hasDictData(base)) {
      stemsOut.push_back(stem);
    }
  }
  std::sort(stemsOut.begin(), stemsOut.end(), [](const std::string& a, const std::string& b) {
    return StringUtils::asciiCaseCmp(a.c_str(), b.c_str()) < 0;
  });
}

bool containsEntryName(const std::vector<DictionaryEntry>& list, const std::string& name) {
  for (const auto& e : list) {
    if (StringUtils::asciiCaseCmp(e.name.c_str(), name.c_str()) == 0) return true;
  }
  return false;
}

void pushEntry(std::vector<DictionaryEntry>& out, const std::string& displayName, const std::string& stem) {
  if (displayName.empty() || displayName.size() >= MAX_NAME_BYTES) return;
  if (containsEntryName(out, displayName)) return;
  DictionaryEntry e;
  e.name = displayName;
  e.stem = stem;
  out.push_back(std::move(e));
  LOG_DBG("DREG", "Found dictionary: %s (stem=%s)", displayName.c_str(), stem.c_str());
}

void scanFolder(const char* folderPath, const std::string& relName, std::vector<DictionaryEntry>& out, int depth) {
  std::vector<std::string> stems;
  collectValidStems(folderPath, stems);
  if (stems.size() == 1) {
    pushEntry(out, relName, stems[0]);
  } else if (stems.size() > 1) {
    for (const auto& stem : stems) {
      pushEntry(out, relName + "/" + stem, stem);
    }
  }

  if (depth >= 1) return;
  auto dir = Storage.open(folderPath);
  if (!dir || !dir.isDirectory()) return;

  dir.rewindDirectory();
  char name[MAX_NAME_BYTES];
  for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
    entry.getName(name, sizeof(name));
    if (!entry.isDirectory() || name[0] == '.') continue;
    const std::string subPath = std::string(folderPath) + "/" + name;
    const std::string subRel = relName + "/" + name;
    if (subRel.size() >= MAX_NAME_BYTES) continue;
    scanFolder(subPath.c_str(), subRel, out, depth + 1);
  }
}

bool isSafeRelativeId(const char* id) {
  if (!id || id[0] == '\0') return false;
  if (strlen(id) >= MAX_NAME_BYTES) return false;
  if (id[0] == '/' || id[0] == '.' || strchr(id, '\\') != nullptr) return false;
  if (strstr(id, "..") != nullptr || strstr(id, "//") != nullptr) return false;
  const char* p = id;
  while ((p = strchr(p, '/')) != nullptr) {
    if (p[1] == '\0' || p[1] == '.') return false;
    ++p;
  }
  return true;
}

}  // namespace

void discover(std::vector<DictionaryEntry>& out) {
  out.clear();
  out.reserve(16);

  for (const char* dictRoot : DICT_ROOTS) {
    auto rootDir = Storage.open(dictRoot);
    if (!rootDir || !rootDir.isDirectory()) {
      LOG_DBG("DREG", "No %s directory on SD card", dictRoot);
      continue;
    }

    rootDir.rewindDirectory();
    char name[MAX_NAME_BYTES];
    for (auto entry = rootDir.openNextFile(); entry; entry = rootDir.openNextFile()) {
      entry.getName(name, sizeof(name));
      if (!entry.isDirectory() || name[0] == '.') continue;

      const std::string folderPath = std::string(dictRoot) + "/" + name;
      scanFolder(folderPath.c_str(), name, out, 0);
    }
  }

  std::sort(out.begin(), out.end(), [](const DictionaryEntry& a, const DictionaryEntry& b) {
    return StringUtils::asciiCaseCmp(a.name.c_str(), b.name.c_str()) < 0;
  });
}

bool resolveBasePath(const char* folderName, std::string& basePathOut) {
  if (!isSafeRelativeId(folderName)) return false;

  const std::string rel(folderName);
  const size_t lastSlash = rel.rfind('/');

  for (const char* dictRoot : DICT_ROOTS) {
    const std::string folderPath = std::string(dictRoot) + "/" + rel;
    std::vector<std::string> stems;
    collectValidStems(folderPath.c_str(), stems);
    if (stems.size() == 1) {
      basePathOut = folderPath + "/" + stems[0];
      return true;
    }

    if (lastSlash != std::string::npos) {
      const std::string parentFolder = std::string(dictRoot) + "/" + rel.substr(0, lastSlash);
      const std::string wantedStem = rel.substr(lastSlash + 1);
      const std::string candidate = parentFolder + "/" + wantedStem;
      if (Storage.exists((candidate + ".idx").c_str()) && hasDictData(candidate)) {
        basePathOut = candidate;
        return true;
      }
    }
  }
  return false;
}

}  // namespace DictionaryRegistry

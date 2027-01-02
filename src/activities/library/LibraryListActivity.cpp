#include "LibraryListActivity.h"

#include <BoardConfig.h>
#include <FreeInkUIIcon.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <LibraryBuilder.h>
#include <LibraryText.h>
#include <Logging.h>
#include <Memory.h>
#include <Print.h>
#include <Utf8.h>
#include <ZipFile.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unordered_map>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "RecentBooksStore.h"
#include "activities/util/ConfirmationActivity.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/CatalogScreens.h"
#include "components/UIScale.h"
#include "components/UITheme.h"
#include "CrossPointSettings.h"
#include "custom/x4pro_halo.h"
#include "components/icons/customListIcons.h"
#include "components/icons/listIcons.h"
#include "components/icons/search32.h"
#include "custom/x4pro_runtime.h"
#include "fontIds.h"
#include "util/BookCacheUtils.h"
#include "util/BookProgress.h"

namespace fui = freeink::ui;

namespace {
constexpr int SIDE_PADDING = 12;

// Side clearance for the footer text in the panel's bottom corners.
int bottomCornerClearance() {
  const auto& board = BoardConfig::ACTIVE;
  return board.bottomCornerRadius != 0 ? board.bottomCornerRadius : board.cornerRadius;
}

constexpr unsigned long LONG_PRESS_MS = 1000;

constexpr int RECENT_TAB = 0;
constexpr int TITLE_TAB = 1;
constexpr int AUTHOR_TAB = 2;
constexpr int FOLDER_TAB = 3;
constexpr int GENRE_TAB = 4;
constexpr int TAB_SLOTS = GENRE_TAB + 1;

constexpr size_t MAX_FOLDER_ENTRIES = 512;

constexpr bool isDescending(const library::SortOrder order) {
  return order == library::SortOrder::RecentDesc || order == library::SortOrder::TitleDesc ||
         order == library::SortOrder::AuthorDesc;
}

constexpr bool isRecentSort(const library::SortOrder order) {
  return order == library::SortOrder::RecentAsc || order == library::SortOrder::RecentDesc;
}

constexpr bool isAuthorSort(const library::SortOrder order) {
  return order == library::SortOrder::AuthorAsc || order == library::SortOrder::AuthorDesc;
}

constexpr library::SortOrder orderForTab(const int tab, const uint8_t descendingTabs) {
  const bool descending = (descendingTabs & (1u << tab)) != 0;
  if (tab == TITLE_TAB) return descending ? library::SortOrder::TitleDesc : library::SortOrder::TitleAsc;
  if (tab == AUTHOR_TAB) return descending ? library::SortOrder::AuthorDesc : library::SortOrder::AuthorAsc;
  return descending ? library::SortOrder::RecentDesc : library::SortOrder::RecentAsc;
}

constexpr uint32_t kLibraryTabIcons24[5][24] = {
    // 0: Gần đây (Clock)
    {0x000000, 0x000000, 0x007E00, 0x01FF80, 0x0381C0, 0x060060, 0x0C0C30, 0x180C18,
     0x180C18, 0x300C0C, 0x300C0C, 0x300C0C, 0x300C0C, 0x300E0C, 0x30038C, 0x180098,
     0x180018, 0x0C0030, 0x060060, 0x0381C0, 0x01FF80, 0x007E00, 0x000000, 0x000000},
    // 1: Tiêu đề (Book)
    {0x000000, 0x000000, 0x07FFE0, 0x0FFFF0, 0x0C0030, 0x0C0030, 0x0CFF30, 0x0CFF30,
     0x0C0030, 0x0C0030, 0x0CFF30, 0x0CFF30, 0x0C0030, 0x0C0030, 0x0C0030, 0x0C0030,
     0x0FFFF0, 0x0FFFF0, 0x0C0030, 0x0C0030, 0x0FFFF0, 0x07FFE0, 0x000000, 0x000000},
    // 2: Tác giả (User)
    {0x000000, 0x000000, 0x003C00, 0x007E00, 0x00E700, 0x00C300, 0x00C300, 0x00E700,
     0x007E00, 0x003C00, 0x000000, 0x000000, 0x003C00, 0x00FF00, 0x01C380, 0x0300C0,
     0x060060, 0x060060, 0x0C0030, 0x0C0038, 0x0C0038, 0x0C0018, 0x000000, 0x000000},
    // 3: Thư mục (Folder)
    {0x000000, 0x000000, 0x000000, 0x000000, 0x1FC000, 0x1FE000, 0x306000, 0x307FFC,
     0x303FFC, 0x30000C, 0x30000C, 0x30000C, 0x30000C, 0x30000C, 0x30000C, 0x30000C,
     0x30000C, 0x30000C, 0x30000C, 0x3FFFFC, 0x3FFFFC, 0x000000, 0x000000, 0x000000},
    // 4: Thể loại (Tag)
    {0x000000, 0x000000, 0x000000, 0x3FF800, 0x3FFC00, 0x300E00, 0x318700, 0x33C380,
     0x33C1C0, 0x3180E0, 0x300070, 0x380038, 0x1C001C, 0x0E0038, 0x070070, 0x0380E0,
     0x01C1C0, 0x00E380, 0x007700, 0x003E00, 0x001400, 0x000000, 0x000000, 0x000000},
};

// Hide system/metadata .txt files from Recent shelf and Search results.
bool isSystemHiddenTxt(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
  for (char& c : name) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return name == "notice.txt" || name == "crash_report.txt" || name == "my clippings.txt" || name == "license.txt" ||
         name == "readme.txt";
}

constexpr const char* GENRE_CACHE_PATH = "/.crosspoint/genres.tsv";
constexpr const char* UNTAGGED_GENRE_LABEL = "Chưa có thể loại";
constexpr size_t MAX_META_READ_BYTES = 12288;
constexpr size_t MAX_TAGS_PER_BOOK = 8;

class MetaPrefixSink final : public Print {
 public:
  std::string buf;
  size_t limit;
  const char* stopTag;
  const char* stopTagAlt;
  bool stopped = false;

  MetaPrefixSink(size_t maxBytes, const char* stop1 = nullptr, const char* stop2 = nullptr)
      : limit(maxBytes), stopTag(stop1), stopTagAlt(stop2) {
    buf.reserve(std::min<size_t>(maxBytes, 2048));
  }

  size_t write(uint8_t b) override { return write(&b, 1); }
  size_t write(const uint8_t* data, size_t len) override {
    if (stopped) return 0;
    const size_t room = buf.size() < limit ? limit - buf.size() : 0;
    const size_t take = std::min(len, room);
    if (take > 0) buf.append(reinterpret_cast<const char*>(data), take);
    if ((stopTag && buf.find(stopTag) != std::string::npos) ||
        (stopTagAlt && buf.find(stopTagAlt) != std::string::npos) || buf.size() >= limit) {
      stopped = true;
      return 0;  // signals allowEarlyStop=true to stop inflating
    }
    return take;
  }
};

std::string decodeBasicXmlEntities(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (size_t i = 0; i < in.size(); ++i) {
    if (in[i] == '&') {
      if (in.compare(i, 5, "&amp;") == 0) {
        out.push_back('&');
        i += 4;
        continue;
      }
      if (in.compare(i, 4, "&lt;") == 0) {
        out.push_back('<');
        i += 3;
        continue;
      }
      if (in.compare(i, 4, "&gt;") == 0) {
        out.push_back('>');
        i += 3;
        continue;
      }
      if (in.compare(i, 6, "&quot;") == 0) {
        out.push_back('"');
        i += 5;
        continue;
      }
      if (in.compare(i, 6, "&apos;") == 0) {
        out.push_back('\'');
        i += 5;
        continue;
      }
    }
    out.push_back(in[i]);
  }
  return out;
}

std::string sanitizeGenreTag(const std::string& raw) {
  std::string s = decodeBasicXmlEntities(raw);
  for (char& ch : s) {
    if (ch == '|' || ch == '\t' || ch == '\r' || ch == '\n') ch = ' ';
  }
  size_t a = 0;
  while (a < s.size() && static_cast<unsigned char>(s[a]) <= ' ') ++a;
  size_t b = s.size();
  while (b > a && static_cast<unsigned char>(s[b - 1]) <= ' ') --b;
  std::string trimmed = s.substr(a, b - a);
  // Collapse repeated spaces
  std::string clean;
  clean.reserve(trimmed.size());
  bool prevSpace = false;
  for (char ch : trimmed) {
    if (ch == ' ') {
      if (!prevSpace) clean.push_back(' ');
      prevSpace = true;
    } else {
      clean.push_back(ch);
      prevSpace = false;
    }
  }
  if (clean.size() > 64) clean.resize(64);
  return clean;
}

std::vector<std::string> splitPipeTags(const std::string& joined) {
  std::vector<std::string> tags;
  if (joined.empty()) return tags;
  size_t start = 0;
  while (start <= joined.size()) {
    const size_t sep = joined.find('|', start);
    const std::string part = (sep == std::string::npos) ? joined.substr(start) : joined.substr(start, sep - start);
    if (!part.empty()) tags.push_back(part);
    if (sep == std::string::npos) break;
    start = sep + 1;
  }
  return tags;
}

std::string extractContainerOpfPath(const std::string& xml) {
  const size_t fp = xml.find("full-path=");
  if (fp == std::string::npos) return "";
  const size_t qPos = fp + 10;
  if (qPos >= xml.size()) return "";
  const char q = xml[qPos];
  if (q != '"' && q != '\'') return "";
  const size_t end = xml.find(q, qPos + 1);
  if (end == std::string::npos || end <= qPos + 1) return "";
  return xml.substr(qPos + 1, end - (qPos + 1));
}

std::vector<std::string> parseOpfSubjects(const std::string& opf) {
  std::vector<std::string> out;
  const size_t endMeta = opf.find("</metadata>");
  const size_t endDcMeta = opf.find("</dc:metadata>");
  size_t metaLimit = opf.size();
  if (endMeta != std::string::npos) metaLimit = std::min(metaLimit, endMeta);
  if (endDcMeta != std::string::npos) metaLimit = std::min(metaLimit, endDcMeta);

  // Scan <dc:subject ...>...</dc:subject> and <subject ...>...</subject>
  const char* openTags[2] = {"<dc:subject", "<subject"};
  const char* closeTags[2] = {"</dc:subject>", "</subject>"};
  for (int t = 0; t < 2; ++t) {
    size_t pos = 0;
    while (pos < metaLimit && out.size() < MAX_TAGS_PER_BOOK) {
      const size_t found = opf.find(openTags[t], pos);
      if (found == std::string::npos || found >= metaLimit) break;
      const size_t after = found + strlen(openTags[t]);
      if (after >= metaLimit) break;
      const char nextCh = opf[after];
      if (nextCh != '>' && nextCh != ' ' && nextCh != '\t' && nextCh != '\r' && nextCh != '\n') {
        pos = after;
        continue;
      }
      const size_t gt = opf.find('>', after);
      if (gt == std::string::npos || gt >= metaLimit) break;
      // Skip self-closing tags like <dc:subject/>
      if (gt > after && opf[gt - 1] == '/') {
        pos = gt + 1;
        continue;
      }
      const size_t closePos = opf.find(closeTags[t], gt + 1);
      if (closePos == std::string::npos || closePos > metaLimit) break;
      std::string tag = sanitizeGenreTag(opf.substr(gt + 1, closePos - (gt + 1)));
      if (!tag.empty()) {
        bool dup = false;
        for (const auto& existing : out) {
          if (existing == tag) {
            dup = true;
            break;
          }
        }
        if (!dup) out.push_back(tag);
      }
      pos = closePos + strlen(closeTags[t]);
    }
  }
  return out;
}

std::string readEpubSubjectsJoined(const std::string& epubPath) {
  if (!FsHelpers::hasEpubExtension(std::string_view(epubPath))) return "";
  ZipFile zip(epubPath);
  if (!zip.open()) return "";

  std::string opfPath;
  {
    MetaPrefixSink cs(2048, "</rootfiles>", "</container>");
    if (zip.readFileToStream("META-INF/container.xml", cs, 512, true)) {
      opfPath = extractContainerOpfPath(cs.buf);
    }
  }
  if (opfPath.empty()) opfPath = "OEBPS/content.opf";

  MetaPrefixSink os(MAX_META_READ_BYTES, "</metadata>", "</dc:metadata>");
  bool ok = zip.readFileToStream(opfPath.c_str(), os, 512, true);
  if (!ok && opfPath == "OEBPS/content.opf") {
    os.buf.clear();
    os.stopped = false;
    ok = zip.readFileToStream("content.opf", os, 512, true);
  }
  zip.close();
  if (!ok && os.buf.empty()) return "";

  const auto tags = parseOpfSubjects(os.buf);
  std::string joined;
  for (size_t i = 0; i < tags.size(); ++i) {
    if (i > 0) joined.push_back('|');
    joined += tags[i];
  }
  return joined;
}

std::unordered_map<std::string, std::string> loadGenreCacheFile() {
  std::unordered_map<std::string, std::string> map;
  HalFile f;
  if (!Storage.openFileForRead("LIB", GENRE_CACHE_PATH, f)) return map;
  std::string line;
  char chunk[256];
  while (f.available()) {
    const int n = f.read(chunk, sizeof(chunk));
    if (n <= 0) break;
    for (int i = 0; i < n; ++i) {
      const char ch = chunk[i];
      if (ch == '\r') continue;
      if (ch == '\n') {
        const size_t tab = line.find('\t');
        if (tab != std::string::npos && tab > 0) {
          map[line.substr(0, tab)] = line.substr(tab + 1);
        }
        line.clear();
      } else if (line.size() < 512) {
        line.push_back(ch);
      }
    }
  }
  if (!line.empty()) {
    const size_t tab = line.find('\t');
    if (tab != std::string::npos && tab > 0) map[line.substr(0, tab)] = line.substr(tab + 1);
  }
  f.close();
  return map;
}

void saveGenreCacheFile(const std::unordered_map<std::string, std::string>& map) {
  if (!Storage.exists("/.crosspoint")) Storage.mkdir("/.crosspoint");
  HalFile f;
  if (!Storage.openFileForWrite("LIB", GENRE_CACHE_PATH, f)) return;
  for (const auto& kv : map) {
    f.write(reinterpret_cast<const uint8_t*>(kv.first.data()), kv.first.size());
    const uint8_t tab = '\t';
    f.write(&tab, 1);
    f.write(reinterpret_cast<const uint8_t*>(kv.second.data()), kv.second.size());
    const uint8_t nl = '\n';
    f.write(&nl, 1);
  }
  f.close();
}

bool tagLessAlpha(const std::string& a, const std::string& b) {
  if (a == UNTAGGED_GENRE_LABEL) return false;
  if (b == UNTAGGED_GENRE_LABEL) return true;
  return FsHelpers::naturalLess(library::fold(a), library::fold(b));
}

}  // namespace

LibraryListActivity::LibraryListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiTabListActivity("Library", renderer, mappedInput, true) {
  // Three short tab labels: a full-slot pill would stretch across a third of
  // the screen, so cap it at the label plus padding (slots stay put).
  tabPillMaxPad = 16;
}

void LibraryListActivity::onEnter() {
  // One lock across the base lifecycle AND the data phase: the base onEnter
  // schedules a paint, and the render task must not read the index or the
  // filter before they are in place. The rebuild also needs the lock: the
  // render task's SD-loaded fonts read glyph data at draw time, and the walk
  // needs the card to itself.
  RenderLock lock(*this);
  UiTabListActivity::onEnter();
  app.on(ACTION_SEARCH, &LibraryListActivity::searchActionTrampoline, this);
  app.on(ACTION_REBUILD, &LibraryListActivity::rebuildActionTrampoline, this);
  app.on(ACTION_BACK, &LibraryListActivity::backActionTrampoline, this);
  app.on(ACTION_FILTER, &LibraryListActivity::filterActionTrampoline, this);

  // Recent is backed by the resident store. Prune before opening the index so
  // its persistence write never overlaps the long-lived index reader.
  if (RECENT_BOOKS.pruneMissing()) RECENT_BOOKS.saveToFile();

  // Rebuild when the index is missing, invalid, or was built with the other
  // metadata mode. Otherwise entering the screen stays instant.
  const bool readMetadata = SETTINGS.libraryUseMetadata != 0;
  const bool rebuildNeeded = library::isLibraryIndexDirty() || !index.open(library::libraryIndexPath()) ||
                             index.header().metadataEnabled != readMetadata;
  if (rebuildNeeded) {
    index.close();
    GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
    rebuildIndex();
    if (!index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot open library index");
  }
  degraded = index.isOpen() && index.ranksDegraded();
  if (index.isOpen() && index.dedupDegraded()) {
    LOG_ERR("LIB", "index was built without duplicate detection");
  }
  resolvePinned();

  // Entered while Confirm was still held (typical when launched from the home
  // menu): ignore its release, or we would open whatever sits at row 0.
  {
    const std::string savedDir = X4ProRuntime::loadLastLibraryDir();
    if (!savedDir.empty() && savedDir != "/" && Storage.exists(savedDir.c_str())) {
      folderPath = savedDir;
      loadFolder();
    }
  }
  lockNextConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);
  requestUpdate(true);
}

void LibraryListActivity::onExit() {
  index.close();
  Activity::onExit();
}

bool LibraryListActivity::rebuildIndex() {
  Storage.remove(GENRE_CACHE_PATH);
  library::BuildStats stats;
  const bool ok = library::buildLibraryIndex("/", stats, SETTINGS.libraryUseMetadata != 0);
  if (!ok) {
    LOG_ERR("LIB", "index build failed");
    return false;
  }
  LOG_INF("LIB", "reconciled: %u unchanged, %u added, %u renamed, %u removed, %u enriched (%u dup, %u unreadable)",
          static_cast<unsigned>(stats.unchanged), static_cast<unsigned>(stats.added),
          static_cast<unsigned>(stats.renamed), static_cast<unsigned>(stats.removed),
          static_cast<unsigned>(stats.enriched), static_cast<unsigned>(stats.duplicatesDropped),
          static_cast<unsigned>(stats.unreadableSkipped));
  if (stats.dedupDegraded) LOG_ERR("LIB", "rebuild completed without duplicate detection");
  return true;
}

void LibraryListActivity::swallowHeldReleases() {
  lockNextConfirmRelease = mappedInput.isPressed(MappedInputManager::Button::Confirm);
  lockNextBackRelease = mappedInput.isPressed(MappedInputManager::Button::Back);
}

int LibraryListActivity::selectedEntry() const {
  const int entry = ringPos() - 1;
  return entry < 0 ? 0 : entry;
}

// The pinned overlay applies only to the shelf that reads as "what am I up
// to": the unfiltered Recent sort, newest first. A search result is a flat
// list the reader narrowed down on purpose, and the ascending toggle asks for
// oldest-first, which pinned fresh reads would contradict.
int LibraryListActivity::pinnedCount() const {
  if (openedOnly()) return pinnedTotal;
  if (activeTabIndex != RECENT_TAB || filtering() || !isDescending(sortOrder)) return 0;
  return pinnedTotal;
}

// With the setting on, the unfiltered Recent tab is the store alone, in either
// direction. Search still covers the whole index.
bool LibraryListActivity::openedOnly() const {
  return SETTINGS.libraryRecentOpenedOnly != 0 && activeTabIndex == RECENT_TAB && !filtering();
}

// Store book behind a visible pin; ascending reads the filtered pins backwards.
const RecentBook* LibraryListActivity::storeBook(const int entry) const {
  if (entry < 0 || entry >= pinnedTotal) return nullptr;
  const auto& books = RECENT_BOOKS.getBooks();
  const size_t pinIndex = static_cast<size_t>(isDescending(sortOrder) ? entry : pinnedTotal - 1 - entry);
  const size_t storeIndex = pinnedStoreIndices[pinIndex];
  return storeIndex < books.size() ? &books[storeIndex] : nullptr;
}

void LibraryListActivity::resolvePinned() {
  const auto& books = RECENT_BOOKS.getBooks();
  pinnedTotal = 0;
  const size_t count = std::min<size_t>(books.size(), RecentBooksStore::MAX_RECENT_BOOKS);
  for (size_t i = 0; i < count; i++) {
    if (!library::isLibraryBookFile(books[i].path) || isSystemHiddenTxt(books[i].path)) continue;
    pinnedStoreIndices[pinnedTotal] = static_cast<uint8_t>(i);
    pinnedAscRows[pinnedTotal++] = 0xFFFF;
  }
  if (pinnedTotal > 0 && index.isOpen()) {
    library::BookIdentity identities[RecentBooksStore::MAX_RECENT_BOOKS];
    for (int i = 0; i < pinnedTotal; i++) {
      const std::string& path = books[pinnedStoreIndices[i]].path;
      identities[i].pathHash = library::clixPathHash(path.data(), path.size());
      // Size is only a lookup prefilter; 0 (stat failed, e.g. the index handle
      // is the card's one open reader) falls back to hash-only matching.
      identities[i].fileSize = 0;
      HalFile file;
      if (Storage.openFileForRead("LIB", path.c_str(), file)) {
        identities[i].fileSize = static_cast<uint32_t>(file.fileSize());
      }
    }
    if (!index.recentRowsFor(identities, pinnedTotal, pinnedAscRows)) {
      // Without the match the overlay would duplicate every pinned book that is
      // also in the index; better to drop the pins than to show doubles.
      LOG_ERR("LIB", "recent-book lookup failed; overlay disabled");
      pinnedTotal = 0;
    }
  }
  refreshOverlap();
}

void LibraryListActivity::refreshOverlap() {
  overlapCount = 0;
  const int total = static_cast<int>(index.bookCount());
  for (int i = 0; i < pinnedTotal; i++) {
    if (pinnedAscRows[i] == 0xFFFF || pinnedAscRows[i] >= total) continue;
    const uint16_t row =
        isDescending(sortOrder) ? static_cast<uint16_t>(total - 1 - pinnedAscRows[i]) : pinnedAscRows[i];
    overlapRows[overlapCount++] = row;
  }
  std::sort(overlapRows, overlapRows + overlapCount);
}

void LibraryListActivity::openSelectedBook() {
  std::string path;
  if (genreView()) {
    const int entry = selectedEntry();
    if (selectedGenre < 0) {
      if (entry >= 0 && entry < static_cast<int>(genreNames.size())) enterGenre(entry);
      return;
    }
    if (entry < 0 || entry >= static_cast<int>(genreBookOrdinals.size()) || !index.isOpen()) return;
    library::ClixRecord record{};
    if (!index.readRecord(genreBookOrdinals[entry], record) || !index.readPath(record, path)) return;
  } else if (folderView()) {
    const int entry = selectedEntry();
    if (entry >= static_cast<int>(folderEntries.size())) return;
    std::string name = folderEntries[entry];
    if (isFolderRow(entry)) {
      name.pop_back();
      enterFolder(folderChildPath(name));
      return;
    }
    path = folderChildPath(name);
  } else if (selectedEntry() < pinnedCount()) {
    const RecentBook* book = storeBook(selectedEntry());
    if (!book) return;
    path = book->path;
  } else {
    if (!index.isOpen()) return;
    const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(selectedEntry())));
    if (ordinal == 0xFFFF) return;

    library::ClixRecord record{};
    if (!index.readRecord(ordinal, record) || !index.readPath(record, path)) {
      LOG_ERR("LIB", "cannot resolve path for row %d", selectedEntry());
      return;
    }
  }
  openBookByPath(path);
}

// Shared by row activation and the options menu: the reader screen this opens
// has its own surfaces; a lingering tap flash would gray an unrelated element
// there. The index handle is released first — on hardware only one reader can
// hold a file open at a time, and the reader is about to open files of its own.
void LibraryListActivity::openBookByPath(const std::string& path) {
  app.clearTapFlash();
  index.close();
  onSelectBook(path);
}

void LibraryListActivity::activateIndex(const int index) {
  if (groupsCollapsed) {
    expandGroup(index);
  } else {
    openSelectedBook();
  }
}

// Row long-press prompts delete wherever grouping does not own the gesture:
// an active search is already a flat list the reader narrowed down on purpose
// ("find it, hold it, delete it"). Unfiltered Title/Author lists keep
// collapse-to-groups. The Recent shelf always opens the row options menu.
bool LibraryListActivity::deleteEligible() const { return !groupsCollapsed && (filtering() || !groupable()); }

void LibraryListActivity::onRowLongPress(const int index) {
  if (genreView()) return;
  if (folderView()) {
    if (index < 0 || index >= static_cast<int>(folderEntries.size())) return;
    // Folders are never deleted from here: a hold opens them like a tap.
    if (isFolderRow(index)) {
      activateIndex(index);
    } else {
      std::string title;
      std::string author;
      rowTextFor(index, title, author);
      promptDeleteBookByPath(folderChildPath(folderEntries[index]), title);
    }
  } else if (isRecentSort(sortOrder)) {
    showRecentBookOptions(index);
  } else if (deleteEligible()) {
    promptDeleteBook(index);
  } else if (!groupsCollapsed && groupable()) {
    collapseGroups(index);
  } else {
    activateIndex(index);
  }
}

// Recent-shelf long-press menu (button hold and touch long-press). The first
// rows may come from RecentBooksStore; the rest are index rows sorted by
// modification time. Only store rows can be removed from recents.
void LibraryListActivity::showRecentBookOptions(const int entry) {
  if (entry < 0 || entry >= listCount()) return;

  std::string path;
  std::string title;
  const bool isStoreRow = entry < pinnedCount();
  if (isStoreRow) {
    const RecentBook* book = storeBook(entry);
    if (!book) return;
    path = book->path;
    title = book->title;
  } else {
    if (!index.isOpen()) return;
    const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(entry)));
    library::ClixRecord record{};
    std::string author;
    if (ordinal == 0xFFFF || !index.readRecord(ordinal, record) || !index.readPath(record, path) ||
        !rowTextFor(entry, title, author)) {
      LOG_ERR("LIB", "cannot resolve Recent row %d", entry);
      return;
    }
  }

  const bool isFinished = X4ProRuntime::isBookFinished(path);
  const char* finLabel = isFinished ? "Bỏ đánh dấu đã đọc" : "Đánh dấu đã đọc";
  const char* goalLabel = "Hẹn ngày đọc xong";
  const char* STORE_OPTIONS[] = {
      tr(STR_OPEN), finLabel, "Thống kê đọc", tr(STR_REMOVE_FROM_RECENTS), tr(STR_DELETE), tr(STR_LIBRARY_REBUILD),
      goalLabel};
  const char* INDEX_OPTIONS[] = {tr(STR_OPEN), finLabel, "Thống kê đọc", tr(STR_DELETE), tr(STR_LIBRARY_REBUILD),
                                 goalLabel};
  app.clearTapFlash();
  optionPopup.show(tr(STR_LIBRARY), title.c_str(), isStoreRow ? STORE_OPTIONS : INDEX_OPTIONS, isStoreRow ? 7 : 6, 0,
                   [this, path, title, isStoreRow](const int choice) {
                     swallowHeldReleases();
                     switch (choice) {
                       case 0:
                         openBookByPath(path);
                         break;
                       case 1:
                         X4ProRuntime::toggleBookFinished(path);
                         if (statusFilter != StatusFilter::All) {
                           RenderLock lock(*this);
                           applyFilter();
                           auto& nav = activeNav();
                           if (nav.selected > listCount()) nav.selected = listCount();
                           nav.followOnBuild = true;
                         }
                         requestUpdate();
                         break;
                       case 2: {
                         X4ProRuntime::loadStats();
                         const auto& st = X4ProRuntime::state();
                         const bool fin = X4ProRuntime::isBookFinished(path);
                         static char b0[64], b1[64], b2[64], b3[64];
                         std::snprintf(b0, sizeof(b0), "Trạng thái: %s", fin ? "Đã đọc xong" : "Đang đọc");
                         std::snprintf(b1, sizeof(b1), "Hôm nay: %u phút · %u trang",
                                       static_cast<unsigned>(st.todayMinutes), static_cast<unsigned>(st.todayPages));
                         std::snprintf(b2, sizeof(b2), "Tháng này: %u phút · %u cuốn",
                                       static_cast<unsigned>(st.monthMinutes), static_cast<unsigned>(st.monthBooks));
                         std::snprintf(b3, sizeof(b3), "Năm nay: %u phút · %u cuốn",
                                       static_cast<unsigned>(st.yearMinutes), static_cast<unsigned>(st.yearBooks));
                         const char* INFO_ROWS[] = {b0, b1, b2, b3, "Đóng"};
                         optionPopup.show("Thống kê (Toàn máy)", title.c_str(), INFO_ROWS, 5, 4,
                                          [this](const int) { swallowHeldReleases(); });
                         break;
                       }
                       case 3:
                         if (isStoreRow) {
                           promptRemoveRecentBook(path, title);
                         } else {
                           promptDeleteBookByPath(path, title);
                         }
                         break;
                       case 4:
                         if (isStoreRow)
                           promptDeleteBookByPath(path, title);
                         else
                           promptRebuildIndex();
                         break;
                       case 5:
                         if (isStoreRow)
                           promptRebuildIndex();
                         else
                           promptFinishGoal(path, title);
                         break;
                       case 6:
                         promptFinishGoal(path, title);
                         break;
                       default:
                         break;
                     }
                   });
  requestUpdate();
}

void LibraryListActivity::promptFinishGoal(const std::string& path, const std::string& title) {
  const char* OPTIONS[] = {"Trong 7 ngày", "Trong 14 ngày", "Trong 30 ngày", "Bỏ hẹn", "Đóng"};
  optionPopup.show("Hẹn ngày đọc xong", title.c_str(), OPTIONS, 5, 1, [this, path](const int choice) {
    swallowHeldReleases();
    if (choice >= 0 && choice <= 3) {
      static constexpr uint32_t DAYS[] = {7, 14, 30, 0};
      const bool ours = X4ProRuntime::finishGoal().path == path;
      if (DAYS[choice] != 0 || ours) X4ProRuntime::setFinishGoal(path, DAYS[choice], shownProgress(path));
    }
    requestUpdate();
  });
  requestUpdate();
}

#if FREEINK_CAP_TOUCH
void LibraryListActivity::swipeDelete(const int entry) {
  activeNav().selected = entry + 1;
  if (folderView()) {
    onRowLongPress(entry);
  } else if (isRecentSort(sortOrder) && entry < pinnedCount()) {
    const RecentBook* book = storeBook(entry);
    if (book) promptDeleteBookByPath(book->path, book->title);
  } else {
    promptDeleteBook(entry);
  }
}
#endif

// Manual index refresh, same card discipline as the onEnter rebuild: the walk
// wants the card to itself, and the render task must not read the index (or
// the filter) around it.
void LibraryListActivity::promptRebuildIndex() {
  RenderLock lock(*this);
  GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
  index.close();
  rebuildIndex();
  if (!index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot open library index");
  resetAfterRebuild();
  requestUpdate(true);
}

void LibraryListActivity::resetAfterRebuild() {
  progressCache.clear();
  // Sort positions, group starts, and pinned rows all point into the old order.
  applyFilter();
  resolvePinned();
  if (folderView()) loadFolder();
  if (genreView()) {
    selectedGenre = -1;
    genreBookOrdinals.clear();
    loadGenres();
  }
  auto& nav = activeNav();
  const int count = listCount();
  if (count == 0) {
    nav.selected = 0;
  } else if (nav.selected > count) {
    nav.selected = count;
  }
  nav.followOnBuild = true;
}

void LibraryListActivity::promptRemoveRecentBook(const std::string& path, const std::string& title) {
  const bool reopenIndex = index.isOpen();
  index.close();
  auto confirmation =
      makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_REMOVE_FROM_RECENTS), title);
  if (!confirmation) {
    LOG_ERR("LIB", "OOM: recent removal confirmation");
    if (reopenIndex && !index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot reopen library index");
    return;
  }

  startActivityForResult(std::move(confirmation), [this, path, reopenIndex](const ActivityResult& result) {
    swallowHeldReleases();
    if (reopenIndex && !index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot reopen library index");
    if (!result.isCancelled && RECENT_BOOKS.removeByPath(path)) {
      resolvePinned();
      closeRouting();
      auto& nav = activeNav();
      const int count = listCount();
      if (count == 0) {
        nav.selected = 0;
      } else if (nav.selected > count) {
        nav.selected = count;
      }
      nav.followOnBuild = true;
    }
  });
}

void LibraryListActivity::promptDeleteBook(const int entry) {
  if (!index.isOpen() || entry < 0 || entry >= bookRowCount()) return;
  const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(entry)));
  if (ordinal == 0xFFFF) return;

  std::string path;
  library::ClixRecord record{};
  if (!index.readRecord(ordinal, record) || !index.readPath(record, path)) {
    LOG_ERR("LIB", "cannot resolve path for row %d", entry);
    return;
  }
  std::string title;
  std::string author;
  rowTextFor(entry, title, author);
  promptDeleteBookByPath(path, title);
}

void LibraryListActivity::promptDeleteBookByPath(const std::string& path, const std::string& title) {
  // The dialog and the delete both want the card; reopen when we resume.
  index.close();
  auto confirmation =
      makeUniqueNoThrow<ConfirmationActivity>(renderer, mappedInput, tr(STR_DELETE_ITEM_CONFIRM), title);
  if (!confirmation) {
    LOG_ERR("LIB", "OOM: delete confirmation");
    if (!index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot reopen library index");
    return;
  }

  startActivityForResult(std::move(confirmation), [this, path](const ActivityResult& result) {
    swallowHeldReleases();
    {
      // Same lock rationale as onEnter: the walk wants the card to itself, and
      // the render task must not read the index (or the filter) around the
      // rebuild.
      RenderLock lock(*this);
      if (!result.isCancelled) {
        LOG_DBG("LIB", "deleting %s", path.c_str());
        if (!removeBookFile(path)) LOG_ERR("LIB", "cannot delete %s", path.c_str());
        RECENT_BOOKS.removeByPath(path);  // saves on removal
        GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
        rebuildIndex();
      }
      if (!index.open(library::libraryIndexPath())) LOG_ERR("LIB", "cannot reopen library index");
      if (!result.isCancelled) {
        resetAfterRebuild();
      }
    }
    if (!result.isCancelled) {
      closeRouting();
      requestUpdate(true);
    }
  });
}

void LibraryListActivity::openSearch() {
  app.clearTapFlash();
  // No key filtering here on purpose. Greying out the letters that lead nowhere
  // was built, tested on device and removed: a letter you can see but cannot
  // reach reads as a broken keyboard, and the eye keeps returning to it.
  auto keyboard = makeUniqueNoThrow<KeyboardEntryActivity>(renderer, mappedInput, tr(STR_LIBRARY_SEARCH), query, 48,
                                                           InputType::Text);
  if (!keyboard) {
    LOG_ERR("LIB", "OOM: search keyboard");
    return;
  }
  startActivityForResult(std::move(keyboard), [this](const ActivityResult& result) {
    swallowHeldReleases();
    if (result.isCancelled) return;
    query = std::get<KeyboardResult>(result.data).text;
    // Search covers the whole card, so its results are a title list, not the
    // contents of the current folder.
    if (!query.empty() && (folderView() || genreView())) selectTab(TITLE_TAB, false);
    applyFilter();
    auto& nav = activeNav();
    if (!query.empty() && filteredCount == 0 && !degraded) {
      // Up from the tab bar reopens Search even with no results.
      nav.selected = 0;
    } else {
      // A non-empty result belongs to the list: land on
      // its first surviving row, not on the strip.
      nav.selected = 1;
    }
    nav.top = 0;
    requestUpdate();
  });
}

void LibraryListActivity::stepTab(const int direction) {
  const int next = (activeTab() + (direction > 0 ? 1 : TAB_SLOTS - 1)) % TAB_SLOTS;
  selectTab(next, false);
}

void LibraryListActivity::onTabAction(const int index) {
  app.clearTapFlash();
  selectTab(index, true);
}

void LibraryListActivity::selectTab(const int index, const bool toggleIfActive) {
#if FREEINK_CAP_TOUCH
  closeSwipeDelete();
#endif
  if (index < 0 || index >= TAB_SLOTS) return;
  // The render task reads the tab, the order and the folder rows together.
  RenderLock lock(*this);
  if (index == FOLDER_TAB || index == GENRE_TAB) {
    query.clear();
    statusFilter = StatusFilter::All;
    sortOrder = library::SortOrder::TitleAsc;  // unused by folder/genre rows; no sort toggle
  } else {
    if (toggleIfActive && index == activeTab()) descendingTabs ^= static_cast<uint8_t>(1u << index);
    sortOrder = orderForTab(index, descendingTabs);
  }
  // The filter and the overlap rows hold positions in the old order, so they
  // must be rebuilt.
  applyFilter();
  activeTabIndex = index;
  refreshOverlap();
  if (index == FOLDER_TAB) {
    loadFolder();
  } else {
    folderEntries.clear();
    folderEntries.shrink_to_fit();
  }
  if (index == GENRE_TAB) {
    selectedGenre = -1;
    genreBookOrdinals.clear();
    loadGenres();
  } else {
    selectedGenre = -1;
    genreNames.clear();
    genreNames.shrink_to_fit();
    genreCounts.clear();
    genreCounts.shrink_to_fit();
    genreBookOrdinals.clear();
    genreBookOrdinals.shrink_to_fit();
  }
  // Tab changes happen only while the bar owns focus. A tab's remembered row
  // must not pull focus back into the list after the switch.
  auto& nav = activeNav();
  nav.selected = 0;
  nav.top = 0;
  requestUpdate();
}

void LibraryListActivity::toggleSortDirection() { selectTab(activeTab(), true); }

int LibraryListActivity::tabCount() const { return TAB_SLOTS; }

int LibraryListActivity::activeTab() const { return activeTabIndex; }

const char* LibraryListActivity::tabLabel(const int) const { return ""; }

const uint32_t* LibraryListActivity::tabIconMask24(const int index) const {
  if (index < 0 || index >= TAB_SLOTS) return nullptr;
  return kLibraryTabIcons24[index];
}

fui::TabIndicator LibraryListActivity::tabIndicator(const int index) const {
  if (index != activeTab() || index == FOLDER_TAB || index == GENRE_TAB) return fui::TabIndicator::None;
  return isDescending(sortOrder) ? fui::TabIndicator::Down : fui::TabIndicator::Up;
}

int LibraryListActivity::bookRowCount() const {
  if (genreView())
    return selectedGenre < 0 ? static_cast<int>(genreNames.size()) : static_cast<int>(genreBookOrdinals.size());
  if (folderView()) return static_cast<int>(folderEntries.size());
  if (filtering()) return static_cast<int>(filteredCount);
  if (openedOnly()) return pinnedTotal;
  // Pinned books already in the index are skipped below the pins, not doubled;
  // pinned books the index missed still show, so the difference stays split.
  const int pinned = pinnedCount();
  return static_cast<int>(index.bookCount()) + (pinned > 0 ? pinned - overlapCount : 0);
}

int LibraryListActivity::listCount() const { return groupsCollapsed ? static_cast<int>(groupCount) : bookRowCount(); }

// Entry position on screen to row position in the sort order. Identity while
// unfiltered and unpinned, so the shelf costs nothing when nothing is typed.
// With pins active, entries below pinnedCount() belong to the store and must
// not reach this; the rest walk past the pinned books' own sort rows.
int LibraryListActivity::rowFor(const int entry) const {
  if (filtering()) {
    if (entry < 0 || entry >= static_cast<int>(filteredCount) || !filtered) return 0;
    return filtered[entry];
  }
  const int pinned = pinnedCount();
  if (pinned == 0) return entry;
  int row = entry - pinned;
  for (int i = 0; i < overlapCount; i++) {
    if (overlapRows[i] <= row) row++;
  }
  return row;
}

bool LibraryListActivity::groupable() const {
  return !folderView() && !genreView() && !degraded && !isRecentSort(sortOrder) && bookRowCount() > 0;
}

uint32_t LibraryListActivity::titleInitialFor(const int entry) {
  const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(entry)));
  library::ClixRecord record{};
  if (ordinal == 0xFFFF || !index.readRecord(ordinal, record)) return 0;
  return library::foldedGroupInitial(std::string_view(record.fold, record.foldLen));
}

bool LibraryListActivity::buildGroupStarts() {
  const int count = bookRowCount();
  if (count <= 0) return false;
  if (groupCapacity < count) {
    auto starts = makeUniqueNoThrow<uint16_t[]>(static_cast<size_t>(count));
    if (!starts) {
      LOG_ERR("LIB", "cannot allocate %u-byte group map", static_cast<unsigned>(count * sizeof(uint16_t)));
      return false;
    }
    groupStarts = std::move(starts);
    groupCapacity = static_cast<uint16_t>(count);
  }

  groupCount = 0;
  uint32_t previousInitial = 0;
  std::string previousAuthor;
  std::string title;
  std::string author;
  previousAuthor.reserve(128);
  title.reserve(128);
  author.reserve(128);
  for (int entry = 0; entry < count; entry++) {
    bool startsGroup = entry == 0;
    if (isAuthorSort(sortOrder)) {
      rowTextFor(entry, title, author);
      startsGroup = startsGroup || author != previousAuthor;
      previousAuthor = author;
    } else {
      const uint32_t initial = titleInitialFor(entry);
      startsGroup = startsGroup || initial != previousInitial;
      previousInitial = initial;
    }
    if (startsGroup) groupStarts[groupCount++] = static_cast<uint16_t>(entry);
  }
  LOG_DBG("LIB", "group map: %u groups, %u bytes", static_cast<unsigned>(groupCount),
          static_cast<unsigned>(groupCapacity * sizeof(uint16_t)));
  return groupCount > 0;
}

int LibraryListActivity::groupForBook(const int bookEntry) const {
  int group = 0;
  while (group + 1 < groupCount && groupStarts[group + 1] <= bookEntry) group++;
  return group;
}

bool LibraryListActivity::collapseGroups(const int bookEntry) {
  if (!groupable() || !buildGroupStarts()) return false;
  expandedNav = activeNav();
  groupsCollapsed = true;
  auto& nav = activeNav();
  nav.reset(groupForBook(bookEntry) + 1);
  requestUpdate();
  return true;
}

void LibraryListActivity::expandGroup(const int groupEntry) {
  if (!groupsCollapsed || groupEntry < 0 || groupEntry >= groupCount) return;
  const int bookEntry = groupStarts[groupEntry];
  groupsCollapsed = false;
  activeNav() = expandedNav;
  auto& nav = activeNav();
  nav.selected = bookEntry + 1;
  nav.top = bookEntry;
  nav.followOnBuild = true;
  requestUpdate();
}

void LibraryListActivity::restoreExpandedList() {
  if (!groupsCollapsed) return;
  groupsCollapsed = false;
  activeNav() = expandedNav;
  requestUpdate();
}

// One pass over the sort order, keeping what matches. No index, no cache: at the
// 4096-book format cap this is 4096 comparisons of at most 96 bytes. The result
// array is allocated once with the exact upper bound and fails back to an
// explicit message rather than letting vector growth abort the firmware.
void LibraryListActivity::applyFilter() {
  groupsCollapsed = false;
  groupCount = 0;
  filtered.reset();
  filteredCount = 0;
  filterFailed = false;
  // The header shows the active query in place of the screen title, so the
  // reader can see what narrowed the list without reopening the keyboard.
  static constexpr const char* kStatusNames[] = {"", "Chưa đọc", "Đang đọc", "Đã đọc xong"};
  headerSearchTitle = !query.empty() ? "“" + query + "”" : std::string(kStatusNames[static_cast<int>(statusFilter)]);
  if (!filtering()) return;

  const std::string needle = library::fold(query);
  const int total = static_cast<int>(index.bookCount());
  if (total <= 0) return;

  auto matches = makeUniqueNoThrow<uint16_t[]>(static_cast<size_t>(total));
  if (!matches) {
    LOG_ERR("LIB", "cannot allocate %u-byte search result buffer", static_cast<unsigned>(total * sizeof(uint16_t)));
    filterFailed = true;
    return;
  }

  uint16_t matchCount = 0;
  std::string author;
  for (int row = 0; row < total; row++) {
    const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(row));
    library::ClixRecord record{};
    if (ordinal == 0xFFFF || !index.readRecord(ordinal, record)) continue;
    std::string recordPath;
    if (!index.readPath(record, recordPath) || isSystemHiddenTxt(recordPath)) continue;
    if (statusFilter != StatusFilter::All && !matchesStatus(recordPath)) continue;
    if (query.empty() || library::matchesQuery(std::string_view(record.fold, record.foldLen), needle)) {
      matches[matchCount++] = static_cast<uint16_t>(row);
      continue;
    }
    // The stored fold covers the title only, so the author has to be read and
    // folded here. That is the search most worth having: the reader who knows
    // the author usually also knows where the book is, while "emily" finding
    // Alice Hunter is the case the shelf exists to answer.
    author.clear();
    if (index.readAuthor(record, author) && library::matchesQuery(library::fold(author), needle)) {
      matches[matchCount++] = static_cast<uint16_t>(row);
    }
  }
  filtered = std::move(matches);
  filteredCount = matchCount;
}

// Staged back-out, shared by the Back button and the header's back arrow:
// clear the search, expand collapsed groups, return focus to the tabs, then
// leave for home.
void LibraryListActivity::handleBackAction() {
  auto& nav = activeNav();
  if (filtering()) {
    query.clear();
    statusFilter = StatusFilter::All;
    applyFilter();
    nav.selected = 0;
    nav.top = 0;
    requestUpdate();
  } else if (groupsCollapsed) {
    restoreExpandedList();
  } else if (genreView() && selectedGenre >= 0) {
    leaveGenre();
  } else if (folderView() && folderPath != "/") {
    leaveFolder();
  } else if (!tabsFocused() && !degraded) {
    // Keep the current list and viewport while returning focus to the tabs.
    nav.selected = 0;
    requestUpdate();
  } else {
    onGoHome();
  }
}

void LibraryListActivity::searchActionTrampoline(const fui::ActionEvent&, void* user) {
  static_cast<LibraryListActivity*>(user)->openSearch();
}

void LibraryListActivity::backActionTrampoline(const fui::ActionEvent&, void* user) {
  static_cast<LibraryListActivity*>(user)->handleBackAction();
}

void LibraryListActivity::rebuildActionTrampoline(const fui::ActionEvent&, void* user) {
  static_cast<LibraryListActivity*>(user)->promptRebuildIndex();
}

bool LibraryListActivity::folderView() const { return activeTabIndex == FOLDER_TAB; }

bool LibraryListActivity::genreView() const { return activeTabIndex == GENRE_TAB; }

void LibraryListActivity::loadGenres() {
  genreNames.clear();
  genreCounts.clear();
  if (!index.isOpen()) return;

  auto cache = loadGenreCacheFile();
  // Reading tags means opening each EPUB, so the cache is saved in batches: a
  // power-off part way through keeps what was already read.
  constexpr uint16_t SAVE_EVERY = 20;
  uint16_t unsaved = 0;
  bool popupShown = false;
  std::unordered_map<std::string, uint16_t> countMap;
  const uint16_t total = index.bookCount();
  std::string path;

  for (uint16_t r = 0; r < total; ++r) {
    const uint16_t ordinal = index.ordinalForRow(library::SortOrder::TitleAsc, r);
    if (ordinal == 0xFFFF) continue;
    library::ClixRecord rec{};
    if (!index.readRecord(ordinal, rec)) continue;
    if (!index.readPath(rec, path) || isSystemHiddenTxt(path)) continue;

    auto it = cache.find(path);
    std::string joined;
    if (it != cache.end()) {
      joined = it->second;
    } else {
      if (!popupShown || unsaved == 0) {
        char message[64];
        snprintf(message, sizeof(message), "Đang đọc thể loại... %u/%u", static_cast<unsigned>(r),
                 static_cast<unsigned>(total));
        GUI.drawPopup(renderer, message);
        popupShown = true;
      }
      joined = readEpubSubjectsJoined(path);
      cache[path] = joined;
      if (++unsaved >= SAVE_EVERY) {
        saveGenreCacheFile(cache);
        unsaved = 0;
      }
    }
    const auto tags = splitPipeTags(joined);
    if (tags.empty()) {
      countMap[UNTAGGED_GENRE_LABEL]++;
    } else {
      for (const auto& t : tags) countMap[t]++;
    }
  }
  if (unsaved > 0) saveGenreCacheFile(cache);

  genreNames.reserve(countMap.size());
  for (const auto& kv : countMap) genreNames.push_back(kv.first);
  std::sort(genreNames.begin(), genreNames.end(), tagLessAlpha);
  genreCounts.reserve(genreNames.size());
  for (const auto& name : genreNames) genreCounts.push_back(countMap[name]);
}

void LibraryListActivity::enterGenre(const int genreIdx) {
  if (genreIdx < 0 || genreIdx >= static_cast<int>(genreNames.size()) || !index.isOpen()) return;
  RenderLock lock(*this);
  selectedGenre = genreIdx;
  const std::string& target = genreNames[genreIdx];
  const bool wantUntagged = (target == UNTAGGED_GENRE_LABEL);
  genreBookOrdinals.clear();

  const auto cache = loadGenreCacheFile();
  const uint16_t total = index.bookCount();
  std::string path;
  for (uint16_t r = 0; r < total; ++r) {
    const uint16_t ordinal = index.ordinalForRow(library::SortOrder::TitleAsc, r);
    if (ordinal == 0xFFFF) continue;
    library::ClixRecord rec{};
    if (!index.readRecord(ordinal, rec)) continue;
    if (!index.readPath(rec, path) || isSystemHiddenTxt(path)) continue;
    auto it = cache.find(path);
    const std::string joined = (it != cache.end()) ? it->second : std::string();
    const auto tags = splitPipeTags(joined);
    if (wantUntagged) {
      if (tags.empty()) genreBookOrdinals.push_back(ordinal);
    } else {
      for (const auto& t : tags) {
        if (t == target) {
          genreBookOrdinals.push_back(ordinal);
          break;
        }
      }
    }
  }
  auto& nav = activeNav();
  nav.selected = 0;
  nav.top = 0;
  requestUpdate();
}

void LibraryListActivity::leaveGenre() {
  RenderLock lock(*this);
  const int prev = selectedGenre;
  selectedGenre = -1;
  genreBookOrdinals.clear();
  genreBookOrdinals.shrink_to_fit();
  auto& nav = activeNav();
  nav.selected = (prev >= 0 && prev < static_cast<int>(genreNames.size())) ? (prev + 1) : 0;
  nav.top = 0;
  requestUpdate();
}

bool LibraryListActivity::isFolderRow(const int entry) const {
  return folderView() && entry >= 0 && entry < static_cast<int>(folderEntries.size()) &&
         folderEntries[entry].back() == '/';
}

std::string LibraryListActivity::folderChildPath(const std::string& name) const {
  return folderPath == "/" ? "/" + name : folderPath + "/" + name;
}

// Lists the EPUBs directly in folderPath, plus each subfolder that holds an
// EPUB at any depth. Built from the index paths, so it needs no directory walk
// and applies the same exclusions as the other tabs.
void LibraryListActivity::loadFolder() {
  folderEntries.clear();
  folderTruncated = false;
  folderTitle.clear();
  if (!index.isOpen()) return;

  std::string path;
  std::string file;
  std::string dir;  // directory of dirId, with its trailing '/'
  int dirId = -1;
  path.reserve(128);
  const int total = static_cast<int>(index.bookCount());
  while (true) {
    const std::string prefix = folderPath == "/" ? folderPath : folderPath + "/";
    for (int ordinal = 0; ordinal < total; ordinal++) {
      library::ClixRecord record{};
      if (!index.readRecord(static_cast<uint16_t>(ordinal), record) || !index.readName(record, file) ||
          !FsHelpers::hasEpubExtension(std::string_view(file))) {
        continue;
      }
      // Resolving a folder walks the folder table, so reuse it between neighbours.
      if (record.folderId != dirId) {
        if (!index.readPath(record, path)) continue;
        dir = path.substr(0, path.find_last_of('/') + 1);
        dirId = record.folderId;
      }
      path = dir + file;
      if (path.compare(0, prefix.size(), prefix) != 0) continue;
      const size_t slash = path.find('/', prefix.size());
      const std::string name = slash == std::string::npos ? path.substr(prefix.size())
                                                          : path.substr(prefix.size(), slash - prefix.size() + 1);
      if (std::find(folderEntries.begin(), folderEntries.end(), name) != folderEntries.end()) continue;
      if (folderEntries.size() >= MAX_FOLDER_ENTRIES) {
        folderTruncated = true;
        continue;
      }
      folderEntries.push_back(name);
    }
    if (!folderEntries.empty() || folderPath == "/") break;
    // Its last EPUB is gone: fall back to the nearest parent that still has one.
    const size_t cut = folderPath.find_last_of('/');
    folderPath = cut == 0 ? std::string("/") : folderPath.substr(0, cut);
  }
  // Folders first. Compare without diacritics, so "Ánh" sits with A, not after Z.
  std::sort(folderEntries.begin(), folderEntries.end(), [](const std::string& a, const std::string& b) {
    const bool aDir = !a.empty() && a.back() == '/';
    const bool bDir = !b.empty() && b.back() == '/';
    if (aDir != bDir) return aDir;
    return FsHelpers::naturalLess(library::fold(a), library::fold(b));
  });

  if (folderPath != "/") {
    folderTitle = folderPath.substr(folderPath.find_last_of('/') + 1);
    utf8ComposeNfcInPlace(folderTitle.data());
    folderTitle.resize(strlen(folderTitle.c_str()));
  }
}

void LibraryListActivity::enterFolder(const std::string& path, const std::string& selectName) {
#if FREEINK_CAP_TOUCH
  closeSwipeDelete();
#endif
  app.clearTapFlash();
  {
    RenderLock lock(*this);
    folderPath = path;
    X4ProRuntime::saveLastLibraryDir(folderPath);
    loadFolder();
    auto& nav = activeNav();
    nav.selected = folderEntries.empty() ? 0 : 1;
    nav.top = 0;
    const auto found = std::find(folderEntries.begin(), folderEntries.end(), selectName);
    if (found != folderEntries.end()) {
      nav.selected = static_cast<int>(found - folderEntries.begin()) + 1;
      nav.followOnBuild = true;
    }
  }
  // Rows on screen belong to the old folder until the next paint.
  closeRouting();
  requestUpdate();
}

void LibraryListActivity::leaveFolder() {
  const size_t slash = folderPath.find_last_of('/');
  const std::string name = folderPath.substr(slash + 1) + "/";
  enterFolder(slash == 0 ? std::string("/") : folderPath.substr(0, slash), name);
}

// Title and author for one entry, read straight from the index. Only ever
// called for rows about to be drawn, so at most a screenful of strings exists
// at once.
bool LibraryListActivity::rowTextFor(const int entry, std::string& title, std::string& author, std::string* fileName) {
  title.clear();
  author.clear();
  if (fileName) fileName->clear();
  if (genreView()) {
    if (selectedGenre < 0) {
      if (entry < 0 || entry >= static_cast<int>(genreNames.size())) return false;
      title = genreNames[entry];
      char cbuf[32];
      snprintf(cbuf, sizeof(cbuf), "%u cuốn", static_cast<unsigned>(genreCounts[entry]));
      author = cbuf;
      if (fileName) *fileName = "folder/";
      return true;
    }
    if (entry < 0 || entry >= static_cast<int>(genreBookOrdinals.size()) || !index.isOpen()) return false;
    library::ClixRecord record{};
    if (index.readRecord(genreBookOrdinals[entry], record)) {
      if (!index.readAuthor(record, author)) author.clear();
      if (!index.readTitle(record, title) || title.empty()) index.readName(record, title);
      if (fileName) index.readName(record, *fileName);
    }
    if (title.empty()) title = tr(STR_LIBRARY_UNKNOWN_TITLE);
    return true;
  }
  if (folderView()) {
    if (entry < 0 || entry >= static_cast<int>(folderEntries.size())) return false;
    const std::string& name = folderEntries[entry];
    title = name;
    if (isFolderRow(entry)) {
      title.pop_back();
    } else {
      const size_t dot = title.find_last_of('.');
      if (dot != std::string::npos && dot > 0) title.resize(dot);
    }
    // Compose only the display copy; the card lookup needs the raw bytes.
    utf8ComposeNfcInPlace(title.data());
    title.resize(strlen(title.c_str()));
    if (fileName) *fileName = name;
    return true;
  }
  if (entry < pinnedCount()) {
    const RecentBook* book = storeBook(entry);
    if (!book) return false;
    title = book->title;
    author = book->author;
    if (fileName) *fileName = book->path;
    return true;
  }
  const uint16_t ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(entry)));
  library::ClixRecord record{};
  if (ordinal != 0xFFFF && index.readRecord(ordinal, record)) {
    // The build already decided both fields — from the book's own metadata when
    // it has any, and with one spelling chosen per author across the library.
    // Re-parsing the name here would throw that away, and only works while the
    // name still looks like "Title - Author".
    if (!index.readAuthor(record, author)) author.clear();
    // The stored title when the book gave one, the filename otherwise.
    if (!index.readTitle(record, title) || title.empty()) index.readName(record, title);
    if (fileName) index.readName(record, *fileName);
  }
  if (title.empty()) title = tr(STR_LIBRARY_UNKNOWN_TITLE);
  return true;
}

int LibraryListActivity::progressFor(const std::string& path) {
  constexpr size_t MAX_CACHED = 2048;  // 16 KB
  const auto hash = static_cast<uint32_t>(std::hash<std::string>{}(path));
  const auto before = [](const std::pair<uint32_t, int8_t>& e, const uint32_t h) { return e.first < h; };
  auto it = std::lower_bound(progressCache.begin(), progressCache.end(), hash, before);
  if (it != progressCache.end() && it->first == hash) return it->second;
  const int percent = loadBookProgress(path);
  // Past the cap new books are read each time; the cached ones stay useful.
  if (progressCache.size() < MAX_CACHED) progressCache.insert(it, {hash, static_cast<int8_t>(percent)});
  return percent;
}

int LibraryListActivity::shownProgress(const std::string& path) {
  if (X4ProRuntime::isBookFinished(path)) return 100;
  const int percent = progressFor(path);
  // Unmarked by hand after reading to the end: it counts as still being read.
  return (percent >= 100 && X4ProRuntime::isAutoFinishBlocked(path)) ? 99 : percent;
}

bool LibraryListActivity::matchesStatus(const std::string& path) {
  const int percent = shownProgress(path);
  if (statusFilter == StatusFilter::Finished) return percent >= 100;
  if (statusFilter == StatusFilter::Reading) return percent >= 0 && percent < 100;
  return percent < 0;
}

std::string LibraryListActivity::bookPathFor(const int entry) {
  std::string path;
  if (folderView()) {
    if (entry < 0 || entry >= static_cast<int>(folderEntries.size()) || isFolderRow(entry)) return path;
    return folderChildPath(folderEntries[entry]);
  }
  if (!genreView() && entry < pinnedCount()) {
    const RecentBook* book = storeBook(entry);
    return book ? book->path : path;
  }
  if (!index.isOpen()) return path;
  uint16_t ordinal = 0xFFFF;
  if (genreView()) {
    if (selectedGenre < 0 || entry < 0 || entry >= static_cast<int>(genreBookOrdinals.size())) return path;
    ordinal = genreBookOrdinals[entry];
  } else {
    ordinal = index.ordinalForRow(sortOrder, static_cast<uint16_t>(rowFor(entry)));
  }
  library::ClixRecord record{};
  if (ordinal == 0xFFFF || !index.readRecord(ordinal, record) || !index.readPath(record, path)) path.clear();
  return path;
}

void LibraryListActivity::showStatusFilter() {
  static const char* kOptions[] = {"Tất cả", "Chưa đọc", "Đang đọc", "Đã đọc xong"};
  app.clearTapFlash();
  optionPopup.show("Lọc sách", "", kOptions, 4, static_cast<int>(statusFilter), [this](const int choice) {
    swallowHeldReleases();
    if (choice < 0 || choice > 3) return;
    {
      RenderLock lock(*this);
      statusFilter = static_cast<StatusFilter>(choice);
      if (statusFilter != StatusFilter::All) GUI.drawPopup(renderer, "Đang lọc...");
      applyFilter();
      auto& nav = activeNav();
      nav.selected = 0;
      nav.top = 0;
    }
    requestUpdate();
  });
  requestUpdate();
}

void LibraryListActivity::filterActionTrampoline(const fui::ActionEvent&, void* user) {
  static_cast<LibraryListActivity*>(user)->showStatusFilter();
}

bool LibraryListActivity::handleCustomInput() {
  if (optionPopup.handleInput(mappedInput, [this] { requestUpdate(); })) return true;

  if (lockNextConfirmRelease && mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    lockNextConfirmRelease = false;
    return true;
  }
  if (lockNextBackRelease && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    lockNextBackRelease = false;
    return true;
  }

  return false;
}

bool LibraryListActivity::handleButtons() {
  const int count = listCount();

  // Every hold action fires at the threshold, mid-hold, including the ones
  // that open a dialog (remove-recent, delete). The release that follows is
  // armed as suppressed by wasLongPressed() and consumed globally by
  // ActivityManager::loop() before any activity runs, so it cannot land in
  // the freshly opened confirmation and select its default.
  if (mappedInput.wasLongPressed(MappedInputManager::Button::Confirm, LONG_PRESS_MS)) {
    if (tabsFocused()) {
      if (!degraded && !folderView()) toggleSortDirection();
    } else if (folderView()) {
      if (count > 0) onRowLongPress(selectedEntry());
    } else if (isRecentSort(sortOrder)) {
      showRecentBookOptions(selectedEntry());
    } else if (deleteEligible()) {
      if (count > 0) promptDeleteBook(selectedEntry());
    } else if (!groupsCollapsed && groupable()) {
      collapseGroups(selectedEntry());
    } else {
      activateIndex(selectedEntry());
    }
    return true;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    handleBackAction();
    return true;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (tabsFocused()) {
      stepTab(1);
      return true;
    }
    if (count > 0) activateIndex(selectedEntry());
    return true;
  }

  return false;
}

void LibraryListActivity::navigateButtons() {
  const int count = listCount();
  if (mappedInput.wasPressed(MappedInputManager::Button::NavNext) ||
      mappedInput.wasPressed(MappedInputManager::Button::NavPrevious)) {
    navigationStartedOnTabs = tabsFocused();
  }
  buttonNavigator.onNextPress([this, count] {
    if (count > 0) moveRingTo(ringPos() == count ? 1 : ringPos() + 1);
  });
  buttonNavigator.onPreviousPress([this, count] {
    if ((!navigationStartedOnTabs || degraded) && count > 0) {
      moveRingTo(ringPos() <= 1 ? count : ringPos() - 1);
    }
  });
  // Search is an activation: defer it so holding Previous can still step tabs.
  buttonNavigator.onPreviousRelease([this] {
    if (navigationStartedOnTabs && tabsFocused() && !degraded) openSearch();
  });
  // A held button steps tabs while the strip has focus (the base behaviour
  // Settings keeps) and page-jumps once the selection is down in the rows,
  // where fast travel through a long shelf is what a hold means.
  buttonNavigator.onNextContinuous([this, count] {
    if (navigationStartedOnTabs) {
      activeNav().selected = 0;
      stepTab(1);
    } else if (count > 0) {
      moveRingTo(ButtonNavigator::nextPageIndex(selectedEntry(), count, activeNav().pageRows()) + 1);
    }
  });
  buttonNavigator.onPreviousContinuous([this, count] {
    if (navigationStartedOnTabs) {
      activeNav().selected = 0;
      stepTab(-1);
    } else if (count > 0) {
      moveRingTo(ButtonNavigator::previousPageIndex(selectedEntry(), count, activeNav().pageRows()) + 1);
    }
  });
}

void LibraryListActivity::buildRows(UiScreen& screen) {
  auto& nav = activeNav();
  const int count = listCount();
  const bool authorGrouped = isAuthorSort(sortOrder);
  const bool grouped = !folderView() && !genreView() && !isRecentSort(sortOrder);

  fui::ListProps props = makeListProps();
  props.count = static_cast<uint16_t>(count);
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch | fui::InputLongPress;
  props.labelText = screen.theme().bodyText;
  props.labelText.maxLines = 2;
  // Breathing room between rows; the dense theme default packs the two-line
  // rows edge-to-edge.
  props.rowGap = std::max<int16_t>(screen.theme().listRowGap, 6);
  props.headerUnderline = false;
  if (hudTabs()) {
    // Halo HUD: square framed rows, the selected row fills solid black
    fui::StyleSet rows;
    rows.explicitlySet = true;
    rows.normal.foreground = fui::Paint::solid(fui::Color::Black);
    rows.normal.border = fui::Paint::solid(fui::Color::Black);
    rows.normal.borderWidth = 1;
    rows.normal.radius = 0;
    rows.selected.background = fui::Paint::solid(fui::Color::Black);
    rows.selected.foreground = fui::Paint::solid(fui::Color::White);
    rows.selected.radius = 0;
    rows.focused = rows.selected;
    rows.active = rows.selected;
    props.rowStyles = rows;
    props.rowRadius = 0;
  }
  syncTabListViewport(screen, props);

  // Keep one extra entry in the reusable window for a clipped trailing row.
  const size_t cap = static_cast<size_t>(nav.visibleRows > 0 ? nav.visibleRows : 1) + 1;
  if (winTitles.size() < cap) winTitles.resize(cap);
  if (winAuthors.size() < cap) winAuthors.resize(cap);
  if (winValues.size() < cap) winValues.resize(cap);
  if (!groupsCollapsed && winHeaders.size() < cap) winHeaders.resize(cap);
  winItems.clear();
  if (winItems.capacity() < cap) winItems.reserve(cap);

  int rows = 0;
  int headers = 0;
  uint32_t previousInitial = 0;
  std::string rowFile;
  rowFile.reserve(128);
  // Capture this after syncTabListViewport(), which may clamp nav.top.
  const int windowStart = static_cast<int>(props.topIndex);
  for (int entry = windowStart; entry < count && rows < static_cast<int>(cap); entry++) {
    std::string& title = winTitles[static_cast<size_t>(rows)];
    std::string& author = winAuthors[static_cast<size_t>(rows)];
    fui::ListItem item;
    if (groupsCollapsed) {
      const int bookEntry = groupStarts[entry];
      if (authorGrouped) {
        rowTextFor(bookEntry, title, author);
        formatAuthorHeading(author, title);
      } else {
        formatInitialHeading(titleInitialFor(bookEntry), title);
      }
    } else {
      if (!rowTextFor(entry, title, author, &rowFile)) continue;
      uint32_t initial = 0;
      bool startsGroup = false;
      if (authorGrouped) {
        startsGroup = rows == 0 || author != winAuthors[static_cast<size_t>(rows - 1)];
      } else if (grouped) {
        initial = titleInitialFor(entry);
        startsGroup = rows == 0 || initial != previousInitial;
        previousInitial = initial;
      }
      if (startsGroup) {
        std::string& heading = winHeaders[static_cast<size_t>(headers++)];
        if (authorGrouped)
          formatAuthorHeading(author, heading);
        else
          formatInitialHeading(initial, heading);
        item.sectionHeading = heading.c_str();
      }
      if (!authorGrouped && !author.empty()) item.subtitle = author.c_str();
    }

    item.label = title.c_str();
    if (!groupsCollapsed) {
      const std::string bookPath = bookPathFor(entry);
      if (!bookPath.empty()) {
        const int percent = shownProgress(bookPath);
        if (percent >= 0) {
          std::string& value = winValues[static_cast<size_t>(rows)];
          if (hudTabs())
            value = percent >= 100 ? std::string("Hoàn thành") : "NV " + std::to_string(percent) + "%";
          else
            value = percent >= 100 ? std::string("Xong") : std::to_string(percent) + "%";
          item.value = value.c_str();
        }
      }
    }
    // Group headings stay bare; every book row gets its file-type icon.
    if (!groupsCollapsed && !rowFile.empty()) item.icon = listIconFor(UITheme::getFileIcon(rowFile), 32);
    item.actionValue = static_cast<int16_t>(entry);
    winItems.push_back(item);
    rows++;
  }

  props.items = winItems.data();
  props.itemsWindowFirst = static_cast<uint16_t>(windowStart);
  props.itemsWindowCount = static_cast<uint16_t>(winItems.size());
#if FREEINK_CAP_TOUCH
  configureSwipeDelete(screen, props);
#endif
  screen.list(props);
#if defined(ENABLE_SERIAL_LOG) && LOG_LEVEL >= 2
  const int next = nav.drawnRows;
  const auto body = screen.body();
  LOG_DBG("LIB", "page tab=%d top=%d full=%d loaded=%d body=%d..%d next=%d title=%s", activeTabIndex, windowStart,
          nav.drawnRows, rows, body.y, body.bottom(),
          next < rows ? winItems[static_cast<size_t>(next)].actionValue : -1,
          next < rows ? winItems[static_cast<size_t>(next)].label : "<none>");
  LOG_DBG("LIB", "page first=%d title=%s", rows > 0 ? winItems[0].actionValue : -1,
          rows > 0 ? winItems[0].label : "<none>");
#endif
}

void LibraryListActivity::formatInitialHeading(uint32_t initial, std::string& out) {
  out.clear();
  if (initial == 0) {
    out.push_back('#');
    return;
  }
  if (initial >= 'a' && initial <= 'z') initial -= 'a' - 'A';
  utf8AppendCodepoint(initial, out);
}

void LibraryListActivity::formatAuthorHeading(const std::string& author, std::string& out) const {
  out = author.empty() ? std::string(tr(STR_LIBRARY_UNKNOWN_AUTHOR)) : author;
  if (author.empty()) return;
  const size_t lastSpace = out.find_last_of(' ');
  if (lastSpace != std::string::npos && lastSpace + 1 < out.size()) {
    out = out.substr(lastSpace + 1) + ", " + out.substr(0, lastSpace);
  }
}

void LibraryListActivity::buildHeader(UiScreen& screen) {
  CatalogHeaderButton search;
  CatalogHeaderButton rebuild;
  if (!degraded) {
    search = {fui::bitmapFromIcon(icon_search_32), ACTION_SEARCH};
    // Button boards reach rebuild through the row options menu.
    if (mappedInput.hasTouch()) {
      if (folderView() || genreView())
        rebuild = {fui::bitmapFromIcon(icon_refresh_cw_32), ACTION_REBUILD};
      else
        rebuild = {fui::bitmapFromIcon(icon_checkbox_on_32), ACTION_FILTER};
    }
  }
  catalogScreenHeader(screen, renderer, headerTitle(), search, rebuild, ACTION_BACK);
}

void LibraryListActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  // The position readout owns the line above the hints; rows must not overlap
  // it.
  constexpr int READOUT_GAP = 4;  // the list's fold sits just above the readout's line box
  const int16_t readoutReserved = static_cast<int16_t>(renderer.getLineHeight(SMALL_FONT_ID) + READOUT_GAP);
  const Rect area = UITheme::getContentArea(renderer);
  const auto bottomInset = static_cast<int16_t>(renderer.getScreenHeight() - area.y - area.height);
  buildHeader(screen);
  screen.setContentMarginFromScreen(
      fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight), 0,
                  static_cast<int16_t>(bottomInset + metrics.buttonHintsHeight + readoutReserved), 0});

  if (!degraded) buildTabBar(screen);
  if (bookRowCount() == 0) {
    const char* message = tr(STR_LIBRARY_NO_RESULTS);
    if (folderView()) {
      message = tr(STR_NO_FILES_FOUND);
    } else if (filterFailed) {
      message = tr(STR_LIBRARY_SEARCH_UNAVAILABLE);
    } else if (openedOnly() && index.bookCount() > 0) {
      message = tr(STR_LIBRARY_NO_OPENED);
    } else if (!filtering()) {
      message = tr(STR_LIBRARY_EMPTY);
    }
    screen.centeredText(message);
    return;
  }
  buildRows(screen);
}

// "12/69 books" at the bottom right: which book is selected, out of how many.
//
// NOT a page count. How many rows fit varies with the view (author headings
// consume band height), so a page total grows and shrinks as you scroll. The
// book position is stable by construction, and it answers the question the
// reader actually has: how far in am I, and how much is left.
void LibraryListActivity::drawPositionReadout() const {
  const int count = listCount();
  if (count <= 0) return;

  char buf[32];
  const char* positionFormat = groupsCollapsed ? tr(STR_LIBRARY_GROUP_POSITION) : tr(STR_LIBRARY_POSITION);
  if (folderView()) {
    // Rows mix folders and books, so no "books" unit. "+" marks a capped list.
    snprintf(buf, sizeof(buf), "%d/%d%s", selectedEntry() + 1, count, folderTruncated ? "+" : "");
  } else {
    snprintf(buf, sizeof(buf), positionFormat, selectedEntry() + 1, count);
  }
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int width = renderer.getTextWidth(SMALL_FONT_ID, buf);
  // Bottom-right of the viewable area, clear of the bezel and rounded corner.
  const Rect area = UITheme::getContentArea(renderer);
  const int right = std::max(renderer.getScreenWidth() - area.x - area.width, bottomCornerClearance());
  const int x = renderer.getScreenWidth() - right - width - SIDE_PADDING;
  const int y = area.y + area.height - metrics.buttonHintsHeight - renderer.getLineHeight(SMALL_FONT_ID);
  renderer.drawText(SMALL_FONT_ID, x, y, buf, true);
}

bool LibraryListActivity::hudTabs() const { return SETTINGS.uiTheme == CrossPointSettings::UI_THEME::HALO; }

const char* LibraryListActivity::headerTitle() const {
  if (!headerSearchTitle.empty()) return headerSearchTitle.c_str();
  if (genreView() && selectedGenre >= 0 && selectedGenre < static_cast<int>(genreNames.size()))
    return genreNames[selectedGenre].c_str();
  if (folderView() && !folderTitle.empty()) return folderTitle.c_str();
  if (!degraded && SETTINGS.uiTheme == CrossPointSettings::UI_THEME::HALO) return "Kho dữ liệu";
  return degraded ? tr(STR_LIBRARY_TITLE_UNSORTED) : tr(STR_LIBRARY);
}

void LibraryListActivity::drawHoldHelp() const {
  if (mappedInput.hasTouch() || groupsCollapsed) return;
  const char* help = nullptr;
  if (genreView()) {
    // No delete-by-hold on metadata genre rows
  } else if (folderView()) {
    if (!tabsFocused() && listCount() > 0 && !isFolderRow(selectedEntry())) help = tr(STR_HOLD_OPEN_TO_DELETE);
  } else if (tabsFocused() && !degraded)
    help = tr(STR_LIBRARY_HOLD_SORT);
  else if (!tabsFocused() && isRecentSort(sortOrder) && listCount() > 0)
    help = tr(STR_LIBRARY_HOLD_OPTIONS);  // recent rows: hold opens the row menu
  else if (!tabsFocused() && deleteEligible() && listCount() > 0)
    help = tr(STR_HOLD_OPEN_TO_DELETE);
  else if (!tabsFocused() && groupable())
    help = tr(STR_LIBRARY_HOLD_GROUPS);
  if (!help) return;

  const auto& metrics = UITheme::getInstance().getMetrics();
  const int lineHeight = renderer.getLineHeight(SMALL_FONT_ID);
  const Rect area = UITheme::getContentArea(renderer);
  const int left = std::max(area.x, bottomCornerClearance());
  const int y = area.y + area.height - metrics.buttonHintsHeight - lineHeight;
  GUI.drawHelpText(renderer,
                   Rect{left + SIDE_PADDING, y, renderer.getScreenWidth() / 2 - left - SIDE_PADDING, lineHeight}, help);
}

// OptionPopup is a self-contained modal: it owns the whole frame (hints
// included) whenever it is up, mirroring the FileBrowser pattern.
void LibraryListActivity::render(RenderLock&& lock) {
  if (optionPopup.processRender(renderer, mappedInput)) return;
  UiTabListActivity::render(std::move(lock));
}

void LibraryListActivity::drawFooter() {
  if (SETTINGS.uiTheme == CrossPointSettings::UI_THEME::HALO) {
    const auto& m = UITheme::getInstance().getMetrics();
    x4halo::frameChamfer(renderer, 2, m.topPadding + 1, renderer.getScreenWidth() - 4, m.headerHeight - 2, 14, 2);
    const int total = listCount();
    if (total > 0 && mappedInput.hasTouch()) {
      const Rect area = UITheme::getContentArea(renderer);
      const int by = area.y + area.height - m.buttonHintsHeight - renderer.getLineHeight(SMALL_FONT_ID);
      const int reserve = renderer.getTextWidth(SMALL_FONT_ID, "0000/0000 books") + 2 * SIDE_PADDING;
      const int barW = renderer.getScreenWidth() - SIDE_PADDING - reserve;
      if (barW > 60) {
        x4halo::segmentBar(renderer, SIDE_PADDING, by + 2, barW, 10, 12, (selectedEntry() + 1) * 12 / total);
      }
    }
  }
  drawPositionReadout();
  drawHoldHelp();

  const bool backGoesHome = tabsFocused() && !groupsCollapsed && !filtering() && !(folderView() && folderPath != "/") &&
                            !(genreView() && selectedGenre >= 0);
  const char* backLabel = backGoesHome ? tr(STR_HOME) : tr(STR_BACK);
  const char* confirmLabel = groupsCollapsed ? tr(STR_SELECT) : tr(STR_OPEN);
  const bool canSearch = tabsFocused() && !degraded;
  const auto labels = mappedInput.mapLabels(backLabel, tabsFocused() ? tr(STR_TOGGLE) : confirmLabel,
                                            canSearch ? tr(STR_SEARCH) : tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
}
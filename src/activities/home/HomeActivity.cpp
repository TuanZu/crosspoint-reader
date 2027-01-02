#include "HomeActivity.h"

#include <Arduino.h>
#include <Bitmap.h>
#include <CoverToBmpConverter.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <I18n.h>
#include <LibraryBuilder.h>
#include <LibraryIndexFile.h>
#include <Memory.h>
#include <Txt.h>
#include <Utf8.h>
#include <WiFi.h>
#include <Xtc.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "HapticFeedback.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "RecentBooksStore.h"
#include "WifiCredentialStore.h"
#include "components/UITheme.h"
#include "components/icons/book.h"
#include "custom/x4pro_halo.h"
#include "custom/x4pro_runtime.h"
#include "custom/x4pro_study.h"
#include "fontIds.h"
#include "network/HttpDownloader.h"
#include "util/BookProgress.h"

// Hide system/metadata .txt files from Home recents and cover grid.
static bool isSystemHiddenTxtHome(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
  for (char& c : name) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return name == "notice.txt" || name == "crash_report.txt" || name == "my clippings.txt" || name == "license.txt" ||
         name == "readme.txt";
}

namespace {
// Dashboard positions shared by drawing, touch, button focus and cover loading. Hiding the
// suggestions gives their room to the "now reading" card and moves the shelf down.
struct ZenixHomeLayout {
  int heroH, covW, covH, recY;
};
ZenixHomeLayout zenixHomeLayout() {
  X4ProRuntime::loadConfigs();
  if (X4ProRuntime::state().homeSuggest) return {236, 144, 216, 340};
  return {340, 200, 300, 484};
}
}  // namespace

int HomeActivity::getMenuItemCount() const {
  int count = 4;  // File Browser, Library, File transfer, Settings
  if (!recentBooks.empty()) {
    count += recentBooks.size();
  }
  if (slotItem() != HomeMenuItem::NONE) {
    count++;
  }
  return count;
}

void HomeActivity::loadRecentBooks(int maxBooks) {
  recentBooks.clear();
  const auto& books = RECENT_BOOKS.getBooks();
  recentBooks.reserve(coverGridUi ? maxBooks : std::min(static_cast<int>(books.size()), maxBooks));

  for (const RecentBook& book : books) {
    // Limit to maximum number of recent books
    if (recentBooks.size() >= maxBooks) {
      break;
    }

    // Skip if file no longer exists
    if (RecentBooksStore::isMissing(book)) {
      continue;
    }

    // Keep the current file on its card; other recents follow Library eligibility.
    if (isSystemHiddenTxtHome(book.path) || (!recentBooks.empty() && !library::isLibraryBookFile(book.path))) continue;

    recentBooks.push_back(book);
  }
}

void HomeActivity::fillCoverGridFromLibrary() {
  if (recentBooks.size() >= CoverGridHomeUi::MAX_BOOKS) return;
  // Keep the index and record together off the task stack; reuse for every row.
  struct LibraryReader {
    library::LibraryIndexFile index;
    library::ClixRecord record;
  };
  auto reader = makeUniqueNoThrow<LibraryReader>();
  if (!reader) {
    LOG_ERR("HOME", "OOM: library index");
    return;
  }
  auto& index = reader->index;
  auto& record = reader->record;
  if (!index.open(library::libraryIndexPath())) {
    index.close();
    GUI.drawPopup(renderer, tr(STR_LIBRARY_REBUILDING));
    library::BuildStats stats;
    if (!library::buildLibraryIndex("/", stats, SETTINGS.libraryUseMetadata != 0) ||
        !index.open(library::libraryIndexPath())) {
      LOG_ERR("HOME", "Cannot populate cover grid from library");
      return;
    }
  }
  for (uint16_t row = 0; row < index.bookCount() && recentBooks.size() < CoverGridHomeUi::MAX_BOOKS; ++row) {
    RecentBook book;
    if (!index.readRecord(index.ordinalForRow(library::SortOrder::RecentDesc, row), record) ||
        !index.readPath(record, book.path) || isSystemHiddenTxtHome(book.path))
      continue;
    if (std::any_of(recentBooks.begin(), recentBooks.end(),
                    [&](const RecentBook& existing) { return existing.path == book.path; }) ||
        RecentBooksStore::isMissing(book))
      continue;
    if (!index.readTitle(record, book.title) && !index.readName(record, book.title)) continue;
    index.readAuthor(record, book.author);
    if (index.ioFailed()) break;
    recentBooks.push_back(std::move(book));
  }
}

// Books whose cover could not be made this boot; not tried again on every
// return to Home.
static std::vector<std::string> gridCoverFailures;

static bool gridCoverFailed(const std::string& path) {
  return std::find(gridCoverFailures.begin(), gridCoverFailures.end(), path) != gridCoverFailures.end();
}

void HomeActivity::resolveGridCoverPaths() {
  for (auto& book : recentBooks) {
    if (gridCoverFailed(book.path)) {
      book.coverBmpPath.clear();
      continue;
    }
    if (!book.coverBmpPath.empty()) continue;
    // Constructors only derive cache paths; no metadata parsing or image generation.
    // Keep these large objects off the task stack and release each before the next book.
    if (FsHelpers::hasReflowableBookExtension(book.path)) {
      auto epub = makeUniqueNoThrow<Epub>(book.path, "/.crosspoint");
      if (!epub) {
        LOG_ERR("HOME", "OOM: EPUB thumbnail path");
        continue;
      }
      book.coverBmpPath = epub->getThumbBmpPath();
    } else if (FsHelpers::hasXtcExtension(book.path)) {
      auto xtc = makeUniqueNoThrow<Xtc>(book.path, "/.crosspoint");
      if (!xtc) {
        LOG_ERR("HOME", "OOM: XTC thumbnail path");
        continue;
      }
      book.coverBmpPath = xtc->getThumbBmpPath();
    }
  }
}

void HomeActivity::loadGridCover(RecentBook& book, int height, bool& showingLoading, Rect& popupRect) {
  const std::string sizeKey = book.path + "#" + std::to_string(height);
  if (gridCoverFailed(book.path) || gridCoverFailed(sizeKey)) {
    book.coverBmpPath.clear();
    return;
  }
  if (!book.coverBmpPath.empty() && Storage.exists(UITheme::getCoverThumbPath(book.coverBmpPath, height).c_str()))
    return;

  const auto showLoadingOnce = [&] {
    if (showingLoading) return;
    showingLoading = true;
    popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
    GUI.fillPopupProgress(renderer, popupRect, 0);
  };

  // Only one parser lives at a time; EPUB/XTC objects exceed the stack budget.
  if (FsHelpers::hasReflowableBookExtension(book.path)) {
    auto epub = makeUniqueNoThrow<Epub>(book.path, "/.crosspoint");
    if (!epub) {
      LOG_ERR("HOME", "OOM: cover EPUB");
      return;
    }
    book.coverBmpPath = epub->getThumbBmpPath();
    const auto thumbPath = epub->getThumbBmpPath(height);
    if (Storage.exists(thumbPath.c_str())) return;

    const bool isTextBook = Txt::isTxtOrMd(book.path);
    const auto companionCover = isTextBook ? Txt::findCompanionCoverImage(book.path) : std::string();
    if (isTextBook && companionCover.empty()) {
      gridCoverFailures.push_back(book.path);
      book.coverBmpPath.clear();
      return;
    }

    showLoadingOnce();
    if (isTextBook) {
      epub->setupCacheDir();
      if (CoverToBmpConverter::coverFileToBmpFile(companionCover, thumbPath, height)) return;
    } else if (epub->generateThumbBmpFromSource(height)) {
      return;
    }
  } else if (FsHelpers::hasXtcExtension(book.path)) {
    auto xtc = makeUniqueNoThrow<Xtc>(book.path, "/.crosspoint");
    if (!xtc) {
      LOG_ERR("HOME", "OOM: cover XTC");
      return;
    }
    book.coverBmpPath = xtc->getThumbBmpPath();
    if (Storage.exists(xtc->getThumbBmpPath(height).c_str())) return;
    if (xtc->load()) {
      showLoadingOnce();
      if (xtc->generateThumbBmp(height)) return;
    }
  }
  gridCoverFailures.push_back(sizeKey);
  book.coverBmpPath.clear();
}

bool HomeActivity::loadRecentCovers(int coverHeight) {
  recentsLoading = true;
  bool gridChanged = false;
  bool showingLoading = false;
  Rect popupRect;

  int progress = 0;
  for (RecentBook& book : recentBooks) {
    // The cover grid shares one slot size; generating at any other height
    // would rescale the dithered thumb at draw time and alias badly.
    const int thumbHeight = coverGridUi ? coverGridUi->thumbHeightFor() : coverHeight;
    if (coverGridUi) {
      const bool hadPath = !book.coverBmpPath.empty();
      loadGridCover(book, thumbHeight, showingLoading, popupRect);
      gridChanged = gridChanged || showingLoading || hadPath != !book.coverBmpPath.empty();
      ++progress;
      if (showingLoading) GUI.fillPopupProgress(renderer, popupRect, progress * 100 / recentBooks.size());
      continue;
    }
    if (!book.coverBmpPath.empty() && !gridCoverFailed(book.path)) {
      std::string coverPath = UITheme::getCoverThumbPath(book.coverBmpPath, thumbHeight);
      if (!Storage.exists(coverPath.c_str())) {
        // If epub/txt/md, try to load the metadata for title/author and cover
        if (FsHelpers::hasReflowableBookExtension(book.path)) {
          Epub epub(book.path, "/.crosspoint");
          // Skip loading css since we only need metadata here
          const bool cacheLoaded = epub.load(false, true);

          // Try to generate thumbnail image for Continue Reading card
          if (!showingLoading) {
            showingLoading = true;
            popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
          }
          GUI.fillPopupProgress(renderer, popupRect, 10 + progress * (90 / recentBooks.size()));
          // Without a book cache (e.g. after "Delete Book Cache") there is no cached metadata,
          // so read the cover location straight from the EPUB.
          bool success =
              cacheLoaded ? epub.generateThumbBmp(thumbHeight) : epub.generateThumbBmpFromSource(thumbHeight);
          // A cache moved from older firmware leaves the stored path stale.
          book.coverBmpPath = success ? epub.getThumbBmpPath() : "";
          if (!success) gridCoverFailures.push_back(book.path);
          RECENT_BOOKS.updateBook(book.path, book.title, book.author, book.coverBmpPath);
          coverRendered = false;
          requestUpdate();
        } else if (FsHelpers::hasXtcExtension(book.path)) {
          // Handle XTC file
          Xtc xtc(book.path, "/.crosspoint");
          if (xtc.load()) {
            // Try to generate thumbnail image for Continue Reading card
            if (!showingLoading) {
              showingLoading = true;
              popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
            }
            GUI.fillPopupProgress(renderer, popupRect, 10 + progress * (90 / recentBooks.size()));
            bool success = xtc.generateThumbBmp(thumbHeight);
            if (!success) {
              gridCoverFailures.push_back(book.path);
              RECENT_BOOKS.updateBook(book.path, book.title, book.author, "");
              book.coverBmpPath = "";
            }
            coverRendered = false;
            requestUpdate();
          }
        }
      }
    }
    progress++;
  }

  recentsLoaded = true;
  recentsLoading = false;
  return gridChanged;
}

static bool isHaloTheme() { return SETTINGS.uiTheme == CrossPointSettings::UI_THEME::HALO; }
static bool isDashTheme() { return SETTINGS.uiTheme == CrossPointSettings::UI_THEME::DASHBOARD; }

// Halo home: artwork, mission card, shield bar (daily goal), then the menu.
static constexpr int kHaloHeaderH = 54, kHaloHeroH = 396;
static constexpr int kHaloCardY = 342, kHaloCardH = 102;
static constexpr int kHaloShieldY = 450, kHaloShieldH = 54;
static constexpr int kHaloMenuY = 506, kHaloRowH = 50;

// "Bảng đọc" layout: big cover on the left, reading figures on the right.
static constexpr int kDashCoverX = 16, kDashCoverY = 60, kDashCoverW = 300, kDashCoverH = 450;
static constexpr int kDashBtnY = 646, kDashBtnH = 52;

static bool gZenixRecentPopup = false;  // Halo "Gần đây" popup
static int gZenixPopupProgress[4] = {-1, -1, -1, -1};
static int gZenixMinutesLeft = -1;  // hero card estimate, -1 = not known yet

static bool gZenixFavShelfDirty = true;
static std::vector<RecentBook> gZenixFavShelfCache;
static bool gZenixPickCacheDirty = true;
static std::string gZenixPickCacheCurPath;
static uint32_t gZenixPickCacheDayKey = 0;
static uint32_t gZenixPickCacheSalt = 0xFFFFFFFFu;
struct ZenixPickCacheItem {
  bool ok = false;
  std::string path;
  std::string title;
  std::string author;
  std::string genre;
  std::string coverBmpPath;
};
static ZenixPickCacheItem gZenixPickCache[2];
static inline void invalidateZenixFavShelf() {
  gZenixFavShelfDirty = true;
  gZenixFavShelfCache.clear();
}

void HomeActivity::onEnter() {
  gZenixFavShelfDirty = true;
  gZenixPickCacheDirty = true;
  Activity::onEnter();
  static bool sWakeLogged = false;
  if (!sWakeLogged) {
    sWakeLogged = true;
    X4ProRuntime::logBatteryEvent(powerManager.getBatteryPercentage(), "WAKE");
  }

  hasOpdsServers = OPDS_STORE.hasServers();
  // Plugin System is the global opt-in. Once enabled, expose the Plugins entry
  // even when no SD plugins are installed yet so Plugin Hub can be installed
  // from inside the Plugins screen (or users can sideload plugins manually).
  hasPlugins = SETTINGS.pluginsEnabled != 0;

  const auto& metrics = UITheme::getInstance().getMetrics();
  if (UITheme::getInstance().hasCoverGridHome()) {
    // Screen-lifetime interaction tables and component properties exceed the stack budget.
    coverGridUi = makeUniqueNoThrow<CoverGridHomeUi>(renderer);
    if (!coverGridUi) LOG_ERR("HOME", "OOM: cover grid UI; using standard home");
  }
  const bool isZenixTheme = SETTINGS.usesZenixHome();
  loadRecentBooks((coverGridUi || isZenixTheme) ? CoverGridHomeUi::MAX_BOOKS : metrics.homeRecentBooksCount);
  hasContinueReading = !recentBooks.empty();
  if (coverGridUi || isZenixTheme) {
    fillCoverGridFromLibrary();
    resolveGridCoverPaths();
  }
  if (coverGridUi) {
    const HomeMenuItem slot = slotItem();
    coverGridUi->begin(recentBooks,
                       slot == HomeMenuItem::PLUGINS        ? CoverGridHomeUi::SlotTab::PLUGINS
                       : slot == HomeMenuItem::OPDS_BROWSER ? CoverGridHomeUi::SlotTab::OPDS
                                                            : CoverGridHomeUi::SlotTab::NONE,
                       hasContinueReading);
  } else if (hasContinueReading &&
             (SETTINGS.uiTheme == CrossPointSettings::LYRA || SETTINGS.uiTheme == CrossPointSettings::COVER_GRID)) {
    continueReadingProgress = loadBookProgress(recentBooks.front().path);
  }

  const auto base = static_cast<int>(recentBooks.size());
  selectorIndex = initialMenuItem == HomeMenuItem::NONE ? 0 : base + menuItemToIndex(initialMenuItem, slotItem());

  X4ProRuntime::loadConfigs();
  X4ProRuntime::loadStats();
  X4ProRuntime::flushStats();  // back from the reader: save the pages not yet written
  if (hasContinueReading && continueReadingProgress < 0 && !recentBooks.empty()) {
    continueReadingProgress = loadBookProgress(recentBooks.front().path);
  }
  if (!coverGridUi && SETTINGS.usesZenixHome()) {
    resolveGridCoverPaths();
  }
  zenixView = ZenixView::Dashboard;
  zenixMoreOpen = false;
  gZenixRecentPopup = false;
  gZenixMinutesLeft = (isZenixTheme && hasContinueReading && !recentBooks.empty())
                          ? X4ProRuntime::estimateMinutesLeft(recentBooks.front().path, continueReadingProgress)
                          : -1;

  // Trigger first update
  requestUpdate();
}

// Only one HomeActivity exists; it is remembered so these helpers need no header change
static HomeActivity* gZenixHome = nullptr;
static GfxRenderer* gZenixGfx = nullptr;

// Weather Wi-Fi state (declared before HomeActivity::onExit())
static bool gZenixWxConnecting = false;
static uint32_t gZenixWxStartMs = 0;
static std::optional<HalPowerManager::Lock> gZenixWxPowerLock;  // full CPU clock while the radio is up

static void stopZenixWeatherWifi() {
  WiFi.disconnect(false);
  delay(30);
  WiFi.mode(WIFI_OFF);
  gZenixWxConnecting = false;
  gZenixWxPowerLock.reset();
}

void HomeActivity::onExit() {
  if (gZenixWxConnecting) stopZenixWeatherWifi();
  gZenixHome = nullptr;
  gZenixGfx = nullptr;
  Activity::onExit();

  coverGridUi.reset();

  // Free the stored cover buffer if any
  freeCoverBuffer();
}

bool HomeActivity::storeCoverBuffer() {
  // render() must have already set the cover rect; without it we'd be back to
  // cloning the whole framebuffer.
  if (coverRectW <= 0 || coverRectH <= 0) return false;
  freeCoverBuffer();
  const size_t needed = renderer.getRegionByteSize(coverRectX, coverRectY, coverRectW, coverRectH);
  if (needed == 0) return false;
  coverBuffer = static_cast<uint8_t*>(malloc(needed));
  if (!coverBuffer) {
    LOG_ERR("HOME", "OOM: cover buffer (%u bytes)", (unsigned)needed);
    return false;
  }
  coverBufferSize = needed;
  coverBufferInverted = display.isInverted();
  if (!renderer.copyRegionToBuffer(coverRectX, coverRectY, coverRectW, coverRectH, coverBuffer, coverBufferSize)) {
    free(coverBuffer);
    coverBuffer = nullptr;
    coverBufferSize = 0;
    return false;
  }
  return true;
}

bool HomeActivity::restoreCoverBuffer() {
  if (!coverBuffer || coverRectW <= 0 || coverRectH <= 0) return false;
  return renderer.copyBufferToRegion(coverRectX, coverRectY, coverRectW, coverRectH, coverBuffer, coverBufferSize);
}

void HomeActivity::freeCoverBuffer() {
  if (coverBuffer) {
    free(coverBuffer);
    coverBuffer = nullptr;
  }
  coverBufferSize = 0;
  coverBufferStored = false;
}

// Forward declarations & early statics for Zenix Home loop/render
static bool gZenixDictHistOpen = false;
namespace {
extern std::string gZenixPickPath[2];
extern std::string gZenixPickTitle[2];
extern uint32_t gZenixPickSalt;
static void drawZenixHeartToggle(const GfxRenderer& renderer, const int x, const int y, const bool filled);
}  // namespace

// Zenix long-press book action card state (zero HomeActivity.h change)
static bool gZenixBookMenuOpen = false;
static std::string gZenixBookMenuPath;
static std::string gZenixBookMenuTitle;
static int gZenixBookMenuX = 16;
static int gZenixBookMenuY = 180;
static bool gZenixRestoreArmed = false;  // destructive actions need two taps
static bool gZenixClearArmed = false;

// Physical-button focus: render() lists what can be activated, loop() moves through the list
struct ZenixTarget {
  int16_t x, y, w, h;
};
static ZenixTarget gZenixTargets[16];
static int gZenixTargetCount = 0;
static int gZenixQuizFocus = -1;      // quiz option highlighted by the side buttons
static int gZenixVocabFocus = -1;     // Vocab screen: 0-4 buttons, 5-8 bottom tabs
static int gZenixTargetMode = -1;     // 0 dashboard, 1 "Thêm" popup, 2 book menu, -1 none
static int gZenixFocus = -1;          // -1 = nothing highlighted
static bool gZenixClockTick = false;  // next render is only the clock changing

// Weather update: the Wi-Fi wait runs across loop() calls so it can be cancelled
static bool fetchOpenMeteoWeatherOnline(std::string& statusOut);
// Minute currently shown by the Dashboard clock (epoch / 60)
static time_t gZenixShownMinute = 0;
static std::string gZenixToast;
static uint32_t gZenixToastUntilMs = 0;
static int gZenixListPage = 0;  // page of the Recent / Favorites view
static int gHaloStatsPage = 0;  // Halo Records: 0 = service record, 1 = medals

static void drawZenixPanel(const GfxRenderer& renderer, const int x, const int y, const int w, const int h) {
  if (SETTINGS.uiTheme == CrossPointSettings::UI_THEME::HALO) {
    x4halo::fillChamfer(renderer, x + 4, y + 4, w, h, 16);
    x4halo::fillChamfer(renderer, x, y, w, h, 16, false);
    x4halo::frameChamfer(renderer, x, y, w, h, 16, 3);
    return;
  }
  renderer.fillRoundedRect(x + 3, y + 3, w, h, 14, Color::Black);
  renderer.fillRoundedRect(x, y, w, h, 14, Color::White);
  renderer.drawRoundedRect(x, y, w, h, 2, 14, true);
}

static void showZenixToast(const char* text, const uint32_t ms) {
  gZenixToast = text;
  gZenixToastUntilMs = millis() + ms;
  if (gZenixHome) gZenixHome->requestUpdate();
}

// The download itself still blocks, so say so on screen first
static void finishZenixWeather(const bool ownsWifi) {
  std::string msg;
  bool ok = false;
  if (!gZenixGfx) {
    if (ownsWifi) stopZenixWeatherWifi();
    return;
  }
  {
    RenderLock lock;
    GfxRenderer& r = *gZenixGfx;
    const int w = r.getScreenWidth(), h = r.getScreenHeight();
    if (isHaloTheme())
      x4halo::fillChamfer(r, 24, h - 128, w - 48, 42, 10);
    else
      r.fillRoundedRect(24, h - 128, w - 48, 42, 10, Color::Black);
    r.drawCenteredText(UI_10_FONT_ID, h - 120, "Đang tải thời tiết...", false);
    r.displayBuffer(HalDisplay::FAST_REFRESH);
    HalPowerManager::Lock powerLock;
    ok = fetchOpenMeteoWeatherOnline(msg);
    if (ownsWifi) stopZenixWeatherWifi();
  }
  showZenixToast(!msg.empty() ? msg.c_str() : (ok ? "Đã cập nhật thời tiết" : "Cập nhật thất bại (kiểm tra Wi-Fi)"),
                 4000);
}

static void startZenixWeather() {
  if (gZenixWxConnecting) return;
  if (powerManager.getBatteryPercentage() < 20) {
    showZenixToast("Pin dưới 20%, tạm hoãn cập nhật thời tiết", 4000);
    return;
  }
  if (WiFi.status() == WL_CONNECTED) {
    finishZenixWeather(false);
    return;
  }
  WIFI_STORE.loadFromFile();
  const auto last = WIFI_STORE.getLastConnectedSsid();
  auto cred = last.empty() ? std::nullopt : WIFI_STORE.findCredential(last);
  if (!cred) cred = WIFI_STORE.getCredentialAt(0);
  if (!cred) {
    showZenixToast("Chưa lưu Wi-Fi nào, hãy kết nối 1 lần trong Cài đặt", 4000);
    return;
  }
  gZenixWxPowerLock.emplace();
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
  gZenixWxStartMs = millis();
  gZenixWxConnecting = true;
  showZenixToast("Đang kết nối Wi-Fi... chạm vào đây để hủy", 13000);
}

static std::vector<RecentBook> buildZenixList(bool favOnly);

// Favorites shelf on Home: first 4 of ALL favorites, not only the loaded recents
static std::vector<RecentBook> buildZenixFavShelf() {
  if (!gZenixFavShelfDirty) return gZenixFavShelfCache;
  auto favs = buildZenixList(true);
  if (favs.size() > 4) favs.resize(4);
  for (auto& book : favs) {
    if (!book.coverBmpPath.empty()) continue;
    if (FsHelpers::hasReflowableBookExtension(book.path)) {
      auto epub = makeUniqueNoThrow<Epub>(book.path, "/.crosspoint");
      if (epub) book.coverBmpPath = epub->getThumbBmpPath();
    } else if (FsHelpers::hasXtcExtension(book.path)) {
      auto xtc = makeUniqueNoThrow<Xtc>(book.path, "/.crosspoint");
      if (xtc) book.coverBmpPath = xtc->getThumbBmpPath();
    }
  }
  gZenixFavShelfCache = favs;
  gZenixFavShelfDirty = false;
  return gZenixFavShelfCache;
}

namespace {
struct HaloPopupLayout {
  int x, y, w, h, tabY, tabW, coverY, closeY;
  int coverX(const size_t i) const { return x + (w - 4 * 104 - 3 * 8) / 2 + static_cast<int>(i) * 112; }
};

// Anchored to the bottom edge, like the "Thêm" popup
HaloPopupLayout haloPopupLayout(const int screenW, const int screenH) {
  HaloPopupLayout p{};
  p.x = 8;
  p.w = screenW - 16;
  p.h = 312;
  p.y = screenH - p.h - 12;
  p.tabY = p.y + 14;
  p.tabW = 118;
  p.coverY = p.tabY + 50;
  p.closeY = p.y + p.h - 56;
  return p;
}

int haloPopupCoverAt(const int screenW, const int screenH, const int tx, const int ty) {
  const HaloPopupLayout p = haloPopupLayout(screenW, screenH);
  if (ty < p.coverY || ty >= p.coverY + 176) return -1;
  for (int i = 0; i < 4; ++i) {
    if (tx >= p.coverX(i) && tx < p.coverX(i) + 104) return i;
  }
  return -1;
}
}  // namespace

void HomeActivity::loop() {
  gZenixHome = this;
  gZenixGfx = &renderer;
  if (SETTINGS.usesZenixHome() && renderer.getScreenWidth() <= renderer.getScreenHeight()) {
    // ActivityManager skips the Home key on Home, so the Zenix sub-views
    // (Vocab, Stats, ...) and popups must handle it here.
    if (mappedInput.wasHomeGesture()) {
      if (zenixView != ZenixView::Dashboard || zenixMoreOpen || gZenixRecentPopup || gZenixDictHistOpen ||
          gZenixBookMenuOpen) {
        zenixView = ZenixView::Dashboard;
        zenixMoreOpen = false;
        gZenixRecentPopup = false;
        gZenixDictHistOpen = false;
        gZenixBookMenuOpen = false;
        gZenixToast.clear();
        requestUpdate();
      }
      return;
    }
    if (gZenixWxConnecting) {
      int cx = 0, cy = 0;
      const int sh = renderer.getScreenHeight();
      // Cancel with Back, or by tapping the message itself
      const bool tappedToast = mappedInput.wasScreenTapped(cx, cy) && cy >= sh - 128 && cy < sh - 62;
      if (tappedToast || mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        stopZenixWeatherWifi();
        gZenixToast = "Đã hủy cập nhật thời tiết";
        gZenixToastUntilMs = millis() + 2500;
        requestUpdate();
        return;
      }
      if (WiFi.status() == WL_CONNECTED) {
        finishZenixWeather(true);
        return;
      }
      if (millis() - gZenixWxStartMs >= 12000) {
        stopZenixWeatherWifi();
        gZenixToast = "Không kết nối được Wi-Fi đã lưu";
        gZenixToastUntilMs = millis() + 4000;
        requestUpdate();
      }
    }
    X4ProRuntime::tickPomodoro(millis());
    if (const uint8_t notice = X4ProRuntime::pomodoroNotice()) {
      X4ProRuntime::pomodoroNotice() = 0;
      gZenixToast = notice == 1 ? "Hết giờ tập trung - nghỉ 5 phút" : "Hết giờ nghỉ - đọc tiếp nhé";
      gZenixToastUntilMs = millis() + 60000;
      haptic_feedback::touchAction();
      requestUpdate();
    }
    // Remove an expired toast instead of leaving it on screen until the next tap
    if (!gZenixToast.empty() && millis() >= gZenixToastUntilMs) {
      gZenixToast.clear();
      requestUpdate();
    }
    // Repaint the Dashboard when the wall-clock minute changes
    if (zenixView == ZenixView::Dashboard && !zenixMoreOpen && !gZenixRecentPopup && !gZenixDictHistOpen &&
        !gZenixBookMenuOpen) {
      const time_t nowSec = X4ProRuntime::wallClockNow();
      if (X4ProRuntime::isRtcValid(nowSec) && nowSec / 60 != gZenixShownMinute) {
        gZenixShownMinute = nowSec / 60;
        gZenixClockTick = true;
        requestUpdate();
      }
    }
    int tx = 0, ty = 0;
    if (mappedInput.wasScreenLongPress(tx, ty)) {
      if (zenixView == ZenixView::Dashboard && !zenixMoreOpen && !gZenixDictHistOpen) {
        const int w = renderer.getScreenWidth();
        const int h = renderer.getScreenHeight();
        int targetIdx = -1;
        std::string favPath, favTitle;
        const ZenixHomeLayout lay = zenixHomeLayout();
        if (gZenixRecentPopup) {
          const int idx = haloPopupCoverAt(w, h, tx, ty);
          if (idx >= 0) {
            const auto shelf = zenixFavTab ? buildZenixFavShelf() : recentBooks;
            if (static_cast<size_t>(idx) < shelf.size()) {
              favPath = shelf[idx].path;
              favTitle = shelf[idx].title;
            }
          }
        } else if (isHaloTheme() || isDashTheme()) {
          const bool onBook = isHaloTheme() ? (ty >= kHaloCardY && ty < kHaloCardY + kHaloCardH)
                                            : (ty >= kDashCoverY && ty < kDashCoverY + kDashCoverH);
          if (onBook && hasContinueReading && !recentBooks.empty()) targetIdx = 0;
        } else if (ty >= 96 && ty < 96 + lay.heroH && hasContinueReading && !recentBooks.empty()) {
          targetIdx = 0;
        } else if (ty > lay.recY + 32 && ty <= lay.recY + 192) {
          const int idx = std::clamp((tx - 16) / ((w - 32) / 4), 0, 3);
          if (!zenixFavTab) {
            if (static_cast<size_t>(idx) < recentBooks.size()) targetIdx = idx;
          } else {
            const auto favs = buildZenixFavShelf();
            if (static_cast<size_t>(idx) < favs.size()) {
              favPath = favs[idx].path;
              favTitle = favs[idx].title;
            }
          }
        } else if (X4ProRuntime::state().homeSuggest && ty >= 572 && ty <= 737) {
          const int col = (tx < w / 2) ? 0 : 1;
          if (!gZenixPickPath[col].empty()) {
            favPath = gZenixPickPath[col];
            favTitle = gZenixPickTitle[col];
          }
        }
        if (targetIdx >= 0 && static_cast<size_t>(targetIdx) < recentBooks.size()) {
          favPath = recentBooks[targetIdx].path;
          favTitle = recentBooks[targetIdx].title;
        }
        if (!favPath.empty()) {
          haptic_feedback::touchAction();
          const int pw = 296, ph = 204;  // header 48 + 3 * 52
          gZenixBookMenuPath = favPath;
          gZenixBookMenuTitle = favTitle;
          gZenixBookMenuX = std::clamp(tx - pw / 2, 16, w - pw - 16);
          gZenixBookMenuY = std::clamp(ty - ph - 12, 96, h - ph - 72);
          gZenixBookMenuOpen = true;
          requestUpdate();
          return;
        }
      }
    }
    if (mappedInput.wasScreenTapped(tx, ty)) {
      gZenixFocus = -1;
      if (handleZenixTouch(tx, ty)) return;
    }
    if (handleZenixButtons()) return;
    return;
  }
  const int menuCount = getMenuItemCount();
  const auto& metrics = UITheme::getInstance().getMetrics();

  auto activateSelection = [this] {
    if (selectorIndex < recentBooks.size()) {
      onRecentBookSelected(recentBooks[selectorIndex].path);
      return;
    }
    const int menuIndex = selectorIndex - static_cast<int>(recentBooks.size());
    switch (indexToMenuItem(menuIndex, slotItem())) {
      case HomeMenuItem::FILE_BROWSER:
        onFileBrowserOpen();
        break;
      case HomeMenuItem::LIBRARY:
        onLibraryOpen();
        break;
      case HomeMenuItem::PLUGINS:
        onPluginsOpen();
        break;
      case HomeMenuItem::OPDS_BROWSER:
        onOpdsBrowserOpen();
        break;
      case HomeMenuItem::FILE_TRANSFER:
        onFileTransferOpen();
        break;
      case HomeMenuItem::SETTINGS_MENU:
        onSettingsOpen();
        break;
      default:
        break;
    }
  };

  // Cover grid home splits navigation by button group (see below); the flat
  // next/previous cycle is for the classic list home only.
  if (!coverGridUi) {
    buttonNavigator.onNext([this, menuCount] {
      selectorIndex = ButtonNavigator::nextIndex(selectorIndex, menuCount);
      requestUpdate();
    });

    buttonNavigator.onPrevious([this, menuCount] {
      selectorIndex = ButtonNavigator::previousIndex(selectorIndex, menuCount);
      requestUpdate();
    });
  }

  const auto swipe = mappedInput.wasSwipe();
  if (swipe == MappedInputManager::SwipeDir::Up) {
    selectorIndex = ButtonNavigator::nextIndex(selectorIndex, menuCount);
    requestUpdate();
    return;
  }
  if (swipe == MappedInputManager::SwipeDir::Down) {
    selectorIndex = ButtonNavigator::previousIndex(selectorIndex, menuCount);
    requestUpdate();
    return;
  }

  // Back is otherwise unused on the home menu: open the most recently read
  // book directly (recentBooks is most-recent-first and already pruned of
  // files missing from the SD card).
  if (mappedInput.wasReleased(MappedInputManager::Button::Back) && hasContinueReading && !recentBooks.empty()) {
    onRecentBookSelected(recentBooks[0].path);
    return;
  }

  if (coverGridUi) {
    const int touched = coverGridUi->selectedAction(mappedInput);
    if (touched >= 0 && touched < menuCount) {
      selectorIndex = touched;
      activateSelection();
      return;
    }
    if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      activateSelection();
      return;
    }
    // Side page buttons walk the covers, front Left/Right walk the tabs
    // (selectorIndex is flat: books first, then the tab items). A press while
    // selection sits in the other band jumps into this band first.
    const int bookCount = static_cast<int>(recentBooks.size());
    const auto cycleBand = [this](const int base, const int count, const int dir) {
      if (count <= 0) return;
      int idx = selectorIndex - base;
      if (idx < 0 || idx >= count) {
        idx = dir > 0 ? 0 : count - 1;
      } else {
        idx = (idx + count + dir) % count;
      }
      selectorIndex = base + idx;
      requestUpdate();
    };
    buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Up},
                                         [&cycleBand, bookCount] { cycleBand(0, bookCount, -1); });
    buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Down},
                                         [&cycleBand, bookCount] { cycleBand(0, bookCount, +1); });
    buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Left}, [this, &cycleBand] {
      const int bookCount = static_cast<int>(recentBooks.size());
      cycleBand(bookCount, getMenuItemCount() - bookCount, -1);
    });
    buttonNavigator.onPressAndContinuous({MappedInputManager::Button::Right}, [this, &cycleBand] {
      const int bookCount = static_cast<int>(recentBooks.size());
      cycleBand(bookCount, getMenuItemCount() - bookCount, +1);
    });
    return;
  }

  // Match the rendered cover grid, which lays tiles inside getContentArea()
  // (origin content.x + contentSidePadding, span content.width). Using
  // screen-relative getScreenWidth()/contentSidePadding here offset the touch
  // targets from the drawn covers by content.x on bezel-inset panels (EEGO A4).
  const Rect content = UITheme::getInstance().getContentArea(renderer);
  const int coverColumnCount = std::max(1, metrics.homeRecentBooksCount);
  const int recentCount = std::min(static_cast<int>(recentBooks.size()), coverColumnCount);
  const int coverColumnWidth = (content.width - 2 * metrics.contentSidePadding) / coverColumnCount;
  int touchedBook = -1;
  const auto coverTouch = mappedInput.colTouch(touchedBook, content.x + metrics.contentSidePadding, coverColumnWidth,
                                               recentCount, metrics.homeTopPadding,
                                               metrics.homeTopPadding + metrics.homeCoverTileHeight, coverColumnWidth);
  if (coverTouch != MappedInputManager::RowTouch::None) {
    // No touch-down highlight: repainting it cost a full panel refresh before
    // the tap's own. The tap selects and activates in one refresh.
    if (coverTouch != MappedInputManager::RowTouch::Down) {
      selectorIndex = touchedBook;
      haptic_feedback::touchAction();
      activateSelection();
    }
    return;
  }

  const int menuTop = metrics.homeTopPadding + metrics.homeCoverTileHeight + metrics.homeMenuTopOffset;
  const int renderedMenuCount =
      menuCount - (metrics.homeContinueReadingInMenu ? 0 : static_cast<int>(recentBooks.size()));
  int menuRow = -1;
  // Row height from the theme, not the metrics table: RoundedRaff draws
  // font-derived rows and the touch grid must match the visuals exactly.
  const int menuRowHeight = GUI.getMenuRowHeight(renderer);
  const auto menuTouch = mappedInput.rowTouch(menuRow, menuTop, menuRowHeight + metrics.menuSpacing, renderedMenuCount,
                                              0, INT32_MAX, menuRowHeight);
  if (menuTouch != MappedInputManager::RowTouch::None) {
    const int touchedIndex =
        metrics.homeContinueReadingInMenu ? menuRow : menuRow + static_cast<int>(recentBooks.size());
    if (menuTouch != MappedInputManager::RowTouch::Down) {  // no touch-down highlight, as above
      selectorIndex = touchedIndex;
      haptic_feedback::touchAction();
      activateSelection();
    }
    return;
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateSelection();
  }
}

static inline int zenixLineH(const GfxRenderer& renderer, const int fontId) {
  const int lh = renderer.getLineHeight(fontId);
  return lh > 0 ? lh : 18;
}

static inline std::string sanitizeZenixIpa(const std::string& raw) {
  // All 5 built-in Ubuntu fonts include the full IPA glyph set natively (since v118).
  return raw;
}

// A square or landscape cover would lose its sides if it filled a portrait frame. For those,
// returns the thumbnail height at which the whole cover fits the frame width; otherwise 0.
static int zenixWideFitHeight(const std::string& coverPath, const int w, const int h) {
  const std::string exact = UITheme::getCoverThumbPath(coverPath, h - 2);
  // Asked for every cover on every redraw: remember the answer instead of reopening the file.
  static std::unordered_map<std::string, int> cache;
  const std::string key = exact + '|' + std::to_string(w);
  const auto hit = cache.find(key);
  if (hit != cache.end()) return hit->second;
  if (!Storage.exists(exact.c_str())) return 0;
  HalFile f;
  if (!Storage.openFileForRead("HOME", exact.c_str(), f)) return 0;
  Bitmap bmp(f);
  int fitH = 0;
  // More than 15% wider than the frame counts as wide
  const bool parsed = bmp.parseHeaders() == BmpReaderError::Ok;
  if (parsed && bmp.getWidth() * 100 > (w - 2) * 115) {
    fitH = (w - 2) * bmp.getHeight() / bmp.getWidth();
  }
  f.close();
  if (parsed) {
    if (cache.size() >= 64) cache.clear();
    cache[key] = fitH;
  }
  return fitH;
}

// Tile order of the Arsenal grid; values are the action ids of the More menu.
static constexpr int kHaloArsenalBase = 11;  // tiles of the standard Armory
static constexpr int kHaloArsenalMax = 12;   // + Plugins / online catalogue when the home slot is in use
static constexpr int kHaloActionCount = 13;  // action ids 0..12; id 8 (suggestions) only exists in Zenix
static constexpr int kHaloTightOver = 12;    // more tiles than this would need slimmer tiles
static constexpr int kHaloArsenal[kHaloArsenalMax] = {10, 11, 0, 5, 1, 3, 2, 4, 7, 9, 6, 12};
static constexpr int kHaloTileH = 96, kHaloTileStep = 102, kHaloArsenalY = 66;

static Rect haloTileRect(const int screenW, const int i, const int count) {
  const int tw = (screenW - 40) / 2;
  const bool tight = count > kHaloTightOver;           // a seventh row needs slimmer tiles
  const bool wide = count % 2 == 1 && i == count - 1;  // an odd last tile takes the whole row
  return Rect{14 + (i % 2) * (tw + 12), kHaloArsenalY + 44 + (i / 2) * (tight ? 88 : kHaloTileStep),
              wide ? tw * 2 + 12 : tw, tight ? 82 : kHaloTileH};
}

static int gZenixRecentFocus = -1;

static void zFrame(const GfxRenderer& renderer, const int x, const int y, const int w, const int h, const int thick,
                   const int r, const bool ink) {
  if (isHaloTheme())
    x4halo::frameChamfer(renderer, x, y, w, h, std::min(r, 14), thick, ink);
  else
    renderer.drawRoundedRect(x, y, w, h, thick, r, ink);
}

static void zFill(const GfxRenderer& renderer, const int x, const int y, const int w, const int h, const int r,
                  const Color c) {
  if (isHaloTheme())
    x4halo::fillChamfer(renderer, x, y, w, h, std::min(r, 14), c == Color::Black);
  else
    renderer.fillRoundedRect(x, y, w, h, r, c);
}

// Black tab with white capitals that sits on a frame edge.
static void haloTag(const GfxRenderer& renderer, const int x, const int y, const char* tag) {
  x4halo::fillChamfer(renderer, x, y - 4, x4halo::textWidth(tag) + 24, 23, 5);
  x4halo::drawText(renderer, x + 12, y + 1, tag, false);
}

void HomeActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  // Content columns clear the bezel insets on rounded panels. The header
  // self-insets in drawHeader, so only the cover/menu need it here.
  const Rect content = UITheme::getInstance().getContentArea(renderer);

  renderer.clearScreen();
  if (SETTINGS.usesZenixHome() && pageWidth <= pageHeight) {
    if (zenixView == ZenixView::Stats) {
      renderZenixStats();
    } else if (zenixView == ZenixView::Vocab) {
      renderZenixVocab();
    } else if (zenixView == ZenixView::Flashcard) {
      renderZenixFlashcard();
    } else if (zenixView == ZenixView::RecentFav) {
      renderZenixRecentFav();
    } else if (zenixView == ZenixView::Quiz) {
      renderZenixQuiz();
    } else if (zenixView == ZenixView::Backup) {
      renderZenixBackup();
    } else {
      renderZenixDashboard();
    }
    if (zenixMoreOpen && (zenixView == ZenixView::Dashboard || zenixView == ZenixView::Vocab)) {
      renderZenixMorePopup();
    }
    if (gZenixRecentPopup && zenixView == ZenixView::Dashboard) {
      renderHaloRecentPopup();
    }
    if (gZenixBookMenuOpen && zenixView == ZenixView::Dashboard) {
      const int pw = 296, ph = 204;
      const int px = gZenixBookMenuX, py = gZenixBookMenuY;
      const int hdrH = 48, rowH = 52;
      const bool isFav = X4ProRuntime::isFavoriteBook(gZenixBookMenuPath);
      zFill(renderer, px + 3, py + 3, pw, ph, 14, Color::Black);
      zFill(renderer, px, py, pw, ph, 14, Color::White);
      zFrame(renderer, px, py, pw, ph, 2, 14, true);
      const std::string tShort =
          renderer.truncatedText(UI_12_FONT_ID, gZenixBookMenuTitle.c_str(), pw - 32, EpdFontFamily::BOLD);
      renderer.drawText(UI_12_FONT_ID, px + 16, py + (hdrH - zenixLineH(renderer, UI_12_FONT_ID)) / 2, tShort.c_str(),
                        true, EpdFontFamily::BOLD);
      const char* labels[3] = {
          isFav ? "Bỏ khỏi yêu thích" : "Thêm vào yêu thích",
          "Mở sách",
          "Đóng",
      };
      const int lh12 = zenixLineH(renderer, UI_12_FONT_ID);
      for (int i = 0; i < 3; ++i) {
        const int iy = py + hdrH + i * rowH;
        renderer.drawLine(px + 12, iy, px + pw - 12, iy, true);
        if (i == 0) {
          drawZenixHeartToggle(renderer, px + 18, iy + (rowH - 18) / 2, isFav);
        } else if (i == 1) {
          const int ix = px + 19, icy = iy + (rowH - 14) / 2;
          renderer.drawRect(ix, icy + 1, 7, 12, true);
          renderer.drawRect(ix + 7, icy + 1, 7, 12, true);
        } else {
          const int cx = px + 26, cy = iy + rowH / 2;
          zFrame(renderer, cx - 8, cy - 8, 16, 16, 1, 8, true);
          renderer.drawLine(cx - 4, cy - 4, cx + 4, cy + 4, true);
          renderer.drawLine(cx + 4, cy - 4, cx - 4, cy + 4, true);
        }
        renderer.drawText(UI_12_FONT_ID, px + 46, iy + (rowH - lh12) / 2, labels[i], true,
                          i == 0 ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
      }
    }
    if (gZenixDictHistOpen && (zenixView == ZenixView::Dashboard || zenixView == ZenixView::Vocab)) {
      const int pw = pageWidth - 64;
      const int ph = 540;
      const int px = 32;
      const int py = 120;
      zFill(renderer, px + 3, py + 3, pw, ph, 14, Color::Black);
      zFill(renderer, px, py, pw, ph, 14, Color::White);
      zFrame(renderer, px, py, pw, ph, 2, 14, true);
      renderer.drawText(UI_12_FONT_ID, px + 20, py + 14, "Lịch sử tra từ", true, EpdFontFamily::BOLD);
      renderer.drawLine(px + 12, py + 52, px + pw - 12, py + 52, true);
      const auto hist = X4ProRuntime::loadDictHistory(12);
      const int lh12 = zenixLineH(renderer, UI_12_FONT_ID);
      if (hist.empty()) {
        renderer.drawText(UI_12_FONT_ID, px + 20, py + 86, "Chưa có từ nào được tra", true);
      } else {
        for (size_t i = 0; i < hist.size(); ++i) {
          const int ry = py + 58 + static_cast<int>(i) * 34;
          const std::string line = std::to_string(i + 1) + ". " + hist[i];
          const std::string tr = renderer.truncatedText(UI_12_FONT_ID, line.c_str(), pw - 40);
          renderer.drawText(UI_12_FONT_ID, px + 20, ry + (34 - lh12) / 2, tr.c_str(), true);
          if (i + 1 < hist.size()) renderer.drawLine(px + 16, ry + 34, px + pw - 16, ry + 34, true);
        }
      }
      const int btnY = py + ph - 64;
      const int btnW = (pw - 52) / 2;
      zFrame(renderer, px + 20, btnY, btnW, 48, 2, 10, true);
      const char* clrLbl = gZenixClearArmed ? "Chạm để xác nhận" : "Xóa lịch sử";
      renderer.drawText(UI_10_FONT_ID, px + 20 + (btnW - renderer.getTextWidth(UI_10_FONT_ID, clrLbl)) / 2,
                        btnY + (48 - zenixLineH(renderer, UI_10_FONT_ID)) / 2, clrLbl, true);
      zFill(renderer, px + 32 + btnW, btnY, btnW, 48, 10, Color::Black);
      const char* closeLbl = "Đóng";
      renderer.drawText(UI_10_FONT_ID, px + 32 + btnW + (btnW - renderer.getTextWidth(UI_10_FONT_ID, closeLbl)) / 2,
                        btnY + (48 - zenixLineH(renderer, UI_10_FONT_ID)) / 2, closeLbl, false);
    }
    if (!gZenixToast.empty()) {
      if (millis() < gZenixToastUntilMs) {
        const int tw = pageWidth - 48;
        const int th = 42;
        const int tx = 24;
        const int ty = pageHeight - 74 - th - 12;
        zFill(renderer, tx, ty, tw, th, 10, Color::Black);
        zFrame(renderer, tx, ty, tw, th, 2, 10, false);
        const std::string tShort = renderer.truncatedText(UI_10_FONT_ID, gZenixToast.c_str(), tw - 24);
        const int lw = renderer.getTextWidth(UI_10_FONT_ID, tShort.c_str());
        const int lh = zenixLineH(renderer, UI_10_FONT_ID);
        renderer.drawText(UI_10_FONT_ID, tx + (tw - lw) / 2, ty + (th - lh) / 2, tShort.c_str(), false);
      } else {
        gZenixToast.clear();
      }
    }
    gZenixTargetCount = 0;
    gZenixTargetMode = -1;
    auto addTarget = [](const int x, const int y, const int tw, const int th) {
      if (gZenixTargetCount < 16) {
        gZenixTargets[gZenixTargetCount++] = {static_cast<int16_t>(x), static_cast<int16_t>(y),
                                              static_cast<int16_t>(tw), static_cast<int16_t>(th)};
      }
    };
    if (gZenixBookMenuOpen && zenixView == ZenixView::Dashboard) {
      gZenixTargetMode = 2;
      for (int i = 0; i < 3; ++i) addTarget(gZenixBookMenuX + 6, gZenixBookMenuY + 48 + i * 52 + 3, 284, 46);
    } else if (zenixMoreOpen && (zenixView == ZenixView::Dashboard || zenixView == ZenixView::Vocab)) {
      gZenixTargetMode = 1;
      if (isHaloTheme()) {
        const int tiles = slotItem() != HomeMenuItem::NONE ? kHaloArsenalMax : kHaloArsenalBase;
        for (int i = 0; i < tiles; ++i) {
          const Rect r = haloTileRect(pageWidth, i, tiles);
          addTarget(r.x, r.y, r.width, r.height);
        }
      } else {
        for (int i = 0; i < 11; ++i) addTarget(pageWidth - 350 + 6, pageHeight - 66 - 598 + 12 + i * 52 + 1, 324, 50);
      }
    } else if (gZenixRecentPopup && zenixView == ZenixView::Dashboard) {
      gZenixTargetMode = 3;
      const HaloPopupLayout p = haloPopupLayout(pageWidth, pageHeight);
      addTarget(p.x + 12, p.tabY, p.tabW, 36);
      addTarget(p.x + 20 + p.tabW, p.tabY, p.tabW, 36);
      addTarget(p.x + p.w - 124, p.tabY, 112, 36);
      const size_t count = zenixFavTab ? buildZenixFavShelf().size() : recentBooks.size();
      for (size_t i = 0; i < count && i < 4; ++i) addTarget(p.coverX(i) - 2, p.coverY - 2, 108, 160);
      addTarget(p.x + 12, p.closeY, p.w - 24, 44);
    } else if (zenixView == ZenixView::Dashboard && !gZenixDictHistOpen && isHaloTheme()) {
      gZenixTargetMode = 0;
      if (hasContinueReading && !recentBooks.empty()) addTarget(14, kHaloCardY, pageWidth - 28, kHaloCardH);
      for (int i = 0; i < 5; ++i) addTarget(8, kHaloMenuY + i * kHaloRowH + 1, pageWidth - 16, kHaloRowH - 2);
    } else if (zenixView == ZenixView::Dashboard && !gZenixDictHistOpen && isDashTheme()) {
      gZenixTargetMode = 0;
      if (hasContinueReading && !recentBooks.empty()) {
        addTarget(kDashCoverX, kDashCoverY, kDashCoverW, kDashCoverH);
        addTarget(16, kDashBtnY, pageWidth - 32, kDashBtnH);
      }
      for (int i = 0; i < 4; ++i) addTarget(i * (pageWidth / 4) + 4, pageHeight - 59, pageWidth / 4 - 8, 56);
    } else if (zenixView == ZenixView::Dashboard && !gZenixDictHistOpen) {
      gZenixTargetMode = 0;
      const ZenixHomeLayout lay = zenixHomeLayout();
      if (hasContinueReading && !recentBooks.empty()) addTarget(16, 96, pageWidth - 32, lay.heroH);
      const int lh = zenixLineH(renderer, UI_10_FONT_ID);
      const int recW = renderer.getTextWidth(UI_10_FONT_ID, "GẦN ĐÂY", EpdFontFamily::BOLD);
      addTarget(12, lay.recY - 3, recW + 8, lh + 6);
      addTarget(16 + recW + 18, lay.recY - 3,
                renderer.getTextWidth(UI_10_FONT_ID, "YÊU THÍCH", EpdFontFamily::BOLD) + 21, lh + 6);
      addTarget(pageWidth - 130, lay.recY - 3, 118, lh + 6);
      int shown = 0;
      const size_t shelfCount = zenixFavTab ? buildZenixFavShelf().size() : recentBooks.size();
      for (size_t i = 0; i < shelfCount && shown < 4; ++i) {
        addTarget(16 + shown * (104 + (pageWidth - 32 - 416) / 3), lay.recY + lh + 8, 104, 156);
        ++shown;
      }
      const int sugW = (pageWidth - 44) / 2;
      for (int i = 0; i < 2; ++i) {
        if (!gZenixPickPath[i].empty()) addTarget(16 + i * (sugW + 12), 548 + lh + 2, sugW, 160);
      }
      for (int i = 0; i < 4; ++i) addTarget(i * (pageWidth / 4) + 4, pageHeight - 59, pageWidth / 4 - 8, 56);
    }
    if (gZenixFocus >= 0 && gZenixFocus < gZenixTargetCount) {
      const ZenixTarget& t = gZenixTargets[gZenixFocus];
      zFrame(renderer, t.x, t.y, t.w, t.h, 4, 10, true);
    }
    // A clock tick changes only a few digits, so it gets its own, much rarer clean refresh
    static uint8_t sZenixFastRefreshCount = 0;
    static uint8_t sZenixClockTickCount = 0;
    const bool clockTick = gZenixClockTick;
    gZenixClockTick = false;
    const bool forceClean = (cleanInitialRefresh && !firstRenderDone) ||
                            (clockTick ? sZenixClockTickCount >= 30 : sZenixFastRefreshCount >= 12);
    renderer.displayBuffer(forceClean ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH);
    if (forceClean) {
      sZenixFastRefreshCount = 0;
      sZenixClockTickCount = 0;
    } else if (clockTick) {
      ++sZenixClockTickCount;
    } else {
      ++sZenixFastRefreshCount;
    }
    firstRenderDone = true;
    if (zenixView == ZenixView::Dashboard && !recentsLoaded && !recentsLoading) {
      recentsLoading = true;
      loadRecentCovers(196);
    }
    if (zenixView == ZenixView::Dashboard && !clockTick && !zenixMoreOpen && (!isHaloTheme() || gZenixRecentPopup)) {
      // The hero and "NÊN ĐỌC" covers need thumbnails of their own size (frame height minus the
      // 1px border). Suggested books may never have been opened, so they have none at all yet.
      bool generated = false;
      bool needsRedraw = false;
      Rect popupRect;
      const auto makeCover = [&](RecentBook& book, const int w, const int h) {
        loadGridCover(book, h - 2, generated, popupRect);
        if (book.coverBmpPath.empty()) return;
        const int fitH = zenixWideFitHeight(book.coverBmpPath, w, h);
        if (fitH <= 0) return;
        RecentBook wide = book;
        loadGridCover(wide, fitH, generated, popupRect);
      };
      if (!isHaloTheme() && hasContinueReading && !recentBooks.empty()) {
        // Work on a copy: if this size fails, the card keeps the 196px cover as a fallback
        RecentBook hero = recentBooks[0];
        if (isDashTheme()) {
          makeCover(hero, kDashCoverW, kDashCoverH);
        } else {
          makeCover(hero, zenixHomeLayout().covW, zenixHomeLayout().covH);
        }
        if (!hero.coverBmpPath.empty() && recentBooks[0].coverBmpPath != hero.coverBmpPath) {
          recentBooks[0].coverBmpPath = hero.coverBmpPath;
          needsRedraw = true;
        }
      }
      // Shelf covers at their own size too: shrinking the 196px dithered thumb looks grainy
      auto& shelf = zenixFavTab ? gZenixFavShelfCache : recentBooks;
      for (size_t i = 0; !isDashTheme() && i < shelf.size() && i < 4; ++i) {
        RecentBook book = shelf[i];
        makeCover(book, 104, 156);
        if (!book.coverBmpPath.empty() && shelf[i].coverBmpPath != book.coverBmpPath) {
          shelf[i].coverBmpPath = book.coverBmpPath;
          needsRedraw = true;
        }
      }
      for (auto& pick : gZenixPickCache) {
        if (isDashTheme() || isHaloTheme() || !pick.ok || !X4ProRuntime::state().homeSuggest) continue;
        RecentBook book;
        book.path = pick.path;
        book.coverBmpPath = pick.coverBmpPath;
        makeCover(book, gZenixRecentPopup ? 90 : 100, gZenixRecentPopup ? 134 : 150);
        if (!book.coverBmpPath.empty() && pick.coverBmpPath != book.coverBmpPath) {
          pick.coverBmpPath = book.coverBmpPath;
          needsRedraw = true;
        }
      }
      // Redraw with the new or newly attached covers (this also clears the loading popup)
      if (generated || needsRedraw) requestUpdate();
    }
    return;
  }
  if (coverGridUi) {
    const auto drawGrid = [&] {
      renderer.clearScreen();
      coverGridUi->setSelection(selectorIndex);
      UITheme::getInstance().drawCoverGridHome(*coverGridUi);
      // Front Left/Right walk the tabs, so their hints read Left/Right; the
      // side page buttons (unhinted) walk the covers.
      const auto labels = mappedInput.mapLabels(hasContinueReading ? tr(STR_RESUME) : "", tr(STR_SELECT),
                                                tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
      GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    };
    drawGrid();
    // Slot heights are recorded during the draw above; a change (first layout
    // pass, orientation switch) means the paths must point at those sizes and
    // any missing thumbs must be generated. Resolve the covers before the
    // panel is touched and redraw into the framebuffer, so Home paints once
    // instead of three e-ink refreshes (placeholder, placeholder, covers).
    const bool heightChanged = coverGridUi->takeThumbHeightChanged();
    if (heightChanged) {
      coverGridUi->refreshCoverPaths();
      recentsLoaded = false;
    }
    // Redraw only when the covers changed: the draw above already used them.
    if (!recentsLoaded && !recentsLoading && (loadRecentCovers(CoverGridHomeUi::THUMB_HEIGHT) || heightChanged)) {
      coverGridUi->refreshCoverPaths();
      drawGrid();
      if (coverGridUi->takeThumbHeightChanged()) {
        coverGridUi->refreshCoverPaths();
        recentsLoaded = false;
        requestUpdate();
      }
    }
    renderer.displayBuffer(cleanInitialRefresh && !firstRenderDone ? HalDisplay::HALF_REFRESH
                                                                   : HalDisplay::FAST_REFRESH);
    firstRenderDone = true;
    return;
  }
  // A cover snapshot from the other output polarity holds the other byte form (night mode keeps images pre-inverted so
  // they stay positive): pasting it back after a theme switch showed the cover as a negative. Redraw it instead.
  if (coverBufferStored && coverBufferInverted != display.isInverted()) {
    freeCoverBuffer();
    coverRendered = false;
  }
  bool bufferRestored = coverRendered && coverBufferStored && restoreCoverBuffer();

  // Band spans topPadding..homeTopPadding: the cover tile starts at the fixed
  // homeTopPadding, so the height must shrink by topPadding or the band (and a
  // centered title, e.g. RoundedRaff's book title) sinks into the tile.
  // Home is the stack root: no back button in its header.
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.homeTopPadding - metrics.topPadding},
                 metrics.homeContinueReadingInMenu && !recentBooks.empty() ? recentBooks[0].title.c_str() : nullptr,
                 nullptr, false);

  // Record the tile rect so storeCoverBuffer (called from the theme) knows
  // which sub-region of the framebuffer to snapshot. ~16 KB in Portrait
  // instead of the 48 KB full framebuffer the previous bind captured.
  coverRectX = content.x;
  coverRectY = metrics.homeTopPadding;
  coverRectW = content.width;
  coverRectH = metrics.homeCoverTileHeight;

  GUI.drawRecentBookCover(renderer, Rect{content.x, metrics.homeTopPadding, content.width, metrics.homeCoverTileHeight},
                          recentBooks, selectorIndex, coverRendered, coverBufferStored, bufferRestored,
                          std::bind(&HomeActivity::storeCoverBuffer, this), continueReadingProgress);

  // Build menu items dynamically
  std::vector<const char*> menuItems = {tr(STR_BROWSE_FILES), tr(STR_LIBRARY), tr(STR_FILE_TRANSFER),
                                        tr(STR_SETTINGS_TITLE)};
  std::vector<UIIcon> menuIcons = {Folder, Library, Transfer, Settings};

  if (slotItem() != HomeMenuItem::NONE) {
    menuItems.insert(menuItems.begin() + 2, hasPlugins ? tr(STR_PLUGINS) : tr(STR_OPDS_BROWSER));
    menuIcons.insert(menuIcons.begin() + 2, hasPlugins ? Plugins : Book);
  }

  if (metrics.homeContinueReadingInMenu && !recentBooks.empty()) {
    // Insert Continue Reading at the top if enabled in theme
    menuItems.insert(menuItems.begin(), tr(STR_CONTINUE_READING));
    menuIcons.insert(menuIcons.begin(), Book);
  }

  GUI.drawButtonMenu(
      renderer,
      Rect{content.x, metrics.homeTopPadding + metrics.homeCoverTileHeight + metrics.homeMenuTopOffset, content.width,
           pageHeight - (metrics.headerHeight + metrics.homeTopPadding + metrics.verticalSpacing +
                         metrics.homeMenuTopOffset + metrics.buttonHintsHeight)},
      static_cast<int>(menuItems.size()),
      metrics.homeContinueReadingInMenu ? selectorIndex : selectorIndex - recentBooks.size(),
      [&menuItems](int index) { return std::string(menuItems[index]); },
      [&menuIcons](int index) { return menuIcons[index]; });

  const auto labels = mappedInput.mapLabels(recentBooks.empty() ? "" : tr(STR_RESUME), tr(STR_SELECT), tr(STR_DIR_UP),
                                            tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer(cleanInitialRefresh && !firstRenderDone ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH);

  firstRenderDone = true;
  if (!recentsLoaded && !recentsLoading) {
    recentsLoading = true;
    const int themeThumbHeight = GUI.homeCoverThumbHeight(renderer);
    loadRecentCovers(themeThumbHeight > 0 ? themeThumbHeight : metrics.homeCoverHeight);
  }
}

void HomeActivity::onRecentBookSelected(const std::string& path) { activityManager.goToReader(path); }

void HomeActivity::onFileBrowserOpen() { activityManager.goToFileBrowser(); }

void HomeActivity::onLibraryOpen() { activityManager.goToLibrary(); }

void HomeActivity::onSettingsOpen() { activityManager.goToSettings(); }

void HomeActivity::onFileTransferOpen() { activityManager.goToFileTransfer(); }

void HomeActivity::onOpdsBrowserOpen() { activityManager.goToBrowser(); }

void HomeActivity::onPluginsOpen() { activityManager.goToPlugins(); }
// ---------------------------------------------------------------------------
// Zenix-style UI Dashboard (480x800 portrait) — Zenix layout v2
// (Home: ĐANG ĐỌC + GẦN ĐÂY/YÊU THÍCH + NÊN ĐỌC offline; Stats/Vocab on Sleep + Bottom bar)
// ---------------------------------------------------------------------------
namespace {
// zenixLineH() defined above HomeActivity::render()

void drawZenixPillText(const GfxRenderer& renderer, const int fontId, const int x, const int y, const int w,
                       const int h, const char* text, const bool blackInk,
                       const EpdFontFamily::Style style = EpdFontFamily::BOLD) {
  const int tw = renderer.getTextWidth(fontId, text, style);
  const int lh = zenixLineH(renderer, fontId);
  const int tx = x + std::max(0, (w - tw) / 2);
  const int ty = y + (h - lh) / 2;
  renderer.drawText(fontId, tx, ty, text, blackInk, style);
}

// ---------------- HALO UNSC / Cyberpunk HUD Theme ----------------

static const uint8_t kHaloEmblem32x32[128] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x01, 0x00, 0x00, 0xC0, 0x03,
    0x00, 0x00, 0x60, 0x03, 0x00, 0x01, 0xF0, 0x06, 0x80, 0x00, 0xF0, 0x0F, 0x80, 0x00, 0xF8, 0x1F, 0x00, 0x01, 0xF8,
    0x1F, 0x80, 0x00, 0xFC, 0x1F, 0x80, 0x00, 0xFC, 0x1F, 0x00, 0x01, 0xFD, 0x9F, 0x80, 0x00, 0xF9, 0x9F, 0x00, 0x00,
    0xF9, 0x9F, 0x00, 0x00, 0xF9, 0xDF, 0x00, 0x00, 0x7F, 0xFE, 0x00, 0x00, 0x1F, 0xFC, 0x00, 0x00, 0x03, 0xE0, 0x00,
    0x00, 0x03, 0xC0, 0x00, 0x00, 0x83, 0xC1, 0x80, 0x01, 0xC3, 0xE3, 0x80, 0x01, 0xC7, 0xE3, 0x80, 0x00, 0xCD, 0x83,
    0x80, 0x00, 0xF8, 0x0F, 0x00, 0x00, 0x7F, 0xFF, 0x00, 0x00, 0x7F, 0xFE, 0x00, 0x00, 0x1F, 0xF8, 0x00, 0x00, 0x0F,
    0xF0, 0x00, 0x00, 0x07, 0xF0, 0x00, 0x00, 0x03, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00};

void drawHaloEmblem24(const GfxRenderer& renderer, const int x, const int y, const bool whiteInk = true) {
  for (int row = 0; row < 24; ++row) {
    const int sr = row * 32 / 24;
    for (int col = 0; col < 24; ++col) {
      const int sc = col * 32 / 24;
      const uint8_t b = kHaloEmblem32x32[sr * 4 + (sc >> 3)];
      if (b & (1U << (7 - (sc & 7)))) {
        renderer.fillRect(x + col, y + row, 1, 1, !whiteInk);
      }
    }
  }
}

void drawHaloBattery(const GfxRenderer& renderer, const int rightX, const int topY, const uint8_t pct,
                     const bool inkBlack = false) {
  char batBuf[16];
  snprintf(batBuf, sizeof(batBuf), "%u%%", static_cast<unsigned>(pct));
  const int bw = renderer.getTextWidth(UI_10_FONT_ID, batBuf);
  const int iconW = 24, iconH = 12;
  const int iconX = rightX - iconW - 3;
  const int lh = zenixLineH(renderer, UI_10_FONT_ID);
  const int iconY = topY + std::max(0, (lh - iconH) / 2);
  renderer.drawText(UI_10_FONT_ID, iconX - 6 - bw, topY, batBuf, inkBlack);
  renderer.drawRect(iconX, iconY, iconW, iconH, inkBlack);
  renderer.fillRect(iconX + iconW, iconY + 3, 2, iconH - 6, inkBlack);
  const int fillW = std::clamp<int>(static_cast<int>(pct) * (iconW - 4) / 100, 1, iconW - 4);
  renderer.fillRect(iconX + 2, iconY + 2, fillW, iconH - 4, inkBlack);
}

// Chevron that ends a menu row
void drawHaloChevron(const GfxRenderer& renderer, const int cx, const int cy, const int size, const bool black = true) {
  renderer.drawLine(cx - size / 2, cy - size, cx + size / 2, cy, black);
  renderer.drawLine(cx + size / 2, cy, cx - size / 2, cy + size, black);
}

void drawZenixBattery(const GfxRenderer& renderer, const int rightX, const int topY, const uint8_t pct) {
  char batBuf[16];
  snprintf(batBuf, sizeof(batBuf), "%u%%", static_cast<unsigned>(pct));
  const int bw = renderer.getTextWidth(UI_10_FONT_ID, batBuf);
  const int iconW = 22, iconH = 12;
  const int iconX = rightX - iconW - 2;
  const int lh = zenixLineH(renderer, UI_10_FONT_ID);
  const int iconY = topY + std::max(0, (lh - iconH) / 2);
  renderer.drawText(UI_10_FONT_ID, iconX - 6 - bw, topY, batBuf, true);
  renderer.drawRect(iconX, iconY, iconW, iconH, true);
  renderer.fillRect(iconX + iconW, iconY + 3, 2, iconH - 6, true);
  const int fillW = std::clamp<int>(static_cast<int>(pct) * (iconW - 4) / 100, 1, iconW - 4);
  renderer.fillRect(iconX + 2, iconY + 2, fillW, iconH - 4, true);
}

void drawZenixRing(const GfxRenderer& renderer, const int cx, const int cy, const int midR, const int halfThick,
                   const uint32_t pct) {
  const int kTrackSteps = 144;
  for (int i = 0; i < kTrackSteps; ++i) {
    if ((i % 2) != 0) continue;
    const float a = (-1.5707963f) + (static_cast<float>(i) / kTrackSteps) * 6.2831853f;
    const int ro = midR + halfThick;
    const int ri = midR - halfThick;
    renderer.fillRect(cx + static_cast<int>(cosf(a) * ro), cy + static_cast<int>(sinf(a) * ro), 2, 2, true);
    renderer.fillRect(cx + static_cast<int>(cosf(a) * ri), cy + static_cast<int>(sinf(a) * ri), 2, 2, true);
  }
  const uint32_t clamped = std::min<uint32_t>(100, pct);
  const int fillSteps = static_cast<int>(clamped * 180 / 100);
  for (int i = 0; i < fillSteps; ++i) {
    const float a = (-1.5707963f) + (static_cast<float>(i) / 180.0f) * 6.2831853f;
    const float ca = cosf(a), sa = sinf(a);
    for (int dr = -halfThick; dr <= halfThick; ++dr) {
      const float rr = static_cast<float>(midR + dr);
      renderer.fillRect(cx + static_cast<int>(ca * rr), cy + static_cast<int>(sa * rr), 2, 2, true);
    }
  }
}

static void drawZenixCoverFrame(const GfxRenderer& renderer, const int x, const int y, const int w, const int h,
                                const int shadowPx) {
  // Subtle physical paperback drop shadow (right + bottom edge)
  if (shadowPx >= 2) {
    renderer.fillRect(x + w + 1, y + 3, 2, h - 2, true);
    renderer.fillRect(x + 3, y + h + 1, w - 1, 2, true);
  } else {
    renderer.drawLine(x + w + 1, y + 2, x + w + 1, y + h + 1, true);
    renderer.drawLine(x + 2, y + h + 1, x + w + 1, y + h + 1, true);
  }
  // Crisp 1px rectangular border — avoids rounded-corner clipping on rectangular bitmaps
  renderer.drawRect(x, y, w, h, true);
}

void drawZenixCoverPlaceholder(const GfxRenderer& renderer, const int x, const int y, const int w, const int h,
                               const std::string& title) {
  renderer.fillRect(x + 1, y + 1, w - 2, h - 2, false);
  drawZenixCoverFrame(renderer, x, y, w, h, (h >= 160) ? 2 : 1);
  // Subtle left spine crease + top accent hairline
  renderer.drawLine(x + 5, y + 1, x + 5, y + h - 2, true);
  renderer.fillRect(x + 10, y + 12, std::max(8, w - 18), 2, true);
  const int innerX = x + 9;
  const int maxW = std::max(12, w - 14);
  const auto fid = (h >= 140) ? UI_10_FONT_ID : SMALL_FONT_ID;
  const int lh = zenixLineH(renderer, fid);
  if (title.empty()) {
    const int tw = renderer.getTextWidth(fid, "Sách");
    renderer.drawText(fid, innerX + std::max(0, (maxW - tw) / 2), y + (h - lh) / 2, "Sách", true);
    return;
  }
  std::string line1, line2, line3;
  size_t pos = 0;
  auto takeLine = [&](std::string& out, bool isLast) {
    if (pos >= title.size()) return;
    if (isLast) {
      out = renderer.truncatedText(fid, title.substr(pos).c_str(), maxW);
      pos = title.size();
      return;
    }
    while (pos < title.size()) {
      size_t sp = title.find(' ', pos);
      const std::string word = (sp == std::string::npos) ? title.substr(pos) : title.substr(pos, sp - pos);
      const std::string cand = out.empty() ? word : (out + " " + word);
      if (renderer.getTextWidth(fid, cand.c_str()) <= maxW || out.empty()) {
        out = cand;
        if (sp == std::string::npos) {
          pos = title.size();
          break;
        }
        pos = sp + 1;
      } else {
        break;
      }
    }
  };
  takeLine(line1, false);
  takeLine(line2, h < 140);
  if (h >= 140) takeLine(line3, true);
  const int nLines = 1 + (!line2.empty() ? 1 : 0) + (!line3.empty() ? 1 : 0);
  const int startY = y + std::max(22, (h - nLines * lh) / 2);
  renderer.drawText(fid, innerX, startY, line1.c_str(), true);
  if (!line2.empty()) renderer.drawText(fid, innerX, startY + lh, line2.c_str(), true);
  if (!line3.empty()) renderer.drawText(fid, innerX, startY + lh * 2, line3.c_str(), true);
  // Subtle bottom rule
  renderer.drawLine(x + 10, y + h - 12, x + w - 8, y + h - 12, true);
}

std::string gZenixPickPath[2];
std::string gZenixPickTitle[2];
uint32_t gZenixPickSalt = 0;
int gZenixVocabBtnY[5] = {344, 402, 460, 518, 576};
// gZenixToast, gZenixDictHistOpen, gZenixToastUntilMs defined above HomeActivity::render()
static uint32_t gZenixDeckTotalWords = 0;
static uint32_t gZenixDeckLearnedWords = 0;
static uint32_t gZenixDeckDueWords = 0;
// Random sample of meanings from the whole deck, used as wrong quiz answers
static std::vector<std::string> gZenixMeaningPool;
static std::vector<std::string> gZenixWordPool;
static bool gZenixQuizIsViToEn = false;
static std::vector<size_t> gZenixQuizWrongIdx;
static bool gZenixQuizWrongMode = false;
static size_t gZenixQuizWrongPos = 0;
static int gZenixQuizCount = 0;

static std::string cleanZenixDeckName(const std::string& path) {
  std::string s = path;
  const size_t slash = s.rfind('/');
  if (slash != std::string::npos) s = s.substr(slash + 1);
  if (s.size() > 4) {
    const std::string ext = s.substr(s.size() - 4);
    if (ext == ".tsv" || ext == ".TSV") s.resize(s.size() - 4);
  }
  return s.empty() ? std::string("reading") : s;
}

static void formatZenixInterval(char* out, size_t cap, int days) {
  if (days <= 0)
    snprintf(out, cap, "Lát nữa");
  else if (days < 30)
    snprintf(out, cap, "%d ngày", days);
  else if (days < 365)
    snprintf(out, cap, "%d tháng", std::max(1, (days + 15) / 30));
  else
    snprintf(out, cap, "%.1f năm", days / 365.0f);
}

static void drawZenixHeartToggle(const GfxRenderer& renderer, const int x, const int y, const bool filled) {
  if (filled) {
    renderer.fillRect(x + 2, y + 1, 6, 4, true);
    renderer.fillRect(x + 12, y + 1, 6, 4, true);
    renderer.fillRect(x, y + 3, 20, 6, true);
    renderer.fillRect(x + 2, y + 9, 16, 2, true);
    renderer.fillRect(x + 4, y + 11, 12, 2, true);
    renderer.fillRect(x + 6, y + 13, 8, 2, true);
    renderer.fillRect(x + 8, y + 15, 4, 2, true);
    renderer.fillRect(x + 9, y + 17, 2, 1, true);
  } else {
    renderer.fillRect(x + 2, y, 6, 2, true);
    renderer.fillRect(x + 12, y, 6, 2, true);
    renderer.fillRect(x, y + 2, 2, 6, true);
    renderer.fillRect(x + 18, y + 2, 2, 6, true);
    renderer.fillRect(x + 8, y + 2, 4, 2, true);
    renderer.fillRect(x + 2, y + 8, 2, 2, true);
    renderer.fillRect(x + 16, y + 8, 2, 2, true);
    renderer.fillRect(x + 4, y + 10, 2, 2, true);
    renderer.fillRect(x + 14, y + 10, 2, 2, true);
    renderer.fillRect(x + 6, y + 12, 2, 2, true);
    renderer.fillRect(x + 12, y + 12, 2, 2, true);
    renderer.fillRect(x + 8, y + 14, 4, 2, true);
    renderer.fillRect(x + 9, y + 16, 2, 2, true);
  }
}

void drawSmallHeart(const GfxRenderer& renderer, const int x, const int y) {
  renderer.fillRect(x + 1, y + 1, 3, 2, true);
  renderer.fillRect(x + 5, y + 1, 3, 2, true);
  renderer.fillRect(x, y + 2, 9, 3, true);
  renderer.fillRect(x + 1, y + 5, 7, 2, true);
  renderer.fillRect(x + 3, y + 7, 3, 2, true);
}
}  // namespace

void HomeActivity::loadZenixVocab() {
  zenixCards.clear();
  zenixDecks.clear();
  gZenixMeaningPool.clear();
  gZenixWordPool.clear();
  gZenixQuizWrongIdx.clear();
  gZenixQuizWrongMode = false;
  gZenixQuizWrongPos = 0;
  X4ProRuntime::loadVocabPrefs();
  HalFile dir = Storage.open("/Vocab", O_RDONLY);
  if (dir && dir.isDirectory()) {
    char nm[128];
    while (true) {
      HalFile entry = dir.openNextFile();
      if (!entry) break;
      if (!entry.isDirectory() && entry.getName(nm, sizeof(nm)) > 0) {
        std::string s(nm);
        const size_t n = s.size();
        if (n > 4 && (s.substr(n - 4) == ".tsv" || s.substr(n - 4) == ".TSV")) {
          zenixDecks.push_back(std::string("/Vocab/") + s);
        }
      }
      entry.close();
    }
    dir.close();
    std::sort(zenixDecks.begin(), zenixDecks.end());
  }
  if (zenixDecks.empty()) {
    if (Storage.exists(X4ProRuntime::VOCAB_TSV_PATH))
      zenixDecks.emplace_back(X4ProRuntime::VOCAB_TSV_PATH);
    else if (Storage.exists(X4ProRuntime::VOCAB_COMMON_TSV_PATH))
      zenixDecks.emplace_back(X4ProRuntime::VOCAB_COMMON_TSV_PATH);
  }
  if (zenixDecks.empty()) return;
  static bool sDeckIdxRestored = false;
  if (!sDeckIdxRestored) {
    sDeckIdxRestored = true;
    const std::string savedPath = X4ProRuntime::loadVocabDeckPath();
    bool matchedName = false;
    if (!savedPath.empty()) {
      for (size_t di = 0; di < zenixDecks.size(); ++di) {
        if (zenixDecks[di] == savedPath) {
          zenixDeckIdx = di;
          matchedName = true;
          break;
        }
      }
    }
    if (!matchedName) {
      const size_t savedIdx = static_cast<size_t>(X4ProRuntime::vocabDeckIdxPref());
      if (savedIdx < zenixDecks.size()) zenixDeckIdx = savedIdx;
    }
  }
  if (zenixDeckIdx >= zenixDecks.size()) zenixDeckIdx = 0;

  gZenixDeckTotalWords = 0;
  gZenixDeckLearnedWords = 0;
  gZenixDeckDueWords = 0;
  HalFile f;
  if (!Storage.openFileForRead("HOME", zenixDecks[zenixDeckIdx].c_str(), f)) return;

  std::string line;
  line.reserve(256);
  std::vector<VocabCard> reviewLater;
  reviewLater.reserve(64);
  X4ProRuntime::loadVocabSrs();

  // Buffered: one SD call per 512 bytes instead of one per byte
  uint8_t rbuf[512];
  int rlen = 0, rpos = 0;
  const auto nextByte = [&]() -> int {
    if (rpos >= rlen) {
      rlen = f.read(rbuf, sizeof(rbuf));
      rpos = 0;
      if (rlen <= 0) return -1;
    }
    return rbuf[rpos++];
  };

  std::unordered_set<uint64_t> seenWords;
  seenWords.reserve(1024);
  const uint32_t newCap = X4ProRuntime::vocabDailyNewRemaining();
  uint32_t newLoaded = 0;

  while (true) {
    line.clear();
    bool gotAny = false;
    while (true) {
      const int ch = nextByte();
      if (ch < 0) break;
      gotAny = true;
      if (ch == '\n') break;
      if (ch != '\r' && line.size() < 1600) line.push_back(static_cast<char>(ch));
    }
    if (!gotAny && line.empty()) break;
    X4ProRuntime::VocabRow row;
    if (!X4ProRuntime::parseVocabRow(line, row)) continue;  // header, or no meaning to show
    const std::string wText = row.word;
    // The same word can be saved by the lookup history and again by "+ Ôn tập"
    if (!seenWords.insert(X4ProRuntime::vocabHash64(wText)).second) continue;

    ++gZenixDeckTotalWords;
    {
      std::string m = row.meaning;
      if (gZenixMeaningPool.size() < 64) {
        gZenixMeaningPool.push_back(std::move(m));
        gZenixWordPool.push_back(wText);
      } else {
        const long slot = random(static_cast<long>(gZenixDeckTotalWords));
        if (slot < 64) {
          gZenixMeaningPool[slot] = std::move(m);
          if (static_cast<size_t>(slot) < gZenixWordPool.size()) gZenixWordPool[slot] = wText;
        }
      }
    }
    const bool learned = X4ProRuntime::isVocabWordLearned(wText);
    const bool due = X4ProRuntime::isVocabWordDue(wText);
    if (learned) ++gZenixDeckLearnedWords;
    if (due) ++gZenixDeckDueWords;

    const bool allowNew = learned || (newLoaded < newCap);
    const bool keepDue = due && allowNew && (zenixCards.size() < 400);
    if (keepDue && !learned) ++newLoaded;
    const bool keepFallback = !due && (zenixCards.size() == 0 && reviewLater.size() < 64);
    if (!keepDue && !keepFallback) continue;

    VocabCard card;
    card.word = wText;
    card.meaning = row.meaning;
    card.ipa = row.ipa;
    card.example = row.example;
    card.hanviet = row.hanviet;
    if (due)
      zenixCards.push_back(std::move(card));
    else
      reviewLater.push_back(std::move(card));
  }
  f.close();
  if (zenixCards.empty() && !reviewLater.empty()) {
    zenixCards = std::move(reviewLater);
  }
  // Attach the book sentences: one pass over the file for all loaded cards.
  if (!zenixCards.empty()) {
    std::unordered_map<std::string, size_t> byWord;
    for (size_t i = 0; i < zenixCards.size(); ++i) byWord.emplace(x4study::lowered(zenixCards[i].word), i);
    std::string word;
    std::string term;
    std::string sentence;
    X4ProRuntime::forEachVocabSentenceLine([&](const std::string& line) {
      if (!X4ProRuntime::parseVocabSentence(line, word, term, sentence)) return true;
      const auto it = byWord.find(word);
      if (it == byWord.end()) return true;
      VocabCard& card = zenixCards[it->second];
      card.blanked = x4study::blankOut(sentence, term);
      if (!card.blanked.empty()) card.example = std::move(sentence);
      return true;
    });
  }
  if (X4ProRuntime::vocabShuffle() && zenixCards.size() > 1) {
    for (size_t i = zenixCards.size() - 1; i > 0; --i) {
      const size_t j = static_cast<size_t>(random(static_cast<long>(i + 1)));
      std::swap(zenixCards[i], zenixCards[j]);
    }
  }
}

void HomeActivity::drawZenixBitmapCover(const std::string& coverPath, const int x, const int y, const int w,
                                        const int h, const std::string& fallbackTitle) const {
  if (!coverPath.empty()) {
    std::string exact = UITheme::getCoverThumbPath(coverPath, h - 2);
    const int fitH = zenixWideFitHeight(coverPath, w, h);
    if (fitH > 0) {
      const std::string whole = UITheme::getCoverThumbPath(coverPath, fitH);
      if (Storage.exists(whole.c_str())) exact = whole;
    }
    const std::string thumb = UITheme::getCoverThumbPath(coverPath, h);
    const std::string thumb196 = UITheme::getCoverThumbPath(coverPath, 196);
    const char* candidates[4] = {exact.c_str(), thumb.c_str(), thumb196.c_str(), coverPath.c_str()};
    for (int ci = 0; ci < 4; ++ci) {
      if (!Storage.exists(candidates[ci])) continue;
      HalFile f;
      if (!Storage.openFileForRead("HOME", candidates[ci], f)) continue;
      Bitmap bmp(f);
      const bool ok = (bmp.parseHeaders() == BmpReaderError::Ok);
      if (ok) {
        renderer.fillRect(x + 1, y + 1, w - 2, h - 2, false);
        drawZenixCoverFrame(renderer, x, y, w, h, (h >= 160) ? 2 : 1);
        if (ci == 0) {
          // Exact-size thumbnail: trim the overflow and draw 1:1 (no rescaling of the dither).
          // A cover narrower than the frame is centred.
          const int innerW = w - 2, innerH = h - 2;
          const int bw = bmp.getWidth(), bh = bmp.getHeight();
          const float cropX = bw > innerW ? (bw - innerW + 0.5f) / bw : 0.0f;
          const float cropY = bh > innerH ? (bh - innerH + 0.5f) / bh : 0.0f;
          renderer.drawBitmap(bmp, x + 1 + std::max(0, (innerW - bw) / 2), y + 1 + std::max(0, (innerH - bh) / 2), 0, 0,
                              cropX, cropY);
          renderer.drawRect(x, y, w, h, true);  // an odd trim can spill 1px onto the border
        } else {
          const int innerW = w - 2, innerH = h - 2;
          const int bw = bmp.getWidth(), bh = bmp.getHeight();
          int drawW = innerW, drawH = innerH;
          if (bw > 0 && bh > 0) {
            if (static_cast<long>(bw) * innerH > static_cast<long>(bh) * innerW) {
              drawH = static_cast<int>(static_cast<long>(bh) * innerW / bw);
            } else {
              drawW = static_cast<int>(static_cast<long>(bw) * innerH / bh);
            }
          }
          const int ox = x + 1 + std::max(0, (innerW - drawW) / 2);
          const int oy = y + 1 + std::max(0, (innerH - drawH) / 2);
          renderer.drawBitmap(bmp, ox, oy, drawW, drawH);
        }
        f.close();
        return;
      }
      f.close();
    }
  }
  drawZenixCoverPlaceholder(renderer, x, y, w, h, fallbackTitle);
}

// Bottom bar icons: Lucide (ISC license), 30x30 1-bit; bit 29 is the leftmost pixel
static const uint32_t kZenixTabIcons[4][30] = {
    // Thư viện
    {
        0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x0FC00000, 0x0FE7C040, 0x1CEFE1F8, 0x1C7FE1FC,
        0x1C7C738C, 0x1C7C738C, 0x1C7C738C, 0x1C7C731C, 0x1C7C731C, 0x1C7C7718, 0x1C7C7718, 0x1C7C7638,
        0x1C7C7638, 0x1C7C7E38, 0x1C7C7E30, 0x1C7C7E70, 0x1C7C7C70, 0x1C7C7C70, 0x1C7C7C60, 0x1C7C7C60,
        0x1FEFFFE0, 0x0FEFEFC0, 0x07838180, 0x00000000, 0x00000000, 0x00000000,
    },
    // Thống kê
    {
        0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x03000000, 0x07000000, 0x07000000, 0x07003000,
        0x07007800, 0x07007800, 0x07007800, 0x070079C0, 0x070079C0, 0x07007BE0, 0x070E7BE0, 0x071E7BE0,
        0x071E7BE0, 0x071E7BE0, 0x071E7BE0, 0x071E7BE0, 0x071E79C0, 0x07042080, 0x03000000, 0x03FFFFE0,
        0x01FFFFF0, 0x00FFFFF0, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    },
    // Từ vựng
    {
        0x00000000, 0x00000000, 0x003FFF00, 0x00FFFFC0, 0x01FFFFE0, 0x03800070, 0x03000030, 0x0700C038,
        0x0701E038, 0x0701E038, 0x0701E038, 0x0703F038, 0x0703F038, 0x0707F838, 0x0707F838, 0x070E1C38,
        0x070E1C38, 0x070C0C38, 0x07000038, 0x07000038, 0x07FFFFF8, 0x07FFFFF8, 0x07000038, 0x03000030,
        0x03800070, 0x01FFFFE0, 0x00FFFFC0, 0x003FFF00, 0x00000000, 0x00000000,
    },
    // Thêm
    {
        0x00000000, 0x00000000, 0x00000000, 0x03FC0FF0, 0x07FE1FF8, 0x070E1C38, 0x06073818, 0x06073818,
        0x06073818, 0x06073818, 0x07061838, 0x07FE1FF8, 0x03FC0FF0, 0x00F003C0, 0x00000000, 0x00000000,
        0x00F003C0, 0x03FC0FF0, 0x07FE1FF8, 0x07061838, 0x06073818, 0x06073818, 0x06073818, 0x06073818,
        0x070E1C38, 0x07FE1FF8, 0x03FC0FF0, 0x00000000, 0x00000000, 0x00000000,
    },
};

void HomeActivity::renderZenixBottomBar() const {
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();
  const int barH = 62;
  const int barY = h - barH;
  const int tabW = w / 4;
  const int lblH = zenixLineH(renderer, SMALL_FONT_ID);

  renderer.fillRect(0, barY, w, barH, false);
  renderer.drawLine(0, barY, w, barY, true);

  const char* labels[4] = {"Thư viện", "Thống kê", "Từ vựng", "Thêm"};
  for (int i = 0; i < 4; ++i) {
    const int tx = i * tabW;
    const int cx = tx + tabW / 2;
    const bool active = (i == 3 && zenixMoreOpen) || (i == 2 && zenixView == ZenixView::Vocab);

    if (active && isHaloTheme()) {
      x4halo::frameChamfer(renderer, tx + 8, barY + 2, tabW - 16, barH - 4, 10, 2);
    } else if (active) {
      renderer.drawRoundedRect(tx + 8, barY + 3, tabW - 16, barH - 6, 2, 10, true);
    }
    if (isHaloTheme()) {
      static constexpr x4halo::Icon kTabs[4] = {x4halo::ICON_LIBRARY, x4halo::ICON_STATS, x4halo::ICON_VOCAB,
                                                x4halo::ICON_MORE};
      x4halo::drawIcon(renderer, kTabs[i], cx - 16, barY + 4);
      const int labelW = renderer.getTextWidth(SMALL_FONT_ID, labels[i]);
      renderer.drawText(SMALL_FONT_ID, cx - labelW / 2, barY + barH - lblH - 2, labels[i], true);
      continue;
    }

    const int iconX = cx - 15;
    const int iconY = barY + 4;
    for (int row = 0; row < 30; ++row) {
      const uint32_t bits = kZenixTabIcons[i][row];
      for (int col = 0; col < 30; ++col) {
        if (bits & (1UL << (29 - col))) renderer.fillRect(iconX + col, iconY + row, 1, 1, true);
      }
    }

    const int lw = renderer.getTextWidth(SMALL_FONT_ID, labels[i]);
    renderer.drawText(SMALL_FONT_ID, cx - lw / 2, barY + barH - lblH - 2, labels[i], true);
  }
}

static void drawZenixWrappedLines(const GfxRenderer& renderer, int fontId, int x, int& y, int maxW,
                                  const std::string& text, int maxLines, EpdFontFamily::Style style, bool black = true);

struct ZenixClockGlyph {
  char ch;
  uint8_t w;
  uint8_t h;
  int8_t xoff;
  int8_t top;
  uint8_t adv;
  uint16_t offset;
};
static const uint8_t kZenixClockBitmap[1731] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F, 0xFC, 0x00, 0x00, 0x00, 0x7F, 0xFF, 0x00, 0x00, 0x01, 0xFF, 0xFF, 0xC0,
    0x00, 0x03, 0xFF, 0xFF, 0xE0, 0x00, 0x07, 0xFF, 0xFF, 0xF0, 0x00, 0x0F, 0xFF, 0xFF, 0xF8, 0x00, 0x0F, 0xFF, 0xFF,
    0xF8, 0x00, 0x1F, 0xF8, 0x0F, 0xFC, 0x00, 0x1F, 0xF0, 0x07, 0xFE, 0x00, 0x3F, 0xE0, 0x03, 0xFE, 0x00, 0x3F, 0xC0,
    0x01, 0xFE, 0x00, 0x7F, 0xC0, 0x01, 0xFF, 0x00, 0x7F, 0xC0, 0x00, 0xFF, 0x00, 0x7F, 0x80, 0x00, 0xFF, 0x00, 0x7F,
    0x80, 0x00, 0xFF, 0x00, 0xFF, 0x80, 0x00, 0xFF, 0x80, 0xFF, 0x80, 0x00, 0xFF, 0x80, 0xFF, 0x80, 0x00, 0xFF, 0x80,
    0xFF, 0x80, 0x00, 0x7F, 0x80, 0xFF, 0x80, 0x00, 0x7F, 0x80, 0xFF, 0x80, 0x00, 0x7F, 0x80, 0xFF, 0x80, 0x00, 0xFF,
    0x80, 0xFF, 0x80, 0x00, 0xFF, 0x80, 0xFF, 0x80, 0x00, 0xFF, 0x80, 0xFF, 0x80, 0x00, 0xFF, 0x80, 0x7F, 0x80, 0x00,
    0xFF, 0x00, 0x7F, 0x80, 0x00, 0xFF, 0x00, 0x7F, 0xC0, 0x00, 0xFF, 0x00, 0x7F, 0xC0, 0x01, 0xFF, 0x00, 0x3F, 0xC0,
    0x01, 0xFE, 0x00, 0x3F, 0xE0, 0x03, 0xFE, 0x00, 0x1F, 0xF0, 0x07, 0xFC, 0x00, 0x1F, 0xF8, 0x0F, 0xFC, 0x00, 0x0F,
    0xFF, 0xFF, 0xF8, 0x00, 0x0F, 0xFF, 0xFF, 0xF8, 0x00, 0x07, 0xFF, 0xFF, 0xF0, 0x00, 0x03, 0xFF, 0xFF, 0xE0, 0x00,
    0x01, 0xFF, 0xFF, 0xC0, 0x00, 0x00, 0x7F, 0xFF, 0x00, 0x00, 0x00, 0x1F, 0xFC, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x1E, 0x00, 0x3F, 0x00, 0x7F, 0x01, 0xFF, 0x03, 0xFF, 0x1F, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0xFF, 0xFF, 0x7F, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00,
    0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF,
    0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00,
    0xFF, 0x00, 0xFF, 0x00, 0x7E, 0x00, 0x00, 0x00, 0x00, 0x00, 0x7F, 0xF0, 0x00, 0x01, 0xFF, 0xFC, 0x00, 0x07, 0xFF,
    0xFF, 0x00, 0x0F, 0xFF, 0xFF, 0x80, 0x1F, 0xFF, 0xFF, 0xC0, 0x3F, 0xFF, 0xFF, 0xE0, 0x3F, 0xF0, 0xFF, 0xE0, 0x7F,
    0xC0, 0x3F, 0xF0, 0x7F, 0x80, 0x1F, 0xF0, 0xFF, 0x80, 0x0F, 0xF0, 0xFF, 0x00, 0x0F, 0xF0, 0xFF, 0x00, 0x0F, 0xF0,
    0x7E, 0x00, 0x0F, 0xF0, 0x00, 0x00, 0x0F, 0xF0, 0x00, 0x00, 0x0F, 0xF0, 0x00, 0x00, 0x0F, 0xF0, 0x00, 0x00, 0x1F,
    0xF0, 0x00, 0x00, 0x1F, 0xF0, 0x00, 0x00, 0x3F, 0xE0, 0x00, 0x00, 0x7F, 0xE0, 0x00, 0x00, 0xFF, 0xC0, 0x00, 0x01,
    0xFF, 0x80, 0x00, 0x03, 0xFF, 0x00, 0x00, 0x07, 0xFE, 0x00, 0x00, 0x0F, 0xFC, 0x00, 0x00, 0x3F, 0xF8, 0x00, 0x00,
    0x7F, 0xF0, 0x00, 0x00, 0xFF, 0xE0, 0x00, 0x01, 0xFF, 0xC0, 0x00, 0x03, 0xFF, 0x80, 0x00, 0x07, 0xFF, 0x00, 0x00,
    0x0F, 0xFC, 0x00, 0x00, 0x1F, 0xF8, 0x00, 0x00, 0x3F, 0xFF, 0xFF, 0xF0, 0x7F, 0xFF, 0xFF, 0xF8, 0xFF, 0xFF, 0xFF,
    0xF8, 0xFF, 0xFF, 0xFF, 0xF8, 0xFF, 0xFF, 0xFF, 0xF8, 0xFF, 0xFF, 0xFF, 0xF8, 0x7F, 0xFF, 0xFF, 0xF0, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x7F, 0xF8, 0x00, 0x01, 0xFF, 0xFE, 0x00, 0x03, 0xFF, 0xFF, 0x80, 0x07, 0xFF, 0xFF, 0xC0, 0x0F,
    0xFF, 0xFF, 0xE0, 0x1F, 0xFF, 0xFF, 0xF0, 0x3F, 0xF8, 0x7F, 0xF0, 0x3F, 0xE0, 0x1F, 0xF8, 0x3F, 0xC0, 0x0F, 0xF8,
    0x3F, 0x80, 0x07, 0xF8, 0x3F, 0x80, 0x07, 0xF8, 0x1F, 0x00, 0x07, 0xF8, 0x00, 0x00, 0x07, 0xF8, 0x00, 0x00, 0x07,
    0xF8, 0x00, 0x00, 0x0F, 0xF0, 0x00, 0x00, 0x1F, 0xF0, 0x00, 0x1F, 0xFF, 0xE0, 0x00, 0x3F, 0xFF, 0xC0, 0x00, 0x3F,
    0xFF, 0x80, 0x00, 0x3F, 0xFE, 0x00, 0x00, 0x3F, 0xFF, 0x80, 0x00, 0x3F, 0xFF, 0xC0, 0x00, 0x1F, 0xFF, 0xE0, 0x00,
    0x00, 0x3F, 0xF0, 0x00, 0x00, 0x0F, 0xF8, 0x00, 0x00, 0x07, 0xF8, 0x00, 0x00, 0x07, 0xFC, 0x00, 0x00, 0x03, 0xFC,
    0x3E, 0x00, 0x03, 0xFC, 0x7F, 0x00, 0x07, 0xFC, 0x7F, 0x80, 0x07, 0xFC, 0x7F, 0x80, 0x07, 0xF8, 0x7F, 0xC0, 0x1F,
    0xF8, 0x3F, 0xF0, 0x7F, 0xF8, 0x3F, 0xFF, 0xFF, 0xF0, 0x1F, 0xFF, 0xFF, 0xE0, 0x0F, 0xFF, 0xFF, 0xC0, 0x07, 0xFF,
    0xFF, 0x80, 0x03, 0xFF, 0xFF, 0x00, 0x00, 0xFF, 0xF8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x7F, 0xC0, 0x00,
    0x00, 0x00, 0xFF, 0xE0, 0x00, 0x00, 0x00, 0xFF, 0xE0, 0x00, 0x00, 0x01, 0xFF, 0xE0, 0x00, 0x00, 0x03, 0xFF, 0xE0,
    0x00, 0x00, 0x07, 0xFF, 0xE0, 0x00, 0x00, 0x07, 0xFF, 0xE0, 0x00, 0x00, 0x0F, 0xFF, 0xE0, 0x00, 0x00, 0x1F, 0xFF,
    0xE0, 0x00, 0x00, 0x1F, 0xFF, 0xE0, 0x00, 0x00, 0x3F, 0xDF, 0xE0, 0x00, 0x00, 0x7F, 0xDF, 0xE0, 0x00, 0x00, 0x7F,
    0x9F, 0xE0, 0x00, 0x00, 0xFF, 0x1F, 0xE0, 0x00, 0x01, 0xFF, 0x1F, 0xE0, 0x00, 0x01, 0xFE, 0x1F, 0xE0, 0x00, 0x03,
    0xFC, 0x1F, 0xE0, 0x00, 0x07, 0xFC, 0x1F, 0xE0, 0x00, 0x07, 0xF8, 0x1F, 0xE0, 0x00, 0x0F, 0xF0, 0x1F, 0xE0, 0x00,
    0x1F, 0xE0, 0x1F, 0xE0, 0x00, 0x3F, 0xE0, 0x1F, 0xE0, 0x00, 0x3F, 0xC0, 0x1F, 0xE0, 0x00, 0x7F, 0x80, 0x1F, 0xE0,
    0x00, 0xFF, 0x80, 0x1F, 0xE0, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0x80, 0xFF, 0xFF, 0xFF,
    0xFF, 0x80, 0xFF, 0xFF, 0xFF, 0xFF, 0x80, 0xFF, 0xFF, 0xFF, 0xFF, 0x80, 0xFF, 0xFF, 0xFF, 0xFF, 0x80, 0x7F, 0xFF,
    0xFF, 0xFF, 0x00, 0x00, 0x00, 0x1F, 0xE0, 0x00, 0x00, 0x00, 0x1F, 0xE0, 0x00, 0x00, 0x00, 0x1F, 0xE0, 0x00, 0x00,
    0x00, 0x1F, 0xE0, 0x00, 0x00, 0x00, 0x1F, 0xE0, 0x00, 0x00, 0x00, 0x1F, 0xE0, 0x00, 0x00, 0x00, 0x1F, 0xE0, 0x00,
    0x00, 0x00, 0x0F, 0xC0, 0x00, 0x07, 0xFF, 0xFF, 0xC0, 0x0F, 0xFF, 0xFF, 0xE0, 0x0F, 0xFF, 0xFF, 0xE0, 0x0F, 0xFF,
    0xFF, 0xE0, 0x0F, 0xFF, 0xFF, 0xE0, 0x0F, 0xFF, 0xFF, 0xE0, 0x1F, 0xFF, 0xFF, 0xC0, 0x1F, 0xC0, 0x00, 0x00, 0x1F,
    0xC0, 0x00, 0x00, 0x1F, 0xC0, 0x00, 0x00, 0x1F, 0x80, 0x00, 0x00, 0x1F, 0x80, 0x00, 0x00, 0x1F, 0x80, 0x00, 0x00,
    0x3F, 0x87, 0xF8, 0x00, 0x3F, 0x9F, 0xFE, 0x00, 0x3F, 0xBF, 0xFF, 0x80, 0x3F, 0xFF, 0xFF, 0xC0, 0x3F, 0xFF, 0xFF,
    0xE0, 0x3F, 0xFF, 0xFF, 0xF0, 0x7F, 0xFF, 0xFF, 0xF0, 0x7F, 0xF0, 0x1F, 0xF8, 0x7F, 0xC0, 0x0F, 0xF8, 0x3F, 0x80,
    0x07, 0xFC, 0x00, 0x00, 0x07, 0xFC, 0x00, 0x00, 0x03, 0xFC, 0x00, 0x00, 0x03, 0xFC, 0x00, 0x00, 0x03, 0xFC, 0x00,
    0x00, 0x03, 0xFC, 0x3E, 0x00, 0x03, 0xFC, 0x7F, 0x00, 0x03, 0xFC, 0x7F, 0x80, 0x07, 0xF8, 0x7F, 0x80, 0x0F, 0xF8,
    0x7F, 0xC0, 0x1F, 0xF8, 0x3F, 0xF0, 0x7F, 0xF0, 0x1F, 0xFF, 0xFF, 0xF0, 0x1F, 0xFF, 0xFF, 0xE0, 0x0F, 0xFF, 0xFF,
    0xC0, 0x07, 0xFF, 0xFF, 0x80, 0x01, 0xFF, 0xFE, 0x00, 0x00, 0x7F, 0xF8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x03, 0xFF, 0xC0, 0x00, 0x0F, 0xFF, 0xE0, 0x00, 0x3F, 0xFF, 0xE0, 0x00, 0x7F, 0xFF, 0xE0, 0x01,
    0xFF, 0xFF, 0xE0, 0x03, 0xFF, 0xFF, 0xE0, 0x07, 0xFF, 0xFF, 0xC0, 0x07, 0xFF, 0x00, 0x00, 0x0F, 0xFC, 0x00, 0x00,
    0x1F, 0xF8, 0x00, 0x00, 0x1F, 0xF0, 0x00, 0x00, 0x3F, 0xE0, 0x00, 0x00, 0x3F, 0xE0, 0x00, 0x00, 0x3F, 0xC0, 0xE0,
    0x00, 0x7F, 0xC7, 0xFF, 0x00, 0x7F, 0x9F, 0xFF, 0xC0, 0x7F, 0xBF, 0xFF, 0xE0, 0x7F, 0xFF, 0xFF, 0xF0, 0xFF, 0xFF,
    0xFF, 0xF8, 0xFF, 0xFF, 0xFF, 0xF8, 0xFF, 0xF8, 0x1F, 0xFC, 0xFF, 0xF0, 0x07, 0xFC, 0xFF, 0xE0, 0x03, 0xFC, 0xFF,
    0xC0, 0x03, 0xFE, 0xFF, 0xC0, 0x01, 0xFE, 0xFF, 0xC0, 0x01, 0xFE, 0x7F, 0x80, 0x01, 0xFE, 0x7F, 0x80, 0x01, 0xFE,
    0x7F, 0xC0, 0x01, 0xFE, 0x7F, 0xC0, 0x01, 0xFE, 0x3F, 0xC0, 0x03, 0xFC, 0x3F, 0xE0, 0x07, 0xFC, 0x3F, 0xF0, 0x0F,
    0xFC, 0x1F, 0xFC, 0x3F, 0xF8, 0x0F, 0xFF, 0xFF, 0xF0, 0x0F, 0xFF, 0xFF, 0xF0, 0x07, 0xFF, 0xFF, 0xE0, 0x01, 0xFF,
    0xFF, 0xC0, 0x00, 0xFF, 0xFF, 0x00, 0x00, 0x3F, 0xFC, 0x00, 0x00, 0x00, 0x00, 0x00, 0x7F, 0xFF, 0xFF, 0xE0, 0xFF,
    0xFF, 0xFF, 0xF0, 0xFF, 0xFF, 0xFF, 0xF0, 0xFF, 0xFF, 0xFF, 0xF0, 0xFF, 0xFF, 0xFF, 0xF0, 0xFF, 0xFF, 0xFF, 0xF0,
    0x7F, 0xFF, 0xFF, 0xF0, 0x00, 0x00, 0x1F, 0xE0, 0x00, 0x00, 0x3F, 0xC0, 0x00, 0x00, 0x7F, 0x80, 0x00, 0x00, 0xFF,
    0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x01, 0xFE, 0x00, 0x00, 0x03, 0xFC, 0x00, 0x00, 0x03, 0xFC, 0x00, 0x00, 0x07,
    0xF8, 0x00, 0x00, 0x07, 0xF8, 0x00, 0x00, 0x0F, 0xF0, 0x00, 0x00, 0x0F, 0xF0, 0x00, 0x00, 0x1F, 0xE0, 0x00, 0x00,
    0x1F, 0xE0, 0x00, 0x00, 0x3F, 0xC0, 0x00, 0x00, 0x3F, 0xC0, 0x00, 0x00, 0x3F, 0xC0, 0x00, 0x00, 0x7F, 0x80, 0x00,
    0x00, 0x7F, 0x80, 0x00, 0x00, 0x7F, 0x80, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00, 0xFF, 0x00, 0x00, 0x00, 0xFF, 0x00,
    0x00, 0x01, 0xFF, 0x00, 0x00, 0x01, 0xFE, 0x00, 0x00, 0x01, 0xFE, 0x00, 0x00, 0x01, 0xFE, 0x00, 0x00, 0x01, 0xFE,
    0x00, 0x00, 0x01, 0xFE, 0x00, 0x00, 0x03, 0xFE, 0x00, 0x00, 0x03, 0xFE, 0x00, 0x00, 0x03, 0xFC, 0x00, 0x00, 0x01,
    0xF8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x7F, 0xF8, 0x00, 0x03, 0xFF, 0xFE, 0x00, 0x07, 0xFF, 0xFF, 0x80,
    0x0F, 0xFF, 0xFF, 0xC0, 0x1F, 0xFF, 0xFF, 0xE0, 0x3F, 0xFF, 0xFF, 0xE0, 0x3F, 0xF0, 0x7F, 0xF0, 0x7F, 0xC0, 0x1F,
    0xF0, 0x7F, 0x80, 0x0F, 0xF0, 0x7F, 0x80, 0x07, 0xF0, 0x7F, 0x80, 0x07, 0xF0, 0x7F, 0x80, 0x07, 0xF0, 0x7F, 0x80,
    0x07, 0xF0, 0x7F, 0x80, 0x0F, 0xF0, 0x3F, 0xC0, 0x1F, 0xF0, 0x3F, 0xF0, 0x7F, 0xE0, 0x1F, 0xFF, 0xFF, 0xC0, 0x0F,
    0xFF, 0xFF, 0x80, 0x03, 0xFF, 0xFE, 0x00, 0x03, 0xFF, 0xFE, 0x00, 0x0F, 0xFF, 0xFF, 0x80, 0x1F, 0xFF, 0xFF, 0xC0,
    0x3F, 0xF0, 0x3F, 0xE0, 0x7F, 0xC0, 0x1F, 0xF0, 0x7F, 0x80, 0x0F, 0xF8, 0xFF, 0x00, 0x07, 0xF8, 0xFF, 0x00, 0x07,
    0xF8, 0xFF, 0x00, 0x03, 0xF8, 0xFF, 0x00, 0x03, 0xF8, 0xFF, 0x00, 0x07, 0xF8, 0xFF, 0x00, 0x07, 0xF8, 0xFF, 0x80,
    0x0F, 0xF8, 0xFF, 0xC0, 0x1F, 0xF8, 0x7F, 0xF0, 0x7F, 0xF8, 0x7F, 0xFF, 0xFF, 0xF0, 0x3F, 0xFF, 0xFF, 0xE0, 0x1F,
    0xFF, 0xFF, 0xC0, 0x0F, 0xFF, 0xFF, 0x80, 0x03, 0xFF, 0xFE, 0x00, 0x00, 0xFF, 0xF8, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x7F, 0xF8, 0x00, 0x01, 0xFF, 0xFE, 0x00, 0x07, 0xFF, 0xFF, 0x00, 0x0F, 0xFF, 0xFF,
    0xC0, 0x1F, 0xFF, 0xFF, 0xE0, 0x1F, 0xFF, 0xFF, 0xE0, 0x3F, 0xF8, 0x7F, 0xF0, 0x3F, 0xE0, 0x1F, 0xF8, 0x7F, 0xC0,
    0x0F, 0xF8, 0x7F, 0x80, 0x07, 0xF8, 0x7F, 0x80, 0x07, 0xFC, 0xFF, 0x00, 0x07, 0xFC, 0xFF, 0x00, 0x03, 0xFC, 0xFF,
    0x00, 0x03, 0xFE, 0xFF, 0x00, 0x03, 0xFE, 0xFF, 0x00, 0x07, 0xFE, 0xFF, 0x80, 0x07, 0xFE, 0x7F, 0xC0, 0x0F, 0xFE,
    0x7F, 0xC0, 0x1F, 0xFE, 0x7F, 0xF0, 0x3F, 0xFE, 0x3F, 0xFF, 0xFF, 0xFE, 0x3F, 0xFF, 0xFF, 0xFE, 0x1F, 0xFF, 0xFF,
    0xFC, 0x0F, 0xFF, 0xFB, 0xFC, 0x07, 0xFF, 0xF3, 0xFC, 0x01, 0xFF, 0xC7, 0xFC, 0x00, 0x0E, 0x07, 0xF8, 0x00, 0x00,
    0x07, 0xF8, 0x00, 0x00, 0x0F, 0xF8, 0x00, 0x00, 0x1F, 0xF0, 0x00, 0x00, 0x3F, 0xF0, 0x00, 0x00, 0x7F, 0xE0, 0x00,
    0x01, 0xFF, 0xC0, 0x07, 0xFF, 0xFF, 0xC0, 0x0F, 0xFF, 0xFF, 0x80, 0x0F, 0xFF, 0xFF, 0x00, 0x0F, 0xFF, 0xFE, 0x00,
    0x0F, 0xFF, 0xF8, 0x00, 0x0F, 0xFF, 0xE0, 0x00, 0x07, 0xFF, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3F,
    0x00, 0x7F, 0x80, 0x7F, 0x80, 0x7F, 0x80, 0x7F, 0x80, 0x7F, 0x80, 0x7F, 0x80, 0x3F, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x3F, 0x00, 0x7F, 0x80, 0x7F, 0x80, 0x7F, 0x80, 0x7F, 0x80, 0x7F, 0x80, 0x7F, 0x80, 0x3F, 0x00, 0x00, 0x00,
    0x7F, 0xFF, 0xE0, 0xFF, 0xFF, 0xF0, 0xFF, 0xFF, 0xF0, 0xFF, 0xFF, 0xF0, 0xFF, 0xFF, 0xF0, 0xFF, 0xFF, 0xF0, 0x7F,
    0xFF, 0xE0,
};
static const ZenixClockGlyph kZenixClockGlyphs[12] = {
    {'0', 33, 42, 2, 41, 37, 0},    {'1', 16, 40, 2, 40, 23, 210},  {'2', 29, 41, 3, 41, 35, 290},
    {'3', 30, 42, 3, 41, 36, 454},  {'4', 33, 40, 2, 40, 38, 622},  {'5', 30, 41, 3, 40, 36, 822},
    {'6', 31, 42, 3, 41, 37, 986},  {'7', 28, 40, 2, 40, 32, 1154}, {'8', 29, 42, 3, 41, 35, 1314},
    {'9', 31, 42, 3, 41, 37, 1482}, {':', 9, 30, 4, 29, 18, 1650},  {'-', 20, 7, 6, 21, 32, 1710},
};
static void drawZenixHugeClock(const GfxRenderer& renderer, const int x, const int topY, const char* text) {
  if (!text || !text[0]) return;
  auto findGlyph = [](char c) -> const ZenixClockGlyph* {
    for (size_t i = 0; i < sizeof(kZenixClockGlyphs) / sizeof(kZenixClockGlyphs[0]); ++i) {
      if (kZenixClockGlyphs[i].ch == c) return &kZenixClockGlyphs[i];
    }
    return nullptr;
  };
  int maxTop = 0;
  for (const char* p = text; *p; ++p) {
    if (const auto* g = findGlyph(*p)) {
      if (g->top > maxTop) maxTop = g->top;
    }
  }
  int penX = x;
  const int baseline = topY + maxTop;
  for (const char* p = text; *p; ++p) {
    const auto* g = findGlyph(*p);
    if (!g) continue;
    const int bpr = (g->w + 7) / 8;
    const int gx = penX + g->xoff;
    const int gy = baseline - g->top;
    for (int y = 0; y < g->h; ++y) {
      const int rowOff = g->offset + y * bpr;
      int runStart = -1;
      for (int x2 = 0; x2 <= g->w; ++x2) {
        const bool on = (x2 < g->w) && ((kZenixClockBitmap[rowOff + (x2 >> 3)] & (0x80 >> (x2 & 7))) != 0);
        if (on && runStart < 0)
          runStart = x2;
        else if (!on && runStart >= 0) {
          renderer.fillRect(gx + runStart, gy + y, x2 - runStart, 1, true);
          runStart = -1;
        }
      }
    }
    penX += g->adv;
  }
}

// Black top bar of the Halo screens. Returns nothing; the caller draws its title on it.
static void drawHaloHeaderBar(const GfxRenderer& renderer) {
  const int w = renderer.getScreenWidth();
  renderer.fillRect(0, 0, w, kHaloHeaderH - 2, true);
  renderer.fillRect(0, kHaloHeaderH - 2, w, 1, false);
  renderer.fillRect(0, kHaloHeaderH - 1, w, 1, true);
  drawHaloBattery(renderer, w - 14, (kHaloHeaderH - zenixLineH(renderer, UI_10_FONT_ID)) / 2,
                  powerManager.getBatteryPercentage(), false);
}

// Title bar of the Zenix sub-pages; Halo gets its own HUD version.
static void drawZenixSubHeader(const GfxRenderer& renderer, const char* title, const char* hudTag) {
  const int w = renderer.getScreenWidth();
  if (!isHaloTheme()) {
    char buf[64];
    snprintf(buf, sizeof(buf), "<  %s", title);
    renderer.drawText(UI_12_FONT_ID, 16, 14, buf, true, EpdFontFamily::BOLD);
    drawZenixBattery(renderer, w - 16, 16, powerManager.getBatteryPercentage());
    renderer.drawLine(0, 52, w, 52, true);
    return;
  }
  drawHaloHeaderBar(renderer);
  for (int t = 0; t < 3; ++t) {
    renderer.drawLine(24 + t, 17, 15 + t, 26, false);
    renderer.drawLine(15 + t, 26, 24 + t, 35, false);
  }
  renderer.drawText(UI_12_FONT_ID, 40, (kHaloHeaderH - zenixLineH(renderer, UI_12_FONT_ID)) / 2, title, false,
                    EpdFontFamily::BOLD);
  const int tagX = w - 96 - x4halo::textWidth(hudTag);
  if (tagX > 40 + renderer.getTextWidth(UI_12_FONT_ID, title, EpdFontFamily::BOLD) + 14) {
    x4halo::drawText(renderer, tagX, 20, hudTag, false);
  }
}

void HomeActivity::renderHaloHome() {
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();
  X4ProRuntime::loadStats();
  X4ProRuntime::rollDayIfNeeded(X4ProRuntime::currentEpochDay());
  const auto& st = X4ProRuntime::state();
  const x4halo::Rank rank = x4halo::rankFor(st.totalMinutes);

  // 1) Header: emblem, UNSC, reading rank, battery
  drawHaloHeaderBar(renderer);
  drawHaloEmblem24(renderer, 12, 14, true);
  renderer.fillRect(44, 15, 1, 22, false);
  x4halo::drawText(renderer, 54, 14, "UNSC", false, true);
  const int rankX = 54 + x4halo::textWidth("UNSC", true) + 22;
  x4halo::drawInsignia(renderer, rankX, 14, rank.level, false);
  x4halo::drawText(renderer, rankX + 32, 20, rank.name, false);

  // 2) Artwork from the SD card
  if (!x4halo::drawDitheredBmp(renderer, "/.crosspoint/themes/halo/home-hero.bmp", 0, kHaloHeaderH, w, kHaloHeroH) &&
      !x4halo::drawDitheredBmp(renderer, "/themes/halo/home-hero.bmp", 0, kHaloHeaderH, w, kHaloHeroH)) {
    renderer.drawCenteredText(SMALL_FONT_ID, 238, "Chép home-hero.bmp vào", true);
    renderer.drawCenteredText(SMALL_FONT_ID, 258, "/.crosspoint/themes/halo/", true);
  }

  // 3) Clock and date plates
  char clock[16] = "--:--";
  char date[40] = "Chưa đặt giờ";
  const time_t nowSec = X4ProRuntime::wallClockNow();
  if (X4ProRuntime::isRtcValid(nowSec)) {
    struct tm lt{};
    localtime_r(&nowSec, &lt);
    snprintf(clock, sizeof(clock), "%02d:%02d", lt.tm_hour, lt.tm_min);
    static const char* kDays[7] = {"Chủ Nhật", "Thứ Hai", "Thứ Ba", "Thứ Tư", "Thứ Năm", "Thứ Sáu", "Thứ Bảy"};
    snprintf(date, sizeof(date), "%s, %02d/%02d/%04d", kDays[lt.tm_wday % 7], lt.tm_mday, lt.tm_mon + 1,
             lt.tm_year + 1900);
    gZenixShownMinute = nowSec / 60;
  }
  const int clockW = x4halo::textWidth(clock, true, 2) + 28;
  x4halo::fillChamfer(renderer, 14, kHaloHeaderH + 12, clockW, 48, 10);
  x4halo::drawText(renderer, 28, kHaloHeaderH + 23, clock, false, true, 2);
  const int dateW = renderer.getTextWidth(SMALL_FONT_ID, date, EpdFontFamily::BOLD) + 24;
  x4halo::fillChamfer(renderer, 14, kHaloHeaderH + 66, dateW, 26, 6);
  drawZenixPillText(renderer, SMALL_FONT_ID, 14, kHaloHeaderH + 66, dateW, 26, date, false, EpdFontFamily::BOLD);

  // Running Pomodoro, top right of the artwork
  const std::string pomo = X4ProRuntime::pomodoroValueLabel();
  if (st.pomoRunning && st.pomoMinutes > 0) {
    const std::string label = (st.pomoInBreak ? std::string("Nghỉ ") : std::string("Tập trung ")) +
                              std::to_string((std::max<long>(0, st.pomoRemainSec) + 59) / 60) + " phút";
    const int pomoW = renderer.getTextWidth(SMALL_FONT_ID, label.c_str(), EpdFontFamily::BOLD) + 24;
    x4halo::fillChamfer(renderer, w - 14 - pomoW, kHaloHeaderH + 12, pomoW, 30, 7);
    drawZenixPillText(renderer, SMALL_FONT_ID, w - 14 - pomoW, kHaloHeaderH + 12, pomoW, 30, label.c_str(), false,
                      EpdFontFamily::BOLD);
  }

  // 4) Mission card: the book being read
  const int cardX = 14, cardW = w - 28;
  x4halo::fillChamfer(renderer, cardX, kHaloCardY, cardW, kHaloCardH, 14, false);
  x4halo::frameChamfer(renderer, cardX, kHaloCardY, cardW, kHaloCardH, 14, 2);
  const int tabW = x4halo::textWidth("MISSION") + 24;
  x4halo::fillChamfer(renderer, cardX + 14, kHaloCardY + 8, tabW, 23, 5);
  x4halo::drawText(renderer, cardX + 26, kHaloCardY + 13, "MISSION", false);
  const int titleY = kHaloCardY + 38;
  if (hasContinueReading && !recentBooks.empty()) {
    const int pct = std::clamp(continueReadingProgress, 0, 100);
    char pctText[8];
    snprintf(pctText, sizeof(pctText), "%d%%", pct);
    x4halo::drawText(renderer, cardX + cardW - 16 - x4halo::textWidth(pctText), kHaloCardY + 13, pctText);
    const std::string title =
        renderer.truncatedText(UI_12_FONT_ID, recentBooks[0].title.c_str(), cardW - 32, EpdFontFamily::BOLD);
    renderer.drawText(UI_12_FONT_ID, cardX + 16, titleY, title.c_str(), true, EpdFontFamily::BOLD);
    char left[32] = "";
    if (pct >= 100) {
      snprintf(left, sizeof(left), "Hoàn thành");
    } else if (gZenixMinutesLeft >= 60) {
      snprintf(left, sizeof(left), "còn %dh%02d", gZenixMinutesLeft / 60, gZenixMinutesLeft % 60);
    } else if (gZenixMinutesLeft > 0) {
      snprintf(left, sizeof(left), "còn %d phút", gZenixMinutesLeft);
    }
    const int leftW = left[0] ? renderer.getTextWidth(SMALL_FONT_ID, left) + 12 : 0;
    x4halo::segmentBar(renderer, cardX + 16, kHaloCardY + 76, cardW - 32 - leftW, 12, 20, pct * 20 / 100);
    if (left[0]) {
      renderer.drawText(SMALL_FONT_ID, cardX + cardW - 16 - leftW + 12,
                        kHaloCardY + 82 - zenixLineH(renderer, SMALL_FONT_ID) / 2, left, true);
    }
  } else {
    renderer.drawText(UI_12_FONT_ID, cardX + 16, titleY, "Chưa có nhiệm vụ", true, EpdFontFamily::BOLD);
    renderer.drawText(UI_10_FONT_ID, cardX + 16, titleY + 34, "Mở Thư viện để chọn sách", true);
  }

  // 5) Shields: today's reading against the daily goal
  const uint32_t goal = std::max<uint32_t>(1, st.dailyGoalMinutes);
  const bool full = st.todayMinutes >= goal;
  x4halo::drawText(renderer, 16, kHaloShieldY + 7, full ? "SHIELDS FULL" : "SHIELDS");
  char goalText[40];
  snprintf(goalText, sizeof(goalText), "%lu/%lu phút  ·  %lu ngày liên tiếp",
           static_cast<unsigned long>(st.todayMinutes), static_cast<unsigned long>(goal),
           static_cast<unsigned long>(X4ProRuntime::currentStreak()));
  renderer.drawText(SMALL_FONT_ID, w - 16 - renderer.getTextWidth(SMALL_FONT_ID, goalText), kHaloShieldY + 4, goalText,
                    true);
  x4halo::segmentBar(renderer, 16, kHaloShieldY + 28, w - 32, 18, 10,
                     static_cast<int>(std::min<uint32_t>(10, st.todayMinutes * 10 / goal)));

  // 6) Menu
  static const char* kLabels[5] = {"Gần đây", "Thư viện", "Từ vựng", "Thống kê", "Thêm"};
  renderer.fillRect(0, kHaloMenuY - 2, w, 2, true);
  for (int i = 0; i < 5; ++i) {
    const int ry = kHaloMenuY + i * kHaloRowH;
    if (i == 0) {
      // Clock in a chamfered plate, matching the HUD icons
      const int iy = ry + (kHaloRowH - 32) / 2;
      x4halo::frameChamfer(renderer, 21, iy + 1, 30, 30, 9, 3);
      renderer.fillRect(35, iy + 8, 3, 10, true);
      renderer.fillRect(35, iy + 15, 9, 3, true);
    } else {
      x4halo::drawIcon(renderer, i, 20, ry + (kHaloRowH - 32) / 2);
    }
    renderer.drawText(UI_12_FONT_ID, 68, ry + (kHaloRowH - zenixLineH(renderer, UI_12_FONT_ID)) / 2, kLabels[i], true,
                      EpdFontFamily::BOLD);
    drawHaloChevron(renderer, w - 26, ry + kHaloRowH / 2, 6, true);
    if (i < 4) renderer.drawLine(68, ry + kHaloRowH - 1, w - 20, ry + kHaloRowH - 1, true);
  }

  // 7) Footer: distance to the next rank, and the weather if enabled
  const int fy = h - 38;
  renderer.drawLine(16, fy, w - 16, fy, true);
  char next[64];
  if (rank.nextMinutes > st.totalMinutes) {
    const uint32_t left = rank.nextMinutes - st.totalMinutes;
    snprintf(next, sizeof(next), "Còn %luh%02lu đọc để lên %s", static_cast<unsigned long>(left / 60),
             static_cast<unsigned long>(left % 60), rank.nextName);
  } else {
    snprintf(next, sizeof(next), "Quân hàm cao nhất: %s", rank.name);
  }
  renderer.drawText(SMALL_FONT_ID, 16, fy + 6, next, true);
  X4ProRuntime::CachedWeather weather;
  if (st.homeWeather && X4ProRuntime::loadCachedWeather(weather) && weather.valid && weather.temp[0] != '\0') {
    std::string wx = weather.temp;
    if (weather.desc[0] != '\0') wx += std::string(" · ") + weather.desc;
    const int room = w - 32 - renderer.getTextWidth(SMALL_FONT_ID, next) - 16;
    // The description only when all of it fits, otherwise just the temperature
    const std::string shown = renderer.getTextWidth(SMALL_FONT_ID, wx.c_str()) <= room ? wx : std::string(weather.temp);
    renderer.drawText(SMALL_FONT_ID, w - 16 - renderer.getTextWidth(SMALL_FONT_ID, shown.c_str()), fy + 6,
                      shown.c_str(), true);
  }
}

void HomeActivity::renderZenixDashboard() {
  X4ProRuntime::loadConfigs();
  if (isDashTheme()) {
    renderReadingBoard();
    return;
  }
  if (isHaloTheme()) {
    renderHaloHome();
    return;
  }
  const int w = renderer.getScreenWidth();

  // 1) Top strip: CrossPoint + battery % (Pomodoro pill sits inline right of weather)
  renderer.drawText(SMALL_FONT_ID, 16, 10, "CrossPoint", true);
  drawZenixBattery(renderer, w - 16, 8, powerManager.getBatteryPercentage());

  // 2) Hero clock + date
  char clockBuf[16] = "--:--";
  char dateBuf[32] = "";
  const char* dayName = "";
  const time_t nowSec = X4ProRuntime::wallClockNow();
  if (X4ProRuntime::isRtcValid(nowSec)) {
    struct tm localTm{};
    localtime_r(&nowSec, &localTm);
    snprintf(clockBuf, sizeof(clockBuf), "%02d:%02d", localTm.tm_hour, localTm.tm_min);
    snprintf(dateBuf, sizeof(dateBuf), "%02d/%02d", localTm.tm_mday, localTm.tm_mon + 1);
    static const char* kDays[7] = {"Chủ Nhật", "Thứ Hai", "Thứ Ba", "Thứ Tư", "Thứ Năm", "Thứ Sáu", "Thứ Bảy"};
    dayName = kDays[localTm.tm_wday % 7];
  }
  drawZenixHugeClock(renderer, 16, 36, clockBuf);
  if (X4ProRuntime::isRtcValid(nowSec)) gZenixShownMinute = nowSec / 60;
  int pomoAnchorX = 202;
  {
    X4ProRuntime::CachedWeather hw;
    if (X4ProRuntime::state().homeWeather && X4ProRuntime::loadCachedWeather(hw) && hw.valid && hw.temp[0] != '\0') {
      const int wx = 202, wy = 52;
      bool isNightWx = false;
      if (X4ProRuntime::isRtcValid(nowSec)) {
        struct tm wxTm{};
        localtime_r(&nowSec, &wxTm);
        isNightWx = (wxTm.tm_hour < 6 || wxTm.tm_hour >= 18);
      }
      if (hw.code == 0 && !isNightWx) {
        // Clear sun
        renderer.drawRoundedRect(wx + 5, wy - 2, 14, 14, 2, 7, true);
        renderer.drawLine(wx + 12, wy - 6, wx + 12, wy - 4, true);
        renderer.drawLine(wx + 12, wy + 14, wx + 12, wy + 16, true);
        renderer.drawLine(wx + 1, wy + 5, wx + 3, wy + 5, true);
        renderer.drawLine(wx + 21, wy + 5, wx + 23, wy + 5, true);
      } else if (hw.code <= 2 && isNightWx) {
        // Crescent moon at night (clear / partly cloudy)
        renderer.drawRoundedRect(wx + 5, wy - 2, 14, 14, 2, 7, true);
        renderer.fillRoundedRect(wx + 10, wy - 4, 12, 12, 6, Color::White);
      } else {
        // Cloud (with peeking sun ray for code 1..2 daytime, rain >=51, bolt >=95)
        if (hw.code <= 2) {
          renderer.drawRoundedRect(wx + 11, wy - 5, 11, 11, 2, 5, true);
          renderer.drawLine(wx + 16, wy - 9, wx + 16, wy - 7, true);
          renderer.drawLine(wx + 24, wy, wx + 26, wy, true);
          renderer.drawLine(wx + 22, wy - 7, wx + 24, wy - 9, true);
        }
        renderer.fillRoundedRect(wx + 1, wy + 1, 20, 12, 6, Color::White);
        renderer.fillRoundedRect(wx + 5, wy - 2, 11, 8, 4, Color::White);
        renderer.drawRoundedRect(wx, wy + 1, 22, 12, 2, 6, true);
        renderer.drawRoundedRect(wx + 4, wy - 2, 12, 8, 2, 4, true);
        renderer.fillRect(wx + 5, wy + 3, 10, 4, false);
        if (hw.code >= 95) {
          renderer.drawLine(wx + 12, wy + 13, wx + 9, wy + 17, true);
          renderer.drawLine(wx + 9, wy + 17, wx + 13, wy + 17, true);
          renderer.drawLine(wx + 13, wy + 17, wx + 10, wy + 21, true);
          renderer.drawLine(wx + 5, wy + 15, wx + 4, wy + 18, true);
          renderer.drawLine(wx + 19, wy + 15, wx + 18, wy + 18, true);
        } else if (hw.code >= 51) {
          renderer.drawLine(wx + 6, wy + 15, wx + 5, wy + 18, true);
          renderer.drawLine(wx + 12, wy + 15, wx + 11, wy + 18, true);
          renderer.drawLine(wx + 18, wy + 15, wx + 17, wy + 18, true);
        }
      }
      const int wxTempY = 57 - (zenixLineH(renderer, UI_12_FONT_ID) / 2);
      renderer.drawText(UI_12_FONT_ID, wx + 29, wxTempY, hw.temp, true, EpdFontFamily::BOLD);
      pomoAnchorX = wx + 29 + renderer.getTextWidth(UI_12_FONT_ID, hw.temp, EpdFontFamily::BOLD) + 12;
    }
  }
  {
    const auto& stTop = X4ProRuntime::state();
    if (stTop.pomoRunning && stTop.pomoMinutes > 0) {
      static const uint16_t kZenixPomoIcon12[12] = {0x0F0, 0x060, 0x39C, 0x666, 0xC63, 0xC63,
                                                    0xC73, 0xC13, 0x606, 0x39C, 0x0F0, 0x000};
      const int32_t sec = std::max<int32_t>(0, stTop.pomoRemainSec);
      char pBuf[16];
      snprintf(pBuf, sizeof(pBuf), "%02d:%02d", static_cast<int>(sec / 60), static_cast<int>(sec % 60));
      const bool inBreak = stTop.pomoInBreak;
      const int pTw = renderer.getTextWidth(UI_10_FONT_ID, pBuf, EpdFontFamily::BOLD);
      const int pLh = zenixLineH(renderer, UI_10_FONT_ID);
      const int pbw = 8 + 12 + 5 + pTw + 8;
      const int pbh = 26;
      const int pby = 57 - (pbh / 2);
      int pbx = pomoAnchorX;
      if (dayName[0] != '\0') {
        const int dnwCheck = renderer.getTextWidth(UI_10_FONT_ID, dayName);
        const int dwCheck = renderer.getTextWidth(UI_12_FONT_ID, dateBuf, EpdFontFamily::BOLD);
        const int dayLeft = w - 16 - std::max(dnwCheck, dwCheck);
        if (pbx + pbw > dayLeft - 8) pbx = std::max(180, dayLeft - 8 - pbw);
      }
      if (inBreak) {
        renderer.fillRoundedRect(pbx, pby, pbw, pbh, 13, Color::White);
        renderer.drawRoundedRect(pbx, pby, pbw, pbh, 1, 13, true);
      } else {
        renderer.fillRoundedRect(pbx, pby, pbw, pbh, 13, Color::Black);
      }
      const int ix = pbx + 8;
      const int iy = pby + (pbh - 12) / 2;
      for (int row = 0; row < 12; ++row) {
        const uint16_t bits = kZenixPomoIcon12[row];
        for (int col = 0; col < 12; ++col) {
          if (bits & (1U << (11 - col))) renderer.fillRect(ix + col, iy + row, 1, 1, inBreak);
        }
      }
      renderer.drawText(UI_10_FONT_ID, ix + 12 + 5, pby + (pbh - pLh) / 2, pBuf, inBreak, EpdFontFamily::BOLD);
    }
  }
  if (dayName[0] != '\0') {
    const int dnw = renderer.getTextWidth(UI_10_FONT_ID, dayName);
    const int dLh = zenixLineH(renderer, UI_10_FONT_ID);
    const int dateLh = zenixLineH(renderer, UI_12_FONT_ID);
    // Align day/date visually inside the clock ink band (top y=36, baseline y=77).
    // Ubuntu 10 ascender=21, Ubuntu 12 ascender=25; digits have no descenders.
    const int dayY = 32;
    const int dateY = 52;
    (void)dLh;
    (void)dateLh;
    renderer.drawText(UI_10_FONT_ID, w - 16 - dnw, dayY, dayName, true);
    const int dw = renderer.getTextWidth(UI_12_FONT_ID, dateBuf, EpdFontFamily::BOLD);
    renderer.drawText(UI_12_FONT_ID, w - 16 - dw, dateY, dateBuf, true, EpdFontFamily::BOLD);
  }

  // 3) Hero "ĐANG ĐỌC" card
  const ZenixHomeLayout lay = zenixHomeLayout();
  const int cardX = 16, cardY = 96, cardW = w - 32, cardH = lay.heroH;
  renderer.drawRoundedRect(cardX, cardY, cardW, cardH, 1, 14, true);

  const int covW = lay.covW, covH = lay.covH;
  const int covX = cardX + 12, covY = cardY + (cardH - covH) / 2;
  // recentBooks is topped up from the library, so it can be non-empty with nothing read yet.
  if (hasContinueReading && !recentBooks.empty()) {
    const auto& cur = recentBooks[0];
    drawZenixBitmapCover(cur.coverBmpPath, covX, covY, covW, covH, cur.title);

    const int tx = covX + covW + 18;
    const int tw = cardX + cardW - tx - 14;
    const int lh10 = zenixLineH(renderer, UI_10_FONT_ID);
    const int lh16 = zenixLineH(renderer, NOTOSANS_16_FONT_ID);

    const int btnX = tx, btnW = tw, btnH = 40;
    const int btnY = cardY + cardH - btnH - 12;
    const int progTxtY = btnY - lh10 - 6;
    const int barY = progTxtY - 14;

    int ty = cardY + 14;
    renderer.drawText(SMALL_FONT_ID, tx, ty, "ĐANG ĐỌC", true);
    drawZenixHeartToggle(renderer, cardX + cardW - 36, cardY + 12, X4ProRuntime::isFavoriteBook(cur.path));
    ty += lh10 - 4;  // tight enough for a two-line title plus the author
    (void)lh16;
    drawZenixWrappedLines(renderer, UI_12_FONT_ID, tx, ty, tw, cur.title, X4ProRuntime::state().homeSuggest ? 2 : 4,
                          EpdFontFamily::BOLD);
    ty += 2;
    const int lhAuth = zenixLineH(renderer, UI_10_FONT_ID);
    if (!cur.author.empty() && ty + lhAuth <= barY - 4) {
      const std::string aShort = renderer.truncatedText(UI_10_FONT_ID, cur.author.c_str(), tw);
      renderer.drawText(UI_10_FONT_ID, tx, ty, aShort.c_str(), true);
    }

    const int pct = std::clamp(continueReadingProgress, 0, 100);
    X4ProRuntime::setLastBookProgress(pct);
    if (pct >= 99 && !X4ProRuntime::isBookFinished(cur.path) && !X4ProRuntime::isAutoFinishBlocked(cur.path)) {
      X4ProRuntime::recordBookFinished(cur.path);
    }
    renderer.drawRoundedRect(tx, barY, tw, 10, 1, 5, true);
    if (pct > 0) {
      renderer.fillRoundedRect(tx + 1, barY + 1, std::max(6, (tw - 2) * pct / 100), 8, 4, Color::Black);
    }
    char pBuf[72];
    const int estMinLeft = gZenixMinutesLeft;
    const std::string goal = X4ProRuntime::finishGoalLabel(cur.path, pct);
    if (!goal.empty()) {
      snprintf(pBuf, sizeof(pBuf), "%d%%  ·  %s", pct, goal.c_str());
    } else if (estMinLeft >= 60) {
      snprintf(pBuf, sizeof(pBuf), "%d%%  ·  ~%dh%02d còn lại", pct, estMinLeft / 60, estMinLeft % 60);
    } else if (estMinLeft > 0) {
      snprintf(pBuf, sizeof(pBuf), "%d%%  ·  ~%d phút còn lại", pct, estMinLeft);
    } else {
      snprintf(pBuf, sizeof(pBuf), "%d%%", pct);
    }
    // Narrow column: drop the percentage (the bar already shows it) before cutting words off.
    const char* fit = pBuf;
    const char* sep = strstr(pBuf, "·  ");
    if (sep && renderer.getTextWidth(UI_10_FONT_ID, pBuf) > tw) fit = sep + strlen("·  ");
    const std::string pShort = renderer.truncatedText(UI_10_FONT_ID, fit, tw);
    renderer.drawText(UI_10_FONT_ID, tx, progTxtY, pShort.c_str(), true);

    renderer.fillRoundedRect(btnX, btnY, btnW, btnH, 20, Color::Black);
    drawZenixPillText(renderer, UI_12_FONT_ID, btnX, btnY, btnW, btnH, "Đọc tiếp >", false, EpdFontFamily::BOLD);
  } else {
    renderer.drawCenteredText(UI_12_FONT_ID, cardY + 96, "Chưa có sách đang đọc", true);
  }

  // 4) "GẦN ĐÂY" | "♥ YÊU THÍCH" toggle + "Xem tất cả >"
  const int recY = lay.recY;
  const int lh12 = zenixLineH(renderer, UI_10_FONT_ID);
  const char* tabRec = "GẦN ĐÂY";
  const char* tabFav = "YÊU THÍCH";
  const int recW = renderer.getTextWidth(UI_10_FONT_ID, tabRec, EpdFontFamily::BOLD);
  renderer.drawText(UI_10_FONT_ID, 16, recY, tabRec, true, !zenixFavTab ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
  if (!zenixFavTab) {
    renderer.fillRect(16, recY + lh12 + 1, recW, 2, true);
  }
  const int favX = 16 + recW + 22;
  drawSmallHeart(renderer, favX, recY + std::max(0, (lh12 - 9) / 2));
  const int favLblW = renderer.getTextWidth(UI_10_FONT_ID, tabFav, EpdFontFamily::BOLD);
  renderer.drawText(UI_10_FONT_ID, favX + 13, recY, tabFav, true,
                    zenixFavTab ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
  if (zenixFavTab) {
    renderer.fillRect(favX, recY + lh12 + 1, favLblW + 13, 2, true);
  }
  const char* seeAll = "Xem tất cả >";
  const int saw = renderer.getTextWidth(SMALL_FONT_ID, seeAll);
  renderer.drawText(SMALL_FONT_ID, w - 16 - saw, recY + 2, seeAll, true);

  const int shelfY = recY + lh12 + 8;
  const int slotW = 104, slotH = 156, gap = (w - 32 - 4 * slotW) / 3;
  if (!zenixFavTab) {
    for (int i = 0; i < 4; ++i) {
      const int sx = 16 + i * (slotW + gap);
      if (static_cast<size_t>(i) < recentBooks.size()) {
        drawZenixBitmapCover(recentBooks[i].coverBmpPath, sx, shelfY, slotW, slotH, recentBooks[i].title);
        if (X4ProRuntime::isFavoriteBook(recentBooks[i].path)) {
          renderer.fillRoundedRect(sx + slotW - 18, shelfY + 3, 15, 14, 4, Color::White);
          renderer.drawRoundedRect(sx + slotW - 18, shelfY + 3, 15, 14, 1, 4, true);
          drawSmallHeart(renderer, sx + slotW - 15, shelfY + 6);
        }
      } else {
        renderer.drawRect(sx, shelfY, slotW, slotH, true);
      }
    }
  } else {
    const auto favs = buildZenixFavShelf();
    if (!favs.empty()) {
      for (size_t i = 0; i < favs.size(); ++i) {
        const int sx = 16 + static_cast<int>(i) * (slotW + gap);
        drawZenixBitmapCover(favs[i].coverBmpPath, sx, shelfY, slotW, slotH, favs[i].title);
      }
    } else {
      renderer.drawRoundedRect(16, shelfY, w - 32, slotH, 1, 12, true);
      const char* msg = "Nhấn giữ sách để thêm vào yêu thích";
      const int mlh = zenixLineH(renderer, UI_12_FONT_ID);
      renderer.drawCenteredText(UI_12_FONT_ID, shelfY + (slotH - mlh) / 2, msg, true);
    }
  }

  if (!X4ProRuntime::state().homeSuggest) {
    for (int i = 0; i < 2; ++i) {
      gZenixPickPath[i].clear();
      gZenixPickTitle[i].clear();
    }
    renderZenixBottomBar();
    return;
  }

  // 5) "NÊN ĐỌC" 2-column suggestion cards (Stats & Vocab live on Lock/Sleep screen + Bottom bar)
  const int sugHdrY = 548;
  const char* sugHdrLbl = "NÊN ĐỌC";
  renderer.drawText(UI_10_FONT_ID, 16, sugHdrY, sugHdrLbl, true, EpdFontFamily::BOLD);
  // Plump rounded 18x18 refresh icon right next to "NÊN ĐỌC" — tap header/icon to shuffle 2 new books
  {
    static const uint32_t kZenixRefreshIcon18[18] = {
        0x00000, 0x00000, 0x00320, 0x01FE0, 0x03FF0, 0x070F0, 0x06078, 0x0E000, 0x0C000,
        0x0C008, 0x0E018, 0x0E018, 0x07038, 0x03CF0, 0x01FE0, 0x00F80, 0x00000, 0x00000,
    };
    const int hdrTw = renderer.getTextWidth(UI_10_FONT_ID, sugHdrLbl, EpdFontFamily::BOLD);
    const int hdrLh = zenixLineH(renderer, UI_10_FONT_ID);
    const int iconX = 16 + hdrTw + 8;
    const int iconY = sugHdrY + std::max(0, (hdrLh - 18) / 2);
    for (int row = 0; row < 18; ++row) {
      const uint32_t bits = kZenixRefreshIcon18[row];
      for (int col = 0; col < 18; ++col) {
        if (bits & (1UL << (17 - col))) renderer.fillRect(iconX + col, iconY + row, 1, 1, true);
      }
    }
  }
  const char* moreLbl = "Xem thêm >";
  const int moreTw = renderer.getTextWidth(SMALL_FONT_ID, moreLbl);
  renderer.drawText(SMALL_FONT_ID, w - 16 - moreTw, sugHdrY + 2, moreLbl, true);

  refreshZenixPicks();
  const auto& pickedBooks = gZenixPickCache;
  const bool pickedOk[2] = {!recentBooks.empty() && gZenixPickCache[0].ok,
                            !recentBooks.empty() && gZenixPickCache[1].ok};

  const int sugY = sugHdrY + lh12 + 2;
  const int sugW = (w - 44) / 2, sugH = 160;
  const int lh10 = zenixLineH(renderer, UI_10_FONT_ID);
  // Open editorial layout: subtle top hairline + center divider (zero heavy boxes competing with Hero card)
  renderer.drawLine(16, sugY - 2, w - 16, sugY - 2, true);
  renderer.drawLine(w / 2, sugY + 10, w / 2, sugY + sugH - 8, true);
  for (int i = 0; i < 2; ++i) {
    const int cx = 16 + i * (sugW + 12);
    if (pickedOk[i]) {
      const auto& b = pickedBooks[i];
      const int mcW = 100, mcH = 150;
      drawZenixBitmapCover(b.coverBmpPath, cx, sugY + sugH - mcH - 6, mcW, mcH, b.title);

      const int coverY = sugY + sugH - mcH - 6;
      const int coverBottom = coverY + mcH;
      const int tx = cx + mcW + 8;
      const int tw = cx + sugW - tx - 2;
      const int lhSm = zenixLineH(renderer, SMALL_FONT_ID);
      const int gH = lhSm + 4;
      const bool hasGenre = !b.genre.empty();
      const int pillY = coverBottom - gH;
      const int textBottom = hasGenre ? (pillY - 6) : (coverBottom - 2);
      const int titleStartY = sugY + 8;
      int ty = titleStartY;
      // Priority 1: full book title (up to 3 lines when author present, 4 lines otherwise)
      const int maxTitleLines = b.author.empty() ? 4 : 3;
      drawZenixWrappedLines(renderer, UI_10_FONT_ID, tx, ty, tw, b.title, maxTitleLines, EpdFontFamily::BOLD);
      ty += 4;
      // Priority 2: author right below title if room remains above the bottom-pinned genre pill
      if (!b.author.empty() && ty + lhSm <= textBottom) {
        const std::string aShort = renderer.truncatedText(SMALL_FONT_ID, b.author.c_str(), tw);
        renderer.drawText(SMALL_FONT_ID, tx, ty, aShort.c_str(), true);
      }
      // Fixed bottom genre pill flush with cover bottom for clean cross-column alignment
      if (hasGenre) {
        const std::string gShort = renderer.truncatedText(SMALL_FONT_ID, b.genre.c_str(), tw - 14);
        const int gW = std::min(tw, renderer.getTextWidth(SMALL_FONT_ID, gShort.c_str()) + 14);
        renderer.drawRoundedRect(tx, pillY, gW, gH, 1, 7, true);
        drawZenixPillText(renderer, SMALL_FONT_ID, tx, pillY, gW, gH, gShort.c_str(), true, EpdFontFamily::REGULAR);
      }
    } else {
      const char* emptyLbl = "Thêm sách để gợi ý";
      const std::string el = renderer.truncatedText(UI_10_FONT_ID, emptyLbl, sugW - 20);
      renderer.drawText(UI_10_FONT_ID, cx + 10, sugY + (sugH - lh10) / 2, el.c_str(), true);
    }
  }

  renderZenixBottomBar();
}

// "Bảng đọc": layout after the Dashboard theme of CrossInk (github.com/uxjulia/CrossInk, MIT),
// rebuilt on this firmware's own statistics.
void HomeActivity::renderReadingBoard() {
  const int w = renderer.getScreenWidth();
  const auto& st = X4ProRuntime::state();
  const bool hasBook = hasContinueReading && !recentBooks.empty();

  const time_t nowSec = X4ProRuntime::wallClockNow();
  const bool clockOk = X4ProRuntime::isRtcValid(nowSec);
  char header[48] = "Bảng đọc";
  if (clockOk) {
    gZenixShownMinute = nowSec / 60;
    struct tm t{};
    localtime_r(&nowSec, &t);
    static const char* kDays[7] = {"Chủ Nhật", "Thứ Hai", "Thứ Ba", "Thứ Tư", "Thứ Năm", "Thứ Sáu", "Thứ Bảy"};
    snprintf(header, sizeof(header), "%s, %02d/%02d  ·  %02d:%02d", kDays[t.tm_wday % 7], t.tm_mday, t.tm_mon + 1,
             t.tm_hour, t.tm_min);
  }
  renderer.drawText(UI_12_FONT_ID, 16, 12, header, true, EpdFontFamily::BOLD);
  drawZenixBattery(renderer, w - 16, 14, powerManager.getBatteryPercentage());
  renderer.drawLine(16, 48, w - 16, 48, true);

  int pct = -1;
  if (hasBook) {
    pct = std::clamp(continueReadingProgress, 0, 100);
    const auto& cur = recentBooks[0];
    drawZenixBitmapCover(cur.coverBmpPath, kDashCoverX, kDashCoverY, kDashCoverW, kDashCoverH, cur.title);
  } else {
    renderer.drawRoundedRect(kDashCoverX, kDashCoverY, kDashCoverW, kDashCoverH, 1, 12, true);
    renderer.drawText(UI_10_FONT_ID, kDashCoverX + 40, kDashCoverY + kDashCoverH / 2, "Chưa có sách đang đọc", true);
  }

  // Figures, right aligned, one per row
  auto duration = [](char* out, const size_t n, const uint32_t mins) {
    if (mins >= 60) {
      snprintf(out, n, "%luh%02lu", static_cast<unsigned long>(mins / 60), static_cast<unsigned long>(mins % 60));
    } else {
      snprintf(out, n, "%lu ph", static_cast<unsigned long>(mins));
    }
  };
  const int right = w - 16;
  const int columnW = right - (kDashCoverX + kDashCoverW + 10);
  const int valueH = zenixLineH(renderer, NOTOSANS_16_FONT_ID);
  int rowY = kDashCoverY + 2;
  auto row = [&](const char* value, const char* label) {
    const int vw = renderer.getTextWidth(NOTOSANS_16_FONT_ID, value, EpdFontFamily::BOLD);
    renderer.drawText(NOTOSANS_16_FONT_ID, right - vw, rowY, value, true, EpdFontFamily::BOLD);
    const std::string l = renderer.truncatedText(SMALL_FONT_ID, label, columnW);
    renderer.drawText(SMALL_FONT_ID, right - renderer.getTextWidth(SMALL_FONT_ID, l.c_str()), rowY + valueH, l.c_str(),
                      true);
    rowY += kDashCoverH / 6;
  };

  char value[32];
  char label[40];
  if (pct >= 0) {
    snprintf(value, sizeof(value), "%d%%", pct);
  } else {
    snprintf(value, sizeof(value), "--");
  }
  row(value, "đã đọc");

  const int minutesLeft = hasBook ? gZenixMinutesLeft : -1;
  if (minutesLeft > 0) {
    duration(value, sizeof(value), static_cast<uint32_t>(minutesLeft));
  } else {
    snprintf(value, sizeof(value), "--");
  }
  row(value, "còn lại");

  duration(value, sizeof(value), st.todayMinutes);
  snprintf(label, sizeof(label), "hôm nay / %lu ph", static_cast<unsigned long>(st.dailyGoalMinutes));
  row(value, label);

  snprintf(value, sizeof(value), "%lu", static_cast<unsigned long>(X4ProRuntime::currentStreak()));
  row(value, "ngày liên tiếp");

  uint32_t week = 0;
  for (int i = 0; i < 7; ++i) week += st.weekMinutes[i];
  duration(value, sizeof(value), week);
  row(value, "7 ngày qua");

  // Finish date at the pace of the last seven days
  snprintf(value, sizeof(value), "--");
  if (clockOk && minutesLeft > 0 && week >= 7) {
    const uint32_t perDay = week / 7;
    const uint32_t days = (static_cast<uint32_t>(minutesLeft) + perDay - 1) / perDay;
    if (days <= 365) {
      const time_t due = nowSec + static_cast<time_t>(days) * 86400;
      struct tm t{};
      localtime_r(&due, &t);
      snprintf(value, sizeof(value), "%02d/%02d", t.tm_mday, t.tm_mon + 1);
    }
  }
  row(value, "dự kiến xong");

  if (hasBook) {
    const auto& cur = recentBooks[0];
    int y = kDashCoverY + kDashCoverH + 14;
    drawZenixWrappedLines(renderer, UI_12_FONT_ID, 16, y, w - 32, cur.title, 2, EpdFontFamily::BOLD);
    const std::string goal = X4ProRuntime::finishGoalLabel(cur.path, pct);
    const std::string sub = !goal.empty() ? (cur.author.empty() ? goal : cur.author + "  ·  " + goal) : cur.author;
    if (!sub.empty()) {
      const std::string s = renderer.truncatedText(UI_10_FONT_ID, sub.c_str(), w - 32);
      renderer.drawText(UI_10_FONT_ID, 16, y, s.c_str(), true);
    }
    renderer.drawRect(16, kDashBtnY - 20, w - 32, 8, true);
    renderer.fillRect(16, kDashBtnY - 20, (w - 32) * pct / 100, 8, true);
    renderer.fillRoundedRect(16, kDashBtnY, w - 32, kDashBtnH, 20, Color::Black);
    drawZenixPillText(renderer, UI_12_FONT_ID, 16, kDashBtnY, w - 32, kDashBtnH, "Đọc tiếp >", false,
                      EpdFontFamily::BOLD);
  }

  X4ProRuntime::CachedWeather wx;
  if (st.homeWeather && X4ProRuntime::loadCachedWeather(wx) && wx.valid && wx.temp[0] != '\0') {
    const std::string line = (wx.city[0] ? std::string(wx.city) + " · " : std::string()) + wx.temp + " " + wx.desc;
    const std::string s = renderer.truncatedText(UI_10_FONT_ID, line.c_str(), w - 32);
    renderer.drawCenteredText(UI_10_FONT_ID, kDashBtnY + kDashBtnH + 6, s.c_str(), true);
  }

  renderZenixBottomBar();
}

static bool fetchOpenMeteoWeatherOnline(std::string& statusOut) {
  statusOut.clear();
  if (ESP.getFreeHeap() < HttpDownloader::MIN_TLS_FREE_HEAP) {
    statusOut = "Bộ nhớ RAM không đủ cho TLS";
    return false;
  }

  X4ProRuntime::WeatherLocationCfg loc;
  // Defaults to Dĩ An; /.crosspoint/weather_cfg.txt overrides it. No GeoIP lookup: it places
  // the reader at the network provider, not where they are.
  X4ProRuntime::loadWeatherLocationCfg(loc);

  const std::string url = std::string("https://api.open-meteo.com/v1/forecast?latitude=") + loc.lat +
                          "&longitude=" + loc.lon +
                          "&current=temperature_2m,relative_humidity_2m,weather_code"
                          "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max"
                          "&timezone=auto&forecast_days=3";

  std::string body;
  body.reserve(2048);
  const bool ok = HttpDownloader::fetchUrl(url, [&](const uint8_t* data, size_t len) -> bool {
    if (body.size() + len > 4096) return false;
    body.append(reinterpret_cast<const char*>(data), len);
    return true;
  });
  if (!ok || body.empty()) {
    statusOut = "Không tải được dữ liệu thời tiết";
    return false;
  }

  auto findNumAt = [&](const char* section, const char* key, int arrIdx, double fallback) -> double {
    const char* s = section ? strstr(body.c_str(), section) : body.c_str();
    if (!s) return fallback;
    const char* k = strstr(s, key);
    if (!k) return fallback;
    k += strlen(key);
    while (*k == ' ' || *k == ':') ++k;
    if (*k == '[') {
      ++k;
      for (int i = 0; i < arrIdx; ++i) {
        k = strchr(k, ',');
        if (!k) return fallback;
        ++k;
      }
    }
    return strtod(k, nullptr);
  };

  const double curT = findNumAt("\"current\":{", "\"temperature_2m\"", 0, 0.0);
  const int curHum = static_cast<int>(findNumAt("\"current\":{", "\"relative_humidity_2m\"", 0, 0.0));
  const int curCode = static_cast<int>(findNumAt("\"current\":{", "\"weather_code\"", 0, 3.0));
  const double dMax0 = findNumAt("\"daily\":{", "\"temperature_2m_max\"", 0, curT);
  const double dMin0 = findNumAt("\"daily\":{", "\"temperature_2m_min\"", 0, curT);
  const int rain0 = static_cast<int>(findNumAt("\"daily\":{", "\"precipitation_probability_max\"", 0, 0.0));
  const double dMax1 = findNumAt("\"daily\":{", "\"temperature_2m_max\"", 1, dMax0);
  const double dMin1 = findNumAt("\"daily\":{", "\"temperature_2m_min\"", 1, dMin0);
  const double dMax2 = findNumAt("\"daily\":{", "\"temperature_2m_max\"", 2, dMax1);
  const double dMin2 = findNumAt("\"daily\":{", "\"temperature_2m_min\"", 2, dMin1);

  X4ProRuntime::CachedWeather w;
  strncpy(w.city, loc.city, sizeof(w.city) - 1);
  snprintf(w.temp, sizeof(w.temp), "%.0f°", curT);
  strncpy(w.desc, X4ProRuntime::wmoWeatherDescVi(curCode), sizeof(w.desc) - 1);
  snprintf(w.hiLo, sizeof(w.hiLo), "Cao %.0f° · thấp %.0f° · mưa %d%%", dMax0, dMin0, rain0);
  snprintf(w.humidity, sizeof(w.humidity), "độ ẩm %d%%", curHum);
  w.code = curCode;

  const time_t nowSec = X4ProRuntime::wallClockNow();
  if (X4ProRuntime::isRtcValid(nowSec)) {
    w.fetchedAt = static_cast<uint32_t>(nowSec);
    struct tm localTm{};
    localtime_r(&nowSec, &localTm);
    snprintf(w.updated, sizeof(w.updated), "%02d:%02d", localTm.tm_hour, localTm.tm_min);
    static const char* kShortDay[7] = {"CN", "T2", "T3", "T4", "T5", "T6", "T7"};
    snprintf(w.day1, sizeof(w.day1), "%s  %.0f°/%.0f°", kShortDay[(localTm.tm_wday + 1) % 7], dMax1, dMin1);
    snprintf(w.day2, sizeof(w.day2), "%s  %.0f°/%.0f°", kShortDay[(localTm.tm_wday + 2) % 7], dMax2, dMin2);
  }
  w.valid = true;
  X4ProRuntime::saveCachedWeather(w);
  statusOut = "Đã cập nhật thời tiết";
  return true;
}

static void drawZenixWrappedLines(const GfxRenderer& renderer, const int fontId, const int x, int& y, const int maxW,
                                  const std::string& text, const int maxLines, const EpdFontFamily::Style style,
                                  const bool black) {
  if (text.empty() || maxLines <= 0) return;
  const int lh = renderer.getLineHeight(fontId) > 0 ? renderer.getLineHeight(fontId) : 20;
  std::string line;
  size_t i = 0;
  int drawn = 0;
  while (i < text.size() && drawn < maxLines) {
    while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
    if (i >= text.size()) break;
    size_t j = i;
    while (j < text.size() && text[j] != ' ' && text[j] != '\t' && text[j] != '\n') ++j;
    const std::string word = text.substr(i, j - i);
    const std::string candidate = line.empty() ? word : (line + " " + word);
    if (renderer.getTextWidth(fontId, candidate.c_str(), style) <= maxW) {
      line = candidate;
    } else {
      if (!line.empty()) {
        if (drawn == maxLines - 1) {
          const std::string trunc = renderer.truncatedText(fontId, (line + " " + word).c_str(), maxW, style);
          renderer.drawText(fontId, x, y, trunc.c_str(), black, style);
          y += lh + 2;
          return;
        }
        renderer.drawText(fontId, x, y, line.c_str(), black, style);
        y += lh + 2;
        ++drawn;
        line = word;
      } else {
        const std::string trunc = renderer.truncatedText(fontId, word.c_str(), maxW, style);
        renderer.drawText(fontId, x, y, trunc.c_str(), black, style);
        y += lh + 2;
        ++drawn;
        line.clear();
      }
    }
    if (j < text.size() && text[j] == '\n') {
      if (!line.empty() && drawn < maxLines) {
        renderer.drawText(fontId, x, y, line.c_str(), black, style);
        y += lh + 2;
        ++drawn;
        line.clear();
      }
      ++j;
    }
    i = j;
  }
  if (!line.empty() && drawn < maxLines) {
    const std::string trunc = renderer.truncatedText(fontId, line.c_str(), maxW, style);
    renderer.drawText(fontId, x, y, trunc.c_str(), black, style);
    y += lh + 2;
  }
}

namespace {
struct ZenixFit {
  int fontId = 0;
  int lineH = 0;
  std::vector<std::string> lines;
  int height() const { return static_cast<int>(lines.size()) * lineH; }
};
}  // namespace

// Wraps a phrase into maxW x maxH, stepping down to smaller fonts until all of it fits.
// The last font is used even if the text still has to be cut.
static ZenixFit fitZenixText(const GfxRenderer& renderer, std::initializer_list<int> fonts, const std::string& text,
                             const int maxW, const int maxH, const EpdFontFamily::Style style) {
  ZenixFit fit;
  for (const int fontId : fonts) {
    fit.fontId = fontId;
    fit.lineH = zenixLineH(renderer, fontId) + 2;
    const int room = std::max(1, maxH / fit.lineH);
    fit.lines = renderer.wrappedText(fontId, text.c_str(), maxW, room + 1, style);
    if (static_cast<int>(fit.lines.size()) <= room) return fit;
  }
  fit.lines = renderer.wrappedText(fit.fontId, text.c_str(), maxW, std::max(1, maxH / fit.lineH), style);
  return fit;
}

static void formatZenixHours(char* buf, size_t n, uint32_t mins) {
  if (mins >= 60) {
    snprintf(buf, n, "%luh%02lu", static_cast<unsigned long>(mins / 60), static_cast<unsigned long>(mins % 60));
  } else {
    snprintf(buf, n, "%lu phút", static_cast<unsigned long>(mins));
  }
}

// ---------------- HALO sub-screens (Stats / Vocab / Records / Arsenal) ----------------
static void haloPanel(const GfxRenderer& renderer, const int x, const int y, const int w, const int h,
                      const char* tag) {
  x4halo::frameChamfer(renderer, x, y, w, h, 12, 2);
  if (tag == nullptr) return;
  const int tw = x4halo::textWidth(tag) + 24;
  x4halo::fillChamfer(renderer, x + 14, y - 4, tw, 23, 5);
  x4halo::drawText(renderer, x + 26, y + 1, tag, false);
}

static void haloButton(const GfxRenderer& renderer, const int x, const int y, const int w, const int h,
                       const char* label, const bool filled, const int font) {
  if (filled)
    x4halo::fillChamfer(renderer, x, y, w, h, 12);
  else
    x4halo::frameChamfer(renderer, x, y, w, h, 12, 2);
  const std::string t = renderer.truncatedText(font, label, w - 16, EpdFontFamily::BOLD);
  renderer.drawText(font, x + (w - renderer.getTextWidth(font, t.c_str(), EpdFontFamily::BOLD)) / 2,
                    y + (h - zenixLineH(renderer, font)) / 2, t.c_str(), !filled, EpdFontFamily::BOLD);
}

void HomeActivity::renderHaloStats() {
  const int w = renderer.getScreenWidth();
  const auto& st = X4ProRuntime::state();
  const x4halo::Rank rank = x4halo::rankFor(st.totalMinutes);
  const int lh10 = zenixLineH(renderer, UI_10_FONT_ID);
  const int lh12 = zenixLineH(renderer, UI_12_FONT_ID);
  const uint32_t goal = st.dailyGoalMinutes;

  // Figures both pages draw from
  uint32_t total7 = 0, vocab7 = 0;
  int daysHit = 0;
  for (int i = 0; i < 7; ++i) {
    total7 += st.weekMinutes[i];
    vocab7 += st.weekVocabReviews[i];
    if (goal > 0 && st.weekMinutes[i] >= goal) ++daysHit;
  }
  const uint32_t monthMins = std::max(st.monthMinutes, total7);
  const uint32_t yearMins = std::max(st.yearMinutes, monthMins);
  const uint32_t streak = X4ProRuntime::currentStreak();
  const uint32_t bestStreak = std::max<uint32_t>(st.bestStreak, streak);

  // Service medals: each one is earned from figures the firmware already keeps
  struct Medal {
    const char* code;
    const char* name;
    const char* cond;
    uint32_t cur;
    uint32_t target;
    const char* unit;
  };
  const Medal medals[8] = {
      {"1H", "KHỞI ĐỘNG", "Đọc tổng 1 giờ", st.totalMinutes, 60, "phút"},
      {"7D", "BỀN BỈ", "Chuỗi 7 ngày", bestStreak, 7, "ngày"},
      {"30D", "THÉP", "Chuỗi 30 ngày", bestStreak, 30, "ngày"},
      {"10", "MỌT SÁCH", "10 cuốn/năm", st.yearBooks, 10, "cuốn"},
      {"20H", "MARATHON", "20 giờ/tháng", monthMins / 60, 20, "giờ"},
      {"5/7", "CHUẨN XÁC", "5/7 ngày đủ giờ", static_cast<uint32_t>(daysHit), 5, "ngày"},
      {"100", "GIẢI MÃ", "100 từ ôn/tuần", vocab7, 100, "lượt"},
      {"CPT", "THĂNG TIẾN", "Hàm Captain", static_cast<uint32_t>(rank.level), 5, "hàm"},
  };
  int earned = 0;
  for (const Medal& m : medals) earned += m.cur >= m.target ? 1 : 0;

  char buf[96];
  drawZenixSubHeader(renderer, "Hồ sơ quân nhân", gHaloStatsPage == 0 ? "RECORD" : "MEDALS");
  const int tabW = (w - 40) / 2;
  haloButton(renderer, 16, 62, tabW, 34, "HỒ SƠ", gHaloStatsPage == 0, UI_10_FONT_ID);
  haloButton(renderer, 24 + tabW, 62, tabW, 34, "HUÂN CHƯƠNG", gHaloStatsPage == 1, UI_10_FONT_ID);

  if (gHaloStatsPage == 0) {
    // ---- rank card ----
    haloPanel(renderer, 16, 110, w - 32, 122, "RANK");
    x4halo::fillChamfer(renderer, 30, 132, 56, 56, 12);
    x4halo::drawInsignia(renderer, 46, 148, rank.level, false);
    x4halo::drawText(renderer, 100, 134, rank.name, true, true);
    snprintf(buf, sizeof(buf), "Cấp %d/8 · %luh%02lu đã đọc", rank.level + 1,
             static_cast<unsigned long>(st.totalMinutes / 60), static_cast<unsigned long>(st.totalMinutes % 60));
    renderer.drawText(SMALL_FONT_ID, 100, 166, buf, true);
    uint32_t filled = 20;
    if (rank.nextMinutes > st.totalMinutes) {
      filled = st.totalMinutes * 20 / rank.nextMinutes;
      const uint32_t left = rank.nextMinutes - st.totalMinutes;
      snprintf(buf, sizeof(buf), "Còn %luh%02lu để thăng %s", static_cast<unsigned long>(left / 60),
               static_cast<unsigned long>(left % 60), rank.nextName);
    } else {
      snprintf(buf, sizeof(buf), "Đã đạt quân hàm cao nhất");
    }
    x4halo::segmentBar(renderer, 30, 194, w - 60, 12, 20, static_cast<int>(filled));
    renderer.drawText(SMALL_FONT_ID, 30, 210, buf, true);

    // ---- promotion track: all eight ranks, the reached ones solid ----
    x4halo::drawText(renderer, 16, 246, "PROMOTION TRACK - HOURS");
    static const char* const kHours[8] = {"0", "2", "5", "10", "25", "50", "100", "200"};
    for (int i = 0; i < 8; ++i) {
      const int px = 16 + i * 56, py = 264;
      if (i <= rank.level) {
        x4halo::fillChamfer(renderer, px, py, 48, 40, 8);
        x4halo::drawInsignia(renderer, px + 12, py + 8, i, false);
      } else {
        x4halo::frameChamfer(renderer, px, py, 48, 40, 8, i == rank.level + 1 ? 2 : 1);
        x4halo::drawInsignia(renderer, px + 12, py + 8, i, true);
      }
      if (i == rank.level) renderer.fillRect(px + 14, py + 44, 20, 3, true);  // you are here
      x4halo::drawText(renderer, px + (48 - x4halo::textWidth(kHours[i])) / 2, py + 52, kHours[i]);
    }

    // ---- daily op ----
    haloPanel(renderer, 16, 344, w - 32, 100, "DAILY OP");
    const uint32_t pct = goal > 0 ? std::min<uint32_t>(100, st.todayMinutes * 100 / goal) : 0;
    snprintf(buf, sizeof(buf), "%lu / %lu phút · %lu trang", static_cast<unsigned long>(st.todayMinutes),
             static_cast<unsigned long>(goal), static_cast<unsigned long>(st.todayPages));
    renderer.drawText(UI_12_FONT_ID, 30, 368, buf, true, EpdFontFamily::BOLD);
    x4halo::segmentBar(renderer, 30, 400, w - 188, 16, 10, static_cast<int>(pct / 10));
    const char* state = pct >= 100 ? "Hoàn thành" : (pct > 0 ? "Đang làm" : "Chờ lệnh");
    haloButton(renderer, w - 146, 394, 116, 28, state, pct >= 100, SMALL_FONT_ID);
    if (st.todayMinutes > 0 && st.todayPages > 0) {
      const uint32_t ppm10 = st.todayPages * 10UL / st.todayMinutes;
      snprintf(buf, sizeof(buf), "Tốc độ: %lu.%lu tr/phút · ~%lu WPM", static_cast<unsigned long>(ppm10 / 10),
               static_cast<unsigned long>(ppm10 % 10),
               static_cast<unsigned long>(st.todayPages * 250UL / st.todayMinutes));
      renderer.drawText(SMALL_FONT_ID, 30, 424, buf, true);
    }

    // ---- weekly op: one cell per day, solid when that day reached the goal ----
    haloPanel(renderer, 16, 456, w - 32, 86, "WEEKLY OP");
    snprintf(buf, sizeof(buf), "%d/7 ngày đạt · TB %lu ph/ngày", daysHit, static_cast<unsigned long>(total7 / 7));
    renderer.drawText(SMALL_FONT_ID, w - 30 - renderer.getTextWidth(SMALL_FONT_ID, buf), 462, buf, true);
    static const char* const kDays[7] = {"CN", "T2", "T3", "T4", "T5", "T6", "T7"};
    const time_t nowSec = X4ProRuntime::wallClockNow();
    const bool rtcOk = X4ProRuntime::isRtcValid(nowSec);
    int wday = 0;
    if (rtcOk) {
      struct tm localTm{};
      localtime_r(&nowSec, &localTm);
      wday = localTm.tm_wday % 7;
    }
    for (int i = 0; i < 7; ++i) {
      const int cx = 33 + i * 60;
      const bool hit = goal > 0 && st.weekMinutes[i] >= goal;
      if (hit)
        x4halo::fillChamfer(renderer, cx, 488, 54, 26, 6);
      else
        x4halo::frameChamfer(renderer, cx, 488, 54, 26, 6, 1);
      snprintf(buf, sizeof(buf), "%lu", static_cast<unsigned long>(st.weekMinutes[i]));
      renderer.drawText(SMALL_FONT_ID, cx + (54 - renderer.getTextWidth(SMALL_FONT_ID, buf)) / 2,
                        488 + (26 - zenixLineH(renderer, SMALL_FONT_ID)) / 2, buf, !hit);
      const char* d = rtcOk ? kDays[(wday - (6 - i) + 7) % 7] : (i == 6 ? "Nay" : "-");
      renderer.drawText(SMALL_FONT_ID, cx + (54 - renderer.getTextWidth(SMALL_FONT_ID, d)) / 2, 518, d, true,
                        i == 6 ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
    }

    // ---- week log; the goal box is a touch zone (ty 548-596) ----
    x4halo::drawText(renderer, 16, 563, "WEEK LOG");
    snprintf(buf, sizeof(buf), "Mục tiêu: %lu phút/ngày  < >", static_cast<unsigned long>(goal));
    const int gw = renderer.getTextWidth(SMALL_FONT_ID, buf);
    x4halo::frameChamfer(renderer, w - 24 - gw, 556, gw + 16, lh10 + 12, 6, 1);
    renderer.drawText(SMALL_FONT_ID, w - 16 - gw, 562, buf, true);
    uint32_t maxBar = goal > 0 ? goal : 10;
    for (int i = 0; i < 7; ++i) maxBar = std::max(maxBar, st.weekMinutes[i]);
    const int baseY = 748, maxH = 128;
    const int goalY = baseY - static_cast<int>(goal * maxH / maxBar);
    for (int x = 24; x < w - 24; x += 8) renderer.drawLine(x, goalY, x + 4, goalY, true);
    renderer.fillRect(24, baseY, w - 48, 2, true);
    for (int i = 0; i < 7; ++i) {
      const int bx = 26 + i * 62;
      const int bh = static_cast<int>(st.weekMinutes[i] * maxH / maxBar);
      if (bh > 0) x4halo::fillChamfer(renderer, bx, baseY - bh, 44, bh, 8);
      snprintf(buf, sizeof(buf), "%lu", static_cast<unsigned long>(st.weekMinutes[i]));
      renderer.drawText(SMALL_FONT_ID, bx + (44 - renderer.getTextWidth(SMALL_FONT_ID, buf)) / 2,
                        baseY - bh - zenixLineH(renderer, SMALL_FONT_ID), buf, true);
      const char* d = rtcOk ? kDays[(wday - (6 - i) + 7) % 7] : (i == 6 ? "Nay" : "-");
      renderer.drawText(SMALL_FONT_ID, bx + (44 - renderer.getTextWidth(SMALL_FONT_ID, d)) / 2, baseY + 8, d, true);
    }
    return;
  }

  // ---- medals page ----
  const int cw = (w - 40) / 2;
  for (int i = 0; i < 8; ++i) {
    const Medal& m = medals[i];
    const int x = 16 + (i % 2) * (cw + 8), y = 110 + (i / 2) * 106;
    const bool got = m.cur >= m.target;
    x4halo::frameChamfer(renderer, x, y, cw, 100, 12, got ? 3 : 1);
    if (got)
      x4halo::fillChamfer(renderer, x + 10, y + 12, 58, 52, 10);
    else
      x4halo::frameChamfer(renderer, x + 10, y + 12, 58, 52, 10, 2);
    const bool big = x4halo::textWidth(m.code, true) <= 48;
    const int tw = x4halo::textWidth(m.code, big);
    x4halo::drawText(renderer, x + 10 + (58 - tw) / 2, y + 12 + (52 - (big ? 22 : 11)) / 2, m.code, !got, big);
    renderer.drawText(UI_10_FONT_ID, x + 76, y + 10, m.name, true, EpdFontFamily::BOLD);
    renderer.drawText(SMALL_FONT_ID, x + 76, y + 34, m.cond, true);
    if (got) {
      renderer.drawText(SMALL_FONT_ID, x + 76, y + 52, "ĐÃ ĐẠT", true, EpdFontFamily::BOLD);
    } else {
      snprintf(buf, sizeof(buf), "%lu/%lu %s", static_cast<unsigned long>(m.cur), static_cast<unsigned long>(m.target),
               m.unit);
      renderer.drawText(SMALL_FONT_ID, x + 76, y + 52, buf, true);
    }
    const uint32_t segs = std::min<uint32_t>(10, m.cur * 10 / std::max<uint32_t>(1, m.target));
    x4halo::segmentBar(renderer, x + 10, y + 78, cw - 20, 12, 10, static_cast<int>(got ? 10 : segs));
  }

  // lifetime figures
  x4halo::drawText(renderer, 16, 542, "SERVICE RECORD");
  snprintf(buf, sizeof(buf), "Đã đạt %d/8 huân chương", earned);
  renderer.drawText(SMALL_FONT_ID, w - 16 - renderer.getTextWidth(SMALL_FONT_ID, buf), 538, buf, true);
  char vals[6][24];
  snprintf(vals[0], sizeof(vals[0]), "%lu ngày", static_cast<unsigned long>(streak));
  snprintf(vals[1], sizeof(vals[1]), "%lu ngày", static_cast<unsigned long>(bestStreak));
  formatZenixHours(vals[2], sizeof(vals[2]), st.totalMinutes);
  formatZenixHours(vals[3], sizeof(vals[3]), monthMins);
  formatZenixHours(vals[4], sizeof(vals[4]), yearMins);
  snprintf(vals[5], sizeof(vals[5]), "%u cuốn", static_cast<unsigned>(st.yearBooks));
  char monthName[32];
  if (st.monthBooks > 0)
    snprintf(monthName, sizeof(monthName), "Tháng · %u cuốn", static_cast<unsigned>(st.monthBooks));
  else
    snprintf(monthName, sizeof(monthName), "Tháng này");
  const char* kNames[6] = {"Chuỗi ngày", "Kỷ lục", "Tổng giờ đọc", monthName, "Năm nay", "Sách trong năm"};
  const int tcw = (w - 48) / 3;
  for (int i = 0; i < 6; ++i) {
    const int x = 16 + (i % 3) * (tcw + 8), y = 562 + (i / 3) * 76;
    x4halo::frameChamfer(renderer, x, y, tcw, 70, 10, 1);
    const std::string v = renderer.truncatedText(UI_12_FONT_ID, vals[i], tcw - 12, EpdFontFamily::BOLD);
    const std::string n = renderer.truncatedText(SMALL_FONT_ID, kNames[i], tcw - 12);
    renderer.drawText(UI_12_FONT_ID,
                      x + (tcw - renderer.getTextWidth(UI_12_FONT_ID, v.c_str(), EpdFontFamily::BOLD)) / 2, y + 12,
                      v.c_str(), true, EpdFontFamily::BOLD);
    renderer.drawText(SMALL_FONT_ID, x + (tcw - renderer.getTextWidth(SMALL_FONT_ID, n.c_str())) / 2, y + 16 + lh12,
                      n.c_str(), true);
  }
}

void HomeActivity::renderHaloVocab() {
  const int w = renderer.getScreenWidth();
  drawZenixSubHeader(renderer, "Tình báo từ vựng", "COMMS");
  const uint32_t total = gZenixDeckTotalWords > 0 ? gZenixDeckTotalWords : static_cast<uint32_t>(zenixCards.size());
  haloPanel(renderer, 16, 66, w - 32, 128, "INTEL");
  const std::string deck =
      zenixDecks.empty() ? std::string("Chưa có bộ từ") : cleanZenixDeckName(zenixDecks[zenixDeckIdx]);
  const std::string title = renderer.truncatedText(UI_12_FONT_ID, deck.c_str(), w - 68, EpdFontFamily::BOLD);
  renderer.drawText(UI_12_FONT_ID, 30, 92, title.c_str(), true, EpdFontFamily::BOLD);
  char buf[128];
  snprintf(buf, sizeof(buf), "Cần ôn %lu · Đã giải mã %lu/%lu", static_cast<unsigned long>(gZenixDeckDueWords),
           static_cast<unsigned long>(gZenixDeckLearnedWords), static_cast<unsigned long>(total));
  std::string line = renderer.truncatedText(UI_10_FONT_ID, buf, w - 60);
  renderer.drawText(UI_10_FONT_ID, 30, 122, line.c_str(), true);
  snprintf(buf, sizeof(buf), "Từ mới hôm nay: %u/%u · Bộ %u/%u",
           static_cast<unsigned>(X4ProRuntime::vocabNewTodayCount()),
           static_cast<unsigned>(X4ProRuntime::vocabDailyNewLimit()),
           zenixDecks.empty() ? 0u : static_cast<unsigned>(zenixDeckIdx + 1), static_cast<unsigned>(zenixDecks.size()));
  renderer.drawText(SMALL_FONT_ID, 30, 148, buf, true);
  const int learned = total > 0 ? static_cast<int>(std::min<uint32_t>(20, gZenixDeckLearnedWords * 20 / total)) : 0;
  x4halo::segmentBar(renderer, 30, 170, w - 60, 12, 20, learned);

  X4ProRuntime::loadStats();
  const auto& st = X4ProRuntime::state();
  haloPanel(renderer, 16, 212, w - 32, 116, "SIGNAL 7D");
  uint32_t maxV = 5;
  for (int i = 0; i < 7; ++i) maxV = std::max(maxV, st.weekVocabReviews[i]);
  for (int i = 0; i < 7; ++i) {
    const int bx = 38 + i * 58;
    const int bh = static_cast<int>(st.weekVocabReviews[i] * 54 / maxV);
    renderer.fillRect(bx, 310, 32, 2, true);
    if (bh > 0) x4halo::fillChamfer(renderer, bx, 310 - bh, 32, bh, 6);
    if (st.weekVocabReviews[i] > 0) {
      snprintf(buf, sizeof(buf), "%lu", static_cast<unsigned long>(st.weekVocabReviews[i]));
      renderer.drawText(SMALL_FONT_ID, bx + (32 - renderer.getTextWidth(SMALL_FONT_ID, buf)) / 2,
                        310 - bh - zenixLineH(renderer, SMALL_FONT_ID), buf, true);
    }
  }

  const int bh = 48, gap = 10;
  for (int i = 0; i < 5; ++i) gZenixVocabBtnY[i] = 344 + i * (bh + gap);
  snprintf(buf, sizeof(buf), "Xuất kích: học ngay (%u)", static_cast<unsigned>(zenixCards.size()));
  haloButton(renderer, 32, gZenixVocabBtnY[0], w - 64, bh, buf, true, UI_12_FONT_ID);
  snprintf(buf, sizeof(buf), "Sát hạch (%s)", X4ProRuntime::vocabQuizDirLabel(X4ProRuntime::vocabQuizDir()));
  haloButton(renderer, 32, gZenixVocabBtnY[1], w - 64, bh, buf, false, UI_12_FONT_ID);
  haloButton(renderer, 32, gZenixVocabBtnY[2], w - 64, bh, "Đổi hồ sơ từ", false, UI_12_FONT_ID);
  const int pw = (w - 64 - 20) / 3;
  for (int i = 0; i < 3; ++i) {
    const auto lim = X4ProRuntime::VOCAB_DAILY_NEW_LIMITS[i];
    snprintf(buf, sizeof(buf), "%u từ/ngày", static_cast<unsigned>(lim));
    haloButton(renderer, 32 + i * (pw + 10), gZenixVocabBtnY[3], pw, bh, buf, X4ProRuntime::vocabDailyNewLimit() == lim,
               SMALL_FONT_ID);
  }
  const int qw = (w - 64 - 16) / 3;
  const uint8_t dir = X4ProRuntime::vocabQuizDir();
  const bool shuffle = X4ProRuntime::vocabShuffle();
  const bool hideIpa = X4ProRuntime::vocabHideIpa();
  haloButton(renderer, 32, gZenixVocabBtnY[4], qw, bh, dir == 1 ? "Việt-Anh" : (dir == 2 ? "2 chiều" : "Anh-Việt"),
             false, UI_10_FONT_ID);
  haloButton(renderer, 32 + qw + 8, gZenixVocabBtnY[4], qw, bh, shuffle ? "Trộn: Bật" : "Trộn: Tắt", shuffle,
             UI_10_FONT_ID);
  haloButton(renderer, 32 + (qw + 8) * 2, gZenixVocabBtnY[4], qw, bh, hideIpa ? "IPA: Ẩn" : "IPA: Hiện", hideIpa,
             UI_10_FONT_ID);

  renderZenixBottomBar();
  if (!zenixMoreOpen && gZenixVocabFocus >= 0) {
    if (gZenixVocabFocus < 5) {
      x4halo::frameChamfer(renderer, 27, gZenixVocabBtnY[gZenixVocabFocus] - 5, w - 54, bh + 10, 14, 3);
    } else {
      const int tabW = w / 4;
      x4halo::frameChamfer(renderer, (gZenixVocabFocus - 5) * tabW + 4, renderer.getScreenHeight() - 59, tabW - 8, 56,
                           10, 4);
    }
  }
}

void HomeActivity::renderHaloArsenal() {
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();
  const auto& st = X4ProRuntime::state();
  const int tiles = slotItem() != HomeMenuItem::NONE ? kHaloArsenalMax : kHaloArsenalBase;
  // On the Home view nothing sits below the Armory, so it covers the whole lower screen (else half of
  // the menu shows underneath); over Vocab it stops above that view's bottom bar.
  const bool onHome = zenixView == ZenixView::Dashboard;
  renderer.fillRect(0, kHaloArsenalY - 10, w, (onHome ? h : h - 66) - (kHaloArsenalY - 10), false);
  x4halo::drawText(renderer, 16, kHaloArsenalY + 4, "ARMORY", true, true);
  const char* sub = "Kho trang bị";
  renderer.drawText(UI_10_FONT_ID, w - 16 - renderer.getTextWidth(UI_10_FONT_ID, sub), kHaloArsenalY + 10, sub, true);
  if (onHome) {
    renderer.drawLine(16, h - 38, w - 16, h - 38, true);
    renderer.drawText(SMALL_FONT_ID, 16, h - 32, "Chạm vùng trống hoặc nhấn Back để đóng", true);
  }

  const std::string pomo = X4ProRuntime::pomodoroValueLabel();
  const std::string quote = X4ProRuntime::quoteSourceModeLabel(X4ProRuntime::loadQuoteSourceMode());
  // Weather tile: show what was last downloaded, so the Armory also answers "what is the weather"
  std::string weatherValue = "Cập nhật ngay";
  X4ProRuntime::CachedWeather wx;
  if (st.homeWeather && X4ProRuntime::loadCachedWeather(wx) && wx.valid && wx.temp[0] != '\0') {
    weatherValue = std::string(wx.temp) + (wx.desc[0] != '\0' ? std::string(" · ") + wx.desc : std::string());
  }
  const bool plugins = slotItem() == HomeMenuItem::PLUGINS;
  const char* names[kHaloActionCount] = {"Truyền tệp",
                                         "Lịch sử tra từ",
                                         "Pomodoro",
                                         "Trích dẫn",
                                         "Thời tiết",
                                         "Sao lưu",
                                         "Cài đặt",
                                         "Hiện thời tiết",
                                         "Gợi ý Nên đọc",
                                         "Nhắc chỗ đọc",
                                         "Gần đây",
                                         "Duyệt tệp",
                                         plugins ? "Tiện ích" : "Kho sách"};
  const std::string values[kHaloActionCount] = {"Qua Wi-Fi",
                                                "Từ đã tra",
                                                pomo,
                                                quote,
                                                weatherValue,
                                                "Khôi phục",
                                                "Hệ thống",
                                                st.homeWeather ? "Đang bật" : "Đang tắt",
                                                st.homeSuggest ? "Đang bật" : "Đang tắt",
                                                st.readerRecap ? "Đang bật" : "Đang tắt",
                                                "Đang đọc · Yêu thích",
                                                "Thẻ nhớ",
                                                plugins ? "Ứng dụng mở rộng" : "Tải sách online"};
  const bool tight = tiles > kHaloTightOver;
  for (int i = 0; i < tiles; ++i) {
    const int id = kHaloArsenal[i];
    const Rect r = haloTileRect(w, i, tiles);
    const bool on =
        (id == 7 && st.homeWeather) || (id == 9 && st.readerRecap) || (id == 2 && st.pomoRunning && st.pomoMinutes > 0);
    x4halo::frameChamfer(renderer, r.x, r.y, r.width, r.height, 12, 2);
    // status lamp: solid when the module is switched on
    x4halo::fillChamfer(renderer, r.x + r.width - 26, r.y + 10, 14, 14, 4);
    if (!on) x4halo::fillChamfer(renderer, r.x + r.width - 24, r.y + 12, 10, 10, 3, false);
    char slot[8];
    snprintf(slot, sizeof(slot), "%02d", i + 1);
    x4halo::drawText(renderer, r.x + 14, r.y + (tight ? 9 : 12), slot);
    const std::string n = renderer.truncatedText(UI_12_FONT_ID, names[id], r.width - 24, EpdFontFamily::BOLD);
    renderer.drawText(UI_12_FONT_ID, r.x + 14, r.y + (tight ? 25 : 36), n.c_str(), true, EpdFontFamily::BOLD);
    const std::string v = renderer.truncatedText(SMALL_FONT_ID, values[id].c_str(), r.width - 24);
    renderer.drawText(SMALL_FONT_ID, r.x + 14, r.y + (tight ? 55 : 68), v.c_str(), true);
  }
}

void HomeActivity::renderZenixStats() {
  if (isHaloTheme()) {
    renderHaloStats();
    return;
  }
  const int w = renderer.getScreenWidth();
  const auto& st = X4ProRuntime::state();

  // Exact Zenix Stats layout: bottom 4-tab bar hidden for full 7-day chart height
  drawZenixSubHeader(renderer, "Thống kê đọc", "RECORD");

  const int cx = 86, cy = 128, rad = 48;
  const uint32_t pct =
      st.dailyGoalMinutes > 0 ? std::min<uint32_t>(100, st.todayMinutes * 100 / st.dailyGoalMinutes) : 0;
  drawZenixRing(renderer, cx, cy, rad, 6, pct);
  char pctBuf[16];
  snprintf(pctBuf, sizeof(pctBuf), "%lu%%", static_cast<unsigned long>(pct));
  const int pctW = renderer.getTextWidth(UI_12_FONT_ID, pctBuf, EpdFontFamily::BOLD);
  const int pctH = zenixLineH(renderer, UI_12_FONT_ID);
  renderer.drawText(UI_12_FONT_ID, cx - pctW / 2, cy - pctH / 2, pctBuf, true, EpdFontFamily::BOLD);

  const int lh10 = zenixLineH(renderer, UI_10_FONT_ID);
  const int lh12 = zenixLineH(renderer, UI_12_FONT_ID);
  const int lh14 = zenixLineH(renderer, NOTOSANS_14_FONT_ID);
  const int lh16 = zenixLineH(renderer, NOTOSANS_16_FONT_ID);
  int sy = 70;
  renderer.drawText(SMALL_FONT_ID, 162, sy, "HÔM NAY", true);
  sy += lh10 + 2;
  char todayBuf[48];
  snprintf(todayBuf, sizeof(todayBuf), "%lu / %lu phút", static_cast<unsigned long>(st.todayMinutes),
           static_cast<unsigned long>(st.dailyGoalMinutes));
  renderer.drawText(UI_12_FONT_ID, 162, sy, todayBuf, true, EpdFontFamily::BOLD);
  sy += lh12 + 4;
  char pgBuf[64];
  if (st.todayMinutes > 0 && st.todayPages > 0) {
    const uint32_t ppm10 = (st.todayPages * 10UL) / st.todayMinutes;
    snprintf(pgBuf, sizeof(pgBuf), "%lu trang · %lu.%lu tr/phút", static_cast<unsigned long>(st.todayPages),
             static_cast<unsigned long>(ppm10 / 10UL), static_cast<unsigned long>(ppm10 % 10UL));
  } else {
    snprintf(pgBuf, sizeof(pgBuf), "%lu trang", static_cast<unsigned long>(st.todayPages));
  }
  const std::string pgFit = renderer.truncatedText(UI_10_FONT_ID, pgBuf, w - 178);
  renderer.drawText(UI_10_FONT_ID, 162, sy, pgFit.c_str(), true);
  if (st.todayMinutes > 0 && st.todayPages > 0) {
    const uint32_t estWpm = (st.todayPages * 250UL) / st.todayMinutes;
    char wpmBuf[48];
    snprintf(wpmBuf, sizeof(wpmBuf), "Ước tính: ~%lu WPM", static_cast<unsigned long>(estWpm));
    const std::string wpmFit = renderer.truncatedText(UI_10_FONT_ID, wpmBuf, w - 178);
    renderer.drawText(UI_10_FONT_ID, 162, sy + lh10 + 4, wpmFit.c_str(), true);
  }

  uint32_t total7 = 0;
  for (int i = 0; i < 7; ++i) total7 += st.weekMinutes[i];
  const uint32_t avg7 = total7 / 7;
  const uint32_t monthMins = st.monthMinutes;
  const uint32_t yearMins = st.yearMinutes;

  const char* titles[6] = {"Chuỗi hiện tại", "Kỷ lục", "Tổng 7 ngày", "TB mỗi ngày", "Tháng này", "Năm nay"};
  char vals[6][32];
  snprintf(vals[0], sizeof(vals[0]), "%lu", static_cast<unsigned long>(X4ProRuntime::currentStreak()));
  snprintf(vals[1], sizeof(vals[1]), "%lu",
           static_cast<unsigned long>(std::max<uint32_t>(st.bestStreak, X4ProRuntime::currentStreak())));
  formatZenixHours(vals[2], sizeof(vals[2]), total7);
  snprintf(vals[3], sizeof(vals[3]), "%lu phút", static_cast<unsigned long>(avg7));
  formatZenixHours(vals[4], sizeof(vals[4]), monthMins);
  if (st.monthBooks > 0) {
    char suffix[24];
    snprintf(suffix, sizeof(suffix), " · %u cuốn", static_cast<unsigned>(st.monthBooks));
    strncat(vals[4], suffix, sizeof(vals[4]) - strlen(vals[4]) - 1);
  }
  formatZenixHours(vals[5], sizeof(vals[5]), yearMins);
  if (st.yearBooks > 0) {
    char suffix[24];
    snprintf(suffix, sizeof(suffix), " · %u cuốn", static_cast<unsigned>(st.yearBooks));
    strncat(vals[5], suffix, sizeof(vals[5]) - strlen(vals[5]) - 1);
  }

  const int cw = (w - 44) / 2, ch = 76;
  const int cardBlockH = lh12 + 4 + lh10;
  const int topPad = std::max(4, (ch - cardBlockH) / 2);
  (void)lh14;
  for (int i = 0; i < 6; ++i) {
    const int col = i % 2, row = i / 2;
    const int x = 16 + col * (cw + 12);
    const int y = 224 + row * (ch + 8);
    renderer.drawRoundedRect(x, y, cw, ch, 1, 12, true);
    const std::string vShort = renderer.truncatedText(UI_12_FONT_ID, vals[i], cw - 24, EpdFontFamily::BOLD);
    const std::string tShort = renderer.truncatedText(UI_10_FONT_ID, titles[i], cw - 24);
    renderer.drawText(UI_12_FONT_ID, x + 14, y + topPad, vShort.c_str(), true, EpdFontFamily::BOLD);
    renderer.drawText(UI_10_FONT_ID, x + 14, y + topPad + lh12 + 4, tShort.c_str(), true);
  }

  const int chartHdrY = 486;
  renderer.drawText(UI_10_FONT_ID, 16, chartHdrY, "7 NGÀY QUA", true, EpdFontFamily::BOLD);
  char gBuf[48];
  snprintf(gBuf, sizeof(gBuf), "Mục tiêu: %lu phút/ngày  < >", static_cast<unsigned long>(st.dailyGoalMinutes));
  const int gw = renderer.getTextWidth(SMALL_FONT_ID, gBuf);
  renderer.drawText(SMALL_FONT_ID, w - 16 - gw, chartHdrY + 2, gBuf, true);
  renderer.drawRoundedRect(w - 24 - gw, chartHdrY - 4, gw + 16, lh10 + 12, 1, 8, true);

  uint32_t maxBar = st.dailyGoalMinutes > 0 ? st.dailyGoalMinutes : 10;
  for (int i = 0; i < 7; ++i) maxBar = std::max(maxBar, st.weekMinutes[i]);
  const int baseY = 738, maxH = 196;
  const int goalY = baseY - static_cast<int>(st.dailyGoalMinutes * maxH / maxBar);
  for (int x = 24; x < w - 24; x += 8) renderer.drawLine(x, goalY, x + 4, goalY, true);
  renderer.drawLine(24, baseY, w - 24, baseY, true);

  static const char* kShortDay[7] = {"CN", "T2", "T3", "T4", "T5", "T6", "T7"};
  static const char* kFallbackDay[7] = {"N-6", "N-5", "N-4", "N-3", "N-2", "H.qua", "Nay"};
  const time_t nowSec = X4ProRuntime::wallClockNow();
  const bool rtcOk = X4ProRuntime::isRtcValid(nowSec);
  int todayWday = 0;
  if (rtcOk) {
    struct tm localTm{};
    localtime_r(&nowSec, &localTm);
    todayWday = localTm.tm_wday % 7;
  }

  const int barW = 44;
  for (int i = 0; i < 7; ++i) {
    const int bx = 26 + i * 62;
    const int bh = static_cast<int>(st.weekMinutes[i] * maxH / maxBar);
    if (bh > 0) renderer.fillRect(bx, baseY - bh, barW, bh, true);

    char numBuf[16];
    snprintf(numBuf, sizeof(numBuf), "%lu", static_cast<unsigned long>(st.weekMinutes[i]));
    const int nw = renderer.getTextWidth(SMALL_FONT_ID, numBuf);
    renderer.drawText(SMALL_FONT_ID, bx + (barW - nw) / 2, baseY - bh - lh10, numBuf, true);

    const char* dl = rtcOk ? kShortDay[(todayWday - (6 - i) + 7) % 7] : kFallbackDay[i];
    const int dlw = renderer.getTextWidth(SMALL_FONT_ID, dl);
    renderer.drawText(SMALL_FONT_ID, bx + (barW - dlw) / 2, baseY + 8, dl, true);
  }
}

void HomeActivity::renderZenixVocab() {
  if (isHaloTheme()) {
    renderHaloVocab();
    return;
  }
  const int w = renderer.getScreenWidth();
  drawZenixSubHeader(renderer, "Từ vựng", "COMMS");

  const int lh16 = zenixLineH(renderer, NOTOSANS_16_FONT_ID);
  const int lh12 = zenixLineH(renderer, UI_12_FONT_ID);
  const int lh10 = zenixLineH(renderer, UI_10_FONT_ID);
  const int topBoxY = 62;
  int dy = topBoxY + 12;
  const int dyTitle = dy;
  dy += lh16 + 6;
  const int dyStat = dy;
  dy += lh12 + 4;
  const int dyDeck = dy;
  dy += lh10 + 8;
  const int dyBar = dy;
  const int topBoxH = (dyBar + 10 + 14) - topBoxY;
  renderer.drawRoundedRect(16, topBoxY, w - 32, topBoxH, 2, 14, true);
  const std::string cleanDeck =
      zenixDecks.empty() ? std::string("Chưa có bộ từ") : cleanZenixDeckName(zenixDecks[zenixDeckIdx]);
  const std::string deckTitle = renderer.truncatedText(UI_12_FONT_ID, cleanDeck.c_str(), w - 68, EpdFontFamily::BOLD);
  renderer.drawText(UI_12_FONT_ID, 34, dyTitle, deckTitle.c_str(), true, EpdFontFamily::BOLD);
  const uint32_t totalW = gZenixDeckTotalWords > 0 ? gZenixDeckTotalWords : static_cast<uint32_t>(zenixCards.size());
  char c1[80], c2[128];
  snprintf(c1, sizeof(c1), "Cần ôn: %lu  ·  Đã học: %lu / %lu", static_cast<unsigned long>(gZenixDeckDueWords),
           static_cast<unsigned long>(gZenixDeckLearnedWords), static_cast<unsigned long>(totalW));
  snprintf(c2, sizeof(c2), "Mới hôm nay: %u / %u  ·  Bộ từ %u / %u (%u thẻ)",
           static_cast<unsigned>(X4ProRuntime::vocabNewTodayCount()),
           static_cast<unsigned>(X4ProRuntime::vocabDailyNewLimit()),
           zenixDecks.empty() ? 0u : static_cast<unsigned>(zenixDeckIdx + 1), static_cast<unsigned>(zenixDecks.size()),
           static_cast<unsigned>(zenixCards.size()));
  renderer.drawText(UI_12_FONT_ID, 34, dyStat, c1, true);
  const std::string c2s = renderer.truncatedText(UI_10_FONT_ID, c2, w - 68);
  renderer.drawText(UI_10_FONT_ID, 34, dyDeck, c2s.c_str(), true);
  renderer.drawRoundedRect(34, dyBar, w - 68, 10, 1, 5, true);
  if (totalW > 0 && gZenixDeckLearnedWords > 0) {
    const int barW = std::max(8, static_cast<int>((w - 70) * gZenixDeckLearnedWords / totalW));
    renderer.fillRoundedRect(35, dyBar + 1, std::min<int>(w - 70, barW), 8, 4, Color::Black);
  }

  // Compact 7-day vocab review mini bar chart (real data from reading_stats.json "vw")
  X4ProRuntime::loadStats();
  const auto& vst = X4ProRuntime::state();
  uint32_t maxV = 5;
  for (int i = 0; i < 7; ++i) maxV = std::max(maxV, vst.weekVocabReviews[i]);
  const int cyTop = topBoxY + topBoxH + 12;
  const int chartH = 96;
  const int cyBase = cyTop + chartH - 12;
  const int maxVH = 30;
  renderer.drawRoundedRect(16, cyTop, w - 32, chartH, 2, 10, true);
  renderer.drawText(SMALL_FONT_ID, 28, cyTop + 10, "ÔN TỪ 7 NGÀY QUA", true);
  renderer.drawLine(28, cyBase, w - 28, cyBase, true);
  for (int i = 0; i < 7; ++i) {
    const int bx = 38 + i * 58;
    const int bh = static_cast<int>(vst.weekVocabReviews[i] * maxVH / maxV);
    if (bh > 0) renderer.fillRect(bx, cyBase - bh, 32, bh, true);
    char vb[12];
    snprintf(vb, sizeof(vb), "%lu", static_cast<unsigned long>(vst.weekVocabReviews[i]));
    const int vbw = renderer.getTextWidth(UI_10_FONT_ID, vb);
    if (vst.weekVocabReviews[i] > 0) {
      renderer.drawText(UI_10_FONT_ID, bx + (32 - vbw) / 2, cyBase - bh - lh10, vb, true);
    }
  }

  const int vbH = 48, vbGap = 10, vbStart = std::max(cyTop + chartH + 14, 344);
  gZenixVocabBtnY[0] = vbStart;
  for (int bi = 1; bi < 5; ++bi) gZenixVocabBtnY[bi] = vbStart + bi * (vbH + vbGap);

  char b1[48];
  snprintf(b1, sizeof(b1), "Học ngay (%u)", static_cast<unsigned>(zenixCards.size()));
  renderer.fillRoundedRect(32, gZenixVocabBtnY[0], w - 64, vbH, 12, Color::Black);
  drawZenixPillText(renderer, UI_12_FONT_ID, 32, gZenixVocabBtnY[0], w - 64, vbH, b1, false, EpdFontFamily::BOLD);

  char b2[64];
  snprintf(b2, sizeof(b2), "Kiểm tra (%s)", X4ProRuntime::vocabQuizDirLabel(X4ProRuntime::vocabQuizDir()));
  renderer.drawRoundedRect(32, gZenixVocabBtnY[1], w - 64, vbH, 2, 12, true);
  drawZenixPillText(renderer, UI_12_FONT_ID, 32, gZenixVocabBtnY[1], w - 64, vbH, b2, true, EpdFontFamily::REGULAR);

  renderer.drawRoundedRect(32, gZenixVocabBtnY[2], w - 64, vbH, 2, 12, true);
  drawZenixPillText(renderer, UI_12_FONT_ID, 32, gZenixVocabBtnY[2], w - 64, vbH, "Đổi bộ từ", true,
                    EpdFontFamily::REGULAR);

  // Row 3: 3-pill daily new-word limit selector (20 / 30 / 50 từ/ngày)
  const auto& kNewLimits = X4ProRuntime::VOCAB_DAILY_NEW_LIMITS;
  const uint8_t activeLim = X4ProRuntime::vocabDailyNewLimit();
  const int pGap = 10;
  const int pTotalW = w - 64;
  const int pW = (pTotalW - pGap * 2) / 3;
  for (int pi = 0; pi < 3; ++pi) {
    const int px = 32 + pi * (pW + pGap);
    const bool sel = (activeLim == kNewLimits[pi]);
    if (sel)
      renderer.fillRoundedRect(px, gZenixVocabBtnY[3], pW, vbH, 12, Color::Black);
    else
      renderer.drawRoundedRect(px, gZenixVocabBtnY[3], pW, vbH, 2, 12, true);
    char lb[24];
    snprintf(lb, sizeof(lb), "%u từ/ngày", static_cast<unsigned>(kNewLimits[pi]));
    drawZenixPillText(renderer, UI_10_FONT_ID, px, gZenixVocabBtnY[3], pW, vbH, lb, !sel,
                      sel ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
  }

  // Row 4: 3 compact pills [Chiều KT | Trộn thẻ | Hiện/Ẩn IPA]
  {
    const int pGap4 = 8;
    const int pW4 = (w - 64 - pGap4 * 2) / 3;
    const uint8_t qDir = X4ProRuntime::vocabQuizDir();
    const char* dirShort = (qDir == 1) ? "Việt-Anh" : (qDir == 2 ? "2 chiều" : "Anh-Việt");
    renderer.drawRoundedRect(32, gZenixVocabBtnY[4], pW4, vbH, 2, 12, true);
    drawZenixPillText(renderer, UI_10_FONT_ID, 32, gZenixVocabBtnY[4], pW4, vbH, dirShort, true,
                      EpdFontFamily::REGULAR);

    const bool shufOn = X4ProRuntime::vocabShuffle();
    const int sx = 32 + pW4 + pGap4;
    if (shufOn)
      renderer.fillRoundedRect(sx, gZenixVocabBtnY[4], pW4, vbH, 12, Color::Black);
    else
      renderer.drawRoundedRect(sx, gZenixVocabBtnY[4], pW4, vbH, 2, 12, true);
    drawZenixPillText(renderer, UI_10_FONT_ID, sx, gZenixVocabBtnY[4], pW4, vbH, shufOn ? "Trộn: Bật" : "Trộn: Tắt",
                      !shufOn, shufOn ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);

    const bool hideIpa = X4ProRuntime::vocabHideIpa();
    const int ix = 32 + (pW4 + pGap4) * 2;
    if (hideIpa)
      renderer.fillRoundedRect(ix, gZenixVocabBtnY[4], pW4, vbH, 12, Color::Black);
    else
      renderer.drawRoundedRect(ix, gZenixVocabBtnY[4], pW4, vbH, 2, 12, true);
    drawZenixPillText(renderer, UI_10_FONT_ID, ix, gZenixVocabBtnY[4], pW4, vbH, hideIpa ? "IPA: Ẩn" : "IPA: Hiện",
                      !hideIpa, hideIpa ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
  }

  renderZenixBottomBar();
  if (!zenixMoreOpen && gZenixVocabFocus >= 0) {
    if (gZenixVocabFocus < 5) {
      renderer.drawRoundedRect(27, gZenixVocabBtnY[gZenixVocabFocus] - 5, w - 54, vbH + 10, 3, 15, true);
    } else {
      const int tabW = w / 4;
      renderer.drawRoundedRect((gZenixVocabFocus - 5) * tabW + 4, renderer.getScreenHeight() - 59, tabW - 8, 56, 4, 10,
                               true);
    }
  }
}

void HomeActivity::renderZenixFlashcard() {
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();

  drawZenixSubHeader(renderer, "Từ vựng", "COMMS");

  if (zenixCards.empty()) {
    renderer.drawCenteredText(UI_12_FONT_ID, 300, "Chưa có từ trong /Vocab/reading.tsv", true);
    return;
  }

  const size_t cur = zenixCardIdx % zenixCards.size();
  renderer.drawText(UI_10_FONT_ID, 24, 66, "Ôn tập", true);
  char idxBuf[32];
  snprintf(idxBuf, sizeof(idxBuf), "%u / %u", static_cast<unsigned>(cur + 1), static_cast<unsigned>(zenixCards.size()));
  const int iw = renderer.getTextWidth(UI_10_FONT_ID, idxBuf);
  renderer.drawText(UI_10_FONT_ID, w - 24 - iw, 66, idxBuf, true);

  const auto& card = zenixCards[cur];
  const int cardH = zenixCardBack ? (h - 224) : (h - 150);
  zFrame(renderer, 24, 98, w - 48, cardH, 2, 14, true);
  if (isHaloTheme()) {
    haloTag(renderer, 38, 98, "CIPHER");
    const int barX = 24 + renderer.getTextWidth(UI_10_FONT_ID, "Ôn tập") + 14;
    const int barW = w - 24 - iw - 14 - barX;
    if (barW > 40)
      x4halo::segmentBar(renderer, barX, 68, barW, 10, 10, static_cast<int>((cur + 1) * 10 / zenixCards.size()));
  }

  const int lh18 = zenixLineH(renderer, NOTOSANS_18_FONT_ID);
  const int lh14 = zenixLineH(renderer, NOTOSANS_14_FONT_ID);
  const int lh12 = zenixLineH(renderer, UI_12_FONT_ID);

  const bool validIpa = !card.ipa.empty() && (card.ipa.front() == '/' || card.ipa.front() == '[');
  const std::string ipaDisp = validIpa ? sanitizeZenixIpa(card.ipa) : std::string();
  if (!zenixCardBack && !card.blanked.empty()) {
    // Word met in a book: ask for it inside its sentence.
    const ZenixFit ask = fitZenixText(renderer, {NOTOSANS_14_FONT_ID, UI_12_FONT_ID, UI_10_FONT_ID}, card.blanked,
                                      w - 80, cardH - 2 * (lh12 + 36), EpdFontFamily::REGULAR);
    int ay = 98 + (cardH - ask.height()) / 2;
    for (const auto& line : ask.lines) {
      renderer.drawCenteredText(ask.fontId, ay, line.c_str(), true);
      ay += ask.lineH;
    }
    renderer.drawCenteredText(UI_12_FONT_ID, 98 + cardH - lh12 - 20, "Đoán từ còn thiếu, chạm để xem", true);
    return;
  }
  if (!zenixCardBack) {
    const std::string frontIpa = X4ProRuntime::vocabHideIpa() ? std::string() : ipaDisp;
    const int ipaH = frontIpa.empty() ? 0 : (8 + lh12);
    // Leave room for the hint line at the bottom of the card.
    const ZenixFit word = fitZenixText(renderer, {NOTOSANS_18_FONT_ID, NOTOSANS_14_FONT_ID, UI_12_FONT_ID}, card.word,
                                       w - 80, cardH - 2 * (lh12 + 36) - ipaH, EpdFontFamily::BOLD);
    int wy = 98 + (cardH - word.height() - ipaH) / 2;
    for (const auto& line : word.lines) {
      renderer.drawCenteredText(word.fontId, wy, line.c_str(), true, EpdFontFamily::BOLD);
      wy += word.lineH;
    }
    if (!frontIpa.empty()) {
      const std::string iShort = renderer.truncatedText(UI_12_FONT_ID, frontIpa.c_str(), w - 80);
      renderer.drawCenteredText(UI_12_FONT_ID, wy + 8, iShort.c_str(), true);
    }
    renderer.drawCenteredText(UI_12_FONT_ID, 98 + cardH - lh12 - 20, "Chạm vào thẻ để xem nghĩa", true);
    return;
  }

  int cy = 122;
  const ZenixFit backWord = fitZenixText(renderer, {NOTOSANS_18_FONT_ID, NOTOSANS_14_FONT_ID, UI_12_FONT_ID}, card.word,
                                         w - 88, 170, EpdFontFamily::BOLD);
  for (const auto& line : backWord.lines) {
    renderer.drawText(backWord.fontId, 44, cy, line.c_str(), true, EpdFontFamily::BOLD);
    cy += backWord.lineH;
  }
  cy += 6;
  if (!ipaDisp.empty()) {
    const std::string iShort = renderer.truncatedText(UI_12_FONT_ID, ipaDisp.c_str(), w - 88);
    renderer.drawText(UI_12_FONT_ID, 44, cy, iShort.c_str(), true);
    cy += lh12 + 8;
  }
  renderer.drawLine(44, cy, w - 44, cy, true);
  cy += 16;
  // The answer gets whatever is left of the card; Han-Viet and the example keep room only if they exist.
  const int cardBottom = 98 + cardH - 12;
  const int reserved = (card.hanviet.empty() ? 0 : lh12 + 10) +
                       (card.example.empty() ? 0 : (card.blanked.empty() ? 2 : 4) * (lh12 + 2) + 10);
  const ZenixFit meaning = fitZenixText(renderer, {UI_12_FONT_ID, UI_10_FONT_ID}, card.meaning, w - 88,
                                        cardBottom - cy - reserved, EpdFontFamily::BOLD);
  for (const auto& line : meaning.lines) {
    renderer.drawText(meaning.fontId, 44, cy, line.c_str(), true, EpdFontFamily::BOLD);
    cy += meaning.lineH;
  }
  cy += 10;
  if (!card.hanviet.empty()) {
    const int room = std::min(2, (cardBottom - cy) / (lh12 + 2));
    std::string hvLine = std::string("Hán Việt: ") + card.hanviet;
    drawZenixWrappedLines(renderer, UI_12_FONT_ID, 44, cy, w - 88, hvLine, room, EpdFontFamily::BOLD);
    cy += 8;
  }
  if (!card.example.empty()) {
    const int room = std::min(4, (cardBottom - cy) / (lh12 + 2));
    drawZenixWrappedLines(renderer, UI_12_FONT_ID, 44, cy, w - 88, card.example, room, EpdFontFamily::REGULAR);
  }

  const char* rLbl[4] = {"Quên", "Khó", "Nhớ", "Dễ"};
  static const int kQPrev[4] = {1, 3, 4, 5};
  char rSubBuf[4][20];
  const char* rSub[4];
  for (int i = 0; i < 4; ++i) {
    formatZenixInterval(rSubBuf[i], sizeof(rSubBuf[i]), X4ProRuntime::previewVocabIntervalDays(card.word, kQPrev[i]));
    rSub[i] = rSubBuf[i];
  }
  const int btnY = h - 98;
  const int btnH = 78;
  renderer.drawCenteredText(SMALL_FONT_ID, btnY - 22, "Nút trái: Quên  ·  Nút phải: Nhớ", true);
  const int bw = (w - 48 - 24) / 4;
  const int lh10 = zenixLineH(renderer, UI_10_FONT_ID);
  const int pairH = lh12 + 2 + lh10;
  const int bTopPad = std::max(4, (btnH - pairH) / 2);
  for (int i = 0; i < 4; ++i) {
    const int bx = 24 + i * (bw + 8);
    if (i == 2)
      zFill(renderer, bx, btnY, bw, btnH, 12, Color::Black);
    else
      zFrame(renderer, bx, btnY, bw, btnH, 2, 12, true);
    const bool ink = (i != 2);
    const int lw = renderer.getTextWidth(UI_12_FONT_ID, rLbl[i], EpdFontFamily::BOLD);
    const int sw = renderer.getTextWidth(UI_10_FONT_ID, rSub[i]);
    renderer.drawText(UI_12_FONT_ID, bx + (bw - lw) / 2, btnY + bTopPad, rLbl[i], ink, EpdFontFamily::BOLD);
    renderer.drawText(UI_10_FONT_ID, bx + (bw - sw) / 2, btnY + bTopPad + lh12 + 2, rSub[i], ink);
  }
}

void HomeActivity::prepareZenixQuizQuestion() {
  zenixQuizPicked = -1;
  gZenixQuizFocus = -1;
  zenixQuizAnswerIdx = 0;
  gZenixQuizCount = 0;
  if (zenixCards.empty()) return;
  const uint8_t dir = X4ProRuntime::vocabQuizDir();
  gZenixQuizIsViToEn = (dir == 1) ? true : (dir == 2 ? (random(2) == 1) : false);
  const size_t n = zenixCards.size();
  const size_t cur = zenixCardIdx % n;
  const auto optionTextOf = [&](const size_t i) -> std::string {
    if (gZenixQuizIsViToEn) {
      return i < n ? zenixCards[i].word : gZenixWordPool[i - n];
    }
    const std::string& rawM = i < n ? zenixCards[i].meaning : gZenixMeaningPool[i - n];
    return X4ProRuntime::compactVocabQuizMeaning(rawM);
  };
  const size_t poolSz = gZenixQuizIsViToEn ? gZenixWordPool.size() : gZenixMeaningPool.size();
  const size_t total = n + poolSz;
  size_t picks[4] = {cur, cur, cur, cur};
  int count = 1;
  const size_t start = static_cast<size_t>(random(static_cast<long>(total)));
  for (size_t step = 0; step < total && count < 4; ++step) {
    const size_t cand = (start + step) % total;
    const std::string candTxt = optionTextOf(cand);
    if (candTxt.empty()) continue;
    bool dup = false;
    for (int j = 0; j < count && !dup; ++j) dup = (optionTextOf(picks[j]) == candTxt);
    if (!dup) picks[count++] = cand;
  }
  const int answer = static_cast<int>(random(count));
  std::swap(picks[0], picks[answer]);
  zenixQuizAnswerIdx = answer;
  for (int i = 0; i < 4; ++i) zenixQuizOptions[i] = picks[i];
  gZenixQuizCount = count;
}

void HomeActivity::renderZenixQuiz() {
  const int w = renderer.getScreenWidth();
  drawZenixSubHeader(renderer, "Kiểm tra", "DRILL");

  if (zenixCards.empty()) {
    renderer.drawCenteredText(UI_12_FONT_ID, 300, "Chưa có từ trong /Vocab/reading.tsv", true);
    return;
  }
  const size_t cur = zenixCardIdx % zenixCards.size();
  const auto& card = zenixCards[cur];
  char qBuf[64];
  snprintf(qBuf, sizeof(qBuf), "Câu %d · đúng %d", zenixQuizTotal + (zenixQuizPicked < 0 ? 1 : 0), zenixQuizCorrect);
  renderer.drawText(UI_10_FONT_ID, 24, 66, qBuf, true);

  zFrame(renderer, 24, 102, w - 48, 178, 2, 14, true);
  if (isHaloTheme()) {
    haloTag(renderer, 38, 102, "TARGET");
    if (zenixQuizTotal > 0)
      x4halo::segmentBar(renderer, w - 24 - 150, 68, 150, 10, 10, zenixQuizCorrect * 10 / zenixQuizTotal);
  }
  const int lh18 = zenixLineH(renderer, NOTOSANS_18_FONT_ID);
  const int lh12 = zenixLineH(renderer, UI_12_FONT_ID);
  const int lh10 = zenixLineH(renderer, UI_10_FONT_ID);
  if (gZenixQuizIsViToEn) {
    const std::string promptM = X4ProRuntime::compactVocabQuizMeaning(card.meaning);
    const int pMaxW = w - 88;
    const int pW1 = renderer.getTextWidth(UI_12_FONT_ID, promptM.c_str(), EpdFontFamily::BOLD);
    if (pW1 <= pMaxW) {
      renderer.drawCenteredText(UI_12_FONT_ID, 102 + (178 - lh12) / 2, promptM.c_str(), true, EpdFontFamily::BOLD);
    } else {
      int py = 102 + 24;
      drawZenixWrappedLines(renderer, UI_12_FONT_ID, 44, py, pMaxW, promptM, 4, EpdFontFamily::BOLD);
    }
  } else {
    const bool validIpa = !card.ipa.empty() && (card.ipa.front() == '/' || card.ipa.front() == '[');
    const std::string ipaDisp =
        (validIpa && !X4ProRuntime::vocabHideIpa()) ? sanitizeZenixIpa(card.ipa) : std::string();
    const int ipaH = ipaDisp.empty() ? 0 : (8 + lh12);
    const ZenixFit word =
        fitZenixText(renderer, {NOTOSANS_18_FONT_ID, NOTOSANS_14_FONT_ID, UI_12_FONT_ID, UI_10_FONT_ID}, card.word,
                     w - 80, 162 - ipaH, EpdFontFamily::BOLD);
    int wy = 102 + (178 - word.height() - ipaH) / 2;
    for (const auto& line : word.lines) {
      renderer.drawCenteredText(word.fontId, wy, line.c_str(), true, EpdFontFamily::BOLD);
      wy += word.lineH;
    }
    if (!ipaDisp.empty()) {
      renderer.drawCenteredText(UI_12_FONT_ID, wy + 8, ipaDisp.c_str(), true);
    }
  }

  if (gZenixQuizCount < 2) {
    renderer.drawCenteredText(UI_12_FONT_ID, 360, "Cần ít nhất 2 từ khác nghĩa để kiểm tra", true);
    return;
  }

  for (int i = 0; i < gZenixQuizCount; ++i) {
    const int oy = 308 + i * 96;
    const int oh = 80;
    const bool isCorrect = (i == zenixQuizAnswerIdx);
    const bool isPicked = (i == zenixQuizPicked);
    bool filledBlack = false;
    if (zenixQuizPicked >= 0 && isCorrect) filledBlack = true;
    if (filledBlack)
      zFill(renderer, 24, oy, w - 48, oh, 12, Color::Black);
    else
      zFrame(renderer, 24, oy, w - 48, oh, isPicked ? 4 : 2, 12, true);

    const char* prefix[4] = {"A. ", "B. ", "C. ", "D. "};
    const size_t opt = static_cast<size_t>(zenixQuizOptions[i]);
    const std::string optBody =
        gZenixQuizIsViToEn
            ? (opt < zenixCards.size() ? zenixCards[opt].word : gZenixWordPool[opt - zenixCards.size()])
            : X4ProRuntime::compactVocabQuizMeaning(
                  opt < zenixCards.size() ? zenixCards[opt].meaning : gZenixMeaningPool[opt - zenixCards.size()]);
    std::string optText = std::string(prefix[i]) + optBody;
    const int optMaxW = w - 84;
    const int optW1 = renderer.getTextWidth(UI_12_FONT_ID, optText.c_str(),
                                            (filledBlack || isPicked) ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
    if (optW1 <= optMaxW) {
      const int ty = oy + (oh - lh12) / 2;
      renderer.drawText(UI_12_FONT_ID, 40, ty, optText.c_str(), !filledBlack,
                        (filledBlack || isPicked) ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
    } else {
      const auto optStyle = (filledBlack || isPicked) ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR;
      const ZenixFit fit = fitZenixText(renderer, {UI_10_FONT_ID, SMALL_FONT_ID}, optText, optMaxW, oh - 4, optStyle);
      int ty = oy + (oh - fit.height()) / 2;
      for (const auto& line : fit.lines) {
        renderer.drawText(fit.fontId, 40, ty, line.c_str(), !filledBlack, optStyle);
        ty += fit.lineH;
      }
    }
  }

  if (zenixQuizPicked < 0 && gZenixQuizFocus >= 0 && gZenixQuizFocus < gZenixQuizCount) {
    zFrame(renderer, 19, 308 + gZenixQuizFocus * 96 - 5, w - 38, 90, 3, 15, true);
  }

  if (zenixQuizPicked >= 0) {
    const bool right = (zenixQuizPicked == zenixQuizAnswerIdx);
    if (!right && !card.example.empty()) {
      const std::string exLine = renderer.truncatedText(UI_10_FONT_ID, card.example.c_str(), w - 48);
      renderer.drawText(UI_10_FONT_ID, 24, 682, exLine.c_str(), true);
    }
    if (!gZenixQuizWrongMode && !gZenixQuizWrongIdx.empty()) {
      const int qGap = 10;
      const int qW1 = (w - 48 - qGap) * 60 / 100;
      const int qW2 = (w - 48 - qGap) - qW1;
      zFill(renderer, 24, 706, qW1, 56, 12, Color::Black);
      drawZenixPillText(renderer, UI_10_FONT_ID, 24, 706, qW1, 56, right ? "Đúng! Câu tiếp >" : "Sai · Câu tiếp >",
                        false, EpdFontFamily::BOLD);
      char wb[32];
      snprintf(wb, sizeof(wb), "Ôn %u từ sai", static_cast<unsigned>(gZenixQuizWrongIdx.size()));
      zFrame(renderer, 24 + qW1 + qGap, 706, qW2, 56, 2, 12, true);
      drawZenixPillText(renderer, UI_10_FONT_ID, 24 + qW1 + qGap, 706, qW2, 56, wb, true, EpdFontFamily::BOLD);
    } else {
      zFill(renderer, 24, 706, w - 48, 56, 12, Color::Black);
      const char* nextLbl = gZenixQuizWrongMode ? (right ? "Đúng! Từ sai tiếp >" : "Sai · Từ sai tiếp >")
                                                : (right ? "Chính xác! Câu tiếp >" : "Chưa đúng · Câu tiếp >");
      drawZenixPillText(renderer, UI_12_FONT_ID, 24, 706, w - 48, 56, nextLbl, false, EpdFontFamily::BOLD);
    }
  }
}

void HomeActivity::renderZenixBackup() {
  const int w = renderer.getScreenWidth();
  drawZenixSubHeader(renderer, "Sao lưu & Khôi phục", "BACKUP");

  const int lh12 = zenixLineH(renderer, UI_12_FONT_ID);
  const int cardX = 20, cardY = 82, cardW = w - 40, cardH = 186;
  const int textX = cardX + 16, textW = cardW - 32;
  zFrame(renderer, cardX, cardY, cardW, cardH, 2, 12, true);
  if (isHaloTheme()) haloTag(renderer, cardX + 14, cardY, "ARCHIVE");
  int y = cardY + 18;
  renderer.drawText(UI_12_FONT_ID, textX, y, "Sao lưu 1 file gọn trên thẻ nhớ", true, EpdFontFamily::BOLD);
  y += lh12 + 8;
  drawZenixWrappedLines(renderer, UI_10_FONT_ID, textX, y, textW,
                        "Gồm: thống kê đọc, yêu thích, sách xong, tiến độ ôn từ, vạch dẫn dòng, đèn vàng.", 3,
                        EpdFontFamily::REGULAR);
  y += 8;
  renderer.drawText(SMALL_FONT_ID, textX, y, "Không lưu mật khẩu Wi-Fi.", true);

  zFill(renderer, 32, 300, w - 64, 60, 12, Color::Black);
  drawZenixPillText(renderer, UI_12_FONT_ID, 32, 300, w - 64, 60, "Sao lưu ngay", false, EpdFontFamily::BOLD);

  zFrame(renderer, 32, 382, w - 64, 60, 2, 12, true);
  drawZenixPillText(renderer, UI_12_FONT_ID, 32, 382, w - 64, 60,
                    gZenixRestoreArmed ? "Chạm lần nữa để khôi phục" : "Khôi phục từ file sao lưu", true,
                    EpdFontFamily::REGULAR);

  if (!zenixBackupStatus.empty()) {
    zFrame(renderer, 24, 480, w - 48, 68, 2, 10, true);
    const std::string stShort = renderer.truncatedText(UI_12_FONT_ID, zenixBackupStatus.c_str(), w - 76);
    renderer.drawCenteredText(UI_12_FONT_ID, 480 + (68 - lh12) / 2, stShort.c_str(), true, EpdFontFamily::BOLD);
  }
}

static constexpr int kZenixListPerPage = 6;
static constexpr int kZenixPagerY = 710;

// Recent: the whole recent store. Favorites: every favorite, recent or not.
static std::vector<RecentBook> buildZenixList(const bool favOnly) {
  std::vector<RecentBook> out;
  const auto& recents = RECENT_BOOKS.getBooks();
  if (!favOnly) {
    for (const auto& b : recents) {
      if (!RecentBooksStore::isMissing(b) && !isSystemHiddenTxtHome(b.path)) out.push_back(b);
    }
    return out;
  }
  X4ProRuntime::loadFavorites();
  for (const auto& path : X4ProRuntime::favoritesList()) {
    RecentBook book;
    book.path = path;
    for (const auto& b : recents) {
      if (b.path == path) {
        book = b;
        break;
      }
    }
    if (RecentBooksStore::isMissing(book)) continue;
    if (book.title.empty()) {
      const size_t slash = path.rfind('/');
      book.title = path.substr(slash == std::string::npos ? 0 : slash + 1);
      const size_t dot = book.title.rfind('.');
      if (dot != std::string::npos && dot > 0) book.title.resize(dot);
    }
    out.push_back(std::move(book));
  }
  return out;
}

static int zenixPageCount(const size_t n) {
  return n == 0 ? 1 : static_cast<int>((n + kZenixListPerPage - 1) / kZenixListPerPage);
}

void HomeActivity::renderZenixRecentFav() {
  const int w = renderer.getScreenWidth();
  drawZenixSubHeader(renderer, isHaloTheme() ? "Hồ sơ nhiệm vụ" : "Sách đọc gần đây", "ARCHIVE");

  const auto recentList = buildZenixList(false);
  const auto favList = buildZenixList(true);
  const size_t favCount = favList.size();
  const auto& list = zenixRecentFavOnly ? favList : recentList;

  const int lh12 = zenixLineH(renderer, UI_12_FONT_ID);
  const int lh10 = zenixLineH(renderer, UI_10_FONT_ID);
  const int tabY = 66;
  char t1[32], t2[32];
  snprintf(t1, sizeof(t1), "Gần đây (%u)", static_cast<unsigned>(recentList.size()));
  snprintf(t2, sizeof(t2), "Yêu thích (%u)", static_cast<unsigned>(favCount));
  const int t1w = renderer.getTextWidth(UI_12_FONT_ID, t1, EpdFontFamily::BOLD);
  const int t2w = renderer.getTextWidth(UI_12_FONT_ID, t2, EpdFontFamily::BOLD);
  if (isHaloTheme()) {
    const int tabW = w / 2 - 22;
    for (int i = 0; i < 2; ++i) {
      const bool active = (i == 1) == zenixRecentFavOnly;
      const int tx0 = 16 + i * (tabW + 12);
      if (active)
        x4halo::fillChamfer(renderer, tx0, tabY - 6, tabW, lh12 + 14, 8);
      else
        x4halo::frameChamfer(renderer, tx0, tabY - 6, tabW, lh12 + 14, 8, 2);
      const int tw = i == 0 ? t1w : t2w;
      renderer.drawText(UI_12_FONT_ID, tx0 + (tabW - tw) / 2, tabY + 1, i == 0 ? t1 : t2, !active, EpdFontFamily::BOLD);
    }
  } else {
    renderer.drawText(UI_12_FONT_ID, 20, tabY, t1, true,
                      !zenixRecentFavOnly ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
    if (!zenixRecentFavOnly) renderer.fillRect(20, tabY + lh12 + 2, t1w, 2, true);
    renderer.drawText(UI_12_FONT_ID, w / 2, tabY, t2, true,
                      zenixRecentFavOnly ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
    if (zenixRecentFavOnly) renderer.fillRect(w / 2, tabY + lh12 + 2, t2w, 2, true);
  }
  renderer.drawLine(0, tabY + lh12 + 10, w, tabY + lh12 + 10, true);

  const int startY = tabY + lh12 + 24;
  const int rowH = 82;
  if (list.empty()) {
    renderer.drawCenteredText(UI_12_FONT_ID, startY + 80,
                              zenixRecentFavOnly ? "Chưa có sách yêu thích nào" : "Chưa có sách đọc gần đây", true);
    return;
  }

  const int pages = zenixPageCount(list.size());
  const int page = std::clamp(gZenixListPage, 0, pages - 1);
  const size_t first = static_cast<size_t>(page) * kZenixListPerPage;
  if (pages > 1) {
    zFrame(renderer, 24, kZenixPagerY, 130, 52, 2, 12, true);
    drawZenixPillText(renderer, UI_12_FONT_ID, 24, kZenixPagerY, 130, 52, "< Trước", true, EpdFontFamily::REGULAR);
    zFrame(renderer, w - 154, kZenixPagerY, 130, 52, 2, 12, true);
    drawZenixPillText(renderer, UI_12_FONT_ID, w - 154, kZenixPagerY, 130, 52, "Sau >", true, EpdFontFamily::REGULAR);
    char pg[24];
    snprintf(pg, sizeof(pg), "Trang %d/%d", page + 1, pages);
    renderer.drawCenteredText(UI_12_FONT_ID, kZenixPagerY + (52 - lh12) / 2, pg, true);
  }

  renderer.drawCenteredText(SMALL_FONT_ID, renderer.getScreenHeight() - 30, "Nút trái/phải: chọn  ·  Xác nhận: mở",
                            true);
  for (size_t r = 0; r < static_cast<size_t>(kZenixListPerPage) && first + r < list.size(); ++r) {
    const auto& b = list[first + r];
    const int ry = startY + static_cast<int>(r) * (rowH + 10);
    if (isHaloTheme()) {
      x4halo::frameChamfer(renderer, 16, ry, w - 32, rowH, 12, 2);
      x4halo::fillChamfer(renderer, 16, ry + 14, 6, rowH - 28, 2);
    } else {
      renderer.drawRoundedRect(16, ry, w - 32, rowH, 2, 10, true);
    }
    const std::string tShort = renderer.truncatedText(UI_12_FONT_ID, b.title.c_str(), w - 104, EpdFontFamily::BOLD);
    const int lh12r = zenixLineH(renderer, UI_12_FONT_ID);
    const int padY = std::max(8, (rowH - (lh12r + 4 + lh10)) / 2);
    renderer.drawText(UI_12_FONT_ID, 30, ry + padY, tShort.c_str(), true, EpdFontFamily::BOLD);
    if (!b.author.empty()) {
      const std::string aShort = renderer.truncatedText(UI_10_FONT_ID, b.author.c_str(), w - 104);
      renderer.drawText(UI_10_FONT_ID, 30, ry + padY + lh12r + 4, aShort.c_str(), true);
    }
    drawZenixHeartToggle(renderer, w - 56, ry + (rowH - 18) / 2, X4ProRuntime::isFavoriteBook(b.path));
    if (static_cast<int>(r) == gZenixRecentFocus) zFrame(renderer, 11, ry - 5, w - 22, rowH + 10, 3, 16, true);
  }
}

void HomeActivity::refreshZenixPicks() {
  struct ZenixSugCand {
    std::string path;
    std::string title;
    std::string author;
    std::string genre;
    std::string coverBmpPath;
  };
  ZenixSugCand pickedBooks[2];
  bool pickedOk[2] = {false, false};

  if (!recentBooks.empty()) {
    uint32_t curDayKey = 0u;
    {
      const time_t nowT = X4ProRuntime::wallClockNow();
      if (nowT > 1700000000) {
        struct tm* lt = localtime(&nowT);
        if (lt) curDayKey = static_cast<uint32_t>((lt->tm_year + 1900) * 10000 + (lt->tm_mon + 1) * 100 + lt->tm_mday);
      } else {
        curDayKey = 1337u;
      }
    }
    const bool usePickCache = !gZenixPickCacheDirty && gZenixPickCacheCurPath == recentBooks[0].path &&
                              gZenixPickCacheDayKey == curDayKey && gZenixPickCacheSalt == gZenixPickSalt;
    if (usePickCache) {
      for (int i = 0; i < 2; ++i) {
        pickedOk[i] = gZenixPickCache[i].ok;
        if (pickedOk[i]) {
          pickedBooks[i] = {gZenixPickCache[i].path, gZenixPickCache[i].title, gZenixPickCache[i].author,
                            gZenixPickCache[i].genre, gZenixPickCache[i].coverBmpPath};
        }
      }
    } else {
      // Load /.crosspoint/genres.tsv (cached EPUB <dc:subject> tags from Library "Thể loại" tab)
      auto loadGenreTagsMap = []() -> std::unordered_map<std::string, std::string> {
        std::unordered_map<std::string, std::string> map;
        HalFile gf;
        if (!Storage.openFileForRead("HOM", "/.crosspoint/genres.tsv", gf)) return map;
        std::string line;
        char chunk[256];
        while (gf.available()) {
          const int n = gf.read(chunk, sizeof(chunk));
          if (n <= 0) break;
          for (int i = 0; i < n; ++i) {
            const char ch = chunk[i];
            if (ch == '\r') continue;
            if (ch == '\n') {
              const size_t tab = line.find('\t');
              if (tab != std::string::npos && tab > 0) map[line.substr(0, tab)] = line.substr(tab + 1);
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
        gf.close();
        return map;
      };
      auto splitTags = [](const std::string& joined) -> std::vector<std::string> {
        std::vector<std::string> out;
        if (joined.empty()) return out;
        size_t start = 0;
        while (start <= joined.size()) {
          const size_t sep = joined.find('|', start);
          const std::string part =
              (sep == std::string::npos) ? joined.substr(start) : joined.substr(start, sep - start);
          if (!part.empty()) out.push_back(part);
          if (sep == std::string::npos) break;
          start = sep + 1;
        }
        return out;
      };
      auto sharesAnyTag = [&](const std::vector<std::string>& a, const std::string& joinedB) -> bool {
        if (a.empty() || joinedB.empty()) return false;
        const auto b = splitTags(joinedB);
        for (const auto& ta : a) {
          for (const auto& tb : b) {
            if (ta == tb) return true;
          }
        }
        return false;
      };
      auto genreFolder = [](const std::string& p) -> std::string {
        const size_t lastSlash = p.rfind('/');
        if (lastSlash == std::string::npos || lastSlash == 0) return "";
        const std::string dir = p.substr(0, lastSlash);
        if (dir == "/Books" || dir == "/books" || dir == "/Sach" || dir == "/sach" || dir == "/Ebooks" ||
            dir == "/ebooks") {
          return "";
        }
        return dir;
      };
      auto isHiddenSysTxt = [](const std::string& path) -> bool {
        const size_t slash = path.find_last_of('/');
        std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
        for (char& c : name) {
          if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        return name == "notice.txt" || name == "crash_report.txt" || name == "my clippings.txt" ||
               name == "license.txt" || name == "readme.txt";
      };

      // Build candidate pool from full LibraryIndex (fallback to recentBooks if index unavailable)
      std::vector<ZenixSugCand> cands;
      std::unordered_set<std::string> shelfPaths;
      for (size_t i = 0; i < std::min<size_t>(4, recentBooks.size()); ++i) shelfPaths.insert(recentBooks[i].path);

      library::LibraryIndexFile libIdx;
      if (libIdx.open(library::libraryIndexPath())) {
        const uint16_t total = libIdx.bookCount();
        cands.reserve(std::min<size_t>(total, 256));
        std::string path, title, author;
        for (uint16_t r = 0; r < total; ++r) {
          const uint16_t ord = libIdx.ordinalForRow(library::SortOrder::TitleAsc, r);
          if (ord == 0xFFFF) continue;
          library::ClixRecord rec{};
          if (!libIdx.readRecord(ord, rec)) continue;
          if (!libIdx.readPath(rec, path) || path.empty() || isHiddenSysTxt(path)) continue;
          if (shelfPaths.count(path) > 0) continue;
          if (X4ProRuntime::isBookFinished(path)) continue;
          if (!libIdx.readTitle(rec, title) || title.empty()) libIdx.readName(rec, title);
          if (!libIdx.readAuthor(rec, author)) author.clear();
          cands.push_back({path, title, author, "", ""});
        }
        libIdx.close();
      }
      if (cands.empty()) {
        const size_t startIdx = (recentBooks.size() > 4) ? 4 : 1;
        for (size_t i = startIdx; i < recentBooks.size(); ++i) {
          if (X4ProRuntime::isBookFinished(recentBooks[i].path)) continue;
          cands.push_back(
              {recentBooks[i].path, recentBooks[i].title, recentBooks[i].author, "", recentBooks[i].coverBmpPath});
        }
      }
      if (cands.empty() && recentBooks.size() > 1) {
        for (size_t i = 1; i < recentBooks.size(); ++i) {
          cands.push_back(
              {recentBooks[i].path, recentBooks[i].title, recentBooks[i].author, "", recentBooks[i].coverBmpPath});
        }
      }

      if (!cands.empty()) {
        // Deterministic daily seed mixed with gZenixPickSalt; if RTC isn't synced, mix millis() so it never freezes on
        // 20260101
        uint32_t seed = 2166136261u;
        const time_t nowT = X4ProRuntime::wallClockNow();
        uint32_t dayKey = 0u;
        if (nowT > 1700000000) {
          struct tm* lt = localtime(&nowT);
          if (lt) dayKey = static_cast<uint32_t>((lt->tm_year + 1900) * 10000 + (lt->tm_mon + 1) * 100 + lt->tm_mday);
        } else {
          dayKey = static_cast<uint32_t>(millis() / 60000u) + 1337u;
        }
        seed ^= dayKey;
        seed *= 16777619u;
        seed ^= (gZenixPickSalt * 2654435761u);
        seed *= 16777619u;
        for (char c : recentBooks[0].path) {
          seed ^= static_cast<uint8_t>(c);
          seed *= 16777619u;
        }
        auto nextRand = [&]() -> uint32_t {
          seed = seed * 1664525u + 1013904223u;
          return seed;
        };
        auto shuffleVec = [&](std::vector<int>& v) {
          for (size_t i = v.size(); i > 1; --i) {
            const size_t j = nextRand() % i;
            std::swap(v[i - 1], v[j]);
          }
        };

        const auto genreMap = loadGenreTagsMap();
        auto curGenreIt = genreMap.find(recentBooks[0].path);
        const std::vector<std::string> curTags =
            (curGenreIt != genreMap.end()) ? splitTags(curGenreIt->second) : std::vector<std::string>{};
        const std::string& curAuthor = recentBooks[0].author;
        const std::string curFolder = genreFolder(recentBooks[0].path);

        std::vector<int> aPool, gPool, anyPool;
        for (size_t i = 0; i < cands.size(); ++i) {
          const int idx = static_cast<int>(i);
          anyPool.push_back(idx);
          if (!curAuthor.empty() && cands[i].author == curAuthor) {
            aPool.push_back(idx);
          }
          auto it = genreMap.find(cands[i].path);
          if (!curTags.empty() && it != genreMap.end() && sharesAnyTag(curTags, it->second)) {
            gPool.push_back(idx);
          } else if (curTags.empty() && !curFolder.empty() && genreFolder(cands[i].path) == curFolder) {
            gPool.push_back(idx);
          }
        }
        shuffleVec(aPool);
        shuffleVec(gPool);
        shuffleVec(anyPool);

        auto pickFirst = [&](const std::vector<int>& pool, int avoidIdx) -> int {
          for (int idx : pool) {
            if (idx != avoidIdx) return idx;
          }
          return -1;
        };

        // User rule: Slot 1 = same genre (fallback same author -> random);
        //            Slot 2 = same author (fallback same genre -> random), never duplicating Slot 1.
        int pIdx[2] = {-1, -1};
        if (!gPool.empty()) {
          pIdx[0] = gPool[0];
        } else if (!aPool.empty()) {
          pIdx[0] = aPool[0];
        } else if (!anyPool.empty()) {
          pIdx[0] = anyPool[0];
        }

        if (pIdx[0] >= 0) {
          const int cA = pickFirst(aPool, pIdx[0]);
          if (cA >= 0) {
            pIdx[1] = cA;
          } else {
            const int cG = pickFirst(gPool, pIdx[0]);
            if (cG >= 0) {
              pIdx[1] = cG;
            } else {
              const int cAny = pickFirst(anyPool, pIdx[0]);
              if (cAny >= 0) {
                pIdx[1] = cAny;
              }
            }
          }
        }

        for (int i = 0; i < 2; ++i) {
          if (pIdx[i] < 0) continue;
          pickedBooks[i] = cands[static_cast<size_t>(pIdx[i])];
          pickedOk[i] = true;
          {
            auto git = genreMap.find(pickedBooks[i].path);
            if (git != genreMap.end() && !git->second.empty()) {
              std::string raw = git->second;
              size_t cut = raw.find_first_of("|,;");
              if (cut != std::string::npos) raw.resize(cut);
              while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) raw.erase(raw.begin());
              while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) raw.pop_back();
              pickedBooks[i].genre = raw;
            }
          }
          // Resolve cover BMP path only for the 2 chosen cards (fast, low RAM)
          if (pickedBooks[i].coverBmpPath.empty()) {
            for (const auto& rb : recentBooks) {
              if (rb.path == pickedBooks[i].path && !rb.coverBmpPath.empty()) {
                pickedBooks[i].coverBmpPath = rb.coverBmpPath;
                break;
              }
            }
          }
          if (pickedBooks[i].coverBmpPath.empty()) {
            if (FsHelpers::hasReflowableBookExtension(pickedBooks[i].path)) {
              auto epub = makeUniqueNoThrow<Epub>(pickedBooks[i].path, "/.crosspoint");
              if (epub) pickedBooks[i].coverBmpPath = epub->getThumbBmpPath();
            } else if (FsHelpers::hasXtcExtension(pickedBooks[i].path)) {
              auto xtc = makeUniqueNoThrow<Xtc>(pickedBooks[i].path, "/.crosspoint");
              if (xtc) pickedBooks[i].coverBmpPath = xtc->getThumbBmpPath();
            }
          }
        }
      }
      for (int i = 0; i < 2; ++i) {
        gZenixPickCache[i].ok = pickedOk[i];
        if (pickedOk[i]) {
          gZenixPickCache[i].path = pickedBooks[i].path;
          gZenixPickCache[i].title = pickedBooks[i].title;
          gZenixPickCache[i].author = pickedBooks[i].author;
          gZenixPickCache[i].genre = pickedBooks[i].genre;
          gZenixPickCache[i].coverBmpPath = pickedBooks[i].coverBmpPath;
        } else {
          gZenixPickCache[i] = ZenixPickCacheItem{};
        }
      }
      gZenixPickCacheCurPath = recentBooks[0].path;
      gZenixPickCacheDayKey = curDayKey;
      gZenixPickCacheSalt = gZenixPickSalt;
      gZenixPickCacheDirty = false;
    }
  }
  for (int i = 0; i < 2; ++i) {
    const bool ok = !recentBooks.empty() && gZenixPickCache[i].ok;
    gZenixPickPath[i] = ok ? gZenixPickCache[i].path : std::string();
    gZenixPickTitle[i] = ok ? gZenixPickCache[i].title : std::string();
  }
}

void HomeActivity::openHaloRecentPopup() {
  {
    RenderLock lock;  // the render task reads these while drawing
    for (int i = 0; i < 4; ++i) {
      gZenixPopupProgress[i] = static_cast<size_t>(i) < recentBooks.size() ? loadBookProgress(recentBooks[i].path) : -1;
    }
    zenixMoreOpen = false;
    zenixFavTab = false;
    gZenixRecentPopup = true;
  }
  requestUpdate();
}

void HomeActivity::renderHaloRecentPopup() {
  const HaloPopupLayout p = haloPopupLayout(renderer.getScreenWidth(), renderer.getScreenHeight());
  x4halo::fillChamfer(renderer, p.x + 4, p.y + 4, p.w, p.h, 18);
  x4halo::fillChamfer(renderer, p.x, p.y, p.w, p.h, 18, false);
  x4halo::frameChamfer(renderer, p.x, p.y, p.w, p.h, 18, 3);

  // Tabs and "see all"
  const char* tabs[2] = {"GẦN ĐÂY", "YÊU THÍCH"};
  for (int i = 0; i < 2; ++i) {
    const int tx = p.x + 12 + i * (p.tabW + 8);
    const bool on = (i == 1) == zenixFavTab;
    if (on) {
      x4halo::fillChamfer(renderer, tx, p.tabY, p.tabW, 36, 8);
    } else {
      x4halo::frameChamfer(renderer, tx, p.tabY, p.tabW, 36, 8, 1);
    }
    drawZenixPillText(renderer, UI_10_FONT_ID, tx, p.tabY, p.tabW, 36, tabs[i], !on, EpdFontFamily::BOLD);
  }
  drawZenixPillText(renderer, SMALL_FONT_ID, p.x + p.w - 124, p.tabY, 112, 36, "Xem tất cả >", true,
                    EpdFontFamily::BOLD);

  // Shelf
  const auto shelf = zenixFavTab ? buildZenixFavShelf() : recentBooks;
  if (shelf.empty()) {
    renderer.drawCenteredText(UI_10_FONT_ID, p.coverY + 66,
                              zenixFavTab ? "Nhấn giữ sách để thêm yêu thích" : "Chưa có sách gần đây", true);
  }
  for (size_t i = 0; i < shelf.size() && i < 4; ++i) {
    const int cx = p.coverX(i);
    drawZenixBitmapCover(shelf[i].coverBmpPath, cx, p.coverY, 104, 156, shelf[i].title);
    // Slot number on the cover corner, like the Armory tiles
    char slotNo[4];
    snprintf(slotNo, sizeof(slotNo), "%02d", static_cast<int>(i) + 1);
    x4halo::fillChamfer(renderer, cx, p.coverY, x4halo::textWidth(slotNo) + 18, 22, 5);
    x4halo::drawText(renderer, cx + 9, p.coverY + 5, slotNo, false);
    if (!zenixFavTab && gZenixPopupProgress[i] >= 0) {
      const int pct = std::clamp(gZenixPopupProgress[i], 0, 100);
      x4halo::segmentBar(renderer, cx, p.coverY + 164, 104, 10, 5, pct / 20);
    }
  }

  x4halo::fillChamfer(renderer, p.x + 12, p.closeY, p.w - 24, 44, 10);
  drawZenixPillText(renderer, UI_10_FONT_ID, p.x + 12, p.closeY, p.w - 24, 44, "ĐÓNG", false, EpdFontFamily::BOLD);
}

void HomeActivity::renderZenixMorePopup() {
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();
  X4ProRuntime::loadConfigs();
  if (isHaloTheme()) {
    renderHaloArsenal();
    return;
  }
  const int pw = 336, ph = 598;
  const int px = w - pw - 14, py = h - 66 - ph;
  const auto& st = X4ProRuntime::state();
  if (isHaloTheme()) {
    x4halo::fillChamfer(renderer, px + 4, py + 4, pw, ph, 18);
    x4halo::fillChamfer(renderer, px, py, pw, ph, 18, false);
    x4halo::frameChamfer(renderer, px, py, pw, ph, 18, 3);
  } else {
    renderer.fillRoundedRect(px + 3, py + 3, pw, ph, 14, Color::Black);
    renderer.fillRoundedRect(px, py, pw, ph, 14, Color::White);
    renderer.drawRoundedRect(px, py, pw, ph, 2, 14, true);
  }

  const std::string pomoItem = std::string("Pomodoro: ") + X4ProRuntime::pomodoroValueLabel();
  const std::string quoteItem =
      std::string("Trích dẫn: ") + X4ProRuntime::quoteSourceModeLabel(X4ProRuntime::loadQuoteSourceMode());
  const char* items[11] = {"Truyền tệp",
                           "Lịch sử tra từ",
                           pomoItem.c_str(),
                           quoteItem.c_str(),
                           "Cập nhật thời tiết",
                           "Sao lưu / Khôi phục",
                           "Cài đặt",
                           st.homeWeather ? "Thời tiết: Bật" : "Thời tiết: Tắt",
                           st.homeSuggest ? "Gợi ý Nên đọc: Bật" : "Gợi ý Nên đọc: Tắt",
                           st.readerRecap ? "Nhắc chỗ đang đọc: Bật" : "Nhắc chỗ đang đọc: Tắt",
                           "Gần đây"};
  const int rowH = 52;
  const int lh12 = zenixLineH(renderer, UI_12_FONT_ID);
  const int textOffY = (rowH - lh12) / 2;
  for (int i = 0; i < 11; ++i) {
    const int iy = py + 12 + i * rowH;
    if (i > 0) renderer.drawLine(px + 42, iy, px + pw - 16, iy, true);

    // 1-bit pixel-aligned 14x14 mini icon per row
    const int ix = px + 18;
    const int icy = iy + (rowH - 14) / 2;
    switch (i) {
      case 0:  // File transfer (Wi-Fi up/down arrows)
        renderer.drawLine(ix + 4, icy + 12, ix + 4, icy + 2, true);
        renderer.drawLine(ix + 4, icy + 2, ix + 1, icy + 5, true);
        renderer.drawLine(ix + 4, icy + 2, ix + 7, icy + 5, true);
        renderer.drawLine(ix + 10, icy + 2, ix + 10, icy + 12, true);
        renderer.drawLine(ix + 10, icy + 12, ix + 7, icy + 9, true);
        renderer.drawLine(ix + 10, icy + 12, ix + 13, icy + 9, true);
        break;
      case 1:  // Dict history lines
        renderer.drawLine(ix + 1, icy + 3, ix + 13, icy + 3, true);
        renderer.drawLine(ix + 1, icy + 7, ix + 10, icy + 7, true);
        renderer.drawLine(ix + 1, icy + 11, ix + 13, icy + 11, true);
        break;
      case 2:  // Pomodoro timer ring (+ filled dot when active)
        renderer.drawRoundedRect(ix + 1, icy + 1, 12, 12, 1, 6, true);
        if (st.pomoRunning && st.pomoMinutes > 0) {
          renderer.fillRect(ix + 5, icy + 5, 4, 4, true);
        } else {
          renderer.drawLine(ix + 7, icy + 4, ix + 7, icy + 7, true);
          renderer.drawLine(ix + 7, icy + 7, ix + 10, icy + 7, true);
        }
        break;
      case 3:  // Quote marks icon
        renderer.fillRect(ix + 2, icy + 3, 4, 4, true);
        renderer.drawLine(ix + 5, icy + 7, ix + 3, icy + 11, true);
        renderer.fillRect(ix + 8, icy + 3, 4, 4, true);
        renderer.drawLine(ix + 11, icy + 7, ix + 9, icy + 11, true);
        break;
      case 4:  // Weather sun circle
        renderer.drawRoundedRect(ix + 3, icy + 3, 8, 8, 1, 4, true);
        renderer.drawLine(ix + 7, icy, ix + 7, icy + 2, true);
        renderer.drawLine(ix + 7, icy + 12, ix + 7, icy + 14, true);
        renderer.drawLine(ix, icy + 7, ix + 2, icy + 7, true);
        renderer.drawLine(ix + 12, icy + 7, ix + 14, icy + 7, true);
        break;
      case 5:  // Backup box
        renderer.drawRect(ix + 1, icy + 2, 12, 10, true);
        renderer.drawLine(ix + 7, icy + 4, ix + 7, icy + 10, true);
        renderer.drawLine(ix + 4, icy + 7, ix + 7, icy + 10, true);
        renderer.drawLine(ix + 10, icy + 7, ix + 7, icy + 10, true);
        break;
      case 6:  // Settings sliders
        renderer.drawLine(ix + 1, icy + 4, ix + 13, icy + 4, true);
        renderer.fillRect(ix + 4, icy + 2, 3, 5, true);
        renderer.drawLine(ix + 1, icy + 10, ix + 13, icy + 10, true);
        renderer.fillRect(ix + 9, icy + 8, 3, 5, true);
        break;
      case 7:  // On/off boxes for the Home blocks
      case 8:
      case 9:
        renderer.drawRoundedRect(ix + 1, icy + 1, 12, 12, 1, 2, true);
        if (i == 7 ? st.homeWeather : (i == 8 ? st.homeSuggest : st.readerRecap))
          renderer.fillRect(ix + 4, icy + 4, 6, 6, true);
        break;
      case 10:  // Recent books clock
        renderer.drawRoundedRect(ix + 1, icy + 1, 12, 12, 1, 6, true);
        renderer.drawLine(ix + 7, icy + 4, ix + 7, icy + 7, true);
        renderer.drawLine(ix + 7, icy + 7, ix + 10, icy + 7, true);
        break;
      default:
        break;
    }

    const std::string lbl = renderer.truncatedText(UI_12_FONT_ID, items[i], pw - 76);
    renderer.drawText(UI_12_FONT_ID, px + 42, iy + textOffY, lbl.c_str(), true);
    if (i == 0 || i == 1 || i == 5 || i == 6) {
      const int rx = px + pw - 20;
      const int ry = iy + rowH / 2;
      renderer.drawLine(rx - 4, ry - 4, rx, ry, true);
      renderer.drawLine(rx, ry, rx - 4, ry + 4, true);
    }
    renderer.drawText(UI_12_FONT_ID, px + pw - 26, iy + textOffY, ">", true);
  }
}

bool HomeActivity::handleZenixTouch(const int tx, const int ty) {
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();

  bool toastCleared = false;
  if (!gZenixToast.empty()) {
    gZenixToast.clear();
    toastCleared = true;
  }
  if (gZenixBookMenuOpen) {
    const int pw = 296, hdrH = 48, rowH = 52;
    const int px = gZenixBookMenuX, py = gZenixBookMenuY;
    if (tx >= px && tx <= px + pw && ty >= py + hdrH && ty < py + hdrH + 3 * rowH) {
      const int row = (ty - (py + hdrH)) / rowH;
      const std::string chosenPath = gZenixBookMenuPath;
      gZenixBookMenuOpen = false;
      haptic_feedback::touchAction();
      if (row == 0 && !chosenPath.empty()) {
        const bool added = X4ProRuntime::toggleFavoriteBook(chosenPath);
        invalidateZenixFavShelf();
        gZenixToast = added ? "Đã thêm vào Yêu thích" : "Đã bỏ khỏi Yêu thích";
        gZenixToastUntilMs = millis() + 2500;
        requestUpdate();
        return true;
      } else if (row == 1 && !chosenPath.empty()) {
        onRecentBookSelected(chosenPath);
        return true;
      }
      requestUpdate();
      return true;
    }
    gZenixBookMenuOpen = false;
    requestUpdate();
    return true;
  }
  if (gZenixDictHistOpen) {
    const int pw = w - 64;
    const int ph = 540;
    const int px = 32;
    const int py = 120;
    const int btnY = py + ph - 64;
    const int btnW = (pw - 52) / 2;
    if (ty >= btnY && ty <= btnY + 48 && tx >= px + 20 && tx <= px + 20 + btnW) {
      if (!gZenixClearArmed) {
        gZenixClearArmed = true;
        requestUpdate();
        return true;
      }
      gZenixClearArmed = false;
      X4ProRuntime::clearDictHistory();
      gZenixToast = "Đã xóa lịch sử tra từ";
      gZenixToastUntilMs = millis() + 3000;
      gZenixDictHistOpen = false;
      requestUpdate();
      return true;
    }
    gZenixDictHistOpen = false;
    requestUpdate();
    return true;
  }
  if (gZenixRecentPopup) {
    const HaloPopupLayout p = haloPopupLayout(w, h);
    const auto hit = [tx, ty](const int x, const int y, const int hw, const int hh) {
      return tx >= x && tx < x + hw && ty >= y && ty < y + hh;
    };
    haptic_feedback::touchAction();
    const int cover = haloPopupCoverAt(w, h, tx, ty);
    if (!hit(p.x, p.y, p.w, p.h) || hit(p.x + 12, p.closeY, p.w - 24, 44)) {
      gZenixRecentPopup = false;
    } else if (hit(p.x + 12, p.tabY, p.tabW, 36)) {
      zenixFavTab = false;
    } else if (hit(p.x + 20 + p.tabW, p.tabY, p.tabW, 36)) {
      zenixFavTab = true;
    } else if (hit(p.x + p.w - 124, p.tabY, 112, 36)) {
      gZenixRecentPopup = false;
      zenixRecentFavOnly = zenixFavTab;
      gZenixListPage = 0;
      zenixView = ZenixView::RecentFav;
    } else if (cover >= 0) {
      const auto shelf = zenixFavTab ? buildZenixFavShelf() : recentBooks;
      if (static_cast<size_t>(cover) < shelf.size()) {
        onRecentBookSelected(shelf[cover].path);
        return true;
      }
    }
    requestUpdate();
    return true;
  }
  if (zenixMoreOpen) {
    const int pw = 336, ph = 598;
    const int px = w - pw - 14, py = h - 66 - ph;
    int row = -1;
    if (isHaloTheme()) {
      const int tiles = slotItem() != HomeMenuItem::NONE ? kHaloArsenalMax : kHaloArsenalBase;
      for (int i = 0; i < tiles; ++i) {
        const Rect r = haloTileRect(w, i, tiles);
        if (tx >= r.x && tx < r.x + r.width && ty >= r.y && ty < r.y + r.height) row = kHaloArsenal[i];
      }
    } else if (tx >= px && tx <= px + pw && ty >= py + 12 && ty < py + 12 + 11 * 52) {
      row = (ty - (py + 12)) / 52;
    }
    if (row >= 0) {
      zenixMoreOpen = false;
      haptic_feedback::touchAction();
      switch (row) {
        case 0:
          onFileTransferOpen();
          return true;
        case 1:
          gZenixClearArmed = false;
          gZenixDictHistOpen = true;
          requestUpdate();
          return true;
        case 2: {
          X4ProRuntime::cyclePomodoro(millis());
          gZenixToast = std::string("Pomodoro: ") + X4ProRuntime::pomodoroValueLabel();
          gZenixToastUntilMs = millis() + 3000;
          requestUpdate();
          return true;
        }
        case 3: {
          const uint8_t m = X4ProRuntime::cycleQuoteSourceMode();
          gZenixToast = std::string("Trích dẫn: ") + X4ProRuntime::quoteSourceModeLabel(m);
          gZenixToastUntilMs = millis() + 3000;
          requestUpdate();
          return true;
        }
        case 4: {
          startZenixWeather();
          return true;
        }
        case 5:
          gZenixRestoreArmed = false;
          zenixBackupStatus.clear();
          zenixView = ZenixView::Backup;
          requestUpdate();
          return true;
        case 6:
          onSettingsOpen();
          return true;
        case 7:
        case 8:
        case 9: {
          {
            RenderLock lock;  // the render task reads these while drawing
            auto& st = X4ProRuntime::state();
            if (row == 7)
              st.homeWeather = !st.homeWeather;
            else if (row == 8)
              st.homeSuggest = !st.homeSuggest;
            else
              st.readerRecap = !st.readerRecap;
            X4ProRuntime::saveHomeUiCfg();
          }
          requestUpdate();
          return true;
        }
        case 10:
          openHaloRecentPopup();
          return true;
        case 11:
          onFileBrowserOpen();
          return true;
        case 12:
          if (slotItem() == HomeMenuItem::PLUGINS)
            onPluginsOpen();
          else if (slotItem() == HomeMenuItem::OPDS_BROWSER)
            onOpdsBrowserOpen();
          return true;
        default:
          break;
      }
    }
    zenixMoreOpen = false;
    requestUpdate();
    return true;
  }

  // Bottom bar is hidden on Stats and Flashcard views (matching Zenix)
  if (isDashTheme() && zenixView == ZenixView::Dashboard && ty < h - 62) {
    const bool onCover =
        tx >= kDashCoverX && tx < kDashCoverX + kDashCoverW && ty >= kDashCoverY && ty < kDashCoverY + kDashCoverH;
    const bool onButton = ty >= kDashBtnY && ty < kDashBtnY + kDashBtnH;
    if ((onCover || onButton) && hasContinueReading && !recentBooks.empty()) {
      haptic_feedback::touchAction();
      onRecentBookSelected(recentBooks[0].path);
    } else if (toastCleared) {
      requestUpdate();
    }
    return true;
  }
  if (isHaloTheme() && zenixView == ZenixView::Dashboard) {
    const bool hasBook = hasContinueReading && !recentBooks.empty();
    int row = -1;
    if (ty >= kHaloCardY && ty < kHaloCardY + kHaloCardH) {
      row = 0;
    } else if (ty >= kHaloShieldY && ty < kHaloShieldY + kHaloShieldH) {
      row = 3;
    } else if (ty >= kHaloMenuY && ty < kHaloMenuY + 5 * kHaloRowH) {
      row = (ty - kHaloMenuY) / kHaloRowH;
    }
    if (row < 0) {
      if (toastCleared) requestUpdate();
      return true;
    }
    haptic_feedback::touchAction();
    const bool onCard = ty >= kHaloCardY && ty < kHaloCardY + kHaloCardH;
    if (onCard && hasBook) {
      onRecentBookSelected(recentBooks[0].path);
    } else if (row == 0 && !onCard) {
      openHaloRecentPopup();
    } else if (row <= 1) {
      onLibraryOpen();
    } else if (row == 2) {
      {
        RenderLock lock;  // the render task reads zenixCards
        loadZenixVocab();
        zenixView = ZenixView::Vocab;
      }
      requestUpdate();
    } else if (row == 3) {
      zenixView = ZenixView::Stats;
      gHaloStatsPage = 0;
      requestUpdate();
    } else {
      zenixMoreOpen = true;
      requestUpdate();
    }
    return true;
  }
  if ((zenixView == ZenixView::Dashboard || zenixView == ZenixView::Vocab) && ty >= h - 62) {
    const int tab = std::clamp(tx / (w / 4), 0, 3);
    haptic_feedback::touchAction();
    if (tab == 0) {
      zenixMoreOpen = false;
      onLibraryOpen();
    } else if (tab == 1) {
      zenixMoreOpen = false;
      zenixView = ZenixView::Stats;
      gHaloStatsPage = 0;
      requestUpdate();
    } else if (tab == 2) {
      zenixMoreOpen = false;
      {
        RenderLock lock;  // the render task reads zenixCards
        loadZenixVocab();
        zenixView = ZenixView::Vocab;
      }
      requestUpdate();
    } else {
      zenixMoreOpen = !zenixMoreOpen;
      requestUpdate();
    }
    return true;
  }

  if (zenixView != ZenixView::Dashboard && ty < 56 && tx < 260) {
    haptic_feedback::touchAction();
    if (zenixView == ZenixView::Flashcard || zenixView == ZenixView::Quiz) {
      RenderLock lock;   // the render task reads zenixCards
      loadZenixVocab();  // refresh due / learned counts after studying
      zenixView = ZenixView::Vocab;
    } else {
      zenixView = ZenixView::Dashboard;
    }
    requestUpdate();
    return true;
  }

  if (zenixView == ZenixView::Stats) {
    if (isHaloTheme() && ty >= 60 && ty <= 98) {
      haptic_feedback::touchAction();
      gHaloStatsPage = tx >= w / 2 ? 1 : 0;
      requestUpdate();
      return true;
    }
    // "Mục tiêu" box: right half goes up, left part of the box goes down
    const bool onGoalBox = isHaloTheme() ? (gHaloStatsPage == 0 && ty >= 548 && ty <= 596) : (ty >= 472 && ty <= 516);
    if (onGoalBox && tx >= w / 3) {
      haptic_feedback::touchAction();
      {
        RenderLock lock;
        X4ProRuntime::stepDailyGoal(tx >= w * 2 / 3 ? 1 : -1);
      }
      requestUpdate();
    }
    if (toastCleared) requestUpdate();
    return true;
  }

  if (zenixView == ZenixView::RecentFav) {
    if (ty >= 56 && ty <= 104) {
      haptic_feedback::touchAction();
      zenixRecentFavOnly = (tx >= w / 2);
      gZenixListPage = 0;
      requestUpdate();
      return true;
    }
    const auto list = buildZenixList(zenixRecentFavOnly);
    const int pages = zenixPageCount(list.size());
    const int page = std::clamp(gZenixListPage, 0, pages - 1);
    if (pages > 1 && ty >= kZenixPagerY && ty <= kZenixPagerY + 52) {
      if (tx < 180 || tx > w - 180) {
        haptic_feedback::touchAction();
        gZenixListPage = (page + (tx < 180 ? pages - 1 : 1)) % pages;
        requestUpdate();
      }
      return true;
    }
    const int lh12 = zenixLineH(renderer, UI_12_FONT_ID);
    const int startY = 66 + lh12 + 24;
    const int rowH = 82;
    if (ty >= startY) {
      const int row = (ty - startY) / (rowH + 10);
      const size_t idx = static_cast<size_t>(page) * kZenixListPerPage + static_cast<size_t>(row);
      if (row >= 0 && row < kZenixListPerPage && idx < list.size()) {
        const auto& b = list[idx];
        haptic_feedback::touchAction();
        if (tx >= w - 84) {
          const bool added = X4ProRuntime::toggleFavoriteBook(b.path);
          invalidateZenixFavShelf();
          gZenixToast = added ? "Đã thêm vào Yêu thích" : "Đã bỏ khỏi Yêu thích";
          gZenixToastUntilMs = millis() + 2500;
          requestUpdate();
        } else {
          onRecentBookSelected(b.path);
        }
      }
    }
    return true;
  }

  if (zenixView == ZenixView::Backup) {
    if (ty >= 300 && ty <= 360) {
      haptic_feedback::touchAction();
      gZenixRestoreArmed = false;
      X4ProRuntime::exportPersonalBackup(zenixBackupStatus);
      requestUpdate();
      return true;
    }
    if (ty >= 382 && ty <= 442) {
      haptic_feedback::touchAction();
      if (!gZenixRestoreArmed) {
        gZenixRestoreArmed = true;
        zenixBackupStatus = "Dữ liệu hiện tại sẽ bị ghi đè";
      } else {
        gZenixRestoreArmed = false;
        X4ProRuntime::importPersonalBackup(zenixBackupStatus);
        invalidateZenixFavShelf();
      }
      requestUpdate();
      return true;
    }
    return true;
  }

  if (zenixView == ZenixView::Quiz) {
    if (zenixCards.empty()) return true;
    if (gZenixQuizCount < 2) return true;
    if (zenixQuizPicked < 0) {
      for (int i = 0; i < gZenixQuizCount; ++i) {
        const int oy = 308 + i * 96;
        if (ty >= oy && ty <= oy + 80) {
          zenixQuizPicked = i;
          ++zenixQuizTotal;
          const bool ok = (i == zenixQuizAnswerIdx);
          const size_t cur = zenixCardIdx % zenixCards.size();
          const auto& cc = zenixCards[cur];
          if (ok) {
            ++zenixQuizCorrect;
          } else {
            if (!gZenixQuizWrongMode) {
              if (std::find(gZenixQuizWrongIdx.begin(), gZenixQuizWrongIdx.end(), cur) == gZenixQuizWrongIdx.end()) {
                gZenixQuizWrongIdx.push_back(cur);
              }
            }
            if (X4ProRuntime::recordVocabForget(cc.word, cc.ipa, cc.meaning, cc.example)) {
              gZenixToast = std::string("Đã lưu ") + cc.word + " vào Sổ từ khó";
              gZenixToastUntilMs = millis() + 2500;
            }
          }
          X4ProRuntime::recordVocabReview(cc.word, ok ? 4 : 1);
          haptic_feedback::touchAction();
          requestUpdate();
          return true;
        }
      }
    } else if (ty >= 700 && ty <= 770) {
      const int qGap = 10;
      const int qSplitX = 24 + (w - 48 - qGap) * 60 / 100 + qGap / 2;
      if (!gZenixQuizWrongMode && !gZenixQuizWrongIdx.empty() && tx >= qSplitX) {
        gZenixQuizWrongMode = true;
        gZenixQuizWrongPos = 0;
        zenixCardIdx = gZenixQuizWrongIdx[0];
        gZenixToast = "Đang ôn lại các từ vừa sai";
        gZenixToastUntilMs = millis() + 2000;
      } else if (gZenixQuizWrongMode) {
        ++gZenixQuizWrongPos;
        if (gZenixQuizWrongPos >= gZenixQuizWrongIdx.size()) {
          gZenixQuizWrongMode = false;
          gZenixQuizWrongIdx.clear();
          gZenixQuizWrongPos = 0;
          zenixCardIdx = (zenixCardIdx + 1) % zenixCards.size();
          gZenixToast = "Hoàn tất ôn lại từ sai!";
          gZenixToastUntilMs = millis() + 2500;
        } else {
          zenixCardIdx = gZenixQuizWrongIdx[gZenixQuizWrongPos];
        }
      } else {
        zenixCardIdx = (zenixCardIdx + 1) % zenixCards.size();
      }
      prepareZenixQuizQuestion();
      haptic_feedback::touchAction();
      requestUpdate();
      return true;
    }
    return true;
  }

  if (zenixView == ZenixView::Vocab) {
    if (ty >= gZenixVocabBtnY[0] && ty <= gZenixVocabBtnY[0] + 48) {
      if (zenixCards.empty()) {
        gZenixToast = "Chưa có từ vựng trong /Vocab/";
        gZenixToastUntilMs = millis() + 3000;
        requestUpdate();
        return true;
      }
      zenixCardIdx = 0;
      zenixCardBack = false;
      zenixView = ZenixView::Flashcard;
      requestUpdate();
      return true;
    }
    if (ty >= gZenixVocabBtnY[1] && ty <= gZenixVocabBtnY[1] + 48) {
      if (zenixCards.empty()) {
        gZenixToast = "Chưa có từ vựng trong /Vocab/";
        gZenixToastUntilMs = millis() + 3000;
        requestUpdate();
        return true;
      }
      zenixCardIdx = 0;
      zenixQuizCorrect = 0;
      zenixQuizTotal = 0;
      gZenixQuizWrongIdx.clear();
      gZenixQuizWrongMode = false;
      gZenixQuizWrongPos = 0;
      prepareZenixQuizQuestion();
      zenixView = ZenixView::Quiz;
      requestUpdate();
      return true;
    }
    if (ty >= gZenixVocabBtnY[2] && ty <= gZenixVocabBtnY[2] + 48) {
      RenderLock lock;  // the render task reads zenixDecks and zenixCards
      if (zenixDecks.size() > 1) {
        zenixDeckIdx = (zenixDeckIdx + 1) % zenixDecks.size();
        X4ProRuntime::setVocabDeckIdx(static_cast<uint8_t>(zenixDeckIdx));
        X4ProRuntime::saveVocabDeckPath(zenixDecks[zenixDeckIdx]);
      } else {
        gZenixToast = zenixDecks.empty() ? "Chưa tìm thấy file .tsv trong /Vocab/" : "Chỉ có 1 bộ từ trong /Vocab/";
        gZenixToastUntilMs = millis() + 3000;
      }
      loadZenixVocab();
      haptic_feedback::touchAction();
      requestUpdate();
      return true;
    }
    if (ty >= gZenixVocabBtnY[3] && ty <= gZenixVocabBtnY[3] + 48) {
      RenderLock lock;
      const auto& kNewLimits = X4ProRuntime::VOCAB_DAILY_NEW_LIMITS;
      const int relX = std::clamp(tx - 32, 0, w - 65);
      const int pIdx = std::clamp(relX * 3 / (w - 64), 0, 2);
      const uint8_t picked = kNewLimits[pIdx];
      if (picked == X4ProRuntime::vocabDailyNewLimit()) return true;
      X4ProRuntime::setVocabDailyNewLimit(picked);
      loadZenixVocab();
      char tb[48];
      snprintf(tb, sizeof(tb), "Giới hạn từ mới: %u từ/ngày", static_cast<unsigned>(kNewLimits[pIdx]));
      gZenixToast = tb;
      gZenixToastUntilMs = millis() + 2500;
      haptic_feedback::touchAction();
      requestUpdate();
      return true;
    }
    if (ty >= gZenixVocabBtnY[4] && ty <= gZenixVocabBtnY[4] + 48) {
      const int relX = std::clamp(tx - 32, 0, w - 65);
      const int zIdx = std::clamp(relX * 3 / (w - 64), 0, 2);
      if (zIdx == 0) {
        X4ProRuntime::cycleVocabQuizDir();
        char tb[56];
        snprintf(tb, sizeof(tb), "Chiều kiểm tra: %s", X4ProRuntime::vocabQuizDirLabel(X4ProRuntime::vocabQuizDir()));
        gZenixToast = tb;
      } else if (zIdx == 1) {
        RenderLock lock;
        X4ProRuntime::toggleVocabShuffle();
        loadZenixVocab();
        gZenixToast = X4ProRuntime::vocabShuffle() ? "Đã bật trộn ngẫu nhiên thẻ" : "Đã tắt trộn thẻ";
      } else {
        X4ProRuntime::toggleVocabHideIpa();
        gZenixToast = X4ProRuntime::vocabHideIpa() ? "Đã ẩn IPA ở mặt trước & Kiểm tra" : "Đã hiện IPA đầy đủ";
      }
      gZenixToastUntilMs = millis() + 2500;
      haptic_feedback::touchAction();
      requestUpdate();
      return true;
    }
    return true;
  }

  if (zenixView == ZenixView::Flashcard) {
    if (!zenixCardBack && ty >= 98 && ty <= h - 40) {
      zenixCardBack = true;
      requestUpdate();
      return true;
    }
    if (zenixCardBack && ty >= h - 98 && ty <= h - 18 && !zenixCards.empty()) {
      const int btnIdx = std::clamp((tx - 24) / ((w - 48) / 4), 0, 3);
      static const int kQuality[4] = {1, 3, 4, 5};
      const size_t cur = zenixCardIdx % zenixCards.size();
      const auto& cc = zenixCards[cur];
      if (btnIdx == 0) {
        if (X4ProRuntime::recordVocabForget(cc.word, cc.ipa, cc.meaning, cc.example)) {
          gZenixToast = std::string("Đã lưu ") + cc.word + " vào Sổ từ khó";
          gZenixToastUntilMs = millis() + 2500;
        }
      }
      X4ProRuntime::recordVocabReview(cc.word, kQuality[btnIdx]);
      haptic_feedback::touchAction();
      if (btnIdx == 3 && !zenixDecks.empty() && zenixDeckIdx < zenixDecks.size() &&
          zenixDecks[zenixDeckIdx] == X4ProRuntime::VOCAB_HARD_TSV_PATH) {
        const std::string doneWord = cc.word;
        if (X4ProRuntime::removeHardWordTsv(doneWord)) {
          X4ProRuntime::resetVocabLapse(doneWord);
          gZenixToast = std::string("Đã gỡ ") + doneWord + " khỏi Sổ từ khó";
          gZenixToastUntilMs = millis() + 2500;
          zenixCards.erase(zenixCards.begin() + static_cast<long>(cur));
          if (zenixCards.empty()) {
            zenixCardIdx = 0;
            zenixView = ZenixView::Vocab;
          } else {
            zenixCardIdx = cur % zenixCards.size();
          }
          zenixCardBack = false;
          requestUpdate();
          return true;
        }
      }
      zenixCardIdx = (zenixCardIdx + 1) % zenixCards.size();
      zenixCardBack = false;
      requestUpdate();
      return true;
    }
    return true;
  }

  if (zenixView == ZenixView::Dashboard) {
    const ZenixHomeLayout lay = zenixHomeLayout();
    const bool suggest = X4ProRuntime::state().homeSuggest;
    if (ty >= 98 && ty < 96 + lay.heroH - 5 && hasContinueReading && !recentBooks.empty()) {
      haptic_feedback::touchAction();
      if (tx >= w - 68 && ty <= 136) {
        const bool added = X4ProRuntime::toggleFavoriteBook(recentBooks[0].path);
        invalidateZenixFavShelf();
        gZenixToast = added ? "Đã thêm vào Yêu thích" : "Đã bỏ khỏi Yêu thích";
        gZenixToastUntilMs = millis() + 2500;
        requestUpdate();
      } else {
        onRecentBookSelected(recentBooks[0].path);
      }
      return true;
    }
    // GẦN ĐÂY / YÊU THÍCH / Xem tất cả > header row
    if (ty >= lay.recY - 13 && ty <= lay.recY + 32) {
      haptic_feedback::touchAction();
      const int recW = renderer.getTextWidth(UI_10_FONT_ID, "GẦN ĐÂY", EpdFontFamily::BOLD);
      if (tx >= w - 150) {
        zenixRecentFavOnly = zenixFavTab;
        gZenixListPage = 0;
        zenixView = ZenixView::RecentFav;
        requestUpdate();
      } else if (tx >= 16 + recW + 10 && tx < w - 150) {
        zenixFavTab = true;
        requestUpdate();
      } else {
        zenixFavTab = false;
        requestUpdate();
      }
      return true;
    }
    // 4-cover recent / favorites shelf
    if (ty > lay.recY + 32 && ty <= lay.recY + 192) {
      const int idx = std::clamp((tx - 16) / ((w - 32) / 4), 0, 3);
      if (!zenixFavTab) {
        if (static_cast<size_t>(idx) < recentBooks.size()) {
          haptic_feedback::touchAction();
          onRecentBookSelected(recentBooks[idx].path);
          return true;
        }
      } else {
        const auto favs = buildZenixFavShelf();
        if (static_cast<size_t>(idx) < favs.size()) {
          haptic_feedback::touchAction();
          onRecentBookSelected(favs[idx].path);
          return true;
        }
      }
    }
    // "NÊN ĐỌC" header / refresh icon -> shuffle 2 fresh suggestions
    if (suggest && ty >= 534 && ty <= 571 && tx < w - 180) {
      haptic_feedback::touchAction();
      ++gZenixPickSalt;
      requestUpdate();
      return true;
    }
    // "NÊN ĐỌC" -> "Xem thêm >" opens Library
    if (suggest && ty >= 534 && ty <= 571 && tx >= w - 180) {
      haptic_feedback::touchAction();
      onLibraryOpen();
      return true;
    }
    // Two "NÊN ĐỌC" suggestion cards
    if (suggest && ty >= 572 && ty <= 737) {
      const int col = (tx < w / 2) ? 0 : 1;
      haptic_feedback::touchAction();
      if (!gZenixPickPath[col].empty()) {
        onRecentBookSelected(gZenixPickPath[col]);
      } else {
        onLibraryOpen();
      }
      return true;
    }
  }
  if (toastCleared) {
    requestUpdate();
    return true;
  }
  return false;
}

bool HomeActivity::handleZenixButtons() {
  if (zenixView != ZenixView::RecentFav) gZenixRecentFocus = -1;
  // Study screens and Stats: the X4 Pro only has Left/Right keys, so they act directly.
  if (!zenixMoreOpen && !gZenixDictHistOpen && !gZenixBookMenuOpen && zenixView != ZenixView::Dashboard) {
    const bool next = mappedInput.wasReleased(MappedInputManager::Button::NavNext);
    const bool prev = mappedInput.wasReleased(MappedInputManager::Button::NavPrevious);
    const bool ok = mappedInput.wasReleased(MappedInputManager::Button::Confirm);
    const int w = renderer.getScreenWidth();
    const int h = renderer.getScreenHeight();
    if ((next || prev || ok) && zenixView == ZenixView::Flashcard && !zenixCards.empty()) {
      if (!zenixCardBack) return handleZenixTouch(w / 2, h / 2);
      const int grade = prev ? 0 : 2;  // Quên : Nhớ
      return handleZenixTouch(24 + grade * ((w - 48) / 4) + 5, h - 50);
    }
    if ((next || prev || ok) && zenixView == ZenixView::Quiz && gZenixQuizCount >= 2) {
      if (zenixQuizPicked >= 0) return handleZenixTouch(w / 2, 735);
      if (ok && gZenixQuizFocus >= 0) return handleZenixTouch(w / 2, 308 + gZenixQuizFocus * 96 + 40);
      if (next) gZenixQuizFocus = (gZenixQuizFocus + 1) % gZenixQuizCount;
      if (prev) gZenixQuizFocus = gZenixQuizFocus <= 0 ? gZenixQuizCount - 1 : gZenixQuizFocus - 1;
      requestUpdate();
      return true;
    }
    if ((next || prev || ok) && zenixView == ZenixView::RecentFav) {
      const auto list = buildZenixList(zenixRecentFavOnly);
      if (list.empty()) return false;
      const int pages = zenixPageCount(list.size());
      int page = std::clamp(gZenixListPage, 0, pages - 1);
      const auto onPage = [&](const int p) {
        return static_cast<int>(
            std::min<size_t>(kZenixListPerPage, list.size() - static_cast<size_t>(p) * kZenixListPerPage));
      };
      if (ok) {
        if (gZenixRecentFocus < 0 || gZenixRecentFocus >= onPage(page)) return true;
        onRecentBookSelected(list[static_cast<size_t>(page) * kZenixListPerPage + gZenixRecentFocus].path);
        return true;
      }
      if (next) {
        if (++gZenixRecentFocus >= onPage(page)) {
          gZenixRecentFocus = 0;
          if (pages > 1) gZenixListPage = (page + 1) % pages;
        }
      } else {
        if (--gZenixRecentFocus < 0) {
          if (pages > 1) {
            page = (page + pages - 1) % pages;
            gZenixListPage = page;
          }
          gZenixRecentFocus = onPage(page) - 1;
        }
      }
      requestUpdate();
      return true;
    }
    if (ok && zenixView == ZenixView::Stats && isHaloTheme()) {
      gHaloStatsPage ^= 1;
      requestUpdate();
      return true;
    }
    if ((next || prev) && zenixView == ZenixView::Stats) {
      {
        RenderLock lock;
        X4ProRuntime::stepDailyGoal(next ? 1 : -1);
      }
      requestUpdate();
      return true;
    }
    if ((next || prev || ok) && zenixView == ZenixView::Vocab) {
      if (ok && gZenixVocabFocus >= 0) {
        if (gZenixVocabFocus == 3) {
          RenderLock lock;
          X4ProRuntime::cycleVocabDailyNewLimit();
          loadZenixVocab();
          char tb[48];
          snprintf(tb, sizeof(tb), "Giới hạn từ mới: %u từ/ngày",
                   static_cast<unsigned>(X4ProRuntime::vocabDailyNewLimit()));
          gZenixToast = tb;
          gZenixToastUntilMs = millis() + 2500;
          requestUpdate();
          return true;
        }
        if (gZenixVocabFocus < 5) return handleZenixTouch(w / 2, gZenixVocabBtnY[gZenixVocabFocus] + 24);
        return handleZenixTouch((gZenixVocabFocus - 5) * (w / 4) + w / 8, h - 30);
      }
      if (next) gZenixVocabFocus = (gZenixVocabFocus + 1) % 9;
      if (prev) gZenixVocabFocus = gZenixVocabFocus <= 0 ? 8 : gZenixVocabFocus - 1;
      if (next || prev) {
        requestUpdate();
        return true;
      }
    }
  }
  const int mode = gZenixBookMenuOpen
                       ? 2
                       : (zenixMoreOpen       ? 1
                          : gZenixRecentPopup ? 3
                                              : (zenixView == ZenixView::Dashboard && !gZenixDictHistOpen ? 0 : -1));
  static int sFocusMode = -1;
  if (mode >= 0 && mode != sFocusMode) {
    sFocusMode = mode;
    gZenixFocus = -1;
  }
  // Only trust the list once render() has drawn the screen we are on
  const bool targetsReady = mode >= 0 && mode == gZenixTargetMode && gZenixTargetCount > 0;
  if (targetsReady) {
    buttonNavigator.onNext([this] {
      gZenixFocus = gZenixFocus < 0 ? 0 : ButtonNavigator::nextIndex(gZenixFocus, gZenixTargetCount);
      requestUpdate();
    });
    buttonNavigator.onPrevious([this] {
      gZenixFocus =
          gZenixFocus < 0 ? gZenixTargetCount - 1 : ButtonNavigator::previousIndex(gZenixFocus, gZenixTargetCount);
      requestUpdate();
    });
    if (gZenixFocus >= 0 && gZenixFocus < gZenixTargetCount) {
      if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
        const ZenixTarget t = gZenixTargets[gZenixFocus];
        return handleZenixTouch(t.x + t.w / 2, t.y + t.h / 2);
      }
      if (mode == 0 && mappedInput.wasReleased(MappedInputManager::Button::Back)) {
        gZenixFocus = -1;
        requestUpdate();
        return true;
      }
    }
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    if (gZenixBookMenuOpen) {
      gZenixBookMenuOpen = false;
      requestUpdate();
      return true;
    }
    // A toast must not swallow Back: clear it and still close what is underneath.
    if (!gZenixToast.empty()) {
      gZenixToast.clear();
      requestUpdate();
      if (!gZenixDictHistOpen && !zenixMoreOpen && zenixView == ZenixView::Dashboard) return true;
    }
    if (gZenixDictHistOpen) {
      gZenixDictHistOpen = false;
      requestUpdate();
      return true;
    }
    if (zenixMoreOpen) {
      zenixMoreOpen = false;
      requestUpdate();
      return true;
    }
    if (gZenixRecentPopup) {
      gZenixRecentPopup = false;
      requestUpdate();
      return true;
    }
    if (zenixView != ZenixView::Dashboard) {
      if (zenixView == ZenixView::Flashcard || zenixView == ZenixView::Quiz) {
        RenderLock lock;   // the render task reads zenixCards
        loadZenixVocab();  // refresh due / learned counts after studying
        zenixView = ZenixView::Vocab;
      } else {
        zenixView = ZenixView::Dashboard;
      }
      requestUpdate();
      return true;
    }
    return true;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    // Never act on what is hidden behind a popup
    if (gZenixBookMenuOpen || zenixMoreOpen || gZenixDictHistOpen || gZenixRecentPopup) return true;
    if (zenixView == ZenixView::Dashboard && hasContinueReading && !recentBooks.empty()) {
      onRecentBookSelected(recentBooks[0].path);
      return true;
    }
    if (zenixView == ZenixView::Flashcard && !zenixCardBack && !zenixCards.empty()) {
      zenixCardBack = true;
      requestUpdate();
      return true;
    }
  }
  return false;
}

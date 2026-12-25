#include "HomeActivity.h"

#include <Bitmap.h>
#include <CoverToBmpConverter.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalPowerManager.h>
#include <cmath>
#include <HalStorage.h>
#include <I18n.h>
#include <LibraryBuilder.h>
#include <LibraryIndexFile.h>
#include <Memory.h>
#include <Txt.h>
#include <Utf8.h>
#include <Xtc.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "HapticFeedback.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "RecentBooksStore.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/BookProgress.h"
#include "custom/x4pro_runtime.h"
#include <cstdio>
#include <ctime>


// Hide system/metadata .txt files from Home recents and cover grid.
static bool isSystemHiddenTxtHome(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
  for (char& c : name) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return name == "notice.txt" || name == "crash_report.txt" || name == "my clippings.txt" ||
         name == "license.txt" || name == "readme.txt";
}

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
  if (gridCoverFailed(book.path)) {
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
  gridCoverFailures.push_back(book.path);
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
    if (!book.coverBmpPath.empty()) {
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

void HomeActivity::onEnter() {
  Activity::onEnter();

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
  loadRecentBooks(coverGridUi ? CoverGridHomeUi::MAX_BOOKS : metrics.homeRecentBooksCount);
  hasContinueReading = !recentBooks.empty();
  if (coverGridUi) {
    fillCoverGridFromLibrary();
    resolveGridCoverPaths();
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
  loadZenixVocab();
  if (hasContinueReading && continueReadingProgress < 0 && !recentBooks.empty()) {
    continueReadingProgress = loadBookProgress(recentBooks.front().path);
  }
  if (!coverGridUi && zenixDashboardEnabled) {
    resolveGridCoverPaths();
  }
  zenixView = ZenixView::Dashboard;
  zenixMoreOpen = false;

  // Trigger first update
  requestUpdate();
}

void HomeActivity::onExit() {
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

void HomeActivity::loop() {
  if (zenixDashboardEnabled && renderer.getScreenWidth() <= renderer.getScreenHeight()) {
    int tx = 0, ty = 0;
    if (mappedInput.wasScreenTapped(tx, ty)) {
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

void HomeActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  // Content columns clear the bezel insets on rounded panels. The header
  // self-insets in drawHeader, so only the cover/menu need it here.
  const Rect content = UITheme::getInstance().getContentArea(renderer);

  renderer.clearScreen();
  if (zenixDashboardEnabled && pageWidth <= pageHeight) {
    if (zenixView == ZenixView::Stats) {
      renderZenixStats();
    } else if (zenixView == ZenixView::Vocab) {
      renderZenixVocab();
    } else if (zenixView == ZenixView::Flashcard) {
      renderZenixFlashcard();
    } else {
      renderZenixDashboard();
      if (zenixMoreOpen) renderZenixMorePopup();
    }
    renderer.displayBuffer(cleanInitialRefresh && !firstRenderDone ? HalDisplay::HALF_REFRESH
                                                                   : HalDisplay::FAST_REFRESH);
    firstRenderDone = true;
    if (zenixView == ZenixView::Dashboard && !recentsLoaded && !recentsLoading) {
      recentsLoading = true;
      loadRecentCovers(196);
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
// Zenix-style UI Dashboard (480x800 portrait) — Home, Stats, Vocab, More
// ---------------------------------------------------------------------------
void HomeActivity::loadZenixVocab() {
  zenixCards.clear();
  HalFile f;
  if (!Storage.openFileForRead("HOME", X4ProRuntime::VOCAB_TSV_PATH, f)) return;

  std::string line;
  line.reserve(192);
  while (zenixCards.size() < 200) {
    line.clear();
    bool gotAny = false;
    while (true) {
      const int ch = f.read();
      if (ch < 0) break;
      gotAny = true;
      if (ch == '\n') break;
      if (ch != '\r' && line.size() < 256) line.push_back(static_cast<char>(ch));
    }
    if (!gotAny && line.empty()) break;
    if (line.empty()) continue;
    const size_t t1 = line.find('\t');
    if (t1 == std::string::npos || t1 == 0) continue;
    const size_t t2 = line.find('\t', t1 + 1);
    VocabCard card;
    card.word = line.substr(0, t1);
    if (card.word == "word" || card.word == "Word") continue;  // skip header if present
    const size_t t3 = (t2 == std::string::npos) ? std::string::npos : line.find('\t', t2 + 1);
    if (t3 != std::string::npos) {
      // 5-column rows from VocabularyStore: word, headword, definition, book, timestamp
      card.meaning = line.substr(t2 + 1, t3 - t2 - 1);
    } else {
      card.meaning = (t2 == std::string::npos) ? line.substr(t1 + 1) : line.substr(t1 + 1, t2 - t1 - 1);
    }
    zenixCards.push_back(std::move(card));
  }
  f.close();
}

void HomeActivity::drawZenixBitmapCover(const std::string& coverPath, const int x, const int y, const int w,
                                        const int h) const {
  renderer.drawRoundedRect(x, y, w, h, 1, 6, true);
  if (coverPath.empty()) {
    renderer.drawCenteredText(UI_10_FONT_ID, y + h / 2 - 8, "Book", true);
    return;
  }
  const std::string thumb = UITheme::getCoverThumbPath(coverPath, h);
  const std::string& chosen = Storage.exists(thumb.c_str()) ? thumb : coverPath;
  HalFile f;
  if (!Storage.openFileForRead("HOME", chosen.c_str(), f)) return;
  Bitmap bmp(f);
  if (bmp.parseHeaders() == BmpReaderError::Ok) {
    renderer.drawBitmap(bmp, x + 1, y + 1, w - 2, h - 2);
  }
  f.close();
}

void HomeActivity::renderZenixBottomBar() const {
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();
  const int barH = 74;
  const int barY = h - barH;
  const int tabW = w / 4;  // Fixed 120 px/tab on 480x800 -> zero label truncation!

  renderer.fillRect(0, barY, w, barH, false);
  renderer.drawLine(0, barY, w, barY, true);

  const char* labels[4] = {"Thư viện", "Thống kê", "Từ vựng", "Thêm"};
  for (int i = 0; i < 4; ++i) {
    const int tx = i * tabW;
    const int cx = tx + tabW / 2;
    const bool active = (i == 3 && zenixMoreOpen);

    if (active) {
      renderer.drawRoundedRect(tx + 6, barY + 6, tabW - 12, barH - 12, 2, 10, true);
    }

    // Minimalist 1-bit pixel-aligned icon
    const int iy = barY + 15;
    if (i == 0) {
      // Library icon (3 vertical books)
      renderer.drawRect(cx - 12, iy, 6, 18, true);
      renderer.drawRect(cx - 4, iy + 2, 6, 16, true);
      renderer.drawLine(cx + 5, iy + 1, cx + 12, iy + 18, true);
      renderer.drawLine(cx + 6, iy + 1, cx + 13, iy + 18, true);
    } else if (i == 1) {
      // Stats bar icon
      renderer.fillRect(cx - 11, iy + 10, 5, 8, true);
      renderer.fillRect(cx - 3, iy + 4, 5, 14, true);
      renderer.fillRect(cx + 5, iy + 7, 5, 11, true);
    } else if (i == 2) {
      // Flashcard icon
      renderer.drawRect(cx - 11, iy + 4, 15, 12, true);
      renderer.drawRect(cx - 5, iy, 15, 12, true);
    } else {
      // More (...) icon
      renderer.fillRect(cx - 12, iy + 7, 4, 4, true);
      renderer.fillRect(cx - 2, iy + 7, 4, 4, true);
      renderer.fillRect(cx + 8, iy + 7, 4, 4, true);
    }

    const int lw = renderer.getTextWidth(UI_10_FONT_ID, labels[i]);
    renderer.drawText(UI_10_FONT_ID, cx - lw / 2, barY + 42, labels[i], true);
  }
}

void HomeActivity::renderZenixDashboard() {
  const int w = renderer.getScreenWidth();
  const auto& st = X4ProRuntime::state();

  // 1) Top strip: CrossPoint + battery %
  renderer.drawText(UI_10_FONT_ID, 16, 8, "CrossPoint", true);
  char batBuf[24];
  snprintf(batBuf, sizeof(batBuf), "%u%%", static_cast<unsigned>(powerManager.getBatteryPercentage()));
  const int bw = renderer.getTextWidth(UI_10_FONT_ID, batBuf);
  renderer.drawText(UI_10_FONT_ID, w - 42 - bw, 8, batBuf, true);
  renderer.drawRect(w - 36, 11, 20, 11, true);
  renderer.fillRect(w - 16, 14, 2, 5, true);
  const int fillW = std::clamp<int>(static_cast<int>(powerManager.getBatteryPercentage()) * 16 / 100, 1, 16);
  renderer.fillRect(w - 34, 13, fillW, 7, true);

  // 2) Hero clock + date (uses RTC when >= 2026)
  char clockBuf[16] = "--:--";
  char dateBuf[32] = "";
  const char* dayName = "";
  const time_t nowSec = time(nullptr);
  if (X4ProRuntime::isRtcValid(nowSec)) {
    struct tm localTm {};
    localtime_r(&nowSec, &localTm);
    snprintf(clockBuf, sizeof(clockBuf), "%02d:%02d", localTm.tm_hour, localTm.tm_min);
    snprintf(dateBuf, sizeof(dateBuf), "%02d/%02d/%04d", localTm.tm_mday, localTm.tm_mon + 1, localTm.tm_year + 1900);
    static const char* kDays[7] = {"Chủ Nhật", "Thứ Hai", "Thứ Ba", "Thứ Tư", "Thứ Năm", "Thứ Sáu", "Thứ Bảy"};
    dayName = kDays[localTm.tm_wday % 7];
  }
  renderer.drawText(NOTOSANS_18_FONT_ID, 16, 36, clockBuf, true, EpdFontFamily::BOLD);
  if (dayName[0] != '\0') {
    const int dnw = renderer.getTextWidth(UI_10_FONT_ID, dayName);
    renderer.drawText(UI_10_FONT_ID, w - 16 - dnw, 34, dayName, true);
    const int dw = renderer.getTextWidth(NOTOSANS_14_FONT_ID, dateBuf);
    renderer.drawText(NOTOSANS_14_FONT_ID, w - 16 - dw, 54, dateBuf, true, EpdFontFamily::BOLD);
  }

  // 3) Hero "ĐANG ĐỌC" card
  const int cardX = 16, cardY = 92, cardW = w - 32, cardH = 224;
  renderer.drawRoundedRect(cardX, cardY, cardW, cardH, 1, 14, true);

  const int covX = cardX + 14, covY = cardY + 14, covW = 128, covH = 196;
  if (!recentBooks.empty()) {
    const auto& cur = recentBooks[0];
    drawZenixBitmapCover(cur.coverBmpPath, covX, covY, covW, covH);

    const int tx = covX + covW + 16;
    const int tw = cardX + cardW - tx - 14;
    renderer.drawText(UI_10_FONT_ID, tx, cardY + 20, "ĐANG ĐỌC", true);
    const std::string tShort = renderer.truncatedText(NOTOSANS_16_FONT_ID, cur.title.c_str(), tw, EpdFontFamily::BOLD);
    renderer.drawText(NOTOSANS_16_FONT_ID, tx, cardY + 46, tShort.c_str(), true, EpdFontFamily::BOLD);
    if (!cur.author.empty()) {
      const std::string aShort = renderer.truncatedText(UI_12_FONT_ID, cur.author.c_str(), tw);
      renderer.drawText(UI_12_FONT_ID, tx, cardY + 84, aShort.c_str(), true);
    }

    // Thin progress bar
    const int pct = std::clamp(continueReadingProgress, 0, 100);
    renderer.drawRoundedRect(tx, cardY + 126, tw, 10, 1, 5, true);
    if (pct > 0) {
      renderer.fillRoundedRect(tx + 1, cardY + 127, std::max(6, (tw - 2) * pct / 100), 8, 4, Color::Black);
    }
    char pBuf[20];
    snprintf(pBuf, sizeof(pBuf), "%d%%", pct);
    renderer.drawText(UI_10_FONT_ID, tx, cardY + 140, pBuf, true);

    // Pill button "Đọc tiếp >"
    const int btnX = tx, btnY = cardY + 168, btnW = tw, btnH = 42;
    renderer.fillRoundedRect(btnX, btnY, btnW, btnH, 21, Color::Black);
    const char* btnLbl = "Đọc tiếp >";
    const int blw = renderer.getTextWidth(NOTOSANS_14_FONT_ID, btnLbl, EpdFontFamily::BOLD);
    renderer.drawText(NOTOSANS_14_FONT_ID, btnX + (btnW - blw) / 2, btnY + 10, btnLbl, false, EpdFontFamily::BOLD);
  } else {
    renderer.drawCenteredText(NOTOSANS_14_FONT_ID, cardY + 96, "Chưa có sách đang đọc", true);
  }

  // 4) "GẦN ĐÂY" 4-cover shelf
  const int recY = 334;
  renderer.drawText(UI_12_FONT_ID, 16, recY, "GẦN ĐÂY", true, EpdFontFamily::BOLD);
  const char* seeAll = "Xem tất cả >";
  const int saw = renderer.getTextWidth(UI_10_FONT_ID, seeAll);
  renderer.drawText(UI_10_FONT_ID, w - 16 - saw, recY + 2, seeAll, true);

  const int slotW = 98, slotH = 142, gap = (w - 32 - 4 * slotW) / 3;
  for (int i = 0; i < 4; ++i) {
    const int sx = 16 + i * (slotW + gap);
    const int sy = recY + 28;
    if (static_cast<size_t>(i) < recentBooks.size()) {
      drawZenixBitmapCover(recentBooks[i].coverBmpPath, sx, sy, slotW, slotH);
    } else {
      renderer.drawRoundedRect(sx, sy, slotW, slotH, 1, 6, true);
    }
  }

  // 5) Two compact summary cards (Thống kê đọc | Từ vựng)
  const int sumY = 524, sumH = 176, sumW = (w - 44) / 2;
  // Left card: Reading Stats
  renderer.drawRoundedRect(16, sumY, sumW, sumH, 1, 12, true);
  renderer.drawText(UI_12_FONT_ID, 28, sumY + 12, "Thống kê đọc", true, EpdFontFamily::BOLD);
  char minBuf[40];
  snprintf(minBuf, sizeof(minBuf), "%lu / %lu phút", static_cast<unsigned long>(st.todayMinutes),
           static_cast<unsigned long>(st.dailyGoalMinutes));
  renderer.drawText(NOTOSANS_14_FONT_ID, 28, sumY + 40, minBuf, true, EpdFontFamily::BOLD);
  char stkBuf[40];
  snprintf(stkBuf, sizeof(stkBuf), "Chuỗi %lu ngày", static_cast<unsigned long>(st.streakDays));
  renderer.drawText(UI_10_FONT_ID, 28, sumY + 68, stkBuf, true);

  // Mini 7-day bar chart
  uint32_t maxM = st.dailyGoalMinutes > 0 ? st.dailyGoalMinutes : 10;
  for (int i = 0; i < 7; ++i) maxM = std::max(maxM, st.weekMinutes[i]);
  const int miniBaseY = sumY + sumH - 18;
  for (int i = 0; i < 7; ++i) {
    const int bh = static_cast<int>(st.weekMinutes[i] * 56 / maxM);
    const int bx = 28 + i * 26;
    if (bh > 0) renderer.fillRect(bx, miniBaseY - bh, 16, bh, true);
    else renderer.drawLine(bx, miniBaseY - 1, bx + 16, miniBaseY - 1, true);
  }

  // Right card: Vocabulary SRS
  const int rx = 16 + sumW + 12;
  renderer.drawRoundedRect(rx, sumY, sumW, sumH, 1, 12, true);
  renderer.drawText(UI_12_FONT_ID, rx + 12, sumY + 12, "Từ vựng", true, EpdFontFamily::BOLD);
  char vBuf[40];
  snprintf(vBuf, sizeof(vBuf), "%u từ đã lưu", static_cast<unsigned>(zenixCards.size()));
  renderer.drawText(NOTOSANS_14_FONT_ID, rx + 12, sumY + 40, vBuf, true, EpdFontFamily::BOLD);
  renderer.drawText(UI_10_FONT_ID, rx + 12, sumY + 68, "/Vocab/reading.tsv", true);
  const int vBtnY = sumY + sumH - 52;
  renderer.fillRoundedRect(rx + 12, vBtnY, sumW - 24, 38, 19, Color::Black);
  const char* studyLbl = "Ôn tập >";
  const int slw = renderer.getTextWidth(UI_12_FONT_ID, studyLbl, EpdFontFamily::BOLD);
  renderer.drawText(UI_12_FONT_ID, rx + (sumW - slw) / 2, vBtnY + 9, studyLbl, false, EpdFontFamily::BOLD);

  renderZenixBottomBar();
}

void HomeActivity::renderZenixStats() {
  const int w = renderer.getScreenWidth();
  const auto& st = X4ProRuntime::state();

  // Header
  renderer.drawText(NOTOSANS_16_FONT_ID, 16, 16, "<  Thống kê đọc", true, EpdFontFamily::BOLD);
  renderer.drawLine(0, 52, w, 52, true);

  // Top summary + true partial % progress ring (clockwise from 12 o'clock)
  const int cx = 86, cy = 128, rad = 52;
  renderer.drawArc(rad, cx, cy, 1, 1, 2, true);
  renderer.drawArc(rad, cx, cy, -1, 1, 2, true);
  renderer.drawArc(rad, cx, cy, 1, -1, 2, true);
  renderer.drawArc(rad, cx, cy, -1, -1, 2, true);
  const uint32_t pct = st.dailyGoalMinutes > 0 ? std::min<uint32_t>(100, st.todayMinutes * 100 / st.dailyGoalMinutes) : 0;
  const int steps = static_cast<int>(pct * 72 / 100);
  for (int i = 0; i < steps; ++i) {
    const float a0 = (-1.5707963f) + (static_cast<float>(i) / 72.0f) * 6.2831853f;
    const float a1 = (-1.5707963f) + (static_cast<float>(i + 1) / 72.0f) * 6.2831853f;
    for (int dr = -3; dr <= 3; ++dr) {
      const float rr = static_cast<float>(rad + dr);
      renderer.drawLine(cx + static_cast<int>(cosf(a0) * rr), cy + static_cast<int>(sinf(a0) * rr),
                        cx + static_cast<int>(cosf(a1) * rr), cy + static_cast<int>(sinf(a1) * rr), true);
    }
  }
  char pctBuf[16];
  snprintf(pctBuf, sizeof(pctBuf), "%lu%%", static_cast<unsigned long>(pct));
  const int pw = renderer.getTextWidth(NOTOSANS_16_FONT_ID, pctBuf, EpdFontFamily::BOLD);
  renderer.drawText(NOTOSANS_16_FONT_ID, cx - pw / 2, cy - 12, pctBuf, true, EpdFontFamily::BOLD);

  renderer.drawText(UI_10_FONT_ID, 168, 92, "HÔM NAY", true);
  char todayBuf[48];
  snprintf(todayBuf, sizeof(todayBuf), "%lu / %lu phút", static_cast<unsigned long>(st.todayMinutes),
           static_cast<unsigned long>(st.dailyGoalMinutes));
  renderer.drawText(NOTOSANS_18_FONT_ID, 168, 114, todayBuf, true, EpdFontFamily::BOLD);
  char pgBuf[32];
  snprintf(pgBuf, sizeof(pgBuf), "%lu trang", static_cast<unsigned long>(st.todayPages));
  renderer.drawText(UI_12_FONT_ID, 168, 148, pgBuf, true);

  // 6 cards (2 cols x 3 rows)
  uint32_t total7 = 0;
  for (int i = 0; i < 7; ++i) total7 += st.weekMinutes[i];
  const uint32_t avg7 = total7 / 7;
  const char* titles[6] = {"Chuỗi hiện tại", "Kỷ lục", "Tổng 7 ngày", "Trung bình/ngày", "Mục tiêu ngày", "Trang hôm nay"};
  char vals[6][32];
  snprintf(vals[0], sizeof(vals[0]), "%lu ngày", static_cast<unsigned long>(st.streakDays));
  snprintf(vals[1], sizeof(vals[1]), "%lu ngày", static_cast<unsigned long>(st.bestStreak));
  snprintf(vals[2], sizeof(vals[2]), "%luh%02lu", static_cast<unsigned long>(total7 / 60),
           static_cast<unsigned long>(total7 % 60));
  snprintf(vals[3], sizeof(vals[3]), "%lu phút", static_cast<unsigned long>(avg7));
  snprintf(vals[4], sizeof(vals[4]), "%lu phút", static_cast<unsigned long>(st.dailyGoalMinutes));
  snprintf(vals[5], sizeof(vals[5]), "%lu trang", static_cast<unsigned long>(st.todayPages));

  const int cw = (w - 44) / 2, ch = 72;
  for (int i = 0; i < 6; ++i) {
    const int col = i % 2, row = i / 2;
    const int x = 16 + col * (cw + 12);
    const int y = 204 + row * (ch + 10);
    renderer.drawRoundedRect(x, y, cw, ch, 1, 10, true);
    renderer.drawText(NOTOSANS_14_FONT_ID, x + 14, y + 14, vals[i], true, EpdFontFamily::BOLD);
    renderer.drawText(UI_10_FONT_ID, x + 14, y + 44, titles[i], true);
  }

  // 7-day bar chart with dashed goal line
  renderer.drawText(UI_12_FONT_ID, 16, 466, "7 NGÀY QUA", true, EpdFontFamily::BOLD);
  char gBuf[40];
  snprintf(gBuf, sizeof(gBuf), "Mục tiêu: %lu phút/ngày", static_cast<unsigned long>(st.dailyGoalMinutes));
  const int gw = renderer.getTextWidth(UI_10_FONT_ID, gBuf);
  renderer.drawText(UI_10_FONT_ID, w - 16 - gw, 468, gBuf, true);

  uint32_t maxBar = st.dailyGoalMinutes > 0 ? st.dailyGoalMinutes : 10;
  for (int i = 0; i < 7; ++i) maxBar = std::max(maxBar, st.weekMinutes[i]);
  const int baseY = 678, maxH = 156;
  const int goalY = baseY - static_cast<int>(st.dailyGoalMinutes * maxH / maxBar);
  for (int x = 24; x < w - 24; x += 8) renderer.drawLine(x, goalY, x + 4, goalY, true);

  const char* dayLabels[7] = {"N-6", "N-5", "N-4", "N-3", "N-2", "H.qua", "Nay"};
  for (int i = 0; i < 7; ++i) {
    const int bx = 28 + i * 62;
    const int bh = static_cast<int>(st.weekMinutes[i] * maxH / maxBar);
    if (bh > 0) renderer.fillRect(bx, baseY - bh, 40, bh, true);
    else renderer.drawLine(bx, baseY - 1, bx + 40, baseY - 1, true);

    char numBuf[16];
    snprintf(numBuf, sizeof(numBuf), "%lu", static_cast<unsigned long>(st.weekMinutes[i]));
    const int nw = renderer.getTextWidth(UI_10_FONT_ID, numBuf);
    renderer.drawText(UI_10_FONT_ID, bx + (40 - nw) / 2, baseY - bh - 18, numBuf, true);
    const int dlw = renderer.getTextWidth(UI_10_FONT_ID, dayLabels[i]);
    renderer.drawText(UI_10_FONT_ID, bx + (40 - dlw) / 2, baseY + 8, dayLabels[i], true);
  }

  renderZenixBottomBar();
}

void HomeActivity::renderZenixVocab() {
  const int w = renderer.getScreenWidth();
  renderer.drawText(NOTOSANS_16_FONT_ID, 16, 16, "<  Từ vựng", true, EpdFontFamily::BOLD);
  renderer.drawLine(0, 52, w, 52, true);

  // Deck summary card matching Zenix layout
  renderer.drawRoundedRect(16, 76, w - 32, 174, 1, 14, true);
  renderer.drawText(NOTOSANS_16_FONT_ID, 34, 96, "Từ vựng đọc sách", true, EpdFontFamily::BOLD);
  char c1[64], c2[64];
  snprintf(c1, sizeof(c1), "Hôm nay: %u từ sẵn sàng ôn tập", static_cast<unsigned>(zenixCards.size()));
  snprintf(c2, sizeof(c2), "Nguồn: /Vocab/reading.tsv");
  renderer.drawText(UI_12_FONT_ID, 34, 132, c1, true);
  renderer.drawText(UI_10_FONT_ID, 34, 162, c2, true);
  renderer.drawRoundedRect(34, 198, w - 68, 12, 1, 6, true);
  if (!zenixCards.empty()) {
    renderer.fillRoundedRect(35, 199, std::min<int>(w - 70, 80), 10, 5, Color::Black);
  }

  // 3 big one-hand buttons
  char b1[48];
  snprintf(b1, sizeof(b1), "Học ngay (%u)", static_cast<unsigned>(zenixCards.size()));
  renderer.fillRoundedRect(32, 430, w - 64, 62, 12, Color::Black);
  const int b1w = renderer.getTextWidth(NOTOSANS_16_FONT_ID, b1, EpdFontFamily::BOLD);
  renderer.drawText(NOTOSANS_16_FONT_ID, (w - b1w) / 2, 449, b1, false, EpdFontFamily::BOLD);

  renderer.drawRoundedRect(32, 512, w - 64, 62, 2, 12, true);
  const char* b2 = "Quay lại Home";
  const int b2w = renderer.getTextWidth(NOTOSANS_16_FONT_ID, b2, EpdFontFamily::BOLD);
  renderer.drawText(NOTOSANS_16_FONT_ID, (w - b2w) / 2, 531, b2, true, EpdFontFamily::BOLD);

  renderer.drawRoundedRect(32, 594, w - 64, 62, 2, 12, true);
  const char* b3 = "Thống kê đọc";
  const int b3w = renderer.getTextWidth(NOTOSANS_16_FONT_ID, b3, EpdFontFamily::BOLD);
  renderer.drawText(NOTOSANS_16_FONT_ID, (w - b3w) / 2, 613, b3, true, EpdFontFamily::BOLD);

  renderZenixBottomBar();
}

void HomeActivity::renderZenixFlashcard() {
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();

  // Header matching Zenix: <- Từ vựng (left), battery % (right)
  renderer.drawText(NOTOSANS_16_FONT_ID, 16, 16, "<-  Từ vựng", true, EpdFontFamily::BOLD);
  char batBuf[16];
  snprintf(batBuf, sizeof(batBuf), "%u%%", static_cast<unsigned>(powerManager.getBatteryPercentage()));
  const int bpw = renderer.getTextWidth(UI_10_FONT_ID, batBuf);
  renderer.drawText(UI_10_FONT_ID, w - 16 - bpw, 20, batBuf, true);
  renderer.drawLine(0, 52, w, 52, true);

  if (zenixCards.empty()) {
    renderer.drawCenteredText(NOTOSANS_14_FONT_ID, 300, "Chưa có từ trong /Vocab/reading.tsv", true);
    return;
  }

  // Sub-header: Ôn tập (left), idx / total (right)
  const size_t cur = zenixCardIdx % zenixCards.size();
  renderer.drawText(UI_12_FONT_ID, 24, 66, "Ôn tập", true);
  char idxBuf[32];
  snprintf(idxBuf, sizeof(idxBuf), "%u / %u", static_cast<unsigned>(cur + 1),
           static_cast<unsigned>(zenixCards.size()));
  const int iw = renderer.getTextWidth(UI_12_FONT_ID, idxBuf);
  renderer.drawText(UI_12_FONT_ID, w - 24 - iw, 66, idxBuf, true);

  const auto& card = zenixCards[cur];
  const int cardH = zenixCardBack ? (h - 210) : (h - 150);
  renderer.drawRoundedRect(24, 98, w - 48, cardH, 1, 14, true);

  if (!zenixCardBack) {
    // Front face (clean centered word + tap hint, no rating buttons yet)
    renderer.drawCenteredText(NOTOSANS_18_FONT_ID, 98 + cardH / 2 - 22, card.word.c_str(), true, EpdFontFamily::BOLD);
    renderer.drawCenteredText(UI_12_FONT_ID, 98 + cardH - 42, "Chạm vào thẻ để xem nghĩa", true);
    return;
  }

  // Back face: left-aligned bold word, thin divider, wrapped meaning
  renderer.drawText(NOTOSANS_18_FONT_ID, 44, 122, card.word.c_str(), true, EpdFontFamily::BOLD);
  renderer.drawLine(44, 174, w - 44, 174, true);
  const std::string mShort = renderer.truncatedText(NOTOSANS_14_FONT_ID, card.meaning.c_str(), w - 88, EpdFontFamily::BOLD);
  renderer.drawText(NOTOSANS_14_FONT_ID, 44, 198, mShort.c_str(), true, EpdFontFamily::BOLD);

  // 4 SM-2 rating buttons anchored cleanly at bottom (Quên / Khó / Nhớ / Dễ)
  const char* rLbl[4] = {"Quên", "Khó", "Nhớ", "Dễ"};
  const char* rSub[4] = {"Lát nữa", "2 ngày", "2 ngày", "3 ngày"};
  const int btnY = h - 92;
  const int bw = (w - 48 - 24) / 4;
  for (int i = 0; i < 4; ++i) {
    const int bx = 24 + i * (bw + 8);
    if (i == 2) renderer.fillRoundedRect(bx, btnY, bw, 68, 12, Color::Black);
    else renderer.drawRoundedRect(bx, btnY, bw, 68, 1, 12, true);
    const bool ink = (i != 2);
    const int lw = renderer.getTextWidth(UI_12_FONT_ID, rLbl[i], EpdFontFamily::BOLD);
    const int sw = renderer.getTextWidth(UI_10_FONT_ID, rSub[i]);
    renderer.drawText(UI_12_FONT_ID, bx + (bw - lw) / 2, btnY + 12, rLbl[i], ink, EpdFontFamily::BOLD);
    renderer.drawText(UI_10_FONT_ID, bx + (bw - sw) / 2, btnY + 38, rSub[i], ink);
  }
}

void HomeActivity::renderZenixMorePopup() {
  const int w = renderer.getScreenWidth();
  const int px = w - 282, py = 232, pw = 266, ph = 480;
  renderer.fillRect(px, py, pw, ph, false);
  renderer.drawRoundedRect(px, py, pw, ph, 2, 14, true);
  renderer.drawText(NOTOSANS_16_FONT_ID, px + 18, py + 14, "Thêm", true, EpdFontFamily::BOLD);

  const char* items[8] = {"Sách đọc gần đây", "Duyệt tệp", "Truyền tệp", "Thống kê đọc",
                          "Từ vựng SRS",      "Plugin / OPDS", "Giao diện cổ điển", "Cài đặt"};
  for (int i = 0; i < 8; ++i) {
    const int iy = py + 54 + i * 52;
    renderer.drawLine(px + 12, iy, px + pw - 12, iy, true);
    renderer.drawText(NOTOSANS_14_FONT_ID, px + 20, iy + 14, items[i], true);
    renderer.drawText(UI_12_FONT_ID, px + pw - 26, iy + 14, ">", true);
  }
}

bool HomeActivity::handleZenixTouch(const int tx, const int ty) {
  const int w = renderer.getScreenWidth();
  const int h = renderer.getScreenHeight();

  // Floating "Thêm" popup hitboxes
  if (zenixMoreOpen) {
    const int px = w - 282, py = 232, pw = 266, ph = 480;
    if (tx >= px && tx <= px + pw && ty >= py + 54 && ty <= py + ph) {
      const int row = (ty - (py + 54)) / 52;
      zenixMoreOpen = false;
      haptic_feedback::touchAction();
      switch (row) {
        case 0: onLibraryOpen(); return true;
        case 1: onFileBrowserOpen(); return true;
        case 2: onFileTransferOpen(); return true;
        case 3: zenixView = ZenixView::Stats; requestUpdate(); return true;
        case 4: loadZenixVocab(); zenixView = ZenixView::Vocab; requestUpdate(); return true;
        case 5: if (hasPlugins) onPluginsOpen(); else onOpdsBrowserOpen(); return true;
        case 6: zenixDashboardEnabled = false; requestUpdate(); return true;
        case 7: onSettingsOpen(); return true;
        default: break;
      }
    }
    zenixMoreOpen = false;
    requestUpdate();
    return true;
  }

  // Fixed 4-tab bottom bar (120 px/tab)
  if (ty >= h - 74) {
    const int tab = std::clamp(tx / (w / 4), 0, 3);
    haptic_feedback::touchAction();
    if (tab == 0) {
      onLibraryOpen();
    } else if (tab == 1) {
      zenixView = ZenixView::Stats;
      requestUpdate();
    } else if (tab == 2) {
      loadZenixVocab();
      zenixView = ZenixView::Vocab;
      requestUpdate();
    } else {
      zenixMoreOpen = !zenixMoreOpen;
      requestUpdate();
    }
    return true;
  }

  // Back header inside sub-views
  if (zenixView != ZenixView::Dashboard && ty < 56 && tx < 180) {
    haptic_feedback::touchAction();
    zenixView = (zenixView == ZenixView::Flashcard) ? ZenixView::Vocab : ZenixView::Dashboard;
    requestUpdate();
    return true;
  }

  if (zenixView == ZenixView::Vocab) {
    if (ty >= 430 && ty <= 492 && !zenixCards.empty()) {
      zenixCardIdx = 0;
      zenixCardBack = false;
      zenixView = ZenixView::Flashcard;
      requestUpdate();
      return true;
    }
    if (ty >= 512 && ty <= 574) {
      zenixView = ZenixView::Dashboard;
      requestUpdate();
      return true;
    }
    if (ty >= 594 && ty <= 656) {
      zenixView = ZenixView::Stats;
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
      zenixCardIdx = (zenixCardIdx + 1) % zenixCards.size();
      zenixCardBack = false;
      requestUpdate();
      return true;
    }
    return true;
  }

  if (zenixView == ZenixView::Dashboard) {
    // Hero "ĐANG ĐỌC" card tap opens current book
    if (ty >= 92 && ty <= 316 && !recentBooks.empty()) {
      haptic_feedback::touchAction();
      onRecentBookSelected(recentBooks[0].path);
      return true;
    }
    // "Xem tất cả >" opens Library
    if (ty >= 324 && ty <= 360 && tx >= w - 150) {
      onLibraryOpen();
      return true;
    }
    // 4-cover recent shelf
    if (ty >= 360 && ty <= 510) {
      const int idx = std::clamp((tx - 16) / ((w - 32) / 4), 0, 3);
      if (static_cast<size_t>(idx) < recentBooks.size()) {
        haptic_feedback::touchAction();
        onRecentBookSelected(recentBooks[idx].path);
        return true;
      }
    }
    // Two summary cards
    if (ty >= 524 && ty <= 700) {
      haptic_feedback::touchAction();
      if (tx < w / 2) {
        zenixView = ZenixView::Stats;
      } else {
        loadZenixVocab();
        zenixView = ZenixView::Vocab;
      }
      requestUpdate();
      return true;
    }
  }
  return false;
}

bool HomeActivity::handleZenixButtons() {
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    if (zenixMoreOpen) {
      zenixMoreOpen = false;
      requestUpdate();
      return true;
    }
    if (zenixView != ZenixView::Dashboard) {
      zenixView = (zenixView == ZenixView::Flashcard) ? ZenixView::Vocab : ZenixView::Dashboard;
      requestUpdate();
      return true;
    }
    if (!recentBooks.empty()) {
      onRecentBookSelected(recentBooks[0].path);
      return true;
    }
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm) && zenixView == ZenixView::Dashboard &&
      !recentBooks.empty()) {
    onRecentBookSelected(recentBooks[0].path);
    return true;
  }
  return false;
}

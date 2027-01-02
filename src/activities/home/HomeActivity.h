#pragma once
#include <functional>
#include <vector>

#include "./FileBrowserActivity.h"
#include "RecentBooksStore.h"
#include "activities/Activity.h"
#include "components/CoverGridHomeUi.h"
#include "util/ButtonNavigator.h"

struct Rect;

class HomeActivity final : public Activity {
  std::unique_ptr<CoverGridHomeUi> coverGridUi;
  ButtonNavigator buttonNavigator;
  int selectorIndex = 0;
  bool recentsLoading = false;
  bool recentsLoaded = false;
  bool firstRenderDone = false;
  bool hasOpdsServers = false;
  bool hasPlugins = false;
  // The home "library" slot (index 2) shows Plugins while the plugin system is
  // enabled, otherwise OPDS when a server is configured. NONE hides the slot.
  // NetworkModeSelectionActivity lists OPDS in exactly the other cases.
  HomeMenuItem slotItem() const {
    if (hasPlugins) return HomeMenuItem::PLUGINS;
    return hasOpdsServers ? HomeMenuItem::OPDS_BROWSER : HomeMenuItem::NONE;
  }
  bool hasContinueReading = false;
  int continueReadingProgress = -1;
  bool coverRendered = false;      // Track if cover has been rendered once
  bool coverBufferStored = false;  // Track if cover buffer is stored
  uint8_t* coverBuffer = nullptr;  // HomeActivity's own buffer for cover image
  size_t coverBufferSize = 0;      // Bytes allocated to coverBuffer
  // Output polarity the snapshot was taken in (night mode stores images pre-inverted).
  bool coverBufferInverted = false;
  // Logical rect last passed to drawRecentBookCover. The cover snapshot only
  // needs to cover this region, not the entire framebuffer, so we cache the
  // tile instead of all 48 KB. Set in render() before the call.
  int coverRectX = 0;
  int coverRectY = 0;
  int coverRectW = 0;
  int coverRectH = 0;
  std::vector<RecentBook> recentBooks;
  const HomeMenuItem initialMenuItem;
  const bool cleanInitialRefresh;

  // Convert HomeMenuItem to menu index (used in onEnter)
  static int menuItemToIndex(HomeMenuItem item, HomeMenuItem slot) {
    int i = 0;
    if (item == HomeMenuItem::FILE_BROWSER) return i;
    ++i;
    if (item == HomeMenuItem::LIBRARY) return i;
    ++i;
    if (slot != HomeMenuItem::NONE && item == slot) return i;
    if (item == HomeMenuItem::PLUGINS) return 0;
    if (slot != HomeMenuItem::NONE) ++i;
    // File Transfer also opens the OPDS browser, so it returns there without its slot.
    if (item == HomeMenuItem::FILE_TRANSFER || item == HomeMenuItem::OPDS_BROWSER) return i;
    ++i;
    if (item == HomeMenuItem::SETTINGS_MENU) return i;
    return 0;
  }

  // Convert menu index to HomeMenuItem (used in loop)
  static HomeMenuItem indexToMenuItem(int idx, HomeMenuItem slot) {
    int i = 0;
    if (idx == i++) return HomeMenuItem::FILE_BROWSER;
    if (idx == i++) return HomeMenuItem::LIBRARY;
    if (slot != HomeMenuItem::NONE && idx == i++) return slot;
    if (idx == i++) return HomeMenuItem::FILE_TRANSFER;
    if (idx == i) return HomeMenuItem::SETTINGS_MENU;
    return HomeMenuItem::NONE;
  }
  void onRecentBookSelected(const std::string& path);
  void onFileBrowserOpen();
  void onLibraryOpen();
  void onSettingsOpen();
  void onFileTransferOpen();
  void onOpdsBrowserOpen();
  void onPluginsOpen();

  int getMenuItemCount() const;
  bool storeCoverBuffer();    // Store frame buffer for cover image
  bool restoreCoverBuffer();  // Restore frame buffer from stored cover
  void freeCoverBuffer();     // Free the stored cover buffer
  void loadRecentBooks(int maxBooks);
  // Returns whether a cover-grid book's cover changed (made, or found missing).
  bool loadRecentCovers(int coverHeight);
  void fillCoverGridFromLibrary();
  void resolveGridCoverPaths();
  void loadGridCover(RecentBook& book, int height, bool& showingLoading, Rect& popupRect);

 public:
  explicit HomeActivity(GfxRenderer& renderer, MappedInputManager& mappedInput,
                        HomeMenuItem initialMenuItemValue = HomeMenuItem::NONE, bool cleanInitialRefresh = false)
      : Activity("Home", renderer, mappedInput),
        initialMenuItem(initialMenuItemValue),
        cleanInitialRefresh(cleanInitialRefresh) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
  bool isHomeActivity() const override { return true; }

 private:
  // Zenix-style Dashboard state (4-tab bottom bar + Stats + Vocab + More popup)
  enum class ZenixView : uint8_t {
    Dashboard = 0,
    Stats = 1,
    Vocab = 2,
    Flashcard = 3,
    RecentFav = 4,
    Quiz = 5,
    Backup = 6
  };
  struct VocabCard {
    std::string word;
    std::string meaning;
    std::string ipa;
    std::string example;
    std::string hanviet;
    std::string blanked;  // sentence from the book with the word removed
  };
  bool zenixDashboardEnabled = true;
  ZenixView zenixView = ZenixView::Dashboard;
  bool zenixMoreOpen = false;
  bool zenixFavTab = false;
  bool zenixRecentFavOnly = false;
  int zenixTab = 0;  // 0=Library, 1=Stats, 2=Vocab, 3=More
  std::vector<VocabCard> zenixCards;
  std::vector<std::string> zenixDecks;
  size_t zenixDeckIdx = 0;
  size_t zenixCardIdx = 0;
  bool zenixCardBack = false;
  int zenixQuizCorrect = 0;
  int zenixQuizTotal = 0;
  int zenixQuizAnswerIdx = 0;
  int zenixQuizPicked = -1;
  size_t zenixQuizOptions[4] = {0, 0, 0, 0};
  std::string zenixBackupStatus;
  void loadZenixVocab();
  void drawZenixBitmapCover(const std::string& thumbPath, int x, int y, int w, int h,
                            const std::string& fallbackTitle = "") const;
  void renderZenixDashboard();
  void renderHaloHome();
  void renderReadingBoard();
  void renderZenixStats();
  void renderHaloStats();
  void renderHaloVocab();
  void renderHaloArsenal();
  void renderZenixVocab();
  void renderZenixFlashcard();
  void renderZenixRecentFav();
  void prepareZenixQuizQuestion();
  void renderZenixQuiz();
  void renderZenixBackup();
  void renderZenixMorePopup();
  void openHaloRecentPopup();
  void renderHaloRecentPopup();
  void refreshZenixPicks();
  void renderZenixBottomBar() const;
  bool handleZenixTouch(int tx, int ty);
  bool handleZenixButtons();
};

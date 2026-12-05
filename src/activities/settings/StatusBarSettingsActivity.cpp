#include "StatusBarSettingsActivity.h"

#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalGPIO.h>
#include <I18n.h>

#include <cstring>
#include <memory>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "SettingsList.h"
#include "activities/reader/BookReadingStats.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace fui = freeink::ui;

namespace {
enum MenuItem {
  ITEM_CHAPTER_PAGE_COUNT = 0,
  ITEM_BOOK_PROGRESS_PERCENTAGE,
  ITEM_PROGRESS_BAR,
  ITEM_PROGRESS_BAR_THICKNESS,
  ITEM_PROGRESS_BAR_POSITION,
  ITEM_CLOCK,
  ITEM_TITLE,
  ITEM_BATTERY,
  ITEM_XTC_STATUS_BAR,
  ITEM_TIME_LEFT,
  ITEM_BATTERY_CURRENT,  // X3 gauge only
  ITEM_SPLIT_STATUS,
  ITEM_COUNT
};

constexpr int FULL_MENU_ITEMS = ITEM_COUNT;
static_assert(FULL_MENU_ITEMS == StatusBarSettingsActivity::MAX_STATUS_BAR_ITEMS,
              "keep StatusBarSettingsActivity::MAX_STATUS_BAR_ITEMS in sync with ITEM_COUNT");

const StrId menuNames[FULL_MENU_ITEMS] = {
    StrId::STR_CHAPTER_PAGE_COUNT,
    StrId::STR_BOOK_PROGRESS_PERCENTAGE,
    StrId::STR_PROGRESS_BAR,
    StrId::STR_PROGRESS_BAR_THICKNESS,
    StrId::STR_PROGRESS_BAR_POSITION,
    StrId::STR_CLOCK,
    StrId::STR_TITLE,
    StrId::STR_BATTERY,
    StrId::STR_XTC_STATUS_BAR,
    StrId::STR_TIME_LEFT,
    StrId::STR_BATTERY_CURRENT,
    StrId::STR_READER_SPLIT_STATUS,
};

constexpr int PROGRESS_BAR_ITEMS = 3;
const StrId progressBarNames[PROGRESS_BAR_ITEMS] = {StrId::STR_BOOK, StrId::STR_CHAPTER, StrId::STR_HIDE};

constexpr int PROGRESS_BAR_THICKNESS_ITEMS = 3;
const StrId progressBarThicknessNames[PROGRESS_BAR_THICKNESS_ITEMS] = {
    StrId::STR_PROGRESS_BAR_THIN, StrId::STR_PROGRESS_BAR_MEDIUM, StrId::STR_PROGRESS_BAR_THICK};

const StrId timeLeftNames[] = {StrId::STR_HIDE, StrId::STR_CHAPTER, StrId::STR_BOOK};
const StrId progressBarPositionNames[] = {StrId::STR_BOTTOM, StrId::STR_TOP};

constexpr int TITLE_ITEMS = 3;
const StrId titleNames[TITLE_ITEMS] = {StrId::STR_BOOK, StrId::STR_CHAPTER, StrId::STR_HIDE};

constexpr int XTC_STATUS_BAR_ITEMS = 3;
const StrId xtcStatusBarNames[XTC_STATUS_BAR_ITEMS] = {StrId::STR_HIDE, StrId::STR_BOTTOM, StrId::STR_TOP};

const int verticalPreviewTextPadding = 40;
}  // namespace

StatusBarSettingsActivity::StatusBarSettingsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
    : UiListActivity("StatusBarSettings", renderer, mappedInput) {}

void StatusBarSettingsActivity::onEnter() {
  UiListActivity::onEnter();

  visibleItemCount = 0;
  for (int item = 0; item < ITEM_COUNT; ++item) {
    if (item == ITEM_BATTERY_CURRENT && !gpio.deviceIsX3()) continue;
    if ((item == ITEM_CLOCK || item == ITEM_SPLIT_STATUS) && !halClock.isAvailable()) continue;
    visibleItems_[visibleItemCount++] = static_cast<uint8_t>(item);
  }

  // Clamp statusBarProgressBar and statusBarTitle in case of corrupt/migrated data
  if (SETTINGS.statusBarProgressBar >= PROGRESS_BAR_ITEMS) {
    SETTINGS.statusBarProgressBar = CrossPointSettings::STATUS_BAR_PROGRESS_BAR::HIDE_PROGRESS;
  }

  if (SETTINGS.statusBarProgressBarThickness >= PROGRESS_BAR_THICKNESS_ITEMS) {
    SETTINGS.statusBarProgressBarThickness = CrossPointSettings::STATUS_BAR_PROGRESS_BAR_THICKNESS::PROGRESS_BAR_NORMAL;
  }

  if (SETTINGS.statusBarTitle >= TITLE_ITEMS) {
    SETTINGS.statusBarTitle = CrossPointSettings::STATUS_BAR_TITLE::HIDE_TITLE;
  }

  if (SETTINGS.statusBarProgressBarPosition > CrossPointSettings::PROGRESS_BAR_TOP) {
    SETTINGS.statusBarProgressBarPosition = CrossPointSettings::PROGRESS_BAR_BOTTOM;
  }

  if (SETTINGS.xtcStatusBarMode >= XTC_STATUS_BAR_ITEMS) {
    SETTINGS.xtcStatusBarMode = CrossPointSettings::XTC_STATUS_BAR_MODE::XTC_STATUS_BAR_HIDE;
  }

  if (SETTINGS.statusBarTimeLeft >= CrossPointSettings::STATUS_BAR_TIME_LEFT_COUNT) {
    SETTINGS.statusBarTimeLeft = CrossPointSettings::TIME_LEFT_HIDE;
  }

  // Labels never change (unlike the values, which track live SETTINGS
  // state), so they're set once here rather than every buildScreen() call.
  for (int i = 0; i < visibleItemCount; i++) {
    rowItems_[i].label = I18N.get(menuNames[visibleItems_[i]]);
    rowItems_[i].actionValue = static_cast<int16_t>(i);
  }
}

bool StatusBarSettingsActivity::handleCustomInput() {
  return optionPopup.handleInput(mappedInput, [this] { requestUpdate(); });
}

void StatusBarSettingsActivity::activateIndex(const int index) {
  if (optionPopup.isActive()) return;
  nav.selected = index;
  // Activation opens a popup/sub-activity or repaints a new value; a lingering
  // flash would gray an unrelated row.
  app.clearTapFlash();
  handleSelection();
  requestUpdate();
}

void StatusBarSettingsActivity::handleSelection() {
  switch (visibleItems_[nav.selected]) {
    case ITEM_SPLIT_STATUS:
      SETTINGS.statusBarSplit = !SETTINGS.statusBarSplit;
      break;
    case ITEM_CHAPTER_PAGE_COUNT:
      SETTINGS.statusBarChapterPageCount = (SETTINGS.statusBarChapterPageCount + 1) % 2;
      break;
    case ITEM_BOOK_PROGRESS_PERCENTAGE:
      SETTINGS.statusBarBookProgressPercentage = (SETTINGS.statusBarBookProgressPercentage + 1) % 2;
      break;
    case ITEM_PROGRESS_BAR:
      optionPopup.show(StrId::STR_PROGRESS_BAR, progressBarNames, PROGRESS_BAR_ITEMS, SETTINGS.statusBarProgressBar,
                       [this](int idx) {
                         SETTINGS.statusBarProgressBar = idx;
                         SETTINGS.saveToFile();
                       });
      return;
    case ITEM_PROGRESS_BAR_THICKNESS:
      optionPopup.show(StrId::STR_PROGRESS_BAR_THICKNESS, progressBarThicknessNames, PROGRESS_BAR_THICKNESS_ITEMS,
                       SETTINGS.statusBarProgressBarThickness, [this](int idx) {
                         SETTINGS.statusBarProgressBarThickness = idx;
                         SETTINGS.saveToFile();
                       });
      return;
    case ITEM_TITLE:
      optionPopup.show(StrId::STR_TITLE, titleNames, TITLE_ITEMS, SETTINGS.statusBarTitle, [this](int idx) {
        SETTINGS.statusBarTitle = idx;
        SETTINGS.saveToFile();
      });
      return;
    case ITEM_PROGRESS_BAR_POSITION:
      optionPopup.show(StrId::STR_PROGRESS_BAR_POSITION, progressBarPositionNames, 2,
                       SETTINGS.statusBarProgressBarPosition, [this](int idx) {
                         SETTINGS.statusBarProgressBarPosition = idx;
                         SETTINGS.saveToFile();
                       });
      return;
    case ITEM_CLOCK:
      optionPopup.show(StrId::STR_CLOCK, STATUS_BAR_CLOCK_VALUES.data(), STATUS_BAR_CLOCK_VALUES.size(),
                       SETTINGS.statusBarClock, [](int idx) {
                         if (idx == SETTINGS.statusBarClock) return;
                         SETTINGS.statusBarClock = idx;
                         SETTINGS.saveToFile();
                       });
      return;
    case ITEM_BATTERY:
      SETTINGS.statusBarBattery = (SETTINGS.statusBarBattery + 1) % 2;
      break;
    case ITEM_BATTERY_CURRENT:
      SETTINGS.statusBarBatteryCurrent = !SETTINGS.statusBarBatteryCurrent;
      break;
    case ITEM_XTC_STATUS_BAR:
      optionPopup.show(StrId::STR_XTC_STATUS_BAR, xtcStatusBarNames, XTC_STATUS_BAR_ITEMS, SETTINGS.xtcStatusBarMode,
                       [this](int idx) {
                         SETTINGS.xtcStatusBarMode = idx;
                         SETTINGS.saveToFile();
                       });
      return;
    case ITEM_TIME_LEFT:
      optionPopup.show(StrId::STR_TIME_LEFT, timeLeftNames, CrossPointSettings::STATUS_BAR_TIME_LEFT_COUNT,
                       SETTINGS.statusBarTimeLeft, [this](int idx) {
                         SETTINGS.statusBarTimeLeft = idx;
                         SETTINGS.saveToFile();
                       });
      return;
    default:
      return;
  }
  SETTINGS.saveToFile();
}

std::string StatusBarSettingsActivity::rowValueText(const int index) {
  switch (visibleItems_[index]) {

    case ITEM_PROGRESS_BAR:
      return I18N.get(progressBarNames[SETTINGS.statusBarProgressBar]);
    case ITEM_PROGRESS_BAR_THICKNESS:
      return I18N.get(progressBarThicknessNames[SETTINGS.statusBarProgressBarThickness]);
    case ITEM_PROGRESS_BAR_POSITION:
      return I18N.get(progressBarPositionNames[SETTINGS.statusBarProgressBarPosition]);
    case ITEM_CLOCK:
      return I18N.get(STATUS_BAR_CLOCK_VALUES[SETTINGS.statusBarClock]);
    case ITEM_TITLE:
      return I18N.get(titleNames[SETTINGS.statusBarTitle]);

    case ITEM_XTC_STATUS_BAR:
      return I18N.get(xtcStatusBarNames[SETTINGS.xtcStatusBarMode]);
    case ITEM_TIME_LEFT:
      return I18N.get(timeLeftNames[SETTINGS.statusBarTimeLeft]);
    default:
      return {};
  }
}

void StatusBarSettingsActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  // Reserve the bottom band for the live status-bar preview footer (label +
  // bar) so the list never runs underneath it, plus the button-hints row below.
  // The preview is pinned directly above the hints (see render()), so the band
  // is just the bar + its label, not a floating gap.
  const int statusBarHeight =
      UITheme::getStatusBarHeight(true) + UITheme::getEpubTopChromeHeight(renderer);
  const auto previewFooter =
      static_cast<int16_t>(statusBarHeight + verticalPreviewTextPadding + metrics.verticalSpacing);
  screen.setContentMarginFromScreen(fui::Insets{static_cast<int16_t>(metrics.topPadding + metrics.headerHeight), 0,
                                                static_cast<int16_t>(metrics.buttonHintsHeight + previewFooter), 0});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));

  // rowItems_'s labels/actionValue were set once in onEnter(); only the live
  // value text needs refreshing here, by assigning into the existing
  // rowValues_ strings (no array growth) rather than building a new
  // items/values vector on every render.
  for (int i = 0; i < visibleItemCount; i++) {
    rowValues_[i] = rowValueText(i);
    rowItems_[i].value = rowValues_[i].empty() ? nullptr : rowValues_[i].c_str();
    switch (visibleItems_[i]) {
      case ITEM_SPLIT_STATUS:
        GUI.setCheckboxRow(rowItems_[i], SETTINGS.statusBarSplit);
        break;
      case ITEM_CHAPTER_PAGE_COUNT:
        GUI.setCheckboxRow(rowItems_[i], SETTINGS.statusBarChapterPageCount);
        break;
      case ITEM_BOOK_PROGRESS_PERCENTAGE:
        GUI.setCheckboxRow(rowItems_[i], SETTINGS.statusBarBookProgressPercentage);
        break;
      case ITEM_BATTERY:
        GUI.setCheckboxRow(rowItems_[i], SETTINGS.statusBarBattery);
        break;
      case ITEM_BATTERY_CURRENT:
        GUI.setCheckboxRow(rowItems_[i], SETTINGS.statusBarBatteryCurrent);
        break;
      default:
        break;
    }
  }

  fui::ListProps props;
  props.items = rowItems_;
  props.count = static_cast<uint16_t>(visibleItemCount);
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;  // physical buttons stay in loop()
  props.valueInset = 8;               // air between the value and the row edge
  props.labelText = screen.theme().smallText;
  props.labelText.maxLines = 2;  // also the explicitly-set marker, see SettingsActivity
  syncListViewport(screen, props);
  screen.list(props);
}

void StatusBarSettingsActivity::render(RenderLock&&) {
  if (optionPopup.processRender(renderer, mappedInput)) return;

  renderer.clearScreen();

  auto metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();

  // Header via GUI.drawHeader (already FreeInkUI-themed) for the battery
  // indicator; the list renders through the app; the preview stays raw.
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_CUSTOMISE_STATUS_BAR));

  renderUi();

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_TOGGLE), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  std::string title;
  if (SETTINGS.statusBarTitle == CrossPointSettings::STATUS_BAR_TITLE::BOOK_TITLE) {
    title = tr(STR_EXAMPLE_BOOK);
  } else if (SETTINGS.statusBarTitle == CrossPointSettings::STATUS_BAR_TITLE::CHAPTER_TITLE) {
    title = tr(STR_EXAMPLE_CHAPTER);
  }

  // Anchor the preview as a footer directly above the button hints.
  char timeLeft[32]{};
  if (SETTINGS.statusBarTimeLeft != CrossPointSettings::TIME_LEFT_HIDE) {
    BookReadingStats::formatDuration(1800, timeLeft, sizeof(timeLeft));
  }
  const int previewHeight =
      UITheme::getStatusBarHeight(true) + UITheme::getEpubTopChromeHeight(renderer);
  int top, right, bottom, left;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  const int previewTop = renderer.getScreenHeight() - bottom - previewHeight - metrics.buttonHintsHeight - 4;
  if (UITheme::hasSplitReaderStatus()) {
    GUI.drawReaderSplitStatus(renderer, tr(STR_EXAMPLE_BOOK), tr(STR_EXAMPLE_CHAPTER), 75, 8, 32, false, previewTop,
                              metrics.buttonHintsHeight);
  } else {
    GUI.drawStatusBar(renderer, 75, 8, 32, title, metrics.buttonHintsHeight, 0, false, false, false, timeLeft,
                      previewTop);
    GUI.drawReaderTopClock(renderer, previewTop + UITheme::getReaderTopClockOffset(),
                           SETTINGS.clockFormat == 1 ? "12:34 PM" : "12:34");
  }

  renderer.drawCenteredText(
      UI_10_FONT_ID,
      renderer.getScreenHeight() - previewHeight - metrics.buttonHintsHeight - verticalPreviewTextPadding,
      tr(STR_PREVIEW));

  renderer.displayBuffer();
}

#include "UITheme.h"

#include <BoardConfig.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalClock.h>
#include <HalGPIO.h>
#include <HalMemory.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <memory>

#include "MappedInputManager.h"
#include "RecentBooksStore.h"
#include "components/CoverGridHomeUi.h"
#include "components/themes/BaseTheme.h"
#include "components/themes/lyra/Lyra3CoversTheme.h"
#include "components/themes/lyra/LyraTheme.h"
#include "components/themes/roundedraff/RoundedRaffTheme.h"
#include "fontIds.h"

UITheme UITheme::instance;

namespace {
// Keep the typographic YACP Home's geometry and header while sharing
// RoundedRaff's hints, lists, menus and controls on secondary screens.
constexpr ThemeMetrics yacpMetrics = [] {
  auto metrics = RoundedRaffMetrics::values;
  const auto& home = LyraMetrics::values;
  metrics.topPadding = home.topPadding;
  metrics.verticalSpacing = home.verticalSpacing;
  metrics.contentSidePadding = home.contentSidePadding;
  metrics.batteryWidth = home.batteryWidth;
  metrics.batteryHeight = home.batteryHeight;
  metrics.batteryBarHeight = home.batteryBarHeight;
  metrics.headerHeight = home.headerHeight;
  metrics.headerSidePadding = home.headerSidePadding;
  metrics.headerUnderlineSize = home.headerUnderlineSize;
  metrics.headerTitleAlign = home.headerTitleAlign;
  metrics.headerBatterySide = home.headerBatterySide;
  metrics.headerShowsClock = home.headerShowsClock;
  metrics.headerClockCentered = home.headerClockCentered;
  return metrics;
}();
}  // namespace

UITheme::UITheme() {
  auto themeType = static_cast<CrossPointSettings::UI_THEME>(SETTINGS.uiTheme);
  setTheme(themeType);
}

void UITheme::reload() {
  auto themeType = static_cast<CrossPointSettings::UI_THEME>(SETTINGS.uiTheme);
  setTheme(themeType);
}

bool UITheme::supportsCoverGrid() { return HalMemory::getPsramHeap().totalBytes > 0; }

bool UITheme::hasCoverGridHome() { return SETTINGS.uiTheme == CrossPointSettings::COVER_GRID && supportsCoverGrid(); }

void UITheme::drawCoverGridHome(CoverGridHomeUi& home) { home.renderUi(); }

void UITheme::setTheme(CrossPointSettings::UI_THEME type) {
  if (type == CrossPointSettings::COVER_GRID && !supportsCoverGrid()) type = CrossPointSettings::LYRA;

  switch (type) {
    case CrossPointSettings::UI_THEME::CLASSIC:
      LOG_DBG("UI", "Using Classic theme");
      currentTheme = std::make_unique<BaseTheme>();
      currentMetrics = &BaseMetrics::values;
      break;
    case CrossPointSettings::UI_THEME::YACP: {
      auto theme = makeUniqueNoThrow<RoundedRaffTheme>();
      if (!theme) {
        LOG_ERR("UI", "OOM: YACP theme");
        return;
      }
      currentTheme = std::move(theme);
      currentMetrics = &yacpMetrics;
      LOG_DBG("UI", "Using YACP theme with RoundedRaff components");
      break;
    }
    case CrossPointSettings::UI_THEME::COVER_GRID:
    case CrossPointSettings::UI_THEME::LYRA: {
      // The cover home owns its screen-lifetime UI state; other screens retain Lyra styling.
      auto theme = makeUniqueNoThrow<LyraTheme>();
      if (!theme) {
        LOG_ERR("UI", "OOM: Lyra theme");
        return;
      }
      currentTheme = std::move(theme);
      currentMetrics = &LyraMetrics::values;
      LOG_DBG("UI", "Using Lyra theme");
      break;
    }
    case CrossPointSettings::UI_THEME::ROUNDEDRAFF:
      LOG_DBG("UI", "Using RoundedRaff theme");
      currentTheme = std::make_unique<RoundedRaffTheme>();
      currentMetrics = &RoundedRaffMetrics::values;
      break;
    case CrossPointSettings::UI_THEME::LYRA_3_COVERS:
      LOG_DBG("UI", "Using Lyra 3 Covers theme");
      currentTheme = std::make_unique<Lyra3CoversTheme>();
      currentMetrics = &Lyra3CoversMetrics::values;
      break;
  }
  metricsValid = false;
}

const ThemeMetrics& UITheme::getMetrics() const {
  // hasTouch() can flip once touch init completes after static construction, so the
  // cached copy is refreshed when the flag differs instead of copying the struct per call.
  const bool touch = gpio.hasTouch();
  if (!metricsValid || touch != metricsForTouch) {
    adjustedMetrics = *currentMetrics;
    if (touch) {
      adjustedMetrics.buttonHintsHeight = 0;
    }
    metricsForTouch = touch;
    metricsValid = true;
  }
  return adjustedMetrics;
}

// Full drawable content area: screen minus the board's viewable insets (bezel /
// rounded-corner clearance), oriented to the current rotation. The single place
// the inset math lives; every screen derives its content bounds from here (or
// from getScreenSafeArea, which builds on it).
Rect UITheme::getContentArea(const GfxRenderer& renderer) {
  int viTop = 0, viRight = 0, viBottom = 0, viLeft = 0;
  renderer.getOrientedViewableTRBL(&viTop, &viRight, &viBottom, &viLeft);
  return Rect{viLeft, viTop, renderer.getScreenWidth() - viLeft - viRight,
              renderer.getScreenHeight() - viTop - viBottom};
}

// Content area excluding the button hints.
Rect UITheme::getScreenSafeArea(const GfxRenderer& renderer, bool hasFrontButtonHints, bool hasSideButtonHints) {
  auto orientation = renderer.getOrientation();
  Rect safeArea = getContentArea(renderer);
  const ThemeMetrics metrics = getMetrics();
  switch (orientation) {
    case GfxRenderer::Orientation::Portrait:
      if (hasFrontButtonHints) {
        safeArea.height -= metrics.buttonHintsHeight;
      }
      break;
    case GfxRenderer::Orientation::LandscapeClockwise:
      if (hasFrontButtonHints) {
        safeArea.x += metrics.buttonHintsHeight;
        safeArea.width -= metrics.buttonHintsHeight;
      }
      break;
    case GfxRenderer::Orientation::PortraitInverted:
      if (hasFrontButtonHints) {
        safeArea.y += metrics.buttonHintsHeight;
        safeArea.height -= metrics.buttonHintsHeight;
      }
      break;
    case GfxRenderer::Orientation::LandscapeCounterClockwise:
      if (hasFrontButtonHints) {
        safeArea.width -= metrics.buttonHintsHeight;
      }
      break;
  }
  return safeArea;
}

Rect UITheme::getHeaderRect(const GfxRenderer& renderer, bool hasFrontButtonHints, bool hasSideButtonHints) {
  const Rect safe = getScreenSafeArea(renderer, hasFrontButtonHints, hasSideButtonHints);
  const Rect content = getContentArea(renderer);
  const ThemeMetrics metrics = getMetrics();
  return Rect{safe.x - content.x, safe.y - content.y + metrics.topPadding,
              safe.width + renderer.getScreenWidth() - content.width, metrics.headerHeight};
}

std::string UITheme::getCoverThumbPath(std::string coverBmpPath, int coverHeight) {
  size_t pos = coverBmpPath.find("[HEIGHT]", 0);
  if (pos != std::string::npos) {
    coverBmpPath.replace(pos, 8, std::to_string(coverHeight));
  }
  return coverBmpPath;
}

UIIcon UITheme::getFileIcon(const std::string& filename) {
  if (filename.back() == '/') {
    return Folder;
  }
  if (FsHelpers::hasEpubExtension(filename) || FsHelpers::hasXtcExtension(filename)) {
    return Book;
  }
  if (FsHelpers::hasTxtExtension(filename) || FsHelpers::hasMarkdownExtension(filename)) {
    return Text;
  }
  if (FsHelpers::hasImageExtension(filename)) {
    return Image;
  }
  return File;
}

bool UITheme::hasSplitReaderStatus() { return SETTINGS.statusBarSplit && halClock.isAvailable(); }

int UITheme::getStatusBarHeight(const bool allowSplit) {
  const ThemeMetrics metrics = UITheme::getInstance().getMetrics();
  if (allowSplit && hasSplitReaderStatus()) return metrics.statusBarVerticalMargin + getProgressBarHeight();
  const auto sb = SETTINGS.statusBarSpec();

  // Layout reservation is hardware-agnostic: pass clockAvailable=true so the
  // reserved height does not depend on whether an RTC is present.
  return (sb.textLaneVisible(true) ? (metrics.statusBarVerticalMargin) : 0) +
         (sb.showsProgressBar() && !sb.progressBarAtTop ? (sb.progressBarHeightPx + metrics.progressBarMarginTop) : 0);
}

int UITheme::getProgressBarHeight() {
  const ThemeMetrics metrics = UITheme::getInstance().getMetrics();
  const auto sb = SETTINGS.statusBarSpec();
  return sb.showsProgressBar() && !sb.progressBarAtTop ? (sb.progressBarHeightPx + metrics.progressBarMarginTop) : 0;
}

int UITheme::getTopProgressBarHeight() {
  const auto sb = SETTINGS.statusBarSpec();
  return sb.showsProgressBar() && sb.progressBarAtTop
             ? sb.progressBarHeightPx + getInstance().getMetrics().progressBarMarginTop
             : 0;
}

bool UITheme::pinReaderTopProgressBarToScreenEdge() {
  const auto sb = SETTINGS.statusBarSpec();
  return gpio.deviceIsX3() && sb.showsProgressBar() && sb.progressBarAtTop;
}

int UITheme::getReaderTopClockOffset() {
  const auto sb = SETTINGS.statusBarSpec();
  if (sb.showsProgressBar() && sb.progressBarAtTop && sb.showsTopClock() && halClock.isAvailable()) {
    constexpr int progressBarClockGap = 4;
    return sb.progressBarHeightPx + progressBarClockGap;
  }
  return getTopProgressBarHeight();
}

int UITheme::getReaderTopClockHeight(const GfxRenderer& renderer) {
  return SETTINGS.statusBarSpec().showsTopClock() && halClock.isAvailable() ? renderer.getLineHeight(UI_10_FONT_ID) : 0;
}

int UITheme::getEpubTopChromeHeight(const GfxRenderer& renderer) {
  return hasSplitReaderStatus() ? getTopProgressBarHeight() + renderer.getLineHeight(UI_10_FONT_ID)
                                : getReaderTopClockOffset() + getReaderTopClockHeight(renderer);
}

int UITheme::getReaderTopInset(const GfxRenderer& renderer, const int viewableTop) {
  const int topChromeHeight = getEpubTopChromeHeight(renderer);
  const int chromeOrigin = pinReaderTopProgressBarToScreenEdge() ? 0 : viewableTop;
  return std::max<int>(SETTINGS.screenMargin, chromeOrigin + topChromeHeight - viewableTop);
}

// Height the reader's status bar takes above the bottom inset. The EEGO A4 draws
// its progress bar inside the inset (BaseTheme::drawStatusBar), so the bar takes none.
int UITheme::getReaderStatusBarHeight() {
  return getStatusBarHeight() - (BoardConfig::isEegoA4() ? getProgressBarHeight() : 0);
}

// Centered text implementation that takes the safe area into account
void UITheme::drawCenteredText(const GfxRenderer& renderer, Rect screen, int fontId, int y, const char* text,
                               bool black, EpdFontFamily::Style style) {
  const int x = screen.x + (screen.width - renderer.getTextWidth(fontId, text, style)) / 2;
  renderer.drawText(fontId, x, y, text, black, style);
}

void UITheme::drawCenteredWrappedText(const GfxRenderer& renderer, Rect bounds, int fontId, const char* text,
                                      int maxLines, bool black, EpdFontFamily::Style style,
                                      TextVerticalAlignment verticalAlignment) {
  if (!text || *text == '\0' || bounds.width <= 0 || bounds.height <= 0 || maxLines <= 0) return;

  const int lineHeight = renderer.getLineHeight(fontId);
  if (lineHeight <= 0) return;

  const int lineLimit = std::min(maxLines, bounds.height / lineHeight);
  if (lineLimit <= 0) return;

  const auto alignedTop = [&](const int textHeight) {
    switch (verticalAlignment) {
      case TextVerticalAlignment::CENTER:
        return bounds.y + (bounds.height - textHeight) / 2;
      case TextVerticalAlignment::BOTTOM:
        return bounds.y + bounds.height - textHeight;
      case TextVerticalAlignment::TOP:
      default:
        return bounds.y;
    }
  };

  if (renderer.getTextWidth(fontId, text, style) <= bounds.width) {
    drawCenteredText(renderer, bounds, fontId, alignedTop(lineHeight), text, black, style);
    return;
  }

  const auto lines = renderer.wrappedText(fontId, text, bounds.width, lineLimit, style);
  int y = alignedTop(static_cast<int>(lines.size()) * lineHeight);
  for (const auto& line : lines) {
    drawCenteredText(renderer, bounds, fontId, y, line.c_str(), black, style);
    y += lineHeight;
  }
}

#include "CascadeTheme.h"

#include <Bitmap.h>
#include <GfxRenderer.h>
#include <HalGPIO.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "RecentBooksStore.h"
#include "components/UITheme.h"
#include "components/icons/blocks.h"
#include "components/icons/book.h"
#include "components/icons/folder.h"
#include "components/icons/library.h"
#include "components/icons/recent.h"
#include "components/icons/settings2.h"
#include "components/icons/transfer.h"
#include "fontIds.h"

namespace {

constexpr int kIconSize = 32;
constexpr int kIconPaddingX = 20;
constexpr int kTextOffsetX = kIconPaddingX + kIconSize + 8;
constexpr int kSelectionBarWidth = 8;

struct SlotGeom {
  int x;
  int y;
  int w;
  int h;
};

// bmpW/bmpH: this slot's bitmap dimensions for aspect-correct sizing. Pass 0 for 14/10 fallback.
// actualCenterW/actualCenterH: the center cover's actual rendered pixel dimensions, used to size
// and position side slots. These come from the center bitmap headers (pre-scanned before the loop).
SlotGeom slotGeom(int offset, int centerX, int bmpW, int bmpH, int actualCenterW, int actualCenterH, int rectY) {
  SlotGeom g;
  const int absOffset = offset < 0 ? -offset : offset;
  const int halfCenter = actualCenterW / 2;

  if (absOffset == 0) {
    g.w = actualCenterW;
    g.h = actualCenterH;
    g.x = centerX - g.w / 2;
    g.y = rectY;
  } else {
    // Side covers: height as % of center height; width from each slot's own bitmap AR.
    const int heightPct = absOffset == 1 ? 90 : 75;
    g.h = actualCenterH * heightPct / 100;
    g.w = (bmpW > 0 && bmpH > 0) ? g.h * bmpW / bmpH : g.h * 10 / 14;
    g.y = rectY + (actualCenterH - g.h) / 2 + (absOffset == 1 ? 14 : 30);

    // kGap: distance from center cover's near edge to each side cover's near edge.
    // ±1 near edge is kGap from center's near edge; ±2 near edge is 2*kGap from center's near edge.
    constexpr int kGap = 80;

    if (offset > 0) {
      g.x = centerX - halfCenter + absOffset * kGap;
    } else {
      g.x = centerX + halfCenter - absOffset * kGap - g.w;
    }
  }
  return g;
}

// Draws a bitmap into a slot as a perspective quadrilateral.
//
// The quad has two vertical edges of different heights:
//   Inner edge (near center): full height g.h, at innerX.
//   Outer edge (far from center): height g.h - 2*verticalTaper, centred, at outerX.
// Top and bottom edges are diagonal, connecting inner corners to outer corners.
//
// anchorRight=true: innerX = g.x+g.w (left-side covers).
// anchorRight=false: innerX = g.x    (right-side covers).
//
// The whole thumbnail is decoded into a temporary 2-bit buffer (about 20 KB for a 340 px
// thumb) because the column scan reads rows in random order; it is freed on return.
void drawSlotBitmap(GfxRenderer& renderer, Bitmap& bitmap, const SlotGeom& g, int verticalTaper, bool anchorRight) {
  const int bitmapW = bitmap.getWidth();
  const int bitmapH = bitmap.getHeight();
  if (bitmapW <= 0 || bitmapH <= 0) return;

  const int outputRowBytes = (bitmapW + 3) / 4;
  const int rawRowBytes = bitmap.getRowBytes();

  auto bitmapData = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(bitmapH) * outputRowBytes);
  if (!bitmapData) {
    LOG_ERR("CASC", "OOM: side cover %d bytes", bitmapH * outputRowBytes);
    return;
  }
  // 0xFF is white in 2-bit pixels, so rows a damaged file fails to supply stay blank.
  memset(bitmapData.get(), 0xFF, static_cast<size_t>(bitmapH) * outputRowBytes);
  {
    auto rowBuf = makeUniqueNoThrow<uint8_t[]>(rawRowBytes);
    if (!rowBuf) {
      LOG_ERR("CASC", "OOM: row buffer %d bytes", rawRowBytes);
      return;
    }
    for (int srcY = 0; srcY < bitmapH; srcY++) {
      if (bitmap.readNextRow(bitmapData.get() + srcY * outputRowBytes, rowBuf.get()) != BmpReaderError::Ok) break;
    }
  }

  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  const int innerX = anchorRight ? (g.x + g.w) : g.x;  // full-height edge
  const int outerX = anchorRight ? g.x : (g.x + g.w);  // tapered (short) edge
  const int outerTop = g.y + verticalTaper;
  const int outerBot = g.y + g.h - verticalTaper;

  const int leftX = innerX < outerX ? innerX : outerX;
  const int rightX = innerX < outerX ? outerX : innerX;
  const int spanX = rightX - leftX;
  const int dxShort = outerX - innerX;  // signed; |dxShort| == spanX

  // Column scan: both vertical quad edges sit at fixed x (innerX/outerX), so mapping image
  // columns to screen columns keeps the image's left/right edges straight. Vertical extent
  // per column shrinks linearly toward the short edge, foreshortening V (the perspective taper).
  if (spanX > 0) {
    for (int screenX = leftX; screenX < rightX; screenX++) {
      if (screenX < 0 || screenX >= screenW) continue;

      // t: 0 at full-height edge, 1 at short edge. (Q16)
      const int t_q16 = (screenX - innerX) * 65536 / dxShort;
      const int taperOff = verticalTaper * t_q16 / 65536;
      const int colTop = g.y + taperOff;
      const int colBot = g.y + g.h - taperOff;
      const int colH = colBot - colTop;
      if (colH <= 0) continue;

      // U maps screen-left -> image-left (no mirroring).
      const int bmpX = (screenX - leftX) * bitmapW / spanX;
      if (bmpX < 0 || bmpX >= bitmapW) continue;

      for (int screenY = colTop; screenY < colBot; screenY++) {
        if (screenY < 0 || screenY >= screenH) continue;
        const int bmpY = (screenY - colTop) * bitmapH / colH;
        const int srcRow = bitmap.isTopDown() ? bmpY : (bitmapH - 1 - bmpY);
        if (srcRow < 0 || srcRow >= bitmapH) continue;
        const uint8_t val = bitmapData[srcRow * outputRowBytes + bmpX / 4] >> (6 - (bmpX * 2) % 8) & 0x3;
        if (val < 3) renderer.drawPixel(screenX, screenY);
      }
    }
  }

  bitmapData.reset();

  // Border: outline the 4 edges of the perspective quad
  renderer.drawLine(innerX, g.y, outerX, outerTop);
  renderer.drawLine(outerX, outerTop, outerX, outerBot);
  renderer.drawLine(outerX, outerBot, innerX, g.y + g.h);
  renderer.drawLine(innerX, g.y, innerX, g.y + g.h);
}

const uint8_t* iconForUIIcon(UIIcon icon) {
  switch (icon) {
    case UIIcon::Book:
      return BookIcon;
    case UIIcon::Folder:
      return FolderIcon;
    case UIIcon::Recent:
      return RecentIcon;
    case UIIcon::Library:
      return LibraryIcon;
    case UIIcon::Transfer:
      return TransferIcon;
    case UIIcon::Settings:
      return Settings2Icon;
    case UIIcon::Plugins:
      return BlocksIcon;
    default:
      return nullptr;
  }
}

}  // namespace

void CascadeTheme::drawRecentBookCover(GfxRenderer& renderer, Rect rect, const std::vector<RecentBook>& recentBooks,
                                       const int selectorIndex, bool& coverRendered, bool& coverBufferStored,
                                       bool& bufferRestored, std::function<bool()> storeCoverBuffer,
                                       int /*progress*/) const {
  const int screenW = renderer.getScreenWidth();
  const int centerW = std::min(screenW / 2, 260);
  const int centerX = rect.x + rect.width / 2;
  const int bookCount = static_cast<int>(recentBooks.size());
  const int center = bookCount > 0 ? std::clamp(selectorIndex, 0, bookCount - 1) : 0;

  // Pre-scan center cover to determine actual rendered dimensions for side slot positioning.
  // Thumbnails are generated at homeCoverHeight; width varies with AR. drawBitmap only downscales,
  // so actual rendered size = min(bitmapDim, slotDim).
  const int coverHeight = CascadeMetrics::values.homeCoverHeight;
  int actualCenterW = coverHeight * 10 / 14;  // fallback for a 10:14 cover
  int actualCenterH = coverHeight;
  // A restored snapshot shows the same centre cover, so reuse its size instead of reopening the file.
  if (coverRendered && cachedCenterH > 0) {
    actualCenterW = cachedCenterW;
    actualCenterH = cachedCenterH;
  } else if (!recentBooks.empty()) {
    const RecentBook& centerBook = recentBooks[center];
    if (!centerBook.coverBmpPath.empty()) {
      const std::string centerPath = UITheme::getCoverThumbPath(centerBook.coverBmpPath, coverHeight);
      HalFile cf;
      if (Storage.openFileForRead("HOME", centerPath, cf)) {
        Bitmap cb(cf);
        if (cb.parseHeaders() == BmpReaderError::Ok && cb.getWidth() > 0) {
          if (cb.getWidth() <= centerW) {
            actualCenterW = cb.getWidth();
            actualCenterH = cb.getHeight();
          } else {
            actualCenterW = centerW;
            actualCenterH = centerW * cb.getHeight() / cb.getWidth();
          }
        }
      }
    }
    cachedCenterW = actualCenterW;
    cachedCenterH = actualCenterH;
  }

  if (recentBooks.empty()) {
    const SlotGeom g = slotGeom(0, centerX, 0, 0, actualCenterW, actualCenterH, rect.y);
    renderer.fillRect(g.x, g.y, g.w, g.h, false);
    return;
  }

  if (!coverRendered) {
    // Render order: back to front — offsets ±2, then ±1, then 0
    constexpr int renderOrder[] = {-2, 2, -1, 1, 0};

    for (int offset : renderOrder) {
      const int bookIdx = ((center + offset) % bookCount + bookCount) % bookCount;
      const RecentBook& book = recentBooks[bookIdx];

      if (book.coverBmpPath.empty()) {
        const SlotGeom g = slotGeom(offset, centerX, 0, 0, actualCenterW, actualCenterH, rect.y);
        renderer.fillRect(g.x, g.y, g.w, g.h, false);
        continue;
      }

      const std::string coverBmpPath =
          UITheme::getCoverThumbPath(book.coverBmpPath, CascadeMetrics::values.homeCoverHeight);
      HalFile file;
      if (!Storage.openFileForRead("HOME", coverBmpPath, file)) {
        const SlotGeom g = slotGeom(offset, centerX, 0, 0, actualCenterW, actualCenterH, rect.y);
        renderer.fillRect(g.x, g.y, g.w, g.h, false);
        continue;
      }

      Bitmap bitmap(file);
      if (bitmap.parseHeaders() != BmpReaderError::Ok) {
        const SlotGeom g = slotGeom(offset, centerX, 0, 0, actualCenterW, actualCenterH, rect.y);
        renderer.fillRect(g.x, g.y, g.w, g.h, false);
        continue;
      }

      // Slot geometry sized from actual bitmap aspect ratio, centred on center cover dimensions
      const SlotGeom g =
          slotGeom(offset, centerX, bitmap.getWidth(), bitmap.getHeight(), actualCenterW, actualCenterH, rect.y);
      // Clear slot to white first so adjacent cover pixels don't bleed through
      renderer.fillRect(g.x, g.y, g.w, g.h, false);

      if (offset == 0) {
        // Render center at native resolution — drawBitmap downscales to fit g.w×g.h when needed,
        // and renders at native size when bitmap is smaller (typical portrait cover).
        renderer.drawBitmap(bitmap, g.x, g.y, g.w, g.h);

        // Rounded corners: mask pixels outside the arc with white, then draw the border.
        constexpr int r = 6;
        for (int dy = 0; dy < r; dy++) {
          for (int dx = 0; dx < r; dx++) {
            if ((r - dx) * (r - dx) + (r - dy) * (r - dy) > r * r) {
              renderer.drawPixel(g.x + dx, g.y + dy, false);
              renderer.drawPixel(g.x + g.w - 1 - dx, g.y + dy, false);
              renderer.drawPixel(g.x + dx, g.y + g.h - 1 - dy, false);
              renderer.drawPixel(g.x + g.w - 1 - dx, g.y + g.h - 1 - dy, false);
            }
          }
        }
        renderer.drawRoundedRect(g.x, g.y, g.w, g.h, 1, r, true);
      } else {
        const int absOffset = offset < 0 ? -offset : offset;
        const int verticalTaper = absOffset == 1 ? g.h / 5 : g.h / 3;
        const bool anchorRight = (offset > 0);
        drawSlotBitmap(renderer, bitmap, g, verticalTaper, anchorRight);
      }
    }

    coverBufferStored = storeCoverBuffer();
    coverRendered = coverBufferStored;
  }

  // Title below carousel (up to 2 lines, centred)
  const int titleTopY = rect.y + actualCenterH + 20;
  const int titleMaxWidth = rect.width - 2 * CascadeMetrics::values.contentSidePadding;
  const RecentBook& centered = recentBooks[center];
  const auto titleLines =
      renderer.wrappedText(UI_12_FONT_ID, centered.title.c_str(), titleMaxWidth, 2, EpdFontFamily::BOLD);
  const int titleLineHeight = renderer.getLineHeight(UI_12_FONT_ID);
  int titleY = titleTopY;
  for (const auto& line : titleLines) {
    renderer.drawCenteredText(UI_12_FONT_ID, titleY, line.c_str(), true, EpdFontFamily::BOLD);
    titleY += titleLineHeight;
  }
}

void CascadeTheme::drawButtonMenu(GfxRenderer& renderer, Rect rect, int buttonCount, int selectedIndex,
                                  const std::function<std::string(int index)>& buttonLabel,
                                  const std::function<UIIcon(int index)>& rowIcon) const {
  const int rowHeight = CascadeMetrics::values.listRowHeight;

  for (int i = 0; i < buttonCount; ++i) {
    const int rowY = rect.y + i * rowHeight;
    const bool selected = (selectedIndex == i);

    if (selected) {
      renderer.fillRect(rect.x, rowY, kSelectionBarWidth, rowHeight);
    }

    if (rowIcon != nullptr) {
      const UIIcon icon = rowIcon(i);
      const uint8_t* iconBitmap = iconForUIIcon(icon);
      if (iconBitmap != nullptr) {
        const int iconY = rowY + (rowHeight - kIconSize) / 2;
        renderer.drawIcon(iconBitmap, rect.x + kIconPaddingX, iconY, kIconSize);
      }
    }

    const std::string labelStr = buttonLabel(i);
    const int lineHeight = renderer.getLineHeight(UI_12_FONT_ID);
    const int textY = rowY + (rowHeight - lineHeight) / 2;
    renderer.drawText(UI_12_FONT_ID, rect.x + kTextOffsetX, textY, labelStr.c_str(), true);
  }
}

void CascadeTheme::drawButtonHints(GfxRenderer& renderer, const char* btn1, const char* btn2, const char* btn3,
                                   const char* btn4) const {
  if (gpio.hasTouch()) {
    return;
  }

  // Hints sit over the physical front buttons, so draw them in portrait like Lyra.
  const GfxRenderer::Orientation origOrientation = renderer.getOrientation();
  renderer.setOrientation(GfxRenderer::Orientation::Portrait);

  const int pageWidth = renderer.getScreenWidth();
  const int pageHeight = renderer.getScreenHeight();
  const int hintHeight = CascadeMetrics::values.buttonHintsHeight;
  const int hintY = pageHeight - hintHeight;
  renderer.drawLine(0, hintY, pageWidth, hintY, true);

  // A fixed glyph per logical role, placed on the physical button that role is mapped to.
  // Labels arrive in physical order; an empty label means that button does nothing here.
  const char* labels[] = {btn1, btn2, btn3, btn4};
  const auto buttons = MappedInputManager::frontButtonsInPhysicalOrder();
  const int slotWidth = pageWidth / 4;
  const int fontH = renderer.getFontAscenderSize(UI_10_FONT_ID);
  const int textY = hintY - 6 + (hintHeight - fontH) / 2;

  for (int i = 0; i < 4; ++i) {
    if (labels[i] == nullptr || labels[i][0] == '\0') continue;
    const uint8_t hw = buttons[i];
    const char* glyph = hw == SETTINGS.frontButtonBack      ? "\xc2\xab"  // «
                        : hw == SETTINGS.frontButtonConfirm ? "o"
                        : hw == SETTINGS.frontButtonLeft    ? "<"
                        : hw == SETTINGS.frontButtonRight   ? ">"
                                                            : nullptr;
    if (glyph == nullptr) continue;
    const int textWidth = renderer.getTextWidth(UI_10_FONT_ID, glyph);
    const int textX = i * slotWidth + (slotWidth - textWidth) / 2;
    renderer.drawText(UI_10_FONT_ID, textX, textY, glyph, true);
  }

  renderer.setOrientation(origOrientation);
}

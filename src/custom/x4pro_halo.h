#pragma once
// Halo theme drawing kit: display font, HUD icons, rank insignia, shield bar and
// dithered SD artwork. Shared by the Home, lock and boot screens.
#include <Bitmap.h>
#include <GfxRenderer.h>
#include <HalStorage.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>

#include "x4pro_halo_assets.h"

namespace x4halo {

// ---- display font (capitals, digits and a few marks; ASCII only) ----

inline const Glyph* glyphFor(const char c, const bool big) {
  const char up = (c >= 'a' && c <= 'z') ? static_cast<char>(c - 'a' + 'A') : c;
  const char* at = up ? std::strchr(FONT_CHARS, up) : nullptr;
  const int i = at ? static_cast<int>(at - FONT_CHARS) : 0;  // unknown characters become a space
  return big ? &BIG_GLYPHS[i] : &SMALL_GLYPHS[i];
}

inline int textWidth(const char* s, const bool big = false, const int tracking = 1) {
  int total = 0;
  for (const char* p = s; *p; ++p) total += glyphFor(*p, big)->advance + tracking;
  return total > 0 ? total - tracking : 0;
}

// y is the top of the capitals. Returns the width drawn.
inline int drawText(const GfxRenderer& renderer, const int x, const int y, const char* s, const bool black = true,
                    const bool big = false, const int tracking = 1) {
  const uint8_t* bits = big ? BIG_BITS : SMALL_BITS;
  const int height = big ? BIG_HEIGHT : SMALL_HEIGHT;
  int pen = x;
  for (const char* p = s; *p; ++p) {
    const Glyph* g = glyphFor(*p, big);
    const int stride = (g->width + 7) / 8;
    for (int row = 0; row < height; ++row) {
      for (int col = 0; col < g->width; ++col) {
        if (bits[g->offset + row * stride + col / 8] & (0x80 >> (col % 8))) {
          renderer.drawPixel(pen + g->left + col, y + row, black);
        }
      }
    }
    pen += g->advance + tracking;
  }
  return pen > x ? pen - x - tracking : 0;
}

// ---- icons ----

enum Icon { ICON_RESUME = 0, ICON_LIBRARY, ICON_VOCAB, ICON_STATS, ICON_MORE };

inline void drawIcon(const GfxRenderer& renderer, const int icon, const int x, const int y, const bool black = true) {
  for (int row = 0; row < 32; ++row) {
    for (int col = 0; col < 32; ++col) {
      if (ICONS[icon][row * 4 + col / 8] & (0x80 >> (col % 8))) renderer.drawPixel(x + col, y + row, black);
    }
  }
}

// ---- chamfered panels ----

inline void fillChamfer(const GfxRenderer& renderer, const int x, const int y, const int w, const int h, const int cut,
                        const bool black = true) {
  const int c = std::max(0, std::min(cut, std::min(w, h) / 3));
  for (int row = 0; row < h; ++row) {
    int inset = 0;
    if (row < c)
      inset = c - row;
    else if (row >= h - c)
      inset = c - (h - 1 - row);
    renderer.fillRect(x + inset, y + row, std::max(0, w - 2 * inset), 1, black);
  }
}

inline void frameChamfer(const GfxRenderer& renderer, const int x, const int y, const int w, const int h, const int cut,
                         const int thickness = 1, const bool black = true) {
  const int c = std::max(0, std::min(cut, std::min(w, h) / 3));
  for (int t = 0; t < thickness; ++t) {
    const int x0 = x + t, y0 = y + t, x1 = x + w - 1 - t, y1 = y + h - 1 - t;
    renderer.drawLine(x0 + c, y0, x1 - c, y0, black);
    renderer.drawLine(x0 + c, y1, x1 - c, y1, black);
    renderer.drawLine(x0, y0 + c, x0, y1 - c, black);
    renderer.drawLine(x1, y0 + c, x1, y1 - c, black);
    renderer.drawLine(x0, y0 + c, x0 + c, y0, black);
    renderer.drawLine(x1 - c, y0, x1, y0 + c, black);
    renderer.drawLine(x0, y1 - c, x0 + c, y1, black);
    renderer.drawLine(x1 - c, y1, x1, y1 - c, black);
  }
}

// Segmented energy bar. Filled segments are slanted blocks, empty ones outlines.
inline void segmentBar(const GfxRenderer& renderer, const int x, const int y, const int w, const int h,
                       const int segments, const int filled, const bool black = true) {
  const int gap = 4;
  const int slant = h / 2;
  const int segW = (w - slant - (segments - 1) * gap) / segments;
  if (segW < 3) return;
  for (int i = 0; i < segments; ++i) {
    const int sx = x + i * (segW + gap);
    if (i < filled) {
      for (int row = 0; row < h; ++row) {
        const int shift = slant * (h - 1 - row) / std::max(1, h - 1);
        renderer.fillRect(sx + shift, y + row, segW, 1, black);
      }
    } else {
      renderer.drawLine(sx + slant, y, sx + slant + segW - 1, y, black);
      renderer.drawLine(sx, y + h - 1, sx + segW - 1, y + h - 1, black);
      renderer.drawLine(sx, y + h - 1, sx + slant, y, black);
      renderer.drawLine(sx + segW - 1, y + h - 1, sx + slant + segW - 1, y, black);
    }
  }
}

// ---- reading rank ----

struct Rank {
  int level;
  const char* name;
  uint32_t nextMinutes;  // total minutes that unlock the next rank, 0 at the top
  const char* nextName;
};

inline Rank rankFor(const uint32_t totalMinutes) {
  static constexpr const char* NAMES[8] = {"RECRUIT",    "PRIVATE", "CORPORAL",  "SERGEANT",
                                           "LIEUTENANT", "CAPTAIN", "COMMANDER", "SPARTAN"};
  static constexpr uint32_t HOURS[8] = {0, 2, 5, 10, 25, 50, 100, 200};
  int level = 0;
  while (level < 7 && totalMinutes >= HOURS[level + 1] * 60) ++level;
  return {level, NAMES[level], level < 7 ? HOURS[level + 1] * 60 : 0, level < 7 ? NAMES[level + 1] : ""};
}

// 24x24 insignia: a pip, 1-3 chevrons, 1-2 bars, a diamond, then a filled hexagon.
inline void drawInsignia(const GfxRenderer& renderer, const int x, const int y, const int level,
                         const bool black = true) {
  if (level <= 0) {
    fillChamfer(renderer, x + 8, y + 8, 9, 9, 3, black);
  } else if (level <= 3) {
    for (int i = 0; i < level; ++i) {
      const int top = y + 3 + i * 7 + (3 - level) * 3;
      for (int t = 0; t < 3; ++t) {
        renderer.drawLine(x + 3, top + 5 + t, x + 12, top + t, black);
        renderer.drawLine(x + 12, top + t, x + 21, top + 5 + t, black);
      }
    }
  } else if (level <= 5) {
    const int bars = level - 3;
    const int left = x + 12 - (bars * 7 - 2) / 2;
    for (int i = 0; i < bars; ++i) renderer.fillRect(left + i * 7, y + 3, 5, 18, black);
  } else if (level == 6) {
    for (int row = -10; row <= 10; ++row) {
      const int half = 10 - std::abs(row);
      renderer.fillRect(x + 12 - half, y + 12 + row, half * 2 + 1, 1, black);
    }
    for (int row = -4; row <= 4; ++row) {
      const int half = 4 - std::abs(row);
      renderer.fillRect(x + 12 - half, y + 12 + row, half * 2 + 1, 1, !black);
    }
  } else {
    for (int row = 0; row < 22; ++row) {
      const int inset = row < 6 ? 6 - row : (row > 15 ? row - 15 : 0);
      renderer.fillRect(x + 2 + inset, y + 1 + row, 21 - inset * 2, 1, black);
    }
    for (int t = 0; t < 2; ++t) {
      renderer.drawLine(x + 7, y + 9 + t, x + 12, y + 14 + t, !black);
      renderer.drawLine(x + 12, y + 14 + t, x + 17, y + 9 + t, !black);
    }
  }
}

// ---- SD artwork ----

// Greys become an ordered dot pattern instead of solid black. Larger images are
// shrunk to fit, smaller ones are centred.
inline bool drawDitheredBmp(const GfxRenderer& renderer, const char* path, const int x, const int y, const int w,
                            const int h) {
  if (!Storage.exists(path)) return false;
  HalFile file;
  if (!Storage.openFileForRead("HALO", path, file)) return false;
  Bitmap bmp(file);
  if (bmp.parseHeaders() != BmpReaderError::Ok) return false;
  const int sw = bmp.getWidth(), sh = bmp.getHeight();
  if (sw <= 0 || sh <= 0 || sw > 1600 || sh > 1600) return false;
  std::unique_ptr<uint8_t[]> gray(new (std::nothrow) uint8_t[sw]);
  std::unique_ptr<uint8_t[]> raw(new (std::nothrow) uint8_t[bmp.getRowBytes()]);
  if (!gray || !raw) return false;

  const float scale = std::min(1.0f, std::min(static_cast<float>(w) / sw, static_cast<float>(h) / sh));
  const int dw = std::max(1, static_cast<int>(sw * scale)), dh = std::max(1, static_cast<int>(sh * scale));
  const int ox = x + (w - dw) / 2, oy = y + (h - dh) / 2;
  static constexpr uint8_t BAYER[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
  for (int row = 0; row < dh; ++row) {
    const int srcY = std::min(sh - 1, static_cast<int>(row / scale));
    if (bmp.readRowGray(srcY, gray.get(), raw.get()) != BmpReaderError::Ok) return row > 0;
    const int py = oy + row;
    for (int col = 0; col < dw; ++col) {
      const int v = gray[std::min(sw - 1, static_cast<int>(col / scale))];
      const int px = ox + col;
      renderer.drawPixel(px, py, v < BAYER[py & 3][px & 3] * 16 + 8);
    }
  }
  renderer.preserveImagePolarity(ox, oy, dw, dh);
  return true;
}

}  // namespace x4halo

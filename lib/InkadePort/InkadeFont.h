#pragma once
// Text for the emulator's own screens, drawn straight into the panel buffer.
// Faces are baked from DejaVu Sans Bold by tools_local/emu/genfont.py.
#include <stdint.h>
#include <string.h>

#include "InkadeFontData.h"

namespace InkadeFont {

struct Face {
  const uint8_t* bits;
  const InkadeFontData::Glyph* glyphs;
  int ascent, line;
};
inline const Face& title() {
  static const Face f = {InkadeFontData::TITLE_BITS, InkadeFontData::TITLE_GLYPHS, InkadeFontData::TITLE_ASCENT,
                         InkadeFontData::TITLE_LINE};
  return f;
}
inline const Face& body() {
  static const Face f = {InkadeFontData::BODY_BITS, InkadeFontData::BODY_GLYPHS, InkadeFontData::BODY_ASCENT,
                         InkadeFontData::BODY_LINE};
  return f;
}
inline const Face& small() {
  static const Face f = {InkadeFontData::SMALL_BITS, InkadeFontData::SMALL_GLYPHS, InkadeFontData::SMALL_ASCENT,
                         InkadeFontData::SMALL_LINE};
  return f;
}

inline const InkadeFontData::Glyph* glyphFor(const Face& f, char c) {
  const int code = static_cast<unsigned char>(c);
  if (code < InkadeFontData::FIRST || code > InkadeFontData::LAST) return &f.glyphs['?' - InkadeFontData::FIRST];
  return &f.glyphs[code - InkadeFontData::FIRST];
}

inline int width(const Face& f, const char* text) {
  int w = 0;
  for (; *text; ++text) w += glyphFor(f, *text)->advance;
  return w;
}

// Longest prefix of `text` that fits `maxWidth`, with "..." when it was cut.
// Writes into `out` (size >= 2).
inline void fit(const Face& f, const char* text, int maxWidth, char* out, size_t outSize) {
  if (width(f, text) <= maxWidth) {
    strncpy(out, text, outSize - 1);
    out[outSize - 1] = '\0';
    return;
  }
  const int dots = 3 * glyphFor(f, '.')->advance;
  size_t n = 0;
  int w = 0;
  while (text[n] && n + 4 < outSize) {
    const int a = glyphFor(f, text[n])->advance;
    if (w + a + dots > maxWidth) break;
    out[n] = text[n];
    w += a;
    ++n;
  }
  out[n] = '\0';
  strncat(out, "...", outSize - strlen(out) - 1);
}

// Draws `text` with its left edge at x and its baseline at y. px(x, y) blackens a pixel.
template <typename Px>
void draw(Px px, const Face& f, const char* text, int x, int baseline) {
  for (; *text; ++text) {
    const auto* g = glyphFor(f, *text);
    const uint8_t* row = f.bits + g->offset;
    const int stride = (g->w + 7) / 8;
    for (int r = 0; r < g->h; ++r, row += stride)
      for (int c = 0; c < g->w; ++c)
        if (row[c >> 3] & (0x80 >> (c & 7))) px(x + g->dx + c, baseline + g->dy + r);
    x += g->advance;
  }
}

template <typename Px>
void drawCentered(Px px, const Face& f, const char* text, int centerX, int baseline) {
  draw(px, f, text, centerX - width(f, text) / 2, baseline);
}

}  // namespace InkadeFont

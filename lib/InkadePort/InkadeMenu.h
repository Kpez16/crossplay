#pragma once
// The pause menu: layout, hit testing and drawing, as pure functions of a View.
// Same screen as InkDeck's pause / saves page (Resume, Auto resume + three slots,
// Save & exit, Restart, confirmations), with one more way out: back to the ROM
// list or all the way to CrossPlay. Canvas coordinates are InkDeck's portrait
// 524 x 944; the drawing callback is told native panel pixels.
#include <stdint.h>
#include <string.h>

#include "InkadeFont.h"
#include "LilygoLayout.h"

namespace InkadeMenu {

enum class Page : uint8_t { Main, Confirm };
enum class Confirm : uint8_t { None, ReplaceSlot, LoadSlot, Restart };
enum class Action : uint8_t {
  None,
  Back,  // the top bar, or the Back button: resume, or cancel a confirmation
  Resume,
  SaveSlot,   // slot in `slot` (1..3)
  LoadSlot,   // slot in `slot` (0..3)
  SaveToList, // save and leave to the ROM list
  SaveToShelf,
  Restart,
  ConfirmYes,
  ConfirmNo
};

struct View {
  Page page = Page::Main;
  Confirm confirm = Confirm::None;
  uint8_t slot = 0;
  bool saved[4] = {false, false, false, false};  // slot 0 is the automatic resume
  bool canSave = true;                            // false after a core fault
  char name[64] = "";                             // the game, for the subtitle
  char message[64] = "";                          // result of the last action
};

constexpr int LEFT = 20, WIDTH = 484;
constexpr int TOP_BAR = 60;
constexpr int RESUME_Y = 146, RESUME_H = 64;
constexpr int SLOT_Y = 232, SLOT_STEP = 78, SLOT_H = 62;
constexpr int SAVE_X = 250, LOAD_X = 372, SLOT_BUTTON_W = 112;
constexpr int LIST_Y = 552, SHELF_Y = 628, RESTART_Y = 704, ROW_H = 62;
constexpr int MESSAGE_BASE = 812, NOTE_BASE = 856;
constexpr int CONFIRM_TEXT_BASE = 300, CONFIRM_NOTE_BASE = 344;
constexpr int CONFIRM_Y = 460, CONFIRM_H = 80, CONFIRM_W = 232, CONFIRM_RIGHT_X = 272;

inline bool inside(int x, int y, int l, int t, int w, int h) { return x >= l && y >= t && x < l + w && y < t + h; }

// What a tap at canvas (x, y) means. For slot actions `slot` is filled in.
inline Action hit(const View& v, int x, int y, uint8_t& slot) {
  if (y < TOP_BAR) return Action::Back;
  if (v.page == Page::Confirm) {
    if (inside(x, y, LEFT, CONFIRM_Y, CONFIRM_W, CONFIRM_H)) return Action::ConfirmNo;
    if (inside(x, y, CONFIRM_RIGHT_X, CONFIRM_Y, CONFIRM_W, CONFIRM_H)) return Action::ConfirmYes;
    return Action::None;
  }
  if (inside(x, y, LEFT, RESUME_Y, WIDTH, RESUME_H)) return Action::Resume;
  if (y >= SLOT_Y && y < SLOT_Y + 4 * SLOT_STEP && (y - SLOT_Y) % SLOT_STEP < SLOT_H) {
    const uint8_t i = static_cast<uint8_t>((y - SLOT_Y) / SLOT_STEP);
    if (x >= LOAD_X && x < LOAD_X + SLOT_BUTTON_W && v.saved[i]) {
      slot = i;
      return Action::LoadSlot;
    }
    if (i && x >= SAVE_X && x < SAVE_X + SLOT_BUTTON_W && v.canSave) {
      slot = i;
      return Action::SaveSlot;
    }
    return Action::None;
  }
  if (inside(x, y, LEFT, LIST_Y, WIDTH, ROW_H)) return Action::SaveToList;
  if (inside(x, y, LEFT, SHELF_Y, WIDTH, ROW_H)) return Action::SaveToShelf;
  if (inside(x, y, LEFT, RESTART_Y, WIDTH, ROW_H)) return Action::Restart;
  return Action::None;
}

// Black pixels of the whole screen. px(nativeX, nativeY).
template <typename Plot>
void draw(Plot plot, const View& v) {
  auto px = [&](int x, int y) {
    const int nx = y + LilygoLayout::INSET, ny = LilygoLayout::PANEL_H - 1 - (x + LilygoLayout::INSET);
    if (static_cast<unsigned>(nx) >= static_cast<unsigned>(LilygoLayout::PANEL_W) ||
        static_cast<unsigned>(ny) >= static_cast<unsigned>(LilygoLayout::PANEL_H))
      return;
    plot(nx, ny);
  };
  auto circleIn = [](int x, int y, int cx, int cy, int r) { return (x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r; };
  auto roundIn = [&](int x, int y, int l, int t, int w, int h, int r) {
    if (x < l || x >= l + w || y < t || y >= t + h) return false;
    const int cx = x < l + r ? l + r : x >= l + w - r ? l + w - r - 1 : x;
    const int cy = y < t + r ? t + r : y >= t + h - r ? t + h - r - 1 : y;
    return circleIn(x, y, cx, cy, r);
  };
  // A rounded outline two pixels thick.
  auto button = [&](int l, int t, int w, int h) {
    for (int y = t; y < t + h; ++y)
      for (int x = l; x < l + w; ++x)
        if (roundIn(x, y, l, t, w, h, 10) && !roundIn(x, y, l + 2, t + 2, w - 4, h - 4, 8)) px(x, y);
  };
  auto labelButton = [&](int l, int t, int w, int h, const char* text) {
    button(l, t, w, h);
    const auto& f = InkadeFont::body();
    InkadeFont::drawCentered(px, f, text, l + w / 2, t + (h + f.ascent) / 2 - 3);
  };
  auto leftButton = [&](int l, int t, int w, int h, const char* text) {
    button(l, t, w, h);
    const auto& f = InkadeFont::body();
    InkadeFont::draw(px, f, text, l + 18, t + (h + f.ascent) / 2 - 3);
  };

  InkadeFont::draw(px, InkadeFont::small(), "< Back to game", LEFT, 38);
  for (int x = LEFT; x < LEFT + WIDTH; ++x) px(x, TOP_BAR - 6);

  if (v.page == Page::Confirm) {
    const char* line1 = v.confirm == Confirm::ReplaceSlot ? "Replace this save slot?"
                        : v.confirm == Confirm::LoadSlot  ? "Load this save state?"
                                                          : "Restart from the title screen?";
    const char* line2 = v.confirm == Confirm::LoadSlot  ? "Unsaved play will be discarded."
                        : v.confirm == Confirm::Restart ? "Existing slots are kept."
                                                        : "The old slot will be replaced.";
    InkadeFont::draw(px, InkadeFont::body(), line1, LEFT, CONFIRM_TEXT_BASE);
    InkadeFont::draw(px, InkadeFont::small(), line2, LEFT, CONFIRM_NOTE_BASE);
    labelButton(LEFT, CONFIRM_Y, CONFIRM_W, CONFIRM_H, "Cancel");
    labelButton(CONFIRM_RIGHT_X, CONFIRM_Y, CONFIRM_W, CONFIRM_H, "Confirm");
    return;
  }

  InkadeFont::draw(px, InkadeFont::title(), "Game paused", LEFT, 104);
  char name[64];
  InkadeFont::fit(InkadeFont::small(), v.name, WIDTH, name, sizeof(name));
  InkadeFont::draw(px, InkadeFont::small(), name, LEFT, 132);

  labelButton(LEFT, RESUME_Y, WIDTH, RESUME_H, "Resume game");
  for (int i = 0; i < 4; ++i) {
    const int y = SLOT_Y + i * SLOT_STEP;
    char label[16];
    if (i == 0) strcpy(label, "Auto resume");
    else { strcpy(label, "Slot "); label[5] = static_cast<char>('0' + i); label[6] = '\0'; }
    InkadeFont::draw(px, InkadeFont::body(), label, LEFT + 4, y + 26);
    InkadeFont::draw(px, InkadeFont::small(), v.saved[i] ? "Saved" : "Empty", LEFT + 4, y + 52);
    if (i && v.canSave) labelButton(SAVE_X, y, SLOT_BUTTON_W, SLOT_H, "Save");
    if (v.saved[i]) labelButton(LOAD_X, y, SLOT_BUTTON_W, SLOT_H, "Load");
  }
  leftButton(LEFT, LIST_Y, WIDTH, ROW_H, "Save & back to ROM list");
  leftButton(LEFT, SHELF_Y, WIDTH, ROW_H, "Save & exit to CrossPlay");
  leftButton(LEFT, RESTART_Y, WIDTH, ROW_H, "Restart game");
  InkadeFont::draw(px, InkadeFont::body(), v.message, LEFT, MESSAGE_BASE);
  InkadeFont::draw(px, InkadeFont::small(), "Auto resume saves when you leave the game.", LEFT, NOTE_BASE);
}

}  // namespace InkadeMenu

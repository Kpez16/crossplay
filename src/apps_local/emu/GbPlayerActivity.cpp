#include "GbPlayerActivity.h"

#include <Arduino.h>
#include <HalGPIO.h>
#include <HalStorage.h>
#include <Logging.h>
#include <Memory.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

#include "../../components/UITheme.h"
#include "fontIds.h"

#if FREEINK_DEVICE_LILYGO
#include <FastEPD.h>

#include "GameCore.h"
#include "GameFrameTiming.h"
#include "GameViewport.h"
#include "InkadeControls.h"
#include "InkadeMenu.h"

// Defined in freeink-sdk LgfxEpdDriver.cpp.
namespace freeink {
bool lgfxEpdSuspend();
bool lgfxEpdResume();
}  // namespace freeink
#endif

#if FREEINK_DEVICE_LILYGO
namespace {
// Portrait, the way InkDeck holds the board by default. If the picture comes up
// upside down on a device held the CrossPlay way, this is the one number to flip
// (1 <-> 3).
constexpr uint8_t kRotation = 3;
constexpr int kInset = 8;  // LilygoLayout::INSET: the canvas sits inside the bezel
constexpr size_t kMaxRomBytes = 4U * 1024U * 1024U;
constexpr uint32_t kEmuStack = 5120;

// Main thread -> scan task: what to put on the panel next.
constexpr uint8_t kCmdMenuOpen = 1;   // leave video, draw the menu (slow clear)
constexpr uint8_t kCmdMenuPaint = 2;  // redraw the menu after a change
constexpr uint8_t kCmdResume = 3;     // redraw pad and picture, restart the scan

// Internal RAM if there is a block for it, PSRAM otherwise. CrossPlay itself holds
// most of the internal heap (see the memory notes in docs), so this is a ranking of
// who gets the little that is left, not a promise.
uint8_t* allocInternalFirst(size_t bytes, const char* what) {
  auto* p = static_cast<uint8_t*>(heap_caps_calloc(1, bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  const bool internal = p != nullptr;
  if (!p) p = static_cast<uint8_t*>(heap_caps_calloc(1, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  LOG_INF("GBSPIKE", "%-14s %6u bytes in %s", what, unsigned(bytes), p ? (internal ? "internal" : "PSRAM") : "NO MEMORY");
  return p;
}
uint8_t* allocPsramFirst(size_t bytes, const char* what) {
  auto* p = static_cast<uint8_t*>(heap_caps_calloc(1, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  const bool psram = p != nullptr;
  if (!p) p = static_cast<uint8_t*>(heap_caps_calloc(1, bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  LOG_INF("GBSPIKE", "%-14s %6u bytes in %s", what, unsigned(bytes), p ? (psram ? "PSRAM" : "internal") : "NO MEMORY");
  return p;
}
void logHeap(const char* where) {
  LOG_INF("GBSPIKE", "%s: internal free %u, largest block %u; PSRAM free %u", where,
          unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
          unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
          unsigned(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
}

// ---- Save files. Same names as InkDeck's, so its saves load here and ours there:
//   <rom>.inkdeck.sav          cartridge RAM            (+ .rtc for clock carts)
//   <rom>.inkdeck.sav.state0   automatic resume;  .state1 .. .state3  manual slots
// Every write goes to .tmp first; the previous good copy is kept as .bak.

bool existsEither(const std::string& path) {
  return Storage.exists(path.c_str()) || Storage.exists((path + ".bak").c_str());
}

bool writeAtomic(const std::string& path, const void* data, size_t bytes) {
  const std::string tmp = path + ".tmp", bak = path + ".bak";
  HalFile f;
  if (!Storage.openFileForWrite("GBSAVE", tmp, f)) return false;
  const auto* p = static_cast<const uint8_t*>(data);
  for (size_t off = 0; off < bytes;) {
    const size_t n = std::min<size_t>(4096, bytes - off);
    if (f.write(p + off, n) != n) {
      f.close();
      Storage.remove(tmp.c_str());
      return false;
    }
    off += n;
  }
  f.flush();
  f.close();
  if (Storage.exists(path.c_str())) {
    if (Storage.exists(bak.c_str())) Storage.remove(bak.c_str());
    if (!Storage.rename(path.c_str(), bak.c_str())) return false;
  }
  return Storage.rename(tmp.c_str(), path.c_str());
}

// 1: read it all; 0: no such file; -1: there, but unreadable or the wrong size.
int readExact(const std::string& path, void* out, size_t bytes) {
  std::string use = path;
  if (!Storage.exists(use.c_str())) use += ".bak";
  if (!Storage.exists(use.c_str())) return 0;
  HalFile f;
  if (!Storage.openFileForRead("GBSAVE", use, f)) return -1;
  if (f.size() != bytes) {
    f.close();
    return -1;
  }
  auto* p = static_cast<uint8_t*>(out);
  size_t got = 0;
  while (got < bytes) {
    const int n = f.read(p + got, std::min<size_t>(4096, bytes - got));
    if (n <= 0) break;
    got += n;
  }
  f.close();
  return got == bytes ? 1 : -1;
}

void saveMessage(char* out, size_t size, bool ok, unsigned slot) {
  if (ok) snprintf(out, size, "Saved to slot %u", slot);
  else snprintf(out, size, "Save failed; check SD card");
}

std::string statePath(const std::string& base, unsigned slot) { return base + ".state" + char('0' + slot); }
}  // namespace

// Everything the two tasks share. Lives on the heap for the length of one game.
//
// The two packed-frame slots: the scan task shows `cur`; the emulator task only
// ever writes the other one, then publishes it as `latest`. The scan task adopts
// `latest` between scans. A frame the scanner never adopted is withdrawn and
// overwritten (dropped), so the game keeps its own speed however slow the panel is,
// and a slot is never written while it is being scanned.
struct GbPlayerActivity::PlayState {
  uint8_t* rom = nullptr;
  uint8_t* history = nullptr;
  uint8_t* slot[2] = {nullptr, nullptr};
  uint8_t* work = nullptr;
  bool coreOpen = false;

  uint8_t* history2 = nullptr;  // rows >= historySplit, when no single internal block fits
  int historySplit = 0;

  SemaphoreHandle_t mtx = nullptr;
  SemaphoreHandle_t go = nullptr;     // released by prepare(): scan task may start
  SemaphoreHandle_t emuGo = nullptr;  // released by the scan task: emulator may start
  std::atomic<bool> prepareOk{false};
  int cur = 0;
  int latest = -1;
  TaskHandle_t emuHandle = nullptr;

  std::atomic<bool> emuDone{false};
  std::atomic<bool> emuFailed{false};
  std::atomic<uint32_t> emuFrames{0};
  std::atomic<uint32_t> emuUs{0};
  std::atomic<uint32_t> packUs{0};
  std::atomic<uint32_t> emuStackLeft{0};
  char error[96] = "";

  // Pause protocol. The emulator parks when pauseReq is set (and says so in
  // emuParked); the main thread then owns the core. The main thread asks the scan
  // task to paint with panelCmd and waits for panelAck to reach ackWanted.
  std::atomic<bool> pauseReq{false};
  std::atomic<bool> emuParked{false};
  std::atomic<uint8_t> panelCmd{0};
  std::atomic<uint32_t> panelAck{0};
  uint32_t ackWanted = 0;  // main thread only
  InkadeMenu::View view;   // main thread writes it only while the scan task is idle

  std::string saveBase;  // "<rom>.inkdeck.sav"
  bool resumeFromState = false;
};
#else
struct GbPlayerActivity::PlayState {};
#endif

void GbPlayerActivity::onEnter() {
  Activity::onEnter();
  stage = Stage::Launch;
  mode = Mode::Run;
  launchPageShown = false;
  leaveToShelf = false;
  stopRequested = false;
  taskFinished = false;
  prevAny = prevInBar = prevInWindow = true;
  report[0] = '\0';
  requestUpdate();
}

void GbPlayerActivity::onExit() {
  // Never leave a task running over a destroyed activity.
#if FREEINK_DEVICE_LILYGO
  if (ps && stage == Stage::Playing && !taskFinished) autosaveBeforeLeaving();
#endif
  if (ps && stage == Stage::Playing) {
    stopRequested = true;
    for (int i = 0; i < 400 && !taskFinished; ++i) delay(20);
  }
  releaseAll();
  Activity::onExit();
}

#if FREEINK_DEVICE_LILYGO

void GbPlayerActivity::releaseAll() {
  if (!ps) return;
  if (ps->coreOpen) inkGameClose();
  free(ps->history);
  free(ps->history2);
  free(ps->slot[0]);
  free(ps->slot[1]);
  free(ps->work);
  free(ps->rom);
  if (ps->mtx) vSemaphoreDelete(ps->mtx);
  if (ps->go) vSemaphoreDelete(ps->go);
  if (ps->emuGo) vSemaphoreDelete(ps->emuGo);
  delete ps;
  ps = nullptr;
}

// Main thread. Everything that needs internal RAM is asked for here, first, before
// the tasks' stacks and the core's own tables fragment what is left.
bool GbPlayerActivity::prepare() {
  using namespace GameViewport;
  report[0] = '\0';  // ps and the two tasks already exist; see loop()

  logHeap("start (stacks already taken)");
  // The video history is the hot buffer: the scan reads and writes all of it every
  // frame. It wants internal RAM, but no single internal block is big enough
  // (largest ~31 KB, history 34.5 KB), so it is allocated in up to two parts: as
  // many rows as the biggest block holds, then the rest wherever it fits.
  const int groups = W / SCALE;          // rect.h / rowRepeat source rows
  const size_t rowState = H / 2;         // rect.w / 2 state bytes per source row
  size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  int firstGroups = largest > 1024 ? int((largest - 1024) / rowState) : 0;
  if (firstGroups > groups) firstGroups = groups;
  if (firstGroups < 1) firstGroups = 1;
  ps->history = allocInternalFirst(size_t(firstGroups) * rowState, "history part A");
  if (firstGroups < groups) {
    ps->history2 = allocInternalFirst(size_t(groups - firstGroups) * rowState, "history part B");
    ps->historySplit = firstGroups;
  }
  // The sequentially-read packed frames and the work frame go to PSRAM.
  ps->slot[0] = allocPsramFirst(PACKED_BYTES, "packed slot 0");
  ps->slot[1] = allocPsramFirst(PACKED_BYTES, "packed slot 1");
  ps->work = allocPsramFirst(SOURCE_W * SOURCE_H, "work frame");
  if (!ps->history || (firstGroups < groups && !ps->history2) || !ps->slot[0] || !ps->slot[1] || !ps->work) {
    snprintf(report, sizeof(report), "Not enough memory for the frame buffers.");
    return false;
  }

  HalFile f;
  if (!Storage.openFileForRead("GBSPIKE", romPath, f)) {
    snprintf(report, sizeof(report), "Cannot open %s.", romPath.c_str());
    return false;
  }
  const size_t bytes = f.size();
  if (bytes < 32768 || bytes > kMaxRomBytes) {
    snprintf(report, sizeof(report), "ROM size %u is outside 32 KB..4 MB.", unsigned(bytes));
    f.close();
    return false;
  }
  ps->rom = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!ps->rom) {
    snprintf(report, sizeof(report), "Not enough PSRAM for the ROM.");
    f.close();
    return false;
  }
  size_t got = 0;
  while (got < bytes) {
    const int n = f.read(ps->rom + got, std::min<size_t>(4096, bytes - got));
    if (n <= 0) break;
    got += n;
  }
  f.close();
  if (got != bytes) {
    snprintf(report, sizeof(report), "Short read from the SD card.");
    return false;
  }
  if (!inkGameOpen(ps->rom, bytes)) {
    snprintf(report, sizeof(report), "Core refused the ROM: %s", inkGameError());
    return false;
  }
  ps->coreOpen = true;
  logHeap("core open");

  // Cartridge RAM and clock, then whether an automatic resume is waiting. A save
  // file that is there but does not fit this cartridge is never overwritten.
  ps->saveBase = romPath + ".inkdeck.sav";
  size_t ramSize = 0;
  uint8_t* ram = inkGameRam(&ramSize);
  if (ram && ramSize && readExact(ps->saveBase, ram, ramSize) < 0) {
    snprintf(report, sizeof(report), "Invalid save file; left untouched.");
    return false;
  }
  if (inkGameHasRtc()) {
    uint8_t clock[INK_RTC_STATE_BYTES];
    const int r = readExact(ps->saveBase + ".rtc", clock, sizeof(clock));
    if (r < 0 || (r > 0 && !inkGameRtcImport(clock))) {
      snprintf(report, sizeof(report), "Invalid clock save; left untouched.");
      return false;
    }
  }
  inkGameSaved();
  ps->resumeFromState = existsEither(statePath(ps->saveBase, 0));

  // The pause screen's subtitle: the file name without folder and extension.
  const auto slash = romPath.find_last_of('/');
  std::string name = slash == std::string::npos ? romPath : romPath.substr(slash + 1);
  const auto dot = name.find_last_of('.');
  if (dot != std::string::npos) name.resize(dot);
  snprintf(ps->view.name, sizeof(ps->view.name), "%s", name.c_str());
  return true;
}

void GbPlayerActivity::scanEntry(void* self) {
  auto* a = static_cast<GbPlayerActivity*>(self);
  a->scanTask();
  a->taskFinished = true;
  vTaskDelete(nullptr);
}

void GbPlayerActivity::emuEntry(void* self) {
  auto* a = static_cast<GbPlayerActivity*>(self);
  a->emuTask();
  vTaskDelete(nullptr);
}

// Core 0. Real-time producer: one core frame every 16.743 ms, packed into the slot
// the scanner is not showing.
void GbPlayerActivity::emuTask() {
  PlayState& s = *ps;
  xSemaphoreTake(s.emuGo, portMAX_DELAY);  // the scan task has cleaned the screen
  int64_t next = esp_timer_get_time();
  while (!stopRequested) {
    if (s.pauseReq) {
      // Parked: between frames, so the main thread may use the core.
      s.emuParked = true;
      while (s.pauseReq && !stopRequested) vTaskDelay(pdMS_TO_TICKS(5));
      s.emuParked = false;
      next = esp_timer_get_time();
      continue;
    }
    const int64_t t0 = esp_timer_get_time();
    if (!inkGameFrame(padMask.load(), s.work)) {
      snprintf(s.error, sizeof(s.error), "Core stopped: %s", inkGameError());
      s.emuFailed = true;
      break;
    }
    const int64_t t1 = esp_timer_get_time();

    int p;
    xSemaphoreTake(s.mtx, portMAX_DELAY);
    p = 1 - s.cur;
    if (s.latest == p) s.latest = -1;  // withdraw a frame the scanner never took
    xSemaphoreGive(s.mtx);
    GameViewport::pack(s.slot[p], s.work, kRotation);
    const int64_t t2 = esp_timer_get_time();
    xSemaphoreTake(s.mtx, portMAX_DELAY);
    s.latest = p;
    xSemaphoreGive(s.mtx);

    s.emuUs += uint32_t(t1 - t0);
    s.packUs += uint32_t(t2 - t1);
    ++s.emuFrames;

    next += GameFrameTiming::PERIOD_US;
    const int64_t now = esp_timer_get_time();
    const int64_t remaining = next - now;
    if (remaining < -100000) {
      next = now;  // far behind: rebase instead of replaying
      vTaskDelay(1);
    } else if (remaining > 1000) {
      vTaskDelay(pdMS_TO_TICKS(remaining / 1000));
    } else {
      vTaskDelay(1);
    }
  }
  s.emuStackLeft = uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t);
  s.emuDone = true;
}

// Core 1. Owns the panel from handoff to handback.
void GbPlayerActivity::scanTask() {
  using namespace GameViewport;
  PlayState& s = *ps;
  FASTEPD* panel = nullptr;
  bool suspended = false;

  auto fail = [&](const char* why) { snprintf(report, sizeof(report), "%s", why); };

  xSemaphoreTake(s.go, portMAX_DELAY);  // prepare() is done (or has failed)
  if (!s.prepareOk || stopRequested) goto done;

  if (!freeink::lgfxEpdSuspend()) {
    fail("Could not release the panel from CrossPlay.");
    goto done;
  }
  suspended = true;
  panel = new (std::nothrow) FASTEPD();
  if (!panel) {
    fail("Out of memory for FastEPD.");
    goto done;
  }
  {
    int rc = panel->initPanel(BB_PANEL_EPDIY_V7, 20000000);
    if (rc == BBEP_SUCCESS) rc = panel->setPanelSize(960, 540);
    if (rc == BBEP_SUCCESS) rc = panel->setMode(BB_MODE_1BPP);
    if (rc != BBEP_SUCCESS) {
      snprintf(report, sizeof(report), "FastEPD init failed rc=%d", rc);
      goto done;
    }
    panel->setVideoPulses(6, false);
    panel->setVideoScanTail(false);
    panel->setPasses(4);
    panel->setVideoHistoryTail(s.history2, s.historySplit);

    const BB_RECT rect = {nativeX(kRotation) + kInset, nativeY(kRotation) + kInset, H, W};

    // What goes on the panel: the pad with the picture in its window, or the menu.
    auto plot = [&](int x, int y) { panel->drawPixel(x, y, BBEP_BLACK); };
    auto blit = [&](const uint8_t* packed) {
      uint8_t* buf = panel->currentBuffer();
      for (int row = 0; row < SOURCE_W; ++row)
        for (int rep = 0; rep < SCALE; ++rep)
          memcpy(buf + (rect.y + row * SCALE + rep) * (960 / 8) + rect.x / 8, packed + row * ROW_BYTES, ROW_BYTES);
    };
    auto paintGame = [&](int clearMode) {
      panel->fillScreen(BBEP_WHITE);
      InkadeControls::draw(plot);
      blit(s.slot[s.cur]);
      panel->fullUpdate(clearMode, true);
    };
    auto paintMenu = [&](int clearMode) {
      panel->fillScreen(BBEP_WHITE);
      InkadeMenu::draw(plot, s.view);
      panel->fullUpdate(clearMode, false);  // power the panel down while the menu waits
    };

    // Automatic resume, if there is one; otherwise warm the game up here, before the
    // emulator task exists, so the first picture is the title screen and not the
    // black power-on frame.
    bool resumed = false;
    if (s.resumeFromState) {
      resumed = loadStateSlot(0);
      LOG_INF("GBSPIKE", resumed ? "resumed from the automatic save" : "automatic save unusable; starting fresh");
      if (!resumed && !inkGameRestart()) {
        snprintf(report, sizeof(report), "Core stopped: %s", inkGameError());
        goto done;
      }
    }
    if (resumed) {
      inkGameImage(s.work);
    } else {
      for (int i = 0; i < 6; ++i) {
        if (!inkGameFrame(0, s.work)) {
          snprintf(report, sizeof(report), "Core stopped: %s", inkGameError());
          goto done;
        }
      }
    }
    pack(s.slot[0], s.work, kRotation);
    s.cur = 0;

    // Clean start: white screen, then the pad and the first frame, both with the
    // slow waveform.
    panel->fillScreen(BBEP_WHITE);
    panel->fullUpdate(CLEAR_SLOW, true);
    paintGame(CLEAR_SLOW);

    // Now the real-time producer (its task already exists, waiting).
    xSemaphoreGive(s.emuGo);

    bool reset = true;
    bool inMenu = false;
    uint32_t scans = 0, repeats = 0;
    uint32_t scanUsTotal = 0;
    uint32_t lastEmuFrames = 0, lastEmuUs = 0, lastPackUs = 0;
    int64_t started = esp_timer_get_time();
    int64_t lastLog = started;
    int scanRc = BBEP_SUCCESS;
    while (!stopRequested && !s.emuFailed) {
      // Orders from the main thread (the pause menu).
      const uint8_t cmd = s.panelCmd.exchange(0);
      if (cmd) {
        if (cmd == kCmdMenuOpen) {
          panel->videoNeutral();
          paintMenu(CLEAR_SLOW);
          inMenu = true;
        } else if (cmd == kCmdMenuPaint) {
          paintMenu(CLEAR_FAST);
        } else if (cmd == kCmdResume) {
          paintGame(CLEAR_SLOW);
          inMenu = false;
          reset = true;
        }
        s.panelAck.fetch_add(1);
        continue;
      }
      if (inMenu) {  // no scanning while the menu is up
        vTaskDelay(pdMS_TO_TICKS(10));
        continue;
      }

      bool fresh = false;
      xSemaphoreTake(s.mtx, portMAX_DELAY);
      if (s.latest >= 0 && s.latest != s.cur) {
        s.cur = s.latest;
        s.latest = -1;
        fresh = true;
      }
      const int showing = s.cur;
      xSemaphoreGive(s.mtx);
      if (!fresh) ++repeats;

      if (cleanRequested.exchange(false)) {
        // InkDeck's manual clean: blit the picture on screen into the panel's own
        // buffer, drive the slow clearing waveform over the game rectangle only
        // (the pad is untouched), then restart the scan from a reset history.
        LOG_INF("GBSPIKE", "clean redraw requested");
        blit(s.slot[showing]);
        panel->fullUpdate(CLEAR_SLOW, true, const_cast<BB_RECT*>(&rect));
        reset = true;
      }
      const int64_t t0 = esp_timer_get_time();
      scanRc = panel->videoScan(rect, s.slot[showing], s.history, reset, SCALE);
      reset = false;
      const int64_t t1 = esp_timer_get_time();
      scanUsTotal += uint32_t(t1 - t0);
      ++scans;
      if (scanRc != BBEP_SUCCESS) {
        snprintf(report, sizeof(report), "videoScan failed rc=%d after %u scans", scanRc, unsigned(scans));
        break;
      }
      if (t1 - lastLog >= 5000000) {
        const double secs = (t1 - lastLog) / 1e6;
        const uint32_t ef = s.emuFrames, eu = s.emuUs, pu = s.packUs;
        const uint32_t df = ef - lastEmuFrames;
        LOG_INF("GBSPIKE", "scans %.1f/s (%.0f%% repeats), scan %.2f ms | emu %.1f fps, core %.2f ms, pack %.2f ms",
                scans / secs, scans ? 100.0 * repeats / scans : 0.0, scans ? scanUsTotal / (1000.0 * scans) : 0.0,
                df / secs, df ? (eu - lastEmuUs) / (1000.0 * df) : 0.0, df ? (pu - lastPackUs) / (1000.0 * df) : 0.0);
        lastEmuFrames = ef;
        lastEmuUs = eu;
        lastPackUs = pu;
        scans = repeats = scanUsTotal = 0;
        lastLog = t1;
      }
      vTaskDelay(1);  // idle task and watchdog
    }
    const double total = (esp_timer_get_time() - started) / 1e6;
    if (s.emuFailed) {
      snprintf(report, sizeof(report), "%s", s.error);
    } else if (scanRc == BBEP_SUCCESS && report[0] == '\0') {
      // A clean run leaves `report` empty: loop() returns to the ROM list on that.
      LOG_INF("GBSPIKE", "Played %.1f s: %u emulator frames (%.1f fps).", total, unsigned(s.emuFrames.load()),
              s.emuFrames.load() / total);
    }
  }

done:
  // The producer must be gone before the core is closed. It may still be waiting for
  // its start signal, so release that too.
  stopRequested = true;
  xSemaphoreGive(s.emuGo);
  for (int i = 0; i < 100 && !s.emuDone; ++i) vTaskDelay(pdMS_TO_TICKS(10));
  if (panel) panel->setVideoHistoryTail(nullptr, 0);
  if (panel) {
    panel->videoNeutral();
    panel->einkPower(0);
    panel->deInit();
    delete panel;
    panel = nullptr;
  }
  if (suspended && !freeink::lgfxEpdResume()) {
    char before[sizeof(report)];
    snprintf(before, sizeof(before), "%s", report);
    snprintf(report, sizeof(report), "%s (CrossPlay could not retake the panel)", before);
  }
  LOG_INF("GBSPIKE", "stack left: scan task %u bytes, emulator task %u bytes",
          unsigned(uxTaskGetStackHighWaterMark(nullptr) * sizeof(StackType_t)), unsigned(s.emuStackLeft.load()));
  if (report[0]) LOG_ERR("GBSPIKE", "%s", report);
}

// ---- Saves and states ------------------------------------------------------

bool GbPlayerActivity::saveSram() {
  size_t size = 0;
  uint8_t* ram = inkGameRam(&size);
  bool ok = true;
  if (ram && size && inkGameDirty()) {
    ok = writeAtomic(ps->saveBase, ram, size);
    if (ok) inkGameSaved();
  }
  if (ok && inkGameHasRtc()) {
    uint8_t clock[INK_RTC_STATE_BYTES];
    if (inkGameRtcExport(clock)) ok = writeAtomic(ps->saveBase + ".rtc", clock, sizeof(clock));
  }
  return ok;
}

bool GbPlayerActivity::saveStateSlot(unsigned slot) {
  if (!ps || slot > 3) return false;
  const size_t size = inkGameStateSize();
  auto* data = size ? static_cast<uint8_t*>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) : nullptr;
  bool ok = data && inkGameStateExport(data, size);
  if (ok) ok = writeAtomic(statePath(ps->saveBase, slot), data, size);
  free(data);
  LOG_INF("GBSPIKE", "state %u save: %s (%u bytes)", slot, ok ? "ok" : "FAILED", unsigned(size));
  return ok;
}

bool GbPlayerActivity::loadStateSlot(unsigned slot) {
  if (!ps || slot > 3) return false;
  const size_t size = inkGameStateSize();
  auto* data = size ? static_cast<uint8_t*>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) : nullptr;
  bool ok = data && readExact(statePath(ps->saveBase, slot), data, size) == 1 && inkGameStateImport(data, size);
  free(data);
  LOG_INF("GBSPIKE", "state %u load: %s", slot, ok ? "ok" : "FAILED");
  return ok;
}

// After a load or restart: put what the core now shows into the slot the scan task
// will paint from. Emulator parked, scan task idle.
void GbPlayerActivity::showCurrentImage() {
  inkGameImage(ps->work);
  xSemaphoreTake(ps->mtx, portMAX_DELAY);
  GameViewport::pack(ps->slot[ps->cur], ps->work, kRotation);
  ps->latest = -1;
  xSemaphoreGive(ps->mtx);
}

void GbPlayerActivity::refreshSlots() {
  for (unsigned i = 0; i < 4; ++i) ps->view.saved[i] = existsEither(statePath(ps->saveBase, i));
}

// Any way out that is not the menu (the Home gesture, say): park the emulator and
// write the same automatic resume the menu's exits do. Best effort and bounded.
void GbPlayerActivity::autosaveBeforeLeaving() {
  if (!ps || !ps->coreOpen || ps->saveBase.empty() || ps->emuFailed) return;
  ps->pauseReq = true;
  for (int i = 0; i < 30 && !ps->emuParked; ++i) delay(10);
  if (ps->emuParked) {
    saveStateSlot(0);
    saveSram();
  }
}

// ---- The pause protocol, main thread ---------------------------------------

GbPlayerActivity::TouchSample GbPlayerActivity::readTouch() {
  TouchSample t;
  float nx[4], ny[4];
  const int n = gpio.getTouchContacts(nx, ny, 4);
  for (int i = 0; i < n; ++i) {
    uint16_t x = 0, y = 0;
    if (!LilygoLayout::mapTouch(static_cast<uint16_t>(nx[i] * LilygoLayout::PANEL_W),
                                static_cast<uint16_t>(ny[i] * LilygoLayout::PANEL_H), kRotation, x, y))
      continue;
    if (!t.any) {
      t.any = true;
      t.x = x;
      t.y = y;
    }
    t.mask |= InkadeControls::buttonsAt(x, y);
    t.inBar |= InkadeControls::inTopBar(x, y);
    t.inWindow |= InkadeControls::inGameWindow(x, y);
  }
  t.pressEdge = t.any && !prevAny;
  t.barEdge = t.inBar && !prevInBar;
  t.windowEdge = t.inWindow && !prevInWindow;
  prevAny = t.any;
  prevInBar = t.inBar;
  prevInWindow = t.inWindow;
  return t;
}

void GbPlayerActivity::beginPause() {
  padMask = 0;
  ps->pauseReq = true;
  mode = Mode::PauseWait;
  modeSinceMs = millis();
}

// The emulator is parked: save the cartridge RAM, then bring the menu up.
void GbPlayerActivity::enterMenu() {
  const bool ramOk = saveSram();
  refreshSlots();
  ps->view.page = InkadeMenu::Page::Main;
  ps->view.confirm = InkadeMenu::Confirm::None;
  ps->view.canSave = true;
  snprintf(ps->view.message, sizeof(ps->view.message), "%s", ramOk ? "" : "Could not save game data; check SD card");
  ps->ackWanted = ps->panelAck.load() + 1;
  ps->panelCmd = kCmdMenuOpen;
  mode = Mode::Menu;
}

void GbPlayerActivity::repaintMenu() {
  ps->ackWanted = ps->panelAck.load() + 1;
  ps->panelCmd = kCmdMenuPaint;
}

void GbPlayerActivity::resumePlay() {
  padMask = 0;
  cleanRequested = false;
  ps->view.page = InkadeMenu::Page::Main;
  ps->view.message[0] = '\0';
  ps->ackWanted = ps->panelAck.load() + 1;
  ps->panelCmd = kCmdResume;
  mode = Mode::Resuming;
}

void GbPlayerActivity::menuBack() {
  if (ps->view.page == InkadeMenu::Page::Confirm) {
    ps->view.page = InkadeMenu::Page::Main;
    repaintMenu();
  } else {
    resumePlay();
  }
}

// Save the automatic resume and cartridge RAM, then end the session; loop() sees
// the scan task finish and returns to the ROM list, or on to CrossPlay.
void GbPlayerActivity::leaveGame(bool toShelf) {
  if (!(saveStateSlot(0) && saveSram())) {
    snprintf(ps->view.message, sizeof(ps->view.message), "Save failed; check SD card");
    repaintMenu();
    return;
  }
  leaveToShelf = toShelf;
  mode = Mode::Leaving;
  stopRequested = true;
}

void GbPlayerActivity::menuTouch(int x, int y) {
  using namespace InkadeMenu;
  View& v = ps->view;
  uint8_t slot = 0;
  switch (hit(v, x, y, slot)) {
    case Action::None:
      break;
    case Action::Back:
      menuBack();
      break;
    case Action::Resume:
      resumePlay();
      break;
    case Action::SaveSlot:
      v.slot = slot;
      if (v.saved[slot]) {
        v.page = Page::Confirm;
        v.confirm = Confirm::ReplaceSlot;
      } else {
        const bool ok = saveStateSlot(slot);
        v.saved[slot] = v.saved[slot] || ok;
        saveMessage(v.message, sizeof(v.message), ok, slot);
      }
      repaintMenu();
      break;
    case Action::LoadSlot:
      v.slot = slot;
      v.page = Page::Confirm;
      v.confirm = Confirm::LoadSlot;
      repaintMenu();
      break;
    case Action::SaveToList:
      leaveGame(false);
      break;
    case Action::SaveToShelf:
      leaveGame(true);
      break;
    case Action::Restart:
      v.page = Page::Confirm;
      v.confirm = Confirm::Restart;
      repaintMenu();
      break;
    case Action::ConfirmNo:
      v.page = Page::Main;
      repaintMenu();
      break;
    case Action::ConfirmYes: {
      const Confirm what = v.confirm;
      v.page = Page::Main;
      v.confirm = Confirm::None;
      if (what == Confirm::ReplaceSlot) {
        const bool ok = saveStateSlot(v.slot);
        saveMessage(v.message, sizeof(v.message), ok, v.slot);
        repaintMenu();
      } else if (what == Confirm::LoadSlot) {
        if (loadStateSlot(v.slot)) {
          showCurrentImage();
          resumePlay();
        } else {
          snprintf(v.message, sizeof(v.message), "Unreadable or incompatible save");
          repaintMenu();
        }
      } else if (what == Confirm::Restart) {
        bool ok = inkGameRestart();
        for (int i = 0; ok && i < 6; ++i) ok = inkGameFrame(0, ps->work);
        if (ok) {
          showCurrentImage();
          resumePlay();
        } else {
          snprintf(v.message, sizeof(v.message), "%s", inkGameError());
          v.canSave = false;
          repaintMenu();
        }
      }
      break;
    }
  }
}

void GbPlayerActivity::playLoop() {
  if (!ps) return;  // already released; finish() is on its way
  const bool back = mappedInput.wasReleased(MappedInputManager::Button::Back);
  const TouchSample t = readTouch();

  if (taskFinished) {
    releaseAll();
    renderer.promoteNextRefresh(HalDisplay::FULL_REFRESH);
    if (report[0]) {  // a failure: say why before leaving
      stage = Stage::Done;
      requestUpdate();
    } else {
      if (leaveToShelf) {  // the ROM list below us hands this on to the shelf
        ActivityResult result;
        result.isCancelled = true;
        setResult(std::move(result));
      }
      finish();
    }
    return;
  }

  switch (mode) {
    case Mode::Run:
      padMask = t.mask;
      if (back || t.barEdge) {
        beginPause();
      } else if (t.windowEdge) {
        cleanRequested = true;
      }
      break;
    case Mode::PauseWait:
      if (ps->emuParked) {
        enterMenu();
      } else if (millis() - modeSinceMs > 1500) {
        snprintf(report, sizeof(report), "The emulator did not pause.");
        stopRequested = true;
        mode = Mode::Leaving;
      }
      break;
    case Mode::Menu:
      if (ps->panelAck.load() != ps->ackWanted) break;  // the panel is still being painted
      if (back) {
        menuBack();
      } else if (t.pressEdge) {
        menuTouch(t.x, t.y);
      }
      break;
    case Mode::Resuming:
      if (ps->panelAck.load() == ps->ackWanted) {  // the picture is back on the panel
        ps->pauseReq = false;
        mode = Mode::Run;
      }
      break;
    case Mode::Leaving:
      break;
  }
}

#else  // not a T5 build

void GbPlayerActivity::releaseAll() {}
bool GbPlayerActivity::prepare() {
  snprintf(report, sizeof(report), "T5 only");
  return false;
}
void GbPlayerActivity::scanEntry(void*) {}
void GbPlayerActivity::emuEntry(void*) {}
void GbPlayerActivity::scanTask() {}
void GbPlayerActivity::emuTask() {}
void GbPlayerActivity::playLoop() {}

#endif

void GbPlayerActivity::loop() {
  if (stage == Stage::Playing) {
    playLoop();
    return;
  }
  if (stage == Stage::Launch) {
    if (!launchPageShown) return;  // render() has not handed the page to the panel yet
    renderer.waitRefreshComplete();
    delay(300);
    stopRequested = false;
    taskFinished = false;
    report[0] = '\0';
#if FREEINK_DEVICE_LILYGO
    // Stacks first. They need contiguous internal blocks and are the one thing here
    // that cannot fall back to PSRAM, so they are taken before anything else can
    // fragment the heap. Both tasks then wait: the scan task for prepare(), the
    // emulator task for the cleaned screen.
    ps = new (std::nothrow) PlayState();
    if (ps) {
      ps->mtx = xSemaphoreCreateMutex();
      ps->go = xSemaphoreCreateBinary();
      ps->emuGo = xSemaphoreCreateBinary();
    }
    logHeap("before stacks");
    TaskHandle_t scanHandle = nullptr;
    const bool tasksOk = ps && ps->mtx && ps->go && ps->emuGo &&
                         xTaskCreatePinnedToCore(&GbPlayerActivity::scanEntry, "gbscan", 8192, this, 3, &scanHandle, 1) == pdPASS &&
                         xTaskCreatePinnedToCore(&GbPlayerActivity::emuEntry, "gbemu", kEmuStack, this, 2, &ps->emuHandle, 0) == pdPASS;
    if (!tasksOk) {
      snprintf(report, sizeof(report), "Could not start the game tasks (internal RAM).");
      if (scanHandle) {  // scan task exists and is waiting: let it unwind
        ps->prepareOk = false;
        stopRequested = true;
        xSemaphoreGive(ps->go);
        stage = Stage::Playing;  // loop() releases everything when it reports finished
        mode = Mode::Leaving;
        return;
      }
      releaseAll();
      stage = Stage::Done;
      requestUpdate();
      return;
    }
    const bool ok = prepare();
    ps->prepareOk = ok;
    if (!ok) stopRequested = true;
    xSemaphoreGive(ps->go);
#else
    snprintf(report, sizeof(report), "T5 only");
    stage = Stage::Done;
    requestUpdate();
    return;
#endif
    stage = Stage::Playing;
    mode = Mode::Run;
    prevAny = prevInBar = prevInWindow = true;  // the finger that picked the game must lift first
    return;
  }
  // Done: only reached with a failure page showing.
  int tx = 0, ty = 0;
  if (mappedInput.wasReleased(MappedInputManager::Button::Back) || mappedInput.wasScreenTapped(tx, ty)) {
    finish();
  }
}

void GbPlayerActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int sw = renderer.getScreenWidth();
  const int sh = renderer.getScreenHeight();

  renderer.clearScreen();
  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, sw, metrics.headerHeight}, "Game Boy");

  const int bodyY = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  const int bodyH = sh - bodyY - metrics.buttonHintsHeight - metrics.verticalSpacing;
  const char* text = "";
  if (stage == Stage::Launch) text = "Loading. The screen will clear and the game will start.";
  if (stage == Stage::Done) text = report[0] ? report : "Done.";
  UITheme::drawCenteredWrappedText(renderer, Rect{0, bodyY, sw, bodyH}, UI_12_FONT_ID, text, 6);

  const auto labels = mappedInput.mapLabels("Back", "", "", "");
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
  if (stage == Stage::Launch) launchPageShown = true;
}

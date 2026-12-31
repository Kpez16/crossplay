#pragma once

// Game Boy / Game Boy Color player (branch gb-nes-emulator): plays one ROM from
// the SD card through the FastEPD video scan. Launched by EmuRomListActivity.
//
// Two tasks, like InkDeck: an emulator task on core 0 produces packed frames at
// the game's own rate; a scan task on core 1 owns the panel and drives it as fast
// as it will go. They meet in two packed-frame buffers (see PlayState).
//
// The top bar (or Back) pauses: the emulator parks, SRAM is saved, and the pause
// menu is drawn on the same panel session (no handoff back to CrossPlay). From
// there: resume, auto-resume and three save slots, restart, or leave to the ROM
// list or to CrossPlay. Leaving always writes the automatic resume state.

#include <atomic>
#include <memory>
#include <string>
#include <utility>

#include "../../activities/Activity.h"

class GbPlayerActivity final : public Activity {
 public:
  GbPlayerActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, std::string romPath)
      : Activity("GbPlayer", renderer, mappedInput), romPath(std::move(romPath)) {}
  ~GbPlayerActivity() override = default;

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

  // Full CPU speed and no idle sleep while a game is on. Without skipLoopDelay the
  // main loop drops the CPU to 80 MHz after three quiet seconds, and a game nobody
  // is touching is exactly that: measured 14 fps instead of ~60.
  bool skipLoopDelay() override { return stage == Stage::Launch || stage == Stage::Playing; }
  bool preventAutoSleep() override { return stage == Stage::Launch || stage == Stage::Playing; }

 private:
  enum class Stage : uint8_t { Launch, Playing, Done };
  // Inside Playing: running, waiting for the emulator to park, showing the menu,
  // waiting for the picture to be redrawn, or on the way out.
  enum class Mode : uint8_t { Run, PauseWait, Menu, Resuming, Leaving };
  struct TouchSample {
    uint8_t mask = 0;  // game buttons held on the pad
    bool any = false, inBar = false, inWindow = false;
    bool pressEdge = false, barEdge = false, windowEdge = false;
    int x = 0, y = 0;  // first contact, canvas coordinates (valid when any)
  };

  const std::string romPath;
  Stage stage = Stage::Launch;
  Mode mode = Mode::Run;
  bool launchPageShown = false;
  bool leaveToShelf = false;
  unsigned long modeSinceMs = 0;
  std::atomic<bool> stopRequested{false};
  std::atomic<bool> taskFinished{false};
  std::atomic<uint8_t> padMask{0};          // game buttons held on the touch pad
  std::atomic<bool> cleanRequested{false};  // tap on the picture: redraw it clean
  bool prevAny = true;                      // true until the finger that opened the game lifts
  bool prevInBar = true;
  bool prevInWindow = true;
  char report[200] = "";  // written before taskFinished is set, read after

  struct PlayState;
  PlayState* ps = nullptr;

  bool prepare();  // main thread: ROM, saves, buffers, core. False leaves `report` set.
  void releaseAll();
  static void scanEntry(void* self);
  static void emuEntry(void* self);
  void scanTask();
  void emuTask();

  // Main thread, while playing.
  void playLoop();
  TouchSample readTouch();
  void beginPause();
  void enterMenu();
  void menuTouch(int x, int y);
  void menuBack();
  void resumePlay();
  void leaveGame(bool toShelf);
  void repaintMenu();
  void autosaveBeforeLeaving();

  // Saves and states. Core calls: only with the emulator parked or the core closed.
  bool saveSram();
  bool saveStateSlot(unsigned slot);
  bool loadStateSlot(unsigned slot);
  void showCurrentImage();
  void refreshSlots();
};

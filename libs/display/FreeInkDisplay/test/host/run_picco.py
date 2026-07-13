#!/usr/bin/env python3
"""Compile the fork's SSD1677/SSD2677 drivers and the facade as a Picco build
and check every Picco panel variant against a recording bus.

Fork (picco-a) adaptation of upstream's run_picco.py (freeink-sdk 5e94fe7). The
upstream harness builds on its pro_stubs/ and GrayscaleCapabilities.h, which the
fork does not have; this one writes its own stubs for the fork's EpdBus and
PanelDriver API. Sticky SSD2677 cases are not carried (the fork's Sticky has no
SSD2677 path).
"""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
LIB = HERE.parents[1]

EPD_BUS = r'''#pragma once
#include <cassert>
#include <cstdint>
#include <vector>
namespace freeink {
enum class BusyPolarity : uint8_t { ActiveHigh, ActiveLow, X3TwoPhase, UcIdleHigh };
struct EpdPins { int8_t sclk, mosi, cs, dc, rst, busy, powerEnable = -1; };
// Records every command with the bytes sent after it.
class EpdBus {
 public:
  struct Write { uint8_t command; std::vector<uint8_t> bytes; };
  std::vector<Write> writes;
  bool transaction = false;
  unsigned waits = 0;
  std::vector<size_t> busyWaitWriteCounts;
  void clear() { assert(!transaction); writes.clear(); waits = 0; busyWaitWriteCounts.clear(); }
  void begin(const EpdPins&, uint32_t, BusyPolarity, int8_t = -1, int8_t = -1) {}
  void reset(uint16_t = 0) {}
  void cmd(uint8_t c) { assert(!transaction); writes.push_back({c, {}}); }
  void data(uint8_t d) { data(&d, 1); }
  void data(const uint8_t* p, uint16_t n) {
    assert(!transaction && !writes.empty());
    writes.back().bytes.insert(writes.back().bytes.end(), p, p + n);
  }
  void cmdData(uint8_t c, const uint8_t* p, uint16_t n) { cmd(c); data(p, n); }
  void cmdData2(uint8_t c, uint8_t a, uint8_t b) { cmd(c); data(a); data(b); }
  void beginTxn() { assert(!transaction); transaction = true; }
  void endTxn() { assert(transaction); transaction = false; }
  void rawCmd(uint8_t c) { assert(transaction); writes.push_back({c, {}}); }
  void rawData(uint8_t d) { rawWriteBytes(&d, 1); }
  void rawWriteBytes(const uint8_t* p, uint16_t n) {
    assert(transaction && !writes.empty());
    writes.back().bytes.insert(writes.back().bytes.end(), p, p + n);
  }
  void waitBusy(const char* = nullptr) { assert(!transaction); ++waits; busyWaitWriteCounts.push_back(writes.size()); }
  void waitBusy(BusyPolarity, const char* t = nullptr) { waitBusy(t); }
  void waitRefreshComplete(const char* = nullptr) { assert(!transaction); ++waits; }
  bool isBusy() const { return false; }
  void setBusyWaitHooks(void (*)(), void (*)()) {}
  void setBusyWaitSliceHook(bool (*)(int8_t, uint8_t)) {}
  void sendPlaneFlipped(uint8_t c, const uint8_t* p, uint16_t h, uint16_t wb) { cmd(c); data(p, h * wb); }
  void sendPlaneFlippedInverted(uint8_t c, const uint8_t* p, uint16_t h, uint16_t wb) { cmd(c); data(p, h * wb); }
  void fillPlane(uint8_t c, uint8_t v, uint16_t h, uint16_t wb) { cmd(c); writes.back().bytes.assign(size_t(h) * wb, v); }
  EpdPins pins() const { return {}; }
  uint32_t spiHz() const { return 0; }
  BusyPolarity busyPolarity() const { return BusyPolarity::ActiveHigh; }
};
}  // namespace freeink
'''

BOARD_CONFIG = r'''#pragma once
#include <cstdint>
namespace BoardConfig {
enum class Board { XteinkX4, XteinkX3, XteinkX3Uc8279, XteinkX4Pro, Sticky, Picco };
enum class DisplayController { SSD1677, UC8253, UC8179, UC8279 };
struct ActiveProfile {
  uint16_t displayWidth = 800, displayHeight = 480;
  uint32_t displaySpiHz = 20000000;
  struct { bool mirrorX = false, mirrorY = false; } orientation;
  // The PICCO profile's display pins: SCLK48 MOSI47 CS18 DC17 RST16 BUSY15.
  struct { int8_t sclk = 48, mosi = 47, cs = 18, dc = 17, rst = 16, busy = 15, powerEnable = -1; } display;
  Board board = Board::Picco;
  DisplayController displayController = DisplayController::SSD1677;
  uint8_t displayControllerVariant = 0;
};
inline ActiveProfile ACTIVE;
constexpr uint32_t MAX_FRAMEBUFFER_BYTES = 48000;
inline bool selectDevice(Board) { return true; }
inline bool isPicco() { return ACTIVE.board == Board::Picco; }
}  // namespace BoardConfig
'''

# Arduino stub plus a fake SSD1677/SSD2677 that answers CMD 0x2E with
# fakePanelId and CMD 0x70 with fakePanelRev over the bit-banged 3-wire read.
ARDUINO = r'''#pragma once
#include "BoardConfig.h"
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#define HIGH 1
#define LOW 0
#define INPUT 1
#define OUTPUT 3
#define INPUT_PULLUP 5
#define PROGMEM
#define pgm_read_byte(p) (*(p))
inline unsigned long millis() { static unsigned long t; return ++t; }
inline unsigned long fakeDelayMs = 0;
inline void delay(unsigned long ms) { fakeDelayMs += ms; }
inline void delayMicroseconds(unsigned) {}
inline uint8_t fakePanelId[10];
inline uint8_t fakePanelRev[3];
inline int fakePanelCommand = -1;
inline int fakeLevels[64], fakeModes[64], fakeBit, fakeShift;
typedef int gpio_num_t;
inline bool fakeHoldReleased[64];
inline void gpio_hold_dis(gpio_num_t p) { fakeHoldReleased[p] = true; }
inline void pinMode(int p, int m) { fakeModes[p] = m; }
inline void digitalWrite(int p, int v) {
  const auto& d = BoardConfig::ACTIVE.display;
  if (p == d.cs && !v && fakeLevels[p]) fakeBit = fakeShift = 0;  // new transaction
  const bool rising = p == d.sclk && v && !fakeLevels[p];
  fakeLevels[p] = v;
  if (!rising || fakeLevels[d.cs]) return;
  if (!fakeLevels[d.dc]) {  // command phase: shift in MOSI
    fakeShift = (fakeShift << 1) | fakeLevels[d.mosi];
    if (++fakeBit == 8) { fakePanelCommand = fakeShift & 0xFF; fakeBit = 0; }
  } else if (fakeModes[d.mosi] != OUTPUT) {
    ++fakeBit;  // read phase: next bit on each clock
  }
}
inline int digitalRead(int p) {
  const auto& d = BoardConfig::ACTIVE.display;
  if (p != d.mosi || fakeModes[p] == OUTPUT) return 0;
  if (fakePanelCommand == 0x70) return (fakePanelRev[(fakeBit / 8) % 3] >> (7 - fakeBit % 8)) & 1;
  if (fakePanelCommand != 0x2E) return 0;
  return (fakePanelId[(fakeBit / 8) % 10] >> (7 - fakeBit % 8)) & 1;
}
struct FakeSerial {
  explicit operator bool() const { return false; }
  template <class... A> void printf(const char*, A...) {}
  void flush() {}
};
inline FakeSerial Serial;
'''

GPIO = r'''#pragma once
#include "Arduino.h"  // gpio_hold_dis and fakeHoldReleased live there
'''

HEAP = r'''#pragma once
#include <cstdlib>
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_INTERNAL 4
inline void* heap_caps_malloc(size_t size, int) { return malloc(size); }
inline void heap_caps_free(void* p) { free(p); }
'''

with tempfile.TemporaryDirectory(prefix="freeink-picco-test-") as directory:
    root = Path(directory)
    for folder in ("src/driver", "src/bus", "src/lut", "include", "driver"):
        (root / folder).mkdir(parents=True, exist_ok=True)
    for name in ("Ssd1677", "Ssd2677"):
        for ext in ("h", "cpp"):
            shutil.copy2(LIB / f"src/driver/{name}Driver.{ext}", root / f"src/driver/{name}Driver.{ext}")
    shutil.copy2(LIB / "src/driver/PanelDriver.h", root / "src/driver/PanelDriver.h")
    for name in ("Ssd1677Luts.h", "Ssd2677Luts.h"):
        shutil.copy2(LIB / f"src/lut/{name}", root / f"src/lut/{name}")
    shutil.copy2(LIB / "src/FreeInkDisplay.cpp", root / "src/FreeInkDisplay.cpp")
    shutil.copy2(LIB / "include/FreeInkDisplay.h", root / "include/FreeInkDisplay.h")
    (root / "src/bus/EpdBus.h").write_text(EPD_BUS)
    (root / "BoardConfig.h").write_text(BOARD_CONFIG)
    (root / "Arduino.h").write_text(ARDUINO)
    (root / "SPI.h").write_text("#pragma once\n#include <cstdint>\n")
    (root / "sdkconfig.h").write_text("#pragma once\n")  # FreeInkDisplay.cpp reads CONFIG_PM_ENABLE (e558af3)
    (root / "esp_heap_caps.h").write_text(HEAP)
    (root / "driver/gpio.h").write_text(GPIO)
    exe = root / "picco"
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Wno-unused-parameter",
                    "-Wno-unused-function", "-Wno-unused-variable", "-DARDUINO=1", "-DFREEINK_DEVICE_PICCO=1",
                    "-DFREEINK_DRIVER_SSD1677=1", "-I" + str(root), "-I" + str(root / "include"),
                    str(HERE / "test_picco.cpp"), str(root / "src/FreeInkDisplay.cpp"),
                    str(root / "src/driver/Ssd1677Driver.cpp"), str(root / "src/driver/Ssd2677Driver.cpp"),
                    "-o", str(exe)], check=True)
    for panel in ("yrd", "depg", "opm", "unknown", "se0400"):
        subprocess.run([str(exe), panel], check=True)

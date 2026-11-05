// Onyx Picco: the panel-ID probe picks the stock per-panel SSD1677 tables, or the
// SE0400NQW47 on the SSD2677 driver. Run once per panel (the drivers are
// process-wide singletons): yrd | depg | opm | unknown | se0400.
//
// Fork (picco-a) adaptation of upstream's test_picco.cpp (freeink-sdk 5e94fe7).
// Same panels, IDs, LUT and packing checks. Differences, all from the fork's
// SSD1677 engine rather than from the Picco code:
//   * no grayscaleCapabilities() asserts (upstream API the fork does not have);
//   * the factory (absolute) gray pass activates with the fork's 0xC7, not 0xCC;
//   * the first paint after begin() is the fork's HALF promotion for boards with
//     a halfSeqOverride (upstream promotes only a FAST request), so the mode
//     checks run after one consuming paint;
//   * no _needsGrayClear (grayscale-capabilities series).
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
#define private public
#include "FreeInkDisplay.h"
#include "src/driver/Ssd1677Driver.h"
#include "src/driver/Ssd2677Driver.h"
#include "src/lut/Ssd1677Luts.h"
#include "src/lut/Ssd2677Luts.h"
#undef private

using namespace freeink;
using Bytes = std::vector<uint8_t>;

static uint8_t lastRegister(const EpdBus& bus, uint8_t command) {
  for (auto i = bus.writes.rbegin(); i != bus.writes.rend(); ++i)
    if (i->command == command && !i->bytes.empty()) return i->bytes[0];
  assert(false);
  return 0;
}

static bool sawCommand(const EpdBus& bus, uint8_t command) {
  for (const auto& w : bus.writes)
    if (w.command == command) return true;
  return false;
}

static const Bytes* lastLut(const EpdBus& bus) {
  for (auto i = bus.writes.rbegin(); i != bus.writes.rend(); ++i)
    if (i->command == 0x32) return &i->bytes;
  return nullptr;
}

static void expectRefresh(Ssd1677Driver& d, RefreshMode mode, uint8_t ctrl2, const unsigned char* lut) {
  EpdBus bus;
  const Bytes fb(48000, 0xAA);
  d.display(bus, fb.data(), fb.data(), mode, false);
  assert(lastRegister(bus, 0x22) == ctrl2);
  const Bytes* sent = lastLut(bus);
  if (lut) {
    assert(sent && *sent == Bytes(lut, lut + 105));
    assert(lastRegister(bus, 0x2C) == lut[109]);
  } else {
    assert(!sent);
  }
  assert(!d._customLutActive);
}

// AA follows the Sticky overlay path (its LUT + voltages, border parked at VCOM,
// power-up first, 0xCC). Absolute uses the default X4 factory LUT.
static void expectStickyGray(Ssd1677Driver& d) {
  const unsigned char* lut = lut_grayscale_sticky;
  EpdBus bus;
  const Bytes fb(48000, 0xFF);
  d.displayGray(bus, fb.data(), false, nullptr, false);
  const Bytes* sent = lastLut(bus);
  assert(sent && *sent == Bytes(lut, lut + 105));
  assert(lastRegister(bus, 0x2C) == lut[109] && lastRegister(bus, 0x3C) == 0x80);
  assert(lastRegister(bus, 0x22) == 0xCC);
  assert(!d._customLutActive);
  bus.clear();
  d.displayGray(bus, fb.data(), false, nullptr, true);
  const Bytes* factory = lastLut(bus);
  assert(factory && *factory == Bytes(lut_factory_quality, lut_factory_quality + 105));
  assert(lastRegister(bus, 0x2C) == lut_factory_quality[109] && lastRegister(bus, 0x22) == 0xC7);
  d.cleanupGrayscaleBuffers(bus, fb.data());
}

// Idle shutdown between frames (upstream a666c92): completes a pending async
// refresh, powers the analog rails down once, keeps RAM and the partial-refresh
// state, and the next page is still a partial.
static void expectIdlePower(Ssd1677Driver& d) {
  FreeInkDisplay frame(1, 2, 3, 4, 5, 6);
  frame.selectDriver();
  auto& bus = frame._bus;
  const Bytes fb(48000, 0xAA);
  d.begin(bus);
  d.display(bus, fb.data(), nullptr, RefreshMode::Full, false);
  bus.clear();
  assert(d.supportsAsyncDisplay());
  assert(d.displayStart(bus, fb.data(), fb.data(), RefreshMode::Fast, false));
  // FAST runs the board fast LUT through 0xCC, which leaves the rails up
  // (upstream 39606d5 power-state hunk, Picco builds); the unrecognized-ID
  // fallback runs the Sticky DU sequence (0xFF), which powers itself down.
  const bool needsShutdown = d._isScreenOn;
  assert(needsShutdown == (d._cfg.fastLut != nullptr));
  assert(bus.waits == 0);
  frame._refreshPending = true;
  fakeDelayMs = 0;
  frame.powerOffBetweenFrames();
  assert(!frame._refreshPending && !d._isScreenOn && !d._needsInitialFull);
  assert(lastRegister(bus, 0x22) == (needsShutdown ? 0x03 : d._cfg.fastSeqOverride));
  assert(bus.waits == (needsShutdown ? 2u : 1u));
  assert(fakeDelayMs == (needsShutdown ? 1u : 0u));  // command propagation only; never the 200 ms helper delay
  for (const auto& w : bus.writes) assert(w.command != 0x10 && w.command != 0x12);  // no sleep/reset
  bus.clear();
  frame.powerOffBetweenFrames();
  assert(bus.writes.empty());
  assert(d.displayStart(bus, fb.data(), fb.data(), RefreshMode::Fast, false));
  assert(lastRegister(bus, 0x22) == (d._cfg.fastLut ? 0xCC : d._cfg.fastSeqOverride));
  d.displayFinish(bus, fb.data());
  // Keep power through intermediate AA work; shut down after the overlay and the
  // baseline cleanup.
  d.displayGray(bus, fb.data(), false, nullptr, false);
  assert(d._isScreenOn);
  d.cleanupGrayscaleBuffers(bus, fb.data());
  frame.powerOffBetweenFrames();
  assert(!d._isScreenOn && !d._inGrayscaleMode && !d._needsInitialFull);
  // Deep sleep after a FAST page must run the power-down before the sleep command.
  d.displayStart(bus, fb.data(), fb.data(), RefreshMode::Fast, false);
  d.displayFinish(bus, fb.data());
  bus.clear();
  d.deepSleep(bus);
  assert(lastRegister(bus, 0x10) == 0x03);
  if (d._cfg.fastLut) assert(sawCommand(bus, 0x22) && lastRegister(bus, 0x22) == 0x03);
}

// SSD1677 default SPI clock: 40 MHz when a board leaves displaySpiHz at 0
// (Sticky and DE_LINK do, BoardConfig.h), and the board's own value wins
// otherwise. 5f34795 restored the 40 MHz after a cherry-pick had halved it
// silently; this is the gate the fork ruling 2026-11-06 ("Add all three")
// asked for. The harness's ACTIVE is a Picco (20 MHz), restored afterwards.
static void expectSsd1677SpiDefault() {
  const uint32_t saved = BoardConfig::ACTIVE.displaySpiHz;
  Ssd1677Driver d;
  BoardConfig::ACTIVE.displaySpiHz = 0;
  assert(d.spiHz() == 40000000);
  BoardConfig::ACTIVE.displaySpiHz = 20000000;
  assert(d.spiHz() == 20000000);
  BoardConfig::ACTIVE.displaySpiHz = saved;
}

int main(int argc, char** argv) {
  expectSsd1677SpiDefault();
  const char* which = argc > 1 ? argv[1] : "yrd";
  static const uint8_t yrd[10] = {0xCA, 0xFE, 0x00, 0x16, 0x77, 0x02, 0x10, 0x01, 0x00, 0x91};
  static const uint8_t depg[10] = {0xCA, 0xFE, 0x00, 0x16, 0x77, 0x00, 0x08, 0x01, 0x00, 0x4E};
  static const uint8_t opm[10] = {'W', '0', '4', '0', 'B', '3', 0, 0, 0, 0};
  static const uint8_t none[10] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
  const uint8_t* id = !strcmp(which, "depg")      ? depg
                      : !strcmp(which, "opm")     ? opm
                      : !strcmp(which, "unknown") ? none
                                                  : yrd;
  memcpy(fakePanelId, id, 10);
  const auto checkController = [](const char* expected) {
    FreeInkDisplay display(1, 2, 3, 4, 5, 6);
    const int before = fakePanelCommand;
    assert(display.getControllerName() == nullptr && fakePanelCommand == before);
    display.selectDriver();
    assert(!strcmp(display.getControllerName(), expected));
    const int after = fakePanelCommand;
    assert(!strcmp(display.getControllerName(), expected) && fakePanelCommand == after);
  };
  if (!strcmp(which, "se0400")) {
    static const uint8_t rev[3] = {0x07, 0x01, 0x01};
    memcpy(fakePanelId, none, 10);
    memcpy(fakePanelRev, rev, 3);
    checkController("SSD2677");
    assert(piccoProbePanel() == PiccoSe0400nqw47);
    auto& s = static_cast<Ssd2677Driver&>(ssd2677Driver());
    assert(s.busyPolarity() == BusyPolarity::ActiveLow);
    EpdBus bus;
    s.begin(bus);
    assert(lastRegister(bus, 0x00) == 0x27 && lastRegister(bus, 0xE9) == 0x01);
    // Reset wait, then one completion wait after the 12-command init list.
    assert(bus.busyWaitWriteCounts == std::vector<size_t>({0, 12}));
    Bytes oldFb(48000, 0xFF), newFb(48000, 0xFF);
    newFb[0] = 0x0F;  // left 4 px black, right 4 px white; old all white
    bus.clear();
    s.display(bus, newFb.data(), oldFb.data(), RefreshMode::Fast, false);
    // First paint is forced FULL; data is old(hi)/new(lo) pairs, MSB first.
    const Bytes* data = nullptr;
    for (const auto& w : bus.writes)
      if (w.command == 0x10) data = &w.bytes;
    assert(data && data->size() == 96000);
    assert((*data)[0] == 0xAA && (*data)[1] == 0xFF);  // (1,0)x4 then (1,1)x4
    const Bytes* lut = nullptr;
    for (const auto& w : bus.writes)
      if (w.command == 0x20) lut = &w.bytes;
    assert(lut && *lut == Bytes(lut_picco_se0400_full, lut_picco_se0400_full + 535));
    assert(lastRegister(bus, 0x12) == 0x00);
    // turnOff=false leaves the rails up (CrossPoint 2026-11-27, "Stay powered";
    // stock powered off after every refresh, 0ca892a): no POF in this frame.
    for (const auto& w : bus.writes) assert(w.command != 0x02);
    assert(!s._needsPowerOn);
    bus.clear();
    s.display(bus, newFb.data(), oldFb.data(), RefreshMode::Fast, true);
    // Already powered: no PON. turnOff=true powers off after the refresh.
    for (const auto& w : bus.writes) assert(w.command != 0x04);
    assert(s._needsPowerOn);
    for (const auto& w : bus.writes)
      if (w.command == 0x20) lut = &w.bytes;
    assert(*lut == Bytes(lut_picco_se0400_fast, lut_picco_se0400_fast + 535));
    assert(lastRegister(bus, 0x02) == 0x00);

    // Single-buffer host: `prev` is always null, so the driver must diff against
    // its own retained old plane (f9cc1be). Paint black (full), then white
    // (fast): the fast frame's old plane must be the retained black, giving
    // (old=0,new=1)=0b01 => 0x55 bytes. The old==new bug produced 0xFF.
    s.begin(bus);  // re-seeds _old = white, arms the forced initial full
    Bytes black(48000, 0x00), white(48000, 0xFF);
    s.display(bus, black.data(), nullptr, RefreshMode::Full, false);  // _old := black
    bus.clear();
    s.display(bus, white.data(), nullptr, RefreshMode::Fast, false);  // old must = retained black
    data = nullptr;
    for (const auto& w : bus.writes)
      if (w.command == 0x10) data = &w.bytes;
    assert(data && data->size() == 96000);
    assert((*data)[0] == 0x55 && (*data)[100] == 0x55 && (*data)[95999] == 0x55);
    // Overlay AA: LSB mask -> low bit, MSB mask -> high bit, slot-5 LUT.
    Bytes lsb(48000, 0x00), msb(48000, 0x00);
    lsb[0] = 0xF0;  // px 0-3 LSB
    msb[0] = 0xCC;  // px 0,1,4,5 MSB
    bus.clear();
    s.copyGrayscaleLsb(bus, lsb.data());
    s.copyGrayscaleMsb(bus, msb.data());
    const Bytes* g = nullptr;
    for (const auto& w : bus.writes)
      if (w.command == 0x10) g = &w.bytes;
    // px: (msb,lsb) = 11 11 01 01 | 10 10 00 00
    assert(g && g->size() == 96000 && (*g)[0] == 0xF5 && (*g)[1] == 0xA0);
    s.displayGray(bus, newFb.data(), false, nullptr, false);
    for (const auto& w : bus.writes)
      if (w.command == 0x20) lut = &w.bytes;
    assert(*lut == Bytes(lut_picco_se0400_gray, lut_picco_se0400_gray + 535));
    // The B/W frame before it left the rails up; the gray pass must still run
    // stock's order: power off, the gray LUT, THEN power on, then refresh.
    {
      int pof = -1, lutAt = -1, pon = -1, refresh = -1;
      for (int i = 0; i < static_cast<int>(bus.writes.size()); i++) {
        const uint8_t c = bus.writes[i].command;
        if (c == 0x02 && pof < 0) pof = i;
        if (c == 0x20) lutAt = i;
        if (c == 0x04) pon = i;
        if (c == 0x12) refresh = i;
      }
      assert(pof >= 0 && pof < lutAt && lutAt < pon && pon < refresh);
    }
    // The gray refresh powers off: idle shutdown has nothing left to do.
    const auto old = Bytes(s._old, s._old + 48000);
    bus.clear();
    fakeDelayMs = 0;
    s.powerOffBetweenFrames(bus);
    assert(bus.writes.empty() && s._needsPowerOn && !s._needsInitialFull);
    assert(fakeDelayMs == 0 && old == Bytes(s._old, s._old + 48000));
    s.display(bus, white.data(), nullptr, RefreshMode::Fast, false);
    bool poweredOn = false;
    for (const auto& w : bus.writes) {
      if (w.command == 0x04) poweredOn = true;
      if (w.command == 0x12) assert(poweredOn);
      assert(w.command != 0x07);  // no deep sleep
      assert(w.command != 0x02);  // and no POF: the rails stay up
    }
    assert(poweredOn && !s._needsPowerOn);
    // The caller's idle shutdown powers it down, once, with the old plane kept.
    bus.clear();
    s.powerOffBetweenFrames(bus);
    assert(lastRegister(bus, 0x02) == 0x00 && s._needsPowerOn && !s._needsInitialFull);
    bus.clear();
    s.powerOffBetweenFrames(bus);
    assert(bus.writes.empty());
    // Deep sleep from a powered panel powers off FIRST, then sleeps.
    s.display(bus, white.data(), nullptr, RefreshMode::Fast, false);
    assert(!s._needsPowerOn);
    bus.clear();
    s.deepSleep(bus);
    assert(bus.writes.size() >= 2 && bus.writes.front().command == 0x02);
    assert(lastRegister(bus, 0x07) == 0xA5);
    std::printf("Picco se0400: probe, init, packing and refresh passed\n");
    return 0;
  }
  checkController("SSD1677");

  auto& d = static_cast<Ssd1677Driver&>(ssd1677Driver());
  // Sleep latches the display pins; the probe must release them before driving RESET.
  assert(fakeHoldReleased[BoardConfig::ACTIVE.display.rst]);
  // The probe issued Read User ID; an unrecognized ID goes on to CMD 0x70.
  assert(fakePanelCommand == (strcmp(which, "unknown") ? 0x2E : 0x70));
  const uint8_t variant = BoardConfig::ACTIVE.displayControllerVariant;
  EpdBus bus;
  d.begin(bus);
  if (!strcmp(which, "yrd") || !strcmp(which, "opm")) {
    assert(variant == (!strcmp(which, "yrd") ? 1 : 3));
    assert(lastRegister(bus, 0x3C) == (!strcmp(which, "yrd") ? 0x01 : 0x03));
    expectRefresh(d, RefreshMode::Fast, 0xD7, nullptr);  // first paint: the fork's HALF promotion
    expectRefresh(d, RefreshMode::Full, 0xF7, nullptr);
    expectRefresh(d, RefreshMode::Half, 0xD7, nullptr);
    expectRefresh(d, RefreshMode::Fast, 0xCC, lut_picco_fast);
    expectStickyGray(d);
  } else if (!strcmp(which, "depg")) {
    assert(variant == 2);
    expectRefresh(d, RefreshMode::Fast, 0xC4, lut_picco_depg_full);  // first paint: HALF on the board LUT
    expectRefresh(d, RefreshMode::Full, 0xE4, lut_picco_depg_full);
    expectRefresh(d, RefreshMode::Half, 0xC4, lut_picco_depg_full);
    expectRefresh(d, RefreshMode::Fast, 0xCC, lut_picco_depg_fast_9);
    expectStickyGray(d);
  } else {
    assert(variant == 0);
    assert(d._cfg.fullLut == nullptr && d._cfg.fastLut == nullptr && d._cfg.grayLut == lut_grayscale_sticky);
  }
  expectIdlePower(d);
  std::printf("Picco %s: probe, config and refresh sequences passed\n", which);
  return 0;
}

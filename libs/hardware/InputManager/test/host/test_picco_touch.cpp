// Picco TMA525C (Parade PIP): mode check, bootloader launch, touch decode, lift-off.
#include <cassert>
#include <cstdio>

#include <Wire.h>
#include <InputManager.h>
#include <Logging.h>

static std::vector<uint8_t> touchReport(uint16_t x, uint16_t y, uint8_t event, uint8_t count = 1, uint8_t id = 0) {
  return {17, 0, 0x01, 0, 0, count, 0, 0x00, static_cast<uint8_t>((event << 5) | (id & 0x1F)), static_cast<uint8_t>(x),
          static_cast<uint8_t>(x >> 8), static_cast<uint8_t>(y), static_cast<uint8_t>(y >> 8), 0, 0, 0, 0};
}

int main() {
  // Bootloader at power-up: the driver must send launch-app with the PIP CRC.
  gpioLevels[2] = gpioLevels[5] = gpioLevels[9] = gpioLevels[21] = gpioLevels[6] = 1;
  Wire.mode = 0xFF;
  Wire.sync();
  InputManager in;
  // A held wake button with a stale level interrupt must be disarmed before pinMode.
  gpioLevels[2] = 0;
  powerInterruptEnabled = true;
  in.begin();
  assert(!powerInterruptEnabled);
  gpioLevels[2] = 1;
  assert(in.hasTouch());
  assert(Wire.touchAwake && Wire.wakeCommands == 1);
  bool launched = false;
  for (const auto& w : Wire.writes)
    if (w.size() == 13 && w[7] == 0x3B) {
      launched = true;
      assert(w[10] == 0x20 && w[11] == 0xC7 && w[12] == 0x17);  // CRC-16/CCITT-FALSE(01 3B 00 00) = 0xC720
    }
  assert(launched);

  // Finger down at raw (100, 200): stock orientation (480-100, 800-200) = (380, 600),
  // swapXY onto the 800x480 panel frame -> (600, 380), flipY (hardware-confirmed) -> (600, 99).
  Wire.push(touchReport(100, 200, 0));
  fakeNow += 20;
  in.update();
  assert(in.wasTouchPressed() && in.isTouchPressed());
  auto p = in.getTouchPoint();
  assert(p.valid && p.x == 600 && p.y == 99);

  // Lift-off record releases.
  Wire.push(touchReport(100, 200, 3));
  fakeNow += 20;
  in.update();
  assert(!in.isTouchPressed() && in.wasTouchReleased());

  // A still finger may stop producing reports: the touch stays down and long
  // press fires; only a missed lift-off is released, after the safety net.
  Wire.push(touchReport(240, 400, 0));
  fakeNow += 20;
  in.update();
  assert(in.isTouchPressed());
  bool longPress = false;
  for (int i = 0; i < 30; ++i) {
    fakeNow += 20;
    in.update();
    float nx, ny;
    longPress |= in.wasTouchLongPress(nx, ny);
  }
  assert(in.isTouchPressed() && longPress);
  fakeNow += 3100;
  in.update();
  assert(!in.isTouchPressed());

  // Fork survey #20: finger A (id 1) lands and its lift-off record is lost;
  // finger B (id 2) lands elsewhere. B must not move A's contact: A ends on
  // B's first report (released at A's own last point, no press that frame),
  // and B begins as a fresh contact on its next report.
  Wire.push(touchReport(100, 200, 0, 1, 1));
  fakeNow += 20;
  in.update();
  assert(in.wasTouchPressed());
  Wire.push(touchReport(400, 600, 0, 1, 2));
  fakeNow += 20;
  in.update();
  assert(in.wasTouchReleased() && !in.wasTouchPressed() && !in.isTouchPressed());
  float tx = 0, ty = 0;
  assert(in.wasTouchTap(tx, ty));  // A was a still finger: its own tap, at its own origin
  float sx0, sy0, sx1, sy1;
  assert(!in.wasSwipe(sx0, sy0, sx1, sy1));  // not a swipe from A's origin to B's position
  Wire.push(touchReport(400, 600, 0, 1, 2));
  fakeNow += 20;
  in.update();
  assert(in.wasTouchPressed() && in.isTouchPressed());
  auto b = in.getTouchPoint();
  Wire.push(touchReport(400, 600, 3, 1, 2));
  fakeNow += 20;
  in.update();
  assert(in.wasTouchTap(tx, ty));
  assert(b.valid);

  // Two fingers: multi-touch is not decoded, so the touch is SPENT while still
  // down (isTouchHeldAt false: the firmware decoder's "ended, not a gesture"),
  // and it stays spent whichever finger the controller lists first, until
  // every finger has lifted. Here B (id 4) is listed first the moment it lands.
  float hx = 0, hy = 0;
  Wire.push(touchReport(100, 200, 0, 1, 3));
  fakeNow += 20;
  in.update();
  assert(in.isTouchHeldAt(hx, hy));
  Wire.push(touchReport(400, 600, 0, 2, 4));
  fakeNow += 20;
  in.update();
  assert(in.isTouchPressed() && !in.wasTouchReleased() && !in.isTouchHeldAt(hx, hy));
  Wire.push(touchReport(400, 600, 0, 1, 4));  // A left; B alone, still spent
  fakeNow += 20;
  in.update();
  assert(in.isTouchPressed() && !in.wasTouchReleased() && !in.isTouchHeldAt(hx, hy));
  Wire.push(touchReport(400, 600, 3, 1, 4));
  fakeNow += 20;
  in.update();
  // Suppressed: the release edge is hidden too (suppressTouchContact contract).
  assert(!in.isTouchPressed() && !in.wasTouchTap(tx, ty) && !in.wasSwipe(sx0, sy0, sx1, sy1));
  // ...and the latch is gone once every finger has: a fresh single tap works.
  fakeNow += 20;
  in.update();
  Wire.push(touchReport(240, 400, 0, 1, 5));
  fakeNow += 20;
  in.update();
  assert(in.isTouchHeldAt(hx, hy));
  Wire.push(touchReport(240, 400, 3, 1, 5));
  fakeNow += 20;
  in.update();
  assert(in.wasTouchTap(tx, ty));

  // Upstream SDK 8bff3d2: ordinary touch reports and unrelated replies must not
  // hide the power ACK.
  Wire = WireStub{};
  Wire.beforeWakeReply = {touchReport(100, 200, 0), {5, 0, 0xF0, 1, 8}, {5, 0, 0xF0, 0, 9}};
  Wire.sync();
  InputManager interleaved;
  const auto errorsBeforeWake = loggedErrors;
  interleaved.begin();
  assert(Wire.touchAwake && Wire.wakeCommands == 1);
  assert(loggedErrors == errorsBeforeWake && interleaved.hasTouch());
  assert(!interleaved.wasTouchPressed());  // Startup reports never become UI input.
  Wire.push(touchReport(100, 200, 0));
  fakeNow += 20;
  interleaved.update();
  assert(interleaved.wasTouchPressed());

  // A missing/bad ACK is bounded and logged, but an already-awake panel stays usable.
  for (unsigned fault = 0; fault < 8; ++fault) {
    Wire = WireStub{};
    Wire.touchAwake = true;
    if (fault == 0) Wire.wakeWriteFails = true;
    if (fault == 1 || fault == 7) Wire.wakeReply.clear();
    if (fault == 2) Wire.wakeReply = {4, 0, 0xF0, 0};
    if (fault == 3) Wire.wakeReply = {5, 0, 0x1F, 0, 8};
    if (fault == 4) Wire.wakeReply = {5, 0, 0xF0, 1, 8};
    if (fault == 5) Wire.wakeReply = {5, 0, 0xF0, 0, 9};
    if (fault == 6) {
      Wire.wakeReply.assign(129, 0);  // An oversized pending report cannot spin forever.
      Wire.wakeReply[0] = 129;
    }
    Wire.forceIrqLow = fault == 7;
    Wire.sync();
    InputManager fallback;
    const auto start = fakeNow;
    const auto errors = loggedErrors;
    fallback.begin();
    assert(fakeNow - start < 1200 && loggedErrors > errors);
    assert(Wire.wakeCommands == 1 && fallback.hasTouch());
    // Drop the intentionally malformed oversized report before normal input.
    Wire.reports.clear();
    Wire.forceIrqLow = false;
    Wire.sync();
    Wire.push(touchReport(100, 200, 0));
    fakeNow += 20;
    fallback.update();
    assert(fallback.wasTouchPressed());
  }

  // Every initialization, including wake after sleep, explicitly powers touch on.
  Wire = WireStub{};
  Wire.sync();
  InputManager resumed;
  resumed.begin();
  assert(Wire.touchAwake && Wire.wakeCommands == 1);
  assert(resumed.prepareForDeepSleep() && !resumed.hasTouch() && !Wire.touchAwake);
  resumed.begin();
  assert(resumed.hasTouch() && Wire.touchAwake && Wire.wakeCommands == 2);
  Wire.push(touchReport(100, 200, 0));
  fakeNow += 20;
  resumed.update();
  assert(resumed.wasTouchPressed());

  // Do not send an application-mode power command to an unrecognized controller mode.
  Wire = WireStub{};
  Wire.mode = 0x12;
  Wire.sync();
  InputManager unknown;
  unknown.begin();
  assert(!unknown.hasTouch() && Wire.wakeCommands == 0);

  std::puts("Picco TMA525C touch and power-on initialization passed");
}

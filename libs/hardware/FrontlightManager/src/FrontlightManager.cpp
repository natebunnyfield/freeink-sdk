#include "FrontlightManager.h"

#if FREEINK_CAP_FRONTLIGHT
#include <M5Pm1.h>
#if FREEINK_DEVICE_PICCO
#include <Wire.h>  // Picco I2C LED driver (i2cFrontlight)

#include <algorithm>  // std::max in applyPicco()
#include <cmath>      // std::sqrt in applyPicco()
// Logging: the firmware's Logging.h LOG_* facility (upstream includes it for
// every frontlight build since 3cecb4e); here only the Picco path logs.
#include <Logging.h>
#endif
#ifdef FREEINK_FRONTLIGHT_LS
#include <driver/gpio.h>
#include <driver/ledc.h>
// esp_sleep_sub_mode_config lives in a private IDF header (no public API exists
// for balancing the refcounted RC_FAST keep-on the LEDC driver takes for
// KEEP_ALIVE channels — the driver manages it through this same header). Pinned
// IDF 5.5; re-check on IDF bumps.
#include <esp_private/esp_sleep_internal.h>
#endif

namespace {
constexpr uint32_t maxDuty(uint8_t bits) { return (1u << bits) - 1u; }

// Paper Mono: the PWM lives in the M5PM1 PMIC, not the ESP. PM1 GPIO3 routed to
// alt-function PWM0 drives the AW9967 frontlight driver. Duty register is
// 12-bit; the high byte's bit 4 is the channel-enable bit. Perception-weighted
// like M5Unified's bring-up: duty = brightness^2 scaled into 12 bits.
constexpr uint8_t PM1_PWM_ENABLE = 0x10;

void pm1FrontlightAttach(uint32_t freqHz) {
  freeink::m5pm1::beginBus();
  // GPIO3 to push-pull, alt-function PWM0.
  freeink::m5pm1::updateReg(freeink::m5pm1::REG_GPIO_DRV, 1u << 3, 0);
  freeink::m5pm1::updateReg(freeink::m5pm1::REG_GPIO_FUNC0, 0xC0, 0xC0);
  freeink::m5pm1::writeReg16(freeink::m5pm1::REG_PWM_FREQ_L, static_cast<uint16_t>(freqHz));
}

void pm1FrontlightWrite(uint32_t pct) {
  const uint32_t duty = (pct * pct * 4095u) / 10000u;  // 0-100% -> 12-bit, gamma ~2
  const uint8_t data[2] = {static_cast<uint8_t>(duty & 0xFF),
                           static_cast<uint8_t>(((duty >> 8) & 0x0F) | (duty ? PM1_PWM_ENABLE : 0))};
  freeink::m5pm1::writeBytes(freeink::m5pm1::REG_PWM0_DUTY_L, data, sizeof(data));
}

// Fixed LEDC channels for the Arduino-ESP32 2.x path (3.x keys by GPIO and allocates
// channels itself). Frontlight owns 0 (cool/primary) and 1 (warm); no other SDK LEDC
// user on a frontlight board takes these (the Buzzer uses the 3.x gpio-keyed API).
constexpr uint8_t LEDC_CH_COOL = 0;
constexpr uint8_t LEDC_CH_WARM = 1;

// Apply the board's output polarity to a logical 0..full LED duty.
uint32_t physicalDuty(uint32_t logicalDuty, uint32_t full, bool activeHigh) {
  return activeHigh ? logicalDuty : full - logicalDuty;
}

#ifdef FREEINK_FRONTLIGHT_LS
// Light-sleep-surviving LEDC: clock the timer from RC_FAST (~17.5 MHz on the
// S3 — the practical LEDC source that keeps running through light sleep at
// near-zero extra sleep power; XTAL can also be kept up but costs far more in
// sleep current), mark the
// channels KEEP_ALIVE, and disable the GPIO sleep-isolation override on the
// output pins (a documented gotcha: sleep entry reconfigures the pad and kills
// the PWM even when the clock survives). RC_FAST at 10 kHz supports up to
// 10-bit resolution (17.5 MHz / 10 kHz = 1750 >= 1024), so the board profiles'
// full duty range — including setBrightnessLevel's level-1 minimum step — stays
// expressible. Uses the IDF driver directly (fixed LEDC_TIMER_0 + the channel
// ids below) because the Arduino helpers don't expose sleep_mode; safe here
// because frontlight boards using this flag have no other LEDC consumer.
bool attachChannel(int8_t gpio, uint8_t ch, uint32_t freq, uint8_t bits) {
  ledc_timer_config_t timer = {};
  timer.speed_mode = LEDC_LOW_SPEED_MODE;
  timer.duty_resolution = static_cast<ledc_timer_bit_t>(bits);
  timer.timer_num = LEDC_TIMER_0;
  timer.freq_hz = freq;
  timer.clk_cfg = LEDC_USE_RC_FAST_CLK;
  if (ledc_timer_config(&timer) != ESP_OK) {
    // freq/bits exceed RC_FAST — leave the light unconfigured rather than
    // silently falling back to a clock that freezes in light sleep.
    return false;
  }
  ledc_channel_config_t chan = {};
  chan.gpio_num = gpio;
  chan.speed_mode = LEDC_LOW_SPEED_MODE;
  chan.channel = static_cast<ledc_channel_t>(ch);
  chan.intr_type = LEDC_INTR_DISABLE;
  chan.timer_sel = LEDC_TIMER_0;
  chan.duty = 0;
  chan.hpoint = 0;
  chan.sleep_mode = LEDC_SLEEP_MODE_KEEP_ALIVE;
  // ledc_channel_config() disables the pad's sleep-isolation override itself
  // for KEEP_ALIVE channels (IDF 5.5), so no explicit gpio_sleep_sel_dis here.
  return ledc_channel_config(&chan) == ESP_OK;
}
void writeChannel(int8_t /*gpio*/, uint8_t ch, uint32_t duty) {
  ledc_set_duty(LEDC_LOW_SPEED_MODE, static_cast<ledc_channel_t>(ch), duty);
  ledc_update_duty(LEDC_LOW_SPEED_MODE, static_cast<ledc_channel_t>(ch));
}
#elif defined(ARDUINO) && ESP_ARDUINO_VERSION_MAJOR >= 3
bool attachChannel(int8_t gpio, uint8_t /*ch*/, uint32_t freq, uint8_t bits) { return ledcAttach(gpio, freq, bits); }
void writeChannel(int8_t gpio, uint8_t /*ch*/, uint32_t duty) { ledcWrite(gpio, duty); }
#else
bool attachChannel(int8_t gpio, uint8_t ch, uint32_t freq, uint8_t bits) {
  ledcSetup(ch, freq, bits);
  ledcAttachPin(gpio, ch);
  return true;
}
void writeChannel(int8_t /*gpio*/, uint8_t ch, uint32_t duty) { ledcWrite(ch, duty); }
#endif
}  // namespace
#endif

void FrontlightManager::begin() {
#if FREEINK_CAP_FRONTLIGHT
  const auto& fl = BoardConfig::ACTIVE.frontlight;
#if FREEINK_DEVICE_PICCO
  {
    const auto& i2c = BoardConfig::ACTIVE.i2cFrontlight;
    if (BoardConfig::ACTIVE.board == BoardConfig::Board::Picco &&
        i2c.controller == BoardConfig::I2cFrontlightController::PiccoDualLed) {
      if (i2c.sda < 0 || i2c.scl < 0 || i2c.address == 0) return;
      Wire.begin(i2c.sda, i2c.scl, i2c.i2cHz);
      Wire.setTimeOut(256);
      // Shared I2C bus (with touch); no dedicated enable GPIO. Probe the operating
      // address so an absent/unexpected part is not exposed as a capability.
      Wire.beginTransmission(i2c.address);
      if (Wire.endTransmission() != 0) return;
      _begun = true;
      _brightness = 0;
      _i2cConfigured = false;
      return;
    }
  }
#endif
  if (fl.viaPm1Pwm) {
    pm1FrontlightAttach(fl.pwmFrequency);
    _begun = true;
    setBrightness(0);
    return;
  }
  if (fl.gpio == BoardConfig::PIN_UNASSIGNED) return;

  bool attachOk = attachChannel(fl.gpio, LEDC_CH_COOL, fl.pwmFrequency, fl.pwmResolutionBits);
  if (fl.gpioWarm != BoardConfig::PIN_UNASSIGNED) {
    attachOk = attachChannel(fl.gpioWarm, LEDC_CH_WARM, fl.pwmFrequency, fl.pwmResolutionBits) || attachOk;
  }
#ifdef FREEINK_FRONTLIGHT_LS
  // The FIRST successful KEEP_ALIVE channel config takes a single refcounted +1
  // on the RC_FAST sleep sub-mode (esp_sleep_sub_mode_config; the driver's
  // global-clock latch means later configs don't take another), which would
  // keep RC_FAST — and the digital domain at its higher sleep bias — powered
  // through every light-sleep window from boot, even with the light off.
  // Balance it here and let apply() re-arm only while the light is actually
  // lit. attachOk is true when ANY channel config succeeded (exactly the
  // condition under which the driver's +1 was taken); the !_begun guard keeps a
  // hypothetical second begin() from decrementing twice.
  _lsAttachOk = attachOk;
  _lsKeepAliveArmed = false;
  if (attachOk && !_begun) {
    esp_sleep_sub_mode_config(ESP_SLEEP_DIG_USE_RC_FAST_MODE, false);
  }
#else
  (void)attachOk;
#endif
  _begun = true;
  setBrightness(0);
#endif
}

#if FREEINK_CAP_FRONTLIGHT
#if FREEINK_DEVICE_PICCO
// Onyx Picco frontlight: a dual-channel warm/cool I2C LED driver at 0x38 on the
// shared I2C bus. Recovered from the retail firmware (Ghidra); standard 8-bit
// sub-address register model:
//   reg0  = master enable  (bit2/0x04 = cool on, bit1/0x02 = warm on; bit7 = standby, cleared on shutdown)
//   reg1  = mode           (low 3 bits)         reg2 = 0x38 config      reg0x50 = 0x03
//   reg3  = cool PWM        reg4 = warm PWM      reg5/6 = per-channel current limit (5-bit)
// Ten brightness steps per warmth row, starting eight bytes after 0x3c78d4c4
// in the vendor image. Each step holds cool/warm PWM followed by cool/warm current.
// The final two warm-only steps extend the recovered ramp up to its warm PWM limit.
namespace {
constexpr uint8_t PICCO_FL_LUT[10][10][4] = {
    {{1, 0, 24, 0},
     {14, 0, 31, 0},
     {34, 0, 31, 0},
     {55, 0, 31, 0},
     {75, 0, 31, 0},
     {95, 0, 31, 0},
     {116, 0, 31, 0},
     {136, 0, 31, 0},
     {157, 0, 31, 0},
     {177, 0, 31, 0}},
    {{1, 1, 19, 0},
     {10, 3, 31, 1},
     {30, 1, 31, 8},
     {50, 1, 31, 19},
     {71, 8, 31, 31},
     {91, 28, 31, 31},
     {112, 48, 31, 31},
     {132, 69, 31, 31},
     {152, 89, 31, 31},
     {173, 110, 31, 31}},
    {{1, 3, 17, 2},
     {5, 1, 31, 10},
     {25, 1, 31, 22},
     {46, 12, 31, 31},
     {66, 32, 31, 31},
     {86, 53, 31, 31},
     {107, 73, 31, 31},
     {127, 94, 31, 31},
     {148, 114, 31, 31},
     {168, 134, 31, 31}},
    {{1, 2, 14, 7},
     {1, 1, 29, 18},
     {20, 6, 31, 31},
     {40, 27, 31, 31},
     {61, 47, 31, 31},
     {81, 67, 31, 31},
     {101, 88, 31, 31},
     {122, 108, 31, 31},
     {142, 129, 31, 31},
     {162, 149, 31, 31}},
    {{2, 1, 10, 12},
     {1, 1, 23, 26},
     {13, 16, 31, 31},
     {34, 37, 31, 31},
     {54, 57, 31, 31},
     {74, 78, 31, 31},
     {95, 98, 31, 31},
     {115, 118, 31, 31},
     {136, 139, 31, 31},
     {156, 159, 31, 31}},
    {{1, 2, 7, 16},
     {1, 4, 17, 31},
     {5, 24, 31, 31},
     {26, 45, 31, 31},
     {46, 65, 31, 31},
     {66, 86, 31, 31},
     {87, 106, 31, 31},
     {107, 126, 31, 31},
     {128, 147, 31, 31},
     {148, 167, 31, 31}},
    {{3, 1, 3, 21},
     {2, 11, 11, 31},
     {1, 31, 25, 31},
     {15, 51, 31, 31},
     {36, 72, 31, 31},
     {56, 92, 31, 31},
     {76, 113, 31, 31},
     {97, 133, 31, 31},
     {117, 153, 31, 31},
     {138, 174, 31, 31}},
    {{2, 1, 0, 26},
     {2, 16, 5, 31},
     {2, 37, 14, 31},
     {1, 57, 31, 31},
     {21, 77, 31, 31},
     {42, 98, 31, 31},
     {62, 118, 31, 31},
     {82, 138, 31, 31},
     {103, 159, 31, 31},
     {123, 179, 31, 31}},
    {{1, 1, 0, 26},
     {1, 21, 0, 31},
     {1, 41, 4, 31},
     {1, 62, 12, 31},
     {1, 82, 26, 31},
     {17, 102, 31, 31},
     {37, 123, 31, 31},
     {58, 143, 31, 31},
     {78, 164, 31, 31},
     {98, 184, 31, 31}},
    {{0, 5, 0, 31},
     {0, 25, 0, 31},
     {0, 46, 0, 31},
     {0, 66, 0, 31},
     {0, 86, 0, 31},
     {0, 107, 0, 31},
     {0, 127, 0, 31},
     {0, 147, 0, 31},
     {0, 167, 0, 31},
     {0, 184, 0, 31}},
};
}  // namespace

bool FrontlightManager::piccoWrite(const uint8_t reg, const uint8_t value) {
  const auto& cfg = BoardConfig::ACTIVE.i2cFrontlight;
  Wire.beginTransmission(cfg.address);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

bool FrontlightManager::piccoUpdate(const uint8_t reg, const uint8_t mask, const uint8_t value) {
  const auto& cfg = BoardConfig::ACTIVE.i2cFrontlight;
  Wire.beginTransmission(cfg.address);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(cfg.address, static_cast<uint8_t>(1), static_cast<uint8_t>(true)) != 1) return false;
  const uint8_t current = Wire.read();
  return piccoWrite(reg, static_cast<uint8_t>((current & ~mask) | (value & mask)));
}

bool FrontlightManager::configurePicco() {
  // The LM3630A-style controller needs time to leave software sleep before
  // brightness/current writes (also used by the Linux lm3630a driver). Only
  // pay this settling delay on the first on after boot/off, not slider ticks.
  if (!piccoUpdate(0x00, 0x80, 0x00)) {
    LOG_ERR("FrontlightMgr", "Picco frontlight wake failed");
    return false;
  }
  delay(2);
  // Recovered power-on sequence (FUN_42008cc4): filter/mode/config registers.
  bool ok = piccoWrite(0x50, 0x03);
  ok = piccoUpdate(0x01, 0x07, 0x00) && ok;
  ok = piccoWrite(0x02, 0x38) && ok;
  _i2cConfigured = ok;
  if (!ok) LOG_ERR("FrontlightMgr", "Picco frontlight configuration failed");
  return ok;
}

void FrontlightManager::applyPicco() {
  if (_brightness == 0) {
    // Off: clear both channel-enable bits, then set reg0 bit 7 (standby), as
    // stock's sleep path FUN_42008f64 does. The on path clears it again.
    piccoUpdate(0x00, 0x14, 0x00);
    piccoUpdate(0x00, 0x0b, 0x00);
    piccoUpdate(0x00, 0x80, 0x80);
    _i2cConfigured = false;
    return;
  }
  if (!_i2cConfigured && !configurePicco()) return;

  // Spend more of the slider on low light, where a change is easiest to see.
  const float brightness = (_brightness - 1) / 99.0f;
  const float step = 9.0f * brightness * std::sqrt(brightness);
  const float warmth = (9 * _warmPercent) / 100.0f;
  const int b = step >= 9 ? 8 : static_cast<int>(step);
  const int w = warmth >= 9 ? 8 : static_cast<int>(warmth);
  const float bf = step - b;
  const float wf = warmth - w;
  const auto blend = [&](int field) {
    const float lo = (1 - bf) * PICCO_FL_LUT[w][b][field] + bf * PICCO_FL_LUT[w][b + 1][field];
    const float hi = (1 - bf) * PICCO_FL_LUT[w + 1][b][field] + bf * PICCO_FL_LUT[w + 1][b + 1][field];
    return static_cast<uint8_t>((1 - wf) * lo + wf * hi + 0.5f);
  };
  // Both channels stay on (PWM >= 1) for warmth 1-99%; a channel switches off
  // only at 0% (warm) or 100% (cool). Even PWM 1 / current 0 is visibly lit,
  // so switching a channel off mid-slider, where its blended PWM rounds to 0,
  // was a colour jump at every brightness (e.g. warmth 94->95%).
  const bool coolOn = _warmPercent < 100;
  const bool warmOn = _warmPercent > 0;
  const uint8_t coolPwm = coolOn ? std::max<uint8_t>(blend(0), 1) : 0;
  const uint8_t warmPwm = warmOn ? std::max<uint8_t>(blend(1), 1) : 0;
  const uint8_t coolCur = coolOn ? blend(2) : 0;
  const uint8_t warmCur = warmOn ? blend(3) : 0;

  piccoWrite(0x03, coolPwm);  // cool brightness
  piccoWrite(0x04, warmPwm);  // warm brightness
  piccoUpdate(0x05, 0x1f, coolCur);
  piccoUpdate(0x06, 0x1f, warmCur);
  piccoUpdate(0x00, 0x14, coolPwm ? 0x04 : 0x00);  // cool channel enable
  piccoUpdate(0x00, 0x0b, warmPwm ? 0x02 : 0x00);  // warm channel enable
}
#endif

void FrontlightManager::apply() {
  const auto& fl = BoardConfig::ACTIVE.frontlight;
  if (!_begun) return;
#if FREEINK_DEVICE_PICCO
  if (BoardConfig::ACTIVE.board == BoardConfig::Board::Picco &&
      BoardConfig::ACTIVE.i2cFrontlight.controller == BoardConfig::I2cFrontlightController::PiccoDualLed) {
    applyPicco();
    return;
  }
#endif
  if (fl.viaPm1Pwm) {
    pm1FrontlightWrite(_brightness);
    return;
  }
  if (fl.gpio == BoardConfig::PIN_UNASSIGNED) return;

  const uint32_t full = maxDuty(fl.pwmResolutionBits);
  const bool dual = fl.gpioWarm != BoardConfig::PIN_UNASSIGNED;

  // Convert brightness to PWM precision BEFORE splitting it between channels.
  // Splitting integer percentages first loses both fractional parts at low
  // levels: brightness=1, warmth=50 previously became cool=0% + warm=0%.
  // Splitting the total duty also keeps cool+warm equal to the requested total.
  uint32_t totalDuty = 0;
  if (_useLevel && _brightnessLevel > 0) {
    const uint32_t n = static_cast<uint32_t>(_brightnessLevel - 1u);
    totalDuty = 1u + (n * n * (full - 1u)) / (254u * 254u);
  } else if (!_useLevel) {
    totalDuty = (static_cast<uint32_t>(_brightness) * full + 50u) / 100u;
  }
  uint32_t warmDuty = 0;
  uint32_t coolDuty = totalDuty;
  if (dual) {
    warmDuty = (totalDuty * _warmPercent + 50u) / 100u;
    coolDuty = totalDuty - warmDuty;
  }
#ifdef FREEINK_FRONTLIGHT_LS
  updateLsKeepAlive(totalDuty != 0);
#endif
  writeChannel(fl.gpio, LEDC_CH_COOL, physicalDuty(coolDuty, full, fl.activeHigh));

  if (dual) {
    writeChannel(fl.gpioWarm, LEDC_CH_WARM, physicalDuty(warmDuty, full, fl.activeHigh));
  }
}

#ifdef FREEINK_FRONTLIGHT_LS
void FrontlightManager::updateLsKeepAlive(const bool lit) {
  // Refcounted, so strictly transition-edged: one +1 while lit, returned at 0.
  // Skipped when the attach failed (see begin()) — the driver never took its
  // +1 there, and RC_FAST keep-alive is moot without a working LS channel.
  if (!_lsAttachOk || lit == _lsKeepAliveArmed) return;
  esp_sleep_sub_mode_config(ESP_SLEEP_DIG_USE_RC_FAST_MODE, lit);
  _lsKeepAliveArmed = lit;
}
#endif
#endif

void FrontlightManager::setBrightness(uint8_t percent) {
#if FREEINK_CAP_FRONTLIGHT
  if (percent > 100) percent = 100;
  _brightness = percent;
  _brightnessLevel = (static_cast<uint16_t>(percent) * 255u) / 100u;
  _useLevel = false;
  if (percent > 0) _lastBrightness = percent;
  apply();
#else
  (void)percent;
#endif
}

void FrontlightManager::setBrightnessLevel(uint8_t level) {
#if FREEINK_CAP_FRONTLIGHT
  _brightnessLevel = level;
  _brightness = (static_cast<uint16_t>(level) * 100u) / 255u;
  _useLevel = true;
  apply();
#else
  (void)level;
#endif
}

void FrontlightManager::off() { setBrightness(0); }
void FrontlightManager::on() { setBrightness(_lastBrightness); }

void FrontlightManager::setColorTemperature(uint8_t warmPercent) {
#if FREEINK_CAP_FRONTLIGHT
  _warmPercent = warmPercent > 100 ? 100 : warmPercent;
  // Only re-drives hardware when a warm channel exists; on single-channel boards this just
  // records the request (apply() ignores _warmPercent without a second channel).
  apply();
#else
  (void)warmPercent;
#endif
}

#include "BatteryMonitor.h"

#include <Arduino.h>
#include <BoardConfig.h>
#include <M5Pm1.h>
#include <esp_idf_version.h>
#if ESP_IDF_VERSION_MAJOR < 5
#include <esp_adc_cal.h>
#endif

#include <algorithm>
#include <cmath>

#if FREEINK_BATTERY_I2C_GAUGE
#include <Wire.h>

// Minimal, dependency-free I2C fuel-gauge read for boards that carry one (e.g.
// LilyGo T5 S3: BQ27220 gauge + BQ25896 charger). Standard TI command registers;
// the gauge reports true battery state, so no ADC pin or divider is involved.
// Addresses/pins come from BoardConfig::ACTIVE.batteryGauge.
namespace {
constexpr uint8_t BQ27220_VOLTAGE = 0x08;          // battery voltage, mV (u16 LE)
constexpr uint8_t BQ27220_CURRENT = 0x0C;          // average current, signed mA (i16 LE)
constexpr uint8_t BQ27220_STATE_OF_CHARGE = 0x2C;  // SoC, percent (u16 LE)
constexpr uint8_t BQ25896_REG_STATUS = 0x0B;       // CHRG_STAT in bits [4:3]
constexpr uint8_t SGM41562_REG_STATUS = 0x08;      // CHRG_STAT [4:3]; bit 1 = input present (stock)
constexpr uint8_t SGM41562_REG_BATFET = 0x06;      // bit 5 = BATFET off (ship mode)
// Awinic AW32001 (some retail Picco units, in place of the SGM41562 at 0x03).
// Datasheet AW32001A V1.0: 7-bit address 0x49; REG0A chip ID (reset value 0x49);
// REG08 system status with CHG_STAT [4:3] and PG_STAT bit 1, the same layout the
// SGM41562 decode reads. Only REG08 is read; nothing is written to this part.
constexpr uint8_t AW32001_ADDR = 0x49;
constexpr uint8_t AW32001_REG_CHIP_ID = 0x0A;
constexpr uint8_t AW32001_CHIP_ID = 0x49;

// The gauge's I2C controller (Wire or Wire1) per BoardConfig. On single-bus SoCs
// (ESP32-C3, SOC_I2C_NUM == 1) Wire1 doesn't exist, so always use Wire there.
TwoWire& gaugeWire() {
#if SOC_I2C_NUM > 1
  if (BoardConfig::ACTIVE.batteryGauge.i2cBus == 1) return Wire1;
#endif
  return Wire;
}

bool g_wireReady = false;
void ensureWire() {
  if (g_wireReady) return;
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  gaugeWire().begin(g.i2cSda, g.i2cScl, g.i2cHz);
  g_wireReady = true;
}

bool readReg16(uint8_t addr, uint8_t reg, uint16_t& out) {
  if (addr == 0) return false;
  ensureWire();
  TwoWire& w = gaugeWire();
  w.beginTransmission(addr);
  w.write(reg);
  if (w.endTransmission(false) != 0) return false;
  if (w.requestFrom(addr, static_cast<uint8_t>(2), static_cast<uint8_t>(true)) < 2) return false;
  const uint8_t lo = w.read();
  const uint8_t hi = w.read();
  out = static_cast<uint16_t>(lo) | (static_cast<uint16_t>(hi) << 8);
  return true;
}

bool readReg8(uint8_t addr, uint8_t reg, uint8_t& out) {
  if (addr == 0) return false;
  ensureWire();
  TwoWire& w = gaugeWire();
  w.beginTransmission(addr);
  w.write(reg);
  if (w.endTransmission(false) != 0) return false;
  if (w.requestFrom(addr, static_cast<uint8_t>(1), static_cast<uint8_t>(true)) < 1) return false;
  out = w.read();
  return true;
}

bool writeReg8(uint8_t addr, uint8_t reg, uint8_t val) {
  if (addr == 0) return false;
  ensureWire();
  TwoWire& w = gaugeWire();
  w.beginTransmission(addr);
  w.write(reg);
  w.write(val);
  return w.endTransmission(true) == 0;
}

// The charger actually on the bus. A profile's SGM41562 is checked once: when it
// does not answer and an AW32001 does (chip ID 0x49 at 0x49), status reads go to
// the AW32001 instead, so every poll stops failing against an empty address.
struct ActiveCharger {
  bool resolved = false;
  uint8_t addr = 0;
  BoardConfig::ChargerType type = BoardConfig::ChargerType::Bq25896;
};
ActiveCharger activeChargerState;

const ActiveCharger& activeCharger() {
  ActiveCharger& c = activeChargerState;
  if (c.resolved) return c;
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  c.addr = g.chargerAddr;
  c.type = g.chargerType;
  if (g.chargerAddr != 0 && g.chargerType == BoardConfig::ChargerType::Sgm41562) {
    uint8_t probe = 0;
    if (!readReg8(g.chargerAddr, SGM41562_REG_STATUS, probe) &&
        readReg8(AW32001_ADDR, AW32001_REG_CHIP_ID, probe) && probe == AW32001_CHIP_ID) {
      c.addr = AW32001_ADDR;
      c.type = BoardConfig::ChargerType::Aw32001;
    }
  }
  c.resolved = true;
  return c;
}

// One I2C write per word: the X3's BQ27220 ignores a Control() subcommand split in two.
bool writeReg16(uint8_t addr, uint8_t reg, uint16_t val) {
  ensureWire();
  TwoWire& w = gaugeWire();
  delayMicroseconds(66);  // BQ27220 bus-free time between transactions
  w.beginTransmission(addr);
  w.write(reg);
  w.write(static_cast<uint8_t>(val & 0xFF));
  w.write(static_cast<uint8_t>(val >> 8));
  return w.endTransmission(true) == 0;
}

// --- BQ27220 Design Capacity -------------------------------------------------
// TRM SLUUBD4A 6.1: unseal, full access, CONFIG UPDATE, checksummed Data Memory
// writes, exit with reinit, seal. The X3's gauge ignores keys sent back to back,
// so they go 1.5 s apart.
constexpr uint8_t BQ27220_CONTROL = 0x00;
constexpr uint8_t BQ27220_FULL_CHARGE_CAPACITY = 0x12;
constexpr uint8_t BQ27220_OPERATION_STATUS = 0x3A;  // CFGUPDATE bit 10, SEC[1:0] bits 2:1
constexpr uint8_t BQ27220_DESIGN_CAPACITY = 0x3C;
constexpr uint8_t BQ27220_MAC_CONTROL = 0x3E;
constexpr uint8_t BQ27220_MAC_DATA = 0x40;
constexpr uint8_t BQ27220_MAC_DATA_SUM = 0x60;  // MACDataLen() in the high byte
constexpr uint16_t BQ27220_DM_LEARNED_FCC = 0x929D;
constexpr uint16_t BQ27220_DM_DESIGN_CAPACITY = 0x929F;
// Unseal, full access, ENTER_CFG_UPDATE.
constexpr uint16_t BQ27220_UNLOCK[] = {0x0414, 0x3672, 0xFFFF, 0xFFFF, 0x0090};

struct Bq27220Load {
  uint8_t step = 0;  // 0 check, 1-5 BQ27220_UNLOCK, 6 Learned FCC, 7 Design Capacity, 8 exit, 9 done
  bool cfg = false;
  bool wrote = false;
  unsigned long at = 0;
  unsigned long since = 0;
};
Bq27220Load bq27220Load;

// A learning cycle moves Learned Full Charge Capacity at most 256 mAh down (TRM
// 1.1.3), so one learned against TI's 3000 mAh default stays far above a small cell.
bool bq27220TooHigh(const uint16_t learned, const uint16_t mah) { return learned > mah + mah / 4; }

// Replaces TI's default Design Capacity, or a Learned FCC that is too high, in one
// big-endian word, adjusting the block checksum by the bytes that change.
bool bq27220WriteParam(const uint8_t addr, const uint16_t address, const uint16_t mah) {
  uint16_t old = 0;
  uint16_t sum = 0;
  if (!writeReg16(addr, BQ27220_MAC_CONTROL, address)) return false;
  delay(10);
  if (!readReg16(addr, BQ27220_MAC_DATA, old) || !readReg16(addr, BQ27220_MAC_DATA_SUM, sum)) return false;
  const uint16_t value = __builtin_bswap16(old);
  if (address == BQ27220_DM_LEARNED_FCC ? !bq27220TooHigh(value, mah) : value != 3000) return true;
  bq27220Load.wrote = true;
  sum = (sum & 0xFF00) | static_cast<uint8_t>(sum + (old & 0xFF) + (old >> 8) - (mah & 0xFF) - (mah >> 8));
  // Reading MACDataSum() moves the X3's gauge to the next block: select this one again.
  if (!writeReg16(addr, BQ27220_MAC_CONTROL, address)) return false;
  delay(10);
  return writeReg16(addr, BQ27220_MAC_DATA, __builtin_bswap16(mah)) && writeReg16(addr, BQ27220_MAC_DATA_SUM, sum);
}

bool bq27220LoadStep(const uint8_t addr, const uint16_t mah, const unsigned long now) {
  Bq27220Load& s = bq27220Load;
  if (s.step == 9 || static_cast<long>(now - s.at) < 0) return s.step != 9;
  const auto next = [&](const uint8_t step, const unsigned long gap) {
    s.step = step;
    s.at = now + gap;
    return true;
  };
  // Leaves CONFIG UPDATE (with reinit once a block was written), then seals.
  const auto close = [&] {
    if (s.cfg) {
      s.cfg = false;
      s.since = now;
      if (writeReg16(addr, BQ27220_CONTROL, s.wrote ? 0x0091 : 0x0092)) return next(8, 500);
    }
    writeReg16(addr, BQ27220_CONTROL, 0x0030);
    s.step = 9;
    return false;
  };
  uint16_t status = 0;
  if (s.step == 0) {
    uint16_t dc = 0;
    uint16_t fcc = 0;
    s.step = 9;
    if (!readReg16(addr, BQ27220_DESIGN_CAPACITY, dc) || !readReg16(addr, BQ27220_OPERATION_STATUS, status)) {
      return false;
    }
    s.cfg = status & 0x0400;
    const uint8_t security = (status >> 1) & 3;
    if (dc == mah && (s.cfg || security != 3)) {
      s.wrote = true;  // an earlier load was cut short
      return close();
    }
    if (dc == mah ? !readReg16(addr, BQ27220_FULL_CHARGE_CAPACITY, fcc) || !bq27220TooHigh(fcc, mah) : dc != 3000) {
      return false;
    }
    s.step = security == 3 ? 1 : security == 1 ? 5 : 3;
  }
  if (s.step <= 5) {
    s.cfg |= s.step == 5;
    s.since = now;
    if (!writeReg16(addr, BQ27220_CONTROL, BQ27220_UNLOCK[s.step - 1])) return close();
    return next(s.step + 1, s.step == 5 ? 500 : 1500);
  }
  if (s.step == 6 || s.step == 8) {
    const bool reached =
        readReg16(addr, BQ27220_OPERATION_STATUS, status) && ((status & 0x0400) != 0) == (s.step == 6);
    if (!reached && now - s.since < 5000) return next(s.step, 500);
    // Learned FCC first, Design Capacity half a second later: the X3's gauge can miss
    // a block select sent right after a block write. If anything fails, Design
    // Capacity still reads 3000 or FullChargeCapacity() too high, and the next start retries.
    if (s.step == 6 && reached && bq27220WriteParam(addr, BQ27220_DM_LEARNED_FCC, mah)) return next(7, 500);
  } else {
    bq27220WriteParam(addr, BQ27220_DM_DESIGN_CAPACITY, mah);
  }
  return close();
}

// --- CW2017 (CellWise) fuel gauge -------------------------------------------
// Register map + init recovered from the Xteink X4 Pro OEM firmware (the
// XTEink::Cw2017PowerHal class in app1) via Ghidra. Unlike the BQ27220, the CW2017
// reports 0% until a matching 80-byte BATINFO battery profile is resident, so init
// must verify/upload one before SoC reads mean anything.
constexpr uint8_t CW2017_REG_VERSION = 0x00;  // running state in (ver & 0xFD) == 0x0D
constexpr uint8_t CW2017_REG_VCELL_H = 0x02;  // 14-bit VCELL, big-endian over 0x02/0x03
constexpr uint8_t CW2017_REG_SOC = 0x04;      // integer percent (0x05 = fraction, unused)
constexpr uint8_t CW2017_REG_MODE = 0x08;     // soft-reset / sleep control
constexpr uint8_t CW2017_REG_CONFIG = 0x0B;   // bit7 = profile-loaded / update-enable
constexpr uint8_t CW2017_REG_BATINFO = 0x10;  // 80-byte profile spans 0x10..0x5F

// The exact BATINFO profile the OEM uploads (app1 table @ DROM 0x3c5d8d00). This is
// battery-model-specific; it is the profile for the X4 Pro's cell.
constexpr uint8_t CW2017_BATINFO[80] = {
    0x50, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xaa, 0xbf, 0xb5, 0xb4, 0xa4, 0x9c, 0xeb, 0xe2,
    0xdf, 0xe5, 0xca, 0xa0, 0x8a, 0x62, 0x53, 0x48, 0x40, 0x3a, 0x32, 0xb1, 0xae, 0xda, 0xb5, 0xff,
    0xff, 0xff, 0xe8, 0xdb, 0xd9, 0xd6, 0xd4, 0xd2, 0xd0, 0xcb, 0xc3, 0xbc, 0x9e, 0x87, 0x7b, 0x71,
    0x72, 0x7c, 0x8c, 0xa3, 0xb7, 0xc8, 0xa5, 0x4f, 0x00, 0x00, 0xab, 0x02, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x23};

// Soft-reset: MODE 0xF0 -> 0x30 -> 0x00, 20 ms apart (OEM FUN_4215042c).
void cw2017Reset(uint8_t addr) {
  writeReg8(addr, CW2017_REG_MODE, 0xF0);
  delay(20);
  writeReg8(addr, CW2017_REG_MODE, 0x30);
  delay(20);
  writeReg8(addr, CW2017_REG_MODE, 0x00);
  delay(20);
}

// One-shot: make sure a valid BATINFO profile is loaded. Wakes/resets the gauge if it
// isn't running, then uploads+enables the profile only if the resident bytes don't
// already match (the OEM leaves it resident across warm boots, so this is usually a
// verify-only no-op). Bounded polling so a cold gauge can't stall boot.
void cw2017EnsureProfile(uint8_t addr) {
  uint8_t ver = 0;
  if (!readReg8(addr, CW2017_REG_VERSION, ver)) return;  // gauge absent; nothing to do
  if ((ver & 0xFD) != 0x0D) cw2017Reset(addr);

  uint8_t cfg = 0;
  if (readReg8(addr, CW2017_REG_CONFIG, cfg) && (cfg & 0x80)) {
    bool match = true;
    for (uint8_t i = 0; i < sizeof(CW2017_BATINFO); ++i) {
      uint8_t b = 0;
      if (!readReg8(addr, static_cast<uint8_t>(CW2017_REG_BATINFO + i), b) || b != CW2017_BATINFO[i]) {
        match = false;
        break;
      }
    }
    if (match) return;  // correct profile already loaded
  }

  for (uint8_t i = 0; i < sizeof(CW2017_BATINFO); ++i) {
    writeReg8(addr, static_cast<uint8_t>(CW2017_REG_BATINFO + i), CW2017_BATINFO[i]);
  }
  writeReg8(addr, CW2017_REG_CONFIG, 0x80);  // update-enable (bit7); alert threshold = 0
  delay(20);
  cw2017Reset(addr);
  for (int i = 0; i < 50; ++i) {  // ~1 s cap for the SoC to become valid
    uint8_t soc = 0;
    if (readReg8(addr, CW2017_REG_SOC, soc) && soc <= 100) break;
    delay(20);
  }
}

// SoC (0..100) from the active gauge, dispatched by type. false on I2C failure.
bool readGaugeSoc(uint16_t& out) {
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  if (g.gaugeType == BoardConfig::GaugeType::Cw2017) {
    static bool inited = false;
    if (!inited) {
      cw2017EnsureProfile(g.gaugeAddr);
      inited = true;
    }
    uint8_t soc = 0;
    if (!readReg8(g.gaugeAddr, CW2017_REG_SOC, soc)) return false;
    out = soc > 100 ? 100 : soc;
    return true;
  }
  uint16_t soc = 0;
  if (!readReg16(g.gaugeAddr, BQ27220_STATE_OF_CHARGE, soc)) return false;
  out = soc > 100 ? 100 : soc;
  return true;
}

// Battery voltage (mV) from the active gauge, dispatched by type. false on failure.
bool readGaugeMillivolts(uint16_t& out) {
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  if (g.gaugeType == BoardConfig::GaugeType::Cw2017) {
    uint8_t hi = 0, lo = 0;
    if (!readReg8(g.gaugeAddr, CW2017_REG_VCELL_H, hi)) return false;
    if (!readReg8(g.gaugeAddr, static_cast<uint8_t>(CW2017_REG_VCELL_H + 1), lo)) return false;
    const uint16_t raw14 = static_cast<uint16_t>((hi & 0x3F) << 8) | lo;
    out = static_cast<uint16_t>((raw14 * 5 + 8) >> 4);  // OEM formula (~0.3125 mV/LSB, rounded)
    return true;
  }
  uint16_t mv = 0;
  if (!readReg16(g.gaugeAddr, BQ27220_VOLTAGE, mv)) return false;
  out = mv;
  return true;
}

uint8_t chargerStatusReg() {
  return activeCharger().type == BoardConfig::ChargerType::Bq25896 ? BQ25896_REG_STATUS : SGM41562_REG_STATUS;
}

// CHRG_STAT [4:3] from the charger IC: 01 pre-charge or 10 fast-charge means
// charging (11 = charge done). `known` is false with no charger or a failed read.
bool readChargerCharging(bool& known) {
  const auto& c = activeCharger();
  uint8_t status = 0;
  known = c.addr != 0 && readReg8(c.addr, chargerStatusReg(), status);
  if (!known) return false;
  const uint8_t chrg = (status >> 3) & 0x03;
  return chrg == 0x01 || chrg == 0x02;
}

// Charging state for an I2C-gauge board, from the active board's gauge config.
// Two sources, in order of preference:
//   1. A dedicated charger IC (BQ25896): CHRG_STAT in REG0B[4:3] — 01 pre-charge
//      or 10 fast-charge means charging. Used by LilyGo T5 S3.
//   2. Gauge-native fallback (BQ27220 Current(), signed mA): current flowing INTO
//      the battery (> 0) means charging. Lets boards with a gauge but NO charger
//      IC — e.g. Xteink X3 — still report charge status. Current() is used rather
//      than the BatteryStatus DSG bit because DSG also clears during rest, so it
//      can't tell "charging" from "idle"; the current sign can.
// `known` is set false only when neither source responds (transient I2C failure or
// a board with neither gaugeAddr nor chargerAddr).
bool readGaugeCharging(bool& known) {
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  // CW2017 has no current register and the X4 Pro has no charger IC on this bus, so
  // charging state is not observable from the gauge (the OEM infers it elsewhere).
  if (g.gaugeType == BoardConfig::GaugeType::Cw2017) {
    known = false;
    return false;
  }
  const bool charging = readChargerCharging(known);
  if (known) return charging;
  uint16_t raw = 0;
  if (readReg16(g.gaugeAddr, BQ27220_CURRENT, raw)) {
    known = true;
    return static_cast<int16_t>(raw) > 0;
  }
  known = false;
  return false;
}

// External-power presence from the charger IC, out of the SAME REG0B read that
// readGaugeCharging() uses for CHRG_STAT:
//   VBUS_STAT [7:5] — 000 no input, 001 USB host SDP, 010 USB CDP, 011 adapter,
//                     111 OTG (we are SOURCING power, not receiving it)
//   PG_STAT   [2]   — power good
// Anything but "no input" and "OTG" means a cable is supplying us. Unlike
// charge state this stays true at 100%, which is exactly the case that makes
// charge-based USB inference wrong.
//
// Only the BQ25896 answers this. The BQ27220 gauge measures the BATTERY, not
// the input rail, so there is deliberately no gauge fallback here — reporting
// "no external power" from a gauge that cannot see the input would be a lie.
bool readChargerExternalPower(bool& known) {
  const auto& c = activeCharger();
  if (c.addr == 0) {
    known = false;
    return false;
  }
  uint8_t status = 0;
  if (!readReg8(c.addr, chargerStatusReg(), status)) {
    known = false;
    return false;
  }
  known = true;
  // Stock (FUN_4200a124 -> FUN_42011620) treats REG08 bit 1 as "USB present"
  // (AW32001: PG_STAT, the same bit).
  if (c.type != BoardConfig::ChargerType::Bq25896) return (status & 0x02) != 0;
  const uint8_t vbus = (status >> 5) & 0x07;
  const bool powerGood = (status & 0x04) != 0;
  return (vbus != 0x00 && vbus != 0x07) || powerGood;
}
}  // namespace
#endif  // FREEINK_BATTERY_I2C_GAUGE

namespace {
#if FREEINK_DEVICE_PICCO && FREEINK_BATTERY_I2C_GAUGE
// Onyx Picco: a high-voltage cell (stock programs the charger to 4.35 V), so the
// generic Li-ion curve reads 100% for the first stretch of discharge. These are
// the stock firmware's tables (build 2912, DROM 0x3c823ce8 / 0x3c823d3c): battery
// mV at 100%, 95%, ... 0%, one for charging (terminal voltage runs high under
// charge current) and one for discharging. Interpolated like stock.
constexpr uint16_t PICCO_CHARGING_MV[21] = {4305, 4305, 4300, 4290, 4235, 4187, 4124, 4078, 4045, 4013, 3984,
                                            3961, 3941, 3923, 3906, 3894, 3876, 3840, 3805, 3760, 3500};
constexpr uint16_t PICCO_DISCHARGING_MV[21] = {4305, 4229, 4171, 4118, 4065, 4019, 3955, 3915, 3876, 3841, 3812,
                                               3786, 3764, 3745, 3730, 3717, 3697, 3667, 3636, 3565, 3300};

uint16_t piccoPercent(uint16_t mv, bool charging) {
  const uint16_t* t = charging ? PICCO_CHARGING_MV : PICCO_DISCHARGING_MV;
  if (mv == 0 || mv <= t[20]) return 0;  // 0 mV = failed read, never "full"
  if (mv >= t[0]) return 100;
  uint16_t pct = 0;
  for (uint8_t i = 1; i <= 20; ++i) {
    if (mv < t[i]) continue;
    const uint16_t hi = t[i - 1], lo = t[i];
    // The charging table has the same voltage for 95% and 100%. Span that
    // duplicate anchor from 90% to 100%, rather than jumping 94% -> 100%
    // (Free-Ink 19767de).
    const uint16_t span = hi == t[0] ? 5 * i : 5;
    pct = static_cast<uint16_t>(100 - 5 * i + (hi > lo ? span * (mv - lo) / (hi - lo) : span));
    break;
  }
  return pct;
}
#endif

// Percentage for an ADC-measured battery voltage on the active board.
uint16_t adcPercentFromMillivolts(uint16_t millivolts) {
#if FREEINK_DEVICE_PICCO && FREEINK_BATTERY_I2C_GAUGE
  if (BoardConfig::isPicco()) {
    bool known = false;
    const bool charging = readChargerCharging(known);
    return piccoPercent(millivolts, known && charging);
  }
#endif
  return BatteryMonitor::percentageFromMillivolts(millivolts);
}
}  // namespace

namespace {
constexpr uint8_t M5PM1_REG_PWR_SRC = 0x04;
constexpr uint8_t M5PM1_REG_VREF_L = 0x20;
constexpr uint8_t M5PM1_PWR_SRC_5VIN = 1u << 0;
constexpr uint8_t M5PM1_PWR_SRC_5VINOUT = 1u << 1;

uint16_t readLe16(const uint8_t* bytes) {
  return static_cast<uint16_t>(bytes[0]) | (static_cast<uint16_t>(bytes[1]) << 8);
}
}  // namespace

BatteryMonitor::BatteryMonitor()
    : BatteryMonitor(BoardConfig::ACTIVE.batteryAdc, BoardConfig::ACTIVE.batteryDividerMultiplier,
                     BoardConfig::ACTIVE.batteryChargeStatus) {}

BatteryMonitor::BatteryMonitor(int8_t adcPin, float dividerMultiplier, int8_t chargeStatusPin)
    : _adcPin(adcPin), _dividerMultiplier(dividerMultiplier), _chargeStatusPin(chargeStatusPin) {
  if (_chargeStatusPin >= 0) {
    pinMode(_chargeStatusPin, INPUT_PULLUP);
  }
}

bool BatteryMonitor::hasAdcBackend() const {
  return _adcPin >= 0;
}

bool BatteryMonitor::hasGaugeBackend() const {
#if FREEINK_BATTERY_I2C_GAUGE
  return BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0;
#else
  return false;
#endif
}

bool BatteryMonitor::hasM5Pm1Backend() const {
  return BoardConfig::isM5StackPaperColor() || BoardConfig::isPaperMono();
}

uint16_t BatteryMonitor::readPercentage() const {
#if FREEINK_BATTERY_I2C_GAUGE
  // Runtime, per active profile: gauge boards (X3, LilyGo, X4 Pro) read SoC over I2C;
  // ADC boards (X4) in the same binary fall through to the divider path below.
  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    uint16_t soc = 0;
    if (!readGaugeSoc(soc)) return 0;
    return soc;
  }
#endif
  if (hasM5Pm1Backend()) {
    Status status;
    if (readM5Pm1Status(status) && status.percentageKnown) return status.percentage;
    return 0;
  }
  if (!hasAdcBackend()) return 0;
  return adcPercentFromMillivolts(readMillivolts());
}

bool BatteryMonitor::readPercentageChecked(uint16_t& out) const {
#if FREEINK_BATTERY_I2C_GAUGE
  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    uint16_t soc = 0;
    if (!readGaugeSoc(soc)) return false;
    out = soc;
    return true;
  }
#endif
  if (hasM5Pm1Backend()) {
    Status status;
    if (!readM5Pm1Status(status) || !status.percentageKnown) return false;
    out = status.percentage;
    return true;
  }
  if (!hasAdcBackend()) return false;
  out = adcPercentFromMillivolts(readMillivolts());
  return true;
}

bool BatteryMonitor::enterShipMode() {
#if FREEINK_BATTERY_I2C_GAUGE
  // SGM41562 only: the AW32001's ship-mode bits are not confirmed, so it is left alone.
  const auto& c = activeCharger();
  if (c.addr == 0 || c.type != BoardConfig::ChargerType::Sgm41562) return false;
  uint8_t v = 0;
  if (!readReg8(c.addr, SGM41562_REG_BATFET, v)) return false;
  return writeReg8(c.addr, SGM41562_REG_BATFET, v | 0x20);
#else
  return false;
#endif
}

bool BatteryMonitor::configureCharger() {
#if FREEINK_BATTERY_I2C_GAUGE
  // SGM41562 only: the stock steps are its register values, not the AW32001's,
  // so an AW32001 keeps its own power-on charge settings.
  const auto& c = activeCharger();
  if (c.addr == 0 || c.type != BoardConfig::ChargerType::Sgm41562) return false;
  uint8_t gate = 0xFF;
  if (!readReg8(c.addr, 0x0B, gate) || gate != 0) return false;
  // {register, mask, value}, in stock order (FUN_4200a2d0, build 2912).
  static const uint8_t steps[][3] = {
      {0x05, 0x60, 0x00},  // FUN_4200a1dc(0)
      {0x02, 0x7F, 0x3E},
      {0x06, 0x80, 0x80},  // FUN_4200a1c0(1)
      {0x01, 0x08, 0x00},  // FUN_4200a17c(1)
      {0x04, 0xFE, 0xAA},  // FUN_4200a260(4350): charge voltage code 85 = 4.35 V
      {0x0C, 0x02, 0x00},  // FUN_4200a1a0(2800)
      {0x0D, 0xF8, 0x48},  // FUN_4200a214(50)
      {0x01, 0xE0, 0x00},  // FUN_4200a294(8, 2)
  };
  for (const auto& s : steps) {
    uint8_t old = 0;
    if (!readReg8(c.addr, s[0], old)) return false;
    const uint8_t next = static_cast<uint8_t>((old & ~s[1]) | (s[2] & s[1]));
    if (next != old && !writeReg8(c.addr, s[0], next)) return false;
  }
  return true;
#else
  return false;
#endif
}

bool BatteryMonitor::loadDesignCapacity() {
#if FREEINK_BATTERY_I2C_GAUGE
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  if (g.gaugeType == BoardConfig::GaugeType::Bq27220 && g.designCapacityMah != 0) {
    return bq27220LoadStep(g.gaugeAddr, g.designCapacityMah, millis());
  }
#endif
  return false;
}

BatteryMonitor::Status BatteryMonitor::readStatus() const {
  Status status;

#if FREEINK_DEVICE_PICCO && FREEINK_BATTERY_I2C_GAUGE
  if (BoardConfig::isPicco() && hasAdcBackend()) {
    status.supported = true;
    status.millivolts = readMillivolts();
    status.millivoltsKnown = status.millivolts > 0;
    // Decode the whole charger state from ONE transaction (Free-Ink 19767de):
    // charging and input presence read separately could straddle a cable
    // being plugged in or pulled, and the percentage read it a third time.
    uint8_t charger = 0;
    const auto& c = activeCharger();
    if (c.addr != 0 && readReg8(c.addr, chargerStatusReg(), charger)) {
      status.chargingKnown = status.externalPowerKnown = true;
      status.externalPower = (charger & 0x02) != 0;  // REG08 bit 1, as stock (AW32001: PG_STAT, the same bit)
      const uint8_t charge = (charger >> 3) & 0x03;
      status.charging = status.externalPower && (charge == 1 || charge == 2);
    }
    if (status.millivoltsKnown) {
      status.percentage = piccoPercent(status.millivolts, status.charging);
      status.percentageKnown = true;
    }
    return status;
  }
#endif

#if FREEINK_BATTERY_I2C_GAUGE
  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    status.supported = true;
    uint16_t soc = 0;
    if (readGaugeSoc(soc)) {
      status.percentageKnown = true;
      status.percentage = soc;
    }
    uint16_t mv = 0;
    if (readGaugeMillivolts(mv)) {
      status.millivoltsKnown = true;
      status.millivolts = mv;
    }
    // Charging: from a dedicated charger IC when present, else the gauge's own
    // Current() sign — so gauge-only boards (X3) report it too.
    bool chargingKnown = false;
    const bool charging = readGaugeCharging(chargingKnown);
    status.chargingKnown = chargingKnown;
    status.charging = charging;
    return status;
  }
#endif

  if (hasM5Pm1Backend()) {
    readM5Pm1Status(status);
    return status;
  }

  if (hasAdcBackend()) {
    status.supported = true;
    status.millivolts = readMillivolts();
    status.millivoltsKnown = status.millivolts > 0;
    if (status.millivoltsKnown) {
      status.percentage = adcPercentFromMillivolts(status.millivolts);
      status.percentageKnown = true;
    }
    if (_chargeStatusPin >= 0) {
      status.chargingKnown = true;
      status.charging = digitalRead(_chargeStatusPin) == LOW;
    }
#if FREEINK_BATTERY_I2C_GAUGE
    if (!status.chargingKnown) status.charging = readChargerCharging(status.chargingKnown);
    status.externalPower = readChargerExternalPower(status.externalPowerKnown);
#endif
  }
  return status;
}

uint16_t BatteryMonitor::readMillivolts() const {
#if FREEINK_BATTERY_I2C_GAUGE
  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    uint16_t gaugeMv = 0;
    readGaugeMillivolts(gaugeMv);
    return gaugeMv;  // gauge reports true battery mV (no divider)
  }
#endif
  if (hasM5Pm1Backend()) {
    Status status;
    if (readM5Pm1Status(status) && status.millivoltsKnown) return status.millivolts;
    return 0;
  }
  if (!hasAdcBackend()) return 0;
#if FREEINK_DEVICE_PICCO && ESP_IDF_VERSION_MAJOR >= 5
  if (BoardConfig::isPicco()) {
    // Three immediate conversions per caller-requested sample, no delays: the
    // median rejects one isolated spike (Free-Ink 19767de). The firmware still
    // averages samples over time; this only keeps a single bad conversion out.
    uint32_t a = analogReadMilliVolts(_adcPin);
    uint32_t b = analogReadMilliVolts(_adcPin);
    const uint32_t c = analogReadMilliVolts(_adcPin);
    if (a > b) std::swap(a, b);
    const uint32_t median = c < a ? a : (c > b ? b : c);
    return static_cast<uint16_t>(median * _dividerMultiplier);
  }
#endif
#if ESP_IDF_VERSION_MAJOR < 5
  // ESP-IDF 4.x doesn't have analogReadMilliVolts, so calibrate manually.
  const uint16_t raw = analogRead(_adcPin);
  esp_adc_cal_characteristics_t adc_chars;
  esp_adc_cal_characterize(ADC_UNIT_1, ADC_ATTEN_DB_12, ADC_WIDTH_BIT_12, 1100, &adc_chars);
  const uint16_t mv = esp_adc_cal_raw_to_voltage(raw, &adc_chars);
#else
  // ESP-IDF 5.x has analogReadMilliVolts
  const uint16_t mv = analogReadMilliVolts(_adcPin);
#endif

  return static_cast<uint16_t>(mv * _dividerMultiplier);
}

double BatteryMonitor::readVolts() const {
  return static_cast<double>(readMillivolts()) / 1000.0;
}

bool BatteryMonitor::isCharging() const {
#if FREEINK_BATTERY_I2C_GAUGE
  // Gauge boards: prefer a charger IC's status (BQ25896), else fall back to the
  // gauge's own Current() sign, so a board with a gauge but no charger IC (e.g.
  // X3) still reports charging. Unknown/failed reads report false.
  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    bool known = false;
    const bool charging = readGaugeCharging(known);
    return known && charging;
  }
#endif
  if (hasM5Pm1Backend()) {
    Status status;
    return readM5Pm1Status(status) && status.chargingKnown && status.charging;
  }
  if (_chargeStatusPin < 0) {
#if FREEINK_BATTERY_I2C_GAUGE
    bool known = false;
    return readChargerCharging(known);
#else
    return false;
#endif
  }
  // MCP73832-style /STAT: LOW while charging.
  return digitalRead(_chargeStatusPin) == LOW;
}

bool BatteryMonitor::isExternalPowerPresent(bool* known) const {
  bool observed = false;
#if FREEINK_BATTERY_I2C_GAUGE
  const bool present = readChargerExternalPower(observed);
  if (observed) {
    if (known) *known = true;
    return present;
  }
#endif
  if (hasM5Pm1Backend()) {
    // The M5 PMIC reports its supply source directly (PWR_SRC 5VIN/5VINOUT),
    // which readM5Pm1Status() already decodes into externalPower — the right
    // field here, rather than the `charging` one it derives from it.
    Status status;
    if (readM5Pm1Status(status) && status.externalPowerKnown) {
      if (known) *known = true;
      return status.externalPower;
    }
  }
  if (known) *known = false;
  return false;
}

bool BatteryMonitor::readM5Pm1Status(Status& status) const {
  status.supported = true;
  if (!hasM5Pm1Backend()) return false;

  freeink::m5pm1::beginBus();

  // VREF/VBAT/VIN/5VOUT are four complete 16-bit little-endian millivolt
  // registers (0x20..0x27). Only ADC_RES at 0x28 is 12-bit. Read the whole
  // block atomically so paired bytes and the three rails share one sample.
  uint8_t rails[8] = {};
  const bool railsKnown = freeink::m5pm1::readBytes(M5PM1_REG_VREF_L, rails, sizeof(rails));
  if (railsKnown) {
    const uint16_t batMv = readLe16(rails + 2);
    const uint16_t vinMv = readLe16(rails + 4);
    const uint16_t vinOutMv = readLe16(rails + 6);
    status.millivoltsKnown = true;
    status.millivolts = batMv;
    status.percentageKnown = true;
    status.percentage = percentageFromMillivolts(batMv);
    status.pm1VinMv = vinMv;
    status.pm1VinOutMv = vinOutMv;
  }

  uint8_t powerSource = 0;
  const bool pwrSrcKnown = freeink::m5pm1::readReg(M5PM1_REG_PWR_SRC, &powerSource);
  if (pwrSrcKnown) {
    const uint8_t sources = powerSource & 0x07;
    status.pm1PowerSource = sources;
    status.externalPowerKnown = true;
    // PM1 manual: PWR_SRC is a bitmap, not the enum used by older M5PM1
    // wrappers. Multiple bits may be set at once (the connected Paper Mono
    // reports 0x05 = BAT | 5VIN). Unlike the ADC rail samples, these validity
    // bits drop when the cable is removed, so they are the authoritative
    // source for the charging badge.
    status.externalPower = (sources & (M5PM1_PWR_SRC_5VIN | M5PM1_PWR_SRC_5VINOUT)) != 0;
  }

  // Product semantics for Paper Mono: external supply present means charging.
  status.chargingKnown = status.externalPowerKnown;
  status.charging = status.externalPower;
  return status.percentageKnown || status.millivoltsKnown || status.externalPowerKnown;
}

// Standard 1S Li-ion / LiPo (4.20 V) rest-voltage discharge curve, one entry per
// 10% notch. The curve is deliberately not resampled any finer: between 20% and
// 60% the whole span is ~130 mV, so a tenth of a volt-step is already below the
// noise of any of the three backends. A caller that needs real resolution should
// read millivolts and show those instead.
//
// The 0% anchor is 3.45 V rather than the cell's protection cut-off. Below that
// the pack falls off a cliff and the remaining runtime is minutes, so reporting
// it as empty is honest; it also leaves headroom for the sag under an e-ink
// refresh, which is the heaviest load this device draws.
constexpr uint16_t LIION_NOTCH_MV[11] = {
    3450,  //   0%
    3680,  //  10%
    3740,  //  20%
    3770,  //  30%
    3790,  //  40%
    3820,  //  50%
    3870,  //  60%
    3920,  //  70%
    3980,  //  80%
    4060,  //  90%
    4200,  // 100%
};

// A notch change has to clear the boundary by this much before it is accepted.
// The 20-40% band is only 50 mV wide, so without a deadband a few millivolts of
// sampler noise would swap the icon back and forth between page turns. Kept
// well under the narrowest half-segment (10 mV) so no notch can become a trap.
constexpr uint16_t NOTCH_HYSTERESIS_MV = 8;

uint16_t BatteryMonitor::percentageFromMillivolts(uint16_t millivolts) {
  // A failed read reports 0 mV, which lands on 0% here. That is deliberate: the
  // cubic this table replaced evaluated to +7501 at 0 V and clamped to a
  // confident 100%, so an I2C or ADC failure showed a full battery.
  if (millivolts >= LIION_NOTCH_MV[10]) return 100;
  // Round at the midpoint of each segment instead of flooring, so a cell resting
  // just below 4.20 V straight off the charger still reads 100%.
  for (uint8_t i = 10; i > 0; --i) {
    const uint16_t boundary = static_cast<uint16_t>((LIION_NOTCH_MV[i - 1] + LIION_NOTCH_MV[i]) / 2);
    if (millivolts >= boundary) return static_cast<uint16_t>(i * 10);
  }
  return 0;
}

uint16_t BatteryMonitor::percentageFromMillivolts(uint16_t millivolts, uint16_t previousPercent) {
  const uint16_t notch = percentageFromMillivolts(millivolts);
  if (previousPercent > 100) return notch;  // no usable history
  const uint16_t previousNotch = static_cast<uint16_t>((previousPercent / 10) * 10);
  if (notch == previousNotch) return notch;

  // Re-run the lookup with the sample pushed back toward the notch we are
  // leaving. If it still crosses, the move is real; if not, hold.
  const int32_t bias = notch > previousNotch ? -NOTCH_HYSTERESIS_MV : NOTCH_HYSTERESIS_MV;
  const int32_t biased = std::clamp<int32_t>(static_cast<int32_t>(millivolts) + bias, 0, UINT16_MAX);
  return percentageFromMillivolts(static_cast<uint16_t>(biased)) == notch ? notch : previousNotch;
}

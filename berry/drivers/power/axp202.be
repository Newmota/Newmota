# AXP202 power management chip on I2C, adapted from Tasmota's
# lib/libesp32/berry_tasmota/src/embedded/AXP202.be, source pin
# 065e059243f9859cc4e5f78df1edfd67df559141.
# Register map checked against X-Powers' axp20x driver by Lewis He (MIT), as vendored in Tasmota's
# lib/lib_deprecated/TTGO_TWatch_Library/src/axp20x.cpp at the same pin.
# Copyright (C) Tasmota contributors.
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be first.
# preinit.be:  load("i2c_driver.be")  load("axp202.be")  load("<board>.be")
# board file:  class MyBoard : AXP202  def init() super(self).init() ... end  end
#
# Changed from Tasmota: the LDO3 voltage is written to 0x29 (Tasmota wrote 0x28, so a set LDO3
# voltage changed LDO2 and LDO4); the voltage setters clamp to each regulator's range (Tasmota
# turned anything above 3300 mV into 15 mV); LDO4 uses the chip's voltage table, not 100 mV steps;
# DC-DC2 is capped at 2275 mV for any input; the charge current reads 12 bits and the battery
# power uses the datasheet factor 2 x 1.1 mV x 0.5 mA; the address argument is honoured.

#@ solidify:AXP202
#@ requires:USE_I2C

class AXP202 : I2C_Driver
  # LDO4 output in mV for register 0x28 bits 3..0.
  static var LDO4_MV = [1250, 1300, 1400, 1500, 1600, 1700, 1800, 1900, 2000, 2500, 2700, 2800,
                        3000, 3100, 3200, 3300]

  def init(addr)
    super(self).init("AXP202", addr != nil ? addr : 0x35)
  end

  # raw times factor; nil, as every reading below, when the chip does not answer.
  static def scaled(raw, factor)
    return raw != nil ? raw * factor : nil
  end

  # True when a battery is connected.
  def battery_present()
    return self.read_bit(0x01, 5)
  end

  # Register 0x00: input power status.
  def get_input_power_status()
    return self.read8(0x00)
  end

  # Register 0x01: power mode and charging status.
  def get_battery_charging_status()
    return self.read8(0x01)
  end

  # Chip temperature in °C.
  def get_temp()
    var raw = self.read12(0x5E)
    return raw != nil ? raw * 0.1 - 144.7 : nil
  end

  # Battery power in mW.
  def get_bat_power()
    return self.scaled(self.read24(0x70), 0.0011)
  end

  # Battery voltage in V.
  def get_bat_voltage()
    return self.scaled(self.read12(0x78), 0.0011)
  end
  # Battery current in mA, positive while charging.
  def get_bat_current()
    var charge = self.read12(0x7A)
    var discharge = self.read13(0x7C)
    return charge != nil && discharge != nil ? (charge - discharge) * 0.5 : nil
  end
  # Battery charge current in mA.
  def get_bat_charge_current()
    return self.scaled(self.read12(0x7A), 0.5)
  end
  # IPSOUT (system supply) voltage in V.
  def get_aps_voltage()
    return self.scaled(self.read12(0x7E), 0.0014)
  end
  # VBUS voltage in V.
  def get_vbus_voltage()
    return self.scaled(self.read12(0x5A), 0.0017)
  end
  # VBUS current in mA.
  def get_vbus_current()
    return self.scaled(self.read12(0x5C), 0.375)
  end

  # Sets an LDO output in mV: LDO2 1800..3300 in 100 mV steps, LDO3 700..3500 in 25 mV steps,
  # LDO4 the nearest table value not above mv (1250..3300).
  def set_ldo_voltage(ldo, mv)
    if ldo == 2
      mv = mv < 1800 ? 1800 : mv > 3300 ? 3300 : mv
      self.write8(0x28, (self.read8(0x28) & 0x0F) | (((mv - 1800) / 100) << 4))
    elif ldo == 3
      mv = mv < 700 ? 700 : mv > 3500 ? 3500 : mv
      self.write8(0x29, (self.read8(0x29) & 0x80) | ((mv - 700) / 25))
    elif ldo == 4
      var code = 0
      while code < 15 && self.LDO4_MV[code + 1] <= mv
        code += 1
      end
      self.write8(0x28, (self.read8(0x28) & 0xF0) | code)
    end
  end

  # Switches EXTEN, the external power enable output.
  def set_exten(state)
    self.write_bit(0x12, 0, state)
  end

  # Lifts the VBUS current limit.
  def set_limiting_off()
    self.write8(0x30, self.read8(0x30) | 0x03)
  end

  # Switches DC-DC2 or DC-DC3; the AXP202 has no DC-DC1.
  def set_dcdc_enable(dcdc, state)
    if dcdc == 2  self.write_bit(0x12, 4, state) end
    if dcdc == 3  self.write_bit(0x12, 1, state) end
  end

  # Switches LDO2, LDO3 or LDO4; LDO1 is always on.
  def set_ldo_enable(ldo, state)
    if ldo == 2  self.write_bit(0x12, 2, state) end
    if ldo == 3  self.write_bit(0x12, 6, state) end
    if ldo == 4  self.write_bit(0x12, 3, state) end
  end

  # Sets DC-DC2 (700..2275 mV) or DC-DC3 (700..3500 mV) in 25 mV steps.
  def set_dc_voltage(dcdc, mv)
    if dcdc < 2 || dcdc > 3 return end
    var top = dcdc == 2 ? 2275 : 3500
    mv = mv < 700 ? 700 : mv > top ? top : mv
    var reg = dcdc == 2 ? 0x23 : 0x27
    self.write8(reg, (self.read8(reg) & 0x80) | ((mv - 700) / 25))
  end

  # Sets the charge current, 300..1800 mA in 100 mA steps.
  def set_chg_current_ma(ma)
    ma = ma < 300 ? 300 : ma > 1800 ? 1800 : ma
    self.write8(0x33, (self.read8(0x33) & 0xF0) | ((ma - 300) / 100))
  end

  # Sets how long the power key is held to switch off: 4, 6, 8 or 10 s.
  def set_shutdown_time(st)
    var val = 0
    if st == 6   val = 1 end
    if st == 8   val = 2 end
    if st == 10  val = 3 end
    self.write8(0x36, (self.read8(0x36) & 0xFC) | val)
  end

  # Sets the charge LED: 0 off, 1 blink 1 Hz, 2 blink 4 Hz, 3 on.
  def set_chg_led_mode(mode)
    self.write8(0x32, (self.read8(0x32) & 0xCF) | 0x08 | ((mode & 0x03) << 4))
  end
end

# Vishay VEML7700 light sensor on I2C, written from Vishay's data sheet 84286 and application note
# 84323.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Veml7700())
# Veml7700(addr, name); the address is always 0x10.
#
# SENSOR: "VEML7700" with Illuminance in lx, corrected for strong light, and WhiteContent, the
# second channel on the same scale. The driver sets gain and integration time by the light. Every
# second, in the dark every 1.2 s.
#
# A VEML6075 has the same address; the ID tells them apart. Only newer data sheets have that ID, so
# a chip without it is not taken.

#@ solidify:Veml7700
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Veml7700 : I2C_Sensor
  static var ADDR = 0x10
  static var NAME = "VEML7700"
  # From the least to the most sensitive setting: configuration, wait in ms, lx per count.
  static var CONFIG = [0x1300, 0x1200, 0x1000, 0x1800, 0x0000, 0x0800, 0x0840, 0x0880, 0x08C0]
  static var WAIT = [250, 250, 250, 250, 250, 250, 300, 600, 1200]
  static var LUX = [2.1504, 1.0752, 0.5376, 0.2688, 0.0672, 0.0336, 0.0168, 0.0084, 0.0042]

  var level         # setting in use

  def fields(sensor)
    return {"Illuminance": sensor.ILLUMINANCE, "WhiteContent": sensor.COUNT}
  end

  def identify()
    var model = self.wire.read(self.addr, 0x07, -2)
    return model != nil && model & 0xFF == 0x81
  end

  def setup()
    return self.set_level(2)
  end

  # Off and on again starts a new measurement.
  def set_level(level)
    self.level = level
    return self.write16LE(0x00, self.CONFIG[level] | 1) &&
      self.write16LE(0x00, self.CONFIG[level]) ? self.WAIT[level] : nil
  end

  def measure()
    var count = self.wire.read(self.addr, 0x04, -2)
    var white = self.wire.read(self.addr, 0x05, -2)
    var level = self.level
    # A reset switches the chip off.
    if count == nil || white == nil ||
      self.wire.read(self.addr, 0x00, -2) != self.CONFIG[level] return nil end
    var lux = count * self.LUX[level]
    # The two high gains are not linear above 100 lx.
    if level > 3 && lux > 100 return self.set_level(3) end
    if level > 0 && level < 4 && count > 10000 return self.set_level(level - 1) end
    if level < 8 && count <= 100 return self.set_level(level + 1) end
    lux *= 1.0023 + lux * (8.1488E-05 + lux * (-9.3924E-09 + lux * 6.0135E-13))
    self.values["Illuminance"] = lux <= 140000 ? lux : nil             # the range of the chip
    self.values["WhiteContent"] = white < 65535 ? int(white * self.LUX[level] + 0.5) : nil
    self.publish()
    return level == 8 ? 1200 : 1000
  end
end

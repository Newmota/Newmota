# TAOS TSL2561 light sensor on I2C, written from TAOS' data sheet TAOS059N.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Tsl2561())
# Tsl2561(addr, name); address 0x39 with ADDR open, 0x29 with ADDR low, 0x49 with ADDR high.
#
# SENSOR: "TSL2561" with Illuminance in lx and the counts Broadband and IR of its two channels,
# scaled to 402 ms and 16-fold gain, as in Tasmota. The driver sets integration time and gain by the
# light. Every 2 s.
#
# In a build with USE_AHT1X, enter SensorDriver AHT1X 0 and restart if the log shows an AHT1X at
# 0x39.
#
# Known only from Tasmota's driver: ID 0x1x is the CS package and 0x5x the T, FN and CL package,
# which have different formulas.

#@ solidify:Tsl2561
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Tsl2561 : I2C_Sensor
  static var ADDR = 0x39
  static var NAME = "TSL2561"
  # From the least to the most sensitive setting: value of the timing register, two integration
  # times in ms, count above which it is too bright, factor to 402 ms and 16-fold gain.
  static var TIMING = [0x00, 0x01, 0x10, 0x02, 0x11, 0x12]
  static var WAIT = [30, 220, 30, 880, 220, 880]
  static var LIMIT = [5046, 27882, 3785, 49151, 27882, 49151]
  static var SCALE = [468.3636, 63.60494, 29.27273, 16.0, 3.975309, 1.0]

  var level         # setting in use
  var cs            # CS package

  def fields(sensor)
    return {"Illuminance": sensor.ILLUMINANCE, "Broadband": sensor.COUNT, "IR": sensor.COUNT}
  end

  def identify()
    var part = self.wire.read(self.addr, 0x8A, 1)
    if part == nil return false end
    part >>= 4
    self.cs = part == 1
    return part == 1 || part == 5
  end

  def setup()
    return self.wire.write(self.addr, 0x80, 3, 1) ? self.set_level(3) : nil
  end

  def set_level(level)
    self.level = level
    return self.wire.write(self.addr, 0x81, self.TIMING[level], 1) ? self.WAIT[level] : nil
  end

  def measure()
    var full = self.wire.read(self.addr, 0xAC, -2)
    var ir = self.wire.read(self.addr, 0xAE, -2)
    var power = self.wire.read(self.addr, 0x80, 1)
    # A reset switches the chip off.
    if full == nil || ir == nil || power == nil || power & 3 != 3 return nil end
    var level = self.level
    if full > self.LIMIT[level] && level > 0 return self.set_level(level - 1) end
    if full < 1000 && level < 5 return self.set_level(level + 1) end
    if full > self.LIMIT[level] || ir > self.LIMIT[level]              # too bright for the chip
      self.clear()
    else
      full *= self.SCALE[level]
      ir *= self.SCALE[level]
      self.values["Illuminance"] = self.lux(full, ir)
      # The sensor module ends at this count.
      self.values["Broadband"] = full < 2147483 ? int(full + 0.5) : nil
      self.values["IR"] = ir < 2147483 ? int(ir + 0.5) : nil
      self.publish()
    end
    return 2000
  end

  def lux(full, ir)
    import math
    if full == 0 return 0 end
    var ratio = ir / full
    var lux
    if self.cs
      if ratio <= 0.52 lux = full * (0.0315 - 0.0593 * math.pow(ratio, 1.4))
      elif ratio <= 0.65 lux = 0.0229 * full - 0.0291 * ir
      elif ratio <= 0.80 lux = 0.0157 * full - 0.0180 * ir
      elif ratio <= 1.30 lux = 0.00338 * full - 0.00260 * ir
      end
    else
      if ratio <= 0.50 lux = full * (0.0304 - 0.062 * math.pow(ratio, 1.4))
      elif ratio <= 0.61 lux = 0.0224 * full - 0.031 * ir
      elif ratio <= 0.80 lux = 0.0128 * full - 0.0153 * ir
      elif ratio <= 1.30 lux = 0.00146 * full - 0.00112 * ir
      end
    end
    return lux != nil && lux > 0 ? lux : 0
  end
end

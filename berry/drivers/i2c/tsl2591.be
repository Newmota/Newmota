# ams TSL2591 light sensor on I2C, written from ams' data sheet ams163.5.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Tsl2591())
#               newmota.add_driver(Tsl2591(nil, nil, 1, 1))    # for sunlight
# Tsl2591(addr, name, gain, time); the address is always 0x29.
#   gain    1 low, 2 medium (default), 3 high, 4 maximum, as in Tasmota's Sensor57
#   time    integration time 1 to 6 for 100 to 600 ms, 3 by default
#
# SENSOR: "TSL2591" with Illuminance in lx and the counts Broadband and IR of its two channels,
# every second. A light too strong for gain and time gives no values.
#
# The data sheet has no formula for lx. The one here and its factor 408 are known only from
# Tasmota's library. A TSL2561 can have the same address, but not the same ID.

#@ solidify:Tsl2591
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Tsl2591 : I2C_Sensor
  static var ADDR = 0x29
  static var NAME = "TSL2591"
  static var GAIN = [1, 25, 428, 9876]

  var control       # value of the control register
  var time          # integration time in ms
  var counts        # counts per lx

  def init(addr, name, gain, time)
    gain = gain != nil ? gain : 2
    self.time = (time != nil ? time : 3) * 100
    self.control = ((gain - 1) << 4) | (self.time / 100 - 1)
    self.counts = self.time * self.GAIN[gain - 1] / 408.0
    super(self).init(addr, name)
  end

  def fields(sensor)
    return {"Illuminance": sensor.ILLUMINANCE, "Broadband": sensor.COUNT, "IR": sensor.COUNT}
  end

  def identify()
    return self.wire.read(self.addr, 0xB2, 1) == 0x50
  end

  # Off first, so that no measurement with the old setting is left.
  def setup()
    return self.wire.write(self.addr, 0xA0, 0, 1) &&
      self.wire.write(self.addr, 0xA1, self.control, 1) &&
      self.wire.write(self.addr, 0xA0, 3, 1) ? self.time + 150 : nil
  end

  def measure()
    var state = self.wire.read(self.addr, 0xB3, 1)
    var raw = self.wire.read(self.addr, 0xB4, -4)
    # A reset switches the chip off and takes back the setting.
    if state == nil || state & 1 == 0 || raw == nil ||
      self.wire.read(self.addr, 0xA0, 1) != 3 ||
      self.wire.read(self.addr, 0xA1, 1) != self.control return nil end
    var full = raw & 0xFFFF
    var ir = (raw >> 16) & 0xFFFF
    var limit = self.time == 100 ? 37888 : 65535
    if full >= limit || ir >= limit
      self.clear()
    else
      self.values["Illuminance"] = full > ir ?
        (full - ir) * (1 - ir / real(full)) / self.counts : 0
      self.values["Broadband"] = full
      self.values["IR"] = ir
      self.publish()
    end
    return 1000
  end
end

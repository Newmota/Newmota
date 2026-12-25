# ScioSense ENS160 and ENS161 air quality sensors on I2C, written from their data sheets, versions
# 1.3 and 1.1.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Ens16x())
#               newmota.add_driver(Ens16x(0x53, "EN16X"))
# Ens16x(addr, name); address 0x52, or 0x53 with the ADDR pin high.
#
# SENSOR: "EN16X", as Tasmota calls it, every 5 s:
#   AQIS    ENS160: 1 (excellent) to 5 (unhealthy). ENS161: 0 to 500, 100 is the average of the
#           last 24 hours, higher is worse
#   eCO2    ppm, estimated from the other gases; TVOC in ppb
# There are no values for 3 minutes after the start, and in the first hour of a new ENS160, which
# forgets that hour when its power goes within the first day. Tasmota shows them.
#
#   ens.set_rht(21.5, 40)      temperature and humidity for the compensation, 25 °C and 50 %
#                              otherwise. Call it whenever they change
#
# The sensor is taken by its part ID. The AP33772S uses 0x52 as well.

#@ solidify:Ens16x
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Ens16x : I2C_Sensor
  static var ADDR = 0x52
  static var NAME = "EN16X"

  var part          # 0x0160 or 0x0161
  var rht           # what set_rht() got, as the registers want it, or nil
  var tries         # reads in a row without a new measurement

  def fields(sensor)
    return {"AQIS": sensor.AIR_QUALITY, "eCO2": sensor.CO2, "TVOC": sensor.VOC_PPB}
  end

  def identify()
    self.part = self.wire.read(self.addr, 0x00, -2)
    return self.part == 0x0160 || self.part == 0x0161
  end

  def setup()
    self.tries = 0
    if self.rht != nil && !self.wire.write_bytes(self.addr, 0x13, self.rht) return nil end
    var mode = self.wire.read(self.addr, 0x10, 1)
    if mode == nil return nil end
    if mode == 2                         # it measures already: no new warm-up
      self.phase = 1
      return 0
    end
    return self.write8(0x10, 0x01) ? 50 : nil
  end

  def measure()
    if self.phase == 0
      self.phase = 1
      return self.write8(0x10, 0x02) ? 2000 : nil
    end
    var data = self.wire.read_bytes(self.addr, 0x20, 8)
    if data == nil || data[0] & 0xC0 != 0x80 return nil end      # stopped by a reset, or an error
    if data[0] & 0x02 == 0
      self.tries += 1
      return self.tries < 4 ? 1000 : nil
    end
    self.tries = 0
    if data[0] & 0x0C != 0
      self.clear()                       # warming up, or out of range
    else
      self.values["AQIS"] = self.part == 0x0160 ? data[1] & 0x07 : data.get(6, 2)
      self.values["TVOC"] = data.get(2, 2)
      self.values["eCO2"] = data.get(4, 2)
      self.publish()
    end
    return 5000
  end

  def set_rht(temperature, humidity)
    if self.wire == nil return false end
    var data = bytes()
    data.add(int((temperature + 273.15) * 64 + 0.5), 2)
    data.add(int(humidity * 512 + 0.5), 2)
    self.rht = data
    return self.wire.write_bytes(self.addr, 0x13, data)
  end
end

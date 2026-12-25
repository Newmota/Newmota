# ScioSense ENS210 temperature and humidity sensor on I2C, written from ScioSense's data sheet
# SC-000897-DS-7.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Ens210())
# Ens210(addr, name); the address is always 0x43.
#
# SENSOR: "EN210", Tasmota's name, with Temperature, Humidity and DewPoint, every 5 s.
#
# The chip gives its ID only while it is awake. The driver wakes a device only when registers 0x10
# and 0x11 say that it sleeps, which those of an INA219, INA226 or INA3221 at this address do not.

#@ solidify:Ens210
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Ens210 : I2C_Sensor
  static var ADDR = 0x43
  static var NAME = "EN210"

  def fields(sensor)
    return {"Temperature": sensor.TEMPERATURE, "Humidity": sensor.HUMIDITY,
      "DewPoint": sensor.TEMPERATURE}
  end

  def identify()
    var awake = self.wire.read(self.addr, 0x11, 1)
    if awake == 0
      if self.wire.read(self.addr, 0x10, 1) != 1 ||
        !self.wire.write(self.addr, 0x10, 0, 1) return false end
      self.pause(2)                                                    # 1.2 ms to wake up
    elif awake != 1
      return false
    end
    return self.wire.read(self.addr, 0x00, -2) == 0x0210
  end

  # Sleeps between the measurements.
  def setup()
    return self.wire.write(self.addr, 0x10, 1, 1) ? 0 : nil
  end

  # Reads 16 bits of data with a valid bit and a CRC-7 above them; nil unless both are right.
  def value(reg)
    var raw = self.wire.read(self.addr, reg, -3)
    if raw == nil || raw & 0x10000 == 0 return nil end
    var rest = ((raw & 0x1FFFF) << 7) | 0x7F
    var bit = 23
    while bit >= 7
      if rest & (1 << bit) rest ^= 0x89 << (bit - 7) end
      bit -= 1
    end
    return rest == raw >> 17 ? raw & 0xFFFF : nil
  end

  def measure()
    if self.phase == 0
      self.phase = 1
      return self.wire.write(self.addr, 0x22, 3, 1) ? 140 : nil        # both, 130 ms at most
    end
    self.phase = 0
    var temperature = self.value(0x30)
    var humidity = self.value(0x33)
    if temperature == nil || humidity == nil return nil end
    self.climate(temperature / 64.0 - 273.15, humidity / 512.0)
    return 4750
  end
end

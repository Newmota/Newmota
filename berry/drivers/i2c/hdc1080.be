# TI HDC1080 temperature and humidity sensor on I2C, written from TI's data sheet SNAS672A.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Hdc1080())
# Hdc1080(addr, name)
#
# SENSOR: "HDC1080" with Temperature, Humidity and DewPoint, every 2 s.
#
# The address is always 0x40, which HTU21, INA219, INA226 and others use as well. The driver takes
# the chip only with its manufacturer and device ID.

#@ solidify:Hdc1080
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Hdc1080 : I2C_Sensor
  static var ADDR = 0x40
  static var NAME = "HDC1080"

  def fields(sensor)
    return {"Temperature": sensor.TEMPERATURE, "Humidity": sensor.HUMIDITY,
      "DewPoint": sensor.TEMPERATURE}
  end

  # The device ID first: the manufacturer ID's number resets an HTU21.
  def identify()
    return self.wire.read(self.addr, 0xFF, 2) == 0x1050 &&
      self.wire.read(self.addr, 0xFE, 2) == 0x5449
  end

  # Heater off, both values in one conversion of 14 bits each.
  def setup()
    return self.wire.write(self.addr, 0x02, 0x1000, 2) ? 0 : nil
  end

  def measure()
    if self.phase == 0
      self.phase = 1
      return self.command(0x00) ? 20 : nil         # register number alone; converts for 13 ms
    end
    self.phase = 0
    var raw = self.receive(4)                      # not acknowledged before the end
    # Both registers are 0 after a reset; the lowest two bits of each always are.
    if raw == nil || raw == 0 || raw & 0x00030003 != 0 return nil end
    self.climate(((raw >> 16) & 0xFFFF) * 165 / 65536.0 - 40, (raw & 0xFFFF) * 100 / 65536.0)
    return 1750
  end
end

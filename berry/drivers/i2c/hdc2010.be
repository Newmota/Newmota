# TI HDC2010 temperature and humidity sensor on I2C, written from TI's data sheet SNAS693D.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Hdc2010())
#               newmota.add_driver(Hdc2010(0x41, "HDC2010-41"))
# Hdc2010(addr, name); address 0x40, or 0x41 with ADDR high.
#
# SENSOR: "HDC2010" with Temperature, Humidity and DewPoint, every 2 s.
#
# HTU21, INA219, INA226 and others use the same addresses. The driver takes the chip only with its
# manufacturer and device ID.

#@ solidify:Hdc2010
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Hdc2010 : I2C_Sensor
  static var ADDR = 0x40
  static var NAME = "HDC2010"

  def fields(sensor)
    return {"Temperature": sensor.TEMPERATURE, "Humidity": sensor.HUMIDITY,
      "DewPoint": sensor.TEMPERATURE}
  end

  def identify()
    return self.wire.read(self.addr, 0xFC, -4) == 0x07D05449
  end

  # No automatic measurement, heater and interrupt off.
  def setup()
    return self.wire.write(self.addr, 0x0E, 0, 1) ? 0 : nil
  end

  def measure()
    if self.phase == 0
      self.phase = 1
      return self.wire.write(self.addr, 0x0F, 0x01, 1) ? 20 : nil      # both with 14 bits
    end
    self.phase = 0
    var state = self.wire.read(self.addr, 0x04, 1)
    if state == nil || state & 0x80 == 0 return nil end                # no new values
    var raw = self.wire.read(self.addr, 0x00, -4)
    if raw == nil return nil end
    self.climate((raw & 0xFFFF) * 165 / 65536.0 - 40, ((raw >> 16) & 0xFFFF) * 100 / 65536.0)
    return 1750
  end
end

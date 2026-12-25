# Innovative Sensor Technology HYT 221, 271 and 939 temperature and humidity sensors on I2C,
# written from IST's data sheets and application note.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Hyt())
# Hyt(addr, name); address 0x28 unless another one was programmed.
#
# SENSOR: "HYT" with Temperature, Humidity and DewPoint, every 4 s.
#
# The sensor has no ID: creating the driver says that a HYT is at the address.

#@ solidify:Hyt
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Hyt : I2C_Sensor
  static var ADDR = 0x28
  static var NAME = "HYT"

  def fields(sensor)
    return {"Temperature": sensor.TEMPERATURE, "Humidity": sensor.HUMIDITY,
      "DewPoint": sensor.TEMPERATURE}
  end

  def identify() return true end

  def measure()
    if self.phase == 0
      self.phase = 1
      # The address alone starts a measurement of 100 ms at most.
      return self.wire.detect(self.addr) ? 110 : nil
    end
    self.phase = 0
    var raw = self.receive(4)
    # The highest bits tell of the command mode and of values that were read before.
    if raw == nil || (raw >> 30) & 3 != 0 return nil end
    self.climate(((raw >> 2) & 0x3FFF) * 165 / 16383.0 - 40, (raw >> 16) * 100 / 16383.0)
    return 3750
  end
end

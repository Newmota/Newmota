# Microchip MCP9808 temperature sensor on I2C, written from Microchip's data sheet DS25095A.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Mcp9808())
#               newmota.add_driver(Mcp9808(0x19, "MCP9808-19"))
# Mcp9808(addr, name); address 0x18 to 0x1F, set with A0 to A2.
#
# SENSOR: "MCP9808" with Temperature in steps of 0.125 °C, every second.

#@ solidify:Mcp9808
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Mcp9808 : I2C_Sensor
  static var ADDR = 0x18
  static var NAME = "MCP9808"

  def fields(sensor)
    return {"Temperature": sensor.TEMPERATURE}
  end

  def identify()
    if self.wire.read(self.addr, 0x06, 2) != 0x0054 return false end
    var device = self.wire.read(self.addr, 0x07, 2)
    return device != nil && device >> 8 == 0x04
  end

  # Measures all the time, 130 ms with this resolution.
  def setup()
    return self.wire.write(self.addr, 0x01, 0, 2) &&
      self.wire.write(self.addr, 0x08, 2, 1) ? 250 : nil
  end

  def measure()
    var raw = self.wire.read(self.addr, 0x05, 2)
    # The resolution is 3 after a reset, and the temperature a false 0.
    if raw == nil || self.wire.read(self.addr, 0x08, 1) != 2 return nil end
    self.values["Temperature"] = self.signed(raw & 0x1FFF, 13) / 16.0
    self.publish()
    return 1000
  end
end

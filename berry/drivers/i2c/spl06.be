# Goertek SPL06-007 and Infineon HP303B pressure sensors on I2C, written from Goertek's data sheet
# of the SPL06-001 and Infineon's of the HP303B, V1.2.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Spl06())
#               newmota.add_driver(Hp303b(0x77))
# Spl06(addr, name), Hp303b(addr, name); address 0x76 with SDO low, 0x77 with SDO high.
#
# SENSOR: "SPL06-007" or "HP303B" with Temperature and Pressure, every second.
#
# Both chips have the same ID and the same registers, so the class says which one it is: Hp303b
# averages more and takes the temperature sensor its chip was calibrated with. BME280, BMP280 and
# MS5837 use the same addresses; the ID keeps the driver away from them.
#
# Not confirmed: that the SPL06-007 matches the SPL06-001, whose data sheet is the one published,
# and the ID of the HP303B, which is taken from its successor DPS310 and from Tasmota's driver.

#@ solidify:Spl06
#@ solidify:Hp303b
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Spl06 : I2C_Sensor
  static var ADDR = 0x76
  static var NAME = "SPL06-007"
  static var OVERSAMPLING = 0x13           # 2 measurements per second, each the mean of 8
  static var SHIFT = 0                     # needed above 8 samples
  static var SCALE = 7864320.0

  var c             # coefficients c0, c1, c00, c10, c01, c11, c20, c21, c30

  def fields(sensor)
    return {"Temperature": sensor.TEMPERATURE, "Pressure": sensor.PRESSURE}
  end

  def identify()
    return self.wire.read(self.addr, 0x0D, 1) == 0x10
  end

  def temperature_source() return 0x80 end

  def setup()
    var state = self.wire.read(self.addr, 0x08, 1)
    if state == nil || state & 0xC0 != 0xC0 return nil end             # still starting
    var source = self.temperature_source()
    var c = self.wire.read_bytes(self.addr, 0x10, 18)
    if source == nil || c == nil return nil end
    self.c = [
      self.signed((c[0] << 4) | (c[1] >> 4), 12), self.signed(((c[1] & 15) << 8) | c[2], 12),
      self.signed((c[3] << 12) | (c[4] << 4) | (c[5] >> 4), 20),
      self.signed(((c[5] & 15) << 16) | (c[6] << 8) | c[7], 20),
      c.geti(8, -2), c.geti(10, -2), c.geti(12, -2), c.geti(14, -2), c.geti(16, -2)]
    return self.wire.write(self.addr, 0x06, self.OVERSAMPLING, 1) &&
      self.wire.write(self.addr, 0x07, self.OVERSAMPLING | source, 1) &&
      self.wire.write(self.addr, 0x09, self.SHIFT, 1) &&
      self.wire.write(self.addr, 0x08, 0x07, 1) ? 1250 : nil           # both, all the time
  end

  def measure()
    # New values of both, and still in the mode a reset ends.
    var state = self.wire.read(self.addr, 0x08, 1)
    if state == nil || state & 0x37 != 0x37 return nil end
    var pressure = self.wire.read(self.addr, 0x00, 3)
    var temperature = self.wire.read(self.addr, 0x03, 3)
    if pressure == nil || temperature == nil return nil end
    var p = self.signed(pressure, 24) / self.SCALE
    var t = self.signed(temperature, 24) / self.SCALE
    var c = self.c
    self.values["Temperature"] = c[0] / 2.0 + c[1] * t
    self.values["Pressure"] = (c[2] + p * (c[3] + p * (c[6] + p * c[8])) + t * c[4] +
      t * p * (c[5] + p * c[7])) / 100
    self.publish()
    return 1000
  end
end

class Hp303b : Spl06
  static var NAME = "HP303B"
  static var OVERSAMPLING = 0x17           # 128 samples, 207 ms
  static var SHIFT = 0x0C
  static var SCALE = 2088960.0

  def temperature_source()
    var source = self.wire.read(self.addr, 0x28, 1)
    return source != nil ? source & 0x80 : nil
  end
end

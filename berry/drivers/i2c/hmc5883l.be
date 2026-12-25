# Honeywell HMC5883L and QST QMC5883L magnetometers on I2C, written from their data sheets. Boards
# named GY-271 have either of them.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Hmc5883l())           # or Qmc5883l()
# Hmc5883l(addr, name, gain); the address is always 0x1E.
#   gain     0 to 7, the most sensitive first; 5 by default, for up to 470 µT
# Qmc5883l(addr, name, gauss, offset); the address is always 0x0D.
#   gauss    range, 2 or 8 (default); 1 gauss is 100 µT
#   offset   what makes its uncalibrated temperature right, 23 by default as in Tasmota
#
# SENSOR: "HMC5883L" or "QMC5883L" with XaxisInduction, YaxisInduction, ZaxisInduction and the
# strength of the field, MagneticInduction, in µT every second; the QMC5883L also with Temperature.
# A field beyond the range has no value. Tasmota shows the HMC5883L's raw counts as µT.
#
# The HMC5883L is taken by its ID. That of the QMC5883L is 0xFF, which a missing register often
# gives as well, so its status must also have a possible value.

#@ solidify:Hmc5883l
#@ solidify:Qmc5883l
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Hmc5883l : I2C_Sensor
  static var ADDR = 0x1E
  static var NAME = "HMC5883L"
  static var GAINS = [1370, 1090, 820, 660, 440, 390, 330, 230]      # counts for 100 µT
  static var DECIMALS = 2

  var gain

  def init(addr, name, gain)
    self.gain = gain != nil ? gain : 5
    super(self).init(addr, name)
  end

  def fields(sensor)
    var unit = ["µT", self.DECIMALS]
    return {"XaxisInduction": unit, "YaxisInduction": unit, "ZaxisInduction": unit,
      "MagneticInduction": unit}
  end

  # Takes µT, or nil for a field beyond the range.
  def vector(x, y, z)
    import math
    self.values["XaxisInduction"] = x
    self.values["YaxisInduction"] = y
    self.values["ZaxisInduction"] = z
    self.values["MagneticInduction"] = x != nil && y != nil && z != nil ?
      math.sqrt(x * x + y * y + z * z) : nil
    self.publish()
  end

  def identify() return self.wire.read(self.addr, 0x0A, 3) == 0x483433 end

  # Average of 8 samples. The first measurement still has the gain from before.
  def setup()
    return self.write8(0x00, 0x70) && self.write8(0x01, self.gain << 5) &&
      self.write8(0x02, 0x01) ? 10 : nil
  end

  def measure()
    if self.phase == 0
      self.phase = 1
      return self.write8(0x02, 0x01) ? 10 : nil    # one measurement, 6 ms
    end
    self.phase = 0
    var data = self.wire.read_bytes(self.addr, 0x03, 7)                # with the status
    # Another configuration means a reset meanwhile.
    if data == nil || data[6] & 1 == 0 ||
      self.wire.read(self.addr, 0x00, 2) != 0x7000 | (self.gain << 5) return nil end
    self.vector(self.axis(data, 0), self.axis(data, 4), self.axis(data, 2))
    return 750
  end

  def axis(data, at)
    var raw = data.geti(at, -2)
    return raw != -4096 ? raw * 100.0 / self.GAINS[self.gain] : nil
  end
end

class Qmc5883l : Hmc5883l
  static var ADDR = 0x0D
  static var NAME = "QMC5883L"
  static var DECIMALS = 3

  var config        # 256 samples, 10 measurements per second
  var offset
  var tries         # reads in a row without a new measurement

  def init(addr, name, gauss, offset)
    self.config = gauss == 2 ? 0x41 : 0x51
    self.offset = offset != nil ? offset : 23
    super(self).init(addr, name)
  end

  def fields(sensor)
    var fields = super(self).fields(sensor)
    fields["Temperature"] = sensor.TEMPERATURE
    return fields
  end

  def identify()
    var status = self.wire.read(self.addr, 0x06, 1)
    return self.wire.read(self.addr, 0x0D, 1) == 0xFF && status != nil && status < 8
  end

  def setup()
    self.tries = 0
    return self.write8(0x0A, 0x00) && self.write8(0x0B, 0x01) && self.write8(0x09, self.config) ?
      250 : nil
  end

  def measure()
    var wire = self.wire
    var status = wire.read(self.addr, 0x06, 1)
    if status == nil || wire.read(self.addr, 0x09, 1) != self.config return nil end
    if status & 1 == 0
      self.tries += 1
      return self.tries < 4 ? 250 : nil
    end
    self.tries = 0
    var data = wire.read_bytes(self.addr, 0x00, 9)
    if data == nil return nil end
    self.values["Temperature"] = data.geti(7, 2) / 100.0 + self.offset
    if status & 2 != 0
      self.vector(nil, nil, nil)
    else
      var counts = self.config == 0x41 ? 120.0 : 30.0                  # for 1 µT
      self.vector(data.geti(0, 2) / counts, data.geti(2, 2) / counts, data.geti(4, 2) / counts)
    end
    return 1000
  end
end

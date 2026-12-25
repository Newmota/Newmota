# QST QMP6988 pressure sensor on I2C, written from QST's data sheet 13-52-13, revision C.
# Copyright (C) 2026 Christian Baars and Newmota contributors
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Needs i2c_driver.be and i2c_sensor.be first. Not tested on hardware.
# app.be:       newmota.add_driver(Qmp6988())
# Qmp6988(addr, name); address 0x70 with SDO low, 0x56 with SDO high.
#
# SENSOR: "QMP6988" with Temperature and Pressure, every second.
#
# An SHTC3 is always at 0x70 as well, but the driver takes only a chip with the QMP6988's ID.

#@ solidify:Qmp6988
#@ requires:USE_I2C,USE_BERRY_SENSOR,USE_BERRY_DRIVERS

class Qmp6988 : I2C_Sensor
  static var ADDR = 0x70
  static var NAME = "QMP6988"

  var k             # coefficients a0, a1, a2, b00, bt1, bt2, bp1, b11, bp2, b12, b21, bp3

  def fields(sensor)
    return {"Temperature": sensor.TEMPERATURE, "Pressure": sensor.PRESSURE}
  end

  def identify()
    return self.wire.read(self.addr, 0xD1, 1) == 0x5C
  end

  def setup()
    var otp = self.wire.read_bytes(self.addr, 0xA0, 25)
    if otp == nil return nil end
    var k = / at, a, s -> a + s * otp.geti(at, -2) / 32767
    self.k = [
      self.signed((otp[18] << 12) | (otp[19] << 4) | (otp[24] & 15), 20) / 16.0,
      k(20, -6.30E-03, 4.30E-04), k(22, -1.90E-11, 1.20E-10),
      self.signed((otp[0] << 12) | (otp[1] << 4) | (otp[24] >> 4), 20) / 16.0,
      k(2, 1.00E-01, 9.10E-02), k(4, 1.20E-08, 1.20E-06), k(6, 3.30E-02, 1.90E-02),
      k(8, 2.10E-07, 1.40E-07), k(10, -6.30E-10, 3.50E-10), k(12, 2.90E-13, 7.60E-13),
      k(14, 2.10E-15, 1.20E-14), k(16, 1.30E-16, 7.90E-17)]
    # Filter over 4 measurements, one every 0.25 s, pressure as the mean of 8 samples.
    return self.wire.write(self.addr, 0xF1, 0x02, 1) &&
      self.wire.write(self.addr, 0xF5, 0x60, 1) &&
      self.wire.write(self.addr, 0xF4, 0x33, 1) ? 250 : nil
  end

  def measure()
    var pressure = self.wire.read(self.addr, 0xF7, 3)
    var temperature = self.wire.read(self.addr, 0xFA, 3)
    # A reset clears the mode, and the results with it.
    if pressure == nil || temperature == nil || self.wire.read(self.addr, 0xF4, 1) != 0x33
      return nil
    end
    var p = pressure - 8388608.0
    var t = temperature - 8388608.0
    var k = self.k
    t = k[0] + t * (k[1] + t * k[2])                                   # 1/256 °C
    self.values["Temperature"] = t / 256
    self.values["Pressure"] = (k[3] + t * (k[4] + t * k[5]) +
      p * (k[6] + t * (k[7] + t * k[9]) + p * (k[8] + t * k[10] + p * k[11]))) / 100
    self.publish()
    return 1000
  end
end
